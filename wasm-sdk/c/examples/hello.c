// hello: the smallest useful app. Prints a greeting, the board it is on and
// whatever it was given.
//
//   wasm-sdk/c/build.sh examples/hello.c -o hello.wasm
//   rpc install hello.wasm      (or put it on the board and 'pkg install hello.wasm')
//   hello one two
#include "rpc.h"

RPC_APP("hello", "1.0", "say hello from WebAssembly");

RPC_MAIN {
    char board[32];
    int n = rpc_board(board, sizeof(board));
    rpc_print("Hello from WebAssembly on ");
    rpc_write(board, n < (int)sizeof(board) ? n : (int)sizeof(board));
    rpc_print(".\n");

    int argc = rpc_arg_count();
    for (int i = 1; i < argc; i++) {
        char arg[64];
        int len = rpc_arg(i, arg, sizeof(arg));
        rpc_print("  arg ");
        rpc_print_int(i);
        rpc_print(": ");
        rpc_write(arg, len < (int)sizeof(arg) ? len : (int)sizeof(arg));
        rpc_print("\n");
    }
    return 0;
}
