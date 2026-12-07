#include "sbxladder.h"

SbxOutcome sbx_obtain(const SbxSteps *st) {
    if (st->try_alloc(st->ctx)) return SBX_BOXED;

    if (st->reclaim_pool && st->reclaim_pool(st->ctx) && st->try_alloc(st->ctx))
        return SBX_BOXED;

    if (st->evict_one) {
        for (int i = 0; i < SBX_MAX_EVICT; i++) {
            if (!st->evict_one(st->ctx)) break;
            if (st->try_alloc(st->ctx)) return SBX_BOXED;
        }
    }

    if (st->page_out) {
        for (int i = 0; i < SBX_MAX_PAGE; i++) {
            if (!st->page_out(st->ctx)) break;
            if (st->try_alloc(st->ctx)) return SBX_BOXED;
        }
    }

    // Out of ways to make room. Only a person may choose to go without.
    if (st->who_can_ask && st->who_can_ask(st->ctx) == SBX_ASK_PERSON &&
        st->ask && st->ask(st->ctx))
        return SBX_UNBOXED_ASKED;
    return SBX_REFUSED;
}

bool sbx_answer_is_yes(const char *s) {
    if (!s) return false;
    while (*s == ' ') s++;
    char w[4];
    int n = 0;
    while (*s && *s != ' ') {
        if (n >= 3) return false;
        char c = *s++;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        w[n++] = c;
    }
    while (*s == ' ') s++;
    if (*s) return false;
    w[n] = 0;
    return (n == 1 && w[0] == 'y') || (n == 3 && w[0] == 'y' && w[1] == 'e' && w[2] == 's');
}
