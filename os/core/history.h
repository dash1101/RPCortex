// Command history ring for the shell's line editor. Pure (a static ring, no I/O)
// so the circular-index math host-tests. read_line drives it from arrow keys.
#ifndef RPC_HISTORY_H
#define RPC_HISTORY_H

#include <stdint.h>

#define HIST_N        16     // lines kept at most
#define HIST_LINE_MAX 256    // the longest line kept, NUL included: what the prompt takes
#define HIST_BYTES    2044   // the ring's text, as the 16 x 128 ring it replaced

// Record a command. Ignores empty lines and a line identical to the most recent,
// so holding enter or repeating a command does not fill the ring with dupes.
void hist_add(const char *line);

// The depth-th most recent command (0 = most recent), or nullptr past the end.
const char *hist_get(int depth);

int  hist_count(void);
void hist_reset(void);   // for tests

// A ring of its own, for a terminal that is not the console: a remote login
// keeps its commands to itself, so one person's up-arrow never shows another's
// lines. The functions above are the console's ring.
//
// Packed: the lines sit end to end, oldest first, and the oldest go when a new
// one does not fit. Short lines (most of them) cost what they hold, so a line
// as long as the prompt takes fits in the memory the old ring of 128-byte
// slots used, which cut such a line in history and ran something else when it
// was recalled. A line longer than HIST_LINE_MAX - 1 is not kept at all.
// A pointer from hist_ring_get is good until the next add to that ring.
struct HistRing {
    char     buf[HIST_BYTES];
    uint16_t used;
    int      count;
};
void        hist_ring_add(HistRing *r, const char *line);
const char *hist_ring_get(const HistRing *r, int depth);

#endif  // RPC_HISTORY_H
