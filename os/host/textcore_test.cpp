// Text helpers: wc counting, line iteration (grep/head/tail rely on it), line
// count (tail bounds). The off-by-ones live here.
#include "textcore.h"
#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *m) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", m); } }

struct Cap { char out[512]; int n; };
static void grab(void *ctx, const char *line, uint32_t num) {
    Cap *c = (Cap *)ctx;
    char b[80]; snprintf(b, sizeof(b), "[%u:%s]", num, line);
    strcat(c->out, b); c->n++;
}

int main(void) {
    uint32_t l, w, b;
    text_count("a b c\nd e\n", 10, &l, &w, &b);
    ck(l == 2 && w == 5 && b == 10, "wc: two lines, five words, ten bytes");
    text_count("", 0, &l, &w, &b);
    ck(l == 0 && w == 0 && b == 0, "wc: empty");
    text_count("   \n\t\n", 6, &l, &w, &b);
    ck(l == 2 && w == 0, "wc: whitespace-only lines have no words");
    text_count("oneword", 7, &l, &w, &b);
    ck(l == 0 && w == 1 && b == 7, "wc: no trailing newline -> 0 newlines, 1 word");

    ck(text_line_count("a\nb\nc\n", 6) == 3, "line count with trailing newline");
    ck(text_line_count("a\nb\nc", 5) == 3, "line count without trailing newline");
    ck(text_line_count("", 0) == 0, "line count of empty is 0");

    // line iteration: numbering, NUL-termination, buffer restored
    char buf[] = "alpha\nbeta\ngamma\n";
    Cap c{{0}, 0};
    text_for_lines(buf, (uint32_t)strlen(buf), grab, &c);
    ck(c.n == 3, "iterates every line");
    ck(strcmp(c.out, "[1:alpha][2:beta][3:gamma]") == 0, "lines numbered and NUL-terminated");
    ck(strcmp(buf, "alpha\nbeta\ngamma\n") == 0, "the buffer is restored after iteration");

    // a final line with no newline is still visited
    char buf2[] = "x\ny";
    Cap c2{{0}, 0};
    text_for_lines(buf2, 3, grab, &c2);
    ck(c2.n == 2 && strcmp(c2.out, "[1:x][2:y]") == 0, "final line without newline is visited");

    // empty buffer: no lines
    Cap c3{{0}, 0};
    text_for_lines(buf2, 0, grab, &c3);
    ck(c3.n == 0, "empty buffer yields no lines");

    // In pieces: the same counts as whole, however the text is cut.
    {
        const char *t = "alpha beta\ngamma  delta epsilon\n\nzeta eta theta iota kappa\nlast";
        uint32_t n = (uint32_t)strlen(t), L, W, B;
        text_count(t, n, &L, &W, &B);
        bool all = true;
        for (uint32_t piece = 1; piece <= n; piece++) {
            TextCounter c{0, 0, 0, false};
            for (uint32_t at = 0; at < n; at += piece) text_count_more(&c, t + at, n - at < piece ? n - at : piece);
            if (c.lines != L || c.words != W || c.bytes != B) all = false;
        }
        ck(all, "wc in pieces of every size matches wc of the whole");

        Cap whole{}; char copy[128]; strcpy(copy, t);
        text_for_lines(copy, n, grab, &whole);
        bool same = true;
        for (uint32_t piece = 1; piece <= n; piece++) {
            Cap got{}; char lb[64];
            LineJoiner j{lb, sizeof(lb), 0, 0, 0, false};
            for (uint32_t at = 0; at < n; at += piece) text_lines_more(&j, t + at, n - at < piece ? n - at : piece, grab, &got);
            text_lines_end(&j, grab, &got);
            if (strcmp(got.out, whole.out) != 0 || j.cut) same = false;
        }
        ck(same, "lines in pieces of every size are the lines of the whole, numbered alike");

        // A line longer than the joiner holds: given cut, counted, and the
        // lines after it keep their numbers.
        Cap got{}; char lb[8];
        LineJoiner j{lb, sizeof(lb), 0, 0, 0, false};
        const char *u = "short\nthis line is long\nok\n";
        text_lines_more(&j, u, (uint32_t)strlen(u), grab, &got);
        text_lines_end(&j, grab, &got);
        ck(!strcmp(got.out, "[1:short][2:this li][3:ok]") && j.cut == 1, "an overlong line is given cut and counted once");
    }
    printf("\n%d/%d passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}
