#include "latency.h"

#include <string.h>

// Two small sorted lists, longest first. Written only from the scheduler with
// its lock held, so the two cores never write at once; a reader (ps -s) may see
// a list mid-update and print one odd line, which is acceptable for a report.
static LatEvent g_list[2][LAT_KEEP];

static void copy(char *dst, unsigned cap, const char *src) {
    unsigned n = 0;
    if (src) while (n + 1 < cap && src[n]) { dst[n] = src[n]; n++; }
    dst[n] = 0;
}

void lat_note(LatKind kind, uint8_t core, const char *who, const char *other,
              const char *what, uint32_t us, uint32_t at_ms) {
    if (kind != LAT_SLICE && kind != LAT_WAIT) return;
    if (!us || !who) return;
    LatEvent *l = g_list[kind];

    // Already listed under this name: keep only the longer of the two.
    int at = -1;
    for (int i = 0; i < LAT_KEEP; i++)
        if (l[i].us && !strncmp(l[i].who, who, LAT_NAME_MAX - 1)) { at = i; break; }
    if (at >= 0) {
        if (us <= l[at].us) return;
        // Take it out; it goes back in below at its new place.
        for (int i = at; i + 1 < LAT_KEEP; i++) l[i] = l[i + 1];
        memset(&l[LAT_KEEP - 1], 0, sizeof(l[0]));
    }

    int pos = LAT_KEEP;
    for (int i = 0; i < LAT_KEEP; i++)
        if (us > l[i].us) { pos = i; break; }
    if (pos >= LAT_KEEP) return;
    for (int i = LAT_KEEP - 1; i > pos; i--) l[i] = l[i - 1];
    LatEvent *e = &l[pos];
    e->us = us;
    e->at_ms = at_ms;
    e->core = core;
    copy(e->who, sizeof(e->who), who);
    copy(e->other, sizeof(e->other), other);
    copy(e->what, sizeof(e->what), what);
}

const LatEvent *lat_at(LatKind kind, unsigned i) {
    if ((kind != LAT_SLICE && kind != LAT_WAIT) || i >= LAT_KEEP) return nullptr;
    return g_list[kind][i].us ? &g_list[kind][i] : nullptr;
}

void lat_reset(void) { memset(g_list, 0, sizeof(g_list)); }
