// linecount: lines, words and bytes in a file, read a piece at a time, the way a
// file bigger than the app's whole memory has to be read.
//
//   linecount /home/me/notes.txt
#include "rpc.h"

RPC_APP("linecount", "1.0", "count the lines, words and bytes in a file");

static char buf[512];

RPC_MAIN {
    char path[128];
    int plen = rpc_arg(1, path, sizeof(path));
    if (plen < 0 || plen >= (int)sizeof(path)) {
        rpc_print("usage: linecount <file>   (an absolute path)\n");
        return 1;
    }
    if (rpc_file_size(path, plen) < 0) {
        rpc_print("linecount: no such file\n");
        return 1;
    }
    uint32_t at = 0, lines = 0, words = 0;
    int in_word = 0;
    for (;;) {
        int n = rpc_file_read(path, plen, at, buf, sizeof(buf));
        if (n <= 0) break;
        for (int i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n') lines++;
            int space = c == ' ' || c == '\n' || c == '\t' || c == '\r';
            if (!space && !in_word) words++;
            in_word = !space;
        }
        at += (uint32_t)n;
        if (rpc_should_stop()) return 130;
    }
    rpc_print_int((int32_t)lines); rpc_print(" lines, ");
    rpc_print_int((int32_t)words); rpc_print(" words, ");
    rpc_print_int((int32_t)at);    rpc_print(" bytes\n");
    return 0;
}
