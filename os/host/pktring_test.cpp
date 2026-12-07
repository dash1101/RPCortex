// pktring_test — the tunnel's packet ring against a plain queue.
//
// Thousands of random puts and gets of every length from 1 byte to a full MTU:
// every packet comes back intact and in order, a packet that does not fit is
// refused rather than written over another, and an empty ring takes a full one.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <vector>
#include "../core/pktring.h"

static int g_checks, g_fails;
static void ck(bool c, const char *w) { g_checks++; if (!c) { g_fails++; printf("  FAIL: %s\n", w); } }

int main() {
    static uint8_t mem[6144 + 64];
    for (int round = 0; round < 3; round++) {
        uint32_t size = round == 0 ? 6144 : round == 1 ? 2600 : 1288;
        memset(mem, 0xAA, sizeof mem);
        PktRing r;
        pktring_init(&r, mem, size);
        std::deque<std::vector<uint8_t>> model;
        srand(7 + round);
        bool ok = true, intact = true, guard = true;
        uint32_t refused = 0, stored = 0;
        for (int i = 0; i < 200000; i++) {
            if (rand() % 3) {
                uint32_t len = rand() % 2 ? 1 + rand() % 80 : 1 + rand() % 1280;
                uint8_t *p = pktring_reserve(&r, len);
                if (!p) { refused++; continue; }
                std::vector<uint8_t> v(len);
                for (auto &b : v) b = (uint8_t)rand();
                memcpy(p, v.data(), len);
                pktring_commit(&r, len);
                model.push_back(v);
                stored++;
            } else {
                uint32_t len = 0;
                const uint8_t *p = pktring_peek(&r, &len);
                if (model.empty()) { ok = ok && !p; continue; }
                if (!p || len != model.front().size() || memcmp(p, model.front().data(), len)) intact = false;
                model.pop_front();
                pktring_pop(&r);
            }
            if (r.count != model.size() || r.used > r.size) ok = false;
            for (uint32_t k = size; k < size + 64; k++) if (mem[k] != 0xAA) guard = false;
        }
        char w[96];
        snprintf(w, sizeof w, "ring of %u: every packet back intact and in order (%u stored)", size, stored);
        ck(intact, w);
        ck(ok, "the count and the bytes in use agree with the queue");
        ck(guard, "nothing is written past the end of the ring");
        ck(refused > 0, "a full ring refuses a packet instead of overwriting");
        while (!model.empty()) { model.pop_front(); pktring_pop(&r); }
        ck(r.count == 0 && r.used == 0 && pktring_reserve(&r, 1280), "an emptied ring takes a full-size packet");
    }
    {
        // The two sides interleaved as on two cores: the writer has reserved a
        // record and is still copying when the reader takes the last one queued.
        PktRing q;
        pktring_init(&q, mem, 6144);
        uint8_t *a = pktring_reserve(&q, 1000); memset(a, 1, 1000); pktring_commit(&q, 1000);
        uint8_t *b = pktring_reserve(&q, 1200);
        uint32_t len = 0;
        const uint8_t *p = pktring_peek(&q, &len);
        ck(p && len == 1000 && p[999] == 1, "the reader sees the committed packet, not the reserved one");
        pktring_pop(&q);
        memset(b, 2, 1200);
        pktring_commit(&q, 1200);
        p = pktring_peek(&q, &len);
        ck(p && len == 1200 && p[0] == 2 && p[1199] == 2, "a record reserved before the queue emptied arrives intact");
    }
    PktRing r;
    pktring_init(&r, mem, 64);
    ck(!pktring_reserve(&r, 61) && pktring_reserve(&r, 60), "a packet larger than the ring is refused");
    printf("pktring_test: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
