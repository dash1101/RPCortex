// vmem: blocks in a swap file behind an 8-page cache.
//
// The swap file here is RAM that counts every read and write, so the tests can say
// not only that the bytes come back but what it cost: a block read and never written
// is never written back, a whole-page write is not read first, and a block 8 times
// the cache still comes back intact after random writes all over it, compared
// against a shadow copy.

#include "../core/vmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ok(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

struct FakeFile {
    uint8_t *mem;
    uint32_t size;
    uint32_t reads, writes;
    bool     fail;
};

static bool fread_(void *ctx, uint32_t off, void *buf, uint32_t n) {
    FakeFile *f = (FakeFile *)ctx;
    if (f->fail || off + n > f->size) return false;
    memcpy(buf, f->mem + off, n);
    f->reads++;
    return true;
}
static bool fwrite_(void *ctx, uint32_t off, const void *buf, uint32_t n) {
    FakeFile *f = (FakeFile *)ctx;
    if (f->fail || off + n > f->size) return false;
    memcpy(f->mem + off, buf, n);
    f->writes++;
    return true;
}

static Vm       g_vm;
static VmFrame  g_frames[VM_FRAMES];
static uint8_t  g_map[1024];
static FakeFile g_file;

static void start(uint32_t bytes) {
    free(g_file.mem);
    g_file = FakeFile{(uint8_t *)calloc(1, bytes), bytes, 0, 0, false};
    VmBackend be{&g_file, fread_, fwrite_};
    vm_init(&g_vm, &be, bytes, g_map, g_frames);
}

int main(void) {
    // --- blocks ------------------------------------------------------------------
    start(64 * 1024);
    ok(vm_stats(&g_vm).pages_total == 64, "64 KB is 64 pages");
    int a = vm_alloc(&g_vm, 3000, 1);          // 3 pages
    int b = vm_alloc(&g_vm, 1024, 1);          // 1 page
    int c = vm_alloc(&g_vm, 10, 2);
    ok(a >= 0 && b >= 0 && c >= 0, "three blocks");
    ok(vm_block_size(&g_vm, a) == 3000, "a block is the size asked for");
    ok(vm_stats(&g_vm).pages_used == 5, "pages are whole: 3 + 1 + 1");
    ok(vm_alloc(&g_vm, 60 * 1024, 3) < 0, "no run of 60 free pages left");
    vm_free(&g_vm, b);
    int d = vm_alloc(&g_vm, 900, 3);
    ok(d >= 0 && g_vm.blocks[d].first == 3, "first fit reuses the freed page");
    ok(vm_free_owner(&g_vm, 1) == 1 && vm_stats(&g_vm).blocks == 2, "an owner's blocks go together");
    ok(!vm_free(&g_vm, a) && vm_block_size(&g_vm, a) == 0, "a freed handle is no longer valid");

    // --- bounds: refused before anything moves ---------------------------------------
    uint8_t buf[4096];
    uint32_t w0 = g_file.writes, r0 = g_file.reads;
    ok(vm_write(&g_vm, c, 5, buf, 6) == -1, "a write past the end of the block is refused");
    ok(vm_read(&g_vm, c, 11, buf, 0) == -1, "an offset past the end is refused");
    ok(vm_read(&g_vm, 99, 0, buf, 1) == -1 && vm_read(&g_vm, -1, 0, buf, 1) == -1, "bad handles");
    ok(g_file.writes == w0 && g_file.reads == r0, "and nothing was read or written for them");

    // --- data across pages, many times larger than the cache --------------------------
    start(256 * 1024);
    const uint32_t N = 64 * 1024;                // 64 pages against an 8-page cache
    int h = vm_alloc(&g_vm, N, 7);
    uint8_t *shadow = (uint8_t *)calloc(1, N);
    srand(12345);
    for (int i = 0; i < 2000; i++) {
        uint32_t off = (uint32_t)rand() % N;
        uint32_t n = 1 + (uint32_t)rand() % 3000;
        if (n > N - off) n = N - off;
        for (uint32_t k = 0; k < n; k++) buf[k % sizeof(buf)] = (uint8_t)rand();
        if (n > sizeof(buf)) n = sizeof(buf);
        vm_write(&g_vm, h, off, buf, n);
        memcpy(shadow + off, buf, n);
    }
    bool same = true;
    for (uint32_t off = 0; off < N; off += 777) {
        uint32_t n = N - off < 777 ? N - off : 777;
        uint8_t got[777];
        if (vm_read(&g_vm, h, off, got, n) != (int32_t)n || memcmp(got, shadow + off, n)) same = false;
    }
    ok(same, "2000 random writes over 64 KB come back exactly (8-page cache)");
    VmStats s = vm_stats(&g_vm);
    ok(s.misses > 0 && s.writebacks > 0, "it really went through the file");
    ok(vm_flush(&g_vm), "flush");
    ok(memcmp(g_file.mem + g_vm.blocks[h].first * VM_PAGE, shadow, N) == 0,
       "after a flush the file itself holds every byte");
    free(shadow);

    // --- cost ------------------------------------------------------------------------
    start(64 * 1024);
    int r = vm_alloc(&g_vm, 32 * 1024, 1);
    for (uint32_t off = 0; off < 32 * 1024; off += 512) vm_read(&g_vm, r, off, buf, 512);
    vm_flush(&g_vm);
    ok(g_file.writes == 0, "a block only read is never written back (no flash wear)");
    uint32_t reads0 = g_file.reads;
    memset(buf, 0xAB, VM_PAGE);
    vm_write(&g_vm, r, 4 * VM_PAGE, buf, VM_PAGE);
    vm_write(&g_vm, r, 9 * VM_PAGE, buf, VM_PAGE);
    ok(g_file.reads == reads0, "a whole page written is not read first");
    uint8_t one = 0x5A;
    vm_write(&g_vm, r, 20 * VM_PAGE + 7, &one, 1);
    ok(g_file.reads == reads0 + 1, "a partial page is read first, once");
    vm_write(&g_vm, r, 20 * VM_PAGE + 8, &one, 1);
    ok(g_file.reads == reads0 + 1, "and the second write to it is a cache hit");

    // --- a failing file --------------------------------------------------------------
    start(64 * 1024);
    int f = vm_alloc(&g_vm, 20 * 1024, 1);
    g_file.fail = true;
    ok(vm_read(&g_vm, f, 0, buf, 100) == -1, "a backend that fails is reported, not ignored");
    g_file.fail = false;
    ok(vm_read(&g_vm, f, 0, buf, 100) == 100, "and the next attempt works");

    free(g_file.mem);
    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
