// spin: loops for ever without calling the OS. For checking that Ctrl+C and
// `kill` still stop an app that never asks (the interpreter polls on branches).
#include "rpc.h"

RPC_APP("spin", "1.0", "loop until stopped (a test)");

RPC_MAIN {
    rpc_print("spinning; Ctrl+C to stop\n");
    volatile uint32_t n = 0;
    for (;;) n++;
}
