// The gzip package's core (apps/gzip/gzcore.c, gzdeflate.c), against the
// computer's own gzip both ways: what the package writes, gzip reads back
// byte for byte; what gzip -9 writes, the package reads back byte for byte.
// Then the ways it must refuse: damaged, cut short, not gzip, a reader that
// stops, a writer that fills up.
#include "gzcore.h"
#include "tarcore.h"
#include <map>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <unistd.h>

static int fails = 0, checks = 0;
#define CHECK(c, what) do { checks++; if (!(c)) { printf("FAIL %s:%d %s (%s)\n", __FILE__, __LINE__, #c, what); fails++; } } while (0)

typedef std::vector<uint8_t> Bytes;

struct Io {
    const Bytes *in; size_t at;
    Bytes out;
    int stop_after;      // reads before the reader says "stop" (-1: never)
    size_t out_cap;      // the writer refuses past this (0: no limit)
};

static int32_t rd(void *c, uint8_t *buf, uint32_t cap) {
    Io *io = (Io *)c;
    if (io->stop_after == 0) return -1;
    if (io->stop_after > 0) io->stop_after--;
    size_t n = io->in->size() - io->at;
    // Odd-sized reads, so a boundary never lines up by luck.
    if (n > cap) n = cap;
    if (n > 333) n = 333;
    if (n) memcpy(buf, io->in->data() + io->at, n);
    io->at += n;
    return (int32_t)n;
}

static int wr(void *c, const uint8_t *buf, uint32_t len) {
    Io *io = (Io *)c;
    if (io->out_cap && io->out.size() + len > io->out_cap) return 0;
    io->out.insert(io->out.end(), buf, buf + len);
    return 1;
}

static Bytes run_tool(const char *cmd, const Bytes &in) {
    char tin[] = "/tmp/gzt_inXXXXXX";
    int fd = mkstemp(tin);
    if (write(fd, in.data(), in.size()) != (ssize_t)in.size()) abort();
    close(fd);
    std::string c = std::string(cmd) + " < " + tin;
    FILE *p = popen(c.c_str(), "r");
    Bytes out; uint8_t b[4096]; size_t n;
    while ((n = fread(b, 1, sizeof b, p)) > 0) out.insert(out.end(), b, b + n);
    int rc = pclose(p);
    unlink(tin);
    if (rc != 0) out.assign(1, 0xEE), out.push_back(0xEE);   // a marker no test expects
    return out;
}

static int pack(const Bytes &in, Bytes *out, uint32_t *packed = nullptr) {
    static uint8_t work[GZ_PACK_WORK];
    Io io{&in, 0, {}, -1, 0};
    uint32_t a = 0, b = 0;
    int r = gz_pack(rd, wr, &io, work, 1765000000u, &a, &b);
    *out = io.out;
    if (packed) *packed = b;
    if (r == GZ_OK) CHECK(a == in.size() && b == io.out.size(), "pack counts");
    return r;
}

static int unpack(const Bytes &in, Bytes *out) {
    static uint8_t work[GZ_UNPACK_WORK];
    Io io{&in, 0, {}, -1, 0};
    uint32_t n = 0;
    int r = gz_unpack(rd, wr, &io, work, &n);
    *out = io.out;
    if (r == GZ_OK) CHECK(n == io.out.size(), "unpack count");
    return r;
}

static int unpack_dict(const Bytes &in, Bytes *out, uint32_t dict) {
    static uint8_t work[GZ_UNPACK_WORK];
    Io io{&in, 0, {}, -1, 0};
    uint32_t n = 0;
    int r = gz_unpack_dict(rd, wr, &io, work, dict, &n);
    *out = io.out;
    return r;
}

static int window_refusals = 0;

static Bytes text(size_t n) {
    static const char *words[] = {"the ", "board ", "restarts ", "littlefs ", "package ", "Wi-Fi ",
                                  "\n", "[@] ", "boot #", "184 ", "watchdog ", "sudo "};
    Bytes b; unsigned s = 7;
    while (b.size() < n) { s = s * 1103515245u + 12345u; const char *w = words[(s >> 16) % 12]; b.insert(b.end(), w, w + strlen(w)); }
    b.resize(n);
    return b;
}
static Bytes noise(size_t n) { Bytes b(n); unsigned s = 99; for (auto &x : b) { s = s * 1664525u + 1013904223u; x = (uint8_t)(s >> 24); } return b; }
static Bytes same(size_t n, uint8_t v) { return Bytes(n, v); }
static Bytes pattern(size_t n, size_t period) { Bytes b(n); for (size_t i = 0; i < n; i++) b[i] = (uint8_t)("0123456789abcdefghij"[i % period % 20] ^ (i / 4093)); return b; }

// --- tar --------------------------------------------------------------------------

struct Got { std::map<std::string, Bytes> files; std::vector<std::string> dirs, other; std::string cur; };
static int t_entry(void *c, const char *name, uint32_t size, int kind) {
    Got *g = (Got *)c;
    if (kind == TAR_DIR) { g->dirs.push_back(name); return 0; }
    if (kind == TAR_OTHER) { g->other.push_back(name); return 0; }
    g->cur = name; g->files[name].clear(); (void)size;
    return 1;
}
static int t_data(void *c, const uint8_t *b, uint32_t n) { Got *g = (Got *)c; g->files[g->cur].insert(g->files[g->cur].end(), b, b + n); return 1; }
static int t_done(void *c) { (void)c; return 1; }

static int read_tar(const Bytes &tar, Got *g, unsigned step) {
    tarx_t *t = (tarx_t *)malloc(sizeof(tarx_t));
    TarSink sk = { t_entry, t_data, t_done, g };
    tarx_init(t, &sk);
    int ok = 1;
    for (size_t at = 0; at < tar.size() && ok; at += step) {
        size_t n = tar.size() - at < step ? tar.size() - at : step;
        ok = tarx_feed(t, tar.data() + at, (uint32_t)n);
    }
    ok = ok && tarx_finish(t);
    free(t);
    return ok;
}

static Bytes file_bytes(const char *path) {
    Bytes b; FILE *f = fopen(path, "rb"); if (!f) return b;
    uint8_t x[4096]; size_t n; while ((n = fread(x, 1, sizeof x, f)) > 0) b.insert(b.end(), x, x + n);
    fclose(f); return b;
}
static void put_file(const std::string &path, const Bytes &b) {
    FILE *f = fopen(path.c_str(), "wb"); fwrite(b.data(), 1, b.size(), f); fclose(f);
}

static void tar_tests() {
    // Names made safe.
    char out[TAR_NAME_MAX];
    CHECK(tar_safe_name("/etc/passwd", out, sizeof out) && !strcmp(out, "etc/passwd"), "leading slash");
    CHECK(tar_safe_name("./a//b/./c", out, sizeof out) && !strcmp(out, "a/b/c"), "dots and doubles");
    CHECK(!tar_safe_name("../x", out, sizeof out), "parent");
    CHECK(!tar_safe_name("a/../../x", out, sizeof out), "parent inside");
    CHECK(!tar_safe_name("/", out, sizeof out), "nothing left");
    CHECK(!tar_safe_name("./", out, sizeof out), "only a dot");
    CHECK(tar_safe_name("a..b/c..", out, sizeof out) && !strcmp(out, "a..b/c.."), "dots inside a name are fine");

    // What this side writes, the computer's tar reads.
    std::string longdir(60, 'd'), longname = longdir + "/" + std::string(70, 'n') + ".txt";
    Bytes a = text(1000), b = noise(5000), l = text(777), e;
    Bytes tar;
    uint8_t blk[TAR_BLOCK];
    auto add = [&](const char *name, const Bytes &data, int dir) {
        CHECK(tar_header(blk, name, (uint32_t)data.size(), dir, 1765000000u), name);
        tar.insert(tar.end(), blk, blk + TAR_BLOCK);
        tar.insert(tar.end(), data.begin(), data.end());
        tar.resize((tar.size() + TAR_BLOCK - 1) / TAR_BLOCK * TAR_BLOCK, 0);
    };
    add("a.txt", a, 0); add("dir", e, 1); add("dir/b.bin", b, 0); add(longdir.c_str(), e, 1);
    add(longname.c_str(), l, 0); add("empty", e, 0);
    tar.resize(tar.size() + 2 * TAR_BLOCK, 0);
    CHECK(!tar_header(blk, std::string(200, 'x').c_str(), 1, 0, 0), "a name with no place to split");

    char dir[] = "/tmp/gzt_tarXXXXXX";
    CHECK(mkdtemp(dir) != nullptr, "temp dir");
    std::string d = dir;
    put_file(d + "/mine.tar", tar);
    CHECK(system(("cd " + d + " && mkdir x && tar -xf mine.tar -C x").c_str()) == 0, "tar -x reads ours");
    CHECK(file_bytes((d + "/x/a.txt").c_str()) == a, "a.txt");
    CHECK(file_bytes((d + "/x/dir/b.bin").c_str()) == b, "dir/b.bin");
    CHECK(file_bytes((d + "/x/" + longname).c_str()) == l, "the long name");
    struct stat st;
    CHECK(stat((d + "/x/empty").c_str(), &st) == 0 && st.st_size == 0, "empty");

    // And ours reads ours back, in awkward pieces.
    for (unsigned step : {1u, 7u, 511u, 512u, 513u, 4096u}) {
        Got g;
        CHECK(read_tar(tar, &g, step), "read ours");
        CHECK(g.files["a.txt"] == a && g.files["dir/b.bin"] == b && g.files[longname] == l && g.files.count("empty"), "contents");
        CHECK(g.dirs.size() == 2, "folders");
    }

    // What the computer's tar writes, in each format, ours reads.
    put_file(d + "/src_a.txt", a);
    CHECK(system(("cd " + d + " && mkdir -p s/" + longdir + " && cp src_a.txt s/a.txt && cp mine.tar s/" + longname
                  + " && ln -s a.txt s/link").c_str()) == 0, "make a tree");
    Bytes ltar = file_bytes((d + "/mine.tar").c_str());
    for (const char *fmt : {"ustar", "gnu", "pax"}) {
        std::string cmd = "cd " + d + "/s && tar --format=" + fmt + " -cf ../t.tar a.txt link " + longname;
        if (!strcmp(fmt, "ustar")) cmd = "cd " + d + "/s && tar --format=ustar -cf ../t.tar a.txt link " + longname;
        CHECK(system(cmd.c_str()) == 0, fmt);
        Got g;
        Bytes t = file_bytes((d + "/t.tar").c_str());
        CHECK(read_tar(t, &g, 333), fmt);
        CHECK(g.files["a.txt"] == a, fmt);
        CHECK(g.files[longname] == ltar, fmt);
        CHECK(g.other.size() == 1 && g.other[0] == "link", fmt);     // a symlink is skipped, by name
    }

    // A .tar.gz from the computer, unpacked straight into the parser.
    CHECK(system(("cd " + d + "/s && tar -czf ../t.tgz a.txt " + longname).c_str()) == 0, "tgz");
    {
        Bytes tgz = file_bytes((d + "/t.tgz").c_str()), tarb;
        CHECK(unpack(tgz, &tarb) == GZ_OK, "unpack tgz");
        Got g;
        CHECK(read_tar(tarb, &g, 1000) && g.files["a.txt"] == a && g.files[longname] == ltar, "tgz contents");
    }

    // Refusals: a damaged header, an archive cut off inside an entry.
    Bytes bad = tar; bad[10] ^= 1;
    { Got g; CHECK(!read_tar(bad, &g, 512), "checksum"); }
    bad.assign(tar.begin(), tar.begin() + 512 + 300);
    { Got g; CHECK(!read_tar(bad, &g, 512), "cut short"); }

    system(("rm -rf " + d).c_str());
}

int main() {
    struct Case { const char *name; Bytes data; };
    std::vector<Case> cases = {
        {"empty", {}},
        {"one byte", {'x'}},
        {"two bytes", {'x', 'y'}},
        {"short text", text(100)},
        {"text 100 KB", text(100000)},
        {"noise 50 KB", noise(50000)},
        {"zeros 200 KB", same(200000, 0)},
        {"the window, exactly", text(4096)},
        {"the buffer, exactly", text(8192)},
        {"the buffer and one", text(8193)},
        {"a long period", pattern(70000, 17)},
        {"runs over the slide", pattern(30000, 3)},
        {"the real help text", {}},
    };
    // A real file from the OS, if the tree has one.
    if (FILE *f = fopen("../shell/help_db.inc", "rb")) {
        uint8_t b[4096]; size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) cases.back().data.insert(cases.back().data.end(), b, b + n);
        fclose(f);
    } else cases.back().data = text(30000);

    for (auto &c : cases) {
        Bytes gz, back;
        uint32_t packed = 0;
        CHECK(pack(c.data, &gz, &packed) == GZ_OK, c.name);
        // The computer's gzip reads what the package wrote.
        CHECK(run_tool("gzip -dc", gz) == c.data, c.name);
        // And the package reads it back too.
        CHECK(unpack(gz, &back) == GZ_OK && back == c.data, c.name);
        // What the computer's gzip writes at its best (a 32 KB window), the package reads.
        Bytes theirs = run_tool("gzip -9nc", c.data);
        CHECK(unpack(theirs, &back) == GZ_OK && back == c.data, c.name);
        // With only 4 KB of history (a short board): ours always reads back, and
        // so does anything no longer than that; the rest is right or refused.
        CHECK(unpack_dict(gz, &back, 4096) == GZ_OK && back == c.data, c.name);
        int r4 = unpack_dict(theirs, &back, 4096);
        if (c.data.size() <= 4096) CHECK(r4 == GZ_OK && back == c.data, c.name);
        else {
            CHECK(r4 == GZ_ERR_WINDOW || (r4 == GZ_OK && back == c.data), c.name);
            if (r4 == GZ_ERR_WINDOW) window_refusals++;
        }
        CHECK(unpack_dict(theirs, &back, 1024) != GZ_OK || back == c.data, c.name);
        if (c.data.size() >= 4096)
            printf("    %-22s %7zu -> %6u B (%.1fx; gzip -9: %zu B)\n", c.name, c.data.size(), packed,
                   packed ? (double)c.data.size() / packed : 0.0, theirs.size());
    }

    // --- refusals ---------------------------------------------------------------
    Bytes src = text(20000), gz, out;
    pack(src, &gz);

    Bytes bad = gz; bad[bad.size() / 2] ^= 0x10;                   // a damaged byte mid-stream
    int r = unpack(bad, &out);
    CHECK(r == GZ_ERR_DATA || r == GZ_ERR_CHECK, "damaged");

    bad = gz; bad[bad.size() - 6] ^= 0x01;                          // the CRC itself
    CHECK(unpack(bad, &out) == GZ_ERR_CHECK, "crc");

    for (size_t cut : {size_t(5), size_t(12), gz.size() / 2, gz.size() - 3}) {
        bad.assign(gz.begin(), gz.begin() + cut);
        r = unpack(bad, &out);
        CHECK(r == GZ_ERR_DATA || r == GZ_ERR_FORMAT || r == GZ_ERR_CHECK, "cut short");
    }

    Bytes plain = text(500);
    CHECK(unpack(plain, &out) == GZ_ERR_FORMAT, "not gzip");
    Bytes zlib = {0x78, 0x9c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01};  // a zlib stream, not gzip
    CHECK(unpack(zlib, &out) == GZ_ERR_FORMAT, "zlib is not gzip");

    {   // the reader stops (Ctrl+C) part way, packing and unpacking
        static uint8_t w1[GZ_PACK_WORK], w2[GZ_UNPACK_WORK];
        Io io{&src, 0, {}, 5, 0};
        CHECK(gz_pack(rd, wr, &io, w1, 0, nullptr, nullptr) == GZ_ERR_READ, "stop while packing");
        Io io2{&gz, 0, {}, 3, 0};
        uint32_t n = 0;
        CHECK(gz_unpack(rd, wr, &io2, w2, &n) == GZ_ERR_READ, "stop while unpacking");
        // the writer fills up
        Io io3{&src, 0, {}, -1, 100};
        CHECK(gz_pack(rd, wr, &io3, w1, 0, nullptr, nullptr) == GZ_ERR_WRITE, "full while packing");
        Io io4{&gz, 0, {}, -1, 1000};
        CHECK(gz_unpack(rd, wr, &io4, w2, &n) == GZ_ERR_WRITE, "full while unpacking");
    }

    CHECK(window_refusals > 0, "a short history was refused at least once (the check is live)");
    tar_tests();

    printf("    work: pack %u B, unpack %u B\n", (unsigned)GZ_PACK_WORK, (unsigned)GZ_UNPACK_WORK);
    if (fails) { printf("gzip_test: %d of %d failed\n", fails, checks); return 1; }
    printf("gzip_test: ok, %d checks\n", checks);
    return 0;
}
