// vmem: memory that lives in a swap file, read and written through a small RAM cache.
//
// Neither chip has an MMU, so there is no paging that happens by itself: a load from
// an address cannot be made to fetch from a file. What can be done is the next best
// thing, and it is what this is. A caller asks for a block of N bytes and gets a
// handle; it reads and writes the block through the handle (vm_read, vm_write), and
// only the pages in use sit in RAM. A browser's page store, an editor's text, a log
// being filtered: data that is large and touched a piece at a time.
//
// The swap file is reached through a backend (read and write at an offset), so the
// same code runs over a littlefs file on internal flash, raw sectors of a file on a
// microSD card (shell/swap.cpp), or a host file in the tests.
//
// Pages are VM_PAGE bytes. Blocks are whole runs of pages, placed first-fit. The
// cache holds VM_FRAMES pages and writes a page back only when it changed and is
// needed for another (least recently used goes first), so a block that is read and
// never written costs no flash wear.
//
// Not thread-safe on its own; shell/swap.cpp holds a lock around every call.
#ifndef RPC_VMEM_H
#define RPC_VMEM_H

#include <stdint.h>
#include <stdbool.h>

#define VM_PAGE        1024u
#define VM_FRAMES      8u          // 8 KB of RAM for the cache
#define VM_MAX_BLOCKS  32u

struct VmBackend {
    void *ctx;
    bool (*read)(void *ctx, uint32_t off, void *buf, uint32_t n);
    bool (*write)(void *ctx, uint32_t off, const void *buf, uint32_t n);
};

struct VmFrame {
    int32_t  page;          // which page of the file is here; -1 = empty
    bool     dirty;
    uint32_t used;          // when it was last touched, for least-recently-used
    uint8_t  data[VM_PAGE];
};

struct VmBlock {
    bool     used;
    int      owner;         // who allocated it, so a package's blocks go when it does
    uint32_t first;         // first page
    uint32_t pages;
    uint32_t bytes;         // what was asked for
};

struct VmStats {
    uint32_t hits, misses, writebacks;
    uint32_t pages_total, pages_used;
    uint32_t blocks;
};

struct Vm {
    VmBackend be;
    uint32_t  pages;               // pages in the swap file
    uint8_t  *map;                 // one bit per page: allocated
    VmFrame  *frames;              // VM_FRAMES of them
    VmBlock   blocks[VM_MAX_BLOCKS];
    uint32_t  tick;
    VmStats   st;
    bool      ok;
};

// Start over a swap file of `bytes` (rounded down to whole pages). `map` must hold
// pages/8 bytes (rounded up) and `frames` VM_FRAMES frames (or null: none yet);
// both belong to the caller and outlive the Vm. Nothing is read until a block is used.
bool vm_init(Vm *vm, const VmBackend *be, uint32_t bytes, uint8_t *map, VmFrame *frames);

// The cache is RAM (8 KB) that a swap with nothing in it does not need. Detach
// it while no block is in use (returns it for the caller to free; null when a
// block is in use, and then nothing changes); attach one again (emptied) before
// the next block is read or written, which until then fail.
VmFrame *vm_detach_frames(Vm *vm);
void     vm_attach_frames(Vm *vm, VmFrame *frames);

// A block of `bytes`, or a negative number: -1 no room (or no contiguous run that
// long), -2 no handle free, -3 not started.
int  vm_alloc(Vm *vm, uint32_t bytes, int owner);
bool vm_free(Vm *vm, int h);
// Every block `owner` holds (a package that ends, a task that is killed).
uint32_t vm_free_owner(Vm *vm, int owner);

// Bytes moved, or -1: a bad handle, a range past the block's end, or the backend
// failing. A range is checked before anything is touched.
int32_t vm_read(Vm *vm, int h, uint32_t off, void *buf, uint32_t n);
int32_t vm_write(Vm *vm, int h, uint32_t off, const void *buf, uint32_t n);

// Write every changed page back. False if the backend refused one.
bool vm_flush(Vm *vm);

uint32_t vm_block_size(const Vm *vm, int h);    // 0 for a bad handle
VmStats  vm_stats(const Vm *vm);

#endif  // RPC_VMEM_H
