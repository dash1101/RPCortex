// Swap.Auto without page files: the stand-in for swappage.cpp in an image
// without `tabs`. Nothing there marks memory PAGEABLE (a background tab is the
// only thing that does), so the one rung left is dropping a cache: an idle
// full-screen app's last frame, which its next frame redraws. No file is
// written, so none of the page file code (or its flash) is in the image.
#include "lock.h"
#include "kernel.h"
#include "task.h"
#include "../core/pager.h"
#include "../core/autoswap.h"
#include "swap.h"

void swappage_boot(void) {}
bool swappage_writes(void) { return false; }
void swappage_status(void) {}
void swap_housekeep(void) {}
void swap_helper(bool) {}
void swap_helper_tick(void) {}

bool swap_make_room_step(void) {
    Pager *pg = heap_pager();
    if (!pg || task_crit_active()) return false;
    bool disc = false;
    uint32_t bytes = 0;
    int id = pager_pick(pg, AS_MIN_IDLE_MS, 0, &disc, &bytes);
    return id && disc && pager_discard(pg, id) != 0;
}

// Nothing is ever paged out here: a block is in RAM, or was a dropped cache.
int swap_page_in(int id) {
    int st = heap_mh_state(id);
    return st == HEAP_MH_RESIDENT || st == HEAP_MH_OUT || !id ? 1 : -1;
}
