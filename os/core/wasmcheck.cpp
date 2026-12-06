// See wasmcheck.h. Every read below goes through Rd, which knows where the
// buffer (or the current section) ends and refuses to step past it.
#include "wasmcheck.h"
#include <string.h>

namespace {

struct Rd {
    const uint8_t *p;
    const uint8_t *end;
    bool           bad;

    uint8_t byte() {
        if (p >= end) { bad = true; return 0; }
        return *p++;
    }
    // An unsigned LEB128 of at most 32 bits: five bytes, and the fifth may use
    // only its low four.
    uint32_t u32() {
        uint32_t v = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            uint8_t b = byte();
            if (bad) return 0;
            if (shift == 28 && (b & 0x70)) { bad = true; return 0; }
            v |= (uint32_t)(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        bad = true;
        return 0;
    }
    // A u32 that will be used as a byte count or element count: it must not
    // claim more bytes than are left, which is what keeps a hostile count from
    // turning into a long loop over nothing.
    uint32_t count(uint32_t min_bytes_each) {
        uint32_t n = u32();
        if (bad) return 0;
        if (min_bytes_each && n > (uint32_t)(end - p) / min_bytes_each) { bad = true; return 0; }
        return n;
    }
    // A name: a length and that many bytes. Returns its start; the length is in *n.
    const uint8_t *name(uint32_t *n) {
        *n = count(1);
        if (bad) return nullptr;
        const uint8_t *s = p;
        p += *n;
        return s;
    }
    void skip(uint32_t n) {
        if (n > (uint32_t)(end - p)) { bad = true; return; }
        p += n;
    }
};

bool name_is(const uint8_t *s, uint32_t n, const char *want) {
    return n == strlen(want) && memcmp(s, want, n) == 0;
}

void copy_name(char *dst, uint32_t cap, const uint8_t *s, uint32_t n) {
    uint32_t k = 0;
    for (uint32_t i = 0; i < n && k + 1 < cap; i++)
        dst[k++] = (s[i] >= 0x20 && s[i] < 0x7f) ? (char)s[i] : '?';
    dst[k] = 0;
}

// The order the standard requires known sections in, by id. Zero is a custom
// section, allowed anywhere; ids with no rank are unknown.
int rank_of(uint8_t id) {
    switch (id) {
    case 1:  return 1;    // type
    case 2:  return 2;    // import
    case 3:  return 3;    // function
    case 4:  return 4;    // table
    case 5:  return 5;    // memory
    case 13: return 6;    // tag
    case 6:  return 7;    // global
    case 7:  return 8;    // export
    case 8:  return 9;    // start
    case 9:  return 10;   // element
    case 12: return 11;   // data count
    case 10: return 12;   // code
    case 11: return 13;   // data
    default: return -1;
    }
}

bool printable(const uint8_t *s, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (s[i] < 0x20 || s[i] >= 0x7f) return false;
    return true;
}

// payload: format byte, then name\0 version\0 help\0.
bool read_app_info(const uint8_t *p, uint32_t n, WasmInfo *out) {
    if (n < 1 || p[0] != WASMCHECK_APP_FORMAT) return false;
    const uint8_t *f[3];
    uint32_t fl[3];
    uint32_t at = 1;
    for (int i = 0; i < 3; i++) {
        uint32_t s = at;
        while (at < n && p[at]) at++;
        if (at >= n) return false;            // every field ends in a NUL
        f[i] = p + s;
        fl[i] = at - s;
        at++;
    }
    if (fl[0] == 0 || fl[0] >= sizeof(out->name)) return false;
    if (fl[1] == 0 || fl[1] >= sizeof(out->version)) return false;
    if (fl[2] >= sizeof(out->help)) return false;
    if (!printable(f[1], fl[1]) || !printable(f[2], fl[2])) return false;
    memcpy(out->name, f[0], fl[0]);       out->name[fl[0]] = 0;
    memcpy(out->version, f[1], fl[1]);    out->version[fl[1]] = 0;
    memcpy(out->help, f[2], fl[2]);       out->help[fl[2]] = 0;
    return wasmcheck_name_ok(out->name);
}

}  // namespace

bool wasmcheck_name_ok(const char *name) {
    if (!name) return false;
    size_t n = strlen(name);
    if (n < 1 || n > 19) return false;
    if (name[0] < 'a' || name[0] > 'z') return false;
    for (size_t i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}

bool wasmcheck_is_wasm(const uint8_t *buf, uint32_t len) {
    static const uint8_t head[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    return buf && len >= 8 && memcmp(buf, head, 8) == 0;
}

WasmCheck wasmcheck_parse(const uint8_t *buf, uint32_t len, WasmInfo *out) {
    memset(out, 0, sizeof(*out));
    if (!buf || len < 4 || memcmp(buf, "\0asm", 4) != 0) return WASMCHECK_NOT_WASM;
    if (len < 8) return WASMCHECK_TRUNCATED;
    if (buf[4] != 1 || buf[5] || buf[6] || buf[7]) return WASMCHECK_BAD_VERSION;

    Rd r{buf + 8, buf + len, false};
    int last_rank = 0;
    bool bad_info = false;
    while (r.p < r.end) {
        uint8_t id = r.byte();
        uint32_t size = r.count(1);
        if (r.bad) return WASMCHECK_TRUNCATED;
        Rd s{r.p, r.p + size, false};
        r.skip(size);
        if (r.bad) return WASMCHECK_TRUNCATED;

        if (id == 0) {
            uint32_t n;
            const uint8_t *nm = s.name(&n);
            if (s.bad) return WASMCHECK_TRUNCATED;
            if (name_is(nm, n, WASMCHECK_APP_SECTION)) {
                // Two of them is as wrong as a broken one: which would be meant?
                if (out->has_app || !read_app_info(s.p, (uint32_t)(s.end - s.p), out)) {
                    bad_info = true;
                    out->has_app = false;
                } else {
                    out->has_app = true;
                }
            }
            continue;
        }
        int rank = rank_of(id);
        if (rank < 0 || rank <= last_rank) return WASMCHECK_BAD_SECTION;
        last_rank = rank;

        if (id == 2) {                       // imports
            uint32_t n = s.count(4);
            for (uint32_t i = 0; i < n && !s.bad; i++) {
                uint32_t ml, fl;
                const uint8_t *m = s.name(&ml);
                const uint8_t *f = s.name(&fl);
                uint8_t kind = s.byte();
                if (s.bad) break;
                if (kind != 0 || !name_is(m, ml, WASMCHECK_IMPORT_MODULE)) {
                    copy_name(out->bad_module, sizeof(out->bad_module), m, ml);
                    copy_name(out->bad_field, sizeof(out->bad_field), f, fl);
                    return WASMCHECK_FOREIGN_IMPORT;
                }
                s.u32();                     // the type index
                out->import_count++;
            }
            if (s.bad) return WASMCHECK_TRUNCATED;
        } else if (id == 5) {                // memory
            uint32_t n = s.count(2);
            if (n > 0) {
                uint8_t flags = s.byte();
                uint32_t min = s.u32();
                bool has_max = flags & 1;
                uint32_t max = has_max ? s.u32() : 0;
                if (flags & 0x08) s.u32();   // custom page size (log2)
                out->has_memory = true;
                out->mem_min_pages = min;
                out->mem_growable = !has_max || max > min;
            }
            if (s.bad) return WASMCHECK_TRUNCATED;
        } else if (id == 7) {                // exports
            uint32_t n = s.count(3);
            for (uint32_t i = 0; i < n && !s.bad; i++) {
                uint32_t nl;
                const uint8_t *nm = s.name(&nl);
                uint8_t kind = s.byte();
                s.u32();
                if (s.bad) break;
                out->export_count++;
                if (kind == 0 && (name_is(nm, nl, "rpc_main") || name_is(nm, nl, "_start")))
                    out->has_entry = true;
            }
            if (s.bad) return WASMCHECK_TRUNCATED;
        }
    }
    if (bad_info) return WASMCHECK_BAD_APP_INFO;
    return WASMCHECK_OK;
}

const char *wasmcheck_str(WasmCheck rc) {
    switch (rc) {
    case WASMCHECK_OK:             return "ok";
    case WASMCHECK_NOT_WASM:       return "not a WebAssembly module";
    case WASMCHECK_BAD_VERSION:    return "not WebAssembly binary format version 1";
    case WASMCHECK_TRUNCATED:      return "the file is cut short or a section runs past its end";
    case WASMCHECK_BAD_SECTION:    return "an unknown section, or sections out of order";
    case WASMCHECK_FOREIGN_IMPORT: return "it imports something other than the rpc module's functions";
    case WASMCHECK_BAD_APP_INFO:   return "its rpc_app section (name, version, help) is malformed";
    }
    return "?";
}
