// A tab's history in `tabs`: lines kept compactly in a ring, the newest kept
// when it is full, wrapped around its end, grown and shrunk; and the keys that
// move a scrolled-back view.
#include "scrollback.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <deque>
#include <vector>

static int checks = 0, fails = 0;
static void ck(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

static std::vector<VtCell> row_of(const char *s, uint16_t w, uint8_t fg = 0, uint8_t at = 0) {
    std::vector<VtCell> r(w, VT_BLANK);
    for (uint16_t i = 0; s[i] && i < w; i++) r[i] = VT_CELL(s[i], fg, at);
    return r;
}

static std::string text(const VtCell *c, uint16_t w) {
    std::string s;
    for (uint16_t i = 0; i < w; i++) s += (char)VT_CH(c[i]);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

static std::string line(const SbRing *r, uint32_t k, uint16_t w = 80) {
    std::vector<VtCell> c(w);
    if (sb_line(r, k, c.data(), w) < 0) return "<none>";
    return text(c.data(), w);
}

int main() {
    printf("scrollback_test\n");
    const uint16_t W = 80;

    // --- plain lines in, the same lines out ---
    {
        std::vector<uint8_t> mem(sb_bytes(1024));
        SbRing *r = sb_init(mem.data(), (uint32_t)mem.size());
        ck(r && r->cap == 1024, "a ring of the size asked");
        ck(line(r, 0) == "<none>", "an empty ring has no lines");
        sb_push(r, row_of("first", W).data(), W);
        sb_push(r, row_of("second line", W).data(), W);
        sb_push(r, row_of("", W).data(), W);
        ck(r->lines == 3 && r->total == 3, "three lines kept");
        ck(line(r, 0) == "", "an empty line is a line");
        ck(line(r, 1) == "second line", "the one before");
        ck(line(r, 2) == "first", "the oldest");
        ck(line(r, 3) == "<none>", "and nothing older");
        // Trimmed: "first" is 5 bytes and its two lengths, not 80 cells.
        ck(r->used == (5 + 2) + (11 + 2) + (0 + 2), "trailing blanks are not kept");
    }

    // --- colours and attributes kept, two bytes a change ---
    {
        std::vector<uint8_t> mem(sb_bytes(512));
        SbRing *r = sb_init(mem.data(), (uint32_t)mem.size());
        std::vector<VtCell> c = row_of("dir file", W);
        for (int i = 0; i < 3; i++) c[i] = VT_CELL(c[i], 4, VT_BOLD);     // "dir" in bold blue
        sb_push(r, c.data(), W);
        std::vector<VtCell> out(W);
        int used = sb_line(r, 0, out.data(), W);
        ck(used == 8, "the cells in use counted");
        ck(out[0] == VT_CELL('d', 4, VT_BOLD) && out[2] == VT_CELL('r', 4, VT_BOLD), "the colour comes back");
        ck(out[3] == VT_BLANK && out[4] == VT_CELL('f', 0, 0), "and goes back to plain where it did");
        ck(out[8] == VT_BLANK && out[79] == VT_BLANK, "padded with blanks");
        ck(r->used == 8 + 4 + 2, "a colour change costs two bytes each way");
        ck(sb_cost(c.data(), W) == 8 + 4 + 2, "sb_cost says the same");
        // A glyph-table cell (0x80+i) is kept as its byte.
        std::vector<VtCell> g = row_of("x", W);
        g[1] = VT_CELL(0x83, 2, 0);
        sb_push(r, g.data(), W);
        sb_line(r, 0, out.data(), W);
        ck(out[1] == VT_CELL(0x83, 2, 0), "a character beyond ASCII keeps its glyph index");
    }

    // --- a line too colourful for one record keeps its text ---
    {
        std::vector<uint8_t> mem(sb_bytes(2048));
        SbRing *r = sb_init(mem.data(), (uint32_t)mem.size());
        const uint16_t w = 132;
        std::vector<VtCell> c(w);
        for (uint16_t i = 0; i < w; i++) c[i] = VT_CELL('a' + i % 26, (i % 2) ? 1 : 2, 0);
        sb_push(r, c.data(), w);
        std::vector<VtCell> out(w);
        int used = sb_line(r, 0, out.data(), w);
        ck(used == w, "all 132 characters kept");
        ck(VT_CH(out[131]) == (uint8_t)('a' + 131 % 26), "to the last");
        ck(out[0] == VT_CELL('a', 0, 0), "without the colours that did not fit");
    }

    // --- full: the oldest go; around the end of the buffer many times ---
    {
        std::vector<uint8_t> mem(sb_bytes(300));
        SbRing *r = sb_init(mem.data(), (uint32_t)mem.size());
        std::deque<std::string> model;
        uint32_t used = 0;
        bool all = true;
        for (int i = 0; i < 2000; i++) {
            char s[64];
            int len = (i * 7) % 50;                      // 0..49 characters, uneven
            int o = snprintf(s, sizeof(s), "%d", i);
            for (int j = o; j < len; j++) s[j] = (char)('A' + (i + j) % 26);
            s[len > o ? len : o] = 0;
            std::string want = s;
            while (!want.empty() && want.back() == ' ') want.pop_back();
            sb_push(r, row_of(s, W).data(), W);
            model.push_back(want);
            used += (uint32_t)want.size() + 2;
            while (used > 300) { used -= (uint32_t)model.front().size() + 2; model.pop_front(); }
            if (r->lines != model.size() || r->used != used) { all = false; break; }
            for (uint32_t k = 0; k < model.size(); k++)
                if (line(r, k) != model[model.size() - 1 - k]) { all = false; break; }
            if (!all) break;
        }
        ck(all, "2000 uneven lines through a 300-byte ring: always the newest, in order");
        ck(r->total == 2000, "every line counted, kept or not");
    }

    // --- a line bigger than the ring is not kept, and breaks nothing ---
    {
        std::vector<uint8_t> mem(sb_bytes(16));
        SbRing *r = sb_init(mem.data(), (uint32_t)mem.size());
        sb_push(r, row_of("short", W).data(), W);
        sb_push(r, row_of("much too long for sixteen bytes", W).data(), W);
        ck(r->lines == 1 && line(r, 0) == "short", "a line that cannot fit is dropped");
    }

    // --- grown and shrunk: the newest kept, the numbering carried ---
    {
        std::vector<uint8_t> a(sb_bytes(200));
        SbRing *r = sb_init(a.data(), (uint32_t)a.size());
        for (int i = 0; i < 40; i++) {
            char s[16]; snprintf(s, sizeof(s), "line %d", i);
            sb_push(r, row_of(s, W).data(), W);
        }
        uint32_t had = r->lines;
        std::string newest = line(r, 0), oldest = line(r, had - 1);
        std::vector<uint8_t> b(sb_bytes(1000));
        SbRing *g = sb_copy(b.data(), (uint32_t)b.size(), r);
        ck(g && g->lines == had && g->total == 40, "grown: everything kept");
        ck(line(g, 0) == newest && line(g, had - 1) == oldest, "in the same order");
        sb_push(g, row_of("after", W).data(), W);
        ck(line(g, 0) == "after" && line(g, 1) == newest, "and it carries on");
        std::vector<uint8_t> c(sb_bytes(40));
        SbRing *s = sb_copy(c.data(), (uint32_t)c.size(), g);
        ck(s && s->lines == 4 && line(s, 0) == "after" && line(s, 3) == "line 37", "shrunk: the newest kept");
        ck(s->total == 41, "the count carries over");
        ck(sb_copy(c.data(), 4, g) == nullptr, "too small for a ring at all");
    }

    // --- the keys of a scrolled-back view ---
    {
        ck(sb_nav_key("\033[A", 3, false) == SBN_UP && sb_nav_key("\033OA", 3, false) == SBN_UP, "Up, both forms");
        ck(sb_nav_key("\033[B", 3, false) == SBN_DOWN, "Down");
        ck(sb_nav_key("\033[5~", 4, false) == SBN_PAGE_UP && sb_nav_key("\033[6~", 4, false) == SBN_PAGE_DOWN, "PgUp PgDn");
        ck(sb_nav_key("\033[5;2~", 6, false) == SBN_PAGE_UP, "Shift+PgUp");
        ck(sb_nav_key("\033[H", 3, false) == SBN_TOP && sb_nav_key("\033[4~", 4, false) == SBN_BOTTOM, "Home End");
        ck(sb_nav_key("\033", 1, false) == SBN_QUIT, "Escape leaves");
        ck(sb_nav_key("k", 1, false) == SBN_OTHER, "scrolled by the wheel, a letter is typed");
        ck(sb_nav_key("k", 1, true) == SBN_UP && sb_nav_key("q", 1, true) == SBN_QUIT, "in the scroll mode, k and q are its own");
        ck(sb_nav_key("G", 1, true) == SBN_BOTTOM && sb_nav_key("g", 1, true) == SBN_TOP, "g G");
        ck(sb_nav_key("x", 1, true) == SBN_OTHER, "anything else leaves and is typed");
        ck(sb_nav_key("\033[C", 3, true) == SBN_OTHER, "Right is not a scroll");

        ck(sb_nav_apply(SBN_UP, 0, 100, 24) == 1, "up a line");
        ck(sb_nav_apply(SBN_PAGE_UP, 0, 100, 24) == 23, "a page is the screen less a line");
        ck(sb_nav_apply(SBN_PAGE_UP, 90, 100, 24) == 100, "no further than the oldest");
        ck(sb_nav_apply(SBN_PAGE_DOWN, 10, 100, 24) == 0, "no further than the live screen");
        ck(sb_nav_apply(SBN_DOWN, 0, 100, 24) == 0, "nor below it");
        ck(sb_nav_apply(SBN_TOP, 5, 100, 24) == 100, "Home: the oldest");
        ck(sb_nav_apply(SBN_UP, 0, 0, 24) == 0, "nothing kept: nowhere to go");
    }

    printf("scrollback_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
