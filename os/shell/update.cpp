// update — replacing the firmware over the network.
//
// This is the one operation that can leave a device unbootable, so the order is
// chosen so that every failure before the very last step costs nothing:
//
//   1. fetch the manifest and compare versions
//   2. stream the image to the FILESYSTEM, never to flash
//   3. verify its SHA-256 against the manifest
//   4. check it is a plausible image for this board
//   5. only now write it over the firmware, from RAM, with interrupts off
//   6. reboot
//
// Steps 1-4 can fail freely: the running firmware is untouched and the worst
// outcome is a wasted download. Step 5 is the only dangerous one, and it is
// deliberately as short as it can be — a straight copy with no decisions in it,
// because every decision is a chance to get it wrong while the device has no
// working firmware.
//
// CONFIRMED ON HARDWARE, 2026-08-05, on a Pico 2 W: staged, verified, wrote a
// 955 KB image over the running firmware and came back up reporting the version
// it had moved to. `update from-file` on a locally built image is the way to
// exercise step 5 with nothing depending on the network.
//
// Steps 1 to 3 (`update check`, `update install`) are in update_net.cpp, so an
// image built without Wi-Fi leaves them out. Everything from staging on is
// here, because `update from-file` and the recovery ladder's rollback need it
// in every image.

#include "drvpause.h"
#include "command.h"
#include "help.h"
#include "out.h"
#include "storage.h"
#include "sha256.h"
#include "interrupt.h"
#include "kernel.h"
#include "blackbox.h"
#include "registry.h"
#include "persist.h"
#include "task.h"

void sshd_restart_notice(void);   // sshd.cpp: tell SSH clients, before the reset
bool sys_on_core0(void);          // sys.cpp: core 1 can only be stopped from core 0
#include "users.h"
#include "session.h"
#include "logring.h"
#include "rollback.h"
#include "abkeep.h"
#include "update.h"
// sysapps.cpp and update_net.cpp: the system packages.
int sysapps_status(void);
int update_system_run(const char *ver, const char *const *names, int n, bool stage, bool unsigned_ok);
#ifndef RPC_SYSAPPS_BUILTIN
#define RPC_SYSAPPS_BUILTIN 0
#endif
#include "scanint.h"
#include "updchan.h"
#include "imagecheck.h"
#include "imagefeatures.h"
#include "ableave.h"
#include "fwcopy.h"

extern "C" const char rpc_image_id[];   // main.cpp: this image's board marker

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <initializer_list>

#include "pico/stdlib.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "hardware/regs/watchdog.h"
#include "hardware/regs/addressmap.h"
#include "pico/multicore.h"

#if RPC_AB
#include "ablayout.h"
#include "pico/bootrom.h"
#include "boot/picoboot_constants.h"

// The partition table, compiled in from the build (os/CMakeLists.txt), for
// moving a board on the old layout onto partitions.
extern "C" const unsigned char ab_pt_data[];
extern "C" const unsigned int  ab_pt_len;
#endif

// --- writing the firmware ---------------------------------------------------

// Copy the staged image over the firmware, one sector at a time.
//
// __not_in_flash_func is not decoration. XIP is UNAVAILABLE while flash is
// being erased or programmed, so every instruction this executes has to already
// be in RAM — and so does everything it calls. It calls nothing.
//
// It reads from a FIXED FLASH OFFSET rather than from a file, and that is the
// whole reason the staging slot exists. Source and destination are the same
// chip: the moment the firmware region is erased, littlefs is erased with it,
// so reading the image through the filesystem stops being possible exactly when
// it would be needed. A raw offset needs nothing but the address.
//
// Sector at a time, through a 4 KB buffer, because loading a 694 KB image into
// a 370 KB heap is not possible and never was. That was the previous version's
// mistake.
//
// The window in which this device cannot boot runs from the first program to
// the last. Nothing that can fail happens inside it: no allocation, no
// filesystem, no formatting, no decisions.
// __no_inline_not_in_flash_func, and the "no_inline" half is not optional.
//
// __not_in_flash_func places the function in RAM but does nothing to stop the
// compiler INLINING it into its caller — and its caller lives in flash. A
// static function called exactly once gets inlined every time, so the whole
// copy loop was executing from the flash it was erasing. It died on the first
// erase, which is exactly the lockup.
//
// Verified with nm rather than assumed: this symbol must resolve to 0x2xxxxxxx.
static void __no_inline_not_in_flash_func(apply_staged)(uint32_t stage_off, uint32_t len,
                                                        uint8_t *buf) {
    // Interrupts stay off for the WHOLE copy, not per operation.
    //
    // This is the difference between working and a dead device. The vector
    // table lives in flash at offset 0 — the first thing erased — so from the
    // moment the erase begins there is nowhere for an interrupt to go. It
    // vectors into erased flash, faults, and the fault handler has been erased
    // too. The result is a hard lockup with no output and a half-written image,
    // which is exactly what pulling the plug then leaves behind.
    //
    // Re-enabling them between sectors, as this did before, meant the first
    // timer tick after the erase killed it every time.
    //
    // Several seconds with interrupts off drops the USB connection. That is
    // expected and harmless: the reboot below brings it back.
    uint32_t ints = save_and_disable_interrupts();

    // The order is core/fwcopy.h's: what the boot ROM checks is made to fail
    // first and written last, so a power cut in between leaves a board that
    // comes back as the RPI-RP2 drive by itself rather than one that needs the
    // BOOTSEL button. Reading the staging slot still works: it is not being
    // erased, and the SDK keeps a RAM copy of boot2 so XIP is restored after
    // each operation. That RAM copy was populated by staging, before any of
    // this, which is the only reason reading flash here is possible at all.
    fwcopy_apply((const volatile uint8_t *)(XIP_BASE + stage_off), len,
                 (const volatile uint8_t *)XIP_BASE, buf,
#if PICO_RP2350
                 false
#else
                 true
#endif
                 );

    // Reboot from HERE. This must never return.
    //
    // The caller lives in the flash that was just overwritten. Its return
    // address points at whatever the NEW image happens to put at that offset —
    // which is not the rest of update_apply_file, and on a real version change
    // is not a function boundary at all. Returning executes whatever is there.
    //
    // On a --force reinstall of an identical image that would accidentally
    // work, which is the worst kind of bug: it appears fine until the first
    // update that actually changes something, and then hangs with no output
    // because the write itself had already succeeded.
    //
    // Interrupts are deliberately NOT restored. The vector table on disk is the
    // new one, but nothing above has been re-entered and there is nothing left
    // to return to.
    (void)ints;
    // Reset by writing the watchdog register directly, NOT through
    // watchdog_reboot() — that function lives in flash, and flash no longer
    // holds what it did. Calling into it here branches into a region erased
    // seconds ago, and faults with no handler left to catch it.
    //
    // A single volatile store with no call in it is the only kind of sequence
    // that is safe at this point.
    watchdog_hw->ctrl = WATCHDOG_CTRL_TRIGGER_BITS;
    while (true) __asm volatile ("nop");
}

// Called every sector while staging. It draws the bar, and — the part that
// matters — it reaches the scheduler, which feeds the watchdog.
//
// Without it, staging 696 KB is around 174 erase-and-program cycles with
// nothing yielding: several seconds against an 8 second watchdog, which
// rebooted the device in the middle of the copy every time.
#if CFG_TUD_MSC
bool usbdrv_release_for_update(void);
#else
static inline bool usbdrv_release_for_update(void) { return false; }
#endif

static void stage_progress(void *, uint32_t done, uint32_t total) {
    out_progress("Staging", done, total);
    task_alive();
    // AND the hardware watchdog directly. task_alive is a no-op until the
    // scheduler is up, and staging also happens at boot now — on the rollback
    // path, before there is a scheduler to reach. Without this the automatic
    // rollback resets the device halfway through the copy and looks like it
    // simply does not work.
    task_watchdog_feed();
}

// Stage the image, then copy it over the firmware.
//
// Two steps because source and destination share a flash chip. Staging is safe
// and interruptible — it touches nothing the device needs — and it puts the
// image at a fixed offset the final copy can read without a filesystem.
#if RPC_AB
// --- A/B: the firmware kept in the other partition ------------------------------
//
// The record says which partition holds the firmware an update replaced, how
// long it is and its SHA-256: "part,len,sha,version". Going back to it is only
// done once the bytes there are checked against that, so a record that no
// longer describes the partition (the USB drive wrote over it, an update was
// cut short) refuses rather than switching to something that will not start.
#define AB_PREV_KEY "Update.AB_Prev"
// The first sector of the partition a same-build switch left, which the boot
// ROM erases (core/abkeep.h). Kept only while the record describes it.
#define AB_SECTOR_FILE "/os/ab_sector.bin"

void update_ab_forget(void) {
    storage_remove(AB_SECTOR_FILE);
    if (reg_get(AB_PREV_KEY, "")[0]) { reg_set(AB_PREV_KEY, ""); persist_save_registry(); }
}

static void ab_alive(void) { task_alive(); }

// The saved sector, or null. The caller frees it.
static uint8_t *ab_saved_sector(void) {
    uint8_t *b = (uint8_t *)malloc(AB_KEEP_SECTOR);
    if (b && storage_read_file(AB_SECTOR_FILE, b, AB_KEEP_SECTOR) != AB_KEEP_SECTOR) { free(b); b = nullptr; }
    return b;
}

static void sha_hex(const uint8_t *p, uint32_t len, char out[65]) {
    Sha256Ctx c; sha256_init(&c);
    // In pieces, feeding the watchdog: a megabyte through the uncached window
    // takes a few seconds.
    for (uint32_t at = 0; at < len; at += 32768) {
        uint32_t n = len - at > 32768 ? 32768 : len - at;
        sha256_update(&c, p + at, n);
        task_alive();
    }
    uint8_t d[32]; sha256_final(&c, d);
    for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", d[i]);
}

// Note the RUNNING firmware as the one to go back to; called just before the
// board restarts into the new one.
static void ab_record_current(void) {
    storage_remove(AB_SECTOR_FILE);       // a sector kept for a record this replaces
    uint32_t len = storage_firmware_bytes();
    char sha[65];
    sha_hex((const uint8_t *)XIP_BASE, len, sha);
    char rec[160];
    snprintf(rec, sizeof(rec), "%d,%lu,%s,%s", storage_ab_part(), (unsigned long)len, sha, RPC_OS_VERSION);
    reg_set(AB_PREV_KEY, rec);
}

static bool ab_prev_check(int *part, char *ver, uint32_t vcap, bool verify, bool *restore);

bool update_ab_prev(int *part, char *ver, uint32_t vcap, bool verify) {
    return ab_prev_check(part, ver, vcap, verify, nullptr);
}

static bool ab_prev_check(int *part, char *ver, uint32_t vcap, bool verify, bool *restore) {
    if (restore) *restore = false;
    char rec[160];
    snprintf(rec, sizeof(rec), "%s", reg_get(AB_PREV_KEY, ""));
    int p = -1; unsigned long len = 0; char sha[65] = "", v[48] = "";
    // "part,len,sha,version". No scanf: core/scanint.h says why.
    int64_t nums[2];
    const char *s = nullptr;
    if (scan_ints(rec, "d,u,", nums, 2, &s) != 2 || s[-1] != ',') return false;
    p = (int)nums[0]; len = (unsigned long)nums[1];
    uint32_t k = 0;
    while (k < 64 && ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) sha[k++] = *s++;
    sha[k] = 0;
    if (!k || *s++ != ',') return false;
    for (k = 0; k < sizeof(v) - 1 && *s && *s != ' '; ) v[k++] = *s++;
    v[k] = 0;
    if (!k) return false;
    if (p != 1 - storage_ab_part() || !len || len > storage_ab_part_bytes()) return false;
    if (part) *part = p;
    if (ver) snprintf(ver, vcap, "%s", v);
    if (!verify) return true;
    if (strlen(sha) != 64) return false;
    uint8_t want[32];
    auto nib = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (int i = 0; i < 32; i++) want[i] = (uint8_t)(nib(sha[i * 2]) << 4 | nib(sha[i * 2 + 1]));
    // As it is, or with the sector a same-build switch saved put back in place:
    // either can be gone back to; only the second needs a write first.
    uint8_t *saved = ab_saved_sector();
    AbKeep st = ab_keep_check((const uint8_t *)storage_flash_ptr(storage_ab_part_offset(p)),
                              (uint32_t)len, want, saved, ab_alive);
    free(saved);
    if (restore) *restore = st == AB_KEEP_RESTORABLE;
    return st != AB_KEEP_GONE;
}

// Erase the first sector of the RUNNING partition and restart. The boot ROM then
// finds one valid image, the other one, and boots it. From RAM: the sector
// being erased is part of the code that would otherwise be running. Its block
// marker is zeroed first, so a power cut in the erase cannot leave a damaged
// partition the ROM would still start (core/ableave.h). Read through the
// uncached alias: nothing in the cache can stand in for what the chip holds.
static void __no_inline_not_in_flash_func(ab_leave)(uint32_t part_off) {
    save_and_disable_interrupts();
    ab_unmark_and_erase(part_off, (const volatile uint8_t *)(uintptr_t)(AB_XIP_RAW + part_off));
    watchdog_hw->ctrl = WATCHDOG_CTRL_TRIGGER_BITS;
    while (true) __asm volatile ("nop");
}

bool update_ab_switch_back(bool at_boot) {
    int part = -1; char ver[48] = "";
    if (!update_ab_prev(&part, ver, sizeof(ver), false)) {
        if (!at_boot) out_err("No previous firmware is kept in the other partition.");
        return false;
    }
    if (!at_boot) out_info("Checking %s in partition %c...", ver, 'A' + part);
    bool restore = false;
    if (!ab_prev_check(&part, ver, sizeof(ver), true, &restore)) {
        update_ab_forget();
        if (!at_boot) out_err("Partition %c no longer holds %s (it was written over). Not switching.", 'A' + part, ver);
        return false;
    }
    // A same-build switch: the boot ROM erased the first sector of what it
    // left, and the copy taken before the restart goes back first. Checked
    // again after, whole, before anything is left: a sector that did not
    // write is a partition that will not start, and this one still does.
    // DEVICE-UNCONFIRMED until run on a Pico 2 (see the commit).
    if (restore) {
        uint8_t *saved = ab_saved_sector();
        bool ok = saved && storage_ab_restore_idle_first(saved);
        free(saved);
        bool again = false;
        if (!ok || !ab_prev_check(&part, ver, sizeof(ver), true, &again) || again) {
            if (!at_boot) out_err("Could not put back the start of %s in partition %c. Not switching.", ver, 'A' + part);
            log_addf(LOG_K_ERR, "rollback: the saved first sector of %s did not go back", ver);
            return false;
        }
        if (!at_boot) out_info("Put back the start of %s, which the boot ROM had cleared.", ver);
        log_addf(LOG_K_WARN, "rollback: put back the first sector of partition %c", 'A' + part);
    }
    log_addf(LOG_K_WARN, "rollback: back to %s in partition %c", ver, 'A' + part);
    // The record goes: once the board is running that firmware, there is
    // nothing kept in the other partition any more.
    reg_set(AB_PREV_KEY, "");
    storage_remove(AB_SECTOR_FILE);
    reg_set("System.Update_From", RPC_OS_LONG);
    reg_set("System.Update_To", ver);
    persist_save_registry();
    persist_flush();
    if (!at_boot) {
        out_ok("Restarting into %s.", ver);
        out_flush();
        sshd_restart_notice();
        sleep_ms(300);
        if (!sys_on_core0()) { watchdog_reboot(0, 0, 0); while (true) tight_loop_contents(); }
        multicore_reset_core1();
    }
    bb_note_clean_exit();
    kboot_expect_reboot();
    kboot_clear_strikes();
    ab_leave(storage_ab_part_offset(storage_ab_part()));
    return true;                                        // unreachable
}
#endif

// What is in the staging area, checked against THIS board before anything that
// cannot be undone. `prefix` bytes of partition table come before the image on a
// board being moved onto partitions. Prints why when it says no.
static bool staged_fits_board(uint32_t prefix, uint32_t size, bool ab) {
    (void)ab;
    // One last check on what is actually in the staging slot, because the next
    // thing that happens cannot be undone: is it firmware for THIS chip? An
    // RP2040 image and an RP2350 image both look like Cortex-M firmware, and the
    // check here used to accept either layout on either chip. imagecheck.h has
    // the layouts; host-tested against every board's release image.
    {
        const uint8_t *base = (const uint8_t *)storage_flash_ptr(storage_stage_offset() + prefix);
#if PICO_RP2350
        const ImageChip chip = IMAGE_CHIP_RP2350;
        const char *chip_name = "RP2350";
#else
        const ImageChip chip = IMAGE_CHIP_RP2040;
        const char *chip_name = "RP2040";
#endif
        uint32_t sp = 0, entry = 0;
        if (!image_fits_chip(base, 4096, chip, &sp, &entry)) {
            out_err("The staged image is not firmware for this board's chip (%s).", chip_name);
            out_multi("  stack %08lx  entry %08lx", (unsigned long)sp, (unsigned long)entry);
            out_multi("  Nothing was written.");
            return false;
        }
    }

    // And for THIS BOARD: a Pico 2 W image runs on a Pico 2's chip, and then
    // waits for a radio that is not there. Images from v2.0.706 on say which
    // board they are for; one that does not (older) is let through as before.
    {
        char mine[32] = "", theirs[32] = "";
        const uint8_t *img = (const uint8_t *)storage_flash_ptr(storage_stage_offset() + prefix);
        image_board((const uint8_t *)rpc_image_id, strlen(rpc_image_id) + 1, mine, sizeof(mine));
        if (image_board(img, size, theirs, sizeof(theirs)) && mine[0] && strcmp(mine, theirs) != 0) {
#if RPC_AB
            if (ab) storage_ab_invalidate_idle();
#endif
            out_err("That image is for a %s; this board is a %s. Nothing was changed.", theirs, mine);
            out_multi("  'update online' picks the right one by itself.");
            return false;
        }
    }

    return true;
}

#if RPC_AB
// The image is in the other partition and checked: make it the one that starts.
// Does not return unless the image cannot run from a partition (said why).
static bool ab_switch_to_staged(const char *path, uint32_t size, const char *to_version, bool at_boot) {
    uint16_t maj = 0, min = 0;
    const uint8_t *img = (const uint8_t *)storage_flash_ptr(storage_stage_offset());
    if (!ab_image_version(img, 4096, &maj, &min)) {
        storage_ab_invalidate_idle();
        out_err("That image is from before A/B partitions and cannot run from one.");
        out_multi("  Flash it with its .uf2 instead (rpc flash, or the BOOTSEL drive).");
        return false;
    }
    bool newer = maj > PICO_CRT0_VERSION_MAJOR ||
                 (maj == PICO_CRT0_VERSION_MAJOR && min > PICO_CRT0_VERSION_MINOR);
    if (strcmp(path, ROLLBACK_IMG) != 0) {
        reg_set("System.Update_From", RPC_OS_LONG);
        reg_set("System.Update_To", to_version ? to_version : "a local image");
        if (to_version && !strcmp(reg_get("System.Rollback_Refused", ""), to_version))
            reg_set("System.Rollback_Refused", "");
    }
    if (!strcmp(path, IMAGE_PATH)) storage_remove(IMAGE_PATH);
    if (newer) {
        // A normal restart: the boot ROM takes the higher version, and this
        // firmware stays where it is, as the rollback.
        out_info("Keeping %s in partition %c to go back to.", RPC_OS_VERSION, 'A' + storage_ab_part());
        ab_record_current();
    } else {
        // Started by force (below), and the boot ROM then erases the first
        // sector of this partition: kept here first, so the firmware can
        // still be gone back to (core/abkeep.h).
        out_info("Not newer than what is running (%u.%u), so it is started by force.",
                 (unsigned)maj, (unsigned)min);
        ab_record_current();
        // Through RAM: littlefs may program straight from the buffer it is
        // given, and a flash write cannot read its source from flash.
        uint8_t *sec = (uint8_t *)malloc(AB_KEEP_SECTOR);
        if (sec) memcpy(sec, (const void *)XIP_BASE, AB_KEEP_SECTOR);
        bool kept = sec && storage_write_file(AB_SECTOR_FILE, sec, AB_KEEP_SECTOR);
        free(sec);
        if (kept) {
            out_info("Keeping %s in partition %c to go back to.", RPC_OS_VERSION, 'A' + storage_ab_part());
        } else {
            reg_set(AB_PREV_KEY, "");
            out_warn("No room to keep the start of %s, so it cannot be gone back to.", RPC_OS_VERSION);
        }
    }
    persist_save_registry();
    persist_flush();          // and the accounts and per-user settings, if waiting
    log_addf(LOG_K_WARN, "update: partition %c written (%lu bytes), restarting",
             'A' + (1 - storage_ab_part()), (unsigned long)size);
    out_ok("Restarting into the new firmware.");
    out_flush();
    if (!at_boot) sshd_restart_notice();
    sleep_ms(300);
    bb_note_clean_exit();
    kboot_expect_reboot();
    if (!at_boot && sys_on_core0()) multicore_reset_core1();
    if (newer) watchdog_reboot(0, 0, 50);
    else rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS,
                    50, XIP_BASE + storage_stage_offset(), 0);
    while (true) tight_loop_contents();
}
#endif

#if RPC_AB
// An update that went straight into the other partition as it downloaded
// (update_net.cpp, when the filesystem had no room for it): the image is there,
// matched against the release's checksum, and its first sector written. From
// here it is the same as the file route: the same checks, the same restart.
StageStream *update_stream_begin(void) {
    if (storage_ab_part() < 0 || !storage_can_stage()) return nullptr;
    // As update_apply_file: the drive is taken from the host before its space is
    // written, and whatever the other partition kept is gone from here on.
    if (usbdrv_release_for_update()) {
        out_warn("The USB drive shares this space and has been cleared.");
        out_multi("  %sUnplug and replug after the update to get it back.%s", C_GRAY, C_RESET);
    }
    update_ab_forget();
    return storage_stage_stream_open();
}

bool update_apply_streamed(uint32_t size, const char *to_version) {
    if (storage_ab_part() < 0) return false;
    if (!staged_fits_board(0, size, true) ||
        !ab_switch_to_staged("", size, to_version, /*at_boot*/false)) {
        storage_ab_invalidate_idle();
        return false;
    }
    return true;                                        // unreachable
}
#endif

bool update_apply_file(const char *path, const char *to_version, bool at_boot) {
    bool is_dir = false; uint32_t size = 0;
    if (!storage_stat(path, &is_dir, &size) || size == 0) {
        out_err("No image at %s.", path);
        return false;
    }
    if (!storage_can_stage()) {
        out_err("This board runs a big-slot image: the firmware fills the flash an update is "
                "staged in, so it is updated from a computer only (rpc flash <file.uf2>, BOOTSEL).");
        return false;
    }
    if (size > storage_fw_slot_bytes()) {
        out_err("Image is %lu KB; the firmware slot is %lu KB.",
                (unsigned long)(size / 1024),
                (unsigned long)(storage_fw_slot_bytes() / 1024));
        return false;
    }

    // The staging slot is also the USB transfer area, and an image written over
    // a volume the host may still have mounted is the worst of both: a corrupt
    // filesystem AND a corrupt firmware image, with the update believing it
    // succeeded. So the area is given up deliberately, once, and the drive is
    // taken away from the host first.
    //
    // Not a warning to be dismissed — anything on the drive is gone, and
    // whoever put it there should be told rather than discovering it later.
    if (!at_boot && usbdrv_release_for_update()) {
        out_warn("The USB drive shares this space and has been cleared.");
        out_multi("  %sUnplug and replug after the update to get it back.%s",
                  C_GRAY, C_RESET);
    }

    // What goes in front of the image: nothing, except on an RP2350 still on the
    // old layout, which is moved onto partitions now. The table and a blank
    // slot 1 are staged before the image and the whole of it copied to the
    // start of flash below, so the board comes back up running from A.
    uint32_t prefix = 0;
    uint8_t *pfx = nullptr;
#if RPC_AB
    bool ab = storage_ab_part() >= 0;
    if (ab) {
        // The other partition is about to be written: whatever was kept there
        // is gone from this moment.
        update_ab_forget();
    } else if (!at_boot) {
        pfx = (uint8_t *)malloc(AB_TABLE_BYTES);
        if (!pfx) { out_err("Not enough memory to stage the partition table."); return false; }
        memset(pfx, 0xff, AB_TABLE_BYTES);
        memcpy(pfx, ab_pt_data, ab_pt_len < 4096 ? ab_pt_len : 4096);
        prefix = AB_TABLE_BYTES;
        out_info("This update also moves the board onto two firmware partitions (A/B).");
    }
    out_info(ab ? "Writing %lu KB into partition %c..." : "Staging %lu KB...",
             (unsigned long)(size / 1024), ab ? 'A' + (1 - storage_ab_part()) : 0);
#else
    const bool ab = false;
    out_info("Staging %lu KB...", (unsigned long)(size / 1024));
#endif
    uint32_t staged = storage_stage_file_ex(path, pfx, prefix, stage_progress, nullptr);
    free(pfx);
    out_progress_done();
    if (staged == size + prefix) staged = size;
    if (staged != size) {
        out_err("Could not stage the image (%lu of %lu bytes).",
                (unsigned long)staged, (unsigned long)size);
        return false;
    }

    // Verify what actually landed in the staging slot, by reading it back the
    // same way the copier will. Everything up to here could still be undone;
    // after this nothing can, so this is the last chance to find a problem.
    Sha256Ctx c; sha256_init(&c);
    sha256_update(&c, (const uint8_t *)storage_flash_ptr(storage_stage_offset() + prefix), staged);
    uint8_t d1[32]; sha256_final(&c, d1);

    // Stream the source file through the loader's positional reader rather
    // than adding another way to read a file.
    uint8_t *fbuf = (uint8_t *)malloc(4096);
    if (!fbuf) { out_err("Not enough memory to verify the staged image."); return false; }
    AppSource src{}; void *h = nullptr;
    if (!storage_open_source(path, &src, &h)) {
        free(fbuf);
        out_err("Could not reopen the image to verify it.");
        return false;
    }
    Sha256Ctx c2; sha256_init(&c2);
    uint32_t left = size, at = 0;
    bool readok = true;
    while (left && readok) {
        uint32_t n = left > 4096 ? 4096 : left;
        readok = src.read(src.ctx, at, fbuf, n) >= 0;
        if (readok) { sha256_update(&c2, fbuf, n); at += n; left -= n; }
    }
    storage_close_source(h);
    if (!readok) { free(fbuf); out_err("Could not read the image back."); return false; }
    uint8_t d2[32]; sha256_final(&c2, d2);
    if (memcmp(d1, d2, 32) != 0) {
        free(fbuf);
        out_err("The staged copy does not match the download. Nothing written.");
        return false;
    }
    if (!staged_fits_board(prefix, size, ab)) { free(fbuf); return false; }

    out_ok("Staged and verified.");

#if RPC_AB
    if (ab) { free(fbuf); return ab_switch_to_staged(path, size, to_version, at_boot); }
#endif

    // Keep a copy of what is running, so this update can be undone.
    //
    // HERE and not earlier, for space. The downloaded file is most of a
    // megabyte and so is the copy, and holding both at once needs one and a
    // half megabytes of a filesystem that may only have two. By this point the
    // slot holds a verified copy of the download, so the download itself is
    // redundant and can go — which leaves room for the rollback image in a
    // filesystem that could not have held both.
    //
    // Only the file this command downloaded is removed. `update from-file`
    // points at somebody's own image and deleting it would be theft.
    //
    // Skipped entirely on the rollback path: that IS a saved image being put
    // back, and capturing the broken firmware over it would trade a copy that
    // works for one that does not.
    //
    // OPT-IN since v2.0.680: the copy is the size of the firmware, 848 KB of a
    // Pico 2 W's 1792 KB filesystem, and it was taken on every update whether
    // or not anyone would ever roll back. `Update.Keep_Rollback` turns it on;
    // `update rollback --save` still saves one by hand. With it off, a copy left
    // by earlier firmware goes too: it no longer describes the version being
    // replaced, it only holds the space.
    if (!at_boot && strcmp(path, ROLLBACK_IMG) != 0) {
        if (!strcmp(path, IMAGE_PATH)) storage_remove(IMAGE_PATH);
        if (strcmp(reg_get("Update.Keep_Rollback", "false"), "true") == 0) {
            rollback_capture(/*announce*/true);
            out_blank();
        } else {
            RollbackInfo old{};
            bool is_dir = false; uint32_t sz = 0;
            bool had = rollback_read(&old) || (storage_stat(ROLLBACK_IMG, &is_dir, &sz) && sz);
            if (had) {
                rollback_forget();
                out_info("Removed the old firmware copy %s(%s); keeping one is off.%s",
                         C_GRAY, old.ver[0] ? old.ver : "unrecorded", C_RESET);
            }
            out_multi("  %sNo copy of this firmware is kept. 'settings' (Keep rollback) or%s", C_GRAY, C_RESET);
            out_multi("  %s'sudo update rollback --save' keeps one, if there is room.%s", C_GRAY, C_RESET);
            out_blank();
        }
    }

    // A note to the NEXT boot, written before anything is erased.
    //
    // The firmware write leaves the filesystem alone, so the registry is the
    // one thing guaranteed to survive it. Without this an update that works is
    // indistinguishable from one that did nothing: the device reboots, comes
    // back, and says nothing about why.
    //
    // Not written for a rollback, which has left its OWN note and means the
    // opposite thing. Writing both left the update keys set behind the rollback
    // keys, and the boot after the one that reported the rollback would cheerily
    // announce having been updated to the version it had just undone.
    if (strcmp(path, ROLLBACK_IMG) != 0) {
        reg_set("System.Update_From", RPC_OS_LONG);
        reg_set("System.Update_To", to_version ? to_version : "a local image");
        // Installing it on purpose withdraws the objection to it. Whoever typed
        // --force has been told and has decided, and leaving the note behind
        // would have the device arguing with them at every check afterwards.
        if (to_version && !strcmp(reg_get("System.Rollback_Refused", ""), to_version))
            reg_set("System.Rollback_Refused", "");
        persist_save_registry();
    }

    log_addf(LOG_K_WARN, "update: writing %lu bytes of firmware", (unsigned long)size);

    // Say plainly what is about to happen, because what it LOOKS like is a
    // crash.
    //
    // The write needs interrupts off from the first erase to the last program —
    // the vector table is in the flash being erased, so there is nowhere for an
    // interrupt to go. USB is an interrupt-driven device, so the serial
    // connection drops for the whole operation: no output, no echo, nothing.
    //
    // That is several seconds of a terminal that appears dead, and pulling the
    // plug during it leaves a half-written image and a board that needs
    // BOOTSEL. Which is exactly what happens if nobody warns you.
    out_blank();
    out_warn("The console will go SILENT for up to 30 seconds now.");
    out_multi("  That is normal: USB stops while flash is being written.");
    out_multi("  %sDo not unplug the device%s, however dead it looks.", C_BOLD, C_RESET);
    out_multi("  It reboots by itself when it finishes.");
    out_blank();
    for (int i = 3; i > 0; i--) {
        out_progress("Starting in", (uint64_t)(3 - i), 3);
        sleep_ms(600);
    }
    out_progress_done();
    // THIS RESTART IS ON PURPOSE, so the next boot must not report it as a
    // crash. Without this, the first thing anyone sees after their first
    // successful update is
    //
    //   [!] [Crash] Last run stopped while running 'shell' (pid 3, core 0)
    //       Command : update from-file ...
    //       Reached : app_main returned
    //
    // — a crash report, a stale phase left by some package, and a watchdog
    // notice, all describing an update that worked. `reboot` already had this
    // problem and this is the same fix: a crash detector that cries wolf on
    // every restart is how a real crash gets scrolled past.
    //
    // Before the write rather than after, because there is no after: the code
    // that would run it has been erased by then. The same goes for settings
    // still waiting to be written behind (core/persist.h).
    persist_flush();
    if (!at_boot) sshd_restart_notice();
    bb_note_clean_exit();
    kboot_expect_reboot();

    out_info("Writing firmware...");
    out_flush();
    sleep_ms(150);                     // let the serial buffer actually drain

    // Stop core 1 before touching flash.
    //
    // It is executing from flash, and XIP is unavailable while flash is being
    // erased — so it would fetch garbage the instant the erase began. That is
    // the same fault that corrupted the filesystem earlier in this project,
    // and here it corrupts the firmware instead: the write is left incomplete,
    // the image is invalid, and the boot ROM drops to USB.
    //
    // Reset rather than parked, since this function does not return.
    //
    // Skipped on the boot path, where core 1 has not been started yet: it is
    // still sitting in the boot ROM's wait loop, executing from ROM rather than
    // from the flash about to be erased, and there is nothing to stop.
    if (!at_boot && !sys_on_core0()) {
        // Nothing has been erased yet, so refusing here costs nothing.
        out_err("Could not move to core 0 to write the firmware. Nothing was written.");
        return false;
    }
    if (!at_boot) multicore_reset_core1();

    // And stop the watchdog. 695 KB is 174 sectors of erase and program, which
    // takes several seconds, and nothing feeds the watchdog while interrupts
    // are off. An 8 second timeout against a 5-9 second write is a reboot in
    // the middle of it.
    watchdog_disable();

    // fbuf becomes the copier's sector buffer: allocated HERE, because nothing
    // may allocate once the erase has begun.
    // Does not return: it reboots from inside, because the code that called it
    // no longer exists by the time it finishes.
    apply_staged(storage_stage_offset(), size + prefix, fbuf);
    return true;                       // unreachable
}

// --- a change of features, waiting for the reboot -----------------------------
//
// `features add|remove` (featurescmd.cpp) downloads the image with the chosen
// features and checks it, then leaves it at IMAGE_PATH with a note, and says to
// restart. `reboot` comes here first. Nothing is written over the firmware until
// then, and the write is the ordinary one above: into the other partition on
// RP2350 (the running firmware kept there when the new one is a later build),
// staged and copied over the firmware on RP2040. The flash layout does not
// depend on the features, so files and settings stay where they are.

void update_pending_set(const char *variant, const char *version, const char *sha256) {
    char rec[128];
    snprintf(rec, sizeof(rec), "%s,%s,%s", variant, version, sha256);
    reg_set(PENDING_KEY, rec);
    persist_save_registry();
}

static bool pending_parse(char *variant, unsigned vcap, char *version, unsigned vercap, char *sha, unsigned scap) {
    const char *rec = reg_get(PENDING_KEY, "");
    const char *a = strchr(rec, ','), *b = a ? strchr(a + 1, ',') : nullptr;
    if (!a || !b || a == rec) return false;
    snprintf(variant, vcap, "%.*s", (int)(a - rec), rec);
    snprintf(version, vercap, "%.*s", (int)(b - a - 1), a + 1);
    snprintf(sha, scap, "%s", b + 1);
    return true;
}

bool update_pending_get(char *variant, unsigned vcap, char *version, unsigned vercap) {
    char sha[72];
    if (!pending_parse(variant, vcap, version, vercap, sha, sizeof(sha))) return false;
    bool is_dir = false; uint32_t size = 0;
    return storage_stat(IMAGE_PATH, &is_dir, &size) && !is_dir && size;
}

void update_pending_cancel(void) {
    if (reg_get(PENDING_KEY, "")[0]) { reg_set(PENDING_KEY, ""); persist_save_registry(); }
    storage_remove(IMAGE_PATH);
}

void update_pending_apply(void) {
    if (!RPC_FEATURE_SWITCH) return;
    char variant[32], ver[32], sha[72];
    if (!pending_parse(variant, sizeof(variant), ver, sizeof(ver), sha, sizeof(sha))) return;
    // The image was checked against the release's SHA-256 when it was downloaded,
    // into /os, which only sudo can write; update_apply_file checks what it stages
    // against the file, and the chip and the board before anything is erased.
    bool is_dir = false; uint32_t size = 0;
    if (!storage_stat(IMAGE_PATH, &is_dir, &size) || is_dir || !size) {
        out_err("The %s image waiting to be installed is gone. Not installing it.", variant);
        update_pending_cancel();
        return;
    }
    out_info("Installing the %s image (%s) before restarting.", variant, ver);
    // The note stays until the new firmware has started and reported (below): a
    // write that never happens leaves it, and the next reboot tries again.
    update_apply_file(IMAGE_PATH, ver, /*at_boot*/false);
    // Back here only when it refused before writing anything.
    out_err("The new image was not installed; restarting into this one.");
    update_pending_cancel();
}

static int cmd_update(int argc, char **argv) {
    const char *sub = argc >= 2 ? argv[1] : "check";
    // The download may stop a running driver for its memory (drvpause.h): an
    // update that installs restarts the board, which starts it; anything else
    // starts it again when this returns.
    DriverPauseScope pause;

    if (!strcmp(sub, "check"))  return update_check(false);
    if (!strcmp(sub, "install") || !strcmp(sub, "online")) {
        // v1's spellings: --force/-f and --yes/-y, in either order.
        bool force = false, yes = false, unsigned_ok = false;
        const char *variant = "";
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--force") || !strcmp(argv[i], "-f")) force = true;
            else if (!strcmp(argv[i], "--yes") || !strcmp(argv[i], "-y")) yes = true;
            else if (!strcmp(argv[i], "--unsigned")) unsigned_ok = true;
            else if (!strcmp(argv[i], "--variant") && i + 1 < argc) variant = argv[++i];
            else { out_err("Unknown option: %s", argv[i]); return 1; }
        }
        update_set_variant(variant);
        int rc = update_online(force, yes, unsigned_ok);
        update_set_variant("");
        return rc;
    }
    if (!strcmp(sub, "rollback") || !strcmp(sub, "revert"))
        return rollback_command(argc, argv);

    // The system packages (core/sysapps.h): where they stand, and installing this
    // build's (all, or the ones named) from its release.
    if (!strcmp(sub, "system")) {
        if (argc < 3) return sysapps_status();
        if (strcmp(argv[2], "install") != 0) { help_usage("update"); return 1; }
        const char *names[8];
        int n = 0;
        bool unsigned_ok = false;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "--unsigned")) unsigned_ok = true;
            else if (n < 8) names[n++] = argv[i];
        }
        if (RPC_SYSAPPS_BUILTIN) return sysapps_status();
        return update_system_run(RPC_OS_BUILDVER, n ? names : nullptr, n, false, unsigned_ok) > 0 ? 0 : 1;
    }

    if (!strcmp(sub, "channel")) {
        // Read by anyone; set with sudo (core/perms.cpp).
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
        // --yes/-y answers the question, as `update online` takes it: a host tool
        // sending the image over the link runs this through EXEC, where nobody
        // is at a prompt to answer it. The path is the first other argument.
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
        out_multi("  A local file has no checksum to check it against.");
        if (!yes && !session_confirm("  Continue?")) return 0;
        return update_apply_file(file, nullptr, /*at_boot*/false) ? 0 : 1;
    }

    help_usage("update");          // the forms are help's (help.cpp)
    return 1;
}

// Called at boot. Reports a completed update once, then forgets it.
void update_report_boot(void) {
    // A rollback is reported the same way an update is, and takes precedence:
    // both keys can never be set at once, because applying either clears the
    // other before it writes.
    const char *back_to = reg_get("System.Rollback_To", "");
    if (back_to[0]) {
        const char *back_from = reg_get("System.Rollback_From", "");
        out_warn("Rolled back to %s.", back_to);
        out_multi("  %s did not start, so the saved copy was put back.",
                  back_from[0] ? back_from : "The previous firmware");
        out_multi("  Files and settings were not touched.");
        log_addf(LOG_K_WARN, "rollback: now running %s (was %s)",
                 RPC_OS_LONG, back_from);

        reg_set("System.Rollback_To", "");
        reg_set("System.Rollback_From", "");
        persist_save_registry();
        // Rollback_Refused deliberately survives this: it names the version that
        // failed, and this boot is the one that came back from it. It is cleared
        // by that version being installed again on purpose, and by nothing else.

        // The copy has been spent. Clearing it reclaims most of a megabyte, and
        // leaving it would mean the NEXT capture has to find room beside it.
        rollback_forget();
        storage_remove("/os/rollback.used");
        storage_remove(IMAGE_PATH);
        return;
    }

    const char *to = reg_get("System.Update_To", "");
    if (!to[0]) return;
    const char *from = reg_get("System.Update_From", "");

    // A change of features (`features add|remove`) is an update to an image of
    // another variant, often of the same version: said as what it was.
    // The image's file is gone by now (the write removes it); the note is not.
    if (RPC_FEATURE_SWITCH && reg_get(PENDING_KEY, "")[0]) {
        const char *running = features_standard() ? "standard" : features_variant();
        out_ok("Now running the %s image: %s.", running, features_list());
        if (strcmp(from, RPC_OS_LONG) != 0) out_multi("  Updated from %s on the way.", from[0] ? from : "an earlier build");
        out_multi("  Files and settings were kept. 'features' shows what this image has.");
        log_addf(LOG_K_OK, "features: now running the %s image (was %s)", running, from);
        reg_set(PENDING_KEY, "");
    } else {
        out_ok("Updated from %s to %s.", from[0] ? from : "an earlier build", to);
        out_multi("  Now running %s %s.", RPC_OS_LONG, RPC_OS_CODENAME);
        log_addf(LOG_K_OK, "update: now running %s (was %s)", RPC_OS_LONG, from);
    }

    reg_set("System.Update_To", "");
    reg_set("System.Update_From", "");
    persist_save_registry();

    // The downloaded image has done its job and is most of a megabyte.
    storage_remove(IMAGE_PATH);
    storage_remove(MANIFEST_PATH);
}

void update_register(void) {
    static const Command c{"update", "check for and apply a firmware update", cmd_update,
                           nullptr, LEVEL_ADMIN, FORMS_UPDATE};
    cmd_register(&c);
}
