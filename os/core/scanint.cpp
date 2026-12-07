#include "scanint.h"

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

static int digit(char c, int base) {
    int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
            c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
    return v < base ? v : -1;
}

int scan_ints(const char *s, const char *pat, int64_t *out, int max, const char **end) {
    int n = 0;
    for (; *pat; pat++) {
        char p = *pat;
        if (p == ' ') { while (is_space(*s)) s++; continue; }
        if (p != 'd' && p != 'u' && p != 'x') {
            if (*s != p) break;
            s++;
            continue;
        }
        if (n >= max) break;
        const char *q = s;
        while (is_space(*q)) q++;
        bool neg = false;
        if (*q == '-' || *q == '+') { neg = *q == '-'; q++; }
        int base = p == 'x' ? 16 : 10;
        // "0x" counts only when a hex digit follows it; "0xg" is the number 0.
        if (base == 16 && q[0] == '0' && (q[1] == 'x' || q[1] == 'X') && digit(q[2], 16) >= 0) q += 2;
        if (digit(*q, base) < 0) break;
        uint64_t v = 0;
        int dv;
        while ((dv = digit(*q, base)) >= 0) { v = v * (uint64_t)base + (uint64_t)dv; q++; }
        out[n++] = neg ? -(int64_t)v : (int64_t)v;
        s = q;
    }
    if (end) *end = s;
    return n;
}
