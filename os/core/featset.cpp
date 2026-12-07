// The features table on the device. See featset.h.
#include "featset.h"

#include <string.h>

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static bool same_word(const char *a, size_t an, const char *b) {
    if (strlen(b) != an) return false;
    for (size_t i = 0; i < an; i++)
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i])) return false;
    return true;
}

// Whether `word` (an words long) is one of the space-separated names in `list`.
static bool in_list(const char *word, size_t wn, const char *list) {
    const char *p = list;
    while (p && *p) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if (e > p && (size_t)(e - p) == wn) {
            size_t i = 0;
            while (i < wn && lower((unsigned char)p[i]) == lower((unsigned char)word[i])) i++;
            if (i == wn) return true;
        }
        p = e;
    }
    return false;
}

int featset_find(const FeatTable *t, const char *name) {
    if (!t || !name || !*name) return -1;
    size_t n = strlen(name);
    for (int i = 0; i < t->n; i++)
        if (same_word(name, n, t->rows[i].name)) return i;
    for (int i = 0; i < t->n; i++)
        if (in_list(name, n, t->rows[i].aliases)) return i;
    return -1;
}

static FeatMask mask_of(const FeatTable *t, int which) {
    FeatMask m = 0;
    for (int i = 0; i < t->n; i++) {
        const FeatRow &r = t->rows[i];
        uint8_t v = which == 0 ? r.std : which == 1 ? r.in : r.can;
        if (v) m |= (FeatMask)(1u << i);
    }
    return m;
}

FeatMask featset_std(const FeatTable *t) { return mask_of(t, 0); }
FeatMask featset_in(const FeatTable *t)  { return mask_of(t, 1); }
FeatMask featset_can(const FeatTable *t) { return mask_of(t, 2); }

FeatMask featset_add(const FeatTable *t, FeatMask m, int i) {
    if (i < 0 || i >= t->n) return m;
    // The table is in dependency order, so one pass from the top would do; a
    // fixed point does not rely on it.
    FeatMask want = m | (FeatMask)(1u << i);
    bool grew = true;
    while (grew) {
        grew = false;
        for (int k = 0; k < t->n; k++)
            if ((want & (1u << k)) && (want | t->rows[k].needs) != want) {
                want |= t->rows[k].needs;    
                grew = true;
            }
    }
    return want;
}

FeatMask featset_remove(const FeatTable *t, FeatMask m, int i) {
    if (i < 0 || i >= t->n) return m;
    FeatMask out = m & (FeatMask)~(1u << i);
    bool shrank = true;
    while (shrank) {
        shrank = false;
        for (int k = 0; k < t->n; k++)
            if ((out & (1u << k)) && (out & t->rows[k].needs) != t->rows[k].needs) {
                out &= (FeatMask)~(1u << k);
                shrank = true;
            }
    }
    return out;
}

bool featset_valid(const FeatTable *t, FeatMask m) {
    if (m & ~featset_can(t)) return false;
    for (int k = 0; k < t->n; k++)
        if ((m & (1u << k)) && (m & t->rows[k].needs) != t->rows[k].needs) return false;
    return true;
}

// As features.py variant(): for each feature in table order, "no<tag>" when the
// standard image has it and `m` does not (unless what it needs is gone too: that
// one is already named), "<tag>" when `m` adds it (unless another added feature
// needs it: that one says so).
bool featset_tag(const FeatTable *t, FeatMask m, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    FeatMask std = featset_std(t);
    size_t len = 0;
    for (int i = 0; i < t->n; i++) {
        const FeatRow &r = t->rows[i];
        FeatMask bit = (FeatMask)(1u << i);
        const char *pre = nullptr;
        if ((std & bit) && !(m & bit)) {
            if ((m & r.needs) != r.needs) continue;
            pre = "no";
        } else if ((m & bit) && !(std & bit)) {
            bool needed = false;
            for (int g = 0; g < t->n; g++) {
                FeatMask gb = (FeatMask)(1u << g);
                if ((m & gb) && !(std & gb) && (t->rows[g].needs & bit)) { needed = true; break; }
            }
            if (needed) continue;
            pre = "";
        } else {
            continue;
        }
        size_t need = (len ? 1 : 0) + strlen(pre) + strlen(r.tag);
        if (len + need + 1 > cap) { out[0] = 0; return false; }
        if (len) out[len++] = '-';
        strcpy(out + len, pre);
        len += strlen(pre);
        strcpy(out + len, r.tag);
        len += strlen(r.tag);
    }
    return true;
}

static int find_tag(const FeatTable *t, const char *w, size_t wn) {
    for (int i = 0; i < t->n; i++)
        if (strlen(t->rows[i].tag) == wn && strncmp(t->rows[i].tag, w, wn) == 0) return i;
    return -1;
}

bool featset_parse(const FeatTable *t, const char *tag, FeatMask *out) {
    if (!t || !tag || !out) return false;
    FeatMask m = featset_std(t);
    if (!strcmp(tag, "standard")) { *out = m; return true; }
    const char *p = tag;
    while (*p) {
        const char *e = strchr(p, '-');
        size_t wn = e ? (size_t)(e - p) : strlen(p);
        if (!wn) return false;
        // "no" and a tag takes a feature out. No tag begins with "no" (featset_test
        // checks), so the two readings cannot both match.
        int i = -1;
        if (wn > 2 && p[0] == 'n' && p[1] == 'o' && (i = find_tag(t, p + 2, wn - 2)) >= 0) {
            m = featset_remove(t, m, i);
        } else if ((i = find_tag(t, p, wn)) >= 0) {
            m = featset_add(t, m, i);
        } else {
            return false;
        }
        p += wn;
        if (*p == '-') p++;
    }
    if (!featset_valid(t, m)) return false;
    *out = m;
    return true;
}

int featset_count(FeatMask m) {
    int n = 0;
    for (; m; m &= (FeatMask)(m - 1)) n++;
    return n;
}

int featset_pick(const FeatMask *cands, int n, FeatMask want, FeatMask forbid, FeatMask *extra) {
    int best = -1, best_extra = 99;
    for (int i = 0; i < n; i++) {
        FeatMask c = cands[i];
        if ((c & want) != want || (c & forbid)) continue;
        int x = featset_count((FeatMask)(c & ~want));
        if (x < best_extra) { best = i; best_extra = x; }
    }
    if (best >= 0 && extra) *extra = (FeatMask)(cands[best] & ~want);
    return best;
}

int featset_pick_nearest(const FeatMask *cands, int n, FeatMask want, FeatMask core,
                         FeatMask forbid, FeatMask *dropped, FeatMask *extra) {
    int best = -1, best_drop = 99, best_extra = 99;
    for (int i = 0; i < n; i++) {
        FeatMask c = cands[i];
        if ((c & core) != core || (c & forbid)) continue;
        int d = featset_count((FeatMask)(want & ~c)), x = featset_count((FeatMask)(c & ~want));
        if (d < best_drop || (d == best_drop && x < best_extra)) { best = i; best_drop = d; best_extra = x; }
    }
    if (best >= 0) {
        if (dropped) *dropped = (FeatMask)(want & ~cands[best]);
        if (extra) *extra = (FeatMask)(cands[best] & ~want);
    }
    return best;
}
