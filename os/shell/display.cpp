// The display (PACKAGES.md, "The display"): the fw_display_* calls, the console
// mirror, and the `display` command, around the one hub in core/disphub.
//
// Programs and the driver meet only in the hub, under g_lock. The console mirror
// listens to the console through a stdio driver of its own, which is console only by
// construction: an SSH or Bluetooth session's output never goes through stdio. What
// it hears goes into a small ring under a spin lock (stdio can be written from
// anywhere), and a task drains the ring into the hub ten times a second.
#include "command.h"
#include "out.h"
#include "task.h"
#include "lock.h"
#include "registry.h"
#include "persist.h"
#include "ptrcheck.h"
#include "../core/disphub.h"
#include "../core/framebuf.h"
#include "../include/rpc_app.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdio.h"
#include "pico/stdio/driver.h"
#include "hardware/sync.h"

bool link_in_progress(void);

static DispHub g_hub;
static RpcLock g_lock;

static bool alive(int pid) {
    const TaskInfo *t = task_find(pid);
    return t && t->state != TASK_FREE && t->state != TASK_DONE;
}

// --- pointers from packages --------------------------------------------------

static bool ok_r(const void *p, uint32_t n) {
    if (ptr_ok(task_app_mem_current(), p, n, PTR_READ)) return true;
    ptr_note_refusal();
    return false;
}
static bool ok_w(void *p, uint32_t n) {
    if (ptr_ok(task_app_mem_current(), p, n, PTR_WRITE)) return true;
    ptr_note_refusal();
    return false;
}

// --- the calls ---------------------------------------------------------------------

extern "C" int fw_display_info(FwDisplayInfo *info) {
    if (!ok_r(info, sizeof(unsigned))) return 0;
    unsigned sz = info->size;
    if (sz < offsetof(FwDisplayInfo, name) || !ok_w(info, sz)) return 0;
    LockGuard g(&g_lock);
    if (!dh_has_driver(&g_hub, alive)) return 0;
    info->width = g_hub.w;
    info->height = g_hub.h;
    info->format = g_hub.format;
    if (sz >= offsetof(FwDisplayInfo, name) + sizeof(info->name))
        snprintf(info->name, sizeof(info->name), "%s", g_hub.name);
    return 1;
}

extern "C" int fw_display_show(const FwFrameBuf *f) {
    if (!ok_r(f, sizeof(*f))) return -1;
    int w = f->w, h = f->h;
    if (w <= 0 || h <= 0 || w > 128 || h > 64) return -1;
    uint32_t bytes = (uint32_t)(w * ((h + 7) / 8));
    if (!ok_r(f->buf, bytes)) return -1;
    LockGuard g(&g_lock);
    return dh_show(&g_hub, task_self(), f->buf, w, h, alive);
}

extern "C" void fw_display_release(void) {
    LockGuard g(&g_lock);
    dh_release(&g_hub, task_self());
}

extern "C" int fw_display_control(int what, int value) {
    if (what != FW_DISPLAY_POWER && what != FW_DISPLAY_CONTRAST && what != FW_DISPLAY_INVERT) return 0;
    LockGuard g(&g_lock);
    return dh_control(&g_hub, what, value, alive);
}

extern "C" int fw_display_attach(const FwDisplayInfo *info) {
    if (!ok_r(info, sizeof(unsigned))) return -1;
    unsigned sz = info->size;
    if (sz < offsetof(FwDisplayInfo, name) || !ok_r(info, sz)) return -1;
    char name[DH_NAME_MAX] = "";
    if (sz >= offsetof(FwDisplayInfo, name) + sizeof(info->name))
        snprintf(name, sizeof(name), "%.*s", (int)sizeof(info->name) - 1, info->name);
    LockGuard g(&g_lock);
    return dh_attach(&g_hub, task_self(), info->width, info->height, info->format, name, alive);
}

extern "C" int fw_display_wait(FwFrameBuf *into, FwDisplayEvent *ev, unsigned timeout_ms) {
    if (!ok_r(into, sizeof(*into)) || !ok_r(ev, sizeof(unsigned))) return -1;
    if (ev->size < sizeof(FwDisplayEvent) || !ok_w(ev, sizeof(FwDisplayEvent))) return -1;
    int pid = task_self();
    uint32_t start = task_now_ms();
    for (;;) {
        int what = 0, value = 0, r;
        {
            LockGuard g(&g_lock);
            if (g_hub.driver != pid) return -1;
            uint32_t bytes = (uint32_t)(g_hub.w * ((g_hub.h + 7) / 8));
            if (into->w != g_hub.w || into->h != g_hub.h || !ok_w(into->buf, bytes)) return -1;
            r = dh_take(&g_hub, pid, into->buf, &what, &value);
        }
        if (r == 1) { ev->kind = FW_DISPLAY_EV_FRAME; ev->what = 0; ev->value = 0; return 1; }
        if (r == 2) { ev->kind = FW_DISPLAY_EV_CONTROL; ev->what = what; ev->value = value; return 1; }
        if (r < 0 || task_should_stop()) return -1;
        if (task_now_ms() - start >= timeout_ms) return 0;
        task_sleep_ms(5);
    }
}

extern "C" void fw_display_detach(void) {
    LockGuard g(&g_lock);
    dh_detach(&g_hub, task_self());
}

// --- the console mirror -----------------------------------------------------------

#define TEE_CAP 512u
static char          g_tee[TEE_CAP];
static volatile uint32_t g_tee_head, g_tee_tail;
static spin_lock_t  *g_tee_spin;
static volatile bool g_mirror_task;

// Whatever the console prints, while the mirror is on. Never waits: a full ring
// drops the oldest, since the screen only shows the last lines anyway.
static void tee_out(const char *buf, int len) {
    if (!g_hub.mirror || len <= 0 || !g_tee_spin) return;
    uint32_t save = spin_lock_blocking(g_tee_spin);
    for (int i = 0; i < len; i++) {
        g_tee[g_tee_head % TEE_CAP] = buf[i];
        g_tee_head++;
        if (g_tee_head - g_tee_tail > TEE_CAP) g_tee_tail = g_tee_head - TEE_CAP;
    }
    spin_unlock(g_tee_spin, save);
}

// Filled in at first use rather than with designated initialisers: the SDK's struct
// gains fields between versions, and only out_chars matters here.
static stdio_driver_t g_tee_driver;

static int mirror_task(void *) {
    char chunk[128];
    while (g_hub.mirror) {
        task_sleep_ms(100);
        for (;;) {
            uint32_t n = 0;
            uint32_t save = spin_lock_blocking(g_tee_spin);
            while (g_tee_tail != g_tee_head && n < sizeof(chunk)) chunk[n++] = g_tee[g_tee_tail++ % TEE_CAP];
            spin_unlock(g_tee_spin, save);
            if (!n) break;
            // Link mode's frames are for the program on the other end, not for a person.
            if (link_in_progress()) continue;
            LockGuard g(&g_lock);
            dh_console_put(&g_hub, chunk, n);
        }
        LockGuard g(&g_lock);
        dh_mirror_tick(&g_hub, alive);
    }
    g_mirror_task = false;
    return 0;
}

static bool mirror_set(bool on) {
    if (!g_tee_spin) {
        g_tee_spin = spin_lock_init(spin_lock_claim_unused(true));
        memset(&g_tee_driver, 0, sizeof(g_tee_driver));
        g_tee_driver.out_chars = tee_out;
    }
    if (on) {
        {
            LockGuard g(&g_lock);
            g_hub.mirror = true;
            g_hub.dirty = true;
        }
        stdio_set_driver_enabled(&g_tee_driver, true);
        if (!g_mirror_task) {
            g_mirror_task = true;
            if (task_spawn("display", "(kernel)", mirror_task, nullptr, TASK_STACK_DEF, AFFINITY_ANY) < 0) {
                g_mirror_task = false;
                LockGuard g(&g_lock);
                g_hub.mirror = false;
                return false;
            }
        }
    } else {
        stdio_set_driver_enabled(&g_tee_driver, false);
        LockGuard g(&g_lock);
        g_hub.mirror = false;
        // Whatever the mirror last drew stays until a program shows something; blank it.
        if (!g_hub.holder && dh_has_driver(&g_hub, alive)) {
            memset(g_hub.frame, 0, sizeof(g_hub.frame));
            g_hub.frame_new = true;
        }
    }
    return true;
}

void display_boot(void) {
    if (!strcmp(reg_get("Display.Console", "off"), "on")) mirror_set(true);
}

// --- `display` ------------------------------------------------------------------------

static void test_pattern(uint8_t *buf, int w, int h) {
    FrameBuf fb = { buf, w, h };
    fb_fill(&fb, 0);
    fb_rect(&fb, 0, 0, w, h, 1, 0);
    fb_text(&fb, "RPCortex", (w - fb_text_width("RPCortex")) / 2, h / 2 - 10, 1);
    fb_text(&fb, "display test", (w - fb_text_width("display test")) / 2, h / 2 + 2, 1);
}

static int cmd_display(int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "status")) {
        int holder; bool has; char name[DH_NAME_MAX]; int w, h; bool mirror;
        {
            LockGuard g(&g_lock);
            has = dh_has_driver(&g_hub, alive);
            holder = g_hub.holder && alive(g_hub.holder) ? g_hub.holder : 0;
            snprintf(name, sizeof(name), "%s", g_hub.name);
            w = g_hub.w; h = g_hub.h; mirror = g_hub.mirror;
        }
        out_info("Display");
        if (has) out_multi("  Driver    %s, %dx%d", name, w, h);
        else out_multi("  Driver    none (a driver package attaches one: 'pkg install oled', then 'oled start')");
        if (holder) {
            const TaskInfo *t = task_find(holder);
            out_multi("  Showing   %s (pid %d)", t ? t->name : "?", holder);
        } else {
            out_multi("  Showing   %s", mirror ? "the console" : "nothing");
        }
        out_multi("  Console   %s", mirror ? "on" : "off ('display console on' shows it when nothing else does)");
        return 0;
    }
    if (!strcmp(sub, "console")) {
        bool on = argc > 2 && !strcmp(argv[2], "on");
        bool off = argc > 2 && !strcmp(argv[2], "off");
        if (!on && !off) { out_err("Usage: display console on|off"); return 1; }
        reg_set("Display.Console", on ? "on" : "off");
        persist_save_dirty();
        if (!mirror_set(on)) { out_err("No room for the mirror's task."); return 1; }
        out_ok(on ? "The display shows the console when no program is using it. Kept across restarts."
                  : "The display no longer shows the console.");
        return 0;
    }
    if (!strcmp(sub, "test")) {
        static uint8_t buf[DH_FRAME_MAX];
        int w, h, r;
        {
            LockGuard g(&g_lock);
            if (!dh_has_driver(&g_hub, alive)) { out_err("No display driver is attached."); return 1; }
            w = g_hub.w; h = g_hub.h;
        }
        test_pattern(buf, w, h);
        { LockGuard g(&g_lock); r = dh_show(&g_hub, task_self(), buf, w, h, alive); }
        if (r == -2) { out_err("A program is using the display."); return 1; }
        out_ok("A box with 'RPCortex' in it, for three seconds.");
        task_sleep_ms(3000);
        LockGuard g(&g_lock);
        dh_release(&g_hub, task_self());
        return 0;
    }
    int what = -1, value = 0;
    if (!strcmp(sub, "on"))  { what = FW_DISPLAY_POWER; value = 1; }
    if (!strcmp(sub, "off")) { what = FW_DISPLAY_POWER; value = 0; }
    if (!strcmp(sub, "contrast") && argc > 2) {
        what = FW_DISPLAY_CONTRAST;
        value = 0;
        for (const char *p = argv[2]; *p; p++) { if (*p < '0' || *p > '9') { what = -1; break; } value = value * 10 + (*p - '0'); }
        if (value > 255) value = 255;
    }
    if (!strcmp(sub, "invert") && argc > 2) { what = FW_DISPLAY_INVERT; value = !strcmp(argv[2], "on"); }
    if (what >= 0) {
        int r;
        { LockGuard g(&g_lock); r = dh_control(&g_hub, what, value, alive); }
        if (!r) { out_err("No display driver is attached."); return 1; }
        return 0;
    }
    out_multi("Usage:");
    out_multi("  display                    the driver, and what it is showing");
    out_multi("  display console on|off     show the console's last lines when no program is");
    out_multi("  display test               a pattern for three seconds");
    out_multi("  display on|off             the panel's power");
    out_multi("  display contrast 0-255 | invert on|off");
    return 1;
}

void display_register(void) {
    static const Command c{"display", "the display: which driver, the console on it, test", cmd_display, nullptr};
    cmd_register(&c);
}
