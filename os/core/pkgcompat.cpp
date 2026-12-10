#include "pkgcompat.h"

#include <string.h>
#include <stdio.h>

bool pkgcompat_parse_abi(const char *s, int *major, int *minor) {
    if (!s || *s < '0' || *s > '9') return false;
    int a = 0, b = 0;
    while (*s >= '0' && *s <= '9') { a = a * 10 + (*s - '0'); if (a > 9999) return false; s++; }
    if (*s++ != '.') return false;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') { b = b * 10 + (*s - '0'); if (b > 9999) return false; s++; }
    if (*s) return false;
    *major = a; *minor = b;
    return true;
}

// Is `name` (n bytes) one of the words in `list`?
static bool has_word(const char *list, const char *name, size_t n) {
    if (!list || !n) return false;
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        const char *w = p;
        while (*p && *p != ' ' && *p != ',') p++;
        if ((size_t)(p - w) == n && !strncmp(w, name, n)) return true;
    }
    return false;
}

static void put(char *what, size_t cap, const char *s, size_t n) {
    if (!what || !cap) return;
    if (n >= cap) n = cap - 1;
    memcpy(what, s, n);
    what[n] = 0;
}

PkgCompat pkgcompat_check(const RepoEntry *e, bool base_picked, const PkgHost *h,
                          char *what, size_t cap) {
    if (what && cap) what[0] = 0;
    if (!e || !h) return PKGCOMPAT_OK;

    if (e->minos[0] && h->os && repo_version_cmp(e->minos, h->os) > 0) {
        put(what, cap, e->minos, strlen(e->minos));
        return PKGCOMPAT_NEEDS_OS;
    }

    int ma, mi;
    if (base_picked && pkgcompat_parse_abi(e->abi, &ma, &mi) &&
        (ma != h->api_major || mi > h->api_minor)) {
        put(what, cap, e->abi, strlen(e->abi));
        return PKGCOMPAT_NEEDS_API;
    }

    const char *p = e->needs;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        const char *w = p;
        while (*p && *p != ' ' && *p != ',') p++;
        size_t n = (size_t)(p - w);
        if (n && !has_word(h->features, w, n)) {
            put(what, cap, w, n);
            return PKGCOMPAT_NEEDS_FEATURE;
        }
    }
    return PKGCOMPAT_OK;
}

int repo_index_format(const char *buf, unsigned long len) {
    if (!buf) return 0;
    const char *end = buf + len;
    // Top level only: stop where the package list starts, so a "format" inside
    // an entry (or a description that mentions one) is never read as the index's.
    for (const char *p = buf; p + 8 < end; p++) {
        if (*p != '"') continue;
        if (p + 10 < end && !strncmp(p, "\"packages\"", 10)) return 0;
        if (strncmp(p, "\"format\"", 8)) continue;
        const char *q = p + 8;
        while (q < end && (*q == ' ' || *q == ':')) q++;
        int v = 0, digits = 0;
        while (q < end && *q >= '0' && *q <= '9' && digits < 6) { v = v * 10 + (*q - '0'); q++; digits++; }
        return digits ? v : 0;
    }
    return 0;
}
