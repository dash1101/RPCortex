// A package that exists for the host suite: it prints every case in
// fmt_cases.inc through snprintf, then one line longer than fw_printf's buffer
// through fw_printf, so wasmapps_test can hold the WebAssembly layer's
// formatter to the computer's C library.
#include "rpc_app.h"
#include <stdio.h>
#include <string.h>
RPC_APP_VER_FLAGS("fmtcheck", "1.0", RPC_APP_F_ON_DEMAND);

static int fmt_cmd(int argc, char **argv) {
    (void)argc; (void)argv;
    char b[96];
#define X(...) snprintf(b, sizeof(b), __VA_ARGS__); fw_printf("%s\n", b);
#include "fmt_cases.inc"
#undef X
    // Truncation: the return value is what would have been written.
    int n = snprintf(b, 5, "%s", "truncated");
    fw_printf("cut:%s:%d\n", b, n);
    char longline[300];
    memset(longline, 'w', sizeof(longline) - 1);
    longline[sizeof(longline) - 1] = 0;
    fw_printf("long:%s:%d\n", longline, 7);
    return 0;
}

extern "C" int app_main(int) {
    rpc_register_command("fmtcheck", "the formatter's own check", fmt_cmd);
    return 0;
}
