// swapcard: a swap file on a microSD card, with the card pulled out while in use.
//
// The card here is RAM with a mount generation, like the driver's (sdcard.h): taking
// it out makes every sector fail, putting it back mounts it again under a new
// generation, and a different card is a different RAM image with the same layout.
// The file is in two pieces, so a read across the join is a read across the gap.
// The last tests put the swap cache (vmem) on top and pull the card while pages are
// waiting to be written: they must still arrive once the card is back.

#include "../core/swapcard.h"
#include "../core/vmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ok(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

#define CARD_SECTORS 256u

struct FakeCard {
    uint8_t  mem[CARD_SECTORS * 512];
    bool     in;
    uint32_t gen;
    // The swap file: two pieces, sectors 10..29 and 100..119 (20 KB).
    FatRoExtent ext[2];
    uint32_t next, size;
    uint32_t extents_calls, polls;
};
static FakeCard  cardA, cardB;
static FakeCard *slot;              // the card in the board, or null
static uint32_t  g_now;
static uint32_t  g_looks;           // times the card's file was looked for, card in or not

// One generation for every mount, whichever card: the driver's g_mount_gen.
static uint32_t g_mounts;
static void insert(FakeCard *c) { slot = c; c->in = true; c->gen = ++g_mounts; }
static void pull(void) { if (slot) slot->in = false; slot = nullptr; }

static uint32_t f_extents(const char *path, FatRoExtent *out, uint32_t max, uint32_t *size, uint32_t *gen) {
    g_looks++;
    if (!slot) return 0;
    slot->extents_calls++;
    if (strcmp(path, "/sd/swap.bin") || !slot->next) return 0;
    for (uint32_t i = 0; i < slot->next && i < max; i++) out[i] = slot->ext[i];
    *size = slot->size;
    *gen = slot->gen;
    return slot->next;
}
static bool f_read(uint32_t gen, uint32_t lba, void *buf) {
    if (!slot || gen != slot->gen || lba >= CARD_SECTORS) return false;
    memcpy(buf, slot->mem + lba * 512, 512);
    return true;
}
static bool f_write(uint32_t gen, uint32_t lba, const void *buf) {
    if (!slot || gen != slot->gen || lba >= CARD_SECTORS) return false;
    memcpy(slot->mem + lba * 512, buf, 512);
    return true;
}
static void f_poll(void) { if (slot) slot->polls++; }
static uint32_t f_now(void) { return g_now; }

static const SwapCardOps kOps = {f_extents, f_read, f_write, f_poll, f_now};
static const uint8_t kId[8] = {1, 2, 3, 4, 5, 6, 7, 8};

static void fresh(FakeCard *c) {
    memset(c, 0, sizeof(*c));
    c->ext[0] = FatRoExtent{10, 20};
    c->ext[1] = FatRoExtent{100, 20};
    c->next = 2;
    c->size = 40 * 512;
}

static void fill(uint8_t *b, uint32_t n, uint32_t seed) {
    for (uint32_t i = 0; i < n; i++) b[i] = (uint8_t)(seed * 131 + i * 7 + (i >> 8));
}

static void test_open(void) {
    printf("  opening\n");
    fresh(&cardA); insert(&cardA);
    SwapCard c; uint32_t usable = 0; const char *why = nullptr;
    ok(swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why), "opens");
    ok(usable == 40 * 512 - SWAPCARD_DATA, "the header page is not swap");
    ok(!memcmp(cardA.mem + 10 * 512, "RPCSWAP1", 8) && !memcmp(cardA.mem + 10 * 512 + 8, kId, 8),
       "the header is in the file's first sector, with the id");
    ok(!swapcard_open(&c, &kOps, "/sd/other.bin", kId, &usable, &why) && why && strstr(why, "not a file"),
       "no such file says so");
    pull();
    ok(!swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why), "no card: no swap");
    fresh(&cardB); cardB.size = 1500; insert(&cardB);
    ok(!swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why) && why && strstr(why, "small"),
       "a file smaller than a page after the header is refused");
    pull();
}

static void test_roundtrip(void) {
    printf("  reading and writing, across the gap between the pieces\n");
    fresh(&cardA); insert(&cardA);
    SwapCard c; uint32_t usable; const char *why;
    swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why);
    uint8_t w[3000], r[3000];
    fill(w, sizeof(w), 1);
    // The file's 20th sector is the last of the first piece; byte 20*512 - 1024 of
    // the swap is where the join falls.
    uint32_t off = 20 * 512 - SWAPCARD_DATA - 700;
    ok(swapcard_write(&c, off, w, sizeof(w)), "a write across the join");
    memset(r, 0, sizeof(r));
    ok(swapcard_read(&c, off, r, sizeof(r)) && !memcmp(w, r, sizeof(w)), "comes back");
    ok(!memcmp(cardA.mem + 100 * 512, w + 700, 512), "and the second piece holds the second part");
    ok(!swapcard_read(&c, usable - 10, r, 20), "past the end is refused");
    ok(!memcmp(cardA.mem + 10 * 512, "RPCSWAP1", 8), "the header is never overwritten by data");
    pull();
}

static void test_pulled_and_back(void) {
    printf("  the card pulled out, then put back\n");
    fresh(&cardA); insert(&cardA);
    SwapCard c; uint32_t usable; const char *why;
    g_now = 5000;
    swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why);
    uint8_t w[1024], r[1024];
    fill(w, sizeof(w), 2);
    ok(swapcard_write(&c, 0, w, sizeof(w)), "written while in");

    pull();
    ok(!swapcard_read(&c, 0, r, sizeof(r)), "a read with no card fails");
    ok(c.state == SWAPCARD_GONE && swapcard_event(&c) == SWAPCARD_EV_GONE, "the swap knows the card is gone");
    ok(swapcard_event(&c) == SWAPCARD_EV_NONE, "an event is given once");
    // Looked for at most once a second while it is out.
    uint32_t looks = g_looks;
    g_now += 200;
    ok(!swapcard_read(&c, 0, r, sizeof(r)), "still out");
    ok(g_looks == looks, "not looked for again within the second");

    insert(&cardA);
    g_now += 300;
    ok(!swapcard_read(&c, 0, r, sizeof(r)), "back, but the second is not up: still waiting");
    g_now += 600;
    memset(r, 0, sizeof(r));
    ok(swapcard_read(&c, 0, r, sizeof(r)) && !memcmp(r, w, sizeof(w)), "back after a second, data intact");
    ok(c.state == SWAPCARD_OK && swapcard_event(&c) == SWAPCARD_EV_BACK, "and it says so");
    ok(c.gone_count == 1 && c.back_count == 1, "counted once each");
    ok(cardA.polls > 0, "the driver was asked to look");

    // Out and back before anything noticed: the generation moved, the first
    // operation fails, finds it straight away and carries on.
    pull(); insert(&cardA);
    ok(swapcard_read(&c, 0, r, sizeof(r)) && !memcmp(r, w, sizeof(w)), "a quick swap out and back costs nothing");
    ok(swapcard_event(&c) == SWAPCARD_EV_BACK && c.gone_count == 2, "but is still noticed");
    pull();
}

static void test_other_card(void) {
    printf("  another card, or the file changed on a computer\n");
    fresh(&cardA); insert(&cardA);
    SwapCard c; uint32_t usable; const char *why;
    g_now = 10000;
    swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why);
    uint8_t r[512];
    // The same layout on another card (a copy of the file, say): the id differs.
    pull();
    fresh(&cardB); memcpy(cardB.mem + 10 * 512, "RPCSWAP1", 8); insert(&cardB);
    ok(!swapcard_read(&c, 0, r, sizeof(r)), "another card is not this swap");
    ok(c.state == SWAPCARD_LOST && swapcard_event(&c) == SWAPCARD_EV_LOST, "the swap is lost, and says so");
    uint8_t before[512]; memcpy(before, cardB.mem + 12 * 512, 512);
    uint8_t w[512]; fill(w, 512, 3);
    ok(!swapcard_write(&c, 0, w, 512), "and never writes to the other card");
    ok(!memcmp(before, cardB.mem + 12 * 512, 512), "whose sectors are untouched");
    pull();

    // The same card, the file rewritten (the header with it).
    fresh(&cardA); insert(&cardA);
    swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why);
    pull(); memset(cardA.mem + 10 * 512, 0, 512); insert(&cardA);
    g_now += 2000;
    ok(!swapcard_read(&c, 0, r, sizeof(r)) && c.state == SWAPCARD_LOST, "a rewritten file is not this swap");
    pull();

    // The same card, the file moved (copied back, now somewhere else on the card).
    fresh(&cardA); insert(&cardA);
    swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why);
    pull(); cardA.ext[1] = FatRoExtent{150, 20}; insert(&cardA);
    g_now += 2000;
    ok(!swapcard_read(&c, 0, r, sizeof(r)) && c.state == SWAPCARD_LOST, "a moved file is not this swap");
    pull();

    // A swap started again on the same card has a new id: the old one is not it.
    fresh(&cardA); insert(&cardA);
    swapcard_open(&c, &kOps, "/sd/swap.bin", kId, &usable, &why);
    SwapCard c2; const uint8_t id2[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    ok(swapcard_open(&c2, &kOps, "/sd/swap.bin", id2, &usable, &why), "a new start on the same file");
    pull(); insert(&cardA);
    g_now += 2000;
    ok(!swapcard_read(&c, 0, r, sizeof(r)) && c.state == SWAPCARD_LOST, "the old start is not taken for it");
    pull();
}

// --- the swap cache on top -------------------------------------------------------

static SwapCard g_sc;
static bool be_read(void *, uint32_t off, void *buf, uint32_t n) { return swapcard_read(&g_sc, off, buf, n); }
static bool be_write(void *, uint32_t off, const void *buf, uint32_t n) { return swapcard_write(&g_sc, off, buf, n); }

static void test_with_vmem(void) {
    printf("  the swap cache, with pages waiting when the card goes\n");
    fresh(&cardA); insert(&cardA);
    uint32_t usable; const char *why;
    g_now = 20000;
    ok(swapcard_open(&g_sc, &kOps, "/sd/swap.bin", kId, &usable, &why), "opens");
    Vm vm; VmFrame frames[VM_FRAMES];
    uint8_t map[8];
    VmBackend be{nullptr, be_read, be_write};
    ok(vm_init(&vm, &be, usable, map, frames), "the cache starts over it");
    int h = vm_alloc(&vm, 16 * 1024, 7);
    ok(h >= 0, "a 16 KB block (twice the cache)");
    static uint8_t shadow[16 * 1024];
    fill(shadow, sizeof(shadow), 4);
    ok(vm_write(&vm, h, 0, shadow, sizeof(shadow)) == (int32_t)sizeof(shadow), "written whole while the card is in");

    // Change the last 8 KB (all in the cache now, all dirty), then pull the card.
    uint8_t w[8 * 1024];
    fill(w, sizeof(w), 5);
    memcpy(shadow + 8 * 1024, w, sizeof(w));
    ok(vm_write(&vm, h, 8 * 1024, w, sizeof(w)) == (int32_t)sizeof(w), "eight pages changed in the cache");
    pull();

    uint8_t r[1024];
    ok(vm_read(&vm, h, 9 * 1024, r, sizeof(r)) == 1024 && !memcmp(r, shadow + 9 * 1024, 1024),
       "a cached page still reads with the card out");
    ok(vm_read(&vm, h, 0, r, sizeof(r)) == -1, "a page that is only on the card fails, and says so");
    ok(vm_flush(&vm) == false, "writing back fails while it is out");

    insert(&cardA);
    g_now += 1500;
    ok(vm_flush(&vm), "back: every waiting page is written");
    static uint8_t all[16 * 1024];
    memset(all, 0, sizeof(all));
    ok(vm_read(&vm, h, 0, all, sizeof(all)) == (int32_t)sizeof(all) && !memcmp(all, shadow, sizeof(all)),
       "the whole block is intact, the changes made before it went included");
    ok(swapcard_event(&g_sc) == SWAPCARD_EV_BACK, "and the swap said it came back");

    // The cache's RAM goes while nothing is in the swap, and only then.
    ok(vm_detach_frames(&vm) == nullptr && vm.frames == frames, "not while a block is in use");
    ok(vm_free(&vm, h), "the block goes");
    ok(vm_detach_frames(&vm) == frames && !vm.frames, "then the cache can be given back");
    h = vm_alloc(&vm, 2048, 7);
    ok(h >= 0, "a block can still be taken with no cache");
    ok(vm_read(&vm, h, 0, r, 16) == -1 && vm_write(&vm, h, 0, r, 16) == -1, "but not used until one is back");
    ok(vm_flush(&vm), "and there is nothing to write back");
    vm_attach_frames(&vm, frames);
    fill(w, 2048, 9);
    ok(vm_write(&vm, h, 0, w, 2048) == 2048 && vm_read(&vm, h, 0, all, 2048) == 2048 && !memcmp(all, w, 2048),
       "with a cache attached again it works, and no stale page from before is served");
    vm_free(&vm, h);
    pull();
}

int main(void) {
    printf("swapcard_test\n");
    test_open();
    test_roundtrip();
    test_pulled_and_back();
    test_other_card();
    test_with_vmem();
    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
