#include "pkgcache.h"

bool cache_may_keep(const CacheMem *m, uint32_t bytes) {
    if (!m || !m->heap_total) return false;
    if (m->cached_count >= CACHE_MAX_PKGS) return false;
    if ((uint64_t)m->cached_bytes + bytes > m->heap_total / CACHE_SHARE_DIV) return false;
    if (m->heap_free < m->heap_total / CACHE_KEEP_FREE_DIV) return false;
    if (m->heap_largest < m->heap_total / CACHE_KEEP_LARGEST_DIV) return false;
    return true;
}

bool cache_could_keep(uint32_t heap_total, uint32_t bytes) {
    return heap_total && bytes <= heap_total / CACHE_SHARE_DIV;
}

bool cache_must_trim(const CacheMem *m) {
    if (!m || !m->cached_count) return false;
    if (!m->heap_total) return true;
    if (m->cached_count > CACHE_MAX_PKGS) return true;
    if (m->cached_bytes > m->heap_total / CACHE_SHARE_DIV) return true;
    if (m->heap_free < m->heap_total / CACHE_TRIM_FREE_DIV) return true;
    if (m->heap_largest < m->heap_total / CACHE_TRIM_LARGEST_DIV) return true;
    return false;
}

uint32_t cache_snapshot_len(const uint8_t *p, uint32_t n) {
    if (!p) return 0;
    while (n && p[n - 1] == 0) n--;
    return n;
}
