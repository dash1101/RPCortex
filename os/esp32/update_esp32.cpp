// `update` on the ESP32-S3.
//
// The network half is update_net.cpp, the same file as on the Picos: the signed
// release list, the board's entry in it ("esp32s3": the app image alone), the
// download to /os/update.bin and its SHA-256. What differs is the write. The
// flash has two app partitions (partitions.csv: ota_0 and ota_1), so an update
// goes into the one not running, through ESP-IDF's OTA calls, and the bootloader
// is told to start it next. The running firmware is not touched: until the new
// one is marked good it is the way back.
//
//   1. the image is read whole into the PSRAM and checked: an ESP32-S3 app,
//      and an image for this board (its RPCORTEX-IMAGE marker);
//   2. written into the other app partition (esp_ota_write), which ESP-IDF
//      checks when it is finished (esp_ota_end: the image's own checksum and
//      SHA-256);
//   3. that partition becomes the one to start (esp_ota_set_boot_partition),
//      and the board restarts.
//
// The bootloader is built with app rollback (sdkconfig.defaults): a new image
// starts as "pending", and if it restarts before calling
// esp_ota_mark_app_valid_cancel_rollback (update_report_boot, below, once the
// boot has got that far) the bootloader goes back to the previous one. The
// next boot of that one sees it was meant to be running something else and
// says so.
//
// DEVICE-UNCONFIRMED until ESP32.md says otherwise.

#include "command.h"
#include "help.h"
#include "out.h"
#include "storage.h"
#include "sha256.h"
#include "kernel.h"
#include "registry.h"
#include "persist.h"
#include "logring.h"
#include "users.h"
#include "session.h"
#include "rollback.h"
#include "update.h"
#include "updchan.h"
#include "imagecheck.h"
#include "blackbox.h"
#include "rpc_pico_compat.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_chip_info.h"

extern "C" const char rpc_image_id[];      // main.cpp: this image's board marker
extern "C" void task_watchdog_feed(void);  // task_esp32.cpp
void sys_reboot(void);                     // sys.cpp: the restart `reboot` does
int sysapps_status(void);                  // sysapps.cpp

#define CHUNK 4096

// The partition an update goes into: the app partition that is not running.
static const esp_partition_t *other_app(void) {
    return esp_ota_get_next_update_partition(nullptr);
}

// The most an image may be: the smaller of the two app partitions, since an
// update goes into whichever is not running.
extern "C" uint32_t rpc_fw_slot_bytes(void) {
    const esp_partition_t *a = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
    const esp_partition_t *b = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
    if (!a || !b) return 0;
    return a->size < b->size ? a->size : b->size;
}

// The whole file in the PSRAM (8 MB here; an image is about 1.5 MB). Null, said,
// when it cannot be read.
static uint8_t *read_whole(const char *path, uint32_t size) {
    uint8_t *img = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!img) { out_err("Not enough memory to check the image (%lu KB).", (unsigned long)(size / 1024)); return nullptr; }
    AppSource src{}; void *h = nullptr;
    if (!storage_open_source(path, &src, &h)) { free(img); out_err("Could not open %s.", path); return nullptr; }
    uint32_t at = 0;
    bool ok = true;
    while (at < size && ok) {
        uint32_t n = size - at > CHUNK ? CHUNK : size - at;
        ok = src.read(src.ctx, at, img + at, n) >= 0;
        at += n;
    }
    storage_close_source(h);
    if (!ok) { free(img); out_err("Could not read %s.", path); return nullptr; }
    return img;
}

// Is this an app for this chip and this board? Said when it is not.
static bool image_is_mine(const uint8_t *img, uint32_t size) {
    if (size < sizeof(esp_image_header_t) || img[0] != ESP_IMAGE_HEADER_MAGIC) {
        out_err("That is not an ESP32 app image. Nothing was written.");
        out_multi("  An update is the .bin (the app); the .factory.bin is for 'rpc flash' from a computer.");
        return false;
    }
    const esp_image_header_t *hd = (const esp_image_header_t *)img;
    if (hd->chip_id != ESP_CHIP_ID_ESP32S3) {
        out_err("That image is for another ESP32 chip (id %u). Nothing was written.", (unsigned)hd->chip_id);
        return false;
    }
    char mine[32] = "", theirs[32] = "";
    image_board((const uint8_t *)rpc_image_id, strlen(rpc_image_id) + 1, mine, sizeof(mine));
    if (!image_board(img, size, theirs, sizeof(theirs))) {
        out_err("That image does not say which board it is for, so it is not an RPCortex");
        out_multi("  image for this one. Nothing was written.");
        return false;
    }
    if (mine[0] && strcmp(mine, theirs) != 0) {
        out_err("That image is for a %s; this board is a %s. Nothing was written.", theirs, mine);
        return false;
    }
    return true;
}

bool update_apply_file(const char *path, const char *to_version, bool at_boot) {
    bool is_dir = false; uint32_t size = 0;
    if (!storage_stat(path, &is_dir, &size) || is_dir || size == 0) {
        out_err("No image at %s.", path);
        return false;
    }
    const esp_partition_t *to = other_app();
    if (!to) {
        out_err("This board's partition table has no second app partition to update into.");
        out_multi("  'rpc flash' the release's .factory.bin from a computer once; it has one.");
        return false;
    }
    if (size > to->size) {
        out_err("The image is %lu KB; the app partition is %lu KB.",
                (unsigned long)(size / 1024), (unsigned long)(to->size / 1024));
        return false;
    }
    uint8_t *img = read_whole(path, size);
    if (!img) return false;
    if (!image_is_mine(img, size)) { free(img); return false; }

    out_info("Writing %lu KB into %s...", (unsigned long)(size / 1024), to->label);
    esp_ota_handle_t h = 0;
    // Erased as it is written, a sector at a time, so the task watchdog is fed
    // between writes rather than starved by one long erase.
    esp_err_t e = esp_ota_begin(to, OTA_WITH_SEQUENTIAL_WRITES, &h);
    uint32_t at = 0;
    while (e == ESP_OK && at < size) {
        uint32_t n = size - at > CHUNK ? CHUNK : size - at;
        e = esp_ota_write(h, img + at, n);
        at += n;
        task_watchdog_feed();
        if ((at / CHUNK) % 16 == 0 || at == size) out_progress("  written", at, size);
    }
    out_progress_done();
    free(img);
    if (e != ESP_OK) {
        if (h) esp_ota_abort(h);
        out_err("Writing the image failed (%s). The running firmware is unchanged.", esp_err_to_name(e));
        return false;
    }
    e = esp_ota_end(h);
    if (e != ESP_OK) {
        out_err("The written image did not check out (%s). The running firmware is unchanged.",
                esp_err_to_name(e));
        return false;
    }
    out_ok("Written and checked.");

    reg_set("System.Update_From", RPC_OS_LONG);
    reg_set("System.Update_To", to_version ? to_version : "a local image");
    reg_set("System.Update_Part", to->label);
    if (to_version && !strcmp(reg_get("System.Rollback_Refused", ""), to_version))
        reg_set("System.Rollback_Refused", "");
    persist_save_registry();
    log_addf(LOG_K_WARN, "update: wrote %lu bytes into %s", (unsigned long)size, to->label);

    e = esp_ota_set_boot_partition(to);
    if (e != ESP_OK) {
        reg_set("System.Update_To", "");
        reg_set("System.Update_From", "");
        persist_save_registry();
        out_err("Could not make %s the one to start (%s). The running firmware is unchanged.",
                to->label, esp_err_to_name(e));
        return false;
    }
    out_info("Restarting into it. If it does not start, the board goes back to this one.");
    (void)at_boot;
    sys_reboot();                          // as `reboot` does: settings, SSH, a clean exit
    return true;                           // not reached
}

// --- what the Picos' update.cpp has besides, as this board does it ---------------

// The system packages are built in (RPC_SYSAPPS_BUILTIN): update_net.cpp's
// fetch-and-stage path is never taken here, and has nowhere to stage to.
void sysapps_stage_path(const char *, char *out, unsigned cap) { if (cap) out[0] = 0; }

// No saved copy of the previous firmware as a file: it stays in its partition.
void rollback_forget(void) {}

// `features add|remove` does not switch images here (RPC_FEATURE_SWITCH=0), so
// nothing ever waits for a reboot.
void update_pending_set(const char *, const char *, const char *) {}
bool update_pending_get(char *, unsigned, char *, unsigned) { return false; }
void update_pending_cancel(void) {}
void update_pending_apply(void) {}

// The other app partition, if it holds a firmware that would start: its version.
static bool other_firmware(const esp_partition_t **part, char *ver, size_t vcap) {
    const esp_partition_t *o = other_app();
    if (!o) return false;
    esp_app_desc_t d;
    if (esp_ota_get_partition_description(o, &d) != ESP_OK) return false;
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(o, &st) == ESP_OK &&
        (st == ESP_OTA_IMG_INVALID || st == ESP_OTA_IMG_ABORTED)) return false;
    if (part) *part = o;
    // "build N" (os/esp32/CMakeLists.txt, PROJECT_VER): the descriptor is what
    // can be read without scanning the partition.
    snprintf(ver, vcap, "%s", d.version);
    return true;
}

bool update_other_app(char *ver, size_t vcap, char *label, size_t lcap) {
    const esp_partition_t *o = nullptr;
    if (!other_firmware(&o, ver, vcap)) return false;
    if (label && lcap) snprintf(label, lcap, "%s", o->label);
    return true;
}

// The recovery ladder's firmware rung (kernel.cpp: the fourth start in a row that
// did not reach a shell). The other app partition holds the firmware this board
// ran before the last update, or the one it was rolled back from: start that.
// This was a stub that returned false, so the ladder said "no saved firmware"
// with a working rc2 sitting in ota_0, and `update rollback --now` would start it.
bool rollback_try_at_boot(void) {
    const esp_partition_t *o = nullptr;
    char ver[40] = "";
    if (!other_firmware(&o, ver, sizeof(ver))) return false;
    out_blank();
    out_warn("This device has failed to start three times.");
    out_multi("  The firmware in %s (%s) is the one it ran before. Switching to it.", o->label, ver);
    out_blank();
    if (esp_ota_set_boot_partition(o) != ESP_OK) return false;
    reg_set("System.Update_From", RPC_OS_LONG);
    reg_set("System.Update_To", "the previous firmware");
    reg_set("System.Update_Part", o->label);
    persist_save_registry();
    log_addf(LOG_K_WARN, "ladder: switching to the firmware in %s (%s)", o->label, ver);
    // A new start for the firmware it switches to, not a fifth strike against it.
    kboot_clear_strikes();
    kboot_expect_reboot();
    bb_note_clean_exit();
    sleep_ms(120);
    watchdog_reboot(0, 0, 0);
    while (true) {}
}

static int cmd_rollback(int argc, char **argv) {
    bool now = argc >= 3 && !strcmp(argv[2], "--now");
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *o = nullptr;
    char ver[40] = "";
    bool have = other_firmware(&o, ver, sizeof(ver));
    if (!now) {
        out_multi("  Running    %s, from %s", RPC_OS_LONG, run ? run->label : "?");
        if (have) out_multi("  Other      a firmware is in %s (%s); 'sudo update rollback --now' starts it", o->label, ver);
        else      out_multi("  Other      nothing that would start");
        out_multi("  An update goes into the other partition and keeps this one, so a new");
        out_multi("  firmware that does not start is replaced by this one by itself.");
        return 0;
    }
    if (!users_is_admin(session_user())) { out_err("Only an admin can change the firmware."); return 1; }
    if (!have) { out_err("There is no other firmware on this board to go back to."); return 1; }
    esp_err_t e = esp_ota_set_boot_partition(o);
    if (e != ESP_OK) { out_err("Could not switch to %s (%s).", o->label, esp_err_to_name(e)); return 1; }
    reg_set("System.Update_From", RPC_OS_LONG);
    reg_set("System.Update_To", "the previous firmware");
    reg_set("System.Update_Part", o->label);
    persist_save_registry();
    out_ok("Restarting into the firmware in %s.", o->label);
    sys_reboot();
    return 0;
}

static int cmd_update(int argc, char **argv) {
    const char *sub = argc >= 2 ? argv[1] : "check";

    if (!strcmp(sub, "check")) return update_check(false);
    if (!strcmp(sub, "install") || !strcmp(sub, "online")) {
        bool force = false, yes = false, unsigned_ok = false;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--force") || !strcmp(argv[i], "-f")) force = true;
            else if (!strcmp(argv[i], "--yes") || !strcmp(argv[i], "-y")) yes = true;
            else if (!strcmp(argv[i], "--unsigned")) unsigned_ok = true;
            else if (!strcmp(argv[i], "--variant") && i + 1 < argc) {
                out_err("This board has one image (standard); there is no other variant to move to.");
                return 1;
            }
            else { out_err("Unknown option: %s", argv[i]); return 1; }
        }
        return update_online(force, yes, unsigned_ok);
    }
    if (!strcmp(sub, "rollback") || !strcmp(sub, "revert")) return cmd_rollback(argc, argv);
    // The system packages are built into this firmware (RPC_SYSAPPS_BUILTIN).
    if (!strcmp(sub, "system")) return sysapps_status();
    if (!strcmp(sub, "channel")) {
        if (argc < 3) {
            bool set = reg_get("Update.Channel", "")[0] != 0;
            out_multi("  Channel  %s%s", update_channel(), set ? "" : "  (this image's default)");
            out_multi("  stable   milestone releases only: v2.0 \"Vela II\", then v2.1");
            out_multi("  rolling  every release, betas and release candidates too");
            return 0;
        }
        const char *want = argv[2];
        if (!strcmp(want, "default")) want = "";
        else if (!updchan_valid(want)) {
            out_err("No channel called '%s': stable, rolling or default.", want);
            return 1;
        }
        reg_set("Update.Channel", want);
        persist_save_registry();
        out_ok("This board follows the %s channel%s.", update_channel(), want[0] ? "" : " (this image's default)");
        out_multi("  'update check' looks there now. Nothing is installed by changing it.");
        return 0;
    }
    if (!strcmp(sub, "from-file")) {
        const char *file = nullptr;
        bool yes = false;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--yes") || !strcmp(argv[i], "-y")) yes = true;
            else if (!file) file = argv[i];
            else { out_err("Unknown option: %s", argv[i]); return 1; }
        }
        if (!file) { out_multi("Usage: update from-file <image.bin> [--yes]"); return 1; }
        if (!users_is_admin(session_user())) { out_err("Only an admin can update the firmware."); return 1; }
        out_warn("Writing %s over the firmware, unverified.", file);
        out_multi("  A local file has no checksum to check it against; ESP-IDF still checks");
        out_multi("  the image's own before it is started.");
        if (!yes && !session_confirm("  Continue?")) return 0;
        return update_apply_file(file, nullptr, /*at_boot*/false) ? 0 : 1;
    }
    help_usage("update");
    return 1;
}

// At boot: a finished update is reported once, and the image it started is
// marked good so the bootloader keeps it. Called once the boot has got this far
// (main.cpp), which is the test of "it starts".
void update_report_boot(void) {
    const char *to = reg_get("System.Update_To", "");
    if (to[0]) {
        const char *from = reg_get("System.Update_From", "");
        const char *part = reg_get("System.Update_Part", "");
        const esp_partition_t *now = esp_ota_get_running_partition();
        if (part[0] && now && strcmp(part, now->label) != 0) {
            // Not the partition the update was written into: the new firmware did
            // not get this far, and the bootloader came back to this one.
            out_warn("The update to %s did not start, so this firmware was started again.", to);
            out_multi("  Files and settings were not touched.");
            log_addf(LOG_K_WARN, "update: %s did not start; back on %s", to, RPC_OS_LONG);
            if (strcmp(to, "a local image") && strcmp(to, "the previous firmware"))
                reg_set("System.Rollback_Refused", to);
        } else {
            out_ok("Updated from %s to %s.", from[0] ? from : "an earlier build", to);
            out_multi("  Now running %s %s.", RPC_OS_LONG, RPC_OS_CODENAME);
            log_addf(LOG_K_OK, "update: now running %s (was %s)", RPC_OS_LONG, from);
        }
        reg_set("System.Update_To", "");
        reg_set("System.Update_From", "");
        reg_set("System.Update_Part", "");
        persist_save_registry();
        storage_remove(IMAGE_PATH);
        storage_remove(MANIFEST_PATH);
    }
    esp_ota_img_states_t st;
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY)
        esp_ota_mark_app_valid_cancel_rollback();
}

void update_register(void) {
    static const Command c{"update", "check for and apply a firmware update", cmd_update,
                           nullptr, LEVEL_ADMIN, FORMS_UPDATE};
    cmd_register(&c);
}
