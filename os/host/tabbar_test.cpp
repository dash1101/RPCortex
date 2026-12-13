// The bar along the top of `tabs` at different widths, and the keys typed
// into it: which are commands, and that everything else reaches the tab intact.
#include "tabbar.h"

#include <stdio.h>
#include <string.h>
#include <string>

static int checks = 0, fails = 0;
static void ck(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

static std::string text(const TabBar &b) {
    std::string s;
    for (uint16_t x = 0; x < b.width; x++) s += (char)VT_CH(b.cells[x]);
    return s;
}

static TabLabel L(const char *name, bool act = false) {
    TabLabel t;
    memset(&t, 0, sizeof(t));
    snprintf(t.name, sizeof(t.name), "%s", name);
    t.activity = act;
    return t;
}

static const char *const kW[] = {"12:04", "CPU 12%", "Mem 62%", "Free 1.2M", "IO 3%"};

// Feed a string; collect what came out, the bytes passed joined up.
struct Run { std::string bytes; int acts[16]; int nacts; TabKeyOut last; };
static Run keys(const char *s, uint8_t prefix = 0x02, uint32_t gap_ms = 0) {
    TabKeys k; tabkeys_init(&k, prefix);
    Run r; r.nacts = 0; memset(&r.last, 0, sizeof(r.last));
    uint32_t t = 1000;
    for (const char *p = s; *p; p++) {
        TabKeyOut o;
        if (tabkeys_feed(&k, (uint8_t)*p, t, &o)) {
            if (o.act == TA_BYTES) r.bytes.append(o.bytes, o.n);
            else if (r.nacts < 16) { r.acts[r.nacts++] = o.act; r.last = o; }
        }
        t += gap_ms;
    }
    TabKeyOut o;
    if (tabkeys_timeout(&k, t + 1000, &o)) {
        if (o.act == TA_BYTES) r.bytes.append(o.bytes, o.n);
        else if (r.nacts < 16) { r.acts[r.nacts++] = o.act; r.last = o; }
    }
    return r;
}

int main(void) {
    printf("  tabbar\n");

    // --- a roomy window: every tab and every widget ---------------------------------
    {
        TabLabel t[3] = {L("sh"), L("htop"), L("edit", true)};
        TabBar b;
        tabbar_layout(&b, 100, t, 3, 1, 0, kW, 5, nullptr);
        std::string s = text(b);
        ck(s.find(" 1:sh ") == 0, "the first tab at the left");
        ck(s.find(" 2:htop ") != std::string::npos && s.find(" 3:edit+ ") != std::string::npos,
           "the others, the one with news marked +");
        ck(b.widgets_shown == 5, "every widget at 100 columns");
        ck(s.find("12:04") != std::string::npos && s.rfind("IO 3% ") == s.size() - 6, "right-aligned, in order");
        int at = (int)s.find(" 2:htop ");
        ck(VT_AT(b.cells[at + 1]) == VT_BOLD && VT_FG(b.cells[at + 1]) == 6, "the active tab bold cyan");
        ck(VT_AT(b.cells[0]) & VT_REV, "the others drawn reversed, as the bar is");
        ck(b.hit[at + 3] == 1 && b.hit[0] == 0 && b.hit[99] == TABHIT_NONE, "a click on a tab finds it");
    }

    // --- narrower: widgets go from the right ------------------------------------------
    {
        TabLabel t[3] = {L("sh"), L("htop"), L("edit")};
        TabBar b;
        tabbar_layout(&b, 80, t, 3, 0, 0, kW, 5, nullptr);
        ck(b.widgets_shown == 5, "80 columns: all five still fit");
        tabbar_layout(&b, 70, t, 3, 0, 0, kW, 5, nullptr);
        ck(b.widgets_shown == 4, "70 columns: the last widget goes");
        ck(text(b).find("IO 3%") == std::string::npos && text(b).find("Free 1.2M") != std::string::npos,
           "the last one, not another");
        tabbar_layout(&b, 40, t, 3, 0, 0, kW, 5, nullptr);
        ck(b.widgets_shown == 2, "40 columns: two widgets");
        tabbar_layout(&b, 24, t, 3, 0, 0, kW, 5, nullptr);
        ck(b.widgets_shown == 1, "24 columns: the clock");
        tabbar_layout(&b, 20, t, 3, 0, 0, kW, 5, nullptr);
        ck(b.widgets_shown == 0, "20 columns: none, the tabs keep their room");
        ck(text(b).find(" 1:sh ") == 0, "and the tabs are still there");
    }

    // --- too many tabs: the strip scrolls to keep the active one in view -------------
    {
        TabLabel t[9];
        for (int i = 0; i < 9; i++) t[i] = L("shell");
        TabBar b;
        tabbar_layout(&b, 40, t, 9, 0, 0, kW, 0, nullptr);
        std::string s = text(b);
        ck(s[39] == '>' && b.hit[39] == TABHIT_RIGHT, "a '>' says there are more to the right");
        ck(s[0] == ' ', "and none to the left");
        tabbar_layout(&b, 40, t, 9, 8, 0, kW, 0, nullptr);
        s = text(b);
        ck(s.find(" 9:shell ") != std::string::npos, "the active one is scrolled into view");
        ck(s[0] == '<' && b.hit[0] == TABHIT_LEFT, "with a '<' for those off to the left");
        ck(b.first > 0, "and the strip remembers where it is");
        uint8_t first = b.first;
        tabbar_layout(&b, 40, t, 9, 7, first, kW, 0, nullptr);
        ck(b.first == first, "moving to a tab already in view does not scroll");
        tabbar_layout(&b, 40, t, 9, 0, first, kW, 0, nullptr);
        ck(b.first == 0, "going back to the first scrolls back");
    }

    // --- a window too narrow for one tab -----------------------------------------------
    {
        TabLabel t[2] = {L("a-long-name-here"), L("b")};
        TabBar b;
        tabbar_layout(&b, 10, t, 2, 0, 0, kW, 5, nullptr);
        ck(b.width == 10 && b.widgets_shown == 0, "no widgets");
        ck(text(b).find("1:a-long") == 1, "what fits of the active tab");
    }

    // --- a message takes the tabs' place -----------------------------------------------
    {
        TabLabel t[1] = {L("sh")};
        TabBar b;
        tabbar_layout(&b, 60, t, 1, 0, 0, kW, 5, "Rename tab 1: sh_");
        ck(text(b).find("Rename tab 1: sh_") == 1, "the message is shown");
        ck(text(b).find("1:sh ") == std::string::npos, "instead of the tabs");
        ck(b.widgets_shown > 0, "with the widgets still there");
        const char *longmsg = "No memory for another tab: it needs 15 KB; 20 KB is free, 12 KB kept back.";
        tabbar_layout(&b, 100, t, 1, 0, 0, kW, 5, longmsg);
        ck(text(b).find(longmsg) == 1, "a long message is shown whole");
        ck(b.widgets_shown < 5, "the widgets making room for it");
    }

    // --- keys: everything that is not a command passes through intact ---------------------
    {
        Run r = keys("ls -l\r");
        ck(r.bytes == "ls -l\r" && r.nacts == 0, "plain typing passes");
        r = keys("\033[A\033[1;5D\033OP\x03\x7f");
        ck(r.bytes == "\033[A\033[1;5D\033OP\x03\x7f", "arrows, Ctrl+Left, F1, Ctrl+C and Backspace pass whole");
        r = keys("\033");
        ck(r.bytes == "\033" && r.nacts == 0, "a lone Escape passes after its timeout");
        r = keys("\033[<0;5;7M");
        ck(r.nacts == 1 && r.acts[0] == TA_MOUSE && r.last.x == 4 && r.last.y == 6 && !r.last.release,
           "a mouse press is the multiplexer's to place, 0-based");
        r = keys("\033[<65;1;1m");
        ck(r.last.button == 65 && r.last.release, "the wheel and releases too");
    }

    // --- the prefix ---------------------------------------------------------------------------
    {
        Run r = keys("\x02" "c");
        ck(r.nacts == 2 && r.acts[0] == TA_PREFIX && r.acts[1] == TA_NEW && r.bytes.empty(),
           "Ctrl+B c is a new tab, and nothing reaches the tab");
        r = keys("\x02n\x02p\x02x\x02l\x02,\x02<\x02>\x02r\x02?\x02d");
        int want[] = {TA_NEXT, TA_PREV, TA_CLOSE, TA_LAST, TA_RENAME, TA_SCROLL_LEFT, TA_SCROLL_RIGHT,
                      TA_REDRAW, TA_HELP, TA_LEAVE};
        bool all = r.nacts == 16 || r.nacts == 20;
        int j = 0;
        for (int i = 0; i < r.nacts && j < 10; i++) if (r.acts[i] != TA_PREFIX) all = all && r.acts[i] == want[j++];
        ck(j >= 8 && all, "every command letter");
        r = keys("\x02" "3");
        ck(r.last.act == TA_GOTO && r.last.arg == 2, "Ctrl+B 3 is the third tab");
        r = keys("\x02" "0");
        ck(r.last.act == TA_GOTO && r.last.arg == 9, "and 0 the tenth");
        r = keys("\x02\x02");
        ck(r.bytes == "\x02", "the prefix twice sends it to the tab");
        r = keys("\x02z" "a");
        ck(r.bytes == "a", "an unknown command is swallowed, and typing carries on after it");
        r = keys("\x02\033[C\x02\033[D");
        ck(r.nacts == 4 && r.acts[1] == TA_NEXT && r.acts[3] == TA_PREV, "the prefix and an arrow");
        r = keys("\x01" "c", 0x01);
        ck(r.last.act == TA_NEW, "another prefix when asked for");
        r = keys("\x02", 0x01);
        ck(r.bytes == "\x02", "and then Ctrl+B is an ordinary key");
    }

    // --- the history: Ctrl+B [, Ctrl+B PgUp, Shift+PgUp / PgDn ---------------------------------
    {
        Run r = keys("\x02[");
        ck(r.last.act == TA_HISTORY && r.last.arg == TH_MODE && r.bytes.empty(), "Ctrl+B [ is the scroll mode, as tmux");
        r = keys("\x02\033[5~");
        ck(r.last.act == TA_HISTORY && r.last.arg == TH_MODE_PAGE && r.bytes.empty(), "Ctrl+B PgUp, and a page up");
        r = keys("\033[5;2~");
        ck(r.nacts == 1 && r.last.act == TA_HISTORY && r.last.arg == TH_PAGE_UP && r.bytes.empty(), "Shift+PgUp");
        r = keys("\033[6;2~");
        ck(r.last.act == TA_HISTORY && r.last.arg == TH_PAGE_DOWN, "Shift+PgDn");
        r = keys("\033[5~\033[6~\033[5;5~");
        ck(r.bytes == "\033[5~\033[6~\033[5;5~" && r.nacts == 0, "PgUp, PgDn and Ctrl+PgUp alone are the tab's");
        r = keys("\x02]");
        ck(r.last.act == TA_NONE && r.bytes.empty(), "Ctrl+B ] is nothing now (it was the bar's scroll)");
    }

    // --- the prefix waits: a report the terminal sends on its own must not cancel it ------------
    {
        // Ctrl+B, then the mouse moves (mode 1003 reports every motion), then c.
        Run r = keys("\x02\033[<35;10;5Mc");
        ck(r.nacts == 3 && r.acts[0] == TA_PREFIX && r.acts[1] == TA_KEEP && r.acts[2] == TA_NEW && r.bytes.empty(),
           "Ctrl+B, a mouse move, c: still a new tab");
        r = keys("\x02\033[<35;10;5M\033[<35;11;5Mn");
        ck(r.last.act == TA_NEXT && r.bytes.empty(), "Ctrl+B, two mouse moves, n: still the next tab");
        // Focus reports (CSI I, CSI O) when the window gains or loses the pointer.
        r = keys("\x02\033[Oc");
        ck(r.last.act == TA_NEW && r.bytes.empty(), "Ctrl+B, a focus-out report, c: still a new tab");
        r = keys("\x02\033[Ic");
        ck(r.last.act == TA_NEW && r.bytes.empty(), "Ctrl+B, a focus-in report, c: still a new tab");
        // A click does cancel: the user moved on.
        r = keys("\x02\033[<0;10;5Mc");
        ck(r.bytes == "c", "Ctrl+B, a click, then c: the c is typed, the prefix was dropped");
        // Slowly typed: the prefix never times out on its own while nothing else arrives.
        r = keys("\x02" "c", 0x02, 5000);
        ck(r.last.act == TA_NEW, "Ctrl+B, five seconds, c: still a new tab");
    }

    // --- Alt, in both forms terminals send it ---------------------------------------------------
    {
        Run r = keys("\033" "4");
        ck(r.last.act == TA_GOTO && r.last.arg == 3 && r.bytes.empty(), "Alt+4");
        r = keys("\033[1;3C\033[1;3D");
        ck(r.nacts == 2 && r.acts[0] == TA_NEXT && r.acts[1] == TA_PREV, "Alt+arrows, xterm's way");
        r = keys("\033\033[C\033\033[D");
        ck(r.nacts == 2 && r.acts[0] == TA_NEXT && r.acts[1] == TA_PREV, "Alt+arrows, PuTTY's way");
        r = keys("\033b\033\033");
        ck(r.bytes == "\033b\033\033", "other Alt keys and a double Escape pass");
    }

    // --- the size probe's answer ---------------------------------------------------------------
    {
        Run r = keys("\033[50;132R");
        ck(r.last.act == TA_SIZE && r.last.x == 132 && r.last.y == 50, "a cursor report is the window size");
        r = keys("\033[1;2R");
        ck(r.bytes == "\033[1;2R" && r.nacts == 0, "Shift+F3, which looks like one, still passes");
    }

    // --- split anywhere: a byte at a time with time between --------------------------------------
    {
        Run r = keys("\033[1;3Cx\033[<0;3;1M", 0x02, 5);
        ck(r.nacts == 2 && r.acts[0] == TA_NEXT && r.acts[1] == TA_MOUSE && r.bytes == "x",
           "sequences arriving a byte every 5 ms");
    }

    // --- a click for a tab is re-encoded one row up ------------------------------------------------
    {
        char b[32];
        uint32_t n = tabkeys_mouse_encode(0, 4, 5, false, b, sizeof(b));
        ck(std::string(b, n) == "\033[<0;5;6M", "SGR mouse, 1-based on the wire");
    }

    // --- renaming ----------------------------------------------------------------------------------
    {
        char name[TAB_NAME_MAX] = "sh";
        ck(tabedit_key(name, sizeof(name), 0x7f) == TE_EDITING && !strcmp(name, "s"), "backspace");
        tabedit_key(name, sizeof(name), 'x');
        ck(!strcmp(name, "sx"), "typing");
        for (int i = 0; i < 40; i++) tabedit_key(name, sizeof(name), 'a');
        ck(strlen(name) == TAB_NAME_MAX - 1, "never past the room");
        ck(tabedit_key(name, sizeof(name), '\r') == TE_DONE, "Enter is done");
        ck(tabedit_key(name, sizeof(name), 0x1b) == TE_CANCEL, "Escape cancels");
        tabedit_key(name, sizeof(name), 0x15);
        ck(name[0] == 0, "Ctrl+U clears");
    }

    printf("  tabbar: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
