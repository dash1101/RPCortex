// Filesystem commands — cd/pwd/ls/cat/mkdir/rm/mv/cp/touch/tree.
//
// The v1 sys_fs.py set, over littlefs. The one piece of state is a current
// working directory the shell carries; every command resolves its argument
// against it, so relative paths, '.', '..' and absolute paths all work the way
// they do in any shell.

#include "command.h"
#include "out.h"
#include "storage.h"
#include "path.h"
#include "fsguard.h"
#include "fmt.h"
#include "interrupt.h"
#include "task.h"
#include "session.h"
#include "users.h"

#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"

const char *shell_stdin(void);      // this stage's piped input, or nullptr
uint32_t    shell_stdin_len(void);

// The console's working directory. A remote login keeps its own in the task
// (TaskShell::cwd), so `cd` over SSH does not move the person at the serial
// port, and a relative path typed at the console does not resolve against
// wherever a remote session last went.
static char g_cwd[TASK_CWD_MAX] = "/";

static char *cwd_buf(void) {
    TaskShell *ts = task_shell();
    return ts->own_user ? ts->cwd : g_cwd;
}

const char *fs_cwd(void) { return cwd_buf(); }

// Path resolution now lives in core/path.cpp (path_resolve), so it can be
// host-tested away from littlefs. This wrapper binds it to the shell's cwd.
//
// False, after saying so, when the path is too long to resolve; callers stop
// there. (It used to drop a long name and return a shorter path that existed.)
static bool resolve(const char *in, char *out, size_t cap) {
    if (path_resolve(cwd_buf(), in, out, cap)) return true;
    out_err("Path too long: %.48s...", in ? in : "");
    return false;
}

// Resolve a path the command is about to READ, or CHANGE, and say no if this
// session may not. Both return false after printing the reason.
static bool resolve_read(const char *in, char *out, size_t cap) {
    if (!resolve(in, out, cap)) return false;
    return fs_allow_read(out);
}
static bool resolve_change(const char *in, char *out, size_t cap) {
    if (!resolve(in, out, cap)) return false;
    return fs_allow_change(out);
}

static int cmd_pwd(int, char **) { out_multi("%s", cwd_buf()); return 0; }

static int cmd_cd(int argc, char **argv) {
    // Bare `cd` goes home, as it does on Linux (and `cd ~` is expanded by the
    // shell before it gets here). It used to go to /.
    char home[USR_NAME_MAX + 8];
    snprintf(home, sizeof(home), "/home/%s", session_user());
    const char *arg = (argc >= 2) ? argv[1] : home;
    char path[128];
    if (!resolve(arg, path, sizeof(path))) return 1;
    bool is_dir = false;
    if (!storage_stat(path, &is_dir, nullptr)) { out_err("No such path: %s", path); return 1; }
    if (!is_dir) { out_err("Not a directory: %s", path); return 1; }
    char *cwd = cwd_buf();
    strncpy(cwd, path, TASK_CWD_MAX - 1);
    cwd[TASK_CWD_MAX - 1] = 0;
    return 0;
}

// ls — v1's table: TYPE, SIZE, MODIFIED, NAME under a rule, directories first.
//
// The columns are the whole point. Someone who knows what a listing looks like
// on Vela should see the same shape here, so the widths, the separator row and
// the colours (cyan directories, yellow files, grey metadata) are v1's.
//
// Two walks rather than one buffered listing: the directory lives on flash and
// holding a whole listing in RAM to sort it is the habit this OS exists to
// avoid. Directories come first because that is the order v1 sorted into.
#define LS_DIR_COLOUR  "\033[96m"     // cyan   — v1's _CD
#define LS_FILE_COLOUR "\033[93m"     // yellow — v1's _CF
#define LS_META_COLOUR "\033[90m"     // grey   — v1's _CT

struct LsCtx { const char *base; bool dirs; uint32_t shown; };

static void ls_cb(void *ctx, const char *name, bool is_dir, uint32_t size) {
    LsCtx *c = (LsCtx *)ctx;
    if (c->dirs != is_dir) return;
    c->shown++;

    char full[192];
    if (strcmp(c->base, "/") == 0) snprintf(full, sizeof(full), "/%s", name);
    else                          snprintf(full, sizeof(full), "%s/%s", c->base, name);

    char size_s[12];
    if (is_dir) snprintf(size_s, sizeof(size_s), "-");
    else        fmt_size(size, size_s, sizeof(size_s));

    char when[24];
    fmt_time(storage_mtime(full), when, sizeof(when));

    const char *colour = is_dir ? LS_DIR_COLOUR : LS_FILE_COLOUR;
    out_multi("  %s%-5s%s  %s%-7s%s  %s%-19s%s  %s%s%s%s",
              colour, is_dir ? "DIR" : "FILE", C_RESET,
              LS_META_COLOUR, size_s, C_RESET,
              LS_META_COLOUR, when, C_RESET,
              colour, name, is_dir ? "/" : "", C_RESET);
}

static int cmd_ls(int argc, char **argv) {
    // `ls -l`, `ls -la`, `ls -lh` are muscle memory. This listing is already
    // the long one, shows every name and gives sizes readably, so those flags
    // are accepted and change nothing. Any other flag is an error rather than
    // being taken for a directory called "-x".
    const char *target = ".";
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *f = argv[i] + 1; *f; f++)
                if (*f != 'l' && *f != 'a' && *f != 'h' && *f != 'A') {
                    out_err("ls: unknown option -%c (the listing is always the long one)", *f);
                    return 1;
                }
            continue;
        }
        target = argv[i];
    }
    char path[128];
    if (!resolve(target, path, sizeof(path))) return 1;

    bool is_dir = false;
    if (!storage_stat(path, &is_dir, nullptr)) { out_err("Cannot list directory '%s'", path); return 1; }
    if (!is_dir) { out_err("Not a directory: %s", path); return 1; }

    // v1's header and its 58-hyphen rule. Plain ASCII, not box-drawing: the
    // listing has to survive a terminal that is not in UTF-8, and this is the
    // line that would break first.
    out_multi("  %-5s  %-7s  %-19s  %s", "TYPE", "SIZE", "MODIFIED", "NAME");
    out_multi("  %s----------------------------------------------------------%s",
              LS_META_COLOUR, C_RESET);

    LsCtx d{path, true, 0}, f{path, false, 0};
    if (!storage_walk(path, ls_cb, &d)) { out_err("Cannot list directory '%s'", path); return 1; }
    storage_walk(path, ls_cb, &f);
    if (d.shown + f.shown == 0) out_warn("Directory is empty.");
    return 0;
}

// cat — one or several files, as v1's `read` did. With more than one, each gets
// a "==> path <==" header so the output is attributable; with one, nothing is
// added, because a header on a single file is noise.
static bool cat_one(const char *path) {
    AppSource src; void *h = nullptr;
    if (!storage_open_source(path, &src, &h)) { out_err("Cannot read '%s'", path); return false; }
    uint8_t chunk[128];
    uint32_t off = 0;
    bool ends_nl = true;
    while (off < src.size) {
        if (intr_check()) break;     // cat of a huge file is interruptible
        uint32_t want = src.size - off; if (want > sizeof(chunk)) want = sizeof(chunk);
        int n = src.read(src.ctx, off, chunk, want);
        if (n <= 0) break;
        out_write((const char *)chunk, (uint32_t)n);
        ends_nl = (chunk[n - 1] == '\n');
        off += (uint32_t)n;
    }
    // A file whose last line has no newline gets one, so the prompt does not
    // start halfway along it. On a screen only: into a pipe, a redirect, a
    // host tool or `ssh dev cat f > f`, the bytes are data and arrive exactly
    // as they are. (It was added everywhere, so a round trip grew the file.)
    if (off && !ends_nl && out_to_screen()) out_write("\n", 1);
    storage_close_source(h);
    return true;
}

static int cmd_cat(int argc, char **argv) {
    // With piped input and no argument, echo it — that is what makes
    // `grep x log | cat` behave.
    if (argc < 2) {
        if (shell_stdin()) { out_write(shell_stdin(), shell_stdin_len()); return 0; }
        out_multi("Usage: cat <file> [file2 ...]");
        return 1;
    }
    int bad = 0;
    for (int i = 1; i < argc; i++) {
        char path[128];
        if (!resolve_read(argv[i], path, sizeof(path))) { bad++; continue; }
        bool is_dir = false;
        if (storage_stat(path, &is_dir, nullptr) && is_dir) {
            out_err("'%s' is a directory.", path);
            bad++;
            continue;
        }
        if (argc > 2) out_multi("%s==> %s <==%s", C_CYAN, path, C_RESET);
        if (!cat_one(path)) bad++;
    }
    return bad ? 1 : 0;
}

static int cmd_mkdir(int argc, char **argv) {
    if (argc < 2) { out_multi("Usage: mkdir <dir>"); return 1; }
    // resolve_change, like every other command that writes: it used plain
    // resolve, so a guest could make directories inside protected ones.
    char path[128]; if (!resolve_change(argv[1], path, sizeof(path))) return 1;
    if (!storage_mkdir(path)) { out_err("Could not create %s", path); return 1; }
    return 0;
}

// --- rm ----------------------------------------------------------------------
//
// Three things beyond "delete one file", all of which were reported from a
// board and all of which are the same complaint: the shell made the easy thing
// hard.

// Does `name` match a pattern containing '*'? One star, matched as a prefix and
// a suffix, which covers `*.txt`, `log*` and `*` itself. A full glob would be
// more code than the thing it selects.
static bool glob_match(const char *pat, const char *name) {
    const char *star = nullptr;
    for (const char *p = pat; *p; p++) if (*p == '*') { star = p; break; }
    // Exact, because the device filesystem IS case-sensitive: /Packages and
    // /packages are different directories, and a wildcard that pretended
    // otherwise would delete the wrong one.
    if (!star) return strcmp(pat, name) == 0;

    size_t pre = (size_t)(star - pat);
    size_t nlen = strlen(name), slen = strlen(star + 1);
    if (nlen < pre + slen) return false;
    for (size_t i = 0; i < pre; i++) if (pat[i] != name[i]) return false;
    for (size_t i = 0; i < slen; i++)
        if (star[1 + i] != name[nlen - slen + i]) return false;
    return true;
}

// Remove a directory and everything under it, depth first.
//
// ONE SHARED PATH, and one name per level. The first version kept a 24-entry
// scan buffer and a 192-byte path in every frame — over 1700 bytes per level of
// nesting, which overflowed an 8 KB shell stack four directories down and took
// the device with it. `rm -r /usb` was enough.
//
// So the path is built once and truncated on the way back out, and each level
// holds a single name. That is about ninety bytes a level instead of seventeen
// hundred.
//
// One entry is found per pass rather than a list being collected, because
// storage_walk holds the filesystem lock across its callback (#82) and removing
// from inside it would deadlock. Finding the first survivor and removing it
// outside the walk is O(n^2) in entries and correct, which at these sizes is
// the right way round.
#define RM_PATH_MAX 256
#define RM_DEPTH_MAX 16

// THE LAYOUT DIRECTORIES STAY. `/`, /os, /os/pkg, /etc, /home, /tmp and /usb
// are what everything else writes into. `rm /tmp` (an empty directory, so no
// -r needed) went through silently on a Pico 2 W, and every later write to
// /tmp failed until a reboot recreated it; `rm -r /os` would have taken every
// account and package, the job factoryreset does behind a password. Like
// GNU rm's --preserve-root, the directory itself is refused and what is in it
// is not.
bool fs_is_layout_dir(const char *abs);

static bool keep_layout(const char *abs, const char *verb) {
    if (!fs_is_layout_dir(abs)) return false;
    bool root = !strcmp(abs, "/");
    out_err("'%s' is a system directory and cannot be %s.", abs, verb);
    if (!strcmp(verb, "removed"))
        out_multi("  To empty it instead: rm -r %s/*", root ? "" : abs);
    return true;
}

struct RmMatch { const char *pat; const char *dir; char name[256]; bool found; unsigned kept; };

static void rm_match_cb(void *ctx, const char *name, bool is_dir, uint32_t) {
    RmMatch *m = (RmMatch *)ctx;
    if (m->found || !glob_match(m->pat, name)) return;
    // A layout directory caught by a pattern (`rm /*`) is passed over here, in
    // the match, rather than refused after it: the loop takes one match at a
    // time, and a match that is never removed would be found again forever.
    if (is_dir) {
        char full[96];
        snprintf(full, sizeof(full), "%s%s%s", m->dir,
                 m->dir[strlen(m->dir) - 1] == '/' ? "" : "/", name);
        if (fs_is_layout_dir(full)) { m->kept++; return; }
    }
    snprintf(m->name, sizeof(m->name), "%s", name);
    m->found = true;
}

// THE PATH IS THE CALLER'S, one buffer per removal. It was a file-level static,
// so `bg rm -r /a` beside `rm -r /b` at the prompt shared it and either could
// end up removing under the other's path.
//
// And the child's name goes straight onto it from inside the walk, rather than
// through a 64-byte copy: a name of 64 characters or more came out truncated,
// named nothing, and left its directory impossible to remove with rm -r.
// littlefs allows 255.
struct RmFirst { char *path; bool found; bool fits; };

static void rm_first_cb(void *ctx, const char *name, bool, uint32_t) {
    RmFirst *f = (RmFirst *)ctx;
    if (f->found) return;
    f->found = true;
    size_t was = strlen(f->path), n = strlen(name);
    bool slash = !(was && f->path[was - 1] == '/');
    if (was + (slash ? 1 : 0) + n + 1 > RM_PATH_MAX) { f->fits = false; return; }
    if (slash) f->path[was++] = '/';
    memcpy(f->path + was, name, n + 1);
    f->fits = true;
}

static bool rm_tree(char *path, unsigned depth, unsigned *removed) {
    if (depth > RM_DEPTH_MAX) return false;

    bool is_dir = false;
    if (!storage_stat(path, &is_dir, nullptr)) return false;
    if (!is_dir) {
        if (!storage_remove(path)) return false;
        (*removed)++;
        return true;
    }

    size_t back = strlen(path);
    for (;;) {
        RmFirst f{path, false, false};
        if (!storage_walk(path, rm_first_cb, &f)) return false;
        if (!f.found) break;                      // empty: remove it below
        if (!f.fits) return false;                // too deep to name
        bool ok = rm_tree(path, depth + 1, removed);
        path[back] = 0;                           // back out one level
        if (!ok) return false;
        if (intr_check()) return false;
    }
    if (!storage_remove(path)) return false;
    (*removed)++;
    return true;
}

// Start a removal at `path`.
static bool rm_at(const char *path, unsigned *removed) {
    char buf[RM_PATH_MAX];
    if (strlen(path) + 1 >= sizeof(buf)) return false;
    snprintf(buf, sizeof(buf), "%s", path);
    return rm_tree(buf, 0, removed);
}

// Say what is actually wrong. "(directory not empty?)" was printed for every
// failure, including a file that simply is not there — which sent people
// looking for a directory that did not exist.
static void rm_explain(const char *path) {
    bool is_dir = false;
    if (!storage_stat(path, &is_dir, nullptr)) {
        out_err("There is no '%s'.", path);
        return;
    }
    if (is_dir) {
        out_err("'%s' is not empty. Use 'rm -r %s' to remove it and its "
                "contents.", path, path);
        return;
    }
    out_err("Could not remove '%s'.", path);
}

static int cmd_rm(int argc, char **argv) {
    bool recurse = false;
    int at = 1;
    while (at < argc && (strcmp(argv[at], "-r") == 0 || strcmp(argv[at], "-rf") == 0)) {
        recurse = true;
        at++;
    }
    if (at >= argc) {
        out_multi("Usage: rm [-r] <path>...");
        out_multi("  rm -r /dir        remove a directory and everything in it");
        out_multi("  rm /dir/*         remove everything in /dir, keeping /dir");
        out_multi("  rm \"a name.txt\"   quote a name containing spaces");
        return 1;
    }

    // A NAME WITH SPACES, unquoted. The shell already understands quotes, and
    // this does not replace them — it only rescues the case where the joined
    // arguments name something that actually exists, which cannot be ambiguous
    // because the alternative reading refers to nothing.
    if (!recurse && argc - at > 1) {
        char joined[128];
        joined[0] = 0;
        for (int i = at; i < argc; i++) {
            if (i > at) strncat(joined, " ", sizeof(joined) - strlen(joined) - 1);
            strncat(joined, argv[i], sizeof(joined) - strlen(joined) - 1);
        }
        char full[160];
        if (!resolve_change(joined, full, sizeof(full))) return 1;
        if (storage_stat(full, nullptr, nullptr)) {
            if (keep_layout(full, "removed")) return 1;
            if (!storage_remove(full)) { rm_explain(full); return 1; }
            return 0;
        }
    }

    int failed = 0;
    for (int i = at; i < argc; i++) {
        char path[160];
        if (!resolve_change(argv[i], path, sizeof(path))) { failed++; continue; }

        // A WILDCARD. Split the last component off and match it against the
        // directory's entries; everything else is an ordinary path.
        char *last = path;
        for (char *p = path; *p; p++) if (*p == '/') last = p + 1;
        bool has_star = false;
        for (char *p = last; *p; p++) if (*p == '*') { has_star = true; break; }

        // A FILE THAT REALLY IS CALLED THAT BEATS THE PATTERN.
        //
        // There is no quoting here, so a file literally named `*` could only be
        // referred to by the one word that also means "everything in this
        // directory" — and the safe reading is not the destructive one. A
        // cleanup script asking for a stray `*` emptied the whole filesystem;
        // it was recoverable with `fscheck --fix`, and only because the
        // registry happened to still be in RAM.
        //
        // Checking first costs one stat and changes nothing for the ordinary
        // case: `*.txt` and `log*` are not filenames, so they never match here
        // and still glob. No prompt, so nothing that scripts this breaks.
        if (has_star && storage_stat(path, nullptr, nullptr)) has_star = false;

        if (has_star) {
            char pat[64];
            snprintf(pat, sizeof(pat), "%s", last);
            // The directory: the path up to the last slash, or root.
            if (last == path) { path[0] = '/'; path[1] = 0; }
            else if (last - path > 1) last[-1] = 0;
            else path[1] = 0;

            // One match at a time, for the same reason rm_tree takes one entry
            // at a time: nothing is removed from inside a walk, and no list is
            // held on the stack.
            unsigned removed = 0, kept = 0;
            for (;;) {
                RmMatch m;
                m.pat = pat;
                m.dir = path;
                m.found = false;
                m.kept = 0;
                if (!storage_walk(path, rm_match_cb, &m)) {
                    out_err("Cannot read '%s'.", path);
                    failed++;
                    break;
                }
                kept = m.kept;               // the same ones every pass
                if (!m.found) break;

                char child[RM_PATH_MAX];
                snprintf(child, sizeof(child), "%s%s%s", path,
                         path[strlen(path) - 1] == '/' ? "" : "/", m.name);
                // A directory caught by a wildcard is removed whole. `rm /dir/*`
                // that stopped at the first subdirectory would be the same
                // complaint again.
                if (!rm_at(child, &removed)) { rm_explain(child); failed++; break; }
                if (intr_check()) break;
            }
            if (kept) out_multi("Kept %u system director%s.", kept, kept == 1 ? "y" : "ies");
            if (!removed && !failed && !kept) out_multi("Nothing matched '%s'.", pat);
            else if (removed) out_multi("Removed %u item%s.", removed,
                                        removed == 1 ? "" : "s");
            continue;
        }

        if (keep_layout(path, "removed")) { failed++; continue; }

        if (recurse) {
            unsigned removed = 0;
            if (!rm_at(path, &removed)) { rm_explain(path); failed++; }
            else out_multi("Removed %u item%s.", removed, removed == 1 ? "" : "s");
            continue;
        }

        if (!storage_remove(path)) { rm_explain(path); failed++; }
    }
    return failed ? 1 : 0;
}

static int cmd_mv(int argc, char **argv) {
    if (argc < 3) { out_multi("Usage: mv <from> <to>"); return 1; }
    char a[128], b[128];
    if (!resolve_change(argv[1], a, sizeof(a)) || !resolve_change(argv[2], b, sizeof(b))) return 1;
    if (keep_layout(a, "moved")) return 1;
    if (!storage_rename(a, b)) { out_err("Could not move %s", a); return 1; }
    return 0;
}

static int cmd_cp(int argc, char **argv) {
    if (argc < 3) { out_multi("Usage: cp <from> <to>"); return 1; }
    char a[128], b[128];
    // The source is only read, so a protected source is refused as "cannot read",
    // not as "cannot change"; the destination is what gets written.
    if (!resolve_read(argv[1], a, sizeof(a)) || !resolve_change(argv[2], b, sizeof(b))) return 1;
    if (!storage_copy(a, b)) { out_err("Could not copy %s", a); return 1; }
    return 0;
}

static int cmd_touch(int argc, char **argv) {
    if (argc < 2) { out_multi("Usage: touch <file>"); return 1; }
    char path[128];
    if (!resolve_change(argv[1], path, sizeof(path))) return 1;
    bool exists = storage_stat(path, nullptr, nullptr);
    if (exists) return 0;                          // already there; nothing to do
    if (!storage_write_file(path, (const uint8_t *)"", 0)) {
        out_err("Could not create %s", path); return 1;
    }
    return 0;
}

// tree — recursive listing with v1's box-drawing connectors: "├── " for an
// entry with siblings below it, "└── " for the last, and "│   " carried down the
// prefix so the vertical lines join up. Plain indentation reads as a different
// program; the connectors are what make it look like tree.
//
// Drawing the last entry differently means knowing how many entries there are
// before printing any, so each directory is walked twice: once to count, once to
// print. Two flash reads beats buffering a listing in RAM, which is the trade
// this OS makes everywhere else.
//
// Depth-capped at 8, the guard v1 used so a deep hierarchy cannot blow the stack.
#define TREE_MAX_DEPTH 8

struct CountCtx { uint32_t n; };
static void count_cb(void *ctx, const char *, bool, uint32_t) { ((CountCtx *)ctx)->n++; }

struct TreeCtx {
    const char *base;
    const char *prefix;
    int         depth;
    uint32_t    total;
    uint32_t    seen;
};
static void tree_walk(const char *base, const char *prefix, int depth);

static void tree_print(void *ctx, const char *name, bool is_dir, uint32_t) {
    TreeCtx *c = (TreeCtx *)ctx;
    if (intr_check()) return;        // a deep tree stops where the user says
    bool last = (++c->seen == c->total);

    out_multi("%s%s%s%s%s", c->prefix, last ? "└── " : "├── ",
              is_dir ? C_BLUE : "", name, is_dir ? "/" C_RESET : "");

    if (!is_dir || c->depth >= TREE_MAX_DEPTH) return;

    char child[128], prefix[96];
    if (strcmp(c->base, "/") == 0) snprintf(child, sizeof(child), "/%s", name);
    else                          snprintf(child, sizeof(child), "%s/%s", c->base, name);
    // A last entry's children hang under blank space; anything else continues
    // the vertical line.
    snprintf(prefix, sizeof(prefix), "%s%s", c->prefix, last ? "    " : "│   ");
    tree_walk(child, prefix, c->depth + 1);
}

static void tree_walk(const char *base, const char *prefix, int depth) {
    if (intr_check()) return;        // stop descending, not just printing
    CountCtx n{0};
    storage_walk(base, count_cb, &n);
    if (!n.n) return;
    TreeCtx c{base, prefix, depth, n.n, 0};
    storage_walk(base, tree_print, &c);
}

static int cmd_tree(int argc, char **argv) {
    char path[128];
    if (!resolve(argc >= 2 ? argv[1] : ".", path, sizeof(path))) return 1;
    bool is_dir = false;
    if (!storage_stat(path, &is_dir, nullptr)) { out_err("No such path: %s", path); return 1; }
    out_multi("%s%s%s", C_BLUE, path, C_RESET);
    if (is_dir) tree_walk(path, "", 0);
    return 0;
}

// rename — mv restricted to the same directory, which is what people reach for
// when they only mean to change a name. `rename a.txt b.txt` in /logs must not
// quietly become `/b.txt` because the shell's cwd was somewhere else, so the
// destination is resolved against the SOURCE's directory, not the cwd.
static int cmd_rename(int argc, char **argv) {
    if (argc < 3) { out_multi("Usage: rename <old> <new>"); return 1; }
    if (strchr(argv[2], '/')) {
        out_err("A new name cannot contain '/'. Use mv to move a file.");
        return 1;
    }
    char from[128];
    if (!resolve_change(argv[1], from, sizeof(from))) return 1;
    if (keep_layout(from, "renamed")) return 1;
    char to[128];
    const char *slash = strrchr(from, '/');
    int dirlen = slash ? (int)(slash - from) : 0;
    snprintf(to, sizeof(to), "%.*s/%s", dirlen, from, argv[2]);
    if (!fs_allow_change(to)) return 1;
    if (!storage_rename(from, to)) { out_err("Could not rename %s", from); return 1; }
    return 0;
}

// df — the whole filesystem, v1's diskfree.
static int cmd_df(int, char **) {
    uint32_t total = storage_total_bytes();
    // Asked first, because a failed measurement otherwise prints as a full disk
    // and sends somebody deleting files to fix something deleting cannot fix.
    int err = storage_fs_error();
    if (err) {
        out_multi("  Total : %u KB", (unsigned)(total / 1024));
        out_err("Could not measure the filesystem (littlefs error %d).", err);
        out_multi("  Free space is unknown, so writes are refused until it can be");
        out_multi("  measured. Usually one file is damaged: 'fscheck --scan' names it,");
        out_multi("  and deleting it gives the space back.");
        return 1;
    }
    uint32_t free  = storage_free_bytes();
    uint32_t pct   = storage_used_percent();
    uint32_t used  = total - free;
    out_multi("  Total : %u KB", (unsigned)(total / 1024));
    out_multi("  Used  : %u KB  (%u%%)", (unsigned)(used / 1024),
              (unsigned)(total ? used * 100 / total : 0));
    out_multi("  Free  : %u KB", (unsigned)(free / 1024));
    // Said here rather than discovered at the moment a write fails.
    //
    // The last few per cent of a littlefs are not storage: it needs free blocks
    // to commit metadata, and a filesystem with none left is one that cannot be
    // repaired in place. So writes are refused before that point, and this is
    // where somebody finds out while there is still room to act.
    if (pct >= 98)
        out_err("Full. New files are refused — delete something. "
                "Removing files always works.");
    else if (pct >= 95)
        out_warn("%u%% full. Writes stop at 98%%, which is where littlefs "
                 "needs the remaining blocks for itself.", (unsigned)pct);

    return 0;
}

// du — total bytes under a path, recursing with the same depth cap as tree.
struct DuCtx { const char *base; int depth; uint32_t bytes; uint32_t files; uint32_t dirs; };
static void du_walk(const char *base, int depth, DuCtx *acc);

static void du_cb(void *ctx, const char *name, bool is_dir, uint32_t size) {
    DuCtx *c = (DuCtx *)ctx;
    if (intr_check()) return;
    if (!is_dir) { c->bytes += size; c->files++; return; }
    c->dirs++;
    if (c->depth >= 8) return;
    char child[128];
    if (strcmp(c->base, "/") == 0) snprintf(child, sizeof(child), "/%s", name);
    else snprintf(child, sizeof(child), "%s/%s", c->base, name);
    du_walk(child, c->depth + 1, c);
}

// The accumulator is shared across the recursion; only base/depth change, and
// they are saved and restored so the parent's walk continues correctly.
static void du_walk(const char *base, int depth, DuCtx *acc) {
    if (intr_check()) return;
    const char *save_base = acc->base;
    int save_depth = acc->depth;
    acc->base = base; acc->depth = depth;
    storage_walk(base, du_cb, acc);
    acc->base = save_base; acc->depth = save_depth;
}

// Remove a directory and everything under it.
//
// storage_remove takes a file or an EMPTY directory, so anything that wants to
// clear a tree has to do the walking itself. One entry is taken per pass rather
// than collecting a list, because removing entries while iterating a littlefs
// directory is asking for trouble and a list needs RAM proportional to the
// directory. Quadratic, and it does not matter: this runs once, from a command
// that reboots afterwards.
bool fs_rmtree(const char *path, int depth) {
    // rm -r's own walk, which keeps every name whole. This had its own copy with
    // a 64-byte name and a 128-byte path, so a long-named file under /home
    // survived the factory reset that was meant to remove it.
    (void)depth;
    unsigned removed = 0;
    return rm_at(path, &removed);
}

static int cmd_du(int argc, char **argv) {
    char path[128];
    if (!resolve(argc >= 2 ? argv[1] : ".", path, sizeof(path))) return 1;
    bool is_dir = false; uint32_t size = 0;
    if (!storage_stat(path, &is_dir, &size)) { out_err("'%s' does not exist.", path); return 1; }

    uint32_t total = size;
    if (is_dir) {
        DuCtx c{path, 0, 0, 0, 0};
        du_walk(path, 0, &c);
        total = c.bytes;
    }
    // v1's shape: one line, the size right-aligned in eight columns, then the
    // path. A file and a directory read the same way.
    char human[12];
    fmt_size(total, human, sizeof(human));
    out_multi("  %8s  %s", human, path);
    return 0;
}

void fs_register(void) {
    static const Command cmds[] = {
        {"pwd",    "print the working directory", cmd_pwd,    nullptr},
        {"cd",     "change directory",            cmd_cd,     nullptr},
        {"ls",     "list a directory",            cmd_ls,     nullptr},
        {"cat",    "print a file",                cmd_cat,    nullptr},
        {"mkdir",  "make a directory",            cmd_mkdir,  nullptr},
        {"rm",     "remove files; -r for a whole directory", cmd_rm, nullptr},
        {"mv",     "move a file",                 cmd_mv,     nullptr},
        {"cp",     "copy a file",                 cmd_cp,     nullptr},
        {"rename", "rename in place",             cmd_rename, nullptr},
        {"touch",  "create an empty file",        cmd_touch,  nullptr},
        {"tree",   "recursive listing",           cmd_tree,   nullptr},
        {"df",     "filesystem usage",            cmd_df,     nullptr},
        {"du",     "size of a path",              cmd_du,     nullptr},
    };
    for (const auto &c : cmds) cmd_register(&c);

    // v1's second spellings. Same function, no extra registry slot.
    cmd_alias("ll",     "ls");
    cmd_alias("la",     "ls");
    cmd_alias("dir",    "ls");
    cmd_alias("chdir",  "cd");
    cmd_alias("read",   "cat");
    cmd_alias("open",   "cat");
    cmd_alias("view",   "cat");
    cmd_alias("more",   "cat");
    cmd_alias("less",   "cat");
    cmd_alias("del",    "rm");
    cmd_alias("delete", "rm");
    cmd_alias("rmdir",  "rm");
    cmd_alias("move",   "mv");
    cmd_alias("copy",   "cp");
    cmd_alias("ren",    "rename");
    cmd_alias("write",  "touch");
}
