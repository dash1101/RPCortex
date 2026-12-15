// gzip, gunzip, zcat and tar: compressed files, as a package.
//
//   gzip [-k] [-f] <file>...        file -> file.gz (the original goes unless -k)
//   gzip -d ... / gunzip [-k] [-f]  file.gz -> file
//   zcat <file.gz>...               print what is inside
//   tar c[z]f <archive> <path>...   pack files and folders (z: gzip it too)
//   tar x[z]f <archive> [-C dir]    unpack under the current folder (or dir)
//   tar t[z]f <archive>             list what is inside
//
// The formats are the computer's: a .gz or .tar.gz made here opens with gzip,
// tar, 7-Zip or Windows' own tar, and one made there opens here. gzcore.h and
// tarcore.h are the formats, host-tested against the computer's gzip and tar
// (host/gzip_test.cpp); this file is the files, the folders and the shell.
//
// Memory, from the package's own heap: about 23 KB to compress (a 4 KB window,
// gzdeflate.h) and up to 39 KB to decompress (any .gz may refer 32 KB back; a
// small one, or a board short of memory, gets less: unpack_work). Nothing is held
// between commands.
//
// An output is written as <name>.part and renamed when it is whole, so a full
// filesystem, Ctrl+C or a power cut never leaves half a file under the real name.
#include "rpc_app.h"
#include <string.h>
#include <stdio.h>
extern "C" {
#include "gzcore.h"
#include "tarcore.h"
}

RPC_APP_VER_FLAGS("gzip", "1.1", RPC_APP_F_ON_DEMAND | RPC_APP_HEAP_KB(48));

#define PATH_MAX_ 192

// --- paths ------------------------------------------------------------------------

// The shell's working directory, asked once per command.
static char g_cwd[PATH_MAX_];

static bool load_cwd(void) {
    if (fw_shell_run("pwd", g_cwd, sizeof(g_cwd)) != 0) return false;
    size_t n = strlen(g_cwd);
    while (n && (g_cwd[n - 1] == '\n' || g_cwd[n - 1] == '\r' || g_cwd[n - 1] == ' ')) g_cwd[--n] = 0;
    return n > 0;
}

static bool abs_path(const char *in, char *out, unsigned cap) {
    int w;
    if (in[0] == '/') w = snprintf(out, cap, "%s", in);
    else w = snprintf(out, cap, "%s%s%s", g_cwd, (g_cwd[strlen(g_cwd) - 1] == '/') ? "" : "/", in);
    if (w <= 0 || (unsigned)w >= cap) return false;
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;        // "dir/" names dir
    return true;
}

// A path as the user would type it from the working directory.
static const char *shown(const char *path) {
    size_t n = strlen(g_cwd);
    // "." is the WebAssembly build's working directory (rpc_app_wasm.cpp, pwd).
    if (n == 1 && g_cwd[0] == '.' && path[0] == '.' && path[1] == '/') return path + 2;
    if (n == 1 && g_cwd[0] == '/' && path[0] == '/' && path[1]) return path + 1;
    if (n > 1 && !strncmp(path, g_cwd, n) && path[n] == '/') return path + n + 1;
    return path;
}

static bool ends_with(const char *s, const char *tail) {
    size_t a = strlen(s), b = strlen(tail);
    return a >= b && !strcmp(s + a - b, tail);
}

// fw_file_exists is true for a folder too; only a folder can be listed.
static bool is_dir(const char *path) { return fw_dir_count(path) >= 0; }
static bool is_file(const char *path) { return fw_file_exists(path) && !is_dir(path); }

// Seconds since 1970 from the wall clock, or 0 when it has never been set.
static uint32_t now_epoch(void) {
    FwTime t;
    if (!fw_time_get(&t) || t.year < 2000) return 0;
    static const int cum[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    uint32_t y = (uint32_t)t.year;
    uint32_t days = (y - 1970) * 365 + ((y - 1969) / 4) - ((y - 1901) / 100) + ((y - 1601) / 400);
    days += (uint32_t)cum[t.month - 1] + (uint32_t)t.day - 1;
    if (t.month > 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0)) days++;
    return days * 86400u + (uint32_t)(t.hour * 3600 + t.minute * 60 + t.second);
}

// --- files as a reader and a writer -----------------------------------------------

// Writes, gathered: an append opens the file, so few and large. One buffer for
// every FileIo, because only one output is ever being written at a time (static
// data is RAM the package holds while it runs; on a Pico W that is scarce).
static uint8_t g_wbuf[4096];

struct FileIo {
    const char *in;           // read from here
    uint32_t    at;
    uint32_t    in_size;
    const char *out;          // append to here (null: print)
    uint32_t    nbuf;         // bytes waiting in g_wbuf
    bool        failed;
};

static int32_t file_read(void *c, uint8_t *buf, uint32_t cap) {
    FileIo *f = (FileIo *)c;
    if (fw_task_should_stop()) return -1;
    if (f->at >= f->in_size) return 0;
    uint32_t n = fw_file_read_at(f->in, f->at, buf, cap);
    if (n == 0) return -1;                          // a file that will not read is not "the end"
    f->at += n;
    return (int32_t)n;
}

static bool flush(FileIo *f) {
    if (!f->nbuf) return true;
    bool ok;
    if (f->out) ok = fw_file_append(f->out, g_wbuf, f->nbuf) == 1;
    else { fw_printf("%.*s", (int)f->nbuf, (const char *)g_wbuf); ok = true; }
    f->nbuf = 0;
    if (!ok) f->failed = true;
    return ok;
}

static int file_write(void *c, const uint8_t *data, uint32_t len) {
    FileIo *f = (FileIo *)c;
    while (len) {
        uint32_t n = sizeof(g_wbuf) - f->nbuf;
        if (n > len) n = len;
        memcpy(g_wbuf + f->nbuf, data, n);
        f->nbuf += n; data += n; len -= n;
        if (f->nbuf == sizeof(g_wbuf) && !flush(f)) return 0;
    }
    return 1;
}

// Start an output: a fresh <out>.part.
static bool part_begin(const char *out, char *part, unsigned cap) {
    if ((unsigned)snprintf(part, cap, "%s.part", out) >= cap) return false;
    fw_file_remove(part);
    return fw_file_write(part, "", 0) == 1;
}

// Finish it: the .part becomes the real name, or goes.
static bool part_end(bool ok, const char *part, const char *out) {
    if (ok) {
        fw_file_remove(out);
        if (fw_file_rename(part, out) == 1) return true;
        fw_printf("[!] could not rename %s to %s\n", part, out);
    }
    fw_file_remove(part);
    return false;
}

static void *need(uint32_t bytes) {
    void *p = fw_malloc(bytes);
    if (!p) fw_printf("[!] not enough memory: this needs %u KB in one piece\n", (unsigned)((bytes + 1023) / 1024));
    return p;
}

// Room to decompress `path`. Deflate may refer up to 32 KB back, but never
// further back than the file's own length, which the gzip trailer gives (its
// last four bytes), so a small file needs little. When the board cannot give
// what is wanted, less is tried down to 4 KB, which still reads everything this
// package's gzip writes; a file that needs more then fails cleanly (GZ_ERR_WINDOW).
static void *unpack_work(const char *path, uint32_t *dict) {
    uint32_t want = GZ_DICT, size = fw_file_size(path);
    uint8_t t[4];
    if (size >= 18 && fw_file_read_at(path, size - 4, t, 4) == 4) {
        uint32_t isize = (uint32_t)t[0] | ((uint32_t)t[1] << 8) | ((uint32_t)t[2] << 16) | ((uint32_t)t[3] << 24);
        if (isize < want) want = isize < 1024 ? 1024 : (isize + 1023) & ~1023u;
    }
    for (uint32_t d = want;; d /= 2) {
        if (d < 4096 && d < want) break;
        void *w = fw_malloc(GZ_UNPACK_WORK_FOR(d));
        if (w) {
            if (d < want) fw_printf("[?] short of memory: decompressing with %u KB of history (enough for files made here)\n", (unsigned)(d / 1024));
            *dict = d;
            return w;
        }
    }
    fw_printf("[!] not enough memory: decompressing needs at least %u KB in one piece\n",
              (unsigned)((GZ_UNPACK_WORK_FOR(want < 4096 ? want : 4096) + 1023) / 1024));
    return nullptr;
}

// --- gzip / gunzip / zcat -----------------------------------------------------------

static int pack_one(const char *arg, bool keep, bool force, void *work) {
    char in[PATH_MAX_], out[PATH_MAX_ + 4], part[PATH_MAX_ + 10];
    if (!abs_path(arg, in, sizeof(in))) { fw_printf("[!] %s: path too long\n", arg); return 1; }
    if (ends_with(in, ".gz")) { fw_printf("[?] %s is already a .gz; left alone\n", arg); return 1; }
    if (is_dir(in)) { fw_printf("[!] %s is a folder; 'tar czf %s.tar.gz %s' packs one\n", arg, arg, arg); return 1; }
    if (!is_file(in)) { fw_printf("[!] %s: no such file\n", arg); return 1; }
    snprintf(out, sizeof(out), "%s.gz", in);
    if (fw_file_exists(out) && !force) { fw_printf("[!] %s.gz already exists ('gzip -f' replaces it)\n", arg); return 1; }
    if (!part_begin(out, part, sizeof(part))) { fw_printf("[!] cannot write %s\n", out); return 1; }

    static FileIo f;
    memset(&f, 0, sizeof(f));
    f.in = in; f.in_size = fw_file_size(in); f.out = part;
    uint32_t a = 0, b = 0;
    uint32_t t0 = fw_millis();
    int r = gz_pack(file_read, file_write, &f, work, now_epoch(), &a, &b);
    if (r == GZ_OK && !flush(&f)) r = GZ_ERR_WRITE;
    if (r == GZ_OK && f.failed) r = GZ_ERR_WRITE;
    b = fw_file_size(part);
    if (!part_end(r == GZ_OK, part, out)) {
        fw_printf("[!] %s: %s\n", arg, r == GZ_ERR_READ && fw_task_should_stop() ? "stopped" : gz_error(r));
        return 1;
    }
    if (!keep) fw_file_remove(in);
    uint32_t ms = fw_millis() - t0;
    fw_printf("[@] %s.gz  %u -> %u bytes (%u%%)%s, %u.%01u s%s\n", arg, (unsigned)a, (unsigned)b,
              a ? (unsigned)((uint64_t)b * 100 / a) : 100u, b > a ? ", larger: it was already compressed" : "",
              (unsigned)(ms / 1000), (unsigned)(ms % 1000 / 100), keep ? "" : "; original removed");
    return 0;
}

static int unpack_one(const char *arg, bool keep, bool force, bool to_console) {
    char in[PATH_MAX_], out[PATH_MAX_], part[PATH_MAX_ + 10];
    if (!abs_path(arg, in, sizeof(in))) { fw_printf("[!] %s: path too long\n", arg); return 1; }
    if (!is_file(in)) { fw_printf("[!] %s: no such file\n", arg); return 1; }

    static FileIo f;
    memset(&f, 0, sizeof(f));
    f.in = in; f.in_size = fw_file_size(in);
    if (!to_console) {
        size_t n = strlen(in);
        if (ends_with(in, ".gz")) { memcpy(out, in, n - 3); out[n - 3] = 0; }
        else if (ends_with(in, ".tgz")) { memcpy(out, in, n - 4); strcpy(out + n - 4, ".tar"); }
        else { fw_printf("[!] %s: not a .gz name; 'zcat %s > file' writes it anywhere\n", arg, arg); return 1; }
        if (fw_file_exists(out) && !force) { fw_printf("[!] %s already exists ('gunzip -f' replaces it)\n", out); return 1; }
        if (!part_begin(out, part, sizeof(part))) { fw_printf("[!] cannot write %s\n", out); return 1; }
        f.out = part;
    }
    uint32_t n = 0, dict = 0;
    void *work = unpack_work(in, &dict);
    if (!work) { if (f.out) fw_file_remove(f.out); return 1; }
    int r = gz_unpack_dict(file_read, file_write, &f, work, dict, &n);
    fw_free(work);
    if (r == GZ_OK && !flush(&f)) r = GZ_ERR_WRITE;
    if (to_console) {
        if (r != GZ_OK) fw_printf("\n[!] %s: %s\n", arg, gz_error(r));
        return r == GZ_OK ? 0 : 1;
    }
    if (!part_end(r == GZ_OK, part, out)) { fw_printf("[!] %s: %s\n", arg, gz_error(r)); return 1; }
    if (!keep) fw_file_remove(in);
    fw_printf("[@] %s  %u bytes%s\n", shown(out), (unsigned)n, keep ? "" : "; the .gz removed");
    return 0;
}

static int gz_usage(const char *name, int rc) {
    fw_printf("Usage: %s [-k] [-f] <file>...\n", name);
    fw_printf("  gzip f      compress to f.gz (the original goes; -k keeps it)\n");
    fw_printf("  gunzip f.gz back to f (gzip -d is the same); zcat f.gz prints it\n");
    fw_printf("  -f replaces an output that already exists\n");
    return rc;
}

static int gz_cmd(int argc, char **argv) {
    bool unzip = !strcmp(argv[0], "gunzip"), cat = !strcmp(argv[0], "zcat");
    bool keep = cat, force = false;
    int first = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        if (!strcmp(argv[first], "--")) { first++; break; }       // the rest are names
        if (!strcmp(argv[first], "--help") || !strcmp(argv[first], "-h"))
            return gz_usage(argv[0], 0);
        if (argv[first][1] == '-') { fw_printf("[!] unknown option %s\n", argv[first]); return 2; }
        for (const char *o = argv[first] + 1; *o; o++) {
            if (*o == 'k') keep = true;
            else if (*o == 'f') force = true;
            else if (*o == 'd') unzip = true;
            else if (*o == 'c') cat = true;
            else { fw_printf("[!] unknown option -%c\n", *o); return 2; }
        }
    }
    if (first >= argc) return gz_usage(argv[0], 2);
    if (!load_cwd()) { fw_printf("[!] could not read the working directory\n"); return 1; }
    int bad = 0;
    if (unzip || cat) {
        for (int i = first; i < argc && !fw_task_should_stop(); i++) bad |= unpack_one(argv[i], keep, force, cat);
        return bad;
    }
    void *work = need(GZ_PACK_WORK);
    if (!work) return 1;
    for (int i = first; i < argc && !fw_task_should_stop(); i++) bad |= pack_one(argv[i], keep, force, work);
    fw_free(work);
    return bad;
}

// --- tar ------------------------------------------------------------------------------

static uint8_t g_io[4096];            // file reads for tar, a few large ones
static char g_archive[PATH_MAX_];     // the archive being written, never packed into itself

struct TarOut {
    FileIo  file;             // the archive being written
    gzw_t   gz;
    bool    z;
    bool    failed;
    uint32_t files, dirs, skipped;
    uint32_t mtime;
};

static bool tar_put(TarOut *t, const uint8_t *data, uint32_t len) {
    if (t->failed) return false;
    bool ok = t->z ? gzw_write(&t->gz, data, len) == 1 : file_write(&t->file, data, len) == 1;
    if (!ok || t->file.failed) t->failed = true;
    return !t->failed;
}

static bool tar_add_file(TarOut *t, const char *path, const char *name) {
    uint8_t blk[TAR_BLOCK];
    uint32_t size = fw_file_size(path);
    if (!tar_header(blk, name, size, 0, t->mtime)) { fw_printf("[?] %s: name too long for tar; skipped\n", name); t->skipped++; return true; }
    if (!tar_put(t, blk, TAR_BLOCK)) return false;
    uint32_t at = 0;
    while (at < size) {
        if (fw_task_should_stop()) return false;
        uint32_t n = fw_file_read_at(path, at, g_io, sizeof(g_io));
        if (n == 0) { fw_printf("[!] %s: could not be read\n", path); return false; }
        if (!tar_put(t, g_io, n)) return false;
        at += n;
    }
    uint32_t pad = (TAR_BLOCK - size % TAR_BLOCK) % TAR_BLOCK;
    memset(blk, 0, sizeof(blk));
    if (pad && !tar_put(t, blk, pad)) return false;
    t->files++;
    return true;
}

// A folder and everything under it. `path` is a buffer of PATH_MAX_ shared by
// every level (each adds its part and takes it off again); `name` likewise, the
// name stored in the archive.
static bool tar_add_tree(TarOut *t, char *path, char *name, int depth, const char *skip) {
    uint8_t blk[TAR_BLOCK];
    if (!strcmp(path, skip) || !strcmp(path, g_archive)) return true;   // the archive itself
    int count = fw_dir_count(path);
    if (count < 0) {
        if (fw_file_exists(path)) {
            if (!name[0]) { fw_printf("[?] %s: a file needs a name in the archive; skipped\n", path); t->skipped++; return true; }
            return tar_add_file(t, path, name);
        }
        fw_printf("[?] %s: not found; skipped\n", path); t->skipped++; return true;
    }
    if (depth > 12) { fw_printf("[?] %s: folders nested too deep; skipped\n", path); t->skipped++; return true; }
    if (name[0]) {
        if (!tar_header(blk, name, 0, 1, t->mtime)) { fw_printf("[?] %s: name too long for tar; skipped\n", name); t->skipped++; return true; }
        if (!tar_put(t, blk, TAR_BLOCK)) return false;
        t->dirs++;
    }
    size_t pl = strlen(path), nl = strlen(name);
    for (int i = 0; i < count; i++) {
        if (fw_task_should_stop()) return false;
        FwDirEntry e;
        if (fw_dir_entry(path, (unsigned)i, &e) != 1) break;
        if (pl + 1 + strlen(e.name) >= PATH_MAX_ || nl + 1 + strlen(e.name) >= TAR_NAME_MAX) {
            fw_printf("[?] %s/%s: path too long; skipped\n", path, e.name); t->skipped++; continue;
        }
        snprintf(path + pl, PATH_MAX_ - pl, "%s%s", pl > 1 ? "/" : "", e.name);
        snprintf(name + nl, TAR_NAME_MAX - nl, "%s%s", nl ? "/" : "", e.name);
        bool ok = e.is_dir ? tar_add_tree(t, path, name, depth + 1, skip) : tar_add_file(t, path, name);
        path[pl] = 0; name[nl] = 0;
        if (!ok) return false;
    }
    return true;
}

static int tar_create(const char *archive, char **paths, int n, bool z) {
    char out[PATH_MAX_], part[PATH_MAX_ + 10];
    if (!abs_path(archive, out, sizeof(out))) { fw_printf("[!] %s: path too long\n", archive); return 1; }
    if (!part_begin(out, part, sizeof(part))) { fw_printf("[!] cannot write %s\n", out); return 1; }
    snprintf(g_archive, sizeof(g_archive), "%s", out);
    static TarOut t;
    memset(&t, 0, sizeof(t));
    t.file.out = part;
    t.z = z;
    t.mtime = now_epoch();
    void *work = nullptr;
    if (z) {
        work = need(GZW_WORK);
        if (!work) { fw_file_remove(part); return 1; }
        gzw_begin(&t.gz, work, file_write, &t.file, t.mtime);
    }
    static char path[PATH_MAX_], name[TAR_NAME_MAX];
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        if (!abs_path(paths[i], path, sizeof(path))) { fw_printf("[!] %s: path too long\n", paths[i]); ok = false; break; }
        // Stored as given, made relative: "logs" stays "logs", "/os/x" becomes "os/x".
        if (!tar_safe_name(paths[i], name, sizeof(name))) {
            // "." or the cwd itself: its contents, with no folder of its own
            name[0] = 0;
        }
        ok = tar_add_tree(&t, path, name, 0, part);
    }
    uint8_t zero[TAR_BLOCK];
    memset(zero, 0, sizeof(zero));
    if (ok) ok = tar_put(&t, zero, TAR_BLOCK) && tar_put(&t, zero, TAR_BLOCK);
    if (ok && z) ok = gzw_end(&t.gz) == GZ_OK;
    if (ok) ok = flush(&t.file) && !t.file.failed;
    if (work) fw_free(work);
    if (!part_end(ok, part, out)) {
        fw_printf("[!] %s: %s\n", archive, fw_task_should_stop() ? "stopped" : "could not be written (is the filesystem full?)");
        return 1;
    }
    fw_printf("[@] %s  %u file%s, %u folder%s, %u bytes%s\n", archive, (unsigned)t.files, t.files == 1 ? "" : "s",
              (unsigned)t.dirs, t.dirs == 1 ? "" : "s", (unsigned)fw_file_size(out),
              t.skipped ? " (some skipped, above)" : "");
    return t.skipped ? 1 : 0;
}

struct TarIn {
    bool     list;
    char     base[PATH_MAX_];     // extract under here
    char     cur[PATH_MAX_];      // the file being written (.part)
    char     final_[PATH_MAX_];
    FileIo   file;                // writes to cur
    bool     writing;
    uint32_t files, dirs, skipped;
    bool     failed;
};

static void make_parents(const char *path) {
    char p[PATH_MAX_];
    snprintf(p, sizeof(p), "%s", path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') { *s = 0; if (fw_dir_count(p) < 0) fw_mkdir(p); *s = '/'; }
    }
}

static int x_entry(void *c, const char *stored, uint32_t size, int kind) {
    TarIn *x = (TarIn *)c;
    if (x->list) {
        if (kind == TAR_DIR) fw_printf("  %10s  %s\n", "-", stored);
        else if (kind == TAR_FILE) fw_printf("  %10u  %s\n", (unsigned)size, stored);
        else fw_printf("  %10s  %s  (a link or special file: not extracted)\n", "?", stored);
        if (kind == TAR_FILE) x->files++; else if (kind == TAR_DIR) x->dirs++;
        return 0;
    }
    char rel[TAR_NAME_MAX];
    if (!tar_safe_name(stored, rel, sizeof(rel))) {
        fw_printf("[?] %s: reaches outside the folder; skipped\n", stored); x->skipped++; return 0;
    }
    if (kind == TAR_OTHER) { fw_printf("[?] %s: a link or special file; skipped\n", stored); x->skipped++; return 0; }
    if ((unsigned)snprintf(x->final_, sizeof(x->final_), "%s%s%s", x->base, strcmp(x->base, "/") ? "/" : "", rel) >= sizeof(x->final_)) {
        fw_printf("[?] %s: path too long; skipped\n", stored); x->skipped++; return 0;
    }
    make_parents(x->final_);
    if (kind == TAR_DIR) {
        if (fw_dir_count(x->final_) < 0) fw_mkdir(x->final_);
        x->dirs++;
        return 0;
    }
    if (!part_begin(x->final_, x->cur, sizeof(x->cur))) {
        fw_printf("[!] cannot write %s\n", x->final_); x->failed = true; return 0;
    }
    memset(&x->file, 0, sizeof(x->file));
    x->file.out = x->cur;
    x->writing = true;
    return 1;
}

static int x_data(void *c, const uint8_t *b, uint32_t n) {
    TarIn *x = (TarIn *)c;
    if (fw_task_should_stop()) return 0;
    if (file_write(&x->file, b, n)) return 1;
    fw_printf("[!] %s: could not be written (is the filesystem full? 'df' says)\n", x->final_);
    x->failed = true;
    return 0;
}

static int x_done(void *c) {
    TarIn *x = (TarIn *)c;
    x->writing = false;
    bool ok = flush(&x->file) && !x->file.failed;
    if (!part_end(ok, x->cur, x->final_)) { fw_printf("[!] %s: could not be written\n", x->final_); x->failed = true; return 0; }
    x->files++;
    return 1;
}

// The archive's bytes, from the file or out of the inflater, into the parser.
static tarx_t *g_tx;
static int tar_feed(void *c, const uint8_t *data, uint32_t len) {
    (void)c;
    return tarx_feed(g_tx, data, len);
}

static int tar_read(const char *archive, bool z, bool list, const char *into) {
    char in[PATH_MAX_];
    if (!abs_path(archive, in, sizeof(in))) { fw_printf("[!] %s: path too long\n", archive); return 1; }
    if (!is_file(in)) { fw_printf("[!] %s: no such file\n", archive); return 1; }
    static TarIn x;
    memset(&x, 0, sizeof(x));
    x.list = list;
    if (!abs_path(into ? into : ".", x.base, sizeof(x.base))) return 1;
    if (!list && fw_dir_count(x.base) < 0 && fw_mkdir(x.base) != 1) { fw_printf("[!] cannot make %s\n", x.base); return 1; }

    tarx_t *tx = (tarx_t *)need(sizeof(tarx_t));
    if (!tx) return 1;
    TarSink sk = { x_entry, x_data, x_done, &x };
    tarx_init(tx, &sk);
    g_tx = tx;

    static FileIo src;
    memset(&src, 0, sizeof(src));
    src.in = in; src.in_size = fw_file_size(in);
    int r = GZ_OK;
    bool ok;
    if (z) {
        uint32_t dict = 0;
        void *work = unpack_work(in, &dict);
        if (!work) { fw_free(tx); return 1; }
        r = gz_unpack_dict(file_read, tar_feed, &src, work, dict, nullptr);
        fw_free(work);
        ok = r == GZ_OK;
    } else {
        ok = true;
        for (;;) {
            int32_t n = file_read(&src, g_io, sizeof(g_io));
            if (n < 0) { ok = false; break; }
            if (n == 0) break;
            if (!tarx_feed(tx, g_io, (uint32_t)n)) { ok = false; break; }
        }
    }
    bool whole = ok && tarx_finish(tx);
    int err = tx->error;
    fw_free(tx);
    if (x.writing) part_end(false, x.cur, x.final_);       // stopped mid-file: its .part goes

    if (!whole) {
        const char *why = fw_task_should_stop() ? "stopped"
                        : r != GZ_OK && r != GZ_ERR_WRITE ? gz_error(r)
                        : err == TAR_E_CHECKSUM ? "a damaged header (not a tar file?)"
                        : err == TAR_E_SHORT ? "the archive is cut short"
                        : x.failed ? "stopped: an output could not be written" : "damaged";
        fw_printf("[!] %s: %s\n", archive, why);
        return 1;
    }
    fw_printf("[@] %u file%s, %u folder%s%s%s\n", (unsigned)x.files, x.files == 1 ? "" : "s",
              (unsigned)x.dirs, x.dirs == 1 ? "" : "s", list ? "" : " extracted",
              x.skipped ? " (some skipped, above)" : "");
    return x.skipped || x.failed ? 1 : 0;
}

static int tar_usage(void) {
    fw_printf("Usage:\n");
    fw_printf("  tar czf out.tar.gz <path>...   pack files and folders, gzipped (cf: not gzipped)\n");
    fw_printf("  tar xzf in.tar.gz [-C dir]     unpack under the current folder, or dir (xf: .tar)\n");
    fw_printf("  tar tzf in.tar.gz              list what is inside (tf: .tar)\n");
    fw_printf("Archives open on a computer with tar, 7-Zip or Windows' own tar, and theirs open here.\n");
    return 2;
}

static int tar_cmd(int argc, char **argv) {
    if (argc >= 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) { tar_usage(); return 0; }
    if (argc < 3) return tar_usage();
    const char *m = argv[1][0] == '-' ? argv[1] + 1 : argv[1];
    char mode = 0; bool z = false, f = false;
    for (const char *o = m; *o; o++) {
        if (*o == 'c' || *o == 'x' || *o == 't') { if (mode) return tar_usage(); mode = *o; }
        else if (*o == 'z') z = true;
        else if (*o == 'f') f = true;
        else if (*o == 'v') {}
        else { fw_printf("[!] unknown option %c\n", *o); return tar_usage(); }
    }
    if (!mode || !f) return tar_usage();
    if (!load_cwd()) { fw_printf("[!] could not read the working directory\n"); return 1; }
    // A .tgz / .tar.gz name means gzip whether or not z was given.
    if (ends_with(argv[2], ".gz") || ends_with(argv[2], ".tgz")) z = true;
    if (mode == 'c') {
        if (argc < 4) { fw_printf("[!] what to pack: tar c%sf %s <path>...\n", z ? "z" : "", argv[2]); return 2; }
        return tar_create(argv[2], argv + 3, argc - 3, z);
    }
    const char *into = nullptr;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-C") && i + 1 < argc) into = argv[++i];
        else { fw_printf("[!] unexpected '%s' (extracting a single file is not supported; -C dir is)\n", argv[i]); return 2; }
    }
    return tar_read(argv[2], z, mode == 't', into);
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("gzip", "compress files (.gz): gzip [-k] [-d] <file>", gz_cmd);
    rpc_register_command("gunzip", "decompress .gz files", gz_cmd);
    rpc_register_command("zcat", "print a .gz file", gz_cmd);
    rpc_register_command("tar", "pack and unpack .tar and .tar.gz: tar czf|xzf|tzf", tar_cmd);
    return 0;
}
