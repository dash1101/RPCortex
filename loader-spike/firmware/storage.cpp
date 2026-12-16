// littlefs v2 over the tail of the on-board flash.
//
// The version is pinned to v2.11 — byte-identical to the one MicroPython's rp2
// port builds — so the on-disk format matches what a v1.0 device already has.
// That is what keeps an in-place migration open rather than requiring every
// device to be wiped. Format compatibility is necessary but not sufficient: the
// GEOMETRY below (block size, count, offset) has to match the layout an existing
// device was formatted with, and that must be read off a real device before any
// migration is promised.

#include "storage.h"
#include "lock.h"
#include "iostat.h"
#include "task.h"
#include "autoswap.h"
#include "sha256.h"

// --- a second volume ----------------------------------------------------------
//
// An SD card is a whole filesystem that is not this one, and every caller in the
// OS reaches a file through the storage_* calls below. So "/sd/..." is routed
// here, at the top of each one, and everything above — `ls`, `cat`, `tree`, the
// ABI's fw_dir_* and therefore any package's file browser — works on the card
// with no further change anywhere.
//
// TWO RULES, both learned the hard way elsewhere in this file:
//
//   * The branch goes BEFORE the LockGuard. An SD read is an SPI transaction
//     that yields, and holding the littlefs lock across it would stop every
//     other task touching a file for its duration.
//   * The prefix match is exact. "/sdcard" is an ordinary flash path and must
//     stay one; sd_owns_path is what decides.
//
// Compiled out entirely on boards without the SD build (and in the loader
// spike, which does not have os/ on its include path at all), so this costs a
// non-SD image nothing — not a branch, not a symbol.
#if defined(RPC_HAS_SD) && RPC_HAS_SD
#include "sdcard.h"
#define SD_ROUTE(p) (sd_owns_path(p))
#else
#define SD_ROUTE(p) (false)
#endif

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "lfs.h"
#include "pico/stdlib.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/flash.h"

// Last 512 KB of flash. The firmware lives at the start; apps live at the end.
// One lock for the whole filesystem.
//
// littlefs keeps bookkeeping in RAM while a file is open, and two tasks writing
// at once interleave those updates and corrupt it. This is the thing that made
// the scheduler cooperative until now: one task at a time inside here, everyone
// else waits their turn.
//
// It is held for a whole OPERATION, not per call — storage_copy streams a file
// in chunks and must not have another task open something halfway through. The
// lock is recursive, so an operation built out of other operations still works.
RpcLock g_fs_lock;

// How much flash the FIRMWARE gets. Everything after it is the filesystem.
//
// A fixed reserve rather than "wherever the binary happens to end". The end of
// the binary moves every time the firmware grows, and if the filesystem started
// there, an update that added a few kilobytes would shift the whole filesystem
// and lose every file on it. A fixed boundary means an update is safe as long as
// the firmware still fits under it, and kboot checks exactly that.
//
// 1.5 MB against a current binary of ~750 KB.
//
// Sized for OTA rather than for today. An update downloads the new image to the
// filesystem and then writes it over this region, so the reserve has to hold an
// image with room to grow — and an image that outgrew its reserve mid-update
// would be discovered by overwriting the start of the filesystem.
//
// It leaves 2.5 MB of filesystem on a 4 MB board. Raising it MOVES where the
// filesystem starts, so the first boot after this change finds none and builds
// a fresh one: accounts, settings and installed packages go once. Paid
// deliberately now rather than after anyone is relying on the contents.
// 2 MB, split in half: the firmware runs from the first megabyte, and the
// second is a STAGING slot an update is assembled in.
//
// The staging slot exists because source and destination are the same physical
// flash chip. An update has to read the new image while erasing the old one,
// and the moment the firmware region is erased, littlefs — which lives in it —
// is gone with it. So the image is first copied somewhere the erase does not
// touch, and the final copy reads from a fixed offset with no filesystem
// involved at all.
//
// Halves rather than a tight fit: an image that outgrew its slot would be
// discovered by overwriting something, and 694 KB in a 1 MB slot leaves real
// room to grow.
// PER PART, because the parts are not the same size.
//
// RP2350 boards hold 4 MB: 2 MB of reserve leaves 2 MB of filesystem, which is
// the arrangement above and is unchanged. Moving it would relocate every
// existing filesystem, so it does not move.
//
// RP2040 boards hold 2 MB IN TOTAL. A 2 MB reserve therefore left them with a
// filesystem of exactly zero bytes — the image booted, the shell ran, and
// nothing could be saved. It went unnoticed because every hardware test was on
// a Pico 2 W.
//
// 1664 KB is 832 for the firmware and 832 to stage an update in, against an
// image of 788 KB. That is 44 KB of headroom and 384 KB of filesystem, with
// wireless, Bluetooth, TLS and over-the-air updates all still in. It only fits
// because the build moved from -O3 to -Os; at -O3 the image was 1002 KB and
// there was no arrangement of two slots and a filesystem that worked.
// AND PER BOARD WITHIN A PART, because the wireless image is three times the
// size of the plain one. Almost all of that difference is the CYW43 firmware
// blob, which is 227 KB of the 788 and cannot be made smaller.
//
//   pico_w   788 KB image   832 KB slot    384 KB filesystem
//   pico     288 KB image   512 KB slot   1024 KB filesystem
//
// Giving the non-wireless board the wireless board's slot cost it a megabyte
// of storage to reserve room for a radio it does not have.
// The slot is sized to the image plus room to grow, not to the part. A slot
// larger than the firmware needs is storage nobody gets, doubled — because the
// staging half is reserved to match.
//
//   board     image   slot    spare   filesystem
//   pico2_w    915     1024     109       2048
//   pico_w     746      832      86        384
//   pico2      319      512     193       3072
//   pico       245      384     139       1280
//
// The wireless images carry the 227 KB CYW43 blob and cannot be made much
// smaller; the plain ones have no radio and no business reserving room for one.
//
// os/CMakeLists.txt OWNS the number and writes it out, so build.sh checks each
// image against what the firmware actually holds rather than a second copy of
// the table. A slot check reading its own guess is not a check. What follows is
// only the fallback for a build that does not set it — the loader spike, and
// anyone compiling this file alone.
#ifndef RPC_FW_RESERVE
  #if PICO_RP2040
    #define RPC_FW_RESERVE (768 * 1024)
  #else
    #define RPC_FW_RESERVE (1024 * 1024)
  #endif
#endif

// Where the firmware runs, and where an update is assembled. A big-slot image
// (os/CMakeLists.txt, Pico W only) runs from the whole reserve and has no staging
// area: storage_stage_file_ex and the USB drive refuse, so nothing ever writes
// over the back half of the running firmware.
#if defined(RPC_FW_BIGSLOT) && RPC_FW_BIGSLOT
#define RPC_FW_SLOT    (RPC_FW_RESERVE)
#define RPC_NO_STAGE   1
#else
#define RPC_FW_SLOT    (RPC_FW_RESERVE / 2)
#define RPC_NO_STAGE   0
#endif
#define RPC_STAGE_OFF  (RPC_FW_RESERVE / 2)

// --- the region packages RUN from --------------------------------------------
//
// A position-independent package's read-only half is executed in place out of
// flash, so only its writable half is resident. The blob has to be somewhere,
// and this is it: fixed-size slots between the firmware reserve and the
// filesystem. os/CMakeLists.txt owns the numbers and this is the fallback for a
// build that does not set them — the loader spike, and anyone compiling this
// file alone.
//
// Zero slots on RP2040. A slot holds `svc` veneers naming firmware by ABI index,
// which only work for a package running unprivileged, and sandbox_rp2.cpp
// compiles that support out on ARMv6-M. See the note in os/CMakeLists.txt.
//
// THIS MOVES THE FILESYSTEM. It starts after the region rather than after the
// reserve, so a board updated from a firmware built without slots finds a
// littlefs whose geometry no longer matches, fails to mount and is reformatted.
// That is a one-time cost and it is not silent — build.sh prints the region on
// every build — but it is a real one.
#ifndef RPC_PKG_SLOT_BYTES
  #define RPC_PKG_SLOT_BYTES (256 * 1024)
#endif
#ifndef RPC_PKG_SLOT_COUNT
  #if defined(__ARM_ARCH_6M__) || PICO_RP2040
    #define RPC_PKG_SLOT_COUNT 0
  #else
    #define RPC_PKG_SLOT_COUNT 1
  #endif
#endif
#define RPC_PKG_OFF    RPC_FW_RESERVE
#define RPC_PKG_REGION ((uint32_t)RPC_PKG_SLOT_COUNT * (uint32_t)RPC_PKG_SLOT_BYTES)

#define FS_OFFSET      (RPC_FW_RESERVE + RPC_PKG_REGION)
#define FS_SIZE        (PICO_FLASH_SIZE_BYTES - FS_OFFSET)

// --- A/B partitions, and reading flash by its offset --------------------------
//
// On RP2350 the firmware lives in one of two partitions (core/ablayout.h), and
// the boot ROM maps the one it booted at 0x10000000 with everything else
// faulting. storage_map_flash, first thing at start-up, maps the rest of the
// chip after it, and every read of flash by offset (the filesystem, the
// package slot, the staging area) goes through storage_flash_ptr. On RP2040,
// and on an RP2350 still on the old layout (no partition table, image at 0),
// the map is the identity and this is XIP_BASE + offset, as it always was.
static uint32_t g_map_base;                    // flash offset at 0x10000000
static uint32_t g_map_bytes = PICO_FLASH_SIZE_BYTES;
static int      g_ab_part = -1;                // 0 A, 1 B, -1 no partitions

#if RPC_AB
#include "ablayout.h"
#include "hardware/structs/qmi.h"
#include "hardware/regs/qmi.h"

void storage_map_flash(void) {
    uint32_t a0 = qmi_hw->atrans[0];
    uint32_t base = ((a0 & QMI_ATRANS0_BASE_BITS) >> QMI_ATRANS0_BASE_LSB) * 4096u;
    g_ab_part = ab_which(RPC_FW_RESERVE, base);
    if (g_ab_part < 0) return;                 // the old layout: identity, leave it
    // Four 4 MB panes, each mapping the next 4 MB after the partition's start, to
    // the end of the chip. Pane 0's base is unchanged (the code running now is
    // fetched through it); it only grows.
    uint32_t left = PICO_FLASH_SIZE_BYTES - base;
    for (int i = 0; i < 4; i++) {
        uint32_t pane = left > 0x400000u ? 0x400000u : left;
        uint32_t pbase = base + (uint32_t)i * 0x400000u;
        qmi_hw->atrans[i] = ((pane / 4096u) << QMI_ATRANS0_SIZE_LSB) |
                            ((pbase / 4096u) << QMI_ATRANS0_BASE_LSB);
        left -= pane;
    }
    g_map_base = base;
    g_map_bytes = PICO_FLASH_SIZE_BYTES - base;
}

const void *storage_flash_ptr(uint32_t off) {
    return (const void *)(uintptr_t)ab_xip_addr(g_map_base, g_map_bytes, off);
}
#elif defined(ESP_PLATFORM)
// ESP32: flash is not mapped at a fixed address, and the filesystem is read
// through the flash driver (fs_read below). Nothing that maps flash by offset
// (the package slots, the USB transfer area) is in the ESP32 build yet, so
// there is no pointer to give; null says so rather than a wrong address.
void storage_map_flash(void) {}
const void *storage_flash_ptr(uint32_t) { return nullptr; }
#else
void storage_map_flash(void) {}
const void *storage_flash_ptr(uint32_t off) { return (const void *)(XIP_BASE + off); }
#endif

int storage_ab_part(void) { return g_ab_part; }

#if RPC_AB
uint32_t storage_ab_part_offset(int part) { return ab_part_off(RPC_FW_RESERVE, part); }
uint32_t storage_ab_part_bytes(void)      { return ab_part_bytes(RPC_FW_RESERVE); }
#else
uint32_t storage_ab_part_offset(int)      { return 0; }
uint32_t storage_ab_part_bytes(void)      { return 0; }
#endif
#define FS_BLOCK_SIZE  FLASH_SECTOR_SIZE          // 4096 — the erase unit
#define FS_PROG_SIZE   FLASH_PAGE_SIZE            // 256  — the program unit

static lfs_t  g_lfs;
static bool   g_mounted;

// Every change to the filesystem moves this on by one.
//
// A cached view of the filesystem cannot otherwise tell that what it describes
// has changed. The USB drive builds such a view and would keep serving it -- a
// file created from the shell simply would not be there -- so it compares this
// instead of trying to notice for itself.
static uint32_t g_generation;

uint32_t storage_generation(void) { return g_generation; }

// Called by every operation below that changes anything. Deliberately one
// place: the failure mode of a missed call is a stale view with nothing to
// indicate it.
static void bump(void) { g_generation++; }

// LET THE REST OF THE CORE RUN between flash operations.
//
// A littlefs call runs start to finish under g_fs_lock without yielding, and
// one write is a run of erases (36 ms each), programs and reads with CRC
// checks. A shell line writing a few files held core 0 for over a second: `ps
// -s` on a Pico 2 caught 1.4 s, with the PC sampled in fs_erase, fs_prog,
// fs_read and lfs_crc, while the USB task, the governor (and on a wireless
// board the radio's and SSH's work) waited behind it. That is the "it hangs now
// and then". So each block-device call gives the core away once the task has
// held it FS_YIELD_US. g_fs_lock is a task lock, so the filesystem stays this
// task's while it waits: only work that is not using it runs meanwhile. Before
// the scheduler is up task_yield does nothing, which is what boot needs.
//
// 20 ms, not less: at 5 ms a Pico W loading htop from its file took 28 ms
// instead of 20 and selftest's file test ran 7% slower, because every few reads
// handed the core to the radio's work. At 20 a package load is not interrupted
// and a hold is still bounded by one erase (36 ms) plus this.
#define FS_YIELD_US 20000u
static inline void fs_breathe(void) {
    if (task_slice_us() >= FS_YIELD_US) task_yield();
}

static int fs_read(const struct lfs_config *c, lfs_block_t block,
                   lfs_off_t off, void *buffer, lfs_size_t size) {
    (void)c;
    fs_breathe();
#if defined(ESP_PLATFORM)
    // Through the flash driver: the partition is not mapped into memory here
    // (storage_flash_ptr above).
    uint32_t t = iostat_start();
    bool ok = rpc_flash_read(FS_OFFSET + block * FS_BLOCK_SIZE + off, buffer, size);
    iostat_done(IO_FLASH, IO_READ, size, t);
    return ok ? 0 : LFS_ERR_IO;
#else
    // XIP: flash is memory-mapped for reading, so this is a memcpy.
    const uint8_t *src = (const uint8_t *)storage_flash_ptr(FS_OFFSET +
                                                            block * FS_BLOCK_SIZE + off);
    uint32_t t = iostat_start();
    memcpy(buffer, src, size);
    iostat_done(IO_FLASH, IO_READ, size, t);
    return 0;
#endif
}

// Flash writes and the second core.
//
// save_and_disable_interrupts is NOT enough once two cores are running. The SDK
// is explicit that an erase or program is unsafe while the other core executes
// from flash: XIP is unavailable for the duration, so the other core stalls
// mid-instruction-fetch and the operation is left half finished. That is a hard
// lockup AND a corrupted filesystem — recoverable only by erasing the chip,
// which is exactly the failure the stress test kept producing once core 1 came
// online.
//
// flash_safe_execute parks the other core in RAM first, then runs the operation
// with interrupts off. On a single-core build it costs nothing.
struct ProgArgs { uint32_t addr; const uint8_t *data; uint32_t len; };
struct EraseArgs { uint32_t addr; uint32_t len; };

static void do_prog(void *v) {
    ProgArgs *a = (ProgArgs *)v;
    flash_range_program(a->addr, a->data, a->len);
}
static void do_erase(void *v) {
    EraseArgs *a = (EraseArgs *)v;
    flash_range_erase(a->addr, a->len);
}

// The fallback matters: flash_safe_execute returns an error rather than acting
// if the other core has not registered as a lockout victim. Doing the operation
// anyway would be the original bug; refusing it corrupts nothing and littlefs
// reports a write error, which is recoverable.
static int guarded(void (*fn)(void *), void *args) {
    int rc = flash_safe_execute(fn, args, 2000);
    if (rc == PICO_OK) return 0;
    return -1;
}

// Every flash write and erase goes through one of these two, so they are where
// the disk activity is measured (core/iostat.h): the time includes parking the
// other core, which is time the flash is unavailable to everyone. Counted after
// flash_safe_execute has let the other core go, never inside it.
static int guarded_prog(ProgArgs *a) {
    uint32_t t = iostat_start();
    int rc = guarded(do_prog, a);
    iostat_done(IO_FLASH, IO_WRITE, a->len, t);
    return rc;
}
static int guarded_erase(EraseArgs *a) {
    uint32_t t = iostat_start();
    int rc = guarded(do_erase, a);
    iostat_done(IO_FLASH, IO_ERASE, a->len, t);
    return rc;
}

static int fs_prog(const struct lfs_config *c, lfs_block_t block,
                   lfs_off_t off, const void *buffer, lfs_size_t size) {
    (void)c;
    ProgArgs a{FS_OFFSET + block * FS_BLOCK_SIZE + off, (const uint8_t *)buffer, size};
    fs_breathe();
    return guarded_prog(&a) == 0 ? 0 : LFS_ERR_IO;
}

static int fs_erase(const struct lfs_config *c, lfs_block_t block) {
    (void)c;
    EraseArgs a{FS_OFFSET + block * FS_BLOCK_SIZE, FS_BLOCK_SIZE};
    fs_breathe();
    return guarded_erase(&a) == 0 ? 0 : LFS_ERR_IO;
}

static int fs_sync(const struct lfs_config *c) { (void)c; return 0; }

// The cache is four pages, not one. Every program call parks the other core
// and leaves XIP (guarded() above), and at one page per call that overhead was
// a quarter of the time spent programming. Measured on a Pico 2 W copying a 380
// KB file: 1526 program calls took 1.09 s, 384 calls of 1 KB took 0.80 s, and
// the copy went from 4.96 to 4.51 s. The other 3.47 s is 96 sector erases at
// 36 ms each, which is the flash chip's own speed and no setting here changes.
// The cost is 1.5 KB here plus 768 bytes more for each open file (littlefs
// gives every open file a cache this size). Not on disk: a filesystem made
// with the old size mounts unchanged.
#define FS_CACHE_SIZE  1024
static uint8_t g_read_buf[FS_CACHE_SIZE];
static uint8_t g_prog_buf[FS_CACHE_SIZE];
static uint8_t g_lookahead[16] __attribute__((aligned(8)));

static struct lfs_config g_cfg_live;

bool storage_init(bool format_if_needed) {
    // Field by field rather than a positional initialiser: lfs_config gains
    // members between releases, and a positional list silently shifts every
    // value along when it does.
    memset(&g_cfg_live, 0, sizeof(g_cfg_live));
    g_cfg_live.read  = fs_read;
    g_cfg_live.prog  = fs_prog;
    g_cfg_live.erase = fs_erase;
    g_cfg_live.sync  = fs_sync;
    g_cfg_live.read_size      = FS_PROG_SIZE;
    g_cfg_live.prog_size      = FS_PROG_SIZE;
    g_cfg_live.block_size     = FS_BLOCK_SIZE;
    g_cfg_live.block_count    = FS_SIZE / FS_BLOCK_SIZE;
    g_cfg_live.block_cycles   = 500;
    g_cfg_live.cache_size     = FS_CACHE_SIZE;
    g_cfg_live.lookahead_size = sizeof(g_lookahead);
    g_cfg_live.read_buffer = g_read_buf;
    g_cfg_live.prog_buffer = g_prog_buf;
    g_cfg_live.lookahead_buffer = g_lookahead;

    int err = lfs_mount(&g_lfs, &g_cfg_live);
    if (err && format_if_needed) {
        printf("  no filesystem found, formatting %u KB...\n", FS_SIZE / 1024);
        if (lfs_format(&g_lfs, &g_cfg_live) < 0) return false;
        err = lfs_mount(&g_lfs, &g_cfg_live);
    }
    g_mounted = (err == 0);
    return g_mounted;
}

// --- modification times -----------------------------------------------------
//
// littlefs v2 stores no timestamps, so they are kept as a custom attribute: type
// ATTR_MTIME, four bytes of Unix epoch. Every path that creates or changes a
// file must stamp it, because a listing where SOME entries have a date is worse
// than one where none do — the missing ones read as corruption rather than as an
// unsupported feature.
//
// rpc_now_epoch is a seam like rpc_rand32: the device backs it with the
// always-on clock, the host test with its own source, so storage.cpp stays free
// of hardware headers.
#define ATTR_MTIME 't'

extern "C" uint32_t rpc_now_epoch(void);

static void touch(const char *path) {
    uint32_t now = rpc_now_epoch();
    if (!now) return;                  // clock never set: leave it unstamped
    lfs_setattr(&g_lfs, path, ATTR_MTIME, &now, sizeof(now));
}

uint32_t storage_mtime(const char *path) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (sd_owns_path(path)) return sd_mtime(path);
#endif
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return 0;
    uint32_t t = 0;
    if (lfs_getattr(&g_lfs, path, ATTR_MTIME, &t, sizeof(t)) != (lfs_ssize_t)sizeof(t))
        return 0;
    return t;
}

// --- the full-disk guard ----------------------------------------------------
//
// A littlefs with no room left is how a device stops booting. It needs free
// blocks to commit metadata, so the last few per cent are not storage — they
// are the space the filesystem uses to remain a filesystem, and spending them
// turns a full disk into a broken one.
//
// The rule, and the asymmetry is the whole point: past the limit, anything that
// CREATES OR GROWS is refused, and anything that FREES is always allowed. A
// guard that stops you deleting files to recover is worse than no guard —
// leaving the only exit through a reflash.
#define FS_BLOCK_WARN 95      // per cent: say something
#define FS_BLOCK_STOP 98      // per cent: refuse to add anything more

// The last thing lfs_fs_size said when it failed, or 0. Kept because the numbers
// built on it cannot say "unknown": free space came out as 0 and the percentage
// as 0, so `df` printed a confident "100% used" with no "full" warning beside it
// for a filesystem nobody had measured (PAR-63). Callers that report space ask
// storage_fs_error() first and say they could not measure.
static int g_fs_size_err;

static lfs_ssize_t fs_used_blocks(void) {
    lfs_ssize_t used = lfs_fs_size(&g_lfs);
    g_fs_size_err = used < 0 ? (int)used : 0;
    return used;
}

// Computed without the lock, because every caller already holds it.
static uint32_t used_percent_locked(void) {
    if (!g_mounted) return 0;
    lfs_ssize_t used = fs_used_blocks();
    if (used < 0) return 0;
    uint32_t blocks = g_cfg_live.block_count;
    if (!blocks) return 100;
    return (uint32_t)((uint64_t)used * 100u / blocks);
}

// Would adding `bytes` cross the line?
//
// Checked BEFORE the write rather than reported after it, because littlefs
// discovers it has run out partway through and leaves a half-written file.
// lfs_fs_size walks every file's blocks, so it is measured ONCE here; this
// used to call it twice.
static bool room_for(uint32_t bytes) {
    if (!g_mounted) return false;
    uint32_t blocks = g_cfg_live.block_count;
    if (!blocks) return false;
    lfs_ssize_t used = fs_used_blocks();
    if (used < 0) return false;
    if ((uint64_t)used * 100u / blocks >= FS_BLOCK_STOP) return false;
    // Blocks needed, rounded up, plus one for the metadata the commit costs.
    uint32_t need = (bytes + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE + 1;
    uint32_t after = (uint32_t)used + need;
    return after * 100u / blocks < FS_BLOCK_STOP;
}

uint32_t storage_used_percent(void) {
    LockGuard _fs(&g_fs_lock);
    return used_percent_locked();
}

bool storage_would_fit(uint32_t bytes) {
    LockGuard _fs(&g_fs_lock);
    return room_for(bytes);
}

bool storage_write_file(const char *name, const uint8_t *data, uint32_t len) {
    // The card is mounted READ-ONLY, so every mutating call refuses a "/sd"
    // path here rather than letting littlefs try — which would either fail with
    // a confusing error or, if somebody ever made /sd a real directory in
    // flash, quietly write to the wrong place.
    if (SD_ROUTE(name)) return false;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    if (!room_for(len)) return false;
    lfs_file_t f;
    if (lfs_file_open(&g_lfs, &f, name, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC) < 0)
        return false;
    lfs_ssize_t n = lfs_file_write(&g_lfs, &f, data, len);
    // The close commits: a write that fails there never reached the file, and
    // saying it worked is how a copy or a saved setting goes missing silently.
    if (lfs_file_close(&g_lfs, &f) < 0) return false;
    if (n != (lfs_ssize_t)len) return false;
    touch(name);
    bump();
    return true;
}

bool storage_append_file(const char *name, const uint8_t *data, uint32_t len) {
    if (SD_ROUTE(name)) return false;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    if (!room_for(len)) return false;
    lfs_file_t f;
    if (lfs_file_open(&g_lfs, &f, name, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_APPEND) < 0)
        return false;
    lfs_ssize_t n = lfs_file_write(&g_lfs, &f, data, len);
    // The close commits: a write that fails there never reached the file, and
    // saying it worked is how a copy or a saved setting goes missing silently.
    if (lfs_file_close(&g_lfs, &f) < 0) return false;
    if (n != (lfs_ssize_t)len) return false;
    touch(name);
    bump();
    return true;
}

uint32_t storage_read_file(const char *name, uint8_t *buf, uint32_t cap) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (sd_owns_path(name)) {
        // A FAT read is short at every sector boundary, so this loops where the
        // littlefs one below does not.
        uint32_t got = 0;
        while (got < cap) {
            uint32_t n = sd_read_at(name, got, buf + got, cap - got);
            if (!n) break;
            got += n;
        }
        return got;
    }
#endif
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return 0;
    lfs_file_t f;
    if (lfs_file_open(&g_lfs, &f, name, LFS_O_RDONLY) < 0) return 0;
    lfs_ssize_t n = lfs_file_read(&g_lfs, &f, buf, cap);
    lfs_file_close(&g_lfs, &f);
    return n > 0 ? (uint32_t)n : 0;
}

// --- AppSource over a littlefs file ----------------------------------------
// Random access straight out of the file rather than slurping it into RAM. An
// app ELF is a few kilobytes here, but the loader is meant to survive one that
// is not, and reading it whole would double the peak RAM cost of loading.
struct FileHandle {
    // Which volume this handle belongs to. One handle type rather than two
    // because storage_close_source is given the handle and nothing else, so it
    // has to be able to tell them apart from the pointer alone.
    bool       is_sd;
    lfs_file_t f;                 // flash
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    char       path[96];          // card
#endif
};

#if defined(RPC_HAS_SD) && RPC_HAS_SD
static int sd_source_read(void *ctx, uint32_t off, void *dst, uint32_t len) {
    FileHandle *h = (FileHandle *)ctx;
    return (int)sd_read_at(h->path, off, (uint8_t *)dst, len);
}
#endif

// Every one of the source calls takes the filesystem lock, the same as the
// whole-file calls do. They used not to. littlefs keeps a list of open files and
// a read cache shared by all of them, so a source opened, read or closed on one
// task while another task (or the other core) was inside littlefs could leave
// that list holding a handle that had already been freed — after which every
// space calculation walks freed memory. The rollback image (855 KB) and a WAV
// being played are both read this way, for seconds at a time, which is the
// window that made it likely. Suspected cause of PAR-63; not confirmed on a board.
static int lfs_source_read(void *ctx, uint32_t off, void *dst, uint32_t len) {
    FileHandle *h = (FileHandle *)ctx;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return -1;
    if (lfs_file_seek(&g_lfs, &h->f, off, LFS_SEEK_SET) < 0) return -1;
    lfs_ssize_t n = lfs_file_read(&g_lfs, &h->f, dst, len);
    return (int)n;
}

uint32_t storage_read_at(const char *name, uint32_t off, uint8_t *buf, uint32_t cap) {
    if (!name || !buf || !cap) return 0;
    AppSource src;
    void *h = nullptr;
    if (!storage_open_source(name, &src, &h)) return 0;
    if (off >= src.size) { storage_close_source(h); return 0; }
    uint32_t room = src.size - off;
    if (cap > room) cap = room;
    int n = src.read(src.ctx, off, buf, cap);
    storage_close_source(h);
    return n > 0 ? (uint32_t)n : 0;
}

bool storage_open_source(const char *name, AppSource *src, void **handle) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (sd_owns_path(name)) {
        bool is_dir = false;
        uint32_t size = 0;
        if (!sd_stat(name, &is_dir, &size) || is_dir) return false;
        if (strlen(name) >= sizeof(((FileHandle *)nullptr)->path)) return false;
        FileHandle *h = (FileHandle *)malloc(sizeof(FileHandle));
        if (!h) return false;
        h->is_sd = true;
        snprintf(h->path, sizeof(h->path), "%s", name);
        src->ctx = h;
        src->read = sd_source_read;
        src->size = size;
        *handle = h;
        return true;
    }
#endif
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    FileHandle *h = (FileHandle *)malloc(sizeof(FileHandle));
    if (!h) return false;
    h->is_sd = false;
    if (lfs_file_open(&g_lfs, &h->f, name, LFS_O_RDONLY) < 0) { free(h); return false; }
    struct lfs_info info;
    uint32_t size = 0;
    if (lfs_stat(&g_lfs, name, &info) >= 0) size = info.size;
    src->ctx = h;
    src->read = lfs_source_read;
    src->size = size;
    *handle = h;
    return true;
}

// The name is kept so the mtime can be stamped at close, the same as the
// whole-file writers do.
// Buffered, because the writers upstream hand over whatever a network read
// produced — often 512 bytes — and every one of those became a separate trip
// through littlefs and a flash program. Gathering a full sector first turns
// eight operations into one, which is most of why a download felt slow.
#define SINK_BUF 4096
struct SinkHandle {
    lfs_file_t f;
    // The whole path, because the close stamps the time on it by name. It was
    // 64 bytes, and a longer path (a redirect's can be 127, a littlefs name
    // 255) stamped some other file, or none. Now it follows the handle in the
    // same allocation, as long as it is.
    char      *name;
    bool       ok;
    uint8_t    buf[SINK_BUF];
    uint32_t   held;
    // Room is measured, not assumed, but not on every write: see sink_room.
    uint32_t   written;        // bytes accepted so far
    uint32_t   base_used;      // blocks in use at the last real measurement
    uint32_t   base_written;   // `written` at that measurement
};

// Will `len` more bytes fit? Asked on every write of a stream, which for a
// download is every packet. It used to answer with room_for, which walks the
// whole filesystem twice (lfs_fs_size), so a 909 KB download made some 1,800
// complete traversals, each longer as the file grew: the transfer ran at a
// third of what the network delivered. Now the filesystem is measured when the
// sink opens and again every 256 KB, and in between the blocks written since
// are added to that figure. The real measurement is also taken whenever the
// estimate comes within 3 points of the stop line, so the line itself is
// decided by littlefs's own count, as before.
#define SINK_RECHECK (256u * 1024u)
static bool sink_room(SinkHandle *h, uint32_t len) {
    uint32_t blocks = g_cfg_live.block_count;
    if (!blocks) return false;
    uint32_t since = h->written + len - h->base_written;
    uint32_t est = h->base_used + (since + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE + 2;
    if (since < SINK_RECHECK && (uint64_t)est * 100u / blocks + 3 < FS_BLOCK_STOP) return true;
    lfs_ssize_t used = fs_used_blocks();
    if (used < 0) return false;
    h->base_used = (uint32_t)used;
    h->base_written = h->written;
    uint32_t need = (len + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE + 1;
    return ((uint64_t)used + need) * 100u / blocks < FS_BLOCK_STOP;
}

// Push what is buffered. Returns false once anything has failed, so a caller
// that ignores an intermediate error still finds out at close.
static bool sink_flush(SinkHandle *h) {
    if (!h->held) return h->ok;
    lfs_ssize_t n = lfs_file_write(&g_lfs, &h->f, h->buf, h->held);
    if (n != (lfs_ssize_t)h->held) h->ok = false;
    h->held = 0;
    return h->ok;
}

// See storage.h. Three things make a write from here wrong, and none of them
// shows when it goes wrong, which is why each is asked rather than assumed:
//   - An interrupt handler (a panic report is one) cannot wait for the lock.
//     DEVICE-UNCONFIRMED: IPSR is read on ARM only; the ESP32-S3 has no output
//     printed from an interrupt to begin with.
//   - Another lock held: taking the filesystem's on top of it is an order
//     nothing else has agreed to. Holding the filesystem's own is fine (it is
//     recursive), and is how `ls > f` prints: from inside storage_walk. Every
//     lock held counts once in the task's crit depth per acquisition, so equal
//     depths mean it holds nothing else. A crit_enter section counts too, and
//     the scheduler's watchdog prints inside one (task_rp2.cpp) for this.
//   - Too little stack: AS_STACK_NEED is what a littlefs write was measured to
//     need below its caller (core/autoswap.h), and a package's output arrives on
//     the package's stack.
bool storage_write_safe_here(void) {
#if defined(__arm__)
    uint32_t ipsr;
    __asm volatile ("mrs %0, ipsr" : "=r"(ipsr));
    if (ipsr & 0x1ffu) return false;
#endif
    uint32_t mine = lock_held_by_me(&g_fs_lock) ? g_fs_lock.depth : 0;
    if (task_crit_depth() != mine) return false;
    return task_stack_left() >= AS_STACK_NEED;
}

// Files being written as streams: a download, a `put`, a `>` redirect, an
// update. Whoever needs to know (Swap.Auto, shell/swappage.cpp: no page file
// while one is filling) hears of each opening, write and close through one hook.
static StorageSinkHook volatile g_sink_hook;
void storage_set_sink_hook(StorageSinkHook fn) { g_sink_hook = fn; }

static void *open_sink(const char *name, int flags) {
    if (SD_ROUTE(name)) return nullptr;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return nullptr;
    // The length is not known here, so this only refuses a filesystem that is
    // already past the line. Each sink_write checks again as it goes.
    if (!room_for(0)) return nullptr;
    size_t nlen = strlen(name);
    SinkHandle *h = (SinkHandle *)malloc(sizeof(SinkHandle) + nlen + 1);
    if (!h) return nullptr;
    h->name = (char *)(h + 1);
    memcpy(h->name, name, nlen + 1);
    h->ok = true;
    h->held = 0;
    h->written = 0;
    h->base_written = 0;
    {
        lfs_ssize_t used = fs_used_blocks();
        h->base_used = used < 0 ? g_cfg_live.block_count : (uint32_t)used;
    }
    if (lfs_file_open(&g_lfs, &h->f, name, flags) < 0) {
        free(h);
        return nullptr;
    }
    if (StorageSinkHook f = g_sink_hook) f(STORAGE_SINK_OPEN, 0, 0);   // under the filesystem lock
    return h;
}

void *storage_open_sink(const char *name) {
    return open_sink(name, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC);
}

// The same, adding to the end of what the file holds. Like the truncating one,
// nothing it writes is part of the file until the close commits it: a power
// cut before then leaves the file as it was.
void *storage_open_sink_append(const char *name) {
    return open_sink(name, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_APPEND);
}

bool storage_sink_write(void *handle, const uint8_t *data, uint32_t len) {
    if (!handle) return false;
    SinkHandle *h = (SinkHandle *)handle;
    bool ok;
    uint32_t asked = len;
    {
        LockGuard _fs(&g_fs_lock);
        if (!g_mounted) { h->ok = false; return false; }

        if (!sink_room(h, len)) { h->ok = false; return false; }
        h->written += len;
        while (len && h->ok) {
            uint32_t room = SINK_BUF - h->held;
            uint32_t n = len < room ? len : room;
            memcpy(h->buf + h->held, data, n);
            h->held += n;
            data += n;
            len -= n;
            if (h->held == SINK_BUF && !sink_flush(h)) return false;
        }
        ok = h->ok;
    }
    // Outside the filesystem lock: the hook may ask how much is free, take the
    // swap's lock, and print. Unless the CALLER still holds the filesystem lock:
    // a redirect spilling from inside storage_walk (`ls > f`). The swap's lock is
    // taken before the filesystem's elsewhere (a page-in reads its file holding
    // it), so the hook is told of the write with a length of 0, which it takes
    // as nothing new to say: the other order would be a deadlock.
    if (StorageSinkHook f = g_sink_hook)
        if (ok) f(STORAGE_SINK_WRITE, h->written, lock_held_by_me(&g_fs_lock) ? 0 : asked);
    return ok;
}

bool storage_close_sink(void *handle) {
    if (!handle) return false;
    SinkHandle *h = (SinkHandle *)handle;
    bool ok;
    {
        LockGuard _fs(&g_fs_lock);
        // Whatever is still buffered has to go out before the close, or the
        // tail of every file would be silently missing.
        if (g_mounted) sink_flush(h);
        // The close is where littlefs actually commits, so its result matters
        // as much as any write's — a download that filled the disk fails here.
        ok = g_mounted && lfs_file_close(&g_lfs, &h->f) >= 0 && h->ok;
        // Inside the lock: stamping the time is a metadata commit like any other.
        if (ok) { touch(h->name); bump(); }
        if (StorageSinkHook f = g_sink_hook) f(STORAGE_SINK_CLOSE, 0, 0);
    }
    free(h);
    return ok;
}

void storage_close_source(void *handle) {
    if (!handle) return;
    FileHandle *h = (FileHandle *)handle;
    // A card handle holds no open file and nothing to close — the read path is
    // stateless, which is what makes a card pulled out mid-read cost an error
    // rather than a dangling handle.
    if (!h->is_sd) {
        LockGuard _fs(&g_fs_lock);
        if (g_mounted) lfs_file_close(&g_lfs, &h->f);
    }
    free(h);
}

void storage_list(void) {
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) { printf("  (no filesystem)\n"); return; }
    lfs_dir_t dir;
    if (lfs_dir_open(&g_lfs, &dir, "/") < 0) { printf("  (cannot open /)\n"); return; }
    struct lfs_info info;
    int n = 0;
    while (lfs_dir_read(&g_lfs, &dir, &info) > 0) {
        if (info.type == LFS_TYPE_REG) {
            printf("  %-20s %6lu B\n", info.name, (unsigned long)info.size);
            n++;
        }
    }
    lfs_dir_close(&g_lfs, &dir);
    if (!n) printf("  (empty -- use `put <name> <len>` to upload an app)\n");
}

bool storage_mkdir(const char *path) {
    if (SD_ROUTE(path)) return false;
    LockGuard _fs(&g_fs_lock);
    // A directory is metadata, so it costs a block like anything else.
    if (!g_mounted || !room_for(0) || lfs_mkdir(&g_lfs, path) < 0) return false;
    touch(path);
    bump();
    return true;
}

// An empty path is the root to littlefs. Nothing that means to remove or move
// something names it that way; a caller that got "" from a failed path_resolve
// does. Refused here as the last line behind the shell's own checks.
static bool empty_path(const char *p) { return !p || !p[0]; }

bool storage_remove(const char *path) {
    if (empty_path(path)) return false;
    if (SD_ROUTE(path)) return false;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted || lfs_remove(&g_lfs, path) < 0) return false;
    bump();
    return true;
}

bool storage_rename(const char *from, const char *to) {
    if (empty_path(from) || empty_path(to)) return false;
    if (SD_ROUTE(from) || SD_ROUTE(to)) return false;
    LockGuard _fs(&g_fs_lock);
    // No touch(): littlefs carries the attributes across, and mv changes a name
    // rather than content — refreshing the timestamp would misreport it.
    if (!g_mounted || lfs_rename(&g_lfs, from, to) < 0) return false;
    bump();
    return true;
}

bool storage_truncate(const char *path, uint32_t size) {
    if (SD_ROUTE(path)) return false;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    lfs_file_t f;
    if (lfs_file_open(&g_lfs, &f, path, LFS_O_WRONLY) < 0) return false;
    bool ok = lfs_file_truncate(&g_lfs, &f, size) >= 0;
    // The close commits, so its result matters as much as the truncate's.
    if (lfs_file_close(&g_lfs, &f) < 0) ok = false;
    if (ok) { touch(path); bump(); }
    return ok;
}

struct RwFile { lfs_file_t f; uint32_t size; };

void *storage_open_rw(const char *path, uint32_t *size) {
    if (!path || SD_ROUTE(path)) return nullptr;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return nullptr;
    RwFile *h = (RwFile *)malloc(sizeof(RwFile));
    if (!h) return nullptr;
    if (lfs_file_open(&g_lfs, &h->f, path, LFS_O_RDWR) < 0) { free(h); return nullptr; }
    lfs_soff_t sz = lfs_file_size(&g_lfs, &h->f);
    if (sz <= 0) { lfs_file_close(&g_lfs, &h->f); free(h); return nullptr; }
    h->size = (uint32_t)sz;
    if (size) *size = h->size;
    return h;
}

static bool rw_at(RwFile *h, uint32_t off, void *rbuf, const void *wbuf, uint32_t n) {
    if (!h || off > h->size || n > h->size - off) return false;
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    if (lfs_file_seek(&g_lfs, &h->f, (lfs_soff_t)off, LFS_SEEK_SET) < 0) return false;
    lfs_ssize_t r = rbuf ? lfs_file_read(&g_lfs, &h->f, rbuf, n)
                         : lfs_file_write(&g_lfs, &h->f, wbuf, n);
    return r == (lfs_ssize_t)n;
}

bool storage_rw_read(void *h, uint32_t off, void *buf, uint32_t n) {
    return rw_at((RwFile *)h, off, buf, nullptr, n);
}

bool storage_rw_write(void *h, uint32_t off, const void *buf, uint32_t n) {
    return rw_at((RwFile *)h, off, nullptr, buf, n);
}

bool storage_rw_sync(void *h) {
    if (!h) return false;
    LockGuard _fs(&g_fs_lock);
    return g_mounted && lfs_file_sync(&g_lfs, &((RwFile *)h)->f) >= 0;
}

void storage_close_rw(void *h) {
    if (!h) return;
    {
        LockGuard _fs(&g_fs_lock);
        if (g_mounted) lfs_file_close(&g_lfs, &((RwFile *)h)->f);
    }
    free(h);
}

bool storage_stat(const char *path, bool *is_dir, uint32_t *size) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (sd_owns_path(path)) return sd_stat(path, is_dir, size);
#endif
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    struct lfs_info info;
    // The root always exists but does not stat on littlefs; report it directly.
    if (path[0] == '/' && path[1] == 0) { if (is_dir) *is_dir = true; if (size) *size = 0; return true; }
    if (lfs_stat(&g_lfs, path, &info) < 0) return false;
    if (is_dir) *is_dir = (info.type == LFS_TYPE_DIR);
    if (size)   *size = info.size;
    return true;
}

bool storage_copy(const char *from, const char *to) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    // OFF the card into flash is the whole point of having one, and it is the
    // only direction a read-only mount allows. Card to card, or flash to card,
    // is refused rather than half-done.
    if (sd_owns_path(from) && !sd_owns_path(to)) return sd_copy_out(from, to);
    if (sd_owns_path(from) || sd_owns_path(to))  return false;
#endif
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    lfs_file_t in, out;
    if (lfs_file_open(&g_lfs, &in, from, LFS_O_RDONLY) < 0) return false;
    if (lfs_file_open(&g_lfs, &out, to, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC) < 0) {
        lfs_file_close(&g_lfs, &in);
        return false;
    }
    uint8_t chunk[256];
    bool ok = true;
    for (uint32_t i = 1;; i++) {
        lfs_ssize_t n = lfs_file_read(&g_lfs, &in, chunk, sizeof(chunk));
        if (n < 0) { ok = false; break; }
        if (n == 0) break;
        if (lfs_file_write(&g_lfs, &out, chunk, n) != n) { ok = false; break; }
        // Let the rest of this core run every 4 KB. A 200 KB copy on a fullish
        // filesystem held its core for 5.5 s without a yield: everything else on
        // that core (another tab's screen, an SSH login's keys) stood still, and
        // the watchdog asked the copy's task to stop. The lock stays held, so
        // nothing else reaches the filesystem part-way through.
        if ((i & 15) == 0) task_yield();
    }
    lfs_file_close(&g_lfs, &in);
    // The close commits the copy; its result is the copy's (see storage_write_file).
    if (lfs_file_close(&g_lfs, &out) < 0) ok = false;
    // The copy is a new file, so it gets NOW rather than the source's time —
    // matching cp without -p, which is what people expect from a bare copy.
    if (ok) { touch(to); bump(); }
    return ok;
}

bool storage_walk(const char *path, StorageWalkFn cb, void *ctx) {
#if defined(RPC_HAS_SD) && RPC_HAS_SD
    if (sd_owns_path(path)) return sd_walk(path, cb, ctx);
#endif
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return false;
    lfs_dir_t dir;
    if (lfs_dir_open(&g_lfs, &dir, path) < 0) return false;
    struct lfs_info info;
    while (lfs_dir_read(&g_lfs, &dir, &info) > 0) {
        if (info.name[0] == '.' && (info.name[1] == 0 ||
            (info.name[1] == '.' && info.name[2] == 0))) continue;   // skip . and ..
        cb(ctx, info.name, info.type == LFS_TYPE_DIR, info.size);
    }
    lfs_dir_close(&g_lfs, &dir);
    return true;
}

// Erase and remake the filesystem, then mount it.
//
// The recovery path: used when mounting fails, and when the boot counter says
// the device has failed to reach a shell three times running. Losing the files
// is bad; needing another computer and a nuke image to make the board boot at
// all is worse, and that is what this exists to prevent.
bool storage_format_and_mount(void) {
    LockGuard _fs(&g_fs_lock);
    if (g_mounted) { lfs_unmount(&g_lfs); g_mounted = false; }
    if (lfs_format(&g_lfs, &g_cfg_live) < 0) return false;
    if (lfs_mount(&g_lfs, &g_cfg_live) < 0)  return false;
    g_mounted = true;
    bump();
    return true;
}

uint32_t storage_total_bytes(void) { return FS_SIZE; }

// Where the firmware actually ends, so the boot check can compare it against the
// reserve. Provided by the linker.
#if defined(ESP_PLATFORM)
uint32_t storage_firmware_bytes(void) { return rpc_firmware_bytes(); }
#else
extern "C" char __flash_binary_end;

uint32_t storage_firmware_bytes(void) {
    return (uint32_t)((uintptr_t)&__flash_binary_end - XIP_BASE);
}
#endif
// The most an image may be: a partition on RP2350 (also before the board is on
// partitions, so the next update can move it there), the slot elsewhere.
#if defined(ESP_PLATFORM)
extern "C" uint32_t rpc_fw_slot_bytes(void);   // os/esp32/update_esp32.cpp: an app partition
#endif
uint32_t storage_fw_slot_bytes(void) {
#if RPC_AB
    return storage_ab_part_bytes();
#elif defined(ESP_PLATFORM)
    return rpc_fw_slot_bytes();
#else
    return RPC_FW_SLOT;
#endif
}

// Where an update is assembled: the partition that is NOT running, on a board
// with partitions; the old staging slot otherwise.
uint32_t storage_stage_offset(void) {
#if RPC_AB
    if (g_ab_part >= 0) return storage_ab_part_offset(1 - g_ab_part);
#endif
    return RPC_STAGE_OFF;
}

// Copy a file into the staging slot.
//
// Done here rather than in the update command because it needs the filesystem
// and the flash geometry in the same place. It is entirely safe: the staging
// slot holds nothing the device needs, so a failure or an interruption costs
// the copy and nothing else.
uint32_t storage_stage_file(const char *path, StorageProgressFn cb, void *ctx) {
    return storage_stage_file_ex(path, nullptr, 0, cb, ctx);
}

// The first sector of a partition, written last of an update, and inside it the
// page that holds a block's start marker last of all. The chip programs a page at
// a time, and the boot ROM starts a partition from the block in its first 4 KB (at
// offset 312 in this firmware, the second page): programmed in order, a cut after
// that page and before the rest of the sector left a partition the ROM would start
// with most of its first sector blank. Now the block appears only once every other
// byte is there. powercut_test tears the program at each page.
// DEVICE-UNCONFIRMED: what the boot ROM makes of a half-programmed page is the
// datasheet's account (RP2350 5.9.5), not something seen on a board.
static bool put_first_sector(uint32_t stage, const uint8_t *buf) {
    EraseArgs ea{stage, FLASH_SECTOR_SIZE};
    bool ok = guarded_erase(&ea) == 0;
    for (int marked = 0; marked < 2 && ok; marked++) {
        for (uint32_t p = 0; p < FLASH_SECTOR_SIZE && ok; p += FLASH_PAGE_SIZE) {
            bool has = false;
            for (uint32_t i = p; i < p + FLASH_PAGE_SIZE; i += 4)
                if (buf[i] == 0xd3 && buf[i + 1] == 0xde && buf[i + 2] == 0xff && buf[i + 3] == 0xff)
                    has = true;
            if (has != (marked == 1)) continue;
            ProgArgs pa{stage + p, buf + p, FLASH_PAGE_SIZE};
            ok = guarded_prog(&pa) == 0;
        }
    }
    return ok;
}

// `prefix` (a whole number of sectors) goes first and the file after it. On a
// board with partitions the target is the partition being replaced, and its
// first sector is ERASED before anything else and WRITTEN LAST: until the very
// end it holds no IMAGE_DEF, so a write cut short leaves a partition the boot
// ROM will not boot, never half an image it would.
uint32_t storage_stage_file_ex(const char *path, const uint8_t *prefix, uint32_t prefix_len,
                               StorageProgressFn cb, void *ctx) {
    if (RPC_NO_STAGE) return 0;                // the "staging area" is running firmware
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return 0;
    if (prefix_len % FLASH_SECTOR_SIZE) return 0;
    uint32_t stage = storage_stage_offset();

    struct lfs_info info;
    if (lfs_stat(&g_lfs, path, &info) < 0 || info.type != LFS_TYPE_REG) return 0;
    uint32_t size = info.size;
    uint32_t total = prefix_len + size;
    // What is staged must fit the area it is staged INTO: a partition, or the old
    // staging slot (a board being moved onto partitions stages the table and the
    // image together there, and the next thing after it is the package slot).
    uint32_t room = g_ab_part >= 0 ? storage_ab_part_bytes() : (uint32_t)RPC_FW_SLOT;
    if (size == 0 || size > storage_fw_slot_bytes() || total > room) return 0;

    lfs_file_t f;
    if (lfs_file_open(&g_lfs, &f, path, LFS_O_RDONLY) < 0) return 0;

    // One sector at a time: read it with XIP working, then erase and program
    // that sector. The buffer is the only RAM this needs, which is what makes a
    // 694 KB image possible on a device with 370 KB of heap.
    uint8_t *buf = (uint8_t *)malloc(FLASH_SECTOR_SIZE);
    if (!buf) { lfs_file_close(&g_lfs, &f); return 0; }

    bool last_first = g_ab_part >= 0 && !prefix_len;
    bool ok = true;
    if (last_first) {
        EraseArgs ea{stage, FLASH_SECTOR_SIZE};
        ok = guarded_erase(&ea) == 0;
    }
    // Sector `s` of the staged data: the prefix, then the file.
    auto fill = [&](uint32_t s) -> bool {
        uint32_t at = s * FLASH_SECTOR_SIZE;
        memset(buf, 0xff, FLASH_SECTOR_SIZE);          // erased state for the tail
        if (at < prefix_len) { memcpy(buf, prefix + at, FLASH_SECTOR_SIZE); return true; }
        uint32_t foff = at - prefix_len;
        uint32_t want = size - foff > FLASH_SECTOR_SIZE ? FLASH_SECTOR_SIZE : size - foff;
        if (lfs_file_seek(&g_lfs, &f, (lfs_soff_t)foff, LFS_SEEK_SET) < 0) return false;
        return lfs_file_read(&g_lfs, &f, buf, want) == (lfs_ssize_t)want;
    };
    auto put = [&](uint32_t s) -> bool {
        EraseArgs ea{stage + s * FLASH_SECTOR_SIZE, FLASH_SECTOR_SIZE};
        if (guarded_erase(&ea) != 0) return false;
        ProgArgs pa{stage + s * FLASH_SECTOR_SIZE, buf, FLASH_SECTOR_SIZE};
        return guarded_prog(&pa) == 0;
    };
    uint32_t sectors = (total + FLASH_SECTOR_SIZE - 1) / FLASH_SECTOR_SIZE;
    uint32_t done = 0;
    for (uint32_t s = last_first ? 1 : 0; s < sectors && ok; s++) {
        ok = fill(s) && put(s);
        done = (s + 1) * FLASH_SECTOR_SIZE;
        if (done > total) done = total;
        // Every sector, not every so often: this is what feeds the watchdog
        // through a copy that takes longer than its timeout.
        if (cb) cb(ctx, done, total);
    }
    // The first sector, last (put_first_sector).
    if (ok && last_first) {
        ok = fill(0) && put_first_sector(stage, buf);
    }

    free(buf);
    lfs_file_close(&g_lfs, &f);
    return ok ? total : 0;
}

// --- an update streamed straight into the idle partition ------------------------
//
// The file route above needs the whole image in the filesystem first, and a
// Pico 2 W carrying its usual packages does not have a megabyte to spare: an
// update over the air was refused at the door. On a board with partitions the
// download has somewhere else to go, the partition that is not running, so it
// goes there as it arrives. The same order as the file route: sector 0 erased
// first and kept in RAM, every other sector written as it fills, and sector 0
// written last of all (put_first_sector), only once the caller has checked the
// whole image. Until then the partition has no block the boot ROM would start.
struct StageStream {
    uint32_t stage;         // flash offset of the partition being written
    uint32_t room;          // its size
    uint32_t at;            // bytes received
    uint32_t fill;          // bytes in `buf`
    bool ok;
    uint8_t *buf;           // the sector being filled
    uint8_t *first;         // sector 0, held back
};

StageStream *storage_stage_stream_open(void) {
#if RPC_AB
    if (RPC_NO_STAGE || g_ab_part < 0) return nullptr;
    StageStream *s = (StageStream *)calloc(1, sizeof(StageStream));
    if (!s) return nullptr;
    s->buf = (uint8_t *)malloc(FLASH_SECTOR_SIZE);
    s->first = (uint8_t *)malloc(FLASH_SECTOR_SIZE);
    s->stage = storage_stage_offset();
    s->room = storage_ab_part_bytes();
    if (s->room > storage_fw_slot_bytes()) s->room = storage_fw_slot_bytes();
    EraseArgs ea{s->stage, FLASH_SECTOR_SIZE};
    s->ok = s->buf && s->first && guarded_erase(&ea) == 0;
    if (!s->ok) { storage_stage_stream_close(s); return nullptr; }
    memset(s->first, 0xff, FLASH_SECTOR_SIZE);
    return s;
#else
    return nullptr;
#endif
}

// The sector in `buf`, padded with the erased state, to where it belongs.
static bool stream_put(StageStream *s) {
    uint32_t sector = (s->at - 1) / FLASH_SECTOR_SIZE;
    memset(s->buf + s->fill, 0xff, FLASH_SECTOR_SIZE - s->fill);
    s->fill = 0;
    if (sector == 0) { memcpy(s->first, s->buf, FLASH_SECTOR_SIZE); return true; }
    uint32_t off = s->stage + sector * FLASH_SECTOR_SIZE;
    EraseArgs ea{off, FLASH_SECTOR_SIZE};
    if (guarded_erase(&ea) != 0) return false;
    ProgArgs pa{off, s->buf, FLASH_SECTOR_SIZE};
    return guarded_prog(&pa) == 0;
}

bool storage_stage_stream_write(StageStream *s, const uint8_t *d, uint32_t n) {
    if (!s || !s->ok) return false;
    if (n > s->room - s->at) { s->ok = false; return false; }
    while (n && s->ok) {
        uint32_t take = FLASH_SECTOR_SIZE - s->fill;
        if (take > n) take = n;
        memcpy(s->buf + s->fill, d, take);
        s->fill += take; s->at += take; d += take; n -= take;
        if (s->fill == FLASH_SECTOR_SIZE) s->ok = stream_put(s);
    }
    return s->ok;
}

// Flush the last part-filled sector. Returns the bytes received, or 0. Sector 0
// is still not written: `digest` gets the SHA-256 of the image as it now stands
// in flash (sector 0 from RAM), so the caller can hold it against the release's.
uint32_t storage_stage_stream_end(StageStream *s, uint8_t digest[32]) {
    if (!s || !s->ok || !s->at) return 0;
    if (s->fill) s->ok = stream_put(s);
    if (!s->ok) return 0;
    Sha256Ctx c; sha256_init(&c);
    uint32_t head = s->at < FLASH_SECTOR_SIZE ? s->at : FLASH_SECTOR_SIZE;
    sha256_update(&c, s->first, head);
    if (s->at > FLASH_SECTOR_SIZE)
        sha256_update(&c, (const uint8_t *)storage_flash_ptr(s->stage + FLASH_SECTOR_SIZE),
                      s->at - FLASH_SECTOR_SIZE);
    sha256_final(&c, digest);
    return s->at;
}

// Write sector 0: from here the partition is an image the boot ROM can start.
bool storage_stage_stream_commit(StageStream *s) {
    if (!s || !s->ok || !s->at || s->fill) return false;
    s->ok = put_first_sector(s->stage, s->first);
    return s->ok;
}

void storage_stage_stream_close(StageStream *s) {
    if (!s) return;
    free(s->buf);
    free(s->first);
    free(s);
}

uint32_t storage_reserve_bytes(void) { return RPC_FW_RESERVE; }

// Make the partition that is not running unbootable: its first sector erased.
bool storage_ab_invalidate_idle(void) {
    if (g_ab_part < 0) return false;
    EraseArgs ea{storage_ab_part_offset(1 - g_ab_part), FLASH_SECTOR_SIZE};
    return guarded_erase(&ea) == 0;
}

// One sector, erased and programmed whole. A cut in it leaves the idle
// partition as unstartable as the boot ROM left it, and the running one as it
// was: nothing the board starts from is touched.
bool storage_ab_restore_idle_first(const uint8_t *sector) {
    if (g_ab_part < 0 || !sector) return false;
    uint32_t off = storage_ab_part_offset(1 - g_ab_part);
    EraseArgs ea{off, FLASH_SECTOR_SIZE};
    if (guarded_erase(&ea) != 0) return false;
    ProgArgs pa{off, sector, FLASH_SECTOR_SIZE};
    return guarded_prog(&pa) == 0;
}

// --- the USB transfer area --------------------------------------------------
//
// The staging slot, borrowed. It sits between the firmware and the filesystem
// and is untouched except during an update, so a transfer area can live there
// without moving littlefs — which matters more than it sounds, because moving
// where the filesystem starts means every device loses its files once.
//
// The cost is that the two cannot both exist: staging an update writes a
// firmware image over whatever the host left here. `update` clears the area
// first rather than letting the two interleave, since an image half-overwritten
// by a file drop is the one failure that does not end with a working board.
uint32_t storage_usb_offset(void) { return storage_stage_offset(); }
uint32_t storage_usb_bytes(void)  { return RPC_NO_STAGE ? 0 : storage_fw_slot_bytes(); }
bool     storage_can_stage(void)  { return !RPC_NO_STAGE; }

bool storage_usb_read(uint32_t off, void *buf, uint32_t len) {
    if (off + len > storage_usb_bytes()) return false;
    // XIP: flash is memory-mapped for reading, so this is a memcpy and costs
    // nothing worth avoiding. No lock either — nothing else writes this region
    // except the block writer below, which runs on the same task.
    memcpy(buf, (const uint8_t *)storage_flash_ptr(storage_usb_offset() + off), len);
    return true;
}

bool storage_usb_write_block(uint32_t off, const uint8_t *block4k) {
    if (off % STORAGE_USB_BLOCK || off + STORAGE_USB_BLOCK > storage_usb_bytes())
        return false;
    // Deliberately NOT under g_fs_lock. This region is not littlefs, and taking
    // that lock here is what would put the filesystem lock inside the USB
    // stack's — the inversion that livelocked the device when writes went
    // through littlefs. Nothing shares this region, so there is nothing to
    // serialise against.
    EraseArgs ea{storage_usb_offset() + off, STORAGE_USB_BLOCK};
    if (guarded_erase(&ea) != 0) return false;
    ProgArgs pa{storage_usb_offset() + off, block4k, STORAGE_USB_BLOCK};
    return guarded_prog(&pa) == 0;
}

// --- the slots packages RUN from ---------------------------------------------
//
// Three functions and a bounds check. Everything that could be got wrong about
// the format and the commit order is in loader-spike/firmware/pkgslot.cpp, which
// is pure logic over a byte array and is tested on the host against a fake chip.
// What is here is what needs the actual flash, and it is DEVICE-UNCONFIRMED:
// nothing on a host can erase a sector.
uint32_t storage_pkg_slot_count(void)  { return RPC_PKG_SLOT_COUNT; }
uint32_t storage_pkg_slot_bytes(void)  { return RPC_PKG_SLOT_BYTES; }
uint32_t storage_pkg_region_bytes(void) { return RPC_PKG_REGION; }
uint32_t storage_pkg_slot_offset(uint32_t i) { return i * (uint32_t)RPC_PKG_SLOT_BYTES; }

const void *storage_pkg_slot_map(uint32_t i) {
    if (i >= RPC_PKG_SLOT_COUNT) return nullptr;
    // Reading a slot costs nothing: it is memory-mapped, which is the whole
    // premise — the package's code is fetched from here by the CPU itself.
    return storage_flash_ptr(RPC_PKG_OFF + storage_pkg_slot_offset(i));
}

// Offsets arriving here are relative to the REGION, so a caller cannot address
// the filesystem or the firmware by getting one wrong.
static bool pkg_erase(void *, uint32_t off, uint32_t len) {
    if (!RPC_PKG_SLOT_COUNT) return false;
    if (off % FLASH_SECTOR_SIZE || len % FLASH_SECTOR_SIZE) return false;
    if ((uint64_t)off + len > RPC_PKG_REGION) return false;
    EraseArgs a{RPC_PKG_OFF + off, len};
    return guarded_erase(&a) == 0;
}

static bool pkg_program(void *, uint32_t off, const void *data, uint32_t len) {
    if (!RPC_PKG_SLOT_COUNT) return false;
    if (off % FLASH_PAGE_SIZE || len % FLASH_PAGE_SIZE) return false;
    if ((uint64_t)off + len > RPC_PKG_REGION) return false;
    // The source must be in RAM. flash_range_program runs with XIP disabled, so
    // a buffer that is itself in flash would be read while the chip cannot be
    // read — the writer's page buffer lives in its struct for exactly this
    // reason, and this is where that requirement is written down.
    ProgArgs a{RPC_PKG_OFF + off, (const uint8_t *)data, len};
    return guarded_prog(&a) == 0;
}

void storage_pkg_slot_flash(SlotFlash *out) {
    if (!out) return;
    out->ctx     = nullptr;
    out->erase   = pkg_erase;
    out->program = pkg_program;
}

uint32_t storage_free_bytes(void) {
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return 0;
    lfs_ssize_t used = fs_used_blocks();
    if (used < 0) return 0;
    // Clamped: more blocks reported in use than exist would otherwise wrap to
    // nearly 4 GB free, which every caller would believe.
    uint32_t used_bytes = (uint32_t)used * FS_BLOCK_SIZE;
    return used_bytes >= FS_SIZE ? 0u : FS_SIZE - used_bytes;
}

// The same figure for a display that asks every second or so (the tab bar,
// htop and sysmon through fw_storage_roots). lfs_fs_size walks every file's
// blocks, which is real flash reading: asked each second it showed up in the
// disk activity it sits next to. Measured again only when the filesystem has
// changed (storage_generation) or five seconds have passed; a write still in
// progress moves the generation only when it closes, which the age covers.
// Decisions about room (an update, a download) use storage_free_bytes.
uint32_t storage_free_bytes_display(void) {
    static uint32_t s_gen, s_at, s_free;
    static bool     s_have;
    uint32_t now = task_now_ms();
    {
        LockGuard _fs(&g_fs_lock);
        if (s_have && s_gen == g_generation && (uint32_t)(now - s_at) < 5000) return s_free;
    }
    uint32_t f = storage_free_bytes();
    LockGuard _fs(&g_fs_lock);
    s_gen = g_generation; s_at = now; s_free = f; s_have = true;
    return f;
}

int storage_fs_error(void) {
    LockGuard _fs(&g_fs_lock);
    if (!g_mounted) return 0;
    fs_used_blocks();
    return g_fs_size_err;
}
