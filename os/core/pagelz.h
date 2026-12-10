// pagelz: the compression of the pager's page files (shell/swappage.cpp).
//
// What is paged out is a background tab's screen and its history (core/pager.h):
// a terminal's cells, mostly spaces and repeated attributes, and lines of text.
// A byte-oriented LZ77 in the manner of LZ4 is enough for both, and costs
// almost nothing to run: one probe of a 1024-entry hash table, no Huffman
// stage, no window of its own (the block being paged out is the window).
// Measured on real tab contents in host/pagelz_test.cpp.
//
// Memory, because a page-out happens when memory is short: the encoder's only
// workspace is the 2 KB table the caller passes (static in swappage.cpp, shared
// with the decoder's input buffer: page-outs and page-ins never overlap). The
// encoder runs twice, once to count and once to write into a buffer of exactly
// that size, so nothing is allocated on a guess. The decoder writes straight
// into the block being brought back and reads its input through a callback in
// pieces, so a page-in needs no memory beyond the block itself.
//
// The format, a sequence of
//   token        high nibble: literal count, low nibble: match length - 4
//                (15 in either: more follows, in bytes of 255 and a last below 255)
//   literals
//   offset       2 bytes, little-endian, 1..65535 back from the output position
// where the last sequence stops after its literals (the input ends there).
// The decoder checks every read against the input's length and every write
// against the output's, refuses an offset reaching before the start, and
// succeeds only when the output came to exactly its length: a torn, short or
// foreign page file is refused, never copied past the block.
#ifndef RPC_PAGELZ_H
#define RPC_PAGELZ_H

#include <stdint.h>

#define PLZ_TABLE      1024u          // hash entries (uint16_t)
#define PLZ_MAX_INPUT  65535u         // positions are 16-bit: a larger block is written raw

// Compress n bytes. out == nullptr counts: the size it would be. Otherwise
// writes at most cap bytes and returns the size, or 0 when it would not fit
// (the input changed since it was counted, which a page-out allows: the block
// stays usable while it is written). 0 for an input over PLZ_MAX_INPUT.
uint32_t plz_pack(const uint8_t *in, uint32_t n, uint16_t *table, uint8_t *out, uint32_t cap);

// Where compressed bytes come from: up to cap bytes at offset off of the
// compressed stream into buf. Returns how many (0: nothing more, or failed).
typedef uint32_t (*plz_read_fn)(void *ctx, uint32_t off, uint8_t *buf, uint32_t cap);

// Decompress clen bytes into exactly n bytes at out. buf (bufcap bytes, at
// least 16) is the input window. True only for a complete, consistent stream.
bool plz_unpack(plz_read_fn rd, void *ctx, uint32_t clen, uint8_t *buf, uint32_t bufcap,
                uint8_t *out, uint32_t n);

#endif  // RPC_PAGELZ_H
