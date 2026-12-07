// A terminal, in memory: what a screen would show after a stream of output.
//
// `tabs` (shell/tabs.cpp) gives each tab its own shell, and what that shell and
// the programs it runs print has to go somewhere while the tab is not the one
// on screen, and be put back exactly when it is. So each tab's output is fed
// through this, which does what a terminal does with it - moves the cursor,
// wraps, scrolls, erases, colours, switches to the alternate screen for a
// full-screen app - into a grid of cells. Switching to a tab repaints the real
// terminal from its grid; the program in the tab never knows.
//
// What it understands is what this OS prints, and a little more: text, CR, LF,
// backspace, tab, UTF-8; the CSI cursor and erase sequences, insert and delete
// of lines and characters, scroll regions, SGR attributes and the sixteen
// foreground colours; the cursor's visibility, the alternate screen (1049),
// mouse reporting (1000/1002/1006), save and restore, and the cursor-position
// report (answered through a callback). Anything else is consumed whole, so an
// unknown sequence never leaves its tail on the screen. Backgrounds are not
// kept: nothing in the OS sets one.
//
// LF MEANS CR+LF. The OS prints a bare \n and relies on the console's USB stdio
// and the SSH session (ssh_sess_write) to add the \r, so a terminal fed the
// OS's output directly has to do the same.
//
// Pure: no allocation beyond its own grid, no I/O. Host-tested in vterm_test.
#ifndef RPC_VTERM_H
#define RPC_VTERM_H

#include <stdint.h>

// One cell in 16 bits, so a tab costs two bytes a character: 3.6 KB at 80x23.
//   bits 0-7   the character: 0x20..0x7e itself, 0x80+i the i-th entry of the
//              terminal's glyph table (a character beyond ASCII)
//   bits 8-11  foreground: 0 default, 1-7 SGR 31-37, 8 SGR 90 (and 30),
//              9-15 SGR 91-97
//   bits 12-15 attributes, VT_*
typedef uint16_t VtCell;
enum { VT_BOLD = 1, VT_DIM = 2, VT_UNDER = 4, VT_REV = 8 };
#define VT_CELL(ch, fg, at) ((VtCell)(((unsigned)(at) << 12) | ((unsigned)(fg) << 8) | (uint8_t)(ch)))
#define VT_CH(c)  ((uint8_t)((c) & 0xFF))
#define VT_FG(c)  ((uint8_t)(((c) >> 8) & 0xF))
#define VT_AT(c)  ((uint8_t)((c) >> 12))
#define VT_BLANK  VT_CELL(' ', 0, 0)

// How many characters beyond ASCII one terminal can show at once (the bullet
// in the prompt, box drawing, a degree sign). Past that they show as '?'.
#define VT_GLYPHS 32

// Mouse reporting a program asked for.
enum { VT_MOUSE_CLICK = 1, VT_MOUSE_DRAG = 2, VT_MOUSE_SGR = 4 };

// A program asked the terminal something (where is the cursor?). The answer
// goes back as if typed.
typedef void (*VtReplyFn)(void *ctx, const char *s, uint32_t n);

// A row leaving the top of the main screen, for whoever keeps history (`tabs`,
// core/scrollback.h): scrolled off by a line feed or CSI S, or cut off the top
// when the screen is made shorter. Not on the alternate screen, and not when
// the scroll region starts below the top line, as on xterm: those lines are a
// full-screen app's, and neither does CSI M (delete line) keep any.
typedef void (*VtScrollOffFn)(void *ctx, const VtCell *row, uint16_t w);

struct VTerm {
    uint16_t w, h;
    uint16_t cx, cy;
    bool     wrap_pending;      // the last column was written; wrap on the next char
    uint8_t  fg, at;            // the pen
    uint16_t sx, sy;            // saved cursor (ESC 7, CSI s)
    uint8_t  sfg, sat;
    uint16_t top, bot;          // scroll region, inclusive
    bool     cursor_on;
    uint8_t  mouse;             // VT_MOUSE_*
    bool     alt;               // the alternate screen is up
    bool     bell;              // a BEL arrived; the owner clears it
    VtCell  *alt_save;          // the main screen while it is, or null
    uint16_t alt_cx, alt_cy;

    // The parser, which survives a sequence split between two feeds.
    uint8_t  st;
    uint8_t  priv;
    uint8_t  np;
    uint16_t par[8];
    uint32_t u8cp;
    uint8_t  u8need;

    // APPEND-ONLY for the life of the terminal: vterm_init clears it,
    // vterm_copy keeps it and nothing else (ESC c included) takes an entry
    // back. History (core/scrollback.h) keeps cells by their glyph index and
    // draws them with this same table, so an index must never change meaning.
    uint32_t glyph[VT_GLYPHS];
    uint8_t  nglyph;

    VtReplyFn reply;
    void     *reply_ctx;
    VtScrollOffFn scrolloff;
    void     *scrolloff_ctx;

    // What changed since the renderer last looked: per row, the columns
    // [lo, hi). lo == 0xFFFF for an untouched row.
    uint16_t *dlo, *dhi;
    uint32_t  seq;              // moves on with every change, for "anything new?"

    VtCell   *cells;            // w * h, row by row
};

// ONE BLOCK: the state, the grid and the change marks, so whoever owns it can
// put it where it likes - `tabs` keeps it in a movable block (kernel.h,
// heap_mh_*), so a tab nobody is looking at does not pin a hole in the heap.
// After the block may have moved, vterm_rebind puts the internal pointers back.
uint32_t vterm_bytes(uint16_t w, uint16_t h);
VTerm   *vterm_init(void *mem, uint16_t w, uint16_t h);   // cleared, cursor home
void     vterm_rebind(VTerm *vt);
// The same terminal at a new size, built in `mem` (vterm_bytes(w, h) of it) from
// `old`, keeping the cursor's row on screen. `old` can be freed afterwards.
VTerm   *vterm_copy(void *mem, VTerm *old, uint16_t w, uint16_t h);
// Let go of what the terminal holds outside its block (the main screen kept
// while a full-screen app runs). Before freeing the block.
void     vterm_drop(VTerm *vt);

// The same with malloc, for the tests.
VTerm *vterm_new(uint16_t w, uint16_t h);
void   vterm_free(VTerm *vt);
VTerm *vterm_resize(VTerm *vt, uint16_t w, uint16_t h);    // null: the old one kept

// Output, as it would arrive at a terminal: any length, split anywhere.
void vterm_feed(VTerm *vt, const char *data, uint32_t n);

VtCell vterm_at(const VTerm *vt, int x, int y);   // blank outside the grid

// Take one row's change marks: true (and the span) when something changed.
bool vterm_take_dirty(VTerm *vt, uint16_t y, uint16_t *lo, uint16_t *hi);
void vterm_touch_all(VTerm *vt);                  // everything is to be sent again

// The character a cell holds, as UTF-8, against a glyph table (the terminal's,
// or a copy of it). Returns the length, 1 to 4.
uint32_t vterm_glyph(const uint32_t *glyphs, uint8_t nglyph, VtCell c, char out[4]);

// A row as text, for tests: UTF-8, trailing spaces trimmed.
void vterm_row_text(const VTerm *vt, int y, char *out, uint32_t cap);

// --- drawing cells onto a real terminal -------------------------------------------

// What the real terminal's attributes are set to, carried between calls so a
// run of cells in the same colour costs one SGR. VT_PEN_UNKNOWN to start.
#define VT_PEN_UNKNOWN 0xFFFF

// Write `n` cells as bytes for a real terminal (SGR changes and characters; the
// caller has placed the cursor). Stops early rather than splitting a cell when
// `out` is full; *done says how many cells went. Returns the bytes written.
uint32_t vterm_render(const VtCell *cells, uint32_t n, const uint32_t *glyphs, uint8_t nglyph,
                      uint16_t *pen, char *out, uint32_t cap, uint32_t *done);

// The SGR that sets a cell's attributes and colour ("\033[0;1;36m"), for the
// bar's own drawing. Returns the length.
uint32_t vterm_sgr(uint8_t at, uint8_t fg, char *out, uint32_t cap);

#endif  // RPC_VTERM_H
