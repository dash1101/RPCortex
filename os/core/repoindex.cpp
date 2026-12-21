#include "repoindex.h"
#include "fatapp.h"

#include <stdio.h>
#include <string.h>

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static bool ieq(const char *a, const char *b) {
    while (*a && *b) { if (lower(*a) != lower(*b)) return false; a++; b++; }
    return *a == 0 && *b == 0;
}

// Copy a JSON string body, resolving the escapes that actually appear in this
// index.
//
// `may_truncate` splits the two cases, and the split matters. A shortened URL
// points somewhere real and wrong, and a shortened version compares wrong, so
// those refuse and the entry is skipped. A shortened DESCRIPTION is just a
// shortened description — refusing there would make a package with a long blurb
// vanish from the index entirely, which is what the real repo index turned out
// to contain.
static bool copy_str(const char *src, uint32_t n, char *dst, uint32_t cap,
                     bool may_truncate = false) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < n; i++) {
        char c = src[i];
        if (c == '\\' && i + 1 < n) {
            i++;
            switch (src[i]) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                // \/ is legal and common in JSON-encoded URLs.
                default:  c = src[i]; break;
            }
        }
        if (o + 1 >= cap) {
            if (!may_truncate) return false;
            break;
        }
        dst[o++] = c;
    }
    dst[o] = 0;
    return true;
}

// Find the next `"` string starting at or after p, within end. Sets body/len to
// the contents. Returns the position just past the closing quote, or null.
static const char *next_string(const char *p, const char *end,
                               const char **body, uint32_t *len) {
    while (p < end && *p != '"') p++;
    if (p >= end) return nullptr;
    p++;                                  // past the opening quote
    const char *s = p;
    while (p < end) {
        if (*p == '\\') { p += 2; continue; }   // skip the escaped char
        if (*p == '"') break;
        p++;
    }
    if (p >= end) return nullptr;
    *body = s;
    *len = (uint32_t)(p - s);
    return p + 1;
}

uint32_t repo_walk(const char *json, uint32_t len, RepoEntryFn cb, void *ctx) {
    if (!json || !len) return 0;
    const char *p = json;
    const char *end = json + len;
    uint32_t seen = 0;

    // Enter the "packages" array. Without this the top-level "name" and
    // "maintainer" fields would be read as though they belonged to a package.
    const char *arr = nullptr;
    for (const char *q = json; q + 10 < end; q++) {
        if (!strncmp(q, "\"packages\"", 10)) { arr = q + 10; break; }
    }
    if (!arr) return 0;
    while (arr < end && *arr != '[') arr++;
    if (arr >= end) return 0;
    p = arr + 1;

    while (p < end) {
        while (p < end && *p != '{' && *p != ']') p++;
        if (p >= end || *p == ']') break;

        // Bound this object so a missing field cannot be read from the next one.
        const char *obj = p + 1;
        const char *close = obj;
        int depth = 1;
        while (close < end && depth) {
            if (*close == '"') {                 // skip strings wholesale
                close++;
                while (close < end && *close != '"') { if (*close == '\\') close++; close++; }
            } else if (*close == '{') depth++;
            else if (*close == '}') depth--;
            if (depth) close++;
        }
        if (close >= end) break;

        RepoEntry e{};
        bool bad = false;
        const char *q = obj;
        while (q < close) {
            const char *kb, *vb; uint32_t kn, vn;
            q = next_string(q, close, &kb, &kn);
            if (!q) break;
            // The value must be the next string in this object.
            const char *afterkey = q;
            while (afterkey < close && (*afterkey == ' ' || *afterkey == ':')) afterkey++;
            if (afterkey >= close || *afterkey != '"') {
                // A number, object or array. Only "size" is wanted, and only as
                // a sanity figure — the hash is what actually proves a download.
                if (kn == 4 && !strncmp(kb, "size", 4)) {
                    uint32_t v = 0;
                    const char *d = afterkey;
                    while (d < close && *d >= '0' && *d <= '9') { v = v * 10 + (uint32_t)(*d - '0'); d++; }
                    e.size = v;
                }
                continue;
            }
            q = next_string(afterkey, close, &vb, &vn);
            if (!q) break;

            char key[24];
            if (kn >= sizeof(key)) continue;
            memcpy(key, kb, kn); key[kn] = 0;

            if      (ieq(key, "name"))   { if (!copy_str(vb, vn, e.name,   sizeof(e.name)))   bad = true; }
            else if (ieq(key, "ver"))    { if (!copy_str(vb, vn, e.ver,    sizeof(e.ver)))    bad = true; }
            else if (ieq(key, "version")){ if (!copy_str(vb, vn, e.ver,    sizeof(e.ver)))    bad = true; }
            else if (ieq(key, "desc"))   { copy_str(vb, vn, e.desc, sizeof(e.desc), true); }
            else if (ieq(key, "author")) { if (!copy_str(vb, vn, e.author, sizeof(e.author))) bad = true; }
            else if (ieq(key, "url"))    { if (!copy_str(vb, vn, e.url,    sizeof(e.url)))    bad = true; }
            // A hash that does not fit is worse than no hash: it would compare
            // unequal against every download, making the package permanently
            // uninstallable for a reason nothing would explain.
            else if (ieq(key, "sha256")) { if (!copy_str(vb, vn, e.sha256, sizeof(e.sha256))) bad = true; }
            else if (ieq(key, "abi"))    { copy_str(vb, vn, e.abi,  sizeof(e.abi),  true); }
            else if (ieq(key, "kind"))   { copy_str(vb, vn, e.kind, sizeof(e.kind), true); }
            else if (ieq(key, "arch"))   { copy_str(vb, vn, e.arch, sizeof(e.arch), true); }
            // A base or a list of builds that does not fit is dropped, not
            // the entry: the url above is still a build every board it is
            // offered to runs.
            else if (ieq(key, "base"))   { if (!copy_str(vb, vn, e.base, sizeof(e.base))) e.base[0] = 0; }
            else if (ieq(key, "builds")) { if (!copy_str(vb, vn, e.builds, sizeof(e.builds))) e.builds[0] = 0; }
            else if (ieq(key, "class"))  { copy_str(vb, vn, e.cls,  sizeof(e.cls),  true); }
            // A requirement that does not fit cannot be honoured, so the entry is
            // not offered, the same as a hash that does not fit.
            else if (ieq(key, "minos"))  { if (!copy_str(vb, vn, e.minos, sizeof(e.minos))) bad = true; }
            else if (ieq(key, "needs"))  { if (!copy_str(vb, vn, e.needs, sizeof(e.needs))) bad = true; }
            // A list that does not fit is dropped, not the entry: the package itself is
            // still installable, it just does not retire the old ones on its own.
            else if (ieq(key, "replaces")) { if (!copy_str(vb, vn, e.replaces, sizeof(e.replaces))) e.replaces[0] = 0; }
            else if (ieq(key, "parts")) { if (!copy_str(vb, vn, e.parts, sizeof(e.parts))) e.parts[0] = 0; }
        }

        // An entry with no name or no URL is not installable, and one whose
        // fields did not fit is not trustworthy. Skip rather than half-report.
        if (!bad && e.name[0] && e.url[0]) {
            seen++;
            if (cb && !cb(ctx, &e)) return seen;
        }
        p = close + 1;
    }
    return seen;
}

// --- choosing a build --------------------------------------------------------

static bool is_hex64(const char *p, size_t n) {
    if (n != 64) return false;
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// <directory of url>/<target>/<file name of url, with .wasm for wasm>.
static bool build_url(const char *url, const char *target, char *out, size_t cap) {
    const char *slash = strrchr(url, '/');
    if (!slash) return false;
    const char *file = slash + 1;
    const char *dot = strrchr(file, '.');
    size_t stem = dot ? (size_t)(dot - file) : strlen(file);
    int n = snprintf(out, cap, "%.*s%s/%.*s%s", (int)(file - url), url, target, (int)stem, file,
                     strcmp(target, "wasm") ? ".app" : ".wasm");
    return n > 0 && (size_t)n < cap;
}

bool repo_pick_build(const RepoEntry *e, const char *my_arch, bool base_offered,
                     RepoBuild *out) {
    int score = 0;
    if (base_offered) {
        const char *base = e->base[0] ? e->base : (!strcmp(e->arch, "wasm") ? "wasm" : "armv6m");
        int r = fatapp_rank(base, my_arch);
        if (r > 0 && strlen(base) < sizeof(out->target)) {
            score = r;
            snprintf(out->target, sizeof(out->target), "%s", base);
            snprintf(out->url, sizeof(out->url), "%s", e->url);
            snprintf(out->sha256, sizeof(out->sha256), "%s", e->sha256);
            out->size = e->size;
        }
    }
    // target:sha256:size, comma-separated. Anything malformed is skipped, the
    // way a field that does not fit is: the rest of the list still counts.
    for (const char *p = e->builds; *p; ) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        const char *c1 = (const char *)memchr(p, ':', len);
        const char *c2 = c1 ? (const char *)memchr(c1 + 1, ':', len - (size_t)(c1 + 1 - p)) : nullptr;
        if (c1 && c2) {
            char target[8];
            size_t tn = (size_t)(c1 - p);
            if (tn && tn < sizeof(target) && is_hex64(c1 + 1, (size_t)(c2 - c1 - 1))) {
                memcpy(target, p, tn); target[tn] = 0;
                int r = fatapp_rank(target, my_arch);
                RepoBuild b{};
                if (r > score && build_url(e->url, target, b.url, sizeof(b.url))) {
                    uint32_t size = 0;
                    for (const char *d = c2 + 1; d < p + len && *d >= '0' && *d <= '9'; d++)
                        size = size * 10 + (uint32_t)(*d - '0');
                    memcpy(b.target, target, tn + 1);
                    memcpy(b.sha256, c1 + 1, 64); b.sha256[64] = 0;
                    b.size = size;
                    *out = b;
                    score = r;
                }
            }
        }
        if (!end) break;
        p = end + 1;
    }
    return score > 0;
}

struct FindCtx { const char *want; RepoEntry *out; bool hit; };

static bool find_cb(void *ctx, const RepoEntry *e) {
    FindCtx *f = (FindCtx *)ctx;
    if (ieq(e->name, f->want)) { *f->out = *e; f->hit = true; return false; }
    return true;
}

bool repo_find(const char *json, uint32_t len, const char *name, RepoEntry *out) {
    FindCtx f{name, out, false};
    repo_walk(json, len, find_cb, &f);
    return f.hit;
}

bool repo_list_has(const char *list, const char *name) {
    if (!list || !name || !*name) return false;
    size_t nl = strlen(name);
    const char *p = list;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        const char *q = p;
        while (*q && *q != ',') q++;
        const char *end = q;
        while (end > p && end[-1] == ' ') end--;
        if ((size_t)(end - p) == nl) {
            size_t i = 0;
            while (i < nl && lower(p[i]) == lower(name[i])) i++;
            if (i == nl) return true;
        }
        p = q;
    }
    return false;
}

struct ReplCtx { const char *want; RepoEntry *out; bool hit; };

static bool repl_cb(void *ctx, const RepoEntry *e) {
    ReplCtx *r = (ReplCtx *)ctx;
    if (e->parts[0] || ieq(e->name, r->want) || !repo_list_has(e->replaces, r->want)) return true;
    *r->out = *e;
    r->hit = true;
    return false;
}

bool repo_find_replacement(const char *json, uint32_t len, const char *name, RepoEntry *out) {
    ReplCtx r{name, out, false};
    repo_walk(json, len, repl_cb, &r);
    return r.hit;
}

void repo_display_name(const RepoEntry *e, char *out, uint32_t cap) {
    if (!cap) return;
    const char *dash = strstr(e->desc, " - ");
    size_t n = dash ? (size_t)(dash - e->desc) : 0;
    const char *src = (n && n < cap && n <= 24) ? e->desc : e->name;
    if (src == e->name) n = strlen(e->name);
    if (n >= cap) n = cap - 1;
    memcpy(out, src, n);
    out[n] = 0;
}

bool repo_answer_yes(const char *typed) {
    if (!typed) return false;
    while (*typed == ' ') typed++;
    size_t n = strlen(typed);
    while (n && (typed[n - 1] == ' ' || typed[n - 1] == '\r' || typed[n - 1] == '\n')) n--;
    if (n == 0) return true;
    if (n == 1) return lower(typed[0]) == 'y';
    return n == 3 && lower(typed[0]) == 'y' && lower(typed[1]) == 'e' && lower(typed[2]) == 's';
}

// The number at the front of a component. It saturates rather than wrapping: a
// version like 99999999999 overflows a 32-bit long on the device, and signed
// overflow is undefined, not merely wrong.
static const char *version_digits(const char *s, int32_t *out) {
    int32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        int d = *s - '0';
        v = (v > (0x7fffffff - d) / 10) ? 0x7fffffff : v * 10 + d;
        s++;
    }
    *out = v;
    return s;
}

int repo_version_cmp(const char *a, const char *b) {
    while (*a || *b) {
        int32_t va, vb;
        a = version_digits(a, &va);
        b = version_digits(b, &vb);
        if (va != vb) return va < vb ? -1 : 1;

        // Whatever sits between the digits and the next dot is a suffix: "rc1",
        // "b", the "-beta" in "1.0-beta". A component with one sorts NEWER than
        // one without, as it always has; two suffixes compare as text. The old
        // code returned "newer" the moment it met a suffix on the left without
        // looking at the right, so a version compared newer than ITSELF and
        // `pkg upgrade` offered the same upgrade for ever.
        const char *sa = a, *sb = b;
        while (*a && *a != '.') a++;
        while (*b && *b != '.') b++;
        size_t la = (size_t)(a - sa), lb = (size_t)(b - sb);
        if (la || lb) {
            if (!la) return -1;
            if (!lb) return 1;
            int c = strncmp(sa, sb, la < lb ? la : lb);
            if (c) return c < 0 ? -1 : 1;
            if (la != lb) return la < lb ? -1 : 1;
        }
        // Step over one separator each. A component that simply ran out counts
        // as zero, so "2.1" and "2.1.0" compare equal.
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return 0;
}
