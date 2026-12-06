// The few C library functions WAMR uses that the package ABI does not export.
//
// A package is never linked against a C library: everything it calls is
// resolved by the loader from the firmware's symbol table (os/abi_symbols.txt),
// and that table deliberately has no vsnprintf, qsort or bsearch. Rather than
// grow the ABI for one package, the runtime carries its own small copies.
//
// Each is the plain textbook version, sized for what WAMR asks of it: sorting a
// module's export names, looking up a native symbol, and formatting its error
// messages ("unknown import rpc.foo", "out of bounds memory access").
#include "rpc_app.h"
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern "C" {

// --- formatting ---------------------------------------------------------------
//
// %d %i %u %x %X %c %s %p %%, with flags '-' and '0', a width, a precision
// (".N" or ".*") and the length modifiers hh h l ll z. Enough for every format
// string in the runtime and in imports.cpp; anything else is copied through.

static void put_ch(char *buf, size_t cap, size_t *n, char c) {
    if (*n + 1 < cap) buf[*n] = c;
    (*n)++;
}

static void put_num(char *buf, size_t cap, size_t *n, unsigned long long v, int neg,
                    unsigned base, int upper, int width, int zero, int left) {
    char tmp[24];
    int len = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do { tmp[len++] = digits[v % base]; v /= base; } while (v && len < (int)sizeof tmp);
    int total = len + (neg ? 1 : 0);
    if (!left && !zero) for (int i = total; i < width; i++) put_ch(buf, cap, n, ' ');
    if (neg) put_ch(buf, cap, n, '-');
    if (!left && zero) for (int i = total; i < width; i++) put_ch(buf, cap, n, '0');
    while (len) put_ch(buf, cap, n, tmp[--len]);
    if (left) for (int i = total; i < width; i++) put_ch(buf, cap, n, ' ');
}

int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) {
    size_t n = 0;
    if (!fmt) fmt = "";
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { put_ch(buf, cap, &n, *p); continue; }
        const char *start = p++;
        int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '0') zero = 1;
            else if (*p == '+' || *p == ' ' || *p == '#') {}
            else break;
        }
        if (*p == '*') { width = va_arg(ap, int); p++; }
        else while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        if (*p == '.') {
            p++; prec = 0;
            if (*p == '*') { prec = va_arg(ap, int); p++; }
            else while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
        }
        while (*p == 'h') p++;
        while (*p == 'l') { lng++; p++; }
        if (*p == 'z' || *p == 'j' || *p == 't') { lng = (sizeof(size_t) > 4) ? 2 : 0; p++; }
        switch (*p) {
        case 'd': case 'i': {
            long long v = lng >= 2 ? va_arg(ap, long long)
                        : lng == 1 ? va_arg(ap, long) : va_arg(ap, int);
            unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
            put_num(buf, cap, &n, u, v < 0, 10, 0, width, zero, left);
            break;
        }
        case 'u': case 'x': case 'X': {
            unsigned long long v = lng >= 2 ? va_arg(ap, unsigned long long)
                                 : lng == 1 ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
            put_num(buf, cap, &n, v, 0, *p == 'u' ? 10 : 16, *p == 'X', width, zero, left);
            break;
        }
        case 'p':
            put_ch(buf, cap, &n, '0'); put_ch(buf, cap, &n, 'x');
            put_num(buf, cap, &n, (uintptr_t)va_arg(ap, void *), 0, 16, 0, 0, 0, 0);
            break;
        case 'c': put_ch(buf, cap, &n, (char)va_arg(ap, int)); break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = 0;
            while (s[len] && (prec < 0 || len < prec)) len++;
            if (!left) for (int i = len; i < width; i++) put_ch(buf, cap, &n, ' ');
            for (int i = 0; i < len; i++) put_ch(buf, cap, &n, s[i]);
            if (left) for (int i = len; i < width; i++) put_ch(buf, cap, &n, ' ');
            break;
        }
        case '%': put_ch(buf, cap, &n, '%'); break;
        case 0: p--; /* a format ending in '%' */ break;
        default:
            for (const char *q = start; q <= p; q++) put_ch(buf, cap, &n, *q);
            break;
        }
    }
    if (cap) buf[n < cap ? n : cap - 1] = 0;
    return (int)n;
}

// --- sorting and searching ------------------------------------------------------
//
// Shell sort: no recursion and no scratch memory, which matters more here than
// speed. WAMR sorts a module's exports once at load.
static void swap_bytes(unsigned char *a, unsigned char *b, size_t size) {
    while (size--) { unsigned char t = *a; *a++ = *b; *b++ = t; }
}

void qsort(void *base, size_t count, size_t size,
           int (*cmp)(const void *, const void *)) {
    unsigned char *b = (unsigned char *)base;
    for (size_t gap = count / 2; gap > 0; gap /= 2)
        for (size_t i = gap; i < count; i++)
            for (size_t j = i; j >= gap && cmp(b + (j - gap) * size, b + j * size) > 0; j -= gap)
                swap_bytes(b + (j - gap) * size, b + j * size, size);
}

void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*cmp)(const void *, const void *)) {
    const unsigned char *b = (const unsigned char *)base;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = cmp(key, b + mid * size);
        if (c == 0) return (void *)(b + mid * size);
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return nullptr;
}

// Only an internal consistency failure in the runtime gets here (bh_assert is
// compiled out). On an RP2350 the sandbox contains the fault to this command;
// on an RP2040 it is a crash report and a restart, as for any package fault.
void abort(void) {
    fw_log(2, "wasm: the WebAssembly runtime stopped on an internal error");
    __builtin_trap();
}

// --- float conversions the ABI lacks ----------------------------------------------
//
// The compiler emits these for wasm's float<->integer opcodes. The firmware
// exports the double versions, and every one of these goes through a double
// exactly: a float, a 32-bit integer and any integer below 2^53 are all exact
// as doubles, so the only rounding is the final one, as IEEE asks.
double   __aeabi_f2d(float);
float    __aeabi_d2f(double);
unsigned __aeabi_d2uiz(double);
long long __aeabi_d2lz(double);
unsigned long long __aeabi_d2ulz(double);
double   __aeabi_ui2d(unsigned);
double   __aeabi_ul2d(unsigned long long);
double   __aeabi_dmul(double, double);

unsigned __aeabi_f2uiz(float f) { return __aeabi_d2uiz(__aeabi_f2d(f)); }
long long __aeabi_f2lz(float f) { return __aeabi_d2lz(__aeabi_f2d(f)); }
unsigned long long __aeabi_f2ulz(float f) { return __aeabi_d2ulz(__aeabi_f2d(f)); }
float __aeabi_ui2f(unsigned u) { return __aeabi_d2f(__aeabi_ui2d(u)); }

float __aeabi_ul2f(unsigned long long u) {
    if (!(u >> 53)) return __aeabi_d2f(__aeabi_ul2d(u));
    // Too wide to be exact as a double: keep 53 bits and fold the rest into a
    // sticky bit, far below float's rounding point, so the one rounding
    // d2f makes is still the right one.
    unsigned long long s = (u >> 11) | ((u & 0x7ffu) != 0);
    return __aeabi_d2f(__aeabi_dmul(__aeabi_ul2d(s), 2048.0));
}

float __aeabi_l2f(long long v) {
    unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
    float f = __aeabi_ul2f(u);
    return v < 0 ? -f : f;
}


}  // extern "C"
