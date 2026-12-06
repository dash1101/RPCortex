// heapsim <replay.txt> [large_min ...]: replay a board's heap trace through
// core/rheap and print, mark by mark, what the board had (newlib's allocator)
// beside what this heap has at the same point. Several large_min values compare
// placements; 0 is "everything from the bottom" (no top side).
//
//   g++ -std=c++17 -O2 -I.. heapsim.cpp ../core/rheap.cpp -o heapsim
//   ../../tools/heaptrace.py replay trace.bin replay.txt && ./heapsim replay.txt 1024 2048 4096
#include "heapsim.h"

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: heapsim <replay.txt> [large_min ...]\n"); return 2; }
    std::vector<uint32_t> mins;
    for (int i = 2; i < argc; i++) {
        uint32_t v = (uint32_t)strtoul(argv[i], nullptr, 0);
        mins.push_back(v ? v : 0x7FFFFFFFu);
    }
    if (mins.empty()) mins.push_back(RHEAP_LARGE_MIN_DEFAULT);
    for (uint32_t lm : mins) {
        SimResult r = heapsim_run(argv[1], lm);
        if (r.broken) { printf("large_min %u: BROKEN: %s\n", lm, r.broken); continue; }
        printf("large_min %s: heap %u KB, %u allocs, %u frees, %u reallocs, %u refused here (largest %u B), "
               "%u refused on the board (%u fit here), worst largest/free %u%%\n",
               lm == 0x7FFFFFFFu ? "none" : std::to_string(lm).c_str(), r.heap / 1024, r.allocs, r.frees,
               r.reallocs, r.refused, r.refused_bytes_max, r.dev_failed, r.dev_failed_now_ok,
               r.worst_ratio_pct);
        for (size_t i = 0; i < r.marks.size(); i++) {
            const SimMark &m = r.marks[i];
            printf("  mark %2zu: board free %3u KB largest %3u KB (%3u%%) | here free %3u KB largest %3u KB (%3u%%)"
                   "  holes below %u B, above %u B, %u blocks\n",
                   i, m.dev_free / 1024, m.dev_largest / 1024,
                   m.dev_free ? (unsigned)((uint64_t)m.dev_largest * 100 / m.dev_free) : 0,
                   m.free / 1024, m.largest / 1024,
                   m.free ? (unsigned)((uint64_t)m.largest * 100 / m.free) : 0,
                   m.low_holes, m.high_holes, m.used_blocks);
        }
    }
    return 0;
}
