// Command-line parsing — argv splitting, pipelines, chaining, redirection.
//
// Pure string work, no filesystem and no command registry, so the whole of it
// host-tests. That matters more here than anywhere else in the shell: an
// off-by-one in a quote scan or a connector scan does not crash, it silently
// runs the wrong command, which is the kind of bug that survives a long time on
// a device with no debugger attached.
//
// Every function operates IN PLACE on a mutable buffer and returns pointers into
// it. Nothing allocates.
#ifndef RPC_CMDLINE_H
#define RPC_CMDLINE_H

#include <stdint.h>

// How one segment is joined to the previous one.
enum Connector {
    CON_FIRST = 0,   // the first segment on the line
    CON_SEQ,         // ;   run regardless
    CON_AND,         // &&  run only if the previous succeeded
    CON_OR           // ||  run only if the previous failed
};

// Split into argv, honouring single and double quotes so `echo "a b"` and
// `curl -d '{"k":1}'` are one argument each. A quote opens only where a word
// begins (so an apostrophe inside Dad's or don't is text), closes only on its own
// kind (the other kind inside is plain text), and is removed; '' is an empty
// argument. An unterminated quote takes the rest of the line. There is no escape
// character — v1's behaviour, and enough for a device shell. The connector, pipe
// and redirect scans below use the same rule. Returns argc.
int cmdline_split_args(char *line, char **argv, int max);

// The next unquoted connector, or nullptr. *kind is what it is, *skip its length
// in characters.
char *cmdline_next_connector(char *s, Connector *kind, int *skip);

// The next unquoted single '|' (a pipe). '||' is a connector, not a pipe, and is
// skipped over.
char *cmdline_next_pipe(char *s);

// Strip leading and trailing spaces in place. Returns a pointer into `s`.
char *cmdline_trim(char *s);

// Split a trailing "> file" / ">> file" off a segment. Truncates the segment at
// the '>' and returns the filename, or nullptr when there is no redirect.
// *append is set for '>>'.
char *cmdline_split_redirect(char *seg, bool *append);

// How much of one stage's output a pipe keeps, from the largest free block: a
// sixteenth of it, at least 2 KB and at most 16 KB, in whole 256s (a sixteenth
// leaves a Pico W fetching through a pipe the room TLS needs). It was a fixed
// 2 KB, and since a capture keeps the head, `logdump | tail` showed the ring's
// OLDEST lines (its 48 lines are about 5 KB). A pipeline holds two of these at
// once.
//
// A redirect captures into a buffer of the same size but is not limited by it:
// the buffer goes on into the file each time it fills (core/redirect.h). A
// pipe cannot do the same. Its stages run one after another on one task, so
// nothing is reading the far end while the first stage prints, and every
// command that reads a pipe (cat, grep, wc, head, tail, sort, uniq) takes its
// whole input as one block in memory, which sort, uniq and tail need anyway.
// Spooling a long pipe to a file would only move the limit to the reader's
// malloc. Streaming would mean running the stages as tasks of their own and
// rewriting those commands to read line by line.
uint32_t cmdline_pipe_capacity(uint32_t largest_free);

// The status of `cmd > file` (or `>>`): the command's own, unless the file was
// not written, or not all of the output reached it (core/out.h: only output
// printed where the file cannot be written from, with the buffer full, is
// lost). Then 1, so `a > f && rm a` stops and a script or a computer running
// the line sees a failure. It used to be the command's status with a warning,
// and `cat a b > c && rm a b` deleted the only whole copy.
int cmdline_redirect_status(int cmd_status, bool truncated, bool wrote);

#endif  // RPC_CMDLINE_H
