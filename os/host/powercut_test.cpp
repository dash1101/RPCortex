// Power cuts, at every point a cut can land.
//
// The real storage layer (loader-spike/firmware/storage.cpp, included below) and
// the real littlefs run over a pretend flash chip, mapped where the hardware maps
// the real one (0x10000000 for the running partition, 0x1c000000 for the whole
// chip), so storage.cpp reads flash through the same pointers it uses on a board.
// Every erase and program is recorded. A scenario runs once; then, for every
// prefix of what it wrote, the chip is rebuilt as it was at that moment, as if
// the power had gone there, and mounted again the way a boot mounts it.
//
// A cut also lands INSIDE an operation: a program is torn at each 256-byte page
// it covers (the chip programs a page at a time) and half way through a page,
// and an erase half way through. Program is AND, as on NOR flash: a program
// over bytes that were not erased gives what the chip would give.
//
// What is checked at each cut:
//
//   * Files. The filesystem mounts; every file and directory is exactly as it
//     was before the operation in flight, or exactly as after it. A new file may
//     also be there and empty (littlefs commits the name when the file is
//     opened). Nothing completed before the cut is changed. Then a file can be
//     written and read back, and nothing else moves (a filesystem that mounts
//     but cannot take a write is not a working one).
//   * The registry and the accounts (core/persist.cpp, the code the boot runs):
//     they load as the old table or the new one, never lost, never a mixture,
//     with saved Wi-Fi among the keys. And a registry larger than the read
//     buffer used to be comes back whole.
//   * A firmware update's staging (storage_stage_file_ex): the files and the
//     running firmware are never touched; on an RP2350 with A/B partitions, the
//     partition being written can only be started by the boot ROM (it holds a
//     block start marker in its first sector) once all of it is there.
//     Leaving a partition (rollback) and the final copy over the firmware on
//     a board without partitions: at every cut the boot ROM would start the
//     whole old firmware, the whole new one, or nothing at all.
//   * A redirect, `cmd > f` and `cmd >> f`, whose output is many times its
//     capture buffer (core/redirect.cpp): the file holds all of it, and cut
//     anywhere it is the old file or the whole new one.
#define RPC_AB 1
#define RPC_FW_RESERVE (64u * 1024u)
#define RPC_PKG_SLOT_COUNT 0
#define PICO_FLASH_SIZE_BYTES (320u * 1024u)
#include "../../loader-spike/firmware/storage.cpp"

#include "persist.h"
#include "registry.h"
#include "users.h"
#include "out.h"
#include "redirect.h"
#include "cmdline.h"
#include "lock.h"
#include "ableave.h"
#include "fwcopy.h"

#include <sys/mman.h>
#include <unistd.h>
#include <map>
#include <set>
#include <string>
#include <vector>

static int checks, fails;
static void ck(bool c, const char *what) {
    checks++;
    if (!c) { if (fails < 40) printf("  FAIL: %s\n", what); fails++; }
}

extern "C" uint32_t rpc_now_epoch(void) { return 1765000000u; }
extern "C" char __flash_binary_end;
char __flash_binary_end;
static uint32_t g_seed = 7;
extern "C" uint32_t rpc_rand32(void) { g_seed = g_seed * 1664525u + 1013904223u; return g_seed; }

// --- the chip -----------------------------------------------------------------

#define FLASH  PICO_FLASH_SIZE_BYTES
#define WIN    ((uint8_t *)(uintptr_t)0x10000000u)
#define RAW    ((uint8_t *)(uintptr_t)0x1c000000u)
PcQmi g_pc_qmi;
static int g_memfd = -1;

// Map the chip with flash offset `base` at 0x10000000, as the boot ROM does for
// the partition it started (0 on a board without partitions).
static void map_flash(uint32_t base) {
    if (g_memfd < 0) {
        g_memfd = memfd_create("pcflash", 0);
        if (g_memfd < 0 || ftruncate(g_memfd, FLASH) != 0) { perror("memfd"); exit(2); }
        void *r = mmap(RAW, FLASH, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, g_memfd, 0);
        if (r != RAW) { perror("mmap raw"); exit(2); }
        memset(RAW, 0xff, FLASH);
    } else {
        munmap(WIN, FLASH);
    }
    void *w = mmap(WIN, FLASH - base, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_memfd, base);
    if (w != WIN) { perror("mmap window"); exit(2); }
    g_pc_qmi.atrans[0] = (((FLASH - base) / 4096u) << 16) | (base / 4096u);
    g_map_base = 0;
    g_map_bytes = FLASH;
    storage_map_flash();
}

struct Op { bool erase; uint32_t addr, len; std::vector<uint8_t> data; };
static std::vector<Op> g_ops;
static bool g_record;
static uint32_t g_wrote_lo = 0xffffffffu, g_wrote_hi;    // what a run touched

static void note_range(uint32_t a, uint32_t n) {
    if (a < g_wrote_lo) g_wrote_lo = a;
    if (a + n > g_wrote_hi) g_wrote_hi = a + n;
}

void flash_range_erase(uint32_t off, size_t n) {
    if (off % 4096 || n % 4096 || off + n > FLASH) { printf("  bad erase %u+%zu\n", off, n); abort(); }
    if (g_record) { g_ops.push_back(Op{true, off, (uint32_t)n, {}}); note_range(off, (uint32_t)n); }
    memset(RAW + off, 0xff, n);
}
void flash_range_program(uint32_t off, const uint8_t *d, size_t n) {
    if (off % 256 || n % 256 || off + n > FLASH) { printf("  bad program %u+%zu\n", off, n); abort(); }
    if (g_record) { g_ops.push_back(Op{false, off, (uint32_t)n, std::vector<uint8_t>(d, d + n)}); note_range(off, (uint32_t)n); }
    for (size_t i = 0; i < n; i++) RAW[off + i] &= d[i];
}
int flash_safe_execute(void (*fn)(void *), void *p, uint32_t) { fn(p); return PICO_OK; }

// Apply the first `bytes` of an op to an image.
static void apply(std::vector<uint8_t> &img, const Op &o, uint32_t bytes) {
    if (bytes > o.len) bytes = o.len;
    if (o.erase) memset(&img[o.addr], 0xff, bytes);
    else for (uint32_t i = 0; i < bytes; i++) img[o.addr + i] &= o.data[i];
}

// Where an op can be cut short: each page boundary inside a program and half a
// page in; half way through an erase.
static std::vector<uint32_t> tears(const Op &o) {
    std::vector<uint32_t> t;
    if (o.erase) { t.push_back(o.len / 2); return t; }
    for (uint32_t p = 0; p < o.len; p += 256) {
        if (p) t.push_back(p);
        t.push_back(p + 128);
    }
    return t;
}

static void load_image(const std::vector<uint8_t> &img) {
    memcpy(RAW, img.data(), FLASH);
}

static std::vector<uint8_t> snapshot(void) { return std::vector<uint8_t>(RAW, RAW + FLASH); }

// A boot's mount, from whatever the chip holds now.
static bool remount(void) {
    if (g_mounted) lfs_unmount(&g_lfs);
    g_mounted = false;
    return storage_init(false);
}

// A blank filesystem, the way first-run setup makes one.
static bool fresh_fs(void) {
    if (g_mounted) lfs_unmount(&g_lfs);
    g_mounted = false;
    storage_init(true);
    return storage_format_and_mount();
}

// --- the filesystem as a value ------------------------------------------------

typedef std::map<std::string, std::string> State;     // path -> content, "<dir>" for one

struct Names { std::vector<std::pair<std::string, bool>> v; };
static void walk_cb(void *ctx, const char *name, bool is_dir, uint32_t) {
    ((Names *)ctx)->v.push_back({name, is_dir});
}
static void read_tree(const std::string &dir, State &s) {
    Names n;
    if (!storage_walk(dir.c_str(), walk_cb, &n)) { s["<walk failed>"] = dir; return; }
    static uint8_t buf[64 * 1024];
    for (auto &e : n.v) {
        std::string p = (dir == "/" ? "" : dir) + "/" + e.first;
        if (e.second) { s[p] = "<dir>"; read_tree(p, s); continue; }
        bool d = false; uint32_t size = 0;
        storage_stat(p.c_str(), &d, &size);
        uint32_t got = storage_read_file(p.c_str(), buf, sizeof(buf));
        if (got != size) { s[p] = "<short read>"; continue; }
        s[p] = std::string((const char *)buf, got);
    }
}
static State read_state(void) { State s; read_tree("/", s); return s; }

static std::string describe(const State &s) {
    std::string out;
    for (auto &e : s) {
        char line[160];
        snprintf(line, sizeof(line), "%s(%zu) ", e.first.c_str(), e.second == "<dir>" ? 0 : e.second.size());
        out += line;
    }
    return out;
}

// --- a scenario ----------------------------------------------------------------

struct Step {
    std::string what;
    uint32_t begin, end;               // ops [begin, end) are this step's
    std::vector<State> allowed;        // what a cut inside it may leave
    State after;
};

struct Run {
    std::vector<uint8_t> start;        // the chip before the first step
    std::vector<Step> steps;
    State now;
};

static void run_begin(Run &r) {
    r.start = snapshot();
    r.now = read_state();
    g_ops.clear();
    g_record = true;
}

// One operation of a scenario. `created` names a file it makes new, which a
// cut may leave present and empty. `expect` is what it should change, checked
// against what it did change, so a scenario cannot quietly test nothing.
template <class F>
static void step(Run &r, const char *what, F fn, const State &expect, const char *created = nullptr) {
    Step s;
    s.what = what;
    s.begin = (uint32_t)g_ops.size();
    bool ok = fn();
    s.end = (uint32_t)g_ops.size();
    g_record = false;
    s.after = read_state();
    g_record = true;
    char m[200];
    snprintf(m, sizeof(m), "%s: the operation worked and did what it should", what);
    ck(ok && s.after == expect, m);
    if (!(s.after == expect)) printf("    got %s\n    want %s\n", describe(s.after).c_str(), describe(expect).c_str());
    s.allowed.push_back(r.now);
    s.allowed.push_back(s.after);
    if (created) { State e = r.now; e[created] = ""; s.allowed.push_back(e); }
    r.now = s.after;
    r.steps.push_back(s);
}

static void run_end(void) { g_record = false; }

static bool in_allowed(const State &got, const std::vector<State> &a) {
    for (auto &s : a) if (got == s) return true;
    return false;
}

// Rebuild the chip at every cut point of a run and ask `check` about each.
// `check` gets the step in flight (or the last finished one) and whether the
// cut landed inside it.
template <class C>
static uint32_t for_each_cut(const Run &r, C check) {
    std::vector<uint8_t> img = r.start;
    uint32_t cuts = 0;
    size_t total = g_ops.size();
    for (size_t n = 0; n <= total; n++) {
        // The step op n belongs to; with every op applied, the last one.
        int k = -1;
        for (size_t i = 0; i < r.steps.size(); i++)
            if (n >= r.steps[i].begin && n < r.steps[i].end) { k = (int)i; break; }
        int done = -1;
        for (size_t i = 0; i < r.steps.size(); i++) if (r.steps[i].end <= n) done = (int)i;
        // The whole op n missing: before it, or at its very start.
        load_image(img);
        check(k, done, n, (uint32_t)0); cuts++;
        if (n == total) break;
        for (uint32_t t : tears(g_ops[n])) {
            std::vector<uint8_t> torn = img;
            apply(torn, g_ops[n], t);
            load_image(torn);
            check(k, done, n, t); cuts++;
        }
        apply(img, g_ops[n], g_ops[n].len);
    }
    return cuts;
}

// --- 1. files --------------------------------------------------------------------

static std::string pattern(uint32_t n, uint32_t seed) {
    std::string s(n, '\0');
    for (uint32_t i = 0; i < n; i++) s[i] = (char)('a' + (i * 7 + seed * 13 + i / 97) % 26);
    return s;
}

static bool write_file(const char *p, const std::string &c) {
    return storage_write_file(p, (const uint8_t *)c.data(), (uint32_t)c.size());
}
static bool append_file(const char *p, const std::string &c) {
    return storage_append_file(p, (const uint8_t *)c.data(), (uint32_t)c.size());
}
// A stream, as a download or a `>` redirect writes one: 1 KB at a time.
static bool sink_file(const char *p, const std::string &c) {
    void *h = storage_open_sink(p);
    if (!h) return false;
    bool ok = true;
    for (size_t at = 0; at < c.size() && ok; at += 1024) {
        size_t n = c.size() - at < 1024 ? c.size() - at : 1024;
        ok = storage_sink_write(h, (const uint8_t *)c.data() + at, (uint32_t)n);
    }
    return storage_close_sink(h) && ok;
}

static void test_files(void) {
    printf("files: write, overwrite, append, copy, stream, rename, remove, mkdir\n");
    map_flash(0);
    ck(fresh_fs(), "a fresh filesystem");
    // Something that is there before anything starts, and must stay.
    ck(write_file("/keep", pattern(5000, 1)), "the file nobody touches");
    ck(storage_mkdir("/os"), "/os");

    Run r;
    run_begin(r);
    State e = r.now;
    std::string a1 = pattern(100, 2), b1 = pattern(10000, 3), a2 = pattern(3000, 4), b2 = pattern(9000, 5);
    e["/a"] = a1;   step(r, "write a small new file", [&] { return write_file("/a", a1); }, e, "/a");
    e["/b"] = b1;   step(r, "write a 10 KB new file", [&] { return write_file("/b", b1); }, e, "/b");
    e["/a"] = a2;   step(r, "overwrite the small file with 3 KB", [&] { return write_file("/a", a2); }, e);
    e["/b"] = b2;   step(r, "overwrite the 10 KB file with 9 KB", [&] { return write_file("/b", b2); }, e);
    std::string tail = pattern(500, 6);
    e["/a"] = a2 + tail; step(r, "append 500 bytes", [&] { return append_file("/a", tail); }, e);
    e["/c"] = b2;   step(r, "copy to a new file", [&] { return storage_copy("/b", "/c"); }, e, "/c");
    e["/c"] = e["/a"]; step(r, "copy over an existing file", [&] { return storage_copy("/a", "/c"); }, e);
    std::string d1 = pattern(20000, 7), d2 = pattern(15000, 8);
    e["/d"] = d1;   step(r, "stream a new 20 KB file", [&] { return sink_file("/d", d1); }, e, "/d");
    e["/d"] = d2;   step(r, "stream over it, 15 KB", [&] { return sink_file("/d", d2); }, e);
    e["/os/registry.cfg"] = "x=1\n";
    step(r, "write a file in a directory", [&] { return write_file("/os/registry.cfg", "x=1\n"); }, e, "/os/registry.cfg");
    e["/e"] = e["/c"]; e.erase("/c");
    step(r, "rename to a new name", [&] { return storage_rename("/c", "/e"); }, e);
    e["/e"] = e["/d"]; e.erase("/d");
    step(r, "rename over an existing file", [&] { return storage_rename("/d", "/e"); }, e);
    e.erase("/a");  step(r, "remove a file", [&] { return storage_remove("/a"); }, e);
    e["/dir"] = "<dir>"; step(r, "make a directory", [&] { return storage_mkdir("/dir"); }, e);
    std::string x = pattern(6000, 9);
    e["/dir/x"] = x; step(r, "write a 6 KB file in it", [&] { return write_file("/dir/x", x); }, e, "/dir/x");
    run_end();
    printf("  %zu steps, %zu erases and programs\n", r.steps.size(), g_ops.size());

    uint32_t bad_mount = 0, bad_state = 0, bad_after = 0;
    std::string after_c = pattern(700, 10);
    uint32_t cuts = for_each_cut(r, [&](int k, int done, size_t n, uint32_t torn) {
        if (!remount()) {
            if (bad_mount++ < 3) printf("    no mount after op %zu (torn at %u)\n", n, torn);
            return;
        }
        State got = read_state();
        bool ok;
        if (k >= 0) ok = in_allowed(got, r.steps[k].allowed);
        else ok = got == (done >= 0 ? r.steps[done].after : r.steps[0].allowed[0]);
        if (!ok && bad_state++ < 3)
            printf("    cut at op %zu (torn at %u) in '%s': %s\n", n, torn,
                   k >= 0 ? r.steps[k].what.c_str() : "between steps", describe(got).c_str());
        // The filesystem takes a write after the cut, and nothing else moves.
        bool w = write_file("/after", after_c);
        State again = read_state();
        bool same = again.count("/after") && again["/after"] == after_c;
        again.erase("/after");
        State before = got; before.erase("/after");
        if ((!w || !same || again != before) && bad_after++ < 3)
            printf("    after the cut at op %zu (torn at %u) a write %s\n", n, torn,
                   !w ? "failed" : !same ? "did not read back" : "changed other files");
    });
    printf("  %u cut points\n", cuts);
    ck(bad_mount == 0, "the filesystem mounts after every cut");
    ck(bad_state == 0, "every file is as it was before the operation in flight, or as after it");
    ck(bad_after == 0, "after every cut a file can be written and read back, and nothing else moves");
}

// --- 2. the registry and the accounts ---------------------------------------------

static std::string reg_text(void) {
    uint32_t n = reg_serialize(nullptr, 0);
    std::string s(n + 1, '\0');
    reg_serialize(&s[0], n + 1);
    s.resize(n);
    return s;
}
static std::string users_text(void) {
    uint32_t n = users_serialize(nullptr, 0);
    std::string s(n + 1, '\0');
    users_serialize(&s[0], n + 1);
    s.resize(n);
    return s;
}

// A boot: nothing in memory, then what persist_load_all makes of the chip.
static void boot_load(void) {
    reg_load(nullptr, 0);
    users_load(nullptr, 0);
    persist_load_all();
}

static void test_registry(void) {
    printf("registry and accounts: every save cut at every point\n");
    map_flash(0);
    ck(fresh_fs(), "a fresh filesystem");
    ck(storage_mkdir("/os"), "/os");
    reg_load(nullptr, 0);
    users_load(nullptr, 0);
    for (int i = 0; i < 18; i++) {
        char k[40], v[64];
        snprintf(k, sizeof(k), "System.Setting_%d", i);
        snprintf(v, sizeof(v), "value-%d-%s", i, pattern(20, (uint32_t)i).c_str());
        reg_set(k, v);
    }
    reg_set("WiFi.Net0_Ssid", "home-network");
    reg_set("WiFi.Net0_Pass", "sealed:0123456789abcdef0123456789abcdef0123456789abcdef");
    reg_set("WiFi.Auto", "true");
    users_add("root", "first-password", true, false);
    users_add("dash", "second-password", true, false);
    persist_save_registry();
    persist_save_users();
    std::vector<std::string> R{reg_text()}, U{users_text()};

    Run r;
    run_begin(r);
    // Each step is a save of a changed table, the way the OS makes them.
    auto save_step = [&](const char *what, void (*change)(void), bool users) {
        Step s;
        s.what = what;
        s.begin = (uint32_t)g_ops.size();
        change();
        if (users) persist_save_users(); else persist_save_registry();
        s.end = (uint32_t)g_ops.size();
        r.steps.push_back(s);
        R.push_back(reg_text());
        U.push_back(users_text());
    };
    save_step("a setting changed", [] { reg_set("System.Setting_3", "changed"); }, false);
    save_step("a Wi-Fi network added", [] {
        reg_set("WiFi.Net1_Ssid", "office");
        reg_set("WiFi.Net1_Pass", "sealed:fedcba9876543210fedcba9876543210fedcba98");
        reg_set("WiFi.Active", "office");
    }, false);
    save_step("an account added", [] { users_add("guest", "", false, true); }, true);
    save_step("a password changed", [] { users_set_password("dash", "third-password"); }, true);
    save_step("the write-behind save after a few changes", [] {
        reg_set("Tabs.Scrollback", "16");
        reg_set("System.Setting_7", "");
        reg_set("Apps.Htop_Rate", "2");
    }, false);
    run_end();
    printf("  %zu saves, %zu erases and programs\n", r.steps.size(), g_ops.size());

    uint32_t bad = 0, lost = 0, mixed_users = 0;
    uint32_t cuts = for_each_cut(r, [&](int k, int done, size_t n, uint32_t torn) {
        if (!remount()) { if (bad++ < 3) printf("    no mount at op %zu\n", n); return; }
        boot_load();
        const PersistRepair *p = persist_repair_report();
        if (p->registry_lost || p->users_lost) { if (lost++ < 3) printf("    lost at op %zu (torn at %u)\n", n, torn); }
        // State index i is "after save i-1"; R[0] is before the first save.
        int lo = k >= 0 ? k : done + 1, hi = k >= 0 ? k + 1 : done + 1;
        std::string rt = reg_text(), ut = users_text();
        bool rok = false, uok = false;
        for (int i = lo; i <= hi; i++) { if (rt == R[i]) rok = true; if (ut == U[i]) uok = true; }
        if (!rok || !uok) {
            if (bad++ < 3)
                printf("    cut at op %zu (torn at %u) in '%s': registry %s, accounts %s\n", n, torn,
                       k >= 0 ? r.steps[k].what.c_str() : "between saves", rok ? "ok" : "NEITHER old nor new",
                       uok ? "ok" : "NEITHER old nor new");
        }
        if (users_verify("dash", "second-password") == users_verify("dash", "third-password")) mixed_users++;
    });
    printf("  %u cut points\n", cuts);
    ck(bad == 0, "the registry and the accounts load as the old table or the new one at every cut");
    ck(lost == 0, "neither is ever lost");
    ck(mixed_users == 0, "the account takes exactly one of its two passwords at every cut");
}

// A registry as large as the table allows: it has to come back whole. The file
// was read into a 4 KB buffer, so anything past 4095 bytes was cut off, the last
// line read as a shorter value, and the next save wrote the cut table back.
static void test_big_registry(void) {
    printf("a full registry, saved and loaded\n");
    map_flash(0);
    ck(fresh_fs(), "a fresh filesystem");
    ck(storage_mkdir("/os"), "/os");
    reg_load(nullptr, 0);
    for (int i = 0; i < REG_MAX; i++) {
        char k[REG_KEY_MAX], v[REG_VAL_MAX];
        snprintf(k, sizeof(k), "Apps.A_Long_Setting_Name_%02d", i);
        snprintf(v, sizeof(v), "%s", pattern(REG_VAL_MAX - 1, (uint32_t)i).c_str());
        ck(reg_set(k, v), "a key fits the table");
    }
    std::string want = reg_text();
    printf("  %u keys, %zu bytes\n", (unsigned)reg_count(), want.size());
    ck(want.size() > 4096, "the table is larger than the old read buffer");
    persist_save_registry();
    ck(remount(), "mounts");
    reg_load(nullptr, 0);
    persist_load_all();
    ck(reg_text() == want, "every key and value comes back");
    // And a second boot, after the first one's shadow refresh, still has it all.
    ck(remount(), "mounts");
    reg_load(nullptr, 0);
    persist_load_all();
    ck(reg_text() == want, "and again on the next boot");
}

// --- 3. a firmware update's staging ------------------------------------------------

// A pretend image: its first sector carries a block start marker where the SDK's
// crt0 puts one (offset 312, in the second page), as the boot ROM looks for.
static std::vector<uint8_t> image(uint32_t n) {
    std::vector<uint8_t> v(n);
    for (uint32_t i = 0; i < n; i++) v[i] = (uint8_t)(i * 31 + 11 + i / 4096);
    const uint8_t start[4] = {0xd3, 0xde, 0xff, 0xff}, end[4] = {0x79, 0x35, 0x12, 0xab};
    memcpy(&v[312], start, 4);
    memcpy(&v[336], end, 4);
    return v;
}
static bool has_block_marker(const uint8_t *sector0) {
    for (uint32_t i = 0; i + 4 <= 4096; i += 4)
        if (sector0[i] == 0xd3 && sector0[i + 1] == 0xde && sector0[i + 2] == 0xff && sector0[i + 3] == 0xff)
            return true;
    return false;
}

static void test_staging(bool ab) {
    printf("staging an update %s\n", ab ? "into the idle A/B partition (RP2350)" :
                                         "into the staging slot (RP2040, and RP2350 before A/B)");
    // Start from a blank chip each time: the test before may have left a partition.
    map_flash(0);
    memset(RAW, 0xff, FLASH);
    // The running firmware: a pattern over the reserve's running part.
    uint32_t run_off = ab ? ab_part_off(RPC_FW_RESERVE, 0) : 0;
    uint32_t run_len = ab ? ab_part_bytes(RPC_FW_RESERVE) : RPC_FW_SLOT;
    for (uint32_t i = 0; i < run_len; i++) RAW[run_off + i] = (uint8_t)(i * 5 + 1);
    std::vector<uint8_t> running(RAW + run_off, RAW + run_off + run_len);
    map_flash(run_off);
    ck(storage_ab_part() == (ab ? 0 : -1), "the board's layout is the one meant");
    ck(fresh_fs(), "a fresh filesystem");
    ck(storage_mkdir("/os"), "/os");
    ck(write_file("/keep", pattern(3000, 11)), "a file of somebody's");
    std::vector<uint8_t> img = image(20 * 1024 + 300);
    ck(write_file("/os/update.bin", std::string(img.begin(), img.end())), "the downloaded image");
    uint32_t stage = storage_stage_offset();
    ck(stage == (ab ? ab_part_off(RPC_FW_RESERVE, 1) : RPC_STAGE_OFF), "staged where it should be");

    Run r;
    run_begin(r);
    g_wrote_lo = 0xffffffffu; g_wrote_hi = 0;
    State e = r.now;
    step(r, "stage the image", [&] { return storage_stage_file_ex("/os/update.bin", nullptr, 0, nullptr, nullptr) == img.size(); }, e);
    run_end();
    ck(memcmp(RAW + stage, img.data(), img.size()) == 0, "the staged copy is the image");
    ck(g_wrote_lo >= stage && g_wrote_hi <= stage + (uint32_t)((img.size() + 4095) & ~4095u),
       "staging writes only where it stages");
    printf("  %zu erases and programs\n", g_ops.size());

    uint32_t bad_fw = 0, bad_fs = 0, early = 0, inpage = 0;
    uint32_t cuts = for_each_cut(r, [&](int, int, size_t n, uint32_t torn) {
        if (memcmp(RAW + run_off, running.data(), run_len) != 0) bad_fw++;
        // Bootable before it is all there: only the A/B partition is ever
        // started by the boot ROM by itself (the staging slot is copied by
        // firmware that checks it first).
        //
        // A cut half way through programming one page can leave anything in that
        // page, so the page holding the block, programmed last, is the one
        // window no order of writing closes: one page, well under a millisecond
        // of a staging that takes seconds. Cuts between pages are the ones the
        // order decides, and none of those may leave a startable partial image.
        if (ab && has_block_marker(RAW + stage) && memcmp(RAW + stage, img.data(), img.size()) != 0) {
            if (torn % 256) inpage++;
            else if (early++ < 3) printf("    cut at op %zu (torn at %u): the partition has its block and is not all there\n", n, torn);
        }
        if (!remount() || read_state() != r.now) bad_fs++;
    });
    printf("  %u cut points\n", cuts);
    ck(bad_fw == 0, "the running firmware is never touched");
    ck(bad_fs == 0, "the files are never touched");
    if (ab) {
        printf("  cuts inside the last page's own program that leave its block: %u\n", inpage);
        ck(early == 0, "the partition being written cannot be started until every other byte of it is there");
        ck(inpage <= 1, "and the last page is the only place a cut can leave a block early");
    }
}

// --- 3a. an update streamed into the idle partition (RP2350) -----------------------
//
// update install on a board whose filesystem has no room for the image: the
// download goes into the other partition as it arrives (StageStream). The same
// promises as staging from a file, checked the same way, plus the two the stream
// adds: a download that stops part way (closed without commit) leaves a partition
// the boot ROM will not start, and the checksum it reports is what is in flash.
static void test_streaming(void) {
    printf("streaming an update into the idle A/B partition (no room for a file)\n");
    map_flash(0);
    memset(RAW, 0xff, FLASH);
    uint32_t run_off = ab_part_off(RPC_FW_RESERVE, 0);
    uint32_t run_len = ab_part_bytes(RPC_FW_RESERVE);
    for (uint32_t i = 0; i < run_len; i++) RAW[run_off + i] = (uint8_t)(i * 5 + 1);
    std::vector<uint8_t> running(RAW + run_off, RAW + run_off + run_len);
    map_flash(run_off);
    ck(storage_ab_part() == 0, "running from A");
    ck(fresh_fs(), "a fresh filesystem");
    ck(write_file("/keep", pattern(3000, 11)), "a file of somebody's");
    std::vector<uint8_t> img = image(20 * 1024 + 300);
    uint32_t stage = storage_stage_offset();
    ck(stage == ab_part_off(RPC_FW_RESERVE, 1), "streamed into B");

    // Network-sized pieces that do not line up with sectors.
    auto feed = [&](StageStream *s, size_t upto) {
        static const uint32_t sizes[] = {1, 536, 1460, 4095, 4097, 700, 2920};
        size_t at = 0; int k = 0;
        while (at < upto) {
            uint32_t n = sizes[k++ % 7];
            if (n > upto - at) n = (uint32_t)(upto - at);
            if (!storage_stage_stream_write(s, img.data() + at, n)) return false;
            at += n;
        }
        return true;
    };
    uint8_t want[32];
    { Sha256Ctx c; sha256_init(&c); sha256_update(&c, img.data(), img.size()); sha256_final(&c, want); }

    // Cut short: part of it arrives, and the download ends without a commit.
    {
        StageStream *s = storage_stage_stream_open();
        ck(s != nullptr, "the stream opens");
        ck(s && feed(s, img.size() - 5000), "most of the image arrives");
        storage_stage_stream_close(s);
        ck(!has_block_marker(RAW + stage), "a download cut short leaves B unstartable");
        ck(memcmp(RAW + run_off, running.data(), run_len) == 0, "and A as it was");
    }
    // Too much: more than the partition holds is refused, not written past it.
    {
        StageStream *s = storage_stage_stream_open();
        std::vector<uint8_t> big(storage_fw_slot_bytes() + 1, 0x5a);
        ck(s && !storage_stage_stream_write(s, big.data(), (uint32_t)big.size()), "more than the partition is refused");
        storage_stage_stream_close(s);
        ck(memcmp(RAW + run_off, running.data(), run_len) == 0, "and nothing past B was touched");
    }

    Run r;
    run_begin(r);
    g_wrote_lo = 0xffffffffu; g_wrote_hi = 0;
    State e = r.now;
    uint8_t got[32] = {0};
    uint32_t n = 0;
    step(r, "stream the image", [&] {
        StageStream *s = storage_stage_stream_open();
        if (!s || !feed(s, img.size())) { storage_stage_stream_close(s); return false; }
        n = storage_stage_stream_end(s, got);
        // Before the commit: all there but sector 0, which nothing has written.
        bool unstartable = !has_block_marker(RAW + stage);
        bool ok = n == img.size() && unstartable && storage_stage_stream_commit(s);
        storage_stage_stream_close(s);
        return ok;
    }, e);
    run_end();
    ck(memcmp(got, want, 32) == 0, "the checksum from flash is the image's");
    ck(memcmp(RAW + stage, img.data(), img.size()) == 0, "the partition holds the image");
    ck(g_wrote_lo >= stage && g_wrote_hi <= stage + (uint32_t)((img.size() + 4095) & ~4095u),
       "streaming writes only into B");

    uint32_t bad_fw = 0, bad_fs = 0, early = 0, inpage = 0;
    uint32_t cuts = for_each_cut(r, [&](int, int, size_t at, uint32_t torn) {
        if (memcmp(RAW + run_off, running.data(), run_len) != 0) bad_fw++;
        if (has_block_marker(RAW + stage) && memcmp(RAW + stage, img.data(), img.size()) != 0) {
            if (torn % 256) inpage++;
            else if (early++ < 3) printf("    cut at op %zu (torn at %u): B has its block and is not all there\n", at, torn);
        }
        if (!remount() || read_state() != r.now) bad_fs++;
    });
    printf("  %u cut points\n", cuts);
    ck(bad_fw == 0, "the running firmware is never touched");
    ck(bad_fs == 0, "the files are never touched");
    ck(early == 0, "B cannot be started until every other byte of it is there");
    ck(inpage <= 1, "and the last page is the only place a cut can leave a block early");
}

// --- 3b. leaving a partition (rollback, RP2350) ------------------------------------
//
// update_ab_switch_back ends with ab_leave: the running partition's first sector
// is erased and the board restarts into the other one. An erase cut short can
// leave any part of the sector as it was, so the cuts here include every page
// left alone with the rest erased, and every page erased with the rest left
// alone, as well as each program cut at each page and half page.
static bool any_marker(const uint8_t *sector0) {
    for (uint32_t i = 0; i + 4 <= 4096; i++)
        if (sector0[i] == 0xd3 && sector0[i + 1] == 0xde && sector0[i + 2] == 0xff && sector0[i + 3] == 0xff)
            return true;
    return false;
}

static void test_leave(void) {
    printf("leaving the running A/B partition (rollback, RP2350)\n");
    const uint32_t a = ab_part_off(RPC_FW_RESERVE, 0), b = ab_part_off(RPC_FW_RESERVE, 1);
    map_flash(a);
    std::vector<uint8_t> ia = image(20 * 1024 + 300), ib = image(18 * 1024 + 100);
    ib[0] ^= 0x5a;                                // a different image in B
    // A second block marker in A's first sector, unaligned, as a multi-block
    // image could carry.
    const uint8_t mk[4] = {0xd3, 0xde, 0xff, 0xff};
    memcpy(&ia[2001], mk, 4);
    memset(RAW + a, 0xff, 4096 * 6); memcpy(RAW + a, ia.data(), ia.size());
    memset(RAW + b, 0xff, 4096 * 6); memcpy(RAW + b, ib.data(), ib.size());
    std::vector<uint8_t> before = snapshot();
    g_ops.clear();
    g_record = true;
    ab_unmark_and_erase(a, RAW + a);
    g_record = false;
    ck(!any_marker(RAW + a), "after it the running partition has no block marker");
    bool erased = true;
    for (uint32_t i = 0; i < 4096; i++) if (RAW[a + i] != 0xff) erased = false;
    ck(erased, "and its first sector is erased");
    ck(memcmp(RAW + a + 4096, ia.data() + 4096, ia.size() - 4096) == 0, "the rest of it is not touched");
    ck(memcmp(RAW + b, ib.data(), ib.size()) == 0, "nor is the other partition");

    // Every state a cut can leave: the marker is gone, or the sector is exactly
    // as it was (and the board starts the partition it was running, whole).
    uint32_t cuts = 0, bad = 0;
    std::vector<uint8_t> img = before;
    // "As it was" allows the bytes of a marker already zeroed: with two blocks
    // in the sector, the first one's marker goes before the second's, and the
    // ROM may still start the partition from the second, whose code is whole.
    std::vector<uint32_t> marks;
    for (uint32_t i = 0; i + 4 <= 4096; i++)
        if (!memcmp(&before[a + i], mk, 4)) marks.push_back(i);
    auto check = [&](const std::vector<uint8_t> &st, const char *how, uint32_t n) {
        cuts++;
        bool same = true;
        for (uint32_t i = 0; i < 4096 && same; i++) {
            bool in_mark = false;
            for (uint32_t m : marks) if (i >= m && i < m + 4) in_mark = true;
            if (st[a + i] != before[a + i] && !(in_mark && (st[a + i] & ~before[a + i]) == 0)) same = false;
        }
        bool b_ok = memcmp(&st[b], &before[b], ib.size()) == 0;
        if ((any_marker(&st[a]) && !same) || !b_ok) {
            if (bad++ < 3) printf("    cut at op %u (%s): partition A has a marker and is damaged\n", n, how);
        }
    };
    for (uint32_t n = 0; n <= g_ops.size(); n++) {
        check(img, "before it", n);
        if (n == g_ops.size()) break;
        const Op &o = g_ops[n];
        for (uint32_t t : tears(o)) { std::vector<uint8_t> x = img; apply(x, o, t); check(x, "torn", n); }
        if (o.erase) {
            for (uint32_t p = 0; p < o.len; p += 256) {
                std::vector<uint8_t> keep = img, only = img;
                memset(&keep[o.addr], 0xff, o.len);
                memcpy(&keep[o.addr + p], &img[o.addr + p], 256);
                memset(&only[o.addr + p], 0xff, 256);
                check(keep, "erase left one page", n);
                check(only, "erase did one page", n);
            }
        }
        apply(img, o, o.len);
    }
    printf("  %zu erases and programs, %u cut points\n", g_ops.size(), cuts);
    ck(g_ops.size() == 3 && !g_ops[0].erase && !g_ops[1].erase && g_ops[2].erase,
       "both markers are programmed away, then the sector is erased");
    ck(bad == 0, "a cut anywhere leaves partition A without a marker, or exactly as it was");
}

// --- 3c. the final copy over the firmware (RP2040; RP2350 before A/B) ---------------
//
// No second image to start, so the question at each cut is narrower: if the boot
// ROM would start what is at offset 0, is it the whole old firmware or the whole
// new one? (If it would not, the RP2040 ROM goes to USB boot by itself, as a
// blank board does.) The RP2040's ROM starts flash only when boot2, the first
// 256 bytes, ends in its CRC-32 (CRC-32/MPEG-2 over 252 bytes, as the SDK's
// pad_checksum makes it); the RP2350's when its first 4 KB holds a block marker.
static uint32_t boot2_crc(const uint8_t *d) {
    uint32_t c = 0xffffffffu;
    for (uint32_t i = 0; i < 252; i++) {
        c ^= (uint32_t)d[i] << 24;
        for (int b = 0; b < 8; b++) c = (c & 0x80000000u) ? (c << 1) ^ 0x04c11db7u : c << 1;
    }
    return c;
}
static bool boot2_ok(const uint8_t *d) {
    uint32_t want; memcpy(&want, d + 252, 4);
    return boot2_crc(d) == want;
}
static std::vector<uint8_t> rp2040_image(uint32_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    for (uint32_t i = 0; i < n; i++) v[i] = (uint8_t)(i * 29 + seed * 7 + i / 512);
    uint32_t c = boot2_crc(v.data());
    memcpy(&v[252], &c, 4);
    return v;
}

static void test_fwcopy(bool rp2040, bool table) {
    printf("the final copy of an update over the firmware (%s)\n",
           rp2040 ? "RP2040" : table ? "RP2350 moving onto A/B" : "RP2350 before A/B, at boot");
    map_flash(0);
    const uint32_t STAGE = 40 * 1024;
    std::vector<uint8_t> o, nw;
    if (rp2040) { o = rp2040_image(14 * 1024 + 77, 1); nw = rp2040_image(17 * 1024 + 5, 2); }
    else {
        o = image(14 * 1024 + 77);
        if (table) {
            // The partition table at 0 (its block marker in the first page), a
            // blank slot 1, then the image at 8 KB with its own marker.
            nw.assign(8192 + 12 * 1024, 0xff);
            const uint8_t mk[4] = {0xd3, 0xde, 0xff, 0xff};
            for (uint32_t i = 0; i < 200; i++) nw[i] = (uint8_t)(i * 3 + 1);
            memcpy(&nw[0], mk, 4);
            std::vector<uint8_t> img = image(12 * 1024);
            memcpy(&nw[8192], img.data(), img.size());
        } else {
            nw = image(17 * 1024 + 5);
            nw[100] ^= 0x33;
        }
    }
    memset(RAW, 0xff, STAGE + 32 * 1024);
    memcpy(RAW, o.data(), o.size());
    memcpy(RAW + STAGE, nw.data(), nw.size());
    std::vector<uint8_t> before = snapshot();
    std::vector<uint8_t> buf(4096);
    g_ops.clear();
    g_record = true;
    fwcopy_apply(RAW + STAGE, (uint32_t)nw.size(), RAW, buf.data(), rp2040);
    g_record = false;
    ck(memcmp(RAW, nw.data(), nw.size()) == 0, "the new firmware is there, whole");
    ck(memcmp(RAW + STAGE, nw.data(), nw.size()) == 0, "the staged copy is not touched");

    auto startable = [&](const uint8_t *f) {
        if (rp2040) return boot2_ok(f);
        for (uint32_t i = 0; i + 4 <= 4096; i++)
            if (f[i] == 0xd3 && f[i + 1] == 0xde && f[i + 2] == 0xff && f[i + 3] == 0xff) return true;
        return false;
    };
    ck(startable(before.data()) && startable(RAW), "the ROM starts the old firmware before and the new one after");
    // "The old firmware, whole" allows what step 1 changes in it (the bytes it
    // programs to zero), since those are exactly what keeps the ROM away.
    // On the RP2350 a cut half way through the program of the page holding the
    // marker can land after the marker and before the rest of that page: the
    // same window, a fraction of a millisecond, as staging into a partition
    // (test_staging). Counted apart, and allowed there only.
    uint32_t cuts = 0, bad = 0, usb = 0, inpage = 0;
    uint32_t torn_at = 0;
    auto check = [&](const std::vector<uint8_t> &st, const char *how, size_t n) {
        cuts++;
        if (!startable(st.data())) { usb++; return; }
        bool old_ok = memcmp(st.data(), before.data(), o.size()) == 0;
        bool new_ok = memcmp(st.data(), nw.data(), nw.size()) == 0;
        if (old_ok || new_ok) return;
        if (!strcmp(how, "torn") && torn_at % 256 && n + 1 == g_ops.size()) { inpage++; return; }
        if (bad++ < 3) printf("    cut at op %zu (%s): the ROM would start a firmware that is neither\n", n, how);
    };
    std::vector<uint8_t> img = before;
    for (size_t n = 0; n <= g_ops.size(); n++) {
        check(img, "before it", n);
        if (n == g_ops.size()) break;
        const Op &op = g_ops[n];
        for (uint32_t t : tears(op)) { std::vector<uint8_t> x = img; apply(x, op, t); torn_at = t; check(x, "torn", n); }
        if (op.erase) {
            // Any part of the region may be left as it was.
            for (uint32_t sct = 0; sct < op.len; sct += 4096) {
                std::vector<uint8_t> keep = img, only = img;
                memset(&keep[op.addr], 0xff, op.len);
                memcpy(&keep[op.addr + sct], &img[op.addr + sct], 4096);
                memset(&only[op.addr + sct], 0xff, 4096);
                check(keep, "erase left one sector", n);
                check(only, "erase did one sector", n);
            }
            for (uint32_t p = 0; p < 4096; p += 256) {
                std::vector<uint8_t> keep = img, only = img;
                memset(&keep[op.addr], 0xff, op.len);
                memcpy(&keep[op.addr + p], &img[op.addr + p], 256);
                memset(&only[op.addr + p], 0xff, 256);
                check(keep, "erase left one page", n);
                check(only, "erase did one page", n);
            }
        }
        apply(img, op, op.len);
    }
    printf("  %zu erases and programs, %u cut points, %u of them leave nothing the ROM starts\n",
           g_ops.size(), cuts, usb);
    ck(bad == 0, "at every cut the ROM starts the whole old firmware, the whole new one, or nothing (USB boot)");
    if (rp2040) ck(inpage == 0, "not even half way through a page");
    else        ck(inpage <= 1, "but for half way through the marker's own page, written last");
}

// --- 4. a redirect that does not fit its buffer -----------------------------------
//
// `cmd > f` captures into a buffer of a sixteenth of the largest free block (2 to
// 16 KB) and used to keep only that much. Now the buffer goes on into the file
// whenever it fills (core/redirect.cpp, through out.cpp's spill), and this runs
// the shell's sequence (shell.cpp, run_segment) over the real storage: begin a
// spilling capture, let a "command" print, end it, then either write the whole
// buffer at once (nothing spilled) or finish the spilled file.

static bool g_may_write = true;
static bool may_write(const char *) { return g_may_write; }

struct RedirOut {
    RedirectResult result;
    bool truncated, spilled;
    uint32_t written;
};

template <class F>
static RedirOut redirect_run(const char *path, bool append, uint32_t cap, F command) {
    RedirOut o{REDIRECT_FAILED, false, false, 0};
    std::vector<char> buf(cap);
    Redirect *rd = redirect_new(path, append, may_write);
    if (!rd || !out_capture_begin_spill(buf.data(), cap, redirect_spill, rd)) {
        redirect_free(rd);
        return o;
    }
    command();
    uint32_t n = out_capture_end();
    o.truncated = out_capture_overflowed();
    o.spilled = redirect_spilled(rd);
    if (o.spilled) {
        o.result = redirect_end(rd, buf.data(), n, &o.written);
    } else {
        redirect_free(rd);
        bool ok = append ? storage_append_file(path, (const uint8_t *)buf.data(), n)
                         : storage_write_file(path, (const uint8_t *)buf.data(), n);
        o.result = ok ? REDIRECT_OK : REDIRECT_FAILED;
        o.written = ok ? n : 0;
    }
    return o;
}

static std::string file_text(const char *p) {
    static uint8_t b[200 * 1024];
    bool d = false; uint32_t size = 0;
    if (!storage_stat(p, &d, &size) || d) return "<none>";
    uint32_t got = storage_read_file(p, b, sizeof(b));
    return std::string((const char *)b, got);
}

// What a listing-style command prints, and the same text as the file must hold
// (the colour codes come out on the way in).
static std::string lines_text(uint32_t count, uint32_t seed) {
    std::string t;
    for (uint32_t i = 0; i < count; i++) {
        char l[160];
        snprintf(l, sizeof(l), "  line %05u  %s\n", i, pattern(40 + (i * 13 + seed) % 50, i + seed).c_str());
        t += l;
    }
    return t;
}
static void print_lines(uint32_t count, uint32_t seed) {
    for (uint32_t i = 0; i < count; i++)
        out_multi("  %sline %05u%s  %s", C_CYAN, i, C_RESET, pattern(40 + (i * 13 + seed) % 50, i + seed).c_str());
}

static RpcLock g_other_lock;

// A stand-in for Swap.Auto's sink hook, which takes the swap's lock.
static uint32_t g_hook_held, g_hook_bad;
static void hook_fn(int ev, uint32_t, uint32_t len) {
    if (ev != STORAGE_SINK_WRITE || !lock_held_by_me(&g_fs_lock)) return;
    g_hook_held++;
    if (len) g_hook_bad++;
}

static void walk_print(void *, const char *name, bool is_dir, uint32_t size) {
    out_multi("  %s%-5s%s %6u  %s", C_CYAN, is_dir ? "DIR" : "FILE", C_RESET, (unsigned)size, name);
}

static void test_redirect(void) {
    printf("redirect: output longer than the capture buffer goes to the file whole\n");
    map_flash(0);
    ck(fresh_fs(), "a fresh filesystem");
    const uint32_t CAP = 2048;          // the smallest buffer run_segment uses

    // out_multi with colour, as ls prints; 700 lines is about 50 KB, 25 buffers.
    std::string want = lines_text(700, 1);
    RedirOut o = redirect_run("/list", false, CAP, [] { print_lines(700, 1); });
    ck(o.result == REDIRECT_OK && !o.truncated, "cmd > f, 25 times the buffer: no error, nothing truncated");
    ck(o.spilled, "and it went to the file as it came, not all at the end");
    ck(file_text("/list") == want, "the file holds every line, colour codes out, in order");
    if (file_text("/list") != want)
        printf("    got %zu bytes, want %zu\n", file_text("/list").size(), want.size());

    // out_write in pieces that do not line up with the buffer, as cat writes,
    // with an escape sequence straddling two writes.
    std::string raw = pattern(30000, 2);
    o = redirect_run("/raw", false, CAP, [&] {
        for (size_t at = 0; at < raw.size(); at += 333) {
            size_t n = raw.size() - at < 333 ? raw.size() - at : 333;
            out_write(raw.data() + at, (uint32_t)n);
            if (at == 3330) { out_write("\033[9", 3); out_write("6m", 2); }
        }
        out_blank();
    });
    ck(o.result == REDIRECT_OK && !o.truncated && file_text("/raw") == raw + "\n",
       "out_write and out_blank pieces, and an escape split across writes: the file is exact");

    // One line longer than the whole buffer.
    std::string longline = pattern(5000, 3);
    o = redirect_run("/long", false, CAP, [&] { out_multi("a"); out_multi("%s", longline.c_str()); out_multi("b"); });
    ck(o.result == REDIRECT_OK && !o.truncated && file_text("/long") == "a\n" + longline + "\nb\n",
       "a line longer than the buffer arrives whole");

    // Small output is written in one go, as before, and replaces the file.
    o = redirect_run("/list", false, CAP, [] { out_multi("short"); });
    ck(o.result == REDIRECT_OK && !o.spilled && file_text("/list") == "short\n",
       "output that fits is one write, over the old file");

    // >> adds to the end, spilled or not.
    std::string more = lines_text(300, 4);
    o = redirect_run("/list", true, CAP, [] { print_lines(300, 4); });
    ck(o.result == REDIRECT_OK && o.spilled && file_text("/list") == "short\n" + more,
       "cmd >> f, longer than the buffer: added after what was there");

    // cat f > f: the old f is read to its end. Nothing written is part of f
    // until the close, which is after the command has finished reading.
    std::string self = pattern(40000, 5);
    ck(write_file("/self", self), "a 40 KB file");
    o = redirect_run("/self", false, CAP, [] {
        AppSource src; void *h = nullptr;
        if (!storage_open_source("/self", &src, &h)) return;
        uint8_t chunk[128];
        for (uint32_t off = 0; off < src.size; ) {
            int n = src.read(src.ctx, off, chunk, sizeof(chunk));
            if (n <= 0) break;
            out_write((const char *)chunk, (uint32_t)n);
            off += (uint32_t)n;
        }
        storage_close_source(h);
    });
    ck(o.result == REDIRECT_OK && file_text("/self") == self, "cat f > f, 40 KB: f is unchanged");

    // ls > f in the directory being listed: the listing is printed from inside
    // storage_walk, holding the filesystem lock, and the file is created in
    // that same directory part way through.
    ck(storage_mkdir("/d"), "a directory");
    std::set<std::string> names;
    for (int i = 0; i < 120; i++) {
        char p[64]; snprintf(p, sizeof(p), "/d/entry_with_a_longish_name_%03d", i);
        ck(write_file(p, pattern(10 + i, 6)), "a file to list");
        names.insert(p + 3);
    }
    // The sink's hook (Swap.Auto's) takes the swap's lock, which elsewhere is
    // held while the filesystem's is taken: from inside the walk it must not be.
    storage_set_sink_hook(hook_fn);
    o = redirect_run("/d/listing", false, CAP, [] { storage_walk("/d", walk_print, nullptr); });
    storage_set_sink_hook(nullptr);
    ck(g_hook_held > 0 && g_hook_bad == 0, "the sink hook hears of writes made inside the walk, with nothing to say");
    std::string got = file_text("/d/listing");
    uint32_t found = 0, lines = 0;
    for (size_t at = 0; at < got.size(); ) {
        size_t nl = got.find('\n', at);
        if (nl == std::string::npos) break;
        std::string l = got.substr(at, nl - at);
        lines++;
        size_t sp = l.rfind(' ');
        if (sp != std::string::npos && names.count(l.substr(sp + 1))) found++;
        at = nl + 1;
    }
    ck(o.result == REDIRECT_OK && !o.truncated && o.spilled, "ls > f inside the listed directory: spilled from inside the walk");
    ck(found == 120 && (lines == 120 || lines == 121), "every entry is in the file once (and the file itself at most once)");
    Names after;
    ck(storage_walk("/d", walk_cb, &after) && after.v.size() == 121, "the directory lists 120 entries and the new file");
    ck(remount() && file_text("/d/listing") == got, "and it all mounts again as written");

    // Printed while holding another lock: the spill declines (taking the
    // filesystem's lock on top of an unrelated one is an order nobody agreed
    // to). Less than half a buffer of it waits and goes later; more than a
    // whole buffer is lost, and says so.
    o = redirect_run("/locked", false, CAP, [] {
        print_lines(40, 7);
        { LockGuard g(&g_other_lock); out_multi("%s", pattern(CAP / 2 - 100, 8).c_str()); }
        print_lines(40, 9);
    });
    ck(o.result == REDIRECT_OK && !o.truncated &&
       file_text("/locked") == lines_text(40, 7) + pattern(CAP / 2 - 100, 8) + "\n" + lines_text(40, 9),
       "under half a buffer printed under another lock waits for the next spill");
    o = redirect_run("/locked", false, CAP, [] {
        LockGuard g(&g_other_lock);
        print_lines(200, 10);
    });
    ck(o.truncated, "a buffer's worth printed under another lock: overflowed");
    ck(cmdline_redirect_status(0, o.truncated, o.result == REDIRECT_OK) == 1, "which fails the line");

    // Refused: nothing is created.
    g_may_write = false;
    o = redirect_run("/refused", false, CAP, [] { print_lines(400, 11); });
    g_may_write = true;
    ck(o.result == REDIRECT_REFUSED && file_text("/refused") == "<none>", "a refused redirect writes nothing");

    // A full filesystem fails the line and leaves the filesystem working.
    std::string keep = file_text("/raw");
    int filled = 0;
    for (; filled < 200; filled++) {
        char p[32]; snprintf(p, sizeof(p), "/fill%03d", filled);
        if (!write_file(p, pattern(4000, (uint32_t)filled))) break;
    }
    storage_remove("/fill000");
    storage_remove("/fill001");
    o = redirect_run("/toobig", false, CAP, [] { print_lines(3000, 12); });
    ck(o.result == REDIRECT_FAILED, "on a full filesystem the redirect fails");
    ck(cmdline_redirect_status(0, o.truncated, o.result == REDIRECT_OK) == 1, "and so does the line");
    ck(remount() && file_text("/raw") == keep, "the filesystem mounts and the other files are as they were");
    ck(storage_remove("/toobig") && write_file("/after", "ok") && file_text("/after") == "ok",
       "and takes a write once there is room");

    // Cut anywhere: the file is the old one or the whole new one.
    printf("  power cuts during a spilled redirect\n");
    ck(fresh_fs(), "a fresh filesystem");
    std::string old = pattern(5000, 13);
    ck(write_file("/r", old), "the file a redirect replaces");
    Run r;
    run_begin(r);
    State e = r.now;
    e["/r"] = lines_text(300, 14);
    step(r, "cmd > f over a file, 10 buffers", [&] {
        return redirect_run("/r", false, CAP, [] { print_lines(300, 14); }).result == REDIRECT_OK;
    }, e);
    e["/r"] += lines_text(200, 15);
    step(r, "cmd >> f, 7 buffers", [&] {
        return redirect_run("/r", true, CAP, [] { print_lines(200, 15); }).result == REDIRECT_OK;
    }, e);
    e["/n"] = lines_text(250, 16);
    step(r, "cmd > a new file", [&] {
        return redirect_run("/n", false, CAP, [] { print_lines(250, 16); }).result == REDIRECT_OK;
    }, e, "/n");
    run_end();
    uint32_t bad_mount = 0, bad_state = 0;
    uint32_t cuts = for_each_cut(r, [&](int k, int done, size_t n, uint32_t torn) {
        if (!remount()) { if (bad_mount++ < 3) printf("    no mount after op %zu (torn at %u)\n", n, torn); return; }
        State g = read_state();
        bool ok = k >= 0 ? in_allowed(g, r.steps[k].allowed)
                         : g == (done >= 0 ? r.steps[done].after : r.steps[0].allowed[0]);
        if (!ok && bad_state++ < 3) printf("    cut at op %zu (torn at %u): %s\n", n, torn, describe(g).c_str());
    });
    printf("  %zu erases and programs, %u cut points\n", g_ops.size(), cuts);
    ck(bad_mount == 0, "the filesystem mounts after every cut");
    ck(bad_state == 0, "the file is the old one or all of the new one, never part");
}

int main(void) {
    printf("powercut_test - a power cut at every erase and program\n");
    test_files();
    test_registry();
    test_big_registry();
    test_staging(false);
    test_staging(true);
    test_streaming();
    test_leave();
    test_fwcopy(true, false);
    test_fwcopy(false, false);
    test_fwcopy(false, true);
    test_redirect();
    printf("powercut_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
