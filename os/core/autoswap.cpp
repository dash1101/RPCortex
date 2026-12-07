// Swap.Auto's rules. See autoswap.h.
#include "autoswap.h"

AsWhy as_may_discard(const AsGate *g) {
    return g->locks_held ? AS_LOCKED : AS_OK;
}

AsWhy as_may_page_out(const AsGate *g) {
    if (!g->enabled) return AS_OFF;
    if (g->locks_held) return AS_LOCKED;
    if (g->stack_left < AS_STACK_NEED) return AS_STACK;
    if (g->sinks_open) return AS_FILLING;
    // The file's blocks, rounded up, and one for the metadata the commit costs.
    uint64_t need = ((uint64_t)g->bytes + 4095u) / 4096u * 4096u + 4096u;
    if ((uint64_t)g->fs_free < need + as_floor(g->fs_total)) return AS_NO_ROOM;
    return AS_OK;
}

const char *as_why_str(AsWhy w) {
    switch (w) {
    case AS_OK:      return "ready";
    case AS_OFF:     return "Swap.Auto is off";
    case AS_LOCKED:  return "the task short of memory holds a lock";
    case AS_STACK:   return "too little stack where memory ran short";
    case AS_FILLING: return "a file is being written (a download)";
    case AS_NO_ROOM: return "not enough free storage";
    case AS_WEAR:    return "the flash wear budget is spent for now";
    }
    return "?";
}

uint32_t as_floor(uint32_t fs_total) {
    uint32_t f = fs_total / 32u;
    return f > 32u * 1024u ? f : 32u * 1024u;
}

uint32_t as_warn_level(uint32_t fs_total) { return 2u * as_floor(fs_total); }

uint32_t as_rate_per_hour(uint32_t free_blocks) {
    uint64_t r = (uint64_t)free_blocks * AS_ENDURANCE * 4096u / ((uint64_t)AS_LIFE_HOURS * AS_ERASES_PER_BLOCK);
    return r > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)r;
}

void as_budget_init(AsBudget *b, uint32_t free_blocks, uint32_t now_ms) {
    uint32_t spent = b->ready ? b->spent_total_kb : 0;
    b->rate = as_rate_per_hour(free_blocks);
    b->cap = b->rate > AS_BURST_MIN ? b->rate : AS_BURST_MIN;
    b->tokens = b->cap;
    b->last_ms = now_ms;
    b->spent_total_kb = spent;
    b->ready = true;
}

void as_budget_refill(AsBudget *b, uint32_t now_ms) {
    uint32_t dt = now_ms - b->last_ms;            // wrap-safe
    // Whole tokens only, and the time they stand for is what is used up, so a
    // caller asking every millisecond still gets the full rate.
    uint64_t add = (uint64_t)b->rate * dt / 3600000u;
    if (!add) return;
    uint64_t used_ms = add * 3600000u / (b->rate ? b->rate : 1);
    b->last_ms += (uint32_t)(used_ms ? used_ms : dt);
    uint64_t t = (uint64_t)b->tokens + add;
    b->tokens = t > b->cap ? b->cap : (uint32_t)t;
}

bool as_budget_take(AsBudget *b, uint32_t bytes, uint32_t now_ms) {
    as_budget_refill(b, now_ms);
    if (bytes > b->tokens) return false;
    b->tokens -= bytes;
    b->spent_total_kb += (bytes + 1023u) / 1024u;
    return true;
}
