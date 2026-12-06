// Loading and running one WebAssembly app. See wasmrt.h.
//
// Each run starts the runtime and destroys it afterwards, so nothing one app
// leaves behind (a half-built instance after a trap, say) is there for the
// next, and the package holds no memory between runs.
#include "wasmrt.h"
#include "imports.h"
#include "rpc_app.h"
#include "wasm_export.h"
#include "../../core/wasmcheck.h"
#include <string.h>

// THE APP'S MEMORY IS A BUDGET, NOT A BLOCK. WAMR is given an allocator
// (Alloc_With_Allocator) rather than one pool, and each of its allocations is
// its own heap block: the module's bytes, its structures, its linear memory and
// the interpreter's stack. A single pool needs its size in one piece, and with
// this package's 72 KB of code just loaded a Pico's heap had 60 KB free in
// pieces, the largest 26 KB; separate blocks fit in the pieces. What keeps an
// app from taking the board's memory is the budget: whatever the heap has free
// less RPCW_SPARE for the OS, at most RPCW_BUDGET_MAX.
//
// On an RP2040 fw_malloc is the ordinary heap. On an RP2350 a package runs
// sandboxed and fw_malloc is its own arena, sized by RPC_APP_HEAP_KB in this
// package's header (wasm.cpp); firmware without that gives the default 12 KB
// and an app does not fit.
struct BlockHead { uint32_t size; uint32_t pad; };   // 8 bytes: keeps the payload 8-aligned

static uint32_t g_budget, g_used, g_peak;

static void *rw_malloc(unsigned n) {
    if (n > g_budget || g_used + n + sizeof(BlockHead) > g_budget) return nullptr;
    BlockHead *h = (BlockHead *)fw_malloc(n + sizeof(BlockHead));
    if (!h) return nullptr;
    h->size = n;
    g_used += n + sizeof(BlockHead);
    if (g_used > g_peak) g_peak = g_used;
    return h + 1;
}
static void rw_free(void *p) {
    if (!p) return;
    BlockHead *h = (BlockHead *)p - 1;
    g_used -= h->size + sizeof(BlockHead);
    fw_free(h);
}
static void *rw_realloc(void *p, unsigned n) {
    if (!p) return rw_malloc(n);
    uint32_t old = ((BlockHead *)p - 1)->size;
    void *q = rw_malloc(n);
    if (!q) return nullptr;
    memcpy(q, p, old < n ? old : n);
    rw_free(p);
    return q;
}

// On an RP2040 (and built into the ESP32's firmware) fw_malloc is the OS's own
// heap, so the budget is what it has free less RPCW_SPARE. On an RP2350 it is
// this package's arena, which is already what the board could spare, and
// fw_heap_free describes the OS's heap instead: there the arena running out is
// the limit, and the budget only caps it.
static bool heap_is_arena(void) {
    char b[16];
    return fw_board(b, sizeof(b)) > 0 && !strncmp(b, "pico2", 5);
}

static void budget_reset(void) {
    if (heap_is_arena()) {
        g_budget = RPCW_BUDGET_MAX;
    } else {
        uint32_t free_now = fw_heap_free();
        g_budget = free_now > RPCW_SPARE ? free_now - RPCW_SPARE : 0;
        if (g_budget > RPCW_BUDGET_MAX) g_budget = RPCW_BUDGET_MAX;
    }
    g_used = g_peak = 0;
}

// One app at a time. The runtime's state is global (it lives in this
// package's static memory), and two runs would share it. Not a lock: a second
// run is refused rather than made to wait, and the check and the claim are as
// close together as this ABI allows. DEVICE-UNCONFIRMED for two cores starting
// an app in the same instant, which needs two tasks typing at once.
static volatile int g_owner;

static bool claim(void) {
    int me = fw_task_self() + 1;
    if (g_owner && g_owner != me) return false;
    g_owner = me;
    return g_owner == me;
}
static void release(void) { g_owner = 0; }

bool wasmrt_busy(void) { return g_owner != 0; }

uint8_t *wasmrt_scratch(uint32_t cap) {
    if (!claim()) return nullptr;
    uint8_t *p = (uint8_t *)fw_malloc(cap);
    if (!p) release();
    return p;
}
void wasmrt_scratch_done(uint8_t *p) {
    if (p) fw_free(p);
    release();
}

// How much C stack the interpreter may use below where a run starts, for
// WAMR's native-stack check. A wasm call does not recurse in C (the classic
// interpreter keeps wasm frames on its own stack), so this only bounds the
// interpreter, an import and the OS call under it.
#ifdef RPCW_HOST_TEST
#define NATIVE_STACK_BUDGET (256 * 1024)
#elif defined(RPC_WASM_BUILTIN) && RPC_WASM_BUILTIN
// Xtensa's register-window frames are larger than Thumb's, and every OS task on
// the ESP32 has a 16 KB stack (os/esp32/task_esp32.cpp).
#define NATIVE_STACK_BUDGET 8192
#else
#define NATIVE_STACK_BUDGET 3072
#endif

namespace {

struct Session {
    uint8_t             *buf = nullptr;
    wasm_module_t        mod = nullptr;
    wasm_module_inst_t   inst = nullptr;
    wasm_exec_env_t      env = nullptr;
    wasm_function_inst_t entry = nullptr;
    bool                 up = false;
};

void close(Session *s) {
    if (s->env)  wasm_runtime_destroy_exec_env(s->env);
    if (s->inst) wasm_runtime_deinstantiate(s->inst);
    if (s->mod)  wasm_runtime_unload(s->mod);
    if (s->buf)  wasm_runtime_free(s->buf);
    if (s->up)   wasm_runtime_destroy();
    *s = Session();
}

// Everything up to the point of calling the app. OPEN_OK, or the reason
// after printing it: the module is not one this runtime will run, or there
// was not the memory to try.
enum Open { OPEN_OK = 0, OPEN_INVALID = 1, OPEN_NOMEM = 2 };

Open open(const char *path, Session *s, RpcwStats *st) {
    uint32_t t0 = fw_micros();
    if (!fw_file_exists(path)) {
        fw_printf("wasm: no such file: %s\n", path);
        return OPEN_INVALID;
    }
    uint32_t size = fw_file_size(path);

    budget_reset();
    if (st) st->budget = g_budget;
    if (g_budget < RPCW_BUDGET_MIN) {
        fw_printf("wasm: not enough memory to start an app (%u bytes free; an app needs\n"
                  "  at least %u beside the %u the OS keeps).\n", (unsigned)fw_heap_free(),
                  (unsigned)RPCW_BUDGET_MIN, (unsigned)RPCW_SPARE);
        return OPEN_NOMEM;
    }

    RuntimeInitArgs ia;
    memset(&ia, 0, sizeof(ia));
    ia.mem_alloc_type = Alloc_With_Allocator;
    ia.mem_alloc_option.allocator.malloc_func = (void *)rw_malloc;
    ia.mem_alloc_option.allocator.realloc_func = (void *)rw_realloc;
    ia.mem_alloc_option.allocator.free_func = (void *)rw_free;
    if (!wasm_runtime_full_init(&ia)) {
        fw_printf("wasm: the runtime would not start\n");
        return OPEN_NOMEM;
    }
    s->up = true;
    if (!rpcw_imports_register()) {
        fw_printf("wasm: the rpc module would not register\n");
        return OPEN_INVALID;
    }

    // The module's bytes stay in memory for as long as it is loaded: the
    // classic interpreter runs the bytecode where it lies.
    if (size < 8) {
        fw_printf("wasm: %s is not a WebAssembly module\n", path);
        return OPEN_INVALID;
    }
    if (size > g_budget / 2) {
        fw_printf("wasm: %s is %u bytes; with %u KB for apps here now, one can be at most %u.\n",
                  path, (unsigned)size, (unsigned)(g_budget / 1024), (unsigned)(g_budget / 2));
        return OPEN_NOMEM;
    }
    s->buf = (uint8_t *)wasm_runtime_malloc(size);
    if (!s->buf || fw_file_read(path, s->buf, size) != size) {
        fw_printf("wasm: could not read %s\n", path);
        return OPEN_NOMEM;
    }
    if (st) st->file_bytes = size;

    // The cheap structural reading first, for the clearest refusal: an import
    // from outside "rpc" says which.
    WasmInfo info;
    WasmCheck rc = wasmcheck_parse(s->buf, size, &info);
    if (rc != WASMCHECK_OK) {
        fw_printf("wasm: %s: %s", path, wasmcheck_str(rc));
        if (rc == WASMCHECK_FOREIGN_IMPORT)
            fw_printf(" (%s.%s)", info.bad_module, info.bad_field);
        fw_printf("\n");
        return OPEN_INVALID;
    }

    // The real check: WAMR parses and validates every section and function body
    // here, before anything runs.
    char err[96];
    s->mod = wasm_runtime_load(s->buf, size, err, sizeof(err));
    if (!s->mod) {
        fw_printf("wasm: %s is not a valid module: %s\n", path, err);
        return strstr(err, "allocate") ? OPEN_NOMEM : OPEN_INVALID;
    }
    int32_t n = wasm_runtime_get_import_count(s->mod);
    for (int32_t i = 0; i < n; i++) {
        wasm_import_t im;
        memset(&im, 0, sizeof(im));
        wasm_runtime_get_import_type(s->mod, i, &im);
        if (!im.linked) {
            fw_printf("wasm: it needs rpc.%s, which this runtime (API %d.%d) does not have.\n",
                      im.name ? im.name : "?", RPCW_API_MAJOR, RPCW_API_MINOR);
            fw_printf("  Update the wasm package, or rebuild the app against this API.\n");
            return OPEN_INVALID;
        }
    }

    s->inst = wasm_runtime_instantiate(s->mod, RPCW_WASM_STACK, 0, err, sizeof(err));
    if (!s->inst) {
        fw_printf("wasm: it would not start: %s\n", err);
        if (!strstr(err, "allocate")) return OPEN_INVALID;
        fw_printf("  Its memory and stack do not fit the %u KB this board can give it now.\n",
                  (unsigned)(g_budget / 1024));
        return OPEN_NOMEM;
    }
    wasm_memory_inst_t mem = wasm_runtime_get_default_memory(s->inst);
    if (st && mem)
        st->memory_bytes = (uint32_t)(wasm_memory_get_cur_page_count(mem) *
                                      wasm_memory_get_bytes_per_page(mem));

    s->env = wasm_runtime_create_exec_env(s->inst, RPCW_WASM_STACK);
    if (!s->env) {
        fw_printf("wasm: no room for its stack\n");
        return OPEN_NOMEM;
    }
    // The frame address, not a local's: under AddressSanitizer a local can live
    // on a heap-allocated "fake stack", which made every host run an overflow.
    uint8_t *here = (uint8_t *)__builtin_frame_address(0);
    wasm_runtime_set_native_stack_boundary(s->env, here - NATIVE_STACK_BUDGET);

    s->entry = wasm_runtime_lookup_function(s->inst, "rpc_main");
    if (!s->entry) s->entry = wasm_runtime_lookup_function(s->inst, "_start");
    if (!s->entry) {
        fw_printf("wasm: it has no entry point (export rpc_main, or _start)\n");
        return OPEN_INVALID;
    }
    if (st) st->load_us = fw_micros() - t0;
    return OPEN_OK;
}

}  // namespace

int wasmrt_check(const char *path, RpcwStats *st) {
    if (!claim()) { fw_printf("wasm: another WebAssembly app is running\n"); return 2; }
    Session s;
    int rc = open(path, &s, st);
    if (rc == OPEN_OK && st) st->peak = g_peak;
    close(&s);
    release();
    return rc;
}

int wasmrt_run(const char *path, const char *app, int argc, char **argv, RpcwStats *st) {
    if (!claim()) { fw_printf("wasm: another WebAssembly app is running\n"); return RPCW_EXIT_FAILED; }
    Session s;
    if (open(path, &s, st) != OPEN_OK) {
        close(&s);
        release();
        return RPCW_EXIT_FAILED;
    }

    RpcwRun run;
    memset(&run, 0, sizeof(run));
    run.argc = argc;
    run.argv = argv;
    run.app = app;
    rpcw_imports_begin(&run);

    // rpc_main returns its exit code; _start (WASI's shape) returns nothing.
    uint32_t argv_ret[2] = {0, 0};
    uint32_t t0 = fw_micros();
    bool ok = wasm_runtime_call_wasm(s.env, s.entry, 0, argv_ret);
    uint32_t t1 = fw_micros();
    if (st) { st->run_us = t1 - t0; st->peak = g_peak; }

    int code;
    if (ok) {
        code = wasm_func_get_result_count(s.entry, s.inst) ? (int32_t)argv_ret[0] : 0;
    } else if (run.exited) {
        code = run.exit_code;
    } else if (run.interrupted) {
        code = RPCW_EXIT_INTERRUPTED;
    } else {
        const char *e = wasm_runtime_get_exception(s.inst);
        rpcw_imports_end();     // close a full screen before printing over it
        fw_printf("wasm: %s trapped: %s\n", app ? app : path, e ? e : "?");
        code = RPCW_EXIT_TRAP;
    }
    rpcw_imports_end();
    close(&s);
    release();
    return code;
}
