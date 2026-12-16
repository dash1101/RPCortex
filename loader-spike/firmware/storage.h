#ifndef RPC_STORAGE_H
#define RPC_STORAGE_H

#include <stdint.h>
#include "loader.h"
#include "pkgslot.h"

// littlefs v2 on the tail of the on-board flash. v2.11 — the same version and
// on-disk format MicroPython's rp2 port uses, so a v1.0 device's data is at
// least format-compatible with what v2.0 would mount.
bool     storage_init(bool format_if_needed);
// Erase and remake the filesystem, then mount it. The recovery path, used when
// mounting fails or the device has repeatedly failed to reach a shell.
bool     storage_format_and_mount(void);
bool     storage_write_file(const char *name, const uint8_t *data, uint32_t len);
// Append rather than truncate, for the shell's '>>' redirect. Creates the file
// if it does not exist.
bool     storage_append_file(const char *name, const uint8_t *data, uint32_t len);
// Read a whole file into buf. Returns bytes read, or 0 if absent/too big. Used
// for the small config files (registry, users), not for app images — those
// stream through storage_open_source so a large one never lands in RAM whole.
uint32_t storage_read_file(const char *name, uint8_t *buf, uint32_t cap);
// Read up to `cap` bytes starting at `off`. Returns how many were read, which
// is short at the end of the file and zero past it. Opens and closes per call:
// stateless, so no handle can be leaked by a caller that goes away, which is
// what a package is.
uint32_t storage_read_at(const char *name, uint32_t off, uint8_t *buf, uint32_t cap);

bool     storage_open_source(const char *name, AppSource *src, void **handle);
void     storage_close_source(void *handle);

// Streaming WRITE, the mirror of storage_open_source. A download arrives a
// segment at a time and must never be held in RAM whole, and reopening the file
// per segment would commit littlefs metadata hundreds of times for one package
// — slow, and needless flash wear. The handle keeps the file open; the
// filesystem lock is taken per write rather than held across the transfer, so a
// slow download does not block every other task for its duration.
void    *storage_open_sink(const char *name);          // truncating create
bool     storage_sink_write(void *handle, const uint8_t *data, uint32_t len);
bool     storage_close_sink(void *handle);             // false if the tail failed
void    *storage_open_sink_append(const char *name);   // the same, adding to the end
// Whether the calling code may start a littlefs write from where it is: on a
// task (not in an interrupt handler), holding no lock but perhaps the
// filesystem's own, and with the stack a write needs. For a write made on the
// way through somebody else's code, which the output layer's redirect spill is
// (core/redirect.h): ls prints from inside storage_walk, a package from its own
// stack, the scheduler's watchdog from inside a yield.
bool     storage_write_safe_here(void);
// One hook told of every sink opening and closing (under the filesystem lock)
// and every write (after it, outside the lock, with the sink's total so far and
// this write's length; 0 when the writer still holds the filesystem lock, which
// a redirect spilling from inside storage_walk does, as a sign not to take any
// lock). shell/swappage.cpp uses it; null removes it.
enum { STORAGE_SINK_OPEN = 0, STORAGE_SINK_WRITE, STORAGE_SINK_CLOSE };
typedef void (*StorageSinkHook)(int event, uint32_t written, uint32_t len);
void     storage_set_sink_hook(StorageSinkHook fn);
void     storage_list(void);

// VFS operations for the shell's filesystem commands. Paths are absolute
// (the shell resolves cwd + relatives before calling). All return false on
// failure rather than raising.
bool     storage_mkdir(const char *path);
bool     storage_remove(const char *path);              // file or empty dir
bool     storage_rename(const char *from, const char *to);
bool     storage_stat(const char *path, bool *is_dir, uint32_t *size);
bool     storage_copy(const char *from, const char *to);  // streamed, no whole-file RAM
// Walk one directory, calling cb per entry. Returns false if the dir can't open.
typedef void (*StorageWalkFn)(void *ctx, const char *name, bool is_dir, uint32_t size);
bool     storage_walk(const char *path, StorageWalkFn cb, void *ctx);
uint32_t storage_free_bytes(void);
// The same, measured at most once per filesystem change or five seconds: for
// a display that asks every second. Not for deciding whether something fits.
uint32_t storage_free_bytes_display(void);

// The error littlefs gave when asked how full the filesystem is, or 0 when it
// answered. While non-zero, storage_free_bytes() reads 0 and storage_used_percent()
// reads 0, neither of which is a measurement; a caller reporting space says so.
int storage_fs_error(void);

// How full the filesystem is, and whether something would still fit.
//
// littlefs needs free blocks to commit metadata, so the last few per cent are
// not storage — they are what keeps it a filesystem. Past the limit anything
// that creates or grows is refused; anything that FREES is always allowed,
// because a guard that stops you deleting files to recover leaves the only way
// out through a reflash.
uint32_t storage_used_percent(void);
bool     storage_would_fit(uint32_t bytes);
uint32_t storage_total_bytes(void);   // the whole filesystem partition, for df

// Shorten a file to `size` bytes. Fails if the file is absent or shorter.
//
// Needed because a drive arrives in whole 512-byte sectors while a file ends
// wherever it ends: the last sector of a dropped file is padded, and the real
// length is only known from a directory entry that may arrive after the data.
bool     storage_truncate(const char *path, uint32_t size);
// A file kept open to be read and overwritten in place, at any offset inside its
// size, which never changes: the swap file (os/shell/swap.cpp). One open for the
// whole time it is used, so a page written is not a metadata commit each time;
// littlefs still copies each block it rewrites, which is what spreads the wear.
// Internal flash only. Null when the file is missing, a directory or on the card.
void    *storage_open_rw(const char *path, uint32_t *size);
bool     storage_rw_read(void *h, uint32_t off, void *buf, uint32_t n);
bool     storage_rw_write(void *h, uint32_t off, const void *buf, uint32_t n);
bool     storage_rw_sync(void *h);
void     storage_close_rw(void *h);

// Bumped by every operation that changes the filesystem.
//
// Something presenting a cached VIEW of the filesystem — the USB drive
// synthesises one — has no other way to notice that the thing it is describing
// moved underneath it. Comparing this against the value held when the view was
// built is cheap and cannot miss a change, which polling for one can.
uint32_t storage_generation(void);

// Flash the firmware occupies, and the region reserved for it. The filesystem
// starts at the reserve, so the first must stay below the second or an update
// would overwrite the start of the filesystem.
uint32_t storage_firmware_bytes(void);
uint32_t storage_reserve_bytes(void);

// --- the USB transfer area --------------------------------------------------
//
// A real FAT12 volume in its own flash region, NOT a view synthesised over
// littlefs. That distinction is the whole point: the host owns it outright and
// may create, edit, rename and delete in it exactly as it would on a memory
// card, because nothing here has to interpret what a sector write meant. The
// device reads it with a small FAT12 reader when it wants what is there.
//
// It shares the region an update is staged into. Both are scratch space and
// neither survives the other, which is why `update` clears it deliberately
// rather than writing over a volume the host may still have mounted.
uint32_t storage_usb_offset(void);
uint32_t storage_usb_bytes(void);          // 0 on a big-slot image: no transfer area
bool     storage_can_stage(void);          // false on a big-slot image (BOOTSEL updates only)

// Raw access to that region. Reads are memory-mapped, so they cost nothing;
// writes take a whole 4 KB erase block, because that is the unit flash erases
// in and a smaller write would mean reading, erasing and rewriting anyway.
bool     storage_usb_read(uint32_t off, void *buf, uint32_t len);
bool     storage_usb_write_block(uint32_t off, const uint8_t *block4k);
#define  STORAGE_USB_BLOCK 4096

// The firmware slot, and where an update is staged before it is applied.
//
// They exist because source and destination are one flash chip: an update reads
// the new image while erasing the old, and erasing the firmware takes littlefs
// with it. Staging puts the image at a fixed offset the final copy can read
// with no filesystem involved.
// --- A/B firmware partitions (RP2350; storage.cpp) ----------------------------
// Map the flash after the running partition. Call first thing at start-up.
void storage_map_flash(void);
// Where flash offset `off` can be read (XIP_BASE + off where nothing is remapped).
const void *storage_flash_ptr(uint32_t off);
// The running partition: 0 (A), 1 (B), or -1 (no partitions: RP2040, or an
// RP2350 on the old layout).
int      storage_ab_part(void);
uint32_t storage_ab_part_offset(int part);
uint32_t storage_ab_part_bytes(void);
// Erase the first sector of the partition that is not running.
bool     storage_ab_invalidate_idle(void);
// Write `sector` (4 KB, in RAM) over the first sector of the partition that is
// not running: what the boot ROM erased after a same-build switch (core/abkeep.h).
bool     storage_ab_restore_idle_first(const uint8_t *sector);

uint32_t storage_fw_slot_bytes(void);      // the most a firmware image may be
uint32_t storage_stage_offset(void);       // flash offset of the staging slot

// Copy a file into the staging slot, 4 KB at a time. Safe and interruptible:
// nothing that runs the device is touched. Returns the bytes staged, or 0.
// Called every sector, so a caller can show progress and — importantly — keep
// the watchdog fed. Staging 700 KB is around 174 erase-and-program cycles and
// several seconds; without something yielding in there the watchdog concludes
// the device has stopped and reboots mid-copy.
typedef void (*StorageProgressFn)(void *ctx, uint32_t done, uint32_t total);
uint32_t storage_stage_file(const char *path, StorageProgressFn cb, void *ctx);
// The same with `prefix_len` bytes (whole sectors) staged before the file.
uint32_t storage_stage_file_ex(const char *path, const uint8_t *prefix, uint32_t prefix_len,
                               StorageProgressFn cb, void *ctx);

// An update written into the partition that is NOT running as it downloads, for
// a board with partitions whose filesystem has no room for the image (storage.cpp
// says why). open erases the partition's first sector (nullptr: no partitions,
// or no memory); write takes the bytes in order; end flushes and gives the
// SHA-256 of what is now in flash; commit writes the first sector, last, which
// is what makes the partition startable. Close without commit and the partition
// stays unstartable. 8 KB of RAM while open.
struct StageStream;
StageStream *storage_stage_stream_open(void);
bool         storage_stage_stream_write(StageStream *s, const uint8_t *d, uint32_t n);
uint32_t     storage_stage_stream_end(StageStream *s, uint8_t digest[32]);
bool         storage_stage_stream_commit(StageStream *s);
void         storage_stage_stream_close(StageStream *s);

// --- the slots packages RUN from ---------------------------------------------
//
// Fixed-size, erase-aligned, between the firmware reserve and the filesystem.
// A position-independent package's read-only half goes in one and is executed
// in place, so only its writable half is resident.
//
// Zero of them on RP2040: a slot holds `svc` veneers naming firmware by ABI
// index, which is only usable by a package running unprivileged, and ARMv6-M has
// no sandbox here. Those boards keep the copy-to-RAM path, so count() == 0 is a
// supported answer and every caller has to handle it.
uint32_t storage_pkg_slot_count(void);
uint32_t storage_pkg_slot_bytes(void);
uint32_t storage_pkg_region_bytes(void);      // count * bytes, for the sums
uint32_t storage_pkg_slot_offset(uint32_t i); // region-relative
// Where slot i is memory-mapped for reading — null if there is no slot i. This
// pointer is what pkgslot_open reads and what the package's code is fetched
// from; nothing is copied.
const void *storage_pkg_slot_map(uint32_t i);
// The erase and program operations pkgslot needs, bound to this region. Offsets
// passed to them are region-relative, so a wrong one cannot reach the filesystem.
void storage_pkg_slot_flash(SlotFlash *out);

// Last modification time as a Unix epoch, or 0 when it was never recorded (the
// clock had not been set when the file was written). Held as a littlefs custom
// attribute, since littlefs itself stores no timestamps.
uint32_t storage_mtime(const char *path);

#endif  // RPC_STORAGE_H
