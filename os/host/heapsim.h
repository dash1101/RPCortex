// Replaying a board's heap trace through core/rheap (tools/heaptrace.py replay
// writes the script). Shared by heapsim_test and the heapsim tool.
#ifndef RPC_HEAPSIM_H
#define RPC_HEAPSIM_H

#include "../core/rheap.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

struct SimMark {
    uint32_t dev_free, dev_largest;     // what meminfo said on the board (the "before")
    uint32_t free, largest;             // what the replay has at the same point
    uint32_t low_holes, high_holes;     // free bytes not in the middle, below and above it
    uint32_t used_blocks;
};

struct SimResult {
    uint32_t heap = 0;
    uint32_t allocs = 0, frees = 0, reallocs = 0;
    uint32_t refused = 0;               // succeeded on the board, refused here
    uint32_t refused_bytes_max = 0;
    uint32_t dev_failed = 0, dev_failed_now_ok = 0;
    uint32_t reboots = 0;
    uint32_t worst_ratio_pct = 100;     // the lowest largest/free over the marks
    std::vector<SimMark> marks;
    const char *broken = nullptr;       // an invariant that failed
};

// One line at a time, so a trace of any length replays in constant memory.
static inline SimResult heapsim_run(const char *path, uint32_t large_min, uint32_t heap_override = 0) {
    SimResult r;
    FILE *f = fopen(path, "r");
    if (!f) { r.broken = "no such trace"; return r; }
    char line[256];
    uint32_t heap = 0;
    if (fgets(line, sizeof(line), f)) sscanf(line, "heap %u", &heap);
    if (heap_override) heap = heap_override;
    r.heap = heap;
    std::vector<uint8_t> mem(heap + 16);
    RHeap h;
    rheap_init(&h, mem.data(), heap, large_min);
    std::unordered_map<uint32_t, void *> live;
    uint32_t n = 0;
    while (fgets(line, sizeof(line), f)) {
        n++;
        char op = line[0];
        if (!strncmp(line, "reboot", 6)) {
            r.reboots++;
            live.clear();
            rheap_init(&h, mem.data(), heap, large_min);
            continue;
        }
        if (op == 'a') {
            uint32_t id, size; char side = 0;
            sscanf(line + 2, "%u %u %c", &id, &size, &side);
            r.allocs++;
            // "L": the caller asked for the low side (a short-lived working buffer).
            void *p = side == 'L' ? rheap_alloc_side(&h, size, RHEAP_LOW) : rheap_alloc(&h, size);
            if (!p) { r.refused++; if (size > r.refused_bytes_max) r.refused_bytes_max = size; continue; }
            live[id] = p;
        } else if (op == 'f') {
            uint32_t id; sscanf(line + 2, "%u", &id);
            auto it = live.find(id);
            if (it == live.end()) continue;
            r.frees++;
            rheap_free(&h, it->second);
            live.erase(it);
        } else if (op == 'r') {
            uint32_t old, nid, size; sscanf(line + 2, "%u %u %u", &old, &nid, &size);
            r.reallocs++;
            void *p = nullptr;
            auto it = old ? live.find(old) : live.end();
            if (it != live.end()) {
                if (rheap_resize(&h, it->second, size)) p = it->second;
                else {
                    p = rheap_alloc(&h, size);
                    if (p) rheap_free(&h, it->second);
                    else { r.refused++; continue; }      // the old block stays, as realloc leaves it
                }
                live.erase(it);
            } else {
                p = rheap_alloc(&h, size);
                if (!p) { r.refused++; continue; }
            }
            live[nid] = p;
        } else if (op == 'x') {
            // Refused on the board (often a largest-block probe). Here it may fit;
            // a probe frees at once, so do the same.
            uint32_t size; sscanf(line + 2, "%u", &size);
            r.dev_failed++;
            void *p = rheap_alloc(&h, size);
            if (p) { r.dev_failed_now_ok++; rheap_free(&h, p); }
        } else if (op == 'm') {
            SimMark m{};
            sscanf(line + 2, "%u %u", &m.dev_free, &m.dev_largest);
            RheapStats st;
            rheap_stats(&h, &st);
            m.free = st.free;
            m.largest = st.largest;
            m.low_holes = st.low_holes;
            m.high_holes = st.high_holes;
            m.used_blocks = st.used_blocks;
            r.marks.push_back(m);
            uint32_t pct = st.free ? (uint32_t)((uint64_t)st.largest * 100 / st.free) : 100;
            if (pct < r.worst_ratio_pct) r.worst_ratio_pct = pct;
        }
        if ((n & 4095) == 0 && !r.broken) r.broken = rheap_check(&h);
    }
    if (!r.broken) r.broken = rheap_check(&h);
    fclose(f);
    return r;
}

#endif
