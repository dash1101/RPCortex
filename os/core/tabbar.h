// The pure parts of `tabs` (shell/tabs.cpp): the bar along the top, and what
// the keys typed into it mean.
//
// THE BAR is one row as wide as the window: the tabs on the left, the active
// one standing out, and status widgets on the right (clock, CPU, memory, free
// space, disk activity). When the window is narrow the widgets go first, from
// the right; when there are more tabs than fit, the strip scrolls, with '<' and
// '>' saying there are more, and the active tab is always kept in view.
//
// THE KEYS pass through to the tab untouched, except for:
//   the prefix key (Ctrl+B unless Tabs.Prefix says otherwise), then one of
//     c new   x close   n / p or Right / Left  next / previous   0-9 jump
//     l the last one used   , rename   < > scroll the strip   r redraw
//     [ scroll back through the tab's history (PgUp: and up a page, as tmux)
//     ? help   d leave tabs   and the prefix again sends it to the tab;
//   Shift+PgUp / Shift+PgDn, which scroll the history (most terminals keep
//     these for their own scrollback and never send them; the wheel is the
//     way that works everywhere, as a mouse report);
//   Alt+1..9 to jump, Alt+Left / Alt+Right for previous and next, in either of
//     the forms terminals send them (xterm's CSI 1;3D, PuTTY's ESC ESC [ D);
//   mouse reports, which are the multiplexer's to place (a click on the bar
//     picks a tab; below it, it belongs to the tab if the tab asked for one);
//   the terminal's answer to "how big are you" (CSI rows;cols R), which is how
//     the USB console's size is followed.
//
// Ctrl+Alt+F1..F12, which a Linux console uses for this, is taken by most
// desktops before a terminal sees it, so it is not used.
#ifndef RPC_TABBAR_H
#define RPC_TABBAR_H

#include <stdint.h>
#include "vterm.h"

#define TAB_NAME_MAX   16
#define TABBAR_MAX_W   256

struct TabLabel {
    char name[TAB_NAME_MAX];   // as it is shown: the user's name, or what is running
    bool activity;             // output arrived while another tab was showing
    bool bell;
};

// Hit map values beside a tab's index.
#define TABHIT_NONE    (-1)
#define TABHIT_LEFT    (-2)    // the '<': scroll the strip left
#define TABHIT_RIGHT   (-3)    // the '>'

struct TabBar {
    VtCell  cells[TABBAR_MAX_W];
    int8_t  hit[TABBAR_MAX_W];
    uint16_t width;
    uint8_t first;             // the first tab drawn (the strip's scroll)
    uint8_t widgets_shown;
};

// Lay out the bar. `first` is where the strip was scrolled to; the result says
// where it is now (moved so the active tab is in view). `msg`, when given,
// takes the place of the tabs (a question, a rename, a refusal). Widgets are in
// the order they are wanted; the last ones are dropped first.
void tabbar_layout(TabBar *out, uint16_t width, const TabLabel *tabs, uint8_t n, uint8_t active,
                   uint8_t first, const char *const *widgets, uint8_t nwidgets, const char *msg);

// --- keys -------------------------------------------------------------------------

enum TabAct {
    TA_NONE = 0,
    TA_BYTES,          // pass `bytes` to the active tab
    TA_PREFIX,         // the prefix was pressed: say so on the bar
    TA_NEW, TA_CLOSE, TA_NEXT, TA_PREV, TA_GOTO, TA_LAST, TA_RENAME,
    TA_SCROLL_LEFT, TA_SCROLL_RIGHT, TA_REDRAW, TA_HELP, TA_LEAVE,
    TA_MOUSE,          // a mouse report: button, x, y (0-based), release
    TA_SIZE,           // the terminal says it is x columns by y rows
    TA_HISTORY,        // the tab's history: `arg` is one of TH_*
    TA_KEEP,           // a report the terminal sent on its own (mouse motion, focus) while the
                       // prefix waited: swallowed, and the prefix stays armed
};

// TA_HISTORY's arg.
enum { TH_MODE = 0,    // Ctrl+B [: the scroll mode, where it is
       TH_MODE_PAGE,   // Ctrl+B PgUp: the scroll mode, a page up
       TH_PAGE_UP,     // Shift+PgUp
       TH_PAGE_DOWN }; // Shift+PgDn

struct TabKeyOut {
    uint8_t  act;
    int      arg;              // TA_GOTO: the tab (0-based)
    uint16_t x, y;
    uint16_t button;           // TA_MOUSE: the SGR button code (64/65 the wheel)
    bool     release;
    uint8_t  n;
    char     bytes[32];
};

#define TABKEY_BUF 32
struct TabKeys {
    uint8_t  prefix;           // the byte: 0x02 for Ctrl+B
    bool     armed;            // the prefix came; the next key is a command
    uint8_t  buf[TABKEY_BUF];
    uint8_t  len;
    uint32_t esc_ms;
};

void tabkeys_init(TabKeys *k, uint8_t prefix);
// One byte in. True when it completes something, described in *out.
bool tabkeys_feed(TabKeys *k, uint8_t b, uint32_t now_ms, TabKeyOut *out);
// An Escape (or a sequence) that nothing has followed for long enough is passed
// on as it is. Called when no byte is waiting.
bool tabkeys_timeout(TabKeys *k, uint32_t now_ms, TabKeyOut *out);

// A mouse report for a tab: the same click, with the row moved up past the bar.
uint32_t tabkeys_mouse_encode(uint16_t button, uint16_t x, uint16_t y, bool release, char *out, uint32_t cap);

// --- renaming -----------------------------------------------------------------------

enum { TE_EDITING = 0, TE_DONE, TE_CANCEL };
// One key into a name being typed: printable characters, Backspace, Enter
// (done), Escape or Ctrl+C (cancel).
int tabedit_key(char *name, uint32_t cap, int key);

#endif  // RPC_TABBAR_H
