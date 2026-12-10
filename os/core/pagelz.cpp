// pagelz: see pagelz.h.
#include "pagelz.h"
#include <string.h>

namespace {

inline uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

inline uint32_t hash4(uint32_t v) { return (v * 2654435761u) >> 22; }   // 10 bits: PLZ_TABLE

// Output, or only a count of it.
struct Out {
    uint8_t *p;
    uint32_t n, cap;
    bool     over;
    void byte(uint8_t b) {
        if (p) { if (n >= cap) { over = true; return; } p[n] = b; }
        n++;
    }
    void bytes(const uint8_t *b, uint32_t k) {
        if (!k) return;
        if (p) {
            if (k > cap - n || n > cap) { over = true; return; }
            memcpy(p + n, b, k);
        }
        n += k;
    }
    void more(uint32_t v) {                       // a length past 15
        while (v >= 255) { byte(255); v -= 255; }
        byte((uint8_t)v);
    }
};

void sequence(Out *o, const uint8_t *lit, uint32_t nlit, uint32_t off, uint32_t mlen) {
    uint32_t m = mlen ? mlen - 4 : 0;
    o->byte((uint8_t)(((nlit < 15 ? nlit : 15) << 4) | (m < 15 ? m : 15)));
    if (nlit >= 15) o->more(nlit - 15);
    o->bytes(lit, nlit);
    if (!mlen) return;                            // the last sequence
    o->byte((uint8_t)off);
    o->byte((uint8_t)(off >> 8));
    if (m >= 15) o->more(m - 15);
}

}  // namespace

uint32_t plz_pack(const uint8_t *in, uint32_t n, uint16_t *table, uint8_t *out, uint32_t cap) {
    if (n > PLZ_MAX_INPUT) return 0;
    memset(table, 0, PLZ_TABLE * sizeof(uint16_t));
    Out o{out, 0, cap, false};
    uint32_t i = 0, anchor = 0;
    while (i + 4 <= n && !o.over) {
        uint32_t v = rd32(in + i);
        uint32_t h = hash4(v);
        uint32_t cand = table[h];
        table[h] = (uint16_t)i;
        // A table entry is a hint only: the bytes are compared, so a stale or
        // colliding one costs a miss, never a wrong match.
        if (cand < i && rd32(in + cand) == v) {
            uint32_t len = 4;
            while (i + len < n && in[cand + len] == in[i + len]) len++;
            sequence(&o, in + anchor, i - anchor, i - cand, len);
            // Index the last position of the match too, so a run that follows
            // finds it (one more table write; cheap).
            if (i + len >= 6 && i + len - 2 + 4 <= n) table[hash4(rd32(in + i + len - 2))] = (uint16_t)(i + len - 2);
            i += len;
            anchor = i;
        } else {
            i++;
        }
    }
    sequence(&o, in + anchor, n - anchor, 0, 0);
    if (o.over) return 0;
    return o.n ? o.n : 1;
}

namespace {

struct In {
    plz_read_fn rd;
    void       *ctx;
    uint32_t    clen, pos;        // the stream's length, and bytes taken from it
    uint8_t    *buf;
    uint32_t    cap, have, at;    // the window: have bytes, at is the next
    bool        bad;

    bool refill() {
        if (pos >= clen) return false;
        uint32_t want = clen - pos < cap ? clen - pos : cap;
        uint32_t got = rd(ctx, pos, buf, want);
        if (got == 0 || got > want) { bad = true; return false; }
        have = got;
        at = 0;
        return true;
    }
    bool done() { return at >= have && pos >= clen; }
    int byte() {
        if (at >= have && !refill()) { bad = true; return -1; }
        pos++;
        return buf[at++];
    }
    // k bytes into dst.
    bool copy(uint8_t *dst, uint32_t k) {
        while (k) {
            if (at >= have && !refill()) { bad = true; return false; }
            uint32_t t = have - at < k ? have - at : k;
            memcpy(dst, buf + at, t);
            at += t; pos += t; dst += t; k -= t;
        }
        return true;
    }
    bool length(uint32_t *v) {                    // the bytes after a nibble of 15
        for (;;) {
            int b = byte();
            if (b < 0) return false;
            if (*v > 0x00FFFFFFu) return false;   // longer than any block: not ours
            *v += (uint32_t)b;
            if (b != 255) return true;
        }
    }
};

}  // namespace

bool plz_unpack(plz_read_fn rd, void *ctx, uint32_t clen, uint8_t *buf, uint32_t bufcap,
                uint8_t *out, uint32_t n) {
    if (!rd || !buf || bufcap < 16 || clen == 0) return false;
    In s{rd, ctx, clen, 0, buf, bufcap, 0, 0, false};
    uint32_t o = 0;
    for (;;) {
        int t = s.byte();
        if (t < 0) return false;
        uint32_t nlit = (uint32_t)t >> 4, m = (uint32_t)t & 15u;
        if (nlit == 15 && !s.length(&nlit)) return false;
        if (nlit > n - o) return false;
        if (nlit && !s.copy(out + o, nlit)) return false;
        o += nlit;
        if (s.done()) return !s.bad && o == n;    // the last sequence: exactly n, or refused
        int lo = s.byte(), hi = s.byte();
        if (lo < 0 || hi < 0) return false;
        uint32_t off = (uint32_t)lo | ((uint32_t)hi << 8);
        if (m == 15 && !s.length(&m)) return false;
        uint32_t mlen = m + 4;
        if (off == 0 || off > o || mlen > n - o) return false;
        // Byte by byte: an offset below the length repeats (a run of spaces is
        // offset 1 or 2), which memcpy and memmove would both get wrong.
        const uint8_t *from = out + o - off;
        for (uint32_t k = 0; k < mlen; k++) out[o + k] = from[k];
        o += mlen;
    }
}
