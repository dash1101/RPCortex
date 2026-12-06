/*
 * rpc.h - writing a WebAssembly app for RPCortex in C.
 *
 * One header and no library. Every function below is an import from the "rpc"
 * module, which the OS's wasm package provides; PACKAGES.md ("WebAssembly
 * apps") describes each one. Build with wasm-sdk/c/build.sh.
 *
 *     #include "rpc.h"
 *     RPC_APP("hello", "1.0", "say hello");
 *     RPC_MAIN {
 *         rpc_print("hello from WebAssembly\n");
 *         return 0;
 *     }
 *
 * Things worth knowing before starting:
 *
 *   - Strings are passed as (pointer, length), never NUL-terminated; the
 *     rpc_print/rpc_puts helpers below take a C string and do the measuring.
 *   - Every pointer is checked by the OS against the app's own memory. One
 *     outside it stops the app with a message ("trapped"); it never reaches
 *     the OS.
 *   - There is no printf and no malloc. A printf would import WASI's fd_write,
 *     which the OS does not provide, and the module would be refused; malloc
 *     grows memory 64 KB at a time, more than a Pico can give an app. Use
 *     static buffers, rpc_print and the small formatters below.
 *   - An app gets up to 64 KB for its module, memory and the interpreter's
 *     stack together, and less when the board has less free. Its C stack is
 *     set at link time (build.sh: 4 KB) and lives in its linear memory.
 *
 * API version 1.0 (rpc_api_version() returns 0x00010000).
 */
#ifndef RPC_WASM_H
#define RPC_WASM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RPC_IMPORT(name) __attribute__((import_module("rpc"), import_name(#name)))

/* What the app is: its command name (lower case, up to 19 characters), its
 * version (up to 11) and a one-line help (up to 47, plain text without quotes
 * or backslashes). `pkg install` reads it; `pkg list` shows it. It becomes the
 * module's "rpc_app" custom section: a format byte, then the three strings,
 * each ending in a NUL. Written in assembler because that is the one way C
 * reaches a wasm custom section. */
#define RPC_APP(name, version, help)                                          \
    __asm__(".section .custom_section.rpc_app,\"\",@\n"                        \
            ".int8 1\n"                                                       \
            ".asciz \"" name "\"\n"                                           \
            ".asciz \"" version "\"\n"                                        \
            ".asciz \"" help "\"\n"                                           \
            ".text\n")

/* The entry point. Its return value is the command's exit status. */
#define RPC_MAIN __attribute__((export_name("rpc_main"))) int rpc_main(void)

/* --- the console ----------------------------------------------------------- */
RPC_IMPORT(write)       int  rpc_write(const void *buf, int len);
/* A line typed at the console, without its newline: its length, or -1 on
 * Ctrl+C or when the console is taken. */
RPC_IMPORT(read_line)   int  rpc_read_line(char *buf, int cap);
/* level 0 info, 1 warning, 2 error: into the OS log (`log`). */
RPC_IMPORT(log)         int  rpc_log(int level, const char *text, int len);

/* --- arguments ------------------------------------------------------------- */
RPC_IMPORT(arg_count)   int  rpc_arg_count(void);
/* Argument i (0 is the command's name): copies up to cap bytes and returns its
 * full length, or -1 when there is no such argument. Not NUL-terminated. */
RPC_IMPORT(arg)         int  rpc_arg(int i, char *buf, int cap);

/* --- time and control ------------------------------------------------------ */
RPC_IMPORT(millis)      uint32_t rpc_millis(void);
RPC_IMPORT(micros)      uint32_t rpc_micros(void);
/* Returns 1 when it was cut short because the app was asked to stop. */
RPC_IMPORT(sleep_ms)    int  rpc_sleep_ms(uint32_t ms);
/* 1 once Ctrl+C or `kill` has asked the app to stop. A long loop that calls
 * nothing else is stopped by the OS anyway; asking lets it stop tidily. */
RPC_IMPORT(should_stop) int  rpc_should_stop(void);
RPC_IMPORT(yield)       void rpc_yield(void);
RPC_IMPORT(exit)        __attribute__((noreturn)) void rpc_exit(int code);

typedef struct { int32_t year, month, day, hour, minute, second, weekday; } rpc_time_t;
/* 1 when the clock has been set (ntp, `date set`), 0 when it is counting from boot. */
RPC_IMPORT(time)        int  rpc_time(rpc_time_t *out);
RPC_IMPORT(random)      uint32_t rpc_random(void);
/* The board's name ("pico", "pico2_w", "esp32s3", ...): its full length. */
RPC_IMPORT(board)       int  rpc_board(char *buf, int cap);
RPC_IMPORT(api_version) int  rpc_api_version(void);

/* --- files ------------------------------------------------------------------
 * Absolute paths, with the rights of whoever runs the app. -1 on failure. */
RPC_IMPORT(file_read)   int  rpc_file_read(const char *path, int plen, uint32_t offset, void *buf, int cap);
RPC_IMPORT(file_write)  int  rpc_file_write(const char *path, int plen, const void *buf, int len);
RPC_IMPORT(file_append) int  rpc_file_append(const char *path, int plen, const void *buf, int len);
RPC_IMPORT(file_size)   int  rpc_file_size(const char *path, int plen);
RPC_IMPORT(file_remove) int  rpc_file_remove(const char *path, int plen);
RPC_IMPORT(file_rename) int  rpc_file_rename(const char *from, int flen, const char *to, int tlen);
RPC_IMPORT(mkdir)       int  rpc_mkdir(const char *path, int plen);
RPC_IMPORT(dir_count)   int  rpc_dir_count(const char *path, int plen);
typedef struct { uint32_t size; uint32_t is_dir; } rpc_dir_info_t;
/* Entry `index`: its name (full length returned), 0 past the end, -1 on error. */
RPC_IMPORT(dir_entry)   int  rpc_dir_entry(const char *path, int plen, int index,
                                           char *name, int cap, rpc_dir_info_t *info);

/* --- the full-screen terminal ----------------------------------------------
 * The same grid native packages draw on: only what changed reaches the wire.
 * Pair rpc_tui_begin with rpc_tui_end (the OS closes it for an app that ends
 * without). */
#define RPC_ATTR_NORMAL  0
#define RPC_ATTR_BOLD    1
#define RPC_ATTR_REVERSE 2
#define RPC_ATTR_DIM     4
#define RPC_ATTR_UNDER   8
#define RPC_KEY_UP     256
#define RPC_KEY_DOWN   257
#define RPC_KEY_LEFT   258
#define RPC_KEY_RIGHT  259
#define RPC_KEY_HOME   260
#define RPC_KEY_END    261
#define RPC_KEY_PGUP   262
#define RPC_KEY_PGDN   263
#define RPC_KEY_DELETE 265
#define RPC_KEY_ESC    282
#define RPC_EV_NONE   0
#define RPC_EV_KEY    1
#define RPC_EV_MOUSE  2
#define RPC_EV_RESIZE 3
typedef struct {
    uint8_t  kind, mouse, ctrl, shift, alt, pad[3];
    int32_t  key;
    uint16_t x, y;
} rpc_event_t;

RPC_IMPORT(tui_begin)   int  rpc_tui_begin(void);       /* 0: no screen (already printed why) */
RPC_IMPORT(tui_end)     void rpc_tui_end(void);
RPC_IMPORT(tui_size)    int  rpc_tui_size(void);        /* width << 16 | height */
RPC_IMPORT(tui_clear)   void rpc_tui_clear(void);
RPC_IMPORT(tui_text)    void rpc_tui_text(int x, int y, const char *s, int len, int attr, int fg);
RPC_IMPORT(tui_box)     void rpc_tui_box(int x, int y, int w, int h, const char *title, int tlen,
                                         int attr, int fg);
RPC_IMPORT(tui_fill)    void rpc_tui_fill(int x, int y, int w, int h, int ch, int attr, int fg);
RPC_IMPORT(tui_present) void rpc_tui_present(void);
RPC_IMPORT(tui_poll)    int  rpc_tui_poll(rpc_event_t *ev);   /* the kind; non-blocking */
RPC_IMPORT(tui_refresh) int  rpc_tui_refresh(void);

/* --- the network ------------------------------------------------------------- */
/* An HTTP(S) GET into buf: the byte count, or negative. HTTPS certificates are
 * verified. Over Wi-Fi, or the network bridge when the board has none. */
RPC_IMPORT(http_get)    int  rpc_http_get(const char *url, int ulen, void *buf, int cap);

/* --- settings ------------------------------------------------------------------
 * Kept in the registry as Wasm.<app>.<key>: an app sees only its own.
 * Keys are letters, digits and _ - . */
RPC_IMPORT(reg_get)     int  rpc_reg_get(const char *key, int klen, char *buf, int cap);
RPC_IMPORT(reg_set)     int  rpc_reg_set(const char *key, int klen, const char *val, int vlen);

/* --- GPIO ------------------------------------------------------------------------
 * Pins the board keeps for itself are refused. dir: 0 in, 1 out. pull: 0 none,
 * 1 up, 2 down. */
RPC_IMPORT(gpio_usable) int  rpc_gpio_usable(int pin);
RPC_IMPORT(gpio_init)   int  rpc_gpio_init(int pin, int dir);
RPC_IMPORT(gpio_pull)   int  rpc_gpio_pull(int pin, int mode);
RPC_IMPORT(gpio_put)    int  rpc_gpio_put(int pin, int value);
RPC_IMPORT(gpio_get)    int  rpc_gpio_get(int pin);

/* --- small helpers, no library needed ------------------------------------------ */
static inline int rpc_strlen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static inline int rpc_print(const char *s) { return rpc_write(s, rpc_strlen(s)); }
static inline void rpc_text(int x, int y, const char *s, int attr) {
    rpc_tui_text(x, y, s, rpc_strlen(s), attr, 0);
}

/* A signed decimal into buf (at least 12 bytes); returns its length. */
static inline int rpc_fmt_int(char *buf, int32_t v) {
    char tmp[12];
    int n = 0, len = 0;
    uint32_t u = v < 0 ? 0u - (uint32_t)v : (uint32_t)v;
    do { tmp[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) buf[len++] = '-';
    while (n) buf[len++] = tmp[--n];
    buf[len] = 0;
    return len;
}
static inline int rpc_print_int(int32_t v) {
    char b[12];
    return rpc_write(b, rpc_fmt_int(b, v));
}

#ifdef __cplusplus
}
#endif
#endif /* RPC_WASM_H */
