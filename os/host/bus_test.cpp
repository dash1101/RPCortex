// The message bus: topics, wildcards, per-subscriber queues that drop the oldest,
// owners that take their subscriptions with them, and arguments that are refused.
#include "bus.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, fails = 0;
static void ck(bool c, const char *what) {
    checks++;
    if (!c) { printf("    FAIL %s\n", what); fails++; }
}

static int A, B;                     // two owners: only their addresses matter
static const void *oa = &A, *ob = &B;

int main(void) {
    printf("  bus\n");

    // --- names ------------------------------------------------------------------
    ck(bus_topic_valid("gps/fix") && bus_topic_valid("a") && bus_topic_valid("bt.state-2/x_y"), "good topics");
    const char *bad[] = {"", "/a", "a/", "a//b", "A/b", "a b", "a/*", "gps/fix\n",
                         "abcdefghijklmnopqrstuvwxy"};          // 25 characters
    for (const char *b : bad) ck(!bus_topic_valid(b), "a bad topic is refused");
    ck(!bus_topic_valid(nullptr), "a null topic is refused");
    ck(bus_pattern_valid("gps/*") && bus_pattern_valid("gps/fix") && !bus_pattern_valid("*") &&
       !bus_pattern_valid("/*") && !bus_pattern_valid("a/*/b") && !bus_pattern_valid("gps/**"),
       "a pattern is a topic, or one ending in /*");
    ck(bus_match("gps/fix", "gps/fix") && !bus_match("gps/fix", "gps/fixes") && !bus_match("gps/fix", "gps"),
       "an exact pattern matches only itself");
    ck(bus_match("gps/*", "gps/fix") && bus_match("gps/*", "gps/a/b") && !bus_match("gps/*", "gps") &&
       !bus_match("gps/*", "gpsx/fix") && !bus_match("gps/*", "gps/"), "gps/* is everything under gps/");

    // --- publish and receive ----------------------------------------------------
    {
        bus_reset();
        int s = bus_sub(oa, "gps/fix");
        ck(s >= 0, "subscribed");
        char t[BUS_TOPIC_MAX + 1]; uint8_t buf[BUS_MSG_MAX];
        ck(bus_poll(oa, s, t, buf, sizeof(buf)) == BUS_E_NONE, "nothing waiting yet");
        ck(bus_pub("gps/fix", "hello", 5) == 1, "a message reaches its one subscriber");
        ck(bus_pub("gps/other", "x", 1) == 0, "a message nobody wants reaches no one");
        int n = bus_poll(oa, s, t, buf, sizeof(buf));
        ck(n == 5 && !memcmp(buf, "hello", 5) && !strcmp(t, "gps/fix"), "received intact, with its topic");
        ck(bus_poll(oa, s, t, buf, sizeof(buf)) == BUS_E_NONE, "and it is gone once read");
        ck(bus_pub("gps/fix", nullptr, 0) == 1 && bus_poll(oa, s, t, buf, sizeof(buf)) == 0, "an empty message is a message");
        ck(bus_pub("gps/fix", "0123456789", 10) == 1, "published");
        char small[4];
        ck(bus_poll(oa, s, t, small, sizeof(small)) == 10 && !memcmp(small, "0123", 4),
           "a short buffer is cut, the full length reported, nothing overflowed");
    }

    // --- wildcards, several subscribers, two of the same -------------------------
    {
        bus_reset();
        int w = bus_sub(oa, "gps/*"), x = bus_sub(ob, "gps/fix"), y = bus_sub(ob, "gps/fix");
        ck(bus_pub("gps/fix", "1", 1) == 3, "every matching subscription gets a copy, a pattern held twice twice");
        char t[BUS_TOPIC_MAX + 1]; uint8_t b[BUS_MSG_MAX];
        ck(bus_poll(oa, w, t, b, sizeof(b)) == 1 && !strcmp(t, "gps/fix"), "the wildcard learns the topic");
        ck(bus_poll(ob, x, t, b, sizeof(b)) == 1 && bus_poll(ob, y, t, b, sizeof(b)) == 1, "both of B's");
        ck(bus_pub("gps/sat", "2", 1) == 1, "only the wildcard takes gps/sat");
    }

    // --- a full queue drops the oldest, and counts it ----------------------------
    {
        bus_reset();
        int s = bus_sub(oa, "n");
        for (int i = 0; i < BUS_QUEUE + 3; i++) { uint8_t v = (uint8_t)i; bus_pub("n", &v, 1); }
        uint32_t dropped = 0;
        ck(bus_pending(oa, s, &dropped) == BUS_QUEUE && dropped == 3, "full: eight waiting, three lost");
        uint8_t v = 0xff; char t[BUS_TOPIC_MAX + 1];
        ck(bus_poll(oa, s, t, &v, 1) == 1 && v == 3, "the first message read is the oldest that survived");
        BusStats st; bus_stats(&st);
        ck(st.published == (uint32_t)BUS_QUEUE + 3 && st.dropped == 3 && st.subs == 1, "the totals say the same");
    }

    // --- owners: only your own, and gone with the package -------------------------
    {
        bus_reset();
        int s = bus_sub(oa, "x");
        char t[BUS_TOPIC_MAX + 1]; uint8_t b[8];
        bus_pub("x", "1", 1);
        ck(bus_poll(ob, s, t, b, sizeof(b)) == BUS_E_NOSUB, "another package cannot read it");
        ck(bus_unsub(ob, s) == BUS_E_NOSUB && bus_pending(ob, s, nullptr) == BUS_E_NOSUB, "or end it");
        ck(bus_unsub(oa, s) == BUS_OK && bus_poll(oa, s, t, b, sizeof(b)) == BUS_E_NOSUB, "its own ends");
        int p = bus_sub(oa, "y"), q = bus_sub(oa, "z"), r = bus_sub(ob, "y");
        bus_drop_owner(oa);
        ck(bus_pending(oa, p, nullptr) == BUS_E_NOSUB && bus_pending(oa, q, nullptr) == BUS_E_NOSUB, "unloaded: all of A's gone");
        ck(bus_pending(ob, r, nullptr) == 0, "B's stays");
        BusStats st; bus_stats(&st);
        ck(st.subs == 1, "the count follows");
    }

    // --- refusals ------------------------------------------------------------------
    {
        bus_reset();
        ck(bus_sub(nullptr, "x") == BUS_E_ARG, "no owner");
        ck(bus_sub(oa, "bad topic") == BUS_E_ARG && bus_sub(oa, nullptr) == BUS_E_ARG, "a bad pattern");
        ck(bus_pub("bad topic", "x", 1) == BUS_E_ARG, "publishing on a bad topic");
        uint8_t big[BUS_MSG_MAX + 1] = {0};
        ck(bus_pub("x", big, BUS_MSG_MAX + 1) == BUS_E_ARG, "a message over 64 bytes");
        ck(bus_pub("x", big, BUS_MSG_MAX) == 0, "exactly 64 is fine");
        ck(bus_pub("x", nullptr, 3) == BUS_E_ARG, "a length with no data");
        int ids[BUS_SUBS_MAX];
        for (int i = 0; i < BUS_SUBS_MAX; i++) { ids[i] = bus_sub(oa, "x"); ck(ids[i] >= 0, "subscribed up to the limit"); }
        ck(bus_sub(oa, "x") == BUS_E_FULL, "the table is full");
        bus_unsub(oa, ids[3]);
        ck(bus_sub(oa, "x") == ids[3], "a freed slot is reused");
        ck(bus_poll(oa, -1, nullptr, nullptr, 0) == BUS_E_NOSUB && bus_poll(oa, 99, nullptr, nullptr, 0) == BUS_E_NOSUB,
           "ids out of range");
    }
    // bus_list: what `bus` shows at the shell.
    {
        bus_reset();
        int a = 1, b = 2;
        const void *oa = &a, *ob = &b;
        BusSubInfo l[BUS_SUBS_MAX];
        ck(bus_list(l, BUS_SUBS_MAX) == 0, "an empty bus lists nothing");
        int s0 = bus_sub(oa, "gps/*"), s1 = bus_sub(ob, "bt/state"), s2 = bus_sub(oa, "x");
        bus_unsub(oa, s2);
        for (int i = 0; i < BUS_QUEUE + 3; i++) bus_pub("gps/fix", "f", 1);
        bus_pub("bt/state", "on", 2);
        int n = bus_list(l, BUS_SUBS_MAX);
        ck(n == 2, "a freed subscription is not listed");
        ck(l[0].id == s0 && l[0].owner == oa && !strcmp(l[0].pattern, "gps/*") &&
           l[0].pending == BUS_QUEUE && l[0].dropped == 3, "the first: its owner, pattern, a full queue and what it lost");
        ck(l[1].id == s1 && l[1].owner == ob && !strcmp(l[1].pattern, "bt/state") &&
           l[1].pending == 1 && l[1].dropped == 0, "the second, in id order");
        ck(bus_list(l, 1) == 1 && l[0].id == s0, "no more than asked for");
    }
    bus_reset();

    printf("  %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
