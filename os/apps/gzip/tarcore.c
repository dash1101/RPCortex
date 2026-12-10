// tar archives (tarcore.h).
#include "tarcore.h"
#include <string.h>

static void octal(char *dst, unsigned width, uint32_t v) {
    // width-1 digits, then NUL, as ustar asks.
    dst[width - 1] = 0;
    for (int i = (int)width - 2; i >= 0; i--) { dst[i] = (char)('0' + (v & 7)); v >>= 3; }
}

static uint32_t parse_octal(const uint8_t *p, unsigned width) {
    // GNU base-256 for sizes past 8 GB: not a size this side can hold anyway.
    if (p[0] & 0x80) return 0xFFFFFFFFu;
    uint32_t v = 0;
    unsigned i = 0;
    while (i < width && (p[i] == ' ' || p[i] == 0)) i++;
    for (; i < width && p[i] >= '0' && p[i] <= '7'; i++) v = (v << 3) | (uint32_t)(p[i] - '0');
    return v;
}

static uint32_t checksum(const uint8_t *blk) {
    uint32_t sum = 0;
    for (unsigned i = 0; i < TAR_BLOCK; i++) sum += (i >= 148 && i < 156) ? ' ' : blk[i];
    return sum;
}

int tar_header(uint8_t blk[TAR_BLOCK], const char *name, uint32_t size, int is_dir, uint32_t mtime) {
    memset(blk, 0, TAR_BLOCK);
    char full[TAR_NAME_MAX + 2];
    size_t n = strlen(name);
    if (n == 0 || n + 1 >= sizeof(full)) return 0;
    memcpy(full, name, n + 1);
    if (is_dir && full[n - 1] != '/') { full[n++] = '/'; full[n] = 0; }

    if (n <= 100) {
        memcpy(blk, full, n);
    } else {
        // prefix '/' name: the split must leave name at most 100 and prefix at most 155.
        int split = -1;
        for (int i = (int)n - 1; i > 0; i--) {
            if (full[i] == '/' && n - (size_t)i - 1 <= 100 && (size_t)i <= 155 && n - (size_t)i - 1 > 0) { split = i; break; }
        }
        if (split < 0) return 0;
        memcpy(blk + 345, full, (size_t)split);
        memcpy(blk, full + split + 1, n - (size_t)split - 1);
    }
    octal((char *)blk + 100, 8, is_dir ? 0755 : 0644);
    octal((char *)blk + 108, 8, 0);
    octal((char *)blk + 116, 8, 0);
    octal((char *)blk + 124, 12, is_dir ? 0 : size);
    octal((char *)blk + 136, 12, mtime);
    blk[156] = is_dir ? '5' : '0';
    memcpy(blk + 257, "ustar", 6);
    memcpy(blk + 263, "00", 2);
    memcpy(blk + 265, "root", 4);
    memcpy(blk + 297, "root", 4);
    uint32_t sum = checksum(blk);
    octal((char *)blk + 148, 7, sum);   // six digits, NUL, then a space
    blk[155] = ' ';
    return 1;
}

int tar_safe_name(const char *in, char *out, unsigned cap) {
    unsigned o = 0;
    const char *p = in;
    while (*p) {
        while (*p == '/') p++;
        const char *s = p;
        while (*p && *p != '/') p++;
        unsigned len = (unsigned)(p - s);
        if (len == 0) break;
        if (len == 1 && s[0] == '.') continue;
        if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
        if (o + (o ? 1 : 0) + len + 1 > cap) return 0;
        if (o) out[o++] = '/';
        memcpy(out + o, s, len);
        o += len;
    }
    if (!o) return 0;
    out[o] = 0;
    return 1;
}

void tarx_init(tarx_t *t, const TarSink *sink) {
    memset(t, 0, sizeof(*t));
    t->sink = *sink;
}

// A pax record set: "len key=value\n" ... ; keep path=.
static void pax_path(tarx_t *t) {
    const char *p = t->longname, *end = t->longname + t->lnlen;
    while (p < end) {
        const char *sp = p;
        unsigned len = 0;
        while (sp < end && *sp >= '0' && *sp <= '9') len = len * 10 + (unsigned)(*sp++ - '0');
        if (!len || sp >= end || *sp != ' ' || p + len > end) return;
        const char *kv = sp + 1, *rec_end = p + len;
        if (rec_end - kv > 5 && !memcmp(kv, "path=", 5)) {
            unsigned vlen = (unsigned)(rec_end - (kv + 5) - 1);      // without the '\n'
            if (vlen < sizeof(t->pending)) { memcpy(t->pending, kv + 5, vlen); t->pending[vlen] = 0; }
        }
        p = rec_end;
    }
}

static int header_done(tarx_t *t) {
    const uint8_t *h = t->hdr;
    int zero = 1;
    for (unsigned i = 0; i < TAR_BLOCK; i++) if (h[i]) { zero = 0; break; }
    if (zero) { if (++t->zeros >= 2) t->ended = 1; return 1; }
    t->zeros = 0;
    if (parse_octal(h + 148, 8) != checksum(h)) { t->error = TAR_E_CHECKSUM; return 0; }

    uint32_t size = parse_octal(h + 124, 12);
    char type = (char)h[156];
    t->left = size;
    t->pad = (TAR_BLOCK - size % TAR_BLOCK) % TAR_BLOCK;
    t->want = 0;
    t->special = 0;

    if (type == 'L' || type == 'x') {          // a name for the next entry
        t->special = type;
        t->lnlen = 0;
        return 1;
    }
    if (type == 'g') return 1;                  // global pax: nothing this side uses

    char name[TAR_NAME_MAX];
    if (t->pending[0]) {
        strncpy(name, t->pending, sizeof(name) - 1); name[sizeof(name) - 1] = 0;
        t->pending[0] = 0;
    } else {
        unsigned o = 0;
        if (!memcmp(h + 257, "ustar", 5) && h[345]) {
            while (o < 155 && h[345 + o] && o < sizeof(name) - 2) { name[o] = (char)h[345 + o]; o++; }
            name[o++] = '/';
        }
        for (unsigned i = 0; i < 100 && h[i] && o < sizeof(name) - 1; i++) name[o++] = (char)h[i];
        name[o] = 0;
    }
    size_t nl = strlen(name);
    int kind = (type == '5' || (nl && name[nl - 1] == '/')) ? TAR_DIR
             : (type == '0' || type == 0 || type == '7') ? TAR_FILE : TAR_OTHER;
    if (kind == TAR_DIR) t->left = 0, t->pad = 0;
    t->want = t->sink.entry(t->sink.ctx, name, kind == TAR_FILE ? size : 0, kind) && kind == TAR_FILE;
    if (t->left == 0 && t->want) {
        t->want = 0;
        if (!t->sink.done(t->sink.ctx)) { t->error = TAR_E_STOPPED; return 0; }
    }
    return 1;
}

int tarx_feed(tarx_t *t, const uint8_t *buf, uint32_t len) {
    while (len && !t->error && !t->ended) {
        if (t->left) {
            uint32_t n = len < t->left ? len : t->left;
            if (t->special) {
                for (uint32_t i = 0; i < n; i++) if (t->lnlen < sizeof(t->longname) - 1) t->longname[t->lnlen++] = (char)buf[i];
            } else if (t->want && !t->sink.data(t->sink.ctx, buf, n)) {
                t->error = TAR_E_STOPPED; return 0;
            }
            buf += n; len -= n; t->left -= n;
            if (!t->left) {
                if (t->special == 'L') {
                    t->longname[t->lnlen] = 0;
                    strncpy(t->pending, t->longname, sizeof(t->pending) - 1);
                    t->pending[sizeof(t->pending) - 1] = 0;
                } else if (t->special == 'x') {
                    t->longname[t->lnlen] = 0;
                    pax_path(t);
                } else if (t->want) {
                    t->want = 0;
                    if (!t->sink.done(t->sink.ctx)) { t->error = TAR_E_STOPPED; return 0; }
                }
                t->special = 0;
            }
            continue;
        }
        if (t->pad) {
            uint32_t n = len < t->pad ? len : t->pad;
            buf += n; len -= n; t->pad -= n;
            continue;
        }
        uint32_t n = TAR_BLOCK - t->have;
        if (n > len) n = len;
        memcpy(t->hdr + t->have, buf, n);
        t->have += n; buf += n; len -= n;
        if (t->have == TAR_BLOCK) {
            t->have = 0;
            if (!header_done(t)) return 0;
        }
    }
    return !t->error;
}

int tarx_finish(tarx_t *t) {
    if (t->error) return 0;
    // Some writers end with one zero block, or none, rather than two: what
    // matters is that no entry was cut off.
    if (t->left || t->have) { t->error = TAR_E_SHORT; return 0; }
    return 1;
}
