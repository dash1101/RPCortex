// Swap.Auto without page files: the stand-in for swappage.cpp in an image
// without `tabs` (the Pico and Pico W). Nothing there marks memory PAGEABLE (a
// background tab is the only thing that does), so the one rung left is dropping
// a cache: an idle full-screen app's last frame, which its next frame redraws.
// Nothing is written, no swap file is started for a package, and none of that
// code (or its flash) is in the image.
#include "out.h"
#include "kernel.h"
#include "task.h"
#include "../core/autoswap.h"
#include "swap.h"

static uint32_t g_drops, g_drop_kb;

void swappage_boot(void) {}
void swappage_vm_start(uint32_t) {}
void swap_housekeep(void) {}
void swap_helper(bool) {}
void swap_helper_tick(void) {}

void swappage_totals(SwapTotals *o) {
    o->discards = g_drops;
    o->discard_kb = g_drop_kb;
}

void swappage_status(void) {
    out_multi("  Auto      %s (no tabs: %u app frames, %u KB, dropped)",
              swap_auto_on() ? "on" : "off", (unsigned)g_drops, (unsigned)g_drop_kb);
}

bool swap_make_room_step(void) {
    if (task_crit_active()) return false;
    uint32_t n = heap_mh_discard_idle(AS_MIN_IDLE_MS);
    if (!n) return false;
    g_drops++;
    g_drop_kb += (n + 1023u) / 1024u;
    return true;
}

// Nothing is ever paged out here (and its one caller, tabs, is not in such an
// image): a block is in RAM, or was a dropped cache its owner reallocates.
int swap_page_in(int) { return 1; }
