// The HTTP/2 client and HPACK decoder (tn_h2.h).
#include "tn_h2.h"

#include <string.h>

// --- HPACK tables (RFC 7541) ------------------------------------------------------
//
// The Huffman code of Appendix B is canonical (codes of one length are
// consecutive, in symbol order), so it decodes from two small tables: how many
// codes each length has, and the symbols in (length, symbol) order. Generated
// from the `hpack` Python package's copy of the table and checked to be canonical;
// tailnet_h2_test decodes the RFC's own Huffman examples (C.4, C.6) with it.
// The 257th symbol, EOS (30 bits), is last and is not a character.
static const uint8_t kHuffCount[31] = {
    0, 0, 0, 0, 0, 10, 26, 32, 6, 0, 5, 3, 2, 6, 2, 3,
    0, 0, 0, 3, 8, 13, 26, 29, 12, 4, 15, 19, 29, 0, 4,
};
static const uint8_t kHuffSym[256] = {
    48, 49, 50, 97, 99, 101, 105, 111, 115, 116, 32, 37, 45, 46, 47, 51,
    52, 53, 54, 55, 56, 57, 61, 65, 95, 98, 100, 102, 103, 104, 108, 109,
    110, 112, 114, 117, 58, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76,
    77, 78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 89, 106, 107, 113, 118,
    119, 120, 121, 122, 38, 42, 44, 59, 88, 90, 33, 34, 40, 41, 63, 39,
    43, 124, 35, 62, 0, 36, 64, 91, 93, 126, 94, 125, 60, 96, 123, 92,
    195, 208, 128, 130, 131, 162, 184, 194, 224, 226, 153, 161, 167, 172, 176, 177,
    179, 209, 216, 217, 227, 229, 230, 129, 132, 133, 134, 136, 146, 154, 156, 160,
    163, 164, 169, 170, 173, 178, 181, 185, 186, 187, 189, 190, 196, 198, 228, 232,
    233, 1, 135, 137, 138, 139, 140, 141, 143, 147, 149, 150, 151, 152, 155, 157,
    158, 165, 166, 168, 174, 175, 180, 182, 183, 188, 191, 197, 231, 239, 9, 142,
    144, 145, 148, 159, 171, 206, 215, 225, 236, 237, 199, 207, 234, 235, 192, 193,
    200, 201, 202, 205, 210, 213, 218, 219, 238, 240, 242, 243, 255, 203, 204, 211,
    212, 214, 221, 222, 223, 241, 244, 245, 246, 247, 248, 250, 251, 252, 253, 254,
    2, 3, 4, 5, 6, 7, 8, 11, 12, 14, 15, 16, 17, 18, 19, 20,
    21, 23, 24, 25, 26, 27, 28, 29, 30, 31, 127, 220, 249, 10, 13, 22,
};
static const uint8_t kStaticNameLen[61] = {
    10, 7, 7, 5, 5, 7, 7, 7, 7, 7, 7, 7, 7, 7, 14, 15,
    15, 13, 6, 27, 3, 5, 13, 13, 19, 16, 16, 14, 16, 13, 12, 6,
    4, 4, 6, 7, 4, 4, 8, 17, 13, 8, 19, 13, 4, 8, 12, 18,
    19, 5, 7, 7, 11, 6, 10, 25, 17, 10, 4, 3, 16,
};
// (kStaticNameLen: the length of each static-table name, Appendix A, for sizing
// dynamic-table entries that reuse one.)

static const int kStaticStatus[7] = { 200, 204, 206, 304, 400, 404, 500 };   // indexes 8..14

int tnh2_huff_decode(const uint8_t *in, uint32_t n, char *out, uint32_t cap) {
    uint32_t code = 0, first = 0, index = 0, len = 0, outn = 0;
    uint32_t ones = 0;          // bits since the last symbol, all ones so far?
    bool allones = true;
    for (uint32_t i = 0; i < n; i++) {
        for (int b = 7; b >= 0; b--) {
            uint32_t bit = (in[i] >> b) & 1;
            code |= bit;
            len++;
            ones++;
            if (!bit) allones = false;
            uint32_t count = kHuffCount[len];
            if (code - first < count) {
                uint32_t sym = index + (code - first);
                if (sym >= 256) return -1;                 // EOS inside a string
                if (outn < cap) out[outn] = (char)kHuffSym[sym];
                outn++;
                code = first = index = len = 0;
                ones = 0; allones = true;
                continue;
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
            if (len >= 30) return -1;
        }
    }
    // What is left must be padding: fewer than 8 bits, all ones (RFC 7541 5.2).
    if (ones > 7 || !allones) return -1;
    if (outn < cap) out[outn] = 0;
    else if (cap) out[cap - 1] = 0;
    return (int)outn;
}

// --- HPACK decoding -------------------------------------------------------------

struct Rd { const uint8_t *p; uint32_t n, i; bool bad; };

static uint32_t rd_int(Rd *r, int prefix) {
    if (r->i >= r->n) { r->bad = true; return 0; }
    uint32_t mask = (1u << prefix) - 1;
    uint32_t v = r->p[r->i++] & mask;
    if (v < mask) return v;
    uint32_t m = 0;
    for (;;) {
        if (r->i >= r->n || m > 21) { r->bad = true; return 0; }
        uint8_t b = r->p[r->i++];
        v += (uint32_t)(b & 0x7f) << m;
        m += 7;
        if (!(b & 0x80)) return v;
    }
}

// A string: its decoded length is returned; the first cap-1 bytes are kept.
static uint32_t rd_str(Rd *r, char *out, uint32_t cap) {
    if (r->i >= r->n) { r->bad = true; return 0; }
    bool huff = r->p[r->i] & 0x80;
    uint32_t len = rd_int(r, 7);
    if (r->bad || len > r->n - r->i) { r->bad = true; return 0; }
    uint32_t dl;
    if (huff) {
        int d = tnh2_huff_decode(r->p + r->i, len, out, cap);
        if (d < 0) { r->bad = true; return 0; }
        dl = (uint32_t)d;
    } else {
        uint32_t k = len < cap - 1 ? len : cap - 1;
        memcpy(out, r->p + r->i, k);
        out[k] = 0;
        dl = len;
    }
    r->i += len;
    return dl;
}

static void dyn_evict(TnH2 *h) {
    while (h->ndyn && h->dyn_size > h->dyn_max) {
        h->ndyn--;                                     // the oldest is the last
        h->dyn_size -= h->dyn[h->ndyn].size;
    }
}

static void dyn_add(TnH2 *h, uint32_t name_len, uint32_t value_len, int status) {
    uint32_t size = name_len + value_len + 32;
    if (size > h->dyn_max) { h->ndyn = 0; h->dyn_size = 0; return; }   // empties the table
    h->dyn_size += size;
    dyn_evict(h);
    // The table keeps sizes, not text: 16 entries of at least 32 bytes each
    // covers the 4096-byte default. A server that fills more is followed by
    // dropping the oldest record, which only matters if one is referenced.
    if (h->ndyn == sizeof h->dyn / sizeof h->dyn[0]) { h->ndyn--; }
    memmove(&h->dyn[1], &h->dyn[0], h->ndyn * sizeof h->dyn[0]);
    h->dyn[0].size = (uint16_t)size;
    h->dyn[0].status = (int16_t)status;
    h->dyn[0].name_len = (uint8_t)(name_len > 255 ? 255 : name_len);
    h->ndyn++;
}

static int parse_status(const char *v) {
    if (v[0] < '1' || v[0] > '5' || v[1] < '0' || v[1] > '9' || v[2] < '0' || v[2] > '9' || v[3]) return 0;
    return (v[0] - '0') * 100 + (v[1] - '0') * 10 + (v[2] - '0');
}

// Returns :status, 0 when the block has none, -1 when it is malformed.
int tnh2_decode_status(TnH2 *h, const uint8_t *blk, uint32_t n) {
    Rd r{blk, n, 0, false};
    int status = 0;
    char name[16], val[16];
    while (r.i < r.n && !r.bad) {
        uint8_t b = r.p[r.i];
        if (b & 0x80) {                                     // indexed field
            uint32_t idx = rd_int(&r, 7);
            if (idx >= 8 && idx <= 14) status = kStaticStatus[idx - 8];
            else if (idx > 61) {
                if (idx - 62 >= h->ndyn) return -1;
                if (h->dyn[idx - 62].status > 0) status = h->dyn[idx - 62].status;
            } else if (idx == 0) return -1;
            continue;
        }
        if ((b & 0xE0) == 0x20) {                           // table size update
            uint32_t m = rd_int(&r, 5);
            if (m > 4096) return -1;
            h->dyn_max = m;
            dyn_evict(h);
            continue;
        }
        bool incr = (b & 0xC0) == 0x40;
        uint32_t idx = rd_int(&r, incr ? 6 : 4);
        uint32_t nlen;
        bool is_status;
        if (idx == 0) {
            nlen = rd_str(&r, name, sizeof name);
            is_status = !strcmp(name, ":status");
        } else if (idx <= 61) {
            nlen = kStaticNameLen[idx - 1];
            is_status = idx >= 8 && idx <= 14;
        } else {
            if (idx - 62 >= h->ndyn) return -1;
            nlen = h->dyn[idx - 62].name_len;
            is_status = h->dyn[idx - 62].status != -1;
        }
        uint32_t vlen = rd_str(&r, val, sizeof val);
        if (r.bad) return -1;
        int st = is_status ? parse_status(val) : -1;
        if (is_status && st > 0) status = st;
        if (incr) dyn_add(h, nlen, vlen, is_status ? (st > 0 ? st : 0) : -1);
    }
    return r.bad ? -1 : status;
}

// --- frames out ------------------------------------------------------------------

enum { F_DATA = 0, F_HEADERS = 1, F_RST = 3, F_SETTINGS = 4, F_PUSH = 5, F_PING = 6,
       F_GOAWAY = 7, F_WINDOW = 8, F_CONT = 9 };

static void put24(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 16); p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static bool send_frame(TnH2 *h, uint8_t type, uint8_t flags, uint32_t stream,
                       const uint8_t *payload, uint32_t len) {
    uint8_t hdr[9];
    put24(hdr, len);
    hdr[3] = type; hdr[4] = flags;
    put32(hdr + 5, stream & 0x7fffffffu);
    if (h->send(h->ctx, hdr, 9) < 0) { h->failed = true; return false; }
    if (len && h->send(h->ctx, payload, len) < 0) { h->failed = true; return false; }
    return true;
}

static bool window_update(TnH2 *h, uint32_t stream, uint32_t inc) {
    uint8_t p[4];
    put32(p, inc & 0x7fffffffu);
    return send_frame(h, F_WINDOW, 0, stream, p, 4);
}

// What the client's windows are opened to. Generous on purpose: the map is read
// as fast as it arrives, so flow control here never protects memory (TCP's
// window does that); a small window only adds round trips.
#define TNH2_WINDOW (1u << 20)

int tnh2_start(TnH2 *h) {
    h->next_stream = 1;
    h->fhlen = 0; h->clen = 0; h->hstream = 0; h->unacked = 0;
    h->ndyn = 0; h->dyn_size = 0; h->dyn_max = 4096; h->failed = false;
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    if (h->send(h->ctx, (const uint8_t *)preface, 24) < 0) return -1;
    uint8_t s[18];
    // HEADER_TABLE_SIZE 0 (no dynamic table wanted), ENABLE_PUSH 0, INITIAL_WINDOW_SIZE.
    s[0] = 0; s[1] = 1; put32(s + 2, 0);
    s[6] = 0; s[7] = 2; put32(s + 8, 0);
    s[12] = 0; s[13] = 4; put32(s + 14, TNH2_WINDOW);
    if (!send_frame(h, F_SETTINGS, 0, 0, s, 18)) return -1;
    if (!window_update(h, 0, TNH2_WINDOW - 65535)) return -1;
    return 0;
}

// HPACK: a literal field without indexing, name from the static table (or a
// literal name when idx is 0), no Huffman. Returns bytes written or 0.
static uint32_t put_int(uint8_t *p, uint32_t cap, uint8_t first, int prefix, uint32_t v) {
    uint32_t mask = (1u << prefix) - 1, n = 0;
    if (!cap) return 0;
    if (v < mask) { p[n++] = (uint8_t)(first | v); return n; }
    p[n++] = (uint8_t)(first | mask);
    v -= mask;
    while (v >= 128) { if (n >= cap) return 0; p[n++] = (uint8_t)(0x80 | (v & 0x7f)); v >>= 7; }
    if (n >= cap) return 0;
    p[n++] = (uint8_t)v;
    return n;
}

static uint32_t put_field(uint8_t *p, uint32_t cap, uint32_t idx, const char *name, const char *value) {
    uint32_t n = put_int(p, cap, 0x00, 4, idx);
    if (!n) return 0;
    if (idx == 0) {
        uint32_t nl = (uint32_t)strlen(name);
        uint32_t k = put_int(p + n, cap - n, 0x00, 7, nl);
        if (!k || n + k + nl > cap) return 0;
        n += k; memcpy(p + n, name, nl); n += nl;
    }
    uint32_t vl = (uint32_t)strlen(value);
    uint32_t k = put_int(p + n, cap - n, 0x00, 7, vl);
    if (!k || n + k + vl > cap) return 0;
    n += k; memcpy(p + n, value, vl); n += vl;
    return n;
}

uint32_t tnh2_request(TnH2 *h, const char *method, const char *path,
                      const char *content_type, const uint8_t *body, uint32_t len,
                      const char *extra_name, const char *extra_value) {
    if (h->failed) return 0;
    uint8_t blk[512];
    uint32_t n = 0, k;
    // :method POST is static 3, GET is 2; :scheme https is 7.
    if (!strcmp(method, "POST")) blk[n++] = 0x83;
    else if (!strcmp(method, "GET")) blk[n++] = 0x82;
    else return 0;
    blk[n++] = 0x87;
    if (!(k = put_field(blk + n, sizeof blk - n, 4, nullptr, path))) return 0;            // :path
    n += k;
    if (!(k = put_field(blk + n, sizeof blk - n, 1, nullptr, h->authority))) return 0;    // :authority
    n += k;
    if (content_type) {
        if (!(k = put_field(blk + n, sizeof blk - n, 31, nullptr, content_type))) return 0;
        n += k;
    }
    char cl[12];
    {
        uint32_t v = len, i = sizeof cl - 1;
        cl[i] = 0;
        do { cl[--i] = (char)('0' + v % 10); v /= 10; } while (v && i);
        if (!(k = put_field(blk + n, sizeof blk - n, 28, nullptr, cl + i))) return 0;     // content-length
        n += k;
    }
    if (extra_name) {
        if (!(k = put_field(blk + n, sizeof blk - n, 0, extra_name, extra_value))) return 0;
        n += k;
    }
    uint32_t stream = h->next_stream;
    h->next_stream += 2;
    if (!send_frame(h, F_HEADERS, (uint8_t)(0x4 | (len ? 0 : 0x1)), stream, blk, n)) return 0;
    // DATA in frames of at most 16 KB, the default largest frame.
    while (len) {
        uint32_t c = len > 16384 ? 16384 : len;
        len -= c;
        if (!send_frame(h, F_DATA, len ? 0 : 0x1, stream, body, c)) return 0;
        body += c;
    }
    return stream;
}

// --- frames in -------------------------------------------------------------------

static bool proto_error(TnH2 *h) {
    h->failed = true;
    return false;
}

static bool end_header_block(TnH2 *h) {
    int st = tnh2_decode_status(h, h->cbuf, h->clen);
    if (st < 0) return proto_error(h);
    if (h->ev.headers) h->ev.headers(h->ctx, h->hstream, st, h->hend);
    h->hstream = 0;
    h->clen = 0;
    return true;
}

static bool frame_done(TnH2 *h) {
    const uint8_t *p = h->cbuf;
    switch (h->ftype) {
    case F_DATA:
        if (h->fflags & 0x1) {
            if (h->ev.data) h->ev.data(h->ctx, h->fstream, nullptr, 0, true);
        } else if (h->flen) {
            if (!window_update(h, h->fstream, h->flen)) return false;
        }
        h->unacked += h->flen;
        if (h->unacked >= 16384) {
            if (!window_update(h, 0, h->unacked)) return false;
            h->unacked = 0;
        }
        return true;
    case F_HEADERS: {
        uint32_t off = 0, end = h->clen;
        if (h->fflags & 0x8) { if (!end) return proto_error(h); uint8_t pl = p[0]; off = 1; if (pl > end - off) return proto_error(h); end -= pl; }
        if (h->fflags & 0x20) { if (end - off < 5) return proto_error(h); off += 5; }
        memmove(h->cbuf, h->cbuf + off, end - off);
        h->clen = end - off;
        h->hstream = h->fstream;
        h->hend = h->fflags & 0x1;
        if (h->fflags & 0x4) return end_header_block(h);
        return true;                                       // CONTINUATION follows
    }
    case F_CONT:
        if (h->fflags & 0x4) return end_header_block(h);
        return true;
    case F_SETTINGS:
        if (h->fflags & 0x1) return true;                  // our SETTINGS acknowledged
        if (h->flen % 6) return proto_error(h);
        return send_frame(h, F_SETTINGS, 0x1, 0, nullptr, 0);
    case F_PING:
        if (h->flen != 8) return proto_error(h);
        if (h->fflags & 0x1) return true;
        return send_frame(h, F_PING, 0x1, 0, p, 8);
    case F_RST:
        if (h->flen != 4) return proto_error(h);
        if (h->ev.reset) h->ev.reset(h->ctx, h->fstream, get32(p));
        return true;
    case F_GOAWAY:
        if (h->flen < 8) return proto_error(h);
        if (h->ev.goaway) h->ev.goaway(h->ctx, get32(p) & 0x7fffffffu, get32(p + 4));
        return true;
    case F_PUSH:
        return proto_error(h);                             // refused in SETTINGS
    default:
        return true;                                       // WINDOW_UPDATE, PRIORITY, unknown
    }
}

bool tnh2_feed(TnH2 *h, const uint8_t *p, uint32_t n) {
    while (n && !h->failed) {
        if (h->fhlen < 9) {
            uint32_t k = 9 - h->fhlen;
            if (k > n) k = n;
            memcpy(h->fh + h->fhlen, p, k);
            h->fhlen = (uint8_t)(h->fhlen + k); p += k; n -= k;
            if (h->fhlen < 9) break;
            h->flen = ((uint32_t)h->fh[0] << 16) | ((uint32_t)h->fh[1] << 8) | h->fh[2];
            h->ftype = h->fh[3];
            h->fflags = h->fh[4];
            h->fstream = get32(h->fh + 5) & 0x7fffffffu;
            h->fpos = 0;
            h->padread = false;
            h->pad = 0;
            // A header block in progress may only be continued.
            if (h->hstream && (h->ftype != F_CONT || h->fstream != h->hstream)) return proto_error(h);
            if (h->ftype == F_HEADERS) h->clen = 0;
            if (h->ftype == F_HEADERS || h->ftype == F_CONT) {
                if (h->ftype == F_CONT && !h->hstream) return proto_error(h);
                if (h->clen + h->flen > TNH2_CBUF) return proto_error(h);
            } else if (h->ftype != F_DATA) {
                h->clen = 0;
            }
            if (h->flen == 0) {
                h->fhlen = 0;
                if (!frame_done(h)) return false;
            }
            continue;
        }
        uint32_t k = h->flen - h->fpos;
        if (k > n) k = n;
        if (h->ftype == F_DATA) {
            const uint8_t *q = p;
            uint32_t m = k, pos = h->fpos;
            if ((h->fflags & 0x8) && !h->padread) {
                h->pad = q[0]; h->padread = true;
                if (h->pad >= h->flen) return proto_error(h);
                q++; m--; pos++;
            }
            // Bytes past flen - pad are padding.
            uint32_t data_end = h->flen - h->pad;
            if (pos + m > data_end) m = pos >= data_end ? 0 : data_end - pos;
            if (m && h->ev.data) h->ev.data(h->ctx, h->fstream, q, m, false);
        } else if (h->ftype == F_HEADERS || h->ftype == F_CONT) {
            memcpy(h->cbuf + h->clen, p, k);
            h->clen += k;
        } else {
            uint32_t room = h->clen < TNH2_CBUF ? TNH2_CBUF - h->clen : 0;
            uint32_t c = k < room ? k : room;
            memcpy(h->cbuf + h->clen, p, c);
            h->clen += c;
        }
        h->fpos += k; p += k; n -= k;
        if (h->fpos == h->flen) {
            h->fhlen = 0;
            if (!frame_done(h)) return false;
        }
    }
    return !h->failed;
}
