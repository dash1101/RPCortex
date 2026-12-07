// swap: a swap file, on internal flash or on a microSD card, and the memory that
// lives in it (core/vmem.h).
//
//   swap                          where it is, how big, how much is in use, cache hits
//   sudo swap on [path] [KB]      start it (internal: /swap, 256 KB unless given;
//                                 card: a file that already exists, e.g. /sd/swap.bin)
//   sudo swap off                 stop it (refused while blocks are in use)
//   swap test [KB]                write a block through it and read it back, timed
//   swap auto                     what Swap.Auto has paged out, and why not when it could not
//   sudo swap auto on|off         Swap.Auto (on unless turned off)
//
// On internal flash the swap is a folder of 4 KB chunk files (/swap/c000 ...), on a
// card one file. The setting is kept (Swap.Path), so it starts again at every boot. A package uses
// it through fw_vm_alloc/read/write/free (rpc_app.h); its blocks go when it is
// unloaded.
//
// Where it should live. A card is the right place for a swap file that is written
// often: it is cheap, replaceable and large. Internal flash works and littlefs
// spreads the wear, but every page written back is a flash write, so it suits
// data that is mostly read (a page being browsed, a file being viewed) better than
// data rewritten constantly. Pages are written back only when they changed.
//
// SWAP.AUTO (on unless `sudo swap auto off`). Two things happen by themselves
// when it is on, and only when something could not get memory:
//
//   - The OS's own idle memory goes to page files in /os/page, one block at a
//     time, from the make-room ladder (shell/apps.cpp): a background tab's
//     screen and history in `tabs`, and (without a write) a full-screen app's
//     last frame. core/pager.h says what can and cannot be paged and why;
//     core/autoswap.h has the rules (no lock held, nothing being downloaded,
//     room left on the flash, a wear budget). The owner brings its block back
//     when it is next used (swap_page_in).
//   - A package that asks for swap (fw_vm_alloc) while none is set up gets
//     one: a folder of chunks at /os/vmswap, sized for what it asked, released
//     (RAM) when its last block goes and removed (flash) at the next boot.
//
// While memory is paged out, a download that brings the free space near the
// page files' floor is warned once (storage_set_sink_hook).
//
// A card cannot have a file created on it from here (the FAT driver reads only), so
// the swap file on a card is made once on a computer: any file of the size wanted,
// e.g. `fallocate -l 4M swap.bin` or `fsutil file createnew swap.bin 4194304`. It is
// then written in place, sector by sector, never grown or moved.
//
// A card can be pulled out while the swap is in use (core/swapcard.h). Reads and
// writes that need it fail, the pages changed in the cache stay in RAM, and the same
// card put back carries on with nothing lost. Another card, or the file changed on a
// computer, is not taken for it: that swap is lost, and a fresh one starts once its
// blocks have been given up. A card swap that could not start at boot (no card)
// starts when the card is there and something asks for swap.

#include "command.h"
#include "help.h"
#include "out.h"
#include "registry.h"
#include "persist.h"
#include "storage.h"
#include "lock.h"
#include "kernel.h"
#include "task.h"
#include "logring.h"
#include "../core/vmem.h"
#include "../core/pager.h"
#include "../core/autoswap.h"
#include "swap.h"
#if defined(RPC_HAS_SD) && RPC_HAS_SD
#include "sdcard.h"
#include "../core/swapcard.h"
extern "C" uint32_t rpc_rand32(void);
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SWAP_DEFAULT_PATH  "/swap"
#define SWAP_DEFAULT_KB    256u
#define SWAP_AUTO_PATH     "/os/vmswap"   // Swap.Auto's, for packages: this boot only
#define PAGE_DIR           "/os/page"     // Swap.Auto's page files (core/pager.h)

// swappage.cpp, or swappage_off.cpp in an image without `tabs` (see below).
void swappage_boot(void);
void swappage_status(void);
bool swappage_writes(void);

static RpcLock   g_lock;
static Vm        g_vm;
static VmFrame  *g_frames;
static uint8_t  *g_map;
static char      g_path[64];
static bool      g_on;
static bool      g_waiting;          // a card swap from the settings, not started yet (no card)
static uint32_t  g_waiting_try;
static bool      g_file_auto;        // the swap running is Swap.Auto's (SWAP_AUTO_PATH)

bool swap_auto_on(void) { return strcmp(reg_get("Swap.Auto", "true"), "false") != 0; }

// --- backends ----------------------------------------------------------------------

// Internal flash: a folder of SWAP_CHUNK-byte files, not one big file. littlefs
// keeps a file as a chain it can only rewrite from the point of a change to the end,
// so a page written back into the middle of a 256 KB file rewrote up to 256 KB,
// seconds of flash work without a yield: the first version of this did exactly that
// and the watchdog restarted the board. A page always falls inside one chunk, so
// writing it back rewrites 4 KB, whatever the size of the swap.
#define SWAP_CHUNK 4096u

static void chunk_path(uint32_t off, char *out, uint32_t cap) {
    snprintf(out, cap, "%s/c%03u", g_path, (unsigned)(off / SWAP_CHUNK));
}

static bool int_read(void *, uint32_t off, void *buf, uint32_t n) {
    if (off % SWAP_CHUNK + n > SWAP_CHUNK) return false;
    char p[80];
    chunk_path(off, p, sizeof(p));
    task_alive();
    return storage_read_at(p, off % SWAP_CHUNK, (uint8_t *)buf, n) == n;
}
static bool int_write(void *, uint32_t off, const void *buf, uint32_t n) {
    if (off % SWAP_CHUNK + n > SWAP_CHUNK) return false;
    char p[80];
    chunk_path(off, p, sizeof(p));
    task_alive();
    uint32_t size = 0;
    void *h = storage_open_rw(p, &size);
    if (!h) return false;
    bool ok = storage_rw_write(h, off % SWAP_CHUNK, buf, n);
    storage_close_rw(h);
    return ok;
}

#if defined(RPC_HAS_SD) && RPC_HAS_SD
static SwapCard g_card;
static bool     g_card_on;

static uint32_t now_ms(void) { return task_now_ms(); }
static const SwapCardOps kCardOps = {sd_extents, sd_sector_read, sd_sector_write, sd_poll, now_ms};

static bool card_read(void *, uint32_t off, void *buf, uint32_t n) { task_alive(); return swapcard_read(&g_card, off, buf, n); }
static bool card_write(void *, uint32_t off, const void *buf, uint32_t n) { task_alive(); return swapcard_write(&g_card, off, buf, n); }

static uint32_t dirty_pages(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; g_frames && i < VM_FRAMES; i++) n += g_frames[i].page >= 0 && g_frames[i].dirty;
    return n;
}

// Say in the log what the card did during the last call.
static void card_news(void) {
    if (!g_card_on) return;
    switch (swapcard_event(&g_card)) {
    case SWAPCARD_EV_GONE:
        log_addf(LOG_K_WARN, "swap: the card with %s was taken out; swap waits for it (%u changed page%s kept in RAM)",
                 g_path, (unsigned)dirty_pages(), dirty_pages() == 1 ? "" : "s");
        break;
    case SWAPCARD_EV_BACK:
        log_addf(LOG_K_INFO, "swap: the card is back; swap carries on with nothing lost");
        break;
    case SWAPCARD_EV_LOST:
        log_addf(LOG_K_ERR, "swap: a different card, or %s was changed on a computer; what was in swap is gone", g_path);
        break;
    default: break;
    }
}
#else
static void card_news(void) {}
#endif

// --- on and off -------------------------------------------------------------------------

static bool on_card(const char *path) { return !strncmp(path, "/sd/", 4); }

// The internal swap folder, `kb` KB of chunks, made if it is not there; its size
// (chunks found) otherwise. Every chunk is written now, so the space is the swap's
// from the start rather than discovered missing halfway through a write.
__attribute__((noinline)) static uint32_t make_internal(const char *path, uint32_t kb, bool quiet) {
    bool is_dir = false; uint32_t sz = 0;
    char p[80];
    if (storage_stat(path, &is_dir, &sz)) {
        if (!is_dir) { if (!quiet) out_err("%s is a file; the swap on internal flash is a folder.", path); return 0; }
        uint32_t n = 0;
        for (;; n++) {
            snprintf(p, sizeof(p), "%s/c%03u", path, (unsigned)n);
            if (!storage_stat(p, &is_dir, &sz) || sz != SWAP_CHUNK) break;
        }
        return n * SWAP_CHUNK;
    }
    uint32_t chunks = (kb * 1024 + SWAP_CHUNK - 1) / SWAP_CHUNK;
    if (chunks > 999) chunks = 999;
    if (!storage_would_fit(chunks * SWAP_CHUNK + chunks * 512)) {
        if (!quiet) out_err("No room for %u KB of swap (%u KB free).", (unsigned)kb,
                            (unsigned)(storage_free_bytes() / 1024));
        return 0;
    }
    if (!storage_mkdir(path)) { if (!quiet) out_err("Could not make %s.", path); return 0; }
    uint8_t *zero = (uint8_t *)calloc(1, SWAP_CHUNK);
    bool ok = zero != nullptr;
    for (uint32_t i = 0; ok && i < chunks; i++) {
        snprintf(p, sizeof(p), "%s/c%03u", path, (unsigned)i);
        ok = storage_write_file(p, zero, SWAP_CHUNK);
        task_alive();
        task_yield();
    }
    free(zero);
    if (!ok) { if (!quiet) out_err("Could not write the swap folder."); return 0; }
    return chunks * SWAP_CHUNK;
}

static void release_locked(void) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    g_card_on = false;
#endif
    free(g_frames); g_frames = nullptr;
    free(g_map);    g_map = nullptr;
    memset(&g_vm, 0, sizeof(g_vm));
    g_on = false;
    g_file_auto = false;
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

static bool start_locked(const char *path, uint32_t kb, bool quiet);

// Swap.Auto: a package asked for swap and there is none. Start one for it on
// internal flash, sized for twice what it asked (64 KB to 1 MB), under the same
// rules as a page-out: nothing being written, room above the floor.
static void auto_start_locked(uint32_t bytes) {
    if (storage_sinks_open()) return;
    uint32_t kb = (bytes + 1023u) / 1024u * 2u;
    kb = (kb + 63u) & ~63u;
    if (kb < 64) kb = 64;
    if (kb > 1024) return;
    uint32_t total = storage_total_bytes();
    bool is_dir = false; uint32_t sz = 0;
    // One left from earlier in this boot is used again if it is big enough.
    uint32_t have = 0;
    if (storage_stat(SWAP_AUTO_PATH, &is_dir, &sz) && is_dir) {
        have = make_internal(SWAP_AUTO_PATH, kb, true);
        if (have < kb * 1024u) { remove_internal(SWAP_AUTO_PATH); have = 0; }
    }
    if (!have) {
        uint64_t need = (uint64_t)kb * 1024u + (uint64_t)kb / 4u * 512u + as_floor(total);
        if (storage_free_bytes() < need) return;
    }
    if (start_locked(SWAP_AUTO_PATH, kb, true)) {
        g_file_auto = true;
        log_addf(LOG_K_INFO, "swap: started %u KB at %s for a package (Swap.Auto)", (unsigned)kb, SWAP_AUTO_PATH);
    }
}

// Nothing in the swap: its cache (8 KB of RAM) goes, and Swap.Auto's swap
// altogether.
static void auto_stop_locked(void) {
    if (!g_on || vm_stats(&g_vm).blocks) return;
    if (g_file_auto) { release_locked(); return; }
    if (VmFrame *f = vm_detach_frames(&g_vm)) { free(f); g_frames = nullptr; }
}

// A cache before a block is taken. False: no memory for it.
static bool frames_need_locked(void) {
    if (g_frames) return true;
    g_frames = (VmFrame *)malloc(sizeof(VmFrame) * VM_FRAMES);
    if (!g_frames) return false;
    vm_attach_frames(&g_vm, g_frames);
    return true;
}

__attribute__((noinline)) static bool start_locked(const char *path, uint32_t kb, bool quiet) {
    if (g_on) return true;
    snprintf(g_path, sizeof(g_path), "%s", path);       // the backends name chunks from it
    VmBackend be{nullptr, nullptr, nullptr};
    uint32_t size = 0;
    if (on_card(path)) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
        // A new id at every start: a card that held an earlier swap is never taken for this one.
        uint8_t id[8];
        uint32_t a = rpc_rand32(), b = rpc_rand32();
        memcpy(id, &a, 4); memcpy(id + 4, &b, 4);
        const char *why = "";
        if (!swapcard_open(&g_card, &kCardOps, path, id, &size, &why)) {
            if (!quiet) {
                if (!sd_present()) out_err("There is no card in the slot.");
                else if (strstr(why, "pieces"))
                    out_err("%s is in more than %u pieces on the card; copy it again onto a less full card.",
                            path, (unsigned)SWAPCARD_MAX_EXTENTS);
                else out_err("%s: %s (make it on a computer; see 'help swap').", path, why);
            }
            return false;
        }
        g_card_on = true;
        be = VmBackend{nullptr, card_read, card_write};
#else
        if (!quiet) out_err("This image has no microSD support.");
        return false;
#endif
    } else {
        size = make_internal(path, kb, quiet);
        if (size < VM_PAGE) return false;
        be = VmBackend{nullptr, int_read, int_write};
    }
    uint32_t pages = size / VM_PAGE;
    // The cache (8 KB) is taken when the first block is (frames_need_locked),
    // not now: a swap with nothing in it should cost no RAM beyond its map.
    g_map = (uint8_t *)malloc((pages + 7) / 8 + 1);
    if (!g_map || !vm_init(&g_vm, &be, size, g_map, nullptr)) {
        if (!quiet) out_err("Not enough memory for the swap cache (%u KB).",
                            (unsigned)(sizeof(VmFrame) * VM_FRAMES / 1024));
        release_locked();
        return false;
    }
    g_on = true;
    return true;
}

// --- what the rest of the OS and the ABI call --------------------------------------------

// Keep the swap usable: start a card swap that was waiting for its card, and start
// afresh on a lost one once nothing holds a block of it. Called with the lock held.
static void tend_locked(void) {
    if (!g_on && g_waiting) {
        uint32_t now = task_now_ms();
        if (g_waiting_try && now - g_waiting_try < 1000) return;
        g_waiting_try = now ? now : 1;
        char path[64];                    // start_locked writes g_path itself
        snprintf(path, sizeof(path), "%s", g_path);
        if (start_locked(path, (uint32_t)atoi(reg_get("Swap.SizeKB", "256")), true)) {
            g_waiting = false;
            log_addf(LOG_K_INFO, "swap: the card is in; swap started on %s", g_path);
        }
        return;
    }
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (g_on && g_card_on && g_card.state == SWAPCARD_LOST && vm_stats(&g_vm).blocks == 0) {
        char path[64];
        snprintf(path, sizeof(path), "%s", g_path);
        release_locked();
        snprintf(g_path, sizeof(g_path), "%s", path);
        g_waiting = true;
        g_waiting_try = 0;
        tend_locked();
    }
#endif
}

int swap_alloc(uint32_t bytes, int owner) {
    LockGuard _l(&g_lock);
    tend_locked();
    if (!g_on && !g_waiting && swap_auto_on()) auto_start_locked(bytes);
    if (!g_on) return -3;
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (g_card_on) {
        swapcard_check(&g_card);
        card_news();
        if (g_card.state != SWAPCARD_OK) return -3;     // no card, or a lost swap still in use
    }
#endif
    if (!frames_need_locked()) return -1;
    int h = vm_alloc(&g_vm, bytes, owner);
    if (h < 0) auto_stop_locked();
    return h;
}
int swap_free(int h, int owner) {
    LockGuard _l(&g_lock);
    if (!g_on || h < 0 || h >= (int)VM_MAX_BLOCKS || !g_vm.blocks[h].used || g_vm.blocks[h].owner != owner)
        return 0;
    int r = vm_free(&g_vm, h) ? 1 : 0;
    tend_locked();
    auto_stop_locked();
    return r;
}
int32_t swap_io(int h, int owner, uint32_t off, void *rbuf, const void *wbuf, uint32_t n) {
    LockGuard _l(&g_lock);
    if (!g_on || h < 0 || h >= (int)VM_MAX_BLOCKS || !g_vm.blocks[h].used || g_vm.blocks[h].owner != owner)
        return -1;
    int32_t r = rbuf ? vm_read(&g_vm, h, off, rbuf, n) : vm_write(&g_vm, h, off, wbuf, n);
    card_news();
    return r;
}
// A package's blocks, when it is unloaded (apps.cpp).
void swap_free_owner(int owner) {
    LockGuard _l(&g_lock);
    if (g_on) vm_free_owner(&g_vm, owner);
    tend_locked();
    auto_stop_locked();
}

void swap_boot(void) {
    swappage_boot();
    const char *p = reg_get("Swap.Path", "");
    // Swap.Auto's swap for packages is for one boot: nothing in it outlives one.
    if (strcmp(p, SWAP_AUTO_PATH) != 0) remove_internal(SWAP_AUTO_PATH);
    if (!p[0]) return;
    LockGuard _l(&g_lock);
    if (start_locked(p, (uint32_t)atoi(reg_get("Swap.SizeKB", "256")), true)) return;
    if (on_card(p)) {
        // Most likely no card yet: start when there is one (tend_locked).
        snprintf(g_path, sizeof(g_path), "%s", p);
        g_waiting = true;
        log_addf(LOG_K_WARN, "swap: no card with %s yet; swap starts when it is there", p);
    } else {
        log_addf(LOG_K_WARN, "swap: %s could not be started", p);
    }
}

// --- Swap.Auto -------------------------------------------------------------------------------
// The page files (swap_make_room_step, swap_page_in, the sink warning) are
// swappage.cpp, in an image with `tabs` (the only owner of pageable memory);
// without it, swappage_off.cpp drops caches and writes nothing.

void swap_totals(SwapTotals *o) {
    memset(o, 0, sizeof(*o));
    o->auto_on = swap_auto_on();
    {
        LockGuard _l(&g_lock);
        if (g_on) {
            VmStats s = vm_stats(&g_vm);
            o->file_on = true;
            o->file_auto = g_file_auto;
            o->file_bytes = s.pages_total * VM_PAGE;
            o->file_used = s.pages_used * VM_PAGE;
            o->hits = s.hits;
            o->misses = s.misses;
            o->writebacks = s.writebacks;
        }
    }
    if (Pager *pg = heap_pager()) {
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
    o->used_bytes = o->file_used + o->paged_bytes;
    o->size_bytes = o->file_bytes + o->paged_bytes + o->page_room;
}

static void auto_status(void) {
    SwapTotals t;
    swap_totals(&t);
    if (!t.auto_on) {
        out_multi("  Auto      off: nothing is paged out by itself ('sudo swap auto on').");
    } else if (!heap_pager()) {
        out_multi("  Auto      on, but this heap cannot page; packages still get a swap file when they ask.");
    } else if (swappage_writes()) {
        out_multi("  Auto      on: idle memory goes to %s when RAM runs short; a package asking", PAGE_DIR);
        out_multi("            for swap gets one");
    } else {
        out_multi("  Auto      on: without tabs nothing here is paged; an idle app's frame is dropped,");
        out_multi("            and a package asking for swap gets one");
    }
    if (heap_pager()) {
        out_multi("  Paged     %u KB in %u block%s now; %u out, %u back, %u cache%s dropped (%u KB) since boot",
                  (unsigned)((t.paged_bytes + 1023) / 1024), (unsigned)t.paged_blocks,
                  t.paged_blocks == 1 ? "" : "s", (unsigned)t.page_outs, (unsigned)t.page_ins,
                  (unsigned)t.discards, t.discards == 1 ? "" : "s", (unsigned)t.discard_kb);
        swappage_status();
    }
}

// --- the command ----------------------------------------------------------------------------

static void file_status(void);
static void status(void) {
    file_status();
    auto_status();
}

static void file_status(void) {
    LockGuard _l(&g_lock);
    if (!g_on && g_waiting) {
        out_multi("  Swap      %s (microSD), waiting for the card: it starts when the card is in.", g_path);
        return;
    }
    if (!g_on) {
        out_multi("  File      none. 'sudo swap on' starts one on internal flash (%s, %u KB),",
                  SWAP_DEFAULT_PATH, (unsigned)SWAP_DEFAULT_KB);
        out_multi("            'sudo swap on /sd/swap.bin' on a card (a file made on a computer).");
        return;
    }
    VmStats s = vm_stats(&g_vm);
    out_multi("  Swap      %s (%s%s)", g_path, on_card(g_path) ? "microSD" : "internal flash",
              g_file_auto ? ", started by Swap.Auto for a package" : "");
    out_multi("  Size      %u KB, %u KB in use in %u block%s", (unsigned)(s.pages_total * VM_PAGE / 1024),
              (unsigned)(s.pages_used * VM_PAGE / 1024), (unsigned)s.blocks, s.blocks == 1 ? "" : "s");
    out_multi("  Cache     %u KB of RAM%s; %u hits, %u misses, %u pages written back",
              g_frames ? (unsigned)(VM_FRAMES * VM_PAGE / 1024) : 0u, g_frames ? "" : " (none while empty)",
              (unsigned)s.hits, (unsigned)s.misses, (unsigned)s.writebacks);
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (g_card_on) {
        swapcard_check(&g_card);
        card_news();
        if (g_card.state == SWAPCARD_GONE)
            out_multi("  Card      taken out %u s ago. Put it back to carry on; %u changed page%s wait in RAM.",
                      (unsigned)((task_now_ms() - g_card.gone_at) / 1000), (unsigned)dirty_pages(),
                      dirty_pages() == 1 ? "" : "s");
        else if (g_card.state == SWAPCARD_LOST)
            out_multi("  Card      not the one this swap was on; what was in swap is gone. It starts afresh once the packages using it let go.");
        else if (g_card.gone_count)
            out_multi("  Card      taken out and put back %u time%s, nothing lost.",
                      (unsigned)g_card.back_count, g_card.back_count == 1 ? "" : "s");
    }
#endif
}

static int self_test(uint32_t kb) {
    if (!kb) kb = 32;
    int h = swap_alloc(kb * 1024, -100);
    if (h < 0) { out_err("Could not take %u KB of swap (is it on, and that big?).", (unsigned)kb); return 1; }
    uint8_t buf[256];
    uint32_t t0 = task_now_ms();
    bool ok = true;
    for (uint32_t off = 0; ok && off < kb * 1024; off += sizeof(buf)) {
        for (uint32_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)((off + i) * 7 + 3);
        ok = swap_io(h, -100, off, nullptr, buf, sizeof(buf)) == (int32_t)sizeof(buf);
        task_alive();
    }
    uint32_t t1 = task_now_ms();
    for (uint32_t off = 0; ok && off < kb * 1024; off += sizeof(buf)) {
        ok = swap_io(h, -100, off, buf, nullptr, sizeof(buf)) == (int32_t)sizeof(buf);
        for (uint32_t i = 0; ok && i < sizeof(buf); i++) ok = buf[i] == (uint8_t)((off + i) * 7 + 3);
        task_alive();
    }
    uint32_t t2 = task_now_ms();
    swap_free(h, -100);
    if (!ok) { out_err("The swap file did not give back what was written."); return 1; }
    out_ok("%u KB written in %u ms and read back in %u ms, every byte right.",
           (unsigned)kb, (unsigned)(t1 - t0), (unsigned)(t2 - t1));
    return 0;
}

static int cmd_swap(int argc, char **argv) {
    const char *sub = argc >= 2 ? argv[1] : "";
    if (!sub[0] || !strcmp(sub, "status")) { status(); return 0; }
    if (!strcmp(sub, "test")) return self_test(argc >= 3 ? (uint32_t)atoi(argv[2]) : 0);
    if (!strcmp(sub, "auto")) {
        const char *v = argc >= 3 ? argv[2] : "";
        if (!v[0]) { auto_status(); return 0; }
        bool on = !strcmp(v, "on");
        if (!on && strcmp(v, "off") != 0) { help_usage("swap"); return 1; }
        reg_set("Swap.Auto", on ? "true" : "false");
        persist_save_registry();
        if (on) out_ok("Swap.Auto on: when RAM runs short, idle memory is paged out to the flash.");
        else    out_ok("Swap.Auto off. What is paged out now comes back as it is used.");
        return 0;
    }
    if (!strcmp(sub, "on")) {
        const char *path = argc >= 3 ? argv[2] : SWAP_DEFAULT_PATH;
        uint32_t kb = argc >= 4 ? (uint32_t)atoi(argv[3]) : SWAP_DEFAULT_KB;
        if (kb < 8) kb = 8;
        bool ok;
        {
            LockGuard _l(&g_lock);
            // The one Swap.Auto started for a package goes first: this replaces it.
            if (g_on && g_file_auto) {
                if (vm_stats(&g_vm).blocks) {
                    out_err("The swap file Swap.Auto started is in use by a package; try again when it is done.");
                    return 1;
                }
                release_locked();
            }
            ok = start_locked(path, kb, false);
        }
        if (!ok) return 1;
        char k[12]; snprintf(k, sizeof(k), "%u", (unsigned)kb);
        reg_set("Swap.Path", path);
        reg_set("Swap.SizeKB", k);
        persist_save_registry();
        out_ok("Swap on: %s. It starts again at every boot.", path);
        status();
        return 0;
    }
    if (!strcmp(sub, "off")) {
        LockGuard _l(&g_lock);
        if (g_on && vm_stats(&g_vm).blocks) {
            out_err("%u block%s still in use; unload the packages using them first.",
                    (unsigned)vm_stats(&g_vm).blocks, vm_stats(&g_vm).blocks == 1 ? " is" : "s are");
            return 1;
        }
        release_locked();
        g_waiting = false;
        reg_set("Swap.Path", "");
        persist_save_registry();
        out_ok("Swap off. The file stays; 'rm' it to have the space back.");
        return 0;
    }
    help_usage("swap");            // the forms are help's (help.cpp)
    return 1;
}

void swap_register(void) {
    static const Command c{"swap", "a swap file for memory that does not fit in RAM", cmd_swap,
                           nullptr, LEVEL_USER, FORMS_SWAP};
    cmd_register(&c);
}
