// The in-memory terminal behind each tab of `tabs`: what it shows after the
// output this OS actually produces, fed whole and fed a byte at a time.
#include "vterm.h"

#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

static int checks = 0, fails = 0;
static void ck(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

static void feed(VTerm *vt, const char *s) { vterm_feed(vt, s, (uint32_t)strlen(s)); }
// The same, one byte per call: a serial line, or an SSH packet boundary anywhere.
static void drip(VTerm *vt, const char *s) { for (const char *p = s; *p; p++) vterm_feed(vt, p, 1); }

static std::string rowt(const VTerm *vt, int y) {
    char b[512];
    vterm_row_text(vt, y, b, sizeof(b));
    return b;
}

static std::string g_reply;
static void on_reply(void *, const char *s, uint32_t n) { g_reply.append(s, n); }

// What scrolled off the top, as text, one line each.
static std::vector<std::string> g_off;
static void on_scrolloff(void *, const VtCell *row, uint16_t w) {
    std::string s;
    for (uint16_t x = 0; x < w; x++) s += (char)VT_CH(row[x]);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    g_off.push_back(s);
}
static VTerm *with_history(uint16_t w, uint16_t h) {
    VTerm *vt = vterm_new(w, h);
    vt->scrolloff = on_scrolloff;
    g_off.clear();
    return vt;
}

int main(void) {
    printf("  vterm\n");

    // --- text, lines, the cursor ----------------------------------------------------
    {
        VTerm *vt = vterm_new(20, 5);
        feed(vt, "hello\nworld");
        ck(rowt(vt, 0) == "hello" && rowt(vt, 1) == "world", "LF is a new line at column 0");
        ck(vt->cx == 5 && vt->cy == 1, "the cursor after the text");
        feed(vt, "\rW");
        ck(rowt(vt, 1) == "World", "CR goes back to column 0");
        feed(vt, "\b\bxy");
        ck(rowt(vt, 1) == "xyrld", "backspace moves left, stops at column 0, and does not erase");
        feed(vt, "\r\n\tT");
        ck(vt->cx == 9 && rowt(vt, 2) == "        T", "a tab goes to the next multiple of 8");
        vterm_free(vt);
    }

    // --- wrapping is lazy, as xterm's is ----------------------------------------------
    {
        VTerm *vt = vterm_new(10, 4);
        feed(vt, "0123456789\nnext");
        ck(rowt(vt, 0) == "0123456789" && rowt(vt, 1) == "next",
           "a line exactly as wide as the screen and a newline leave no blank line");
        feed(vt, "\nabcdefghijKL");
        ck(rowt(vt, 2) == "abcdefghij" && rowt(vt, 3) == "KL", "the eleventh character wraps");
        vterm_free(vt);
    }

    // --- scrolling ---------------------------------------------------------------------
    {
        VTerm *vt = vterm_new(10, 3);
        feed(vt, "a\nb\nc\nd");
        ck(rowt(vt, 0) == "b" && rowt(vt, 1) == "c" && rowt(vt, 2) == "d", "the bottom line scrolls up");
        // A scroll region: rows 1..2 scroll, row 0 stays.
        VTerm *v2 = vterm_new(10, 4);
        feed(v2, "top\033[2;4r\033[4;1Hx\ny\nz");
        ck(rowt(v2, 0) == "top", "outside the region nothing moves");
        ck(rowt(v2, 1) == "x" && rowt(v2, 2) == "y" && rowt(v2, 3) == "z", "inside it, it scrolls");
        feed(v2, "\033[r\033[1;1H\033M");
        ck(rowt(v2, 0) == "" && rowt(v2, 1) == "top", "reverse index at the top scrolls down");
        vterm_free(vt);
        vterm_free(v2);
    }

    // --- cursor movement and erasing ---------------------------------------------------
    {
        VTerm *vt = vterm_new(20, 5);
        feed(vt, "\033[3;5Hx\033[1;1Hy\033[2Bz\033[5Ga\033[A\033[2Cb");
        ck(rowt(vt, 0) == "y", "CUP home");
        ck(rowt(vt, 2) == " z  a", "CUD from there, then CHA over the x");
        ck(rowt(vt, 1) == "       b", "CUU and CUF");
        VTerm *e = vterm_new(10, 3);
        feed(e, "abcdefghij\r\n0123456789\r\nABCDEFGHIJ\033[2;5H\033[K");
        ck(rowt(e, 1) == "0123", "EL 0 erases to the end of the line");
        feed(e, "\033[1K");
        ck(rowt(e, 1) == "", "EL 1 erases to the cursor");
        feed(e, "\033[J");
        ck(rowt(e, 0) == "abcdefghij" && rowt(e, 2) == "", "ED 0 erases below");
        feed(e, "\033[2J");
        ck(rowt(e, 0) == "", "ED 2 erases everything");
        vterm_free(vt);
        vterm_free(e);
    }

    // --- the line editor's own sequences: insert, delete, the ghost text ----------------
    {
        VTerm *vt = vterm_new(30, 3);
        feed(vt, "root@vela:/> ls\033[90mblk\033[0m\033[3D");
        ck(rowt(vt, 0) == "root@vela:/> lsblk", "the grey suggestion is drawn");
        ck(VT_FG(vterm_at(vt, 15, 0)) == 8, "in grey");
        ck(vt->cx == 15, "and the cursor goes back over it");
        feed(vt, "\033[K");
        ck(rowt(vt, 0) == "root@vela:/> ls", "and is erased");
        feed(vt, "\033[1;3H\033[2P");
        ck(rowt(vt, 0) == "ro@vela:/> ls", "DCH deletes characters");
        feed(vt, "\033[2@");
        ck(rowt(vt, 0) == "ro  @vela:/> ls", "ICH inserts blanks");
        VTerm *l = vterm_new(5, 4);
        feed(l, "a\nb\nc\nd\033[2;1H\033[L");
        ck(rowt(l, 1) == "" && rowt(l, 2) == "b" && rowt(l, 3) == "c", "IL inserts a line");
        feed(l, "\033[2M");
        ck(rowt(l, 1) == "c" && rowt(l, 2) == "", "DL deletes lines");
        vterm_free(vt);
        vterm_free(l);
    }

    // --- colours and attributes ---------------------------------------------------------
    {
        VTerm *vt = vterm_new(40, 2);
        // out_ok's shape: "\033[96m[\033[97m@\033[96m] \033[0mmsg"
        feed(vt, "\033[96m[\033[97m@\033[96m] \033[0mok \033[1;31mR\033[7mV\033[22;27mn\033[0;2;4mu");
        ck(VT_FG(vterm_at(vt, 0, 0)) == 14 && VT_FG(vterm_at(vt, 1, 0)) == 15, "bright colours");
        ck(VT_FG(vterm_at(vt, 4, 0)) == 0 && VT_AT(vterm_at(vt, 4, 0)) == 0, "reset");
        ck(VT_FG(vterm_at(vt, 7, 0)) == 1 && VT_AT(vterm_at(vt, 7, 0)) == VT_BOLD, "bold red");
        ck(VT_AT(vterm_at(vt, 8, 0)) == (VT_BOLD | VT_REV), "reverse added");
        ck(VT_FG(vterm_at(vt, 9, 0)) == 1 && VT_AT(vterm_at(vt, 9, 0)) == 0, "22 and 27 take them off");
        ck(VT_AT(vterm_at(vt, 10, 0)) == (VT_DIM | VT_UNDER), "dim and underline");
        feed(vt, "\033[0m\033[38;5;2mg\033[38;2;1;2;3mt\033[41mb");
        ck(VT_FG(vterm_at(vt, 11, 0)) == 2, "256-colour index below 8");
        ck(VT_FG(vterm_at(vt, 12, 0)) == 0, "truecolour falls back to default, consumed whole");
        ck(VT_CH(vterm_at(vt, 13, 0)) == 'b', "a background is consumed, not printed");
        vterm_free(vt);
    }

    // --- UTF-8: the prompt's bullets, split anywhere --------------------------------------
    {
        VTerm *vt = vterm_new(20, 2);
        drip(vt, "x \xe2\x80\xa2\xe2\x80\xa2>  \xc2\xb0" "C");
        ck(rowt(vt, 0) == "x \xe2\x80\xa2\xe2\x80\xa2>  \xc2\xb0" "C", "UTF-8 round-trips, byte by byte");
        ck(vt->nglyph == 2, "each different character takes one glyph slot");
        ck(vt->cx == 9, "a character beyond ASCII is one column");
        feed(vt, "\xe2\x80" "A");
        ck(rowt(vt, 0).find("?A") != std::string::npos, "a broken sequence is a '?' and what follows survives");
        VTerm *g = vterm_new(80, 1);
        for (unsigned cp = 0x2500; cp < 0x2500 + VT_GLYPHS + 3; cp++) {
            char b[4] = {(char)(0xE0 | (cp >> 12)), (char)(0x80 | ((cp >> 6) & 0x3F)), (char)(0x80 | (cp & 0x3F)), 0};
            feed(g, b);
        }
        ck(VT_CH(vterm_at(g, VT_GLYPHS + 1, 0)) == '?', "past the glyph table, a '?'");
        vterm_free(vt);
        vterm_free(g);
    }

    // --- sequences split across feeds, and ones it does not know -------------------------
    {
        VTerm *vt = vterm_new(20, 3);
        drip(vt, "\033[2;3Hab\033[1;31mc");
        ck(rowt(vt, 1) == "  abc" && VT_FG(vterm_at(vt, 4, 1)) == 1, "byte at a time");
        feed(vt, "\033]0;a title\007d\033[>4;1me\033P$q\033\\f\033(Bg");
        ck(rowt(vt, 1) == "  abcdefg", "OSC, private CSI, DCS and charset selects are consumed whole");
        feed(vt, "\033[999;999Hz");
        ck(vt->cx == 19 && vt->cy == 2, "a position past the screen clamps");
        vterm_free(vt);
    }

    // --- the alternate screen, as tuiterm uses it ---------------------------------------------
    {
        VTerm *vt = vterm_new(20, 4);
        feed(vt, "shell line\nprompt> ");
        uint16_t cx = vt->cx, cy = vt->cy;
        feed(vt, "\033[?1049h\033[?25l\033[?1000h\033[?1002h\033[?1006h\033[2J\033[1;1Happ screen");
        ck(vt->alt && !vt->cursor_on, "an app takes the alternate screen and hides the cursor");
        ck(vt->mouse == (VT_MOUSE_CLICK | VT_MOUSE_DRAG | VT_MOUSE_SGR), "and asks for the mouse");
        ck(rowt(vt, 0) == "app screen" && rowt(vt, 1) == "", "drawing on a clear screen");
        feed(vt, "\033[?1000l\033[?1002l\033[?1006l\033[0m\033[?25h\033[?1049l");
        ck(!vt->alt && vt->cursor_on && vt->mouse == 0, "and gives it all back");
        ck(rowt(vt, 0) == "shell line" && rowt(vt, 1) == "prompt>", "the shell's screen comes back");
        ck(vt->cx == cx && vt->cy == cy, "with the cursor where it was");
        vterm_free(vt);
    }

    // --- answers ----------------------------------------------------------------------------
    {
        VTerm *vt = vterm_new(20, 5);
        vt->reply = on_reply;
        g_reply.clear();
        feed(vt, "\033[3;7H\033[6n\033[5n");
        ck(g_reply == "\033[3;7R\033[0n", "the cursor position report and status are answered");
        vterm_free(vt);
    }

    // --- what changed ---------------------------------------------------------------------------
    {
        VTerm *vt = vterm_new(20, 4);
        uint16_t lo, hi;
        for (uint16_t y = 0; y < 4; y++) (void)vterm_take_dirty(vt, y, &lo, &hi);
        ck(!vterm_take_dirty(vt, 0, &lo, &hi), "nothing changed yet");
        uint32_t seq = vt->seq;
        feed(vt, "\033[2;6Hab");
        ck(vterm_take_dirty(vt, 1, &lo, &hi) && lo == 5 && hi == 7, "only the cells written");
        ck(!vterm_take_dirty(vt, 1, &lo, &hi), "taken once");
        ck(!vterm_take_dirty(vt, 0, &lo, &hi), "other rows untouched");
        ck(vt->seq != seq, "and the sequence moved on");
        feed(vt, "\033[4;1H\n");
        bool all = true;
        for (uint16_t y = 0; y < 4; y++) all = all && vterm_take_dirty(vt, y, &lo, &hi) && lo == 0 && hi == 20;
        ck(all, "a scroll changes every row");
        vterm_free(vt);
    }

    // --- resizing, and moving the block ------------------------------------------------------------
    {
        VTerm *vt = vterm_new(20, 6);
        feed(vt, "1\n2\n3\n4\n5\nprompt> ");
        VTerm *r = vterm_resize(vt, 10, 3);
        ck(r && r->w == 10 && r->h == 3, "the new size");
        ck(rowt(r, 2) == "prompt>" && rowt(r, 0) == "4", "the cursor's row is kept on screen");
        ck(r->cy == 2 && r->cx == 8, "and the cursor with it");
        feed(r, "x");
        ck(rowt(r, 2) == "prompt> x", "and it keeps working");
        // The block moved somewhere else as it stands, then rebound.
        static unsigned char other[4096];
        memcpy(other, r, vterm_bytes(10, 3));
        VTerm *m = (VTerm *)other;
        vterm_rebind(m);
        feed(m, "y");
        ck(rowt(m, 2) == "prompt> xy", "after a move and a rebind");
        vterm_free(r);
    }

    // --- drawing onto a real terminal ----------------------------------------------------------------
    {
        VTerm *vt = vterm_new(20, 1);
        feed(vt, "ab\033[1;36mcd\033[0m\xe2\x80\xa2");
        uint16_t pen = VT_PEN_UNKNOWN;
        char out[128];
        uint32_t done = 0;
        uint32_t n = vterm_render(vt->cells, 5, vt->glyph, vt->nglyph, &pen, out, sizeof(out), &done);
        std::string s(out, n);
        ck(s == "\033[0mab\033[0;1;36mcd\033[0m\xe2\x80\xa2", "one SGR per change of colour, glyphs as UTF-8");
        ck(done == 5, "every cell");
        n = vterm_render(vt->cells, 2, vt->glyph, vt->nglyph, &pen, out, sizeof(out), &done);
        ck(std::string(out, n) == "ab", "the pen carries over: no SGR when nothing changed");
        n = vterm_render(vt->cells, 5, vt->glyph, vt->nglyph, &pen, out, 8, &done);
        ck(done < 5 && n <= 8, "stops before overflowing, at a cell boundary");
        vterm_free(vt);
    }

    // --- what scrolls off the top goes to the history (tabs' scrollback) ---
    {
        VTerm *vt = with_history(20, 4);
        for (int i = 1; i <= 10; i++) { char b[16]; snprintf(b, sizeof(b), "line %d\n", i); drip(vt, b); }
        ck(g_off.size() == 7, "ten lines and the cursor's row on four rows: seven scrolled off");
        ck(g_off.size() == 7 && g_off[0] == "line 1" && g_off[6] == "line 7", "the oldest first, in order");
        ck(rowt(vt, 0) == "line 8", "and the screen kept the newest");
        g_off.clear();
        feed(vt, "abcdefghijklmnopqrstuvwxyz");                    // wraps past column 20
        ck(g_off.size() == 1 && g_off[0] == "line 8", "a wrapped line scrolls the top off too");
        g_off.clear();
        feed(vt, "\033[2S");
        ck(g_off.size() == 2 && g_off[0] == "line 9", "CSI S: the rows it scrolls off");
        vterm_free(vt);
    }
    {
        VTerm *vt = with_history(20, 4);
        feed(vt, "top\n\033[2;4r\033[4;1H");
        feed(vt, "\na\nb\nc");
        ck(g_off.empty(), "a scroll region below the top line keeps nothing (a status line's app)");
        feed(vt, "\033[r\033[1;1H\033[M");
        ck(g_off.empty(), "nor does deleting the top line");
        feed(vt, "\033[?1049h\033[4;1H\nx\ny\nz");
        ck(g_off.empty(), "nor the alternate screen: a full-screen app's lines are its own");
        feed(vt, "\033[?1049l\033[4;1H\nback");
        ck(g_off.size() == 1, "back on the main screen, kept again");
        vterm_free(vt);
    }
    {
        VTerm *vt = with_history(20, 6);
        feed(vt, "one\ntwo\nthree\nfour\nfive\n$ ");
        vt = vterm_resize(vt, 20, 3);
        ck(g_off.size() == 3 && g_off[0] == "one" && g_off[2] == "three",
           "made shorter: the rows cut off the top go to the history");
        ck(rowt(vt, 2) == "$", "and the prompt stays on screen");
        vterm_free(vt);
    }
    {
        // The glyph table only grows: an index kept in the history still means
        // the same character after a reset.
        VTerm *vt = vterm_new(20, 3);
        feed(vt, "\xe2\x80\xa2");
        uint8_t idx = VT_CH(vterm_at(vt, 0, 0));
        feed(vt, "\033c\xc2\xb0");
        ck(vt->nglyph == 2 && vt->glyph[idx - 0x80] == 0x2022, "ESC c leaves the glyph table as it was");
        VTerm *big = vterm_resize(vt, 30, 4);
        ck(big && big->nglyph == 2 && big->glyph[idx - 0x80] == 0x2022, "and so does a resize");
        vterm_free(big);
    }

    printf("  vterm: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
