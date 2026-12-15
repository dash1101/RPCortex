/*
 * rpc_app_wasm.cpp - the native package ABI (rpc_app.h) on top of the
 * WebAssembly import module (rpc.h). rpc_app_wasm.h says what maps and what
 * does not; tools/pkgwasm.py compiles this beside a package's own sources.
 *
 * Built with RPCW_NAME, RPCW_VERSION and RPCW_HELP defined as string literals:
 * they become the module's rpc_app section. C++, because rpc_app.h is written
 * for C++ (its structs are named without `struct`); every fw_* defined here
 * has C linkage from its declaration there.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "rpc_app.h"
#undef RPC_APP              /* rpc.h's RPC_APP (the custom section) is the one used here */
#include "rpc.h"
#include "rpc_app_wasm.h"

#if !defined(RPCW_NAME) || !defined(RPCW_VERSION) || !defined(RPCW_HELP)
#error "build with tools/pkgwasm.py, which defines RPCW_NAME, RPCW_VERSION and RPCW_HELP"
#endif

RPC_APP(RPCW_NAME, RPCW_VERSION, RPCW_HELP);

extern "C" {
int vsnprintf(char *out, size_t cap, const char *fmt, va_list ap);
int snprintf(char *out, size_t cap, const char *fmt, ...);
int app_main(int arg);
void __wasm_call_ctors(void);
}

/* --- the formatter ------------------------------------------------------------ */

/* Into a buffer (snprintf), or through one to the console (fw_printf): a
 * streaming sink writes its buffer out each time it fills, so a long line is
 * never cut. */
typedef struct { char *p; size_t cap, n, used; int stream; } Sink;

static void put(Sink *s, char c) {
    if (s->stream) {
        s->p[s->used++] = c;
        if (s->used == s->cap) { rpc_write(s->p, (int)s->used); s->used = 0; }
    } else if (s->n + 1 < s->cap) {
        s->p[s->n] = c;
    }
    s->n++;
}

static void put_n(Sink *s, char c, int n) { while (n-- > 0) put(s, c); }

static void format(Sink *sp, const char *fmt, va_list ap) {
    while (*fmt) {
        if (*fmt != '%') { put(sp, *fmt++); continue; }
        const char *start = fmt++;
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;; fmt++) {
            if (*fmt == '-') left = 1;
            else if (*fmt == '0') zero = 1;
            else if (*fmt == '+') plus = 1;
            else if (*fmt == ' ') space = 1;
            else if (*fmt == '#') alt = 1;
            else break;
        }
        int width = 0, prec = -1;
        if (*fmt == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        }
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); if (prec < 0) prec = -1; fmt++; }
            else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        int lng = 0;                    /* 0 int, 1 long, 2 long long; h and hh narrow */
        int narrow = 0;
        for (;; fmt++) {
            if (*fmt == 'l') lng++;
            else if (*fmt == 'h') narrow++;
            else if (*fmt == 'z' || *fmt == 't') lng = 1;       /* 32 bits on wasm32 */
            else if (*fmt == 'j') lng = 2;
            else break;
        }
        char conv = *fmt;
        if (!conv) { while (start < fmt) put(sp, *start++); break; }
        fmt++;

        if (conv == '%') { put(sp, '%'); continue; }
        if (conv == 'c') {
            char c = (char)va_arg(ap, int);
            if (!left) put_n(sp, ' ', width - 1);
            put(sp, c);
            if (left) put_n(sp, ' ', width - 1);
            continue;
        }
        if (conv == 's') {
            const char *str = va_arg(ap, const char *);
            if (!str) str = "(null)";
            int len = 0;
            while (str[len] && (prec < 0 || len < prec)) len++;
            if (!left) put_n(sp, ' ', width - len);
            for (int i = 0; i < len; i++) put(sp, str[i]);
            if (left) put_n(sp, ' ', width - len);
            continue;
        }
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' ||
            conv == 'o' || conv == 'p') {
            unsigned long long v;
            int neg = 0;
            if (conv == 'p') {
                v = (uintptr_t)va_arg(ap, void *);
                alt = 1;
            } else if (conv == 'd' || conv == 'i') {
                long long sv = lng >= 2 ? va_arg(ap, long long)
                             : lng == 1 ? (long long)va_arg(ap, long) : (long long)va_arg(ap, int);
                if (narrow == 1) sv = (short)sv;
                else if (narrow >= 2) sv = (signed char)sv;
                if (sv < 0) { neg = 1; v = 0ull - (unsigned long long)sv; }
                else v = (unsigned long long)sv;
            } else {
                v = lng >= 2 ? va_arg(ap, unsigned long long)
                  : lng == 1 ? (unsigned long long)va_arg(ap, unsigned long)
                             : (unsigned long long)va_arg(ap, unsigned int);
                if (narrow == 1) v = (unsigned short)v;
                else if (narrow >= 2) v = (unsigned char)v;
            }
            unsigned base = (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : conv == 'o' ? 8 : 10;
            const char *digits = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            char tmp[24];
            int n = 0;
            while (v) { tmp[n++] = digits[v % base]; v /= base; }
            if (prec < 0 && n == 0) tmp[n++] = '0';     /* %.0d of zero prints nothing */
            int digits_n = n > prec ? n : prec;
            const char *pre = "";
            if (neg) pre = "-";
            else if ((conv == 'd' || conv == 'i') && plus) pre = "+";
            else if ((conv == 'd' || conv == 'i') && space) pre = " ";
            if (alt && (base == 16) && (n > 0 || conv == 'p'))
                pre = conv == 'X' ? "0X" : "0x";
            if (alt && base == 8 && digits_n <= n) digits_n = n + 1;
            int plen = (int)strlen(pre);
            int pad = width - plen - digits_n;
            if (zero && !left && prec < 0) { digits_n += pad > 0 ? pad : 0; pad = 0; }
            if (!left) put_n(sp, ' ', pad);
            for (int i = 0; i < plen; i++) put(sp, pre[i]);
            put_n(sp, '0', digits_n - n);
            while (n) put(sp, tmp[--n]);
            if (left) put_n(sp, ' ', pad);
            continue;
        }
        /* Not formatted here (floating point among them): the conversion as written. */
        if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G')
            (void)va_arg(ap, double);
        while (start < fmt) put(sp, *start++);
    }
}

int vsnprintf(char *out, size_t cap, const char *fmt, va_list ap) {
    Sink s = {out, cap, 0, 0, 0};
    format(&s, fmt, ap);
    if (cap) out[s.n < cap ? s.n : cap - 1] = 0;
    return (int)s.n;
}

int snprintf(char *out, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, cap, fmt, ap);
    va_end(ap);
    return n;
}

int fw_printf(const char *fmt, ...) {
    char buf[128];
    Sink s = {buf, sizeof(buf), 0, 0, 1};
    va_list ap;
    va_start(ap, fmt);
    format(&s, fmt, ap);
    va_end(ap);
    if (s.used) rpc_write(buf, (int)s.used);
    return (int)s.n;
}

/* --- memory ------------------------------------------------------------------- *
 * First fit over a static arena. Each block has an 8-byte head: its size with
 * the head, and whether it is in use. Free neighbours are merged as the list is
 * walked. */

typedef struct { uint32_t size, used; } Head;

static uint8_t g_arena[RPCW_HEAP_KB * 1024] __attribute__((aligned(8)));
static int g_arena_ready;

static void arena_init(void) {
    Head *h = (Head *)g_arena;
    h->size = sizeof(g_arena);
    h->used = 0;
    g_arena_ready = 1;
}

void *fw_malloc(size_t n) {
    if (!g_arena_ready) arena_init();
    if (n == 0) n = 1;
    if (n > sizeof(g_arena)) return 0;
    uint32_t need = (uint32_t)((n + sizeof(Head) + 7) & ~(size_t)7);
    uint8_t *p = g_arena, *end = g_arena + sizeof(g_arena);
    while (p < end) {
        Head *h = (Head *)p;
        if (!h->used) {
            /* merge the free blocks after it */
            uint8_t *q = p + h->size;
            while (q < end && !((Head *)q)->used) {
                h->size += ((Head *)q)->size;
                q = p + h->size;
            }
            if (h->size >= need) {
                if (h->size - need >= sizeof(Head) + 8) {
                    Head *rest = (Head *)(p + need);
                    rest->size = h->size - need;
                    rest->used = 0;
                    h->size = need;
                }
                h->used = 1;
                return p + sizeof(Head);
            }
        }
        p += h->size;
    }
    return 0;
}

void fw_free(void *ptr) {
    if (!ptr) return;
    uint8_t *p = (uint8_t *)ptr;
    if (p < g_arena + sizeof(Head) || p >= g_arena + sizeof(g_arena)) return;
    ((Head *)(p - sizeof(Head)))->used = 0;
}

/* --- commands and the entry point ------------------------------------------------ */

static struct { const char *name; RpcCommandFn fn; } g_cmds[RPCW_CMDS_MAX];
static int g_ncmds;

int rpc_register_command(const char *name, const char *help, RpcCommandFn fn) {
    (void)help;
    if (!name || !fn || g_ncmds >= RPCW_CMDS_MAX) return 0;
    g_cmds[g_ncmds].name = name;
    g_cmds[g_ncmds].fn = fn;
    g_ncmds++;
    return 1;
}

static int find_cmd(const char *name) {
    for (int i = 0; i < g_ncmds; i++)
        if (!strcmp(g_cmds[i].name, name)) return i;
    return -1;
}

static char g_argbuf[RPCW_ARGS_BYTES];
static char *g_argv[RPCW_ARGS_MAX + 1];

extern "C" RPC_MAIN {
    __wasm_call_ctors();
    app_main(0);
    if (!g_ncmds) { rpc_print(RPCW_NAME ": registers no command\n"); return 1; }

    int argc = rpc_arg_count(), used = 0;
    if (argc > RPCW_ARGS_MAX) argc = RPCW_ARGS_MAX;
    for (int i = 0; i < argc; i++) {
        int room = (int)sizeof(g_argbuf) - used - 1;
        int n = room > 0 ? rpc_arg(i, g_argbuf + used, room) : -1;
        if (n < 0) n = 0;
        if (n > room) n = room > 0 ? room : 0;
        g_argv[i] = g_argbuf + used;
        g_argbuf[used + n] = 0;
        used += n + 1;
        if (used >= (int)sizeof(g_argbuf)) used = (int)sizeof(g_argbuf) - 1;
    }
    if (argc < 1) { g_argv[0] = (char *)""; argc = 1; }
    g_argv[argc] = 0;

    /* argv[0] as a command name: a path's last part, without ".wasm" (what
     * `wasm run /path/app.wasm` passes). */
    char *a0 = g_argv[0];
    for (char *c = g_argv[0]; *c; c++) if (*c == '/') a0 = c + 1;
    size_t l = strlen(a0);
    if (l > 5 && !strcmp(a0 + l - 5, ".wasm")) a0[l - 5] = 0;
    g_argv[0] = a0;

    /* argv[1] naming another of the package's commands comes first, so the one
     * that shares the app's name ("gzip") still reaches the others ("gzip tar"). */
    char **argv = g_argv;
    int k = -1;
    if (argc > 1 && strcmp(argv[1], argv[0]) && (k = find_cmd(argv[1])) >= 0) { argv++; argc--; }
    if (k < 0) k = find_cmd(argv[0]);
    if (k < 0) { k = 0; argv[0] = (char *)g_cmds[0].name; }
    return g_cmds[k].fn(argc, argv);
}

/* --- the console, time, control --------------------------------------------------- */

void fw_log(int level, const char *msg) { rpc_log(level, msg, rpc_strlen(msg)); }
uint32_t fw_millis(void) { return rpc_millis(); }
uint32_t fw_micros(void) { return rpc_micros(); }
void fw_task_sleep_ms(uint32_t ms) { rpc_sleep_ms(ms); }
void fw_task_yield(void) { rpc_yield(); }
int fw_task_should_stop(void) { return rpc_should_stop(); }
void fw_progress(const char *what) { (void)what; }
unsigned long fw_random(void) { return rpc_random(); }

int fw_line_read(char *buf, int cap) {
    if (!buf || cap <= 0) return -1;
    int n = rpc_read_line(buf, cap - 1);
    if (n < 0) { buf[0] = 0; return -1; }
    if (n > cap - 1) n = cap - 1;
    buf[n] = 0;
    return n;
}

int fw_time_get(struct FwTime *out) {
    rpc_time_t t;
    int ok = rpc_time(&t);
    out->year = t.year; out->month = t.month; out->day = t.day;
    out->hour = t.hour; out->minute = t.minute; out->second = t.second;
    out->weekday = t.weekday;
    return ok;
}

int fw_board(char *out, unsigned cap) {
    if (!cap) return 0;
    int n = rpc_board(out, (int)cap - 1);
    if (n < 0) n = 0;
    if (n > (int)cap - 1) n = (int)cap - 1;
    out[n] = 0;
    return n;
}

void fw_reboot(void) {
    rpc_print("A WebAssembly app cannot restart the board.\n");
    rpc_exit(1);
}

int fw_shell_run(const char *line, char *out, uint32_t cap) {
    if (line && !strcmp(line, "pwd")) {
        // "." rather than a real directory: the runtime takes every relative
        // path from the shell's working directory itself (imports.cpp,
        // rpcw_abs), so a package that joins its arguments onto this gets
        // "./name", which lands where the user meant.
        if (out && cap) snprintf(out, cap, ".\n");
        return 0;
    }
    if (out && cap) snprintf(out, cap, "not available to a WebAssembly app\n");
    return -1;
}

/* --- files ----------------------------------------------------------------------- */

static int ok0(int r) { return r == 0 ? 1 : 0; }

int fw_file_write(const char *path, const void *data, uint32_t len) {
    return ok0(rpc_file_write(path, rpc_strlen(path), data, (int)len));
}
int fw_file_append(const char *path, const void *data, uint32_t len) {
    return ok0(rpc_file_append(path, rpc_strlen(path), data, (int)len));
}
uint32_t fw_file_read_at(const char *path, uint32_t offset, void *buf, uint32_t cap) {
    int n = rpc_file_read(path, rpc_strlen(path), offset, buf, (int)cap);
    return n > 0 ? (uint32_t)n : 0;
}
uint32_t fw_file_read(const char *path, void *buf, uint32_t cap) {
    return fw_file_read_at(path, 0, buf, cap);
}
uint32_t fw_file_size(const char *path) {
    int n = rpc_file_size(path, rpc_strlen(path));
    return n > 0 ? (uint32_t)n : 0;
}
int fw_file_exists(const char *path) { return rpc_file_size(path, rpc_strlen(path)) >= 0; }
int fw_file_remove(const char *path) { return ok0(rpc_file_remove(path, rpc_strlen(path))); }
int fw_mkdir(const char *path) { return ok0(rpc_mkdir(path, rpc_strlen(path))); }
int fw_file_rename(const char *from, const char *to) {
    return ok0(rpc_file_rename(from, rpc_strlen(from), to, rpc_strlen(to)));
}

/* Streamed, as the native call is: an empty destination, then appended to. Like
 * the native call it can leave a partial destination behind when a write fails. */
int fw_file_copy(const char *from, const char *to) {
    if (!fw_file_exists(from)) return 0;
    if (!fw_file_write(to, "", 0)) return 0;
    char buf[512];
    uint32_t at = 0;
    for (;;) {
        int n = rpc_file_read(from, rpc_strlen(from), at, buf, (int)sizeof(buf));
        if (n < 0) return 0;
        if (n == 0) return 1;
        if (!fw_file_append(to, buf, (uint32_t)n)) return 0;
        at += (uint32_t)n;
    }
}

int fw_dir_count(const char *path) { return rpc_dir_count(path, rpc_strlen(path)); }

int fw_dir_entry(const char *path, unsigned index, FwDirEntry *out) {
    rpc_dir_info_t info;
    int n = rpc_dir_entry(path, rpc_strlen(path), (int)index, out->name, FW_NAME_MAX - 1, &info);
    if (n <= 0) return n;
    if (n > FW_NAME_MAX - 1) n = FW_NAME_MAX - 1;
    out->name[n] = 0;
    out->is_dir = info.is_dir ? 1 : 0;
    out->size = info.size;
    return 1;
}

/* --- the registry -------------------------------------------------------------------- */

int fw_reg_get(const char *key, char *out, uint32_t cap) {
    if (!cap) return 0;
    int n = rpc_reg_get(key, rpc_strlen(key), out, (int)cap - 1);
    if (n < 0) { out[0] = 0; return 0; }
    if (n > (int)cap - 1) n = (int)cap - 1;
    out[n] = 0;
    return 1;
}
int fw_reg_set(const char *key, const char *value) {
    return ok0(rpc_reg_set(key, rpc_strlen(key), value, rpc_strlen(value)));
}
void fw_reg_save(void) {}           /* the runtime saves each setting as it is set */

/* --- the full screen --------------------------------------------------------------- */

static int g_tui_open;

void fw_tui_begin(void) { g_tui_open = rpc_tui_begin(); }
void fw_tui_end(void) { if (g_tui_open) rpc_tui_end(); g_tui_open = 0; }
void fw_tui_size(int *w, int *h) {
    int s = g_tui_open ? rpc_tui_size() : 0;
    *w = (s >> 16) & 0xffff;
    *h = s & 0xffff;
}
void fw_tui_clear(void) { rpc_tui_clear(); }
void fw_tui_text(int x, int y, const char *s, unsigned char attr, unsigned char fg) {
    rpc_tui_text(x, y, s, rpc_strlen(s), attr, fg);
}
void fw_tui_box(int x, int y, int w, int h, const char *title, unsigned char attr,
                unsigned char fg) {
    if (!title) title = "";
    rpc_tui_box(x, y, w, h, title, rpc_strlen(title), attr, fg);
}
void fw_tui_fill(int x, int y, int w, int h, char ch, unsigned char attr, unsigned char fg) {
    rpc_tui_fill(x, y, w, h, (unsigned char)ch, attr, fg);
}
void fw_tui_present(void) { rpc_tui_present(); }
int fw_tui_poll(FwTuiEvent *out) {
    rpc_event_t e;
    int k = rpc_tui_poll(&e);
    if (k <= 0) return 0;
    out->kind = e.kind;
    out->key = e.key;
    out->mouse = e.mouse;
    out->x = e.x;
    out->y = e.y;
    out->ctrl = e.ctrl;
    out->shift = e.shift;
    out->alt = e.alt;
    return k;
}
int fw_tui_refresh(void) { return rpc_tui_refresh(); }

/* --- the network ------------------------------------------------------------------- */

int fw_http_get(const char *url, void *buf, unsigned cap) {
    return rpc_http_get(url, rpc_strlen(url), buf, (int)cap);
}
int fw_net_connected(void) { return 1; }
