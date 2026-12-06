#include "residency.h"

// Everything below starts from the same two refusals: a package somebody is
// using is never unloaded, and neither is one whose commands could not be
// remembered (it would simply vanish from the shell). After that the flags
// decide how soon. A package with no commands at all is only loaded because a
// task of its was running; once that has ended there is nothing left to keep.

bool res_evictable(const ResState *s) {
    return s && !s->resident_flag && !s->in_use && (s->can_reload || !s->has_commands);
}

bool res_after_use(const ResState *s) {
    return res_evictable(s) && s->on_demand_flag;
}

bool res_idle_due(const ResState *s, uint32_t now_ms) {
    if (!res_evictable(s) || s->cached) return false;
    if (s->on_demand_flag || !s->has_commands) return true;   // due now
    return (uint32_t)(now_ms - s->last_used_ms) >= RES_IDLE_MS;
}

int res_pick_victim(const ResState *s, int n, uint32_t now_ms) {
    int best = -1;
    uint32_t best_age = 0;
    for (int i = 0; i < n; i++) {
        if (!res_evictable(&s[i])) continue;
        uint32_t age = now_ms - s[i].last_used_ms;
        if (best < 0 || age > best_age ||
            (age == best_age && s[i].bytes > s[best].bytes)) {
            best = i;
            best_age = age;
        }
    }
    return best;
}
