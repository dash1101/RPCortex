// The page files' compression (core/pagelz.h), on what is really paged out: a
// tab's screen and its history, made by feeding the tab's own terminal
// (core/vterm.cpp, core/scrollback.cpp) the kind of output a shell prints.
// Then everything a page file could be on a bad day: cut short, damaged, read in
// odd pieces, and changed between the count and the write.
#include "pagelz.h"
#include "vterm.h"
#include "scrollback.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

static int fails = 0, checks = 0;
#define CHECK(c, what) do { checks++; if (!(c)) { printf("    FAIL %s:%d %s (%s)\n", __FILE__, __LINE__, #c, what); fails++; } } while (0)

typedef std::vector<uint8_t> Bytes;
static uint16_t g_table[PLZ_TABLE];

// A compressed stream in memory, read in pieces of at most `step` (a short read
// is allowed), optionally failing past `fail_at`.
struct Src { const Bytes *b; uint32_t step; uint32_t fail_at; };
static uint32_t src_read(void *c, uint32_t off, uint8_t *buf, uint32_t cap) {
    Src *s = (Src *)c;
    if (off >= s->b->size() || off >= s->fail_at) return 0;
    uint32_t n = (uint32_t)s->b->size() - off;
    if (n > cap) n = cap;
    if (n > s->step) n = s->step;
    memcpy(buf, s->b->data() + off, n);
    return n;
}

static Bytes pack(const Bytes &in) {
    uint32_t c = plz_pack(in.data(), (uint32_t)in.size(), g_table, nullptr, 0);
    Bytes out(c);
    uint32_t w = plz_pack(in.data(), (uint32_t)in.size(), g_table, out.data(), c);
    CHECK(w == c, "the count is what is written");
    if (c > 1) CHECK(plz_pack(in.data(), (uint32_t)in.size(), g_table, out.data(), c - 1) == 0, "one byte short refuses");
    return out;
}

// Decompress into exactly n bytes of their own (so ASan sees any write past them).
static bool unpack(const Bytes &z, uint32_t n, Bytes *out, uint32_t step = 1u << 30, uint32_t win = 512,
                   uint32_t fail_at = 0xFFFFFFFFu) {
    uint8_t *o = (uint8_t *)malloc(n ? n : 1);
    uint8_t *w = (uint8_t *)malloc(win);
    Src s{&z, step, fail_at};
    bool ok = plz_unpack(src_read, &s, (uint32_t)z.size(), w, win, o, n);
    out->assign(o, o + n);
    free(o); free(w);
    return ok;
}

static void roundtrip(const char *name, const Bytes &in, double want_ratio) {
    Bytes z = pack(in), back;
    CHECK(!z.empty(), name);
    CHECK(unpack(z, (uint32_t)in.size(), &back) && back == in, name);
    CHECK(unpack(z, (uint32_t)in.size(), &back, 1, 16) && back == in, name);      // one byte at a time
    CHECK(unpack(z, (uint32_t)in.size(), &back, 7, 64) && back == in, name);
    double r = z.empty() ? 0 : (double)in.size() / z.size();
    if (want_ratio > 0) CHECK(r >= want_ratio, name);
    if (in.size() >= 1024) printf("    %-32s %6zu -> %5zu B  %.1fx\n", name, in.size(), z.size(), r);
}

static unsigned g_seed = 7;
static unsigned rnd() { g_seed = g_seed * 1103515245u + 12345u; return g_seed >> 16; }

// What a shell prints: prompts, ls listings, log lines, some colour.
static std::string shell_output(int lines) {
    static const char *words[] = {"littlefs", "boot", "package", "Wi-Fi", "sudo", "watchdog", "tabs", "pkg",
                                  "install", "calc", "gzip", "the", "a", "restart", "KB", "free"};
    std::string s;
    for (int i = 0; i < lines; i++) {
        switch (rnd() % 5) {
        case 0: s += "\x1b[1;32mdash@pico2\x1b[0m:\x1b[34m/home/dash\x1b[0m$ ls\n"; break;
        case 1: { char b[96]; snprintf(b, sizeof b, "  FILE   %u.%uK     -                    file%u.txt\n", rnd() % 90, rnd() % 10, rnd() % 400); s += b; break; }
        case 2: { char b[64]; snprintf(b, sizeof b, "[%5u.%03u] \x1b[33m[?]\x1b[0m ", rnd() % 9999, rnd() % 1000); s += b; }
                /* fall through */
        default:
            for (int w = 3 + (int)(rnd() % 9); w; w--) { s += words[rnd() % 16]; s += ' '; }
            s += '\n';
        }
    }
    return s;
}

static SbRing *g_sb;
static void scrolled(void *, const VtCell *row, uint16_t w) { sb_push(g_sb, row, w); }

static void tab(uint16_t w, uint16_t h, int lines, Bytes *screen, Bytes *history) {
    std::vector<uint8_t> vm(vterm_bytes(w, h)), sm(16384);
    VTerm *t = vterm_init(vm.data(), w, h);
    g_sb = sb_init(sm.data(), 16384);
    t->scrolloff = scrolled;
    std::string s = shell_output(lines);
    for (char c : s) { if (c == '\n') vterm_feed(t, "\r\n", 2); else vterm_feed(t, &c, 1); }
    *screen = Bytes(vm.begin(), vm.end());
    *history = Bytes(sm.begin(), sm.end());
}

int main() {
    // --- what is really paged out -------------------------------------------------
    Bytes scr, hist;
    tab(100, 29, 1000, &scr, &hist);
    roundtrip("a 100x29 tab's screen", scr, 3.0);
    roundtrip("its 16 KB history (1000 lines)", hist, 1.5);
    tab(132, 40, 1000, &scr, &hist);
    roundtrip("a 132x40 tab's screen", scr, 3.0);
    tab(100, 29, 5, &scr, &hist);
    roundtrip("a tab that printed 5 lines", scr, 10.0);
    roundtrip("its nearly empty history", hist, 10.0);

    // --- the edges ------------------------------------------------------------------
    for (uint32_t n = 0; n <= 40; n++) {
        Bytes b(n);
        for (auto &x : b) x = (uint8_t)rnd();
        roundtrip("short noise", b, 0);
        Bytes sp(n, ' ');
        roundtrip("short spaces", sp, 0);
    }
    Bytes noise(16384);
    for (auto &x : noise) x = (uint8_t)rnd();
    roundtrip("16 KB of noise", noise, 0);
    {
        uint32_t c = plz_pack(noise.data(), (uint32_t)noise.size(), g_table, nullptr, 0);
        CHECK(c > noise.size() && c < noise.size() + noise.size() / 100, "noise grows, but barely (the page file is then written raw)");
    }
    Bytes big(PLZ_MAX_INPUT, 'x');
    roundtrip("the largest block, one byte repeated", big, 100.0);
    Bytes over(PLZ_MAX_INPUT + 1, 'x');
    CHECK(plz_pack(over.data(), (uint32_t)over.size(), g_table, nullptr, 0) == 0, "larger than 16-bit positions: refused");
    // Long literal runs and long matches (the 255-continued lengths).
    {
        Bytes b;
        for (int i = 0; i < 700; i++) b.push_back((uint8_t)rnd());
        for (int i = 0; i < 3000; i++) b.push_back((uint8_t)(i % 3));
        for (int i = 0; i < 300; i++) b.push_back((uint8_t)rnd());
        b.insert(b.end(), b.begin(), b.begin() + 1000);         // a match 4 KB back, 1000 long
        roundtrip("long literals and long matches", b, 2.0);
    }

    // --- a page file on a bad day ----------------------------------------------------
    tab(100, 29, 300, &scr, &hist);
    Bytes z = pack(scr), back;
    uint32_t n = (uint32_t)scr.size();
    // Cut short anywhere: refused.
    for (uint32_t k = 1; k < z.size(); k++) {
        Bytes cut(z.begin(), z.begin() + k);
        CHECK(!unpack(cut, n, &back), "cut short");
    }
    // One byte too many, and the wrong length asked for: refused.
    { Bytes more = z; more.push_back(0); CHECK(!unpack(more, n, &back), "a byte too many"); }
    CHECK(!unpack(z, n - 1, &back), "asked for one byte less");
    CHECK(!unpack(z, n + 1, &back), "asked for one byte more");
    // A read that fails partway: refused.
    CHECK(!unpack(z, n, &back, 100, 64, (uint32_t)z.size() / 2), "the read failed halfway");
    // Damage anywhere: never past the block (ASan watches), and a stream that
    // still decodes to exactly n bytes is the checksum's to catch (pager.cpp).
    int refused = 0, decoded_wrong = 0;
    for (uint32_t k = 0; k < z.size(); k++) {
        for (int bit = 0; bit < 8; bit += 3) {
            Bytes bad = z;
            bad[k] ^= (uint8_t)(1u << bit);
            if (!unpack(bad, n, &back)) refused++;
            else if (back != scr) decoded_wrong++;
        }
    }
    printf("    damage: %d refused, %d decoded to something else (the checksum's)\n", refused, decoded_wrong);
    CHECK(refused > 0, "most damage is refused outright");
    // Streams made to overrun, which damage to a real one rarely produces (its
    // input is far shorter than the block): each must be refused before a
    // byte lands past the block.
    {
        Bytes lit = {0xF0, 255, 0};                          // 15 + 255 + 0 = 270 literals
        lit.resize(lit.size() + 270, 'L');
        CHECK(!unpack(lit, 100, &back), "more literals than the block holds");
        CHECK(unpack(lit, 270, &back) && back == Bytes(270, 'L'), "the same, exactly the block");
        Bytes far = {0x40, 'a', 'b', 'c', 'd', 5, 0, 0x00};  // 4 literals, then 5 back: before the start
        CHECK(!unpack(far, 100, &back), "an offset before the start");
        Bytes zero = {0x40, 'a', 'b', 'c', 'd', 0, 0, 0x00};
        CHECK(!unpack(zero, 100, &back), "an offset of zero");
        Bytes longm = {0x4F, 'a', 'b', 'c', 'd', 4, 0, 255, 255, 10, 0x00};   // a match of 4+15+520
        CHECK(!unpack(longm, 100, &back), "a match longer than the block");
        Bytes endless = {0xF0};
        endless.resize(5000, 255);                           // a length that never ends
        CHECK(!unpack(endless, 100, &back), "a length that never ends");
    }
    // Not a stream at all.
    { Bytes junk(200); for (auto &x : junk) x = (uint8_t)rnd(); CHECK(!unpack(junk, n, &back), "junk"); }
    { Bytes empty; CHECK(!unpack(empty, n, &back), "nothing"); }

    // --- the block changed between the count and the write ----------------------------
    // A page-out leaves the block usable, so the second pass may see other
    // bytes. It must then refuse (0) or produce a stream of what it saw.
    for (int trial = 0; trial < 50; trial++) {
        Bytes b = scr;
        uint32_t c = plz_pack(b.data(), (uint32_t)b.size(), g_table, nullptr, 0);
        for (int k = 0; k < 1 + trial * 20; k++) b[rnd() % b.size()] = (uint8_t)rnd();
        Bytes out(c);
        uint32_t w = plz_pack(b.data(), (uint32_t)b.size(), g_table, out.data(), c);
        if (w) {
            out.resize(w);
            CHECK(unpack(out, (uint32_t)b.size(), &back) && back == b, "changed meanwhile, still written: it is what was seen");
        }
    }

    if (fails) { printf("  pagelz_test: %d of %d failed\n", fails, checks); return 1; }
    printf("  pagelz_test ok, %d checks\n", checks);
    return 0;
}
