// The work wasmbench measures, shared word for word by the WebAssembly app
// (bench.c) and the native package it is compared with (os/apps/nativebench), so
// the two run the same C. Plain C, no calls out.
#ifndef BENCH_CORE_H
#define BENCH_CORE_H
#include <stdint.h>

static int bench_fib(int n) { return n < 2 ? n : bench_fib(n - 1) + bench_fib(n - 2); }

#define BENCH_SIEVE_N 4096
static uint8_t bench_flags[BENCH_SIEVE_N];

static int bench_sieve(int reps) {
    int c = 0;
    for (int r = 0; r < reps; r++) {
        c = 0;
        for (int i = 0; i < BENCH_SIEVE_N; i++) bench_flags[i] = 1;
        for (int i = 2; i < BENCH_SIEVE_N; i++)
            if (bench_flags[i]) {
                c++;
                for (int k = i + i; k < BENCH_SIEVE_N; k += i) bench_flags[k] = 0;
            }
    }
    return c;
}

static uint32_t bench_crc(int reps) {
    uint32_t c = 0xffffffffu;
    for (int r = 0; r < reps; r++)
        for (int i = 0; i < BENCH_SIEVE_N; i++) {
            c ^= (uint32_t)(bench_flags[i] + i);
            for (int b = 0; b < 8; b++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    return ~c;
}

static int bench_mandel(int size) {
    int n = 0;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            float cr = 2.0f * x / size - 1.5f, ci = 2.0f * y / size - 1.0f, zr = 0, zi = 0;
            int i = 0;
            for (; i < 32 && zr * zr + zi * zi < 4.0f; i++) {
                float t = zr * zr - zi * zi + cr;
                zi = 2 * zr * zi + ci;
                zr = t;
            }
            n += i;
        }
    return n;
}
#endif
