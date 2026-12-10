// Swap.Auto's page files: the OS's own idle memory written to /os/page when RAM
// runs short, and read back when its owner uses it (core/pager.h says what and
// why, core/autoswap.h the rules). In an image with `tabs`, whose background
// tabs are the only memory marked PAGEABLE; without it swappage_off.cpp stands
// in, dropping caches (a full-screen app's last frame) and writing nothing,
// which keeps this code and its flash out of the Pico and Pico W images.
//
// Every page-out comes from the make-room ladder (shell/apps.cpp), in a task
// holding no lock; a page-in from the block's owner at task level. One at a
// time (g_pg_lock); the filesystem lock is taken inside each, and nothing that
// holds it ever asks for g_pg_lock.
#include "command.h"
#include "out.h"
#include "registry.h"
#include "storage.h"
#include "lock.h"
#include "kernel.h"
#include "task.h"
#include "logring.h"
#include "../core/pager.h"
#include "../core/pagelz.h"
#include "../core/autoswap.h"
#include "swap.h"
#include "apps.h"
#include "sudo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static RpcLock  g_pg_lock;           // one page-out or page-in at a time
static AsBudget g_budget;            // flash wear (core/autoswap.h)
static AsWhy    g_why = AS_OK;       // why the last page-out that was wanted did not happen
static uint32_t g_why_ms;            // and when (0: never)
static uint32_t g_why_stack;         // the stack there was, when that was why
static uint32_t g_logged_ms, g_warned_ms;
static uint32_t g_logged_outs;

static void page_path(uint32_t key, char *out, uint32_t cap) {
    snprintf(out, cap, PAGE_DIR "/%08lx", (unsigned long)key);
}
// Page files are compressed (core/pagelz.h): a tab's screen to a sixth or less,
// its history to about 40% (host/pagelz_test.cpp, on real tab contents). That
// is fewer bytes written per page-out: fewer erases, less room on the
// filesystem, a quicker write and read. It frees no more RAM than before: the
// block goes either way.
//
// A compressed file is shorter than its block and starts with PZ_HDR bytes
// ('P', 'Z', the block's length). A file exactly the block's length is the block
// as it was, which is what is written when compressing would not save a quarter,
// when it could not get the memory for its output, or when the block changed
// between counting and writing. So a page file says which it is by its size.
//
// One work area for both directions: the compressor's table on the way out,
// the decompressor's input window on the way in. Page-outs and page-ins are one
// at a time (g_pg_lock), and the stack here was measured for littlefs's write,
// not for 2 KB more of its own.
#define PZ_HDR 6u
static union {
    uint16_t table[PLZ_TABLE];
    uint8_t  window[PLZ_TABLE * 2];
} g_pz;
static uint32_t g_pz_raw, g_pz_written;          // bytes paged out, and what went to flash for them

static bool ps_write(void *, uint32_t key, const void *d, uint32_t n) {
    char p[32];
    page_path(key, p, sizeof(p));
    task_alive();
    const uint8_t *src = (const uint8_t *)d;
    uint32_t c = n >= 64 ? plz_pack(src, n, g_pz.table, nullptr, 0) : 0;
    if (c && PZ_HDR + c <= n - n / 4) {
        // An allocation of exactly the size counted. Not one that makes room:
        // a plain malloc never pages anything out, and this task holds the
        // pager's lock besides (core/autoswap.h, rule 2).
        uint8_t *z = (uint8_t *)malloc(PZ_HDR + c);
        if (z) {
            uint32_t w = plz_pack(src, n, g_pz.table, z + PZ_HDR, c);
            if (w) {
                z[0] = 'P'; z[1] = 'Z';
                z[2] = (uint8_t)n; z[3] = (uint8_t)(n >> 8); z[4] = (uint8_t)(n >> 16); z[5] = (uint8_t)(n >> 24);
                task_alive();
                bool ok = storage_write_file(p, z, PZ_HDR + w);
                free(z);
                if (ok) { g_pz_raw += n; g_pz_written += PZ_HDR + w; }
                return ok;
            }
            free(z);                              // it changed while being counted: raw
        }
    }
    bool ok = storage_write_file(p, src, n);
    if (ok) { g_pz_raw += n; g_pz_written += n; }
    return ok;
}

struct PzFile { const char *path; };
static uint32_t pz_read(void *c, uint32_t off, uint8_t *buf, uint32_t cap) {
    task_alive();
    return storage_read_at(((PzFile *)c)->path, PZ_HDR + off, buf, cap);
}

static bool ps_read(void *, uint32_t key, void *buf, uint32_t n) {
    char p[32];
    page_path(key, p, sizeof(p));
    bool is_dir = false; uint32_t sz = 0;
    if (!storage_stat(p, &is_dir, &sz) || is_dir) return false;
    task_alive();
    if (sz == n) return storage_read_file(p, (uint8_t *)buf, n) == n;
    if (sz <= PZ_HDR || sz >= n) return false;
    uint8_t h[PZ_HDR];
    if (storage_read_at(p, 0, h, PZ_HDR) != PZ_HDR) return false;
    uint32_t len = (uint32_t)h[2] | ((uint32_t)h[3] << 8) | ((uint32_t)h[4] << 16) | ((uint32_t)h[5] << 24);
    if (h[0] != 'P' || h[1] != 'Z' || len != n) return false;
    // Straight into the block; the checksum over it (pager.cpp) is the last word.
    PzFile f{p};
    return plz_unpack(pz_read, &f, sz - PZ_HDR, g_pz.window, sizeof(g_pz.window), (uint8_t *)buf, n);
}
static void ps_remove(void *, uint32_t key) {
    char p[32];
    page_path(key, p, sizeof(p));
    storage_remove(p);
}

// One file in the page folder that nobody wants, found during a walk and
// removed after it (a directory is never changed while it is being walked).
struct SweepFind {
    bool (*keep)(void *, uint32_t);
    void *kctx;
    char  name[16];
    bool  found;
};
static void sweep_cb(void *c, const char *name, bool is_dir, uint32_t) {
    SweepFind *f = (SweepFind *)c;
    if (f->found || is_dir || strlen(name) >= sizeof(f->name)) return;
    char *end = nullptr;
    unsigned long k = strtoul(name, &end, 16);
    bool page = end && !*end && strlen(name) == 8;
    if (page && f->keep(f->kctx, (uint32_t)k)) return;
    snprintf(f->name, sizeof(f->name), "%s", name);     // a stale page file, or not one at all
    f->found = true;
}
static uint32_t ps_sweep(void *, bool (*keep)(void *, uint32_t), void *kctx) {
    uint32_t n = 0;
    for (int guard = 0; guard < 64; guard++) {
        SweepFind f{keep, kctx, "", false};
        if (!storage_walk(PAGE_DIR, sweep_cb, &f) || !f.found) break;
        char p[40];
        snprintf(p, sizeof(p), PAGE_DIR "/%s", f.name);
        if (!storage_remove(p)) break;
        n++;
        task_alive();
    }
    return n;
}

bool link_running(void);        // link.cpp

static Pager *pager(void) {
    Pager *pg = heap_pager();
    if (pg && !pg->store.write) pg->store = PageStore{nullptr, ps_write, ps_read, ps_remove, ps_sweep};
    return pg;
}

static void why_note(AsWhy w) {
    g_why = w;
    g_why_ms = task_now_ms() | 1;
}

// Files being written as streams (storage's sink hook). "Filling" is one open
// AND written to in the last 5 s: a sink whose writer was killed is never
// closed, and must not stop paging until a restart.
static volatile uint32_t g_sinks, g_sink_ms;
static uint32_t storage_sinks_open(void) {
    if (!g_sinks || (uint32_t)(task_now_ms() - g_sink_ms) >= 5000u) return 0;
    return g_sinks;
}

// A download is filling the storage (every 32 KB it writes). With memory paged
// out, say once in a while that the page files are running out of room.
static void sink_note(void);
static void sink_event(int ev, uint32_t written, uint32_t len) {
    if (ev == STORAGE_SINK_CLOSE) { if (g_sinks) g_sinks--; return; }
    g_sink_ms = task_now_ms();
    if (ev == STORAGE_SINK_OPEN) { g_sinks++; return; }
    // A length of 0: the writer still holds the filesystem lock (storage.h), and
    // sink_note takes the swap's, so nothing is said this time.
    if (written / 32768u != (written - len) / 32768u) sink_note();
}

static void sink_note(void) {
    uint32_t now = task_now_ms();
    if (g_warned_ms && (uint32_t)(now - g_warned_ms) < 30000u) return;
    SwapTotals t;
    swap_totals(&t);
    uint32_t paged = t.paged_bytes;
    if (!paged && !t.file_on) return;            // nothing in swap: nothing at stake
    // The cached figure (measured again at most every 5 s): a walk of the
    // filesystem every 32 KB would slow the download it is watching.
    uint32_t total = storage_total_bytes(), free_b = storage_free_bytes_display();
    if (free_b >= as_warn_level(total)) return;
    g_warned_ms = now | 1;
    log_addf(LOG_K_WARN, "swap: storage for the page files is getting low (%u KB free, %u KB paged out)",
             (unsigned)(free_b / 1024), (unsigned)(paged / 1024));
    // Only where a person is reading this task's output (a shell at a terminal,
    // not the USB task writing what was dropped on the drive), and not into a
    // host tool's file transfer: link's PUT is a framed protocol, and a line in
    // the middle of it is garbage to the tool. The log has it either way.
    if (sudo_can_ask() != SUDO_CAN_ASK || (link_running() && !out_capturing())) return;
    out_warn("Storage is getting low for the page file: %u KB free, %u KB of memory paged out to it. "
             "Nothing is lost, but memory cannot be paged out again until there is room.",
             (unsigned)(free_b / 1024), (unsigned)(paged / 1024));
}

// Remove an internal swap folder: its chunks, then itself.
static void remove_internal(const char *path) {
    bool is_dir = false; uint32_t sz = 0;
    if (!storage_stat(path, &is_dir, &sz) || !is_dir) return;
    char p[80];
    for (uint32_t i = 0; i < 1000; i++) {
        snprintf(p, sizeof(p), "%s/c%03u", path, (unsigned)i);
        if (!storage_remove(p)) break;
        task_alive();
    }
    storage_remove(path);
}

// A package asked for swap and there is none (rule 1, for fw_vm_alloc). Start
// one on internal flash, sized for twice what it asked (64 KB to 1 MB), under
// the same rules as a page-out: nothing being written, room above the floor.
// One left from earlier in this boot is removed first, whatever its size.
void swappage_vm_start(uint32_t bytes) {
    if (storage_sinks_open()) return;
    uint32_t kb = (bytes + 1023u) / 1024u * 2u;
    kb = (kb + 63u) & ~63u;
    if (kb < 64) kb = 64;
    if (kb > 1024) return;
    remove_internal(SWAP_AUTO_PATH);
    uint64_t need = (uint64_t)kb * 1024u + (uint64_t)kb / 4u * 512u + as_floor(storage_total_bytes());
    if (storage_free_bytes() < need) return;
    if (swap_start_auto_locked(kb))
        log_addf(LOG_K_INFO, "swap: started %u KB at %s for a package (Swap.Auto)", (unsigned)kb, SWAP_AUTO_PATH);
}

void swappage_totals(SwapTotals *o) {
    Pager *pg = heap_pager();
    if (!pg) return;
    pager_paged(pg, &o->paged_bytes, &o->paged_blocks);
    o->page_outs = pg->st.outs;
    o->page_ins = pg->st.ins;
    o->discards = pg->st.discards;
    o->discard_kb = pg->st.discard_kb;
    if (o->auto_on) {
        uint32_t total = storage_total_bytes(), free_b = storage_free_bytes_display();
        uint32_t floor = as_floor(total);
        o->page_room = free_b > floor ? free_b - floor : 0;
    }
}

void swappage_boot(void) {
    // Swap.Auto's swap for packages is for one boot: nothing in it outlives one.
    if (strcmp(reg_get("Swap.Path", ""), SWAP_AUTO_PATH) != 0) remove_internal(SWAP_AUTO_PATH);
    Pager *pg = pager();
    if (!pg) return;
    bool is_dir = false; uint32_t sz = 0;
    if (!storage_stat(PAGE_DIR, &is_dir, &sz)) storage_mkdir(PAGE_DIR);
    // Nothing is paged out at boot, so every file there is stale.
    LockGuard _l(&g_pg_lock);
    uint32_t n = pager_sweep(pg, true);
    if (n) log_addf(LOG_K_INFO, "swap: %u page file%s from before the restart removed", (unsigned)n, n == 1 ? "" : "s");
    storage_set_sink_hook(sink_event);
}

// --- a page-out done by somebody with the stack for it ----------------------------------
//
// Memory runs short deep inside things: a package's call to start a task, at
// the bottom of the shell, the sandbox and the package's own frames, had 1.6 KB
// of stack left on a Pico 2 W (measured), and a littlefs write needs more than
// that. So a caller without AS_STACK_NEED asks a helper instead and waits for
// it: the multiplexer of `tabs` (the only owner of pageable memory, so there is
// one exactly when there is something to page), which serves a request at the
// top of its loop, on its 8 KB stack, holding nothing. The caller holds no lock
// either (rule 2), so the wait cannot be part of a cycle; it is bounded anyway.
#define HELPERS_MAX 4
static volatile int      g_helpers;            // multiplexers running
static volatile int      g_helper_pid[HELPERS_MAX];
static volatile uint32_t g_req, g_served;      // request and answer numbers
static volatile bool     g_req_gave;           // what the last one gave back
#define HELP_WAIT_MS 3000u

static bool page_out_here(void);

void swap_helper(bool on) {
    int me = task_self();
    lock_hw_enter();
    for (int i = 0; i < HELPERS_MAX; i++) {
        if (on && !g_helper_pid[i]) { g_helper_pid[i] = me; g_helpers++; break; }
        if (!on && g_helper_pid[i] == me) { g_helper_pid[i] = 0; g_helpers--; break; }
    }
    lock_hw_exit();
}

static bool am_helper(void) {
    int me = task_self();
    for (int i = 0; i < HELPERS_MAX; i++) if (g_helper_pid[i] == me) return true;
    return false;
}

void swap_helper_tick(void) {
    uint32_t r = g_req;
    if (r == g_served) return;
    bool gave = page_out_here();
    g_req_gave = gave;
    __atomic_store_n(&g_served, r, __ATOMIC_RELEASE);
}

static bool page_out_by_helper(void) {
    if (!g_helpers || am_helper()) return false;     // never wait for itself
    lock_hw_enter();
    uint32_t r = ++g_req;
    lock_hw_exit();
    uint32_t t0 = task_now_ms();
    while ((int32_t)(__atomic_load_n(&g_served, __ATOMIC_ACQUIRE) - r) < 0) {
        if ((uint32_t)(task_now_ms() - t0) >= HELP_WAIT_MS || !g_helpers) return false;
        task_sleep_ms(2);
    }
    return g_req_gave;
}

bool swap_make_room_step(void) {
    Pager *pg = pager();
    if (!pg) return false;
    // Rule 2 first, before this pager's own lock (which would count).
    if (task_crit_active()) { why_note(AS_LOCKED); return false; }
    // Too deep for a littlefs write here: a helper with the stack does it, if
    // there is one (a discard needs no stack, and the helper does those too).
    if (task_stack_left() < AS_STACK_NEED && g_helpers) return page_out_by_helper();
    return page_out_here();
}

static bool page_out_here(void) {
    Pager *pg = pager();
    if (!pg) return false;
    LockGuard _l(&g_pg_lock);
    bool disc = false;
    uint32_t bytes = 0;
    int id = pager_pick(pg, AS_MIN_IDLE_MS, 0, &disc, &bytes);
    if (!id) return false;
    if (disc) return pager_discard(pg, id) != 0;    // a cache: no write, no rules

    AsGate g{};
    g.enabled = swap_auto_on();
    g.locks_held = false;
    g.stack_left = task_stack_left();
    g.sinks_open = storage_sinks_open();
    g.fs_total = storage_total_bytes();
    g.fs_free = 0xFFFFFFFFu;                    // the cheap rules first
    g.bytes = bytes;
    AsWhy w = as_may_page_out(&g);
    if (w != AS_OK) { if (w == AS_STACK) g_why_stack = g.stack_left; why_note(w); return false; }

    // Then room and wear, which pick what may be written: the coldest block
    // that fits under both, not necessarily the coldest.
    g.fs_free = storage_free_bytes();
    uint32_t now = task_now_ms();
    if (!g_budget.ready) as_budget_init(&g_budget, g.fs_free / 4096u, now);
    as_budget_refill(&g_budget, now);
    uint32_t floor = as_floor(g.fs_total);
    uint32_t room = g.fs_free > floor + 8192u ? (g.fs_free - floor - 8192u) & ~4095u : 0;
    uint32_t cap = room < g_budget.tokens ? room : g_budget.tokens;
    id = cap ? pager_pick(pg, AS_MIN_IDLE_MS, cap, &disc, &bytes) : 0;
    if (!id) { why_note(room <= g_budget.tokens ? AS_NO_ROOM : AS_WEAR); return false; }
    g.bytes = bytes;
    w = as_may_page_out(&g);
    if (w == AS_OK && !as_budget_take(&g_budget, bytes, now)) w = AS_WEAR;
    if (w != AS_OK) { why_note(w); return false; }

    uint32_t n = pager_out(pg, id);
    if (!n) return false;
    why_note(AS_OK);
    // Said in the log, at most every ten seconds, with what happened meanwhile.
    if (!g_logged_ms || (uint32_t)(now - g_logged_ms) >= 10000u) {
        uint32_t paged = 0, blocks = 0;
        pager_paged(pg, &paged, &blocks);
        log_addf(LOG_K_INFO, "swap: %u block%s of idle memory paged out to make room (%u KB paged out now; "
                 "compressed to %u%% on flash since boot)",
                 (unsigned)(pg->st.outs - g_logged_outs), pg->st.outs - g_logged_outs == 1 ? "" : "s",
                 (unsigned)((paged + 1023) / 1024),
                 g_pz_raw ? (unsigned)((uint64_t)g_pz_written * 100u / g_pz_raw) : 100u);
        g_logged_ms = now | 1;
        g_logged_outs = pg->st.outs;
    }
    return true;
}

int swap_page_in(int id) {
    if (!id) return 1;
    int st = heap_mh_state(id);
    if (st == HEAP_MH_RESIDENT || st == HEAP_MH_OUT) return 1;
    if (st < 0) return -1;
    Pager *pg = pager();
    if (!pg) return -1;
    if (task_crit_active()) return 0;           // see core/autoswap.h, rule 2
    for (int k = 0; k < 32; k++) {
        int r;
        {
            LockGuard _l(&g_pg_lock);
            r = pager_in(pg, id);
        }
        if (r == PAGER_IN_LOST) {
            log_addf(LOG_K_ERR, "swap: a paged-out block could not be read back; its owner starts it afresh");
            return -1;
        }
        if (r == PAGER_IN_OK) return 1;
        // No block for it: make room as any allocation would (which may page
        // out something else that has been idle longer), and try again.
        if (!apps_make_room_step()) return 0;
    }
    return 0;
}

void swap_housekeep(void) {
    if (task_crit_active()) return;
    Pager *pg = heap_pager();
    if (!pg || !pg->store.sweep) return;
    LockGuard _l(&g_pg_lock);
    pager_sweep(pg, false);
}

void swappage_status(void) {
    SwapTotals t;
    swap_totals(&t);
    if (!t.auto_on) {
        out_multi("  Auto      off: nothing is paged out by itself ('sudo swap auto on').");
    } else {
        out_multi("  Auto      on: idle memory goes to %s when RAM runs short; a package asking", PAGE_DIR);
        out_multi("            for swap gets one");
    }
    out_multi("  Paged     %u KB in %u block%s now; %u out, %u back, %u cache%s dropped (%u KB) since boot",
              (unsigned)((t.paged_bytes + 1023) / 1024), (unsigned)t.paged_blocks,
              t.paged_blocks == 1 ? "" : "s", (unsigned)t.page_outs, (unsigned)t.page_ins,
              (unsigned)t.discards, t.discards == 1 ? "" : "s", (unsigned)t.discard_kb);
    if (g_why_ms && g_why != AS_OK)
        out_multi("  Last      could not page out %u s ago: %s",
                  (unsigned)((task_now_ms() - g_why_ms) / 1000), as_why_str(g_why));
    if (g_why_ms && g_why == AS_STACK)
        out_multi("            (%u bytes of stack left there; a page-out needs %u)",
                  (unsigned)g_why_stack, (unsigned)AS_STACK_NEED);
    if (g_budget.ready)
        out_multi("  Flash     up to %u KB an hour (%u KB ready now); %u KB written since boot",
                  (unsigned)(g_budget.rate / 1024), (unsigned)(g_budget.tokens / 1024),
                  (unsigned)g_budget.spent_total_kb);
}
