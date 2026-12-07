// The lines that scrolled off the top of a tab's screen, kept so they can be
// scrolled back to.
//
// `tabs` (shell/tabs.cpp) draws on the real terminal's alternate screen and
// repaints it from each tab's in-memory terminal (core/vterm.h), with mouse
// reporting on so a click picks a tab. So the terminal's own scrollback never
// sees a tab's output, and its wheel arrives as mouse reports. The multiplexer
// keeps each tab's history itself, here, and draws it on the wheel, Ctrl+B [
// and Shift+PgUp.
//
// COMPACT, because RAM is what a tab costs: a line is kept as its characters
// with the trailing blanks trimmed, and a colour or attribute change as two
// bytes where it happens, so "ls" output costs about its own length plus four.
// The characters are the cells' own bytes: printable ASCII, or 0x80+i for the
// i-th entry of the terminal's glyph table, which is append-only for the life
// of the terminal (vterm.h), so the same table draws them back.
//
// ONE BUFFER, OFFSETS ONLY: the header holds no pointers, so the ring can live
// in a movable heap block (kernel.h, heap_mh_*) and be moved between uses.
// When it is full the oldest lines go.
//
// A record is [n] [n bytes] [n]: the length at both ends, so the ring can be
// walked from either end. n is at most 255; a line whose colours would make it
// longer is kept without them.
//
// Pure: no allocation, no I/O. Host-tested in scrollback_test.
#ifndef RPC_SCROLLBACK_H
#define RPC_SCROLLBACK_H

#include <stdint.h>
#include "vterm.h"

// Tabs.Scrollback: the most each tab keeps, in KB (0 keeps none). A ring
// starts small and grows to this while memory allows, so a tab with little
// output costs little. Shell output is about 30 to 45 bytes a line.
//
// NONE ON A PICO W by default. Its heap is 100 KB, and two tabs with htop
// beside them take 93 KB of it with no history at all. With 4 KB in each tab,
// htop was refused its 6 KB frame even after both histories were given back:
// that left 17 KB free whose largest piece was 4 KB, the holes the two rings
// had left between the tabs' stacks. `reg set Tabs.Scrollback 4` turns it on
// there, at that price. A Pico has 170 KB; the RP2350 boards over 300 KB.
#if defined(PICO_RP2040) && PICO_RP2040
#if defined(RPC_HAS_CYW43) && RPC_HAS_CYW43
#define SB_DEFAULT_KB 0
#else
#define SB_DEFAULT_KB 4
#endif
#else
#define SB_DEFAULT_KB 16
#endif
#define SB_MAX_KB     64
#define SB_STR_(x) #x
#define SB_STR(x) SB_STR_(x)
#define SB_DEFAULT_KB_STR SB_STR(SB_DEFAULT_KB)

struct SbRing {
    uint32_t cap;       // bytes of ring after this header
    uint32_t head;      // where the next record starts
    uint32_t used;      // bytes held
    uint32_t lines;     // records held
    uint32_t total;     // lines ever pushed: how a view stays on the same lines
};

// The whole block for a ring of `cap` bytes, and back.
uint32_t sb_bytes(uint32_t cap);
// A ring in `mem`, `bytes` long (header included). Null when too small.
SbRing  *sb_init(void *mem, uint32_t bytes);

// A row of cells leaving the top of the screen. The oldest lines make room.
void     sb_push(SbRing *r, const VtCell *cells, uint16_t w);

// Line k back from the newest (0 is the newest), as cells, `w` wide and padded
// with blanks. Returns how many cells are not trailing blanks, or -1 when
// there is no such line.
int      sb_line(const SbRing *r, uint32_t k, VtCell *out, uint16_t w);

// The newest lines of `src` that fit in a new ring in `mem` (`bytes` long):
// growing, and giving memory back. `total` carries over. Null when too small.
SbRing  *sb_copy(void *mem, uint32_t bytes, const SbRing *src);

// How many bytes a row takes in the ring (record included), for sizing.
uint32_t sb_cost(const VtCell *cells, uint16_t w);

// --- what keys do while a tab is scrolled back ------------------------------------

enum SbNav {
    SBN_OTHER = 0,     // not a scrolling key: back to the live screen, and it is typed
    SBN_UP,            // a line
    SBN_DOWN,
    SBN_PAGE_UP,
    SBN_PAGE_DOWN,
    SBN_TOP,           // the oldest line kept
    SBN_BOTTOM,        // the live screen
    SBN_QUIT,          // back to the live screen, and nothing is typed
};
// What a key (as the terminal sent it) does to a scrolled-back view. `mode`
// is the scroll mode Ctrl+B [ starts, where letters scroll too (k j g G q, as
// less and tmux have them); scrolled by the wheel, a letter is typed.
int sb_nav_key(const char *b, uint32_t n, bool mode);

// Where the view is: `back` lines above the live screen, clamped to what is
// kept. `rows` is the screen's height; a page is that less one line.
uint32_t sb_nav_apply(int nav, uint32_t back, uint32_t lines, uint16_t rows);

#endif  // RPC_SCROLLBACK_H
