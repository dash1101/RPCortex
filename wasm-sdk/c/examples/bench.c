// wasmbench: the same four pieces of work as the native package
// os/apps/nativebench (bench_core.h), timed here inside the interpreter.
// `wasmbench` is the WebAssembly one when installed; `nativebench` the other.
#include "rpc.h"
#include "bench_core.h"

RPC_APP("wasmbench", "1.0", "time the interpreter against native code");

static void row(const char *name, uint32_t result, uint32_t us) {
    rpc_print("  ");
    rpc_print(name);
    rpc_print("  result ");
    rpc_print_int((int32_t)result);
    rpc_print("  ");
    rpc_print_int((int32_t)(us / 1000));
    rpc_print(" ms\n");
}

RPC_MAIN {
    uint32_t t;
    rpc_print("wasmbench (WebAssembly)\n");
    t = rpc_micros(); int f = bench_fib(20);          row("fib(20)    ", (uint32_t)f, rpc_micros() - t);
    t = rpc_micros(); int s = bench_sieve(10);        row("sieve x10  ", (uint32_t)s, rpc_micros() - t);
    t = rpc_micros(); uint32_t c = bench_crc(2);      row("crc32 x2   ", c, rpc_micros() - t);
    t = rpc_micros(); int m = bench_mandel(48);       row("mandel 48  ", (uint32_t)m, rpc_micros() - t);
    return 0;
}
