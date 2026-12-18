// core/drvpstate: see drvpstate.h.
#include "drvpstate.h"

#include <string.h>

void dps_init(DrvPauseState *s) {
    memset(s, 0, sizeof(*s));
    s->owner = -1;
}

void dps_begin(DrvPauseState *s, int self) {
    if (s->depth > 0 && s->owner != self) return;
    if (s->depth++ == 0) { s->owner = self; s->n = 0; }
}

bool dps_may_pause(const DrvPauseState *s, int self) {
    return s->depth > 0 && s->owner == self && s->n < DPS_MAX;
}

bool dps_has(const DrvPauseState *s, const char *name) {
    size_t k = strlen(name);
    for (int i = 0; i < s->n; i++)
        if (!strncmp(s->entry[i], name, k) && (s->entry[i][k] == ' ' || s->entry[i][k] == 0)) return true;
    return false;
}

bool dps_add(DrvPauseState *s, const char *entry) {
    if (s->n >= DPS_MAX || strlen(entry) >= DPS_ENTRY) return false;
    strcpy(s->entry[s->n++], entry);
    return true;
}

bool dps_end(DrvPauseState *s, int self) {
    if (s->depth == 0 || s->owner != self) return false;
    if (--s->depth > 0) return false;
    s->owner = -1;
    return true;
}

void dps_clear(DrvPauseState *s) { s->n = 0; }
