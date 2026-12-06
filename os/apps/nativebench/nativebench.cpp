// nativebench: the yardstick for the WebAssembly interpreter.
//
// The same four pieces of C as the WebAssembly app wasm-sdk/c/examples/bench.c
// (bench_core.h, included from there), compiled as an ordinary native package,
// so `nativebench` and `wasmbench` (the .wasm, installed) time the same
// work on the same board. A development package: not in the package index.
#include "rpc_app.h"
#include "../../../wasm-sdk/c/examples/bench_core.h"

RPC_APP_VER_FLAGS("nativebench", "1.0", RPC_APP_F_ON_DEMAND);

static void row(const char *name, uint32_t result, uint32_t us) {
    fw_printf("  %s  result %d  %u ms\n", name, (int)result, (unsigned)(us / 1000));
}

static int cmd(int, char **) {
    uint32_t t;
    fw_printf("nativebench (native code)\n");
    t = fw_micros(); int f = bench_fib(20);         row("fib(20)    ", (uint32_t)f, fw_micros() - t);
    t = fw_micros(); int s = bench_sieve(10);       row("sieve x10  ", (uint32_t)s, fw_micros() - t);
    t = fw_micros(); uint32_t c = bench_crc(2);     row("crc32 x2   ", c, fw_micros() - t);
    t = fw_micros(); int m = bench_mandel(48);      row("mandel 48  ", (uint32_t)m, fw_micros() - t);
    return 0;
}

extern "C" int app_main(int) {
    rpc_register_command("nativebench", "time native code against wasmbench", cmd);
    return 0;
}
