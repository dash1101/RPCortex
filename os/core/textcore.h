// Pure text helpers for the grep/wc/head/tail commands, split out so the
// counting and line-splitting logic host-tests without a filesystem. The
// commands in shell/text.cpp read a file into a buffer and hand it here.
#ifndef RPC_TEXTCORE_H
#define RPC_TEXTCORE_H

#include <stdint.h>

// wc: lines (newline count), words (whitespace-delimited runs), bytes (= len).
void text_count(const char *buf, uint32_t len,
                uint32_t *lines, uint32_t *words, uint32_t *bytes);

// Visit each line in turn. The line is NUL-terminated for the callback (the
// newline is temporarily replaced and restored), so a callback can use string
// functions on it. `n` is the 1-based line number.
typedef void (*LineFn)(void *ctx, const char *line, uint32_t n);
void text_for_lines(char *buf, uint32_t len, LineFn cb, void *ctx);

// Number of lines, for head/tail bounds.
uint32_t text_line_count(const char *buf, uint32_t len);

// THE SAME, A PIECE AT A TIME, for a file read from storage in pieces rather
// than whole: wc and grep of a file longer than the 16 KB the commands hold.
// A word or a line that straddles two pieces counts once.
struct TextCounter { uint32_t lines, words, bytes; bool in_word; };
void text_count_more(TextCounter *c, const char *buf, uint32_t len);

// Lines out of pieces. `line` (cap bytes) is where a line is put together; a
// line longer than cap - 1 is given cut to that and `cut` counts it. Finish
// with text_lines_end for a last line with no newline.
struct LineJoiner { char *line; uint32_t cap, len, n, cut; bool skipping; };
void text_lines_more(LineJoiner *j, const char *buf, uint32_t len, LineFn cb, void *ctx);
void text_lines_end(LineJoiner *j, LineFn cb, void *ctx);

#endif  // RPC_TEXTCORE_H
