// Swap.Auto's rules (core/autoswap): when the OS may write a page file by
// itself, in the order the rules are asked, and the flash wear budget.
#include "../core/autoswap.h"

#include <stdio.h>

static int checks, fails;
static void ck(bool c, const char *w) {
    checks++;
    if (!c) { printf("  FAIL: %s\n", w); fails++; }
}

static AsGate ready(void) {
    AsGate g{};
    g.enabled = true;
    g.locks_held = false;
    g.stack_left = 6000;
    g.sinks_open = 0;
    g.fs_total = 1792u * 1024u;
    g.fs_free = 500u * 1024u;
    g.bytes = 16u * 1024u;
    return g;
}

int main(void) {
    printf("autoswap_test - when paging may happen, and what it may cost the flash\n");

    AsGate g = ready();
    ck(as_may_page_out(&g) == AS_OK, "all the rules met: a page-out may happen");

    g = ready(); g.enabled = false;
    ck(as_may_page_out(&g) == AS_OFF, "Swap.Auto off: never");
    ck(as_may_discard(&g) == AS_OK, "but discarding a cache costs no flash and needs no Swap.Auto");

    g = ready(); g.locks_held = true;
    ck(as_may_page_out(&g) == AS_LOCKED, "a caller holding a lock may not start flash work");
    ck(as_may_discard(&g) == AS_LOCKED, "nor discard (another task may be inside that block's owner)");

    g = ready(); g.stack_left = AS_STACK_NEED - 1;
    ck(as_may_page_out(&g) == AS_STACK, "a package's 3 KB stack is not enough for a littlefs commit");
    g.stack_left = AS_STACK_NEED;
    ck(as_may_page_out(&g) == AS_OK, "exactly enough is enough");

    g = ready(); g.sinks_open = 1;
    ck(as_may_page_out(&g) == AS_FILLING, "never while a file is being written (a download)");

    // Room: the page file's blocks plus one for metadata, above the floor.
    g = ready();
    uint32_t floor = as_floor(g.fs_total);
    ck(floor == 56u * 1024u, "the floor on a 1792 KB filesystem is 1/32 of it, 56 KB");
    ck(as_floor(384u * 1024u) == 32u * 1024u, "and on a Pico W's 384 KB, the 32 KB minimum");
    ck(as_warn_level(384u * 1024u) == 64u * 1024u, "the warning comes at twice the floor");
    g.bytes = 16u * 1024u;
    g.fs_free = floor + 16u * 1024u + 4096u;
    ck(as_may_page_out(&g) == AS_OK, "a page file that leaves exactly the floor may be written");
    g.fs_free -= 1;
    ck(as_may_page_out(&g) == AS_NO_ROOM, "one byte less and it may not");
    g.bytes = 16u * 1024u + 1;
    g.fs_free = floor + 20u * 1024u + 4096u;
    ck(as_may_page_out(&g) == AS_OK, "a size is rounded up to whole 4 KB blocks");
    g.fs_free -= 1;
    ck(as_may_page_out(&g) == AS_NO_ROOM, "and the rounding is counted");
    g = ready(); g.fs_free = 0;
    ck(as_may_page_out(&g) == AS_NO_ROOM, "a full filesystem: no");

    // The order: what the status says is the first rule that refused.
    g = ready(); g.enabled = false; g.locks_held = true; g.sinks_open = 2; g.fs_free = 0;
    ck(as_may_page_out(&g) == AS_OFF, "off is said first");
    g.enabled = true;
    ck(as_may_page_out(&g) == AS_LOCKED, "then the lock");
    g.locks_held = false;
    ck(as_may_page_out(&g) == AS_FILLING, "then the download, before the room it is eating");

    for (int w = AS_OK; w <= AS_WEAR; w++) ck(as_why_str((AsWhy)w)[0] != '?', "every answer has words");

    // --- wear --------------------------------------------------------------------------
    // A Pico W's 384 KB filesystem with half of it free: 48 blocks.
    uint32_t r = as_rate_per_hour(48);
    ck(r == (uint32_t)(48ull * 100000u * 4096u / (87600ull * 2u)), "the rate is the formula in autoswap.h");
    ck(r > 100u * 1024u && r < 120u * 1024u, "about 110 KB an hour on a half-empty Pico W");
    // Flat out at that rate for ten years: each free block erased AS_ENDURANCE times.
    {
        unsigned long long bytes10y = (unsigned long long)r * AS_LIFE_HOURS;
        unsigned long long erases = bytes10y / 4096u * AS_ERASES_PER_BLOCK;
        ck(erases / 48u <= AS_ENDURANCE, "ten years at the cap stays within the rated endurance");
        ck(erases / 48u > AS_ENDURANCE * 99ull / 100u, "and uses nearly all of it (the cap is not needlessly low)");
    }
    ck(as_rate_per_hour(0) == 0, "no free blocks, no paging");

    AsBudget b{};
    as_budget_init(&b, 48, 1000);
    ck(b.tokens == b.cap && b.cap >= AS_BURST_MIN, "a new budget is full, and holds at least a burst");
    ck(as_budget_take(&b, 40u * 1024u, 1000), "a 40 KB page-out is paid for");
    ck(as_budget_take(&b, 24u * 1024u, 1000), "and 24 KB more");
    uint32_t left = b.tokens;
    ck(!as_budget_take(&b, left + 1, 1000), "more than is left is refused");
    ck(b.tokens == left, "and a refusal spends nothing");
    // Time refills it at the rate.
    uint32_t before = b.tokens;
    as_budget_refill(&b, 1000 + 3600000u / 2);
    ck(b.tokens >= before + b.rate / 2 - 1 && b.tokens <= b.cap, "half an hour adds half an hour's bytes");
    as_budget_refill(&b, 1000 + 10u * 3600000u);
    ck(b.tokens == b.cap, "never more than the cap");
    // Asked every millisecond, it still fills at the full rate.
    AsBudget c{};
    as_budget_init(&c, 48, 0);
    c.tokens = 0;
    for (uint32_t t = 1; t <= 60000; t++) as_budget_refill(&c, t);
    uint32_t want = (uint32_t)((unsigned long long)c.rate * 60000u / 3600000u);
    ck(c.tokens + 2 >= want, "a minute of millisecond refills gives a minute's bytes");
    // The clock wraps.
    AsBudget d{};
    as_budget_init(&d, 48, 0xFFFFF000u);
    d.tokens = 0;
    as_budget_refill(&d, 0x00010000u);
    ck(d.tokens > 0 && d.tokens < d.cap, "a refill across the millisecond clock's wrap adds the right little");
    ck(b.spent_total_kb == 64, "what was spent is counted, in KB");

    printf("autoswap_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
