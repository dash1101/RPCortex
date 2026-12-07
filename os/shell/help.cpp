// help — the front door.
//
//   help                  the topics, a few key commands each, on one screen
//   help <topic>          that topic's commands, with their one-line help
//   help <command>        usage, what it does, examples, who may run it, related
//   help <word>           anything else is a search: `help paging` finds swap
//   help -s <word>        search on purpose; `apropos <word>` is the same
//   help -a | help all    every command, by topic, then the other names
//
// WHERE THE TEXT LIVES. The one-line description is the command's own help line
// (Command.help, given where it registers), so there is one copy of it and a
// package's commands have one too. What a line has no room for is in kDb below:
// which topic, the words someone might search with instead of its name, its
// forms, a sentence or two, examples and related commands. kDb is one const
// string, so it sits in flash with no pointer per record and nothing in RAM; a
// lookup walks it, which for about 120 records is nothing next to printing the
// answer. Commands whose usage used to be printed by their own code (wifi, pkg,
// update...) print it from here with help_usage, so the two cannot drift.
//
// Pages are drawn from the live registry, not from kDb: a command this image
// does not have is not listed, and a package's commands appear under apps. A
// built-in with no record shows up under apps rather than vanishing, and
// os/host/help_test.cpp fails the build on one.
//
// RPC_HELP_DETAIL (os/CMakeLists.txt) keeps the longer descriptions, the
// examples and the related commands. It is off on the RP2040 images, whose
// firmware slots have the least room: those get the overview, the topics,
// search, typo correction, each command's forms and who may run it.

#include "help.h"
#include "command.h"
#include "out.h"
#include "perms.h"
#include "sandbox.h"
#include "sysapps.h"

#include <stdio.h>
#include <string.h>

#ifndef RPC_HELP_DETAIL
#define RPC_HELP_DETAIL 1
#endif

// apps.cpp: the commands of installed packages, noted while they are not loaded.
bool apps_demand_at(uint32_t i, const char **cmd, const char **help, const char **pkg);

#define HW 80          // what every line must fit: an 80-column terminal

// --- topics ------------------------------------------------------------------

struct Topic {
    char        id;        // the letter a record in kDb names
    const char *key;       // what you type after `help`
    const char *title;
    const char *also;      // other words that reach it, v1's category names included
    const char *keys;      // the few commands the overview shows
    const char *note;      // printed under the topic's list; tabs make it a table
};

static const Topic kTopics[] = {
    {'f', "files", "Files and text", "file filesystem folder folders dirs text",
     "ls cd cat edit cp mv rm mkdir find grep tree df download",
     nullptr},
    {'m', "memory", "Memory", "ram mem heap",
     "meminfo swap freeup",
     "Memory can be free and still too broken up for one big piece: 'meminfo -v' "
     "shows the largest block. 'swap' lends packages more than the RAM holds."},
    {'s', "system", "System", "sys board clock",
     "sysinfo ver uptime date settings update reboot power tips",
     nullptr},
    {'t', "tasks", "Tasks and automation", "jobs automation schedule processes",
     "ps kill bg watch startup task service script",
     "Tasks are cooperative: a kill lands at the task's next yield point, never "
     "part-way through a write."},
    {'n', "network", "Network and web", "web internet online wireless networking",
     "wifi net ping nslookup ntp ssh wget curl lanscan network",
     "An SSID with spaces needs no quotes: wifi connect my home network"},
    {'p', "packages", "Packages", "package pkgs software install",
     "pkg apps run unload stock",
     "Packages come from the repository: 'pkg search', then 'sudo pkg install <name>'."},
    {'u', "users", "Users and security", "user accounts account security login",
     "whoami users mkacct passwd sudo logout autonomy",
     "sudo runs one command that changes the system, with your password. "
     "'sudo -l' lists what needs it."},
    {'d', "devices", "Devices and hardware", "hardware device peripherals usb gpio",
     "sd bt btaudio hid nfc subghz lora ibutton",
     nullptr},
    {'r', "recovery", "Diagnostics and recovery", "diagnostics debug repair rescue troubleshoot",
     "diag logdump fscheck safeboot regreset factoryreset",
     "In this order: safeboot, fscheck and 'update rollback' cost nothing, regreset "
     "costs your settings, factoryreset costs everything. If none of them reaches a "
     "prompt, hold BOOTSEL and flash the firmware again."},
    {'h', "shell", "The shell", "misc syntax pipes terminal console",
     "help alias history clear which echo",
     "a ; b\tb after a\na && b\tb if a worked\na || b\tb if a failed\na | b\ta's output into b\n"
     "a > f\tinto a file (>> adds to it)\n\"two words\"\tone argument"},
    {'a', "apps", "Apps", "fun games app programs wasm webassembly",
     "fetch",
     nullptr},
};
#define N_TOPICS (sizeof(kTopics) / sizeof(kTopics[0]))

// --- the records ---------------------------------------------------------------
//
// H(name, topic, words, usage, about, examples, see)
//
//   topic     one of the letters above
//   words     what someone might search with instead of the name: synonyms,
//             other systems' names for it. Lowercase, space-separated, and not
//             the words its help line or its other names already have.
//   usage     one form per line ('\n'); a tab separates a form from what it does
//   about     a sentence or two, only where the help line is not enough
//   examples  as usage
//   see       related commands, space-separated; ones this image lacks are skipped
//
// The last three are compiled in only with RPC_HELP_DETAIL.
//
// A record for a command this image does not have costs only its bytes: nothing
// lists it. `tabs` and `iostat` have theirs before their commands land.
#define F_ "\x1f"
#define R_ "\x1e"
#if RPC_HELP_DETAIL
#define DT(x) x
#else
#define DT(x) ""
#endif
#define H(name, topic, words, usage, about, eg, see) \
    name F_ topic F_ words F_ usage F_ DT(about) F_ DT(eg) F_ DT(see) R_

enum { F_NAME, F_TOPIC, F_WORDS, F_USAGE, F_ABOUT, F_EG, F_SEE };

#if RPC_HELP_PACKED
// Packed at build time (tools_helppack.py): the records exactly as below, deflated.
// Unpacked into the heap while a help call runs and freed when the last one ends.
// On the Pico W that is about 5 KB of firmware slot for about 10 KB of heap held
// for the length of one command.
#include "help_db_packed.h"
#include "lock.h"
#include "uzlib.h"
#include <stdlib.h>

static RpcLock  g_db_lock;
static char    *g_db;            // the unpacked records, shared: nothing writes them
static unsigned g_db_refs;

static char *db_unpack(void) {
    char *b = (char *)malloc(kDbPacked_len + 1);
    if (!b) return nullptr;
    uzlib_uncomp_t d;
    uzlib_uncompress_init(&d, nullptr, 0);         // the output is one buffer: no ring
    d.source = kDbPacked;
    d.source_limit = kDbPacked + sizeof(kDbPacked);
    d.source_read_cb = nullptr;
    d.dest_start = d.dest = (unsigned char *)b;
    d.dest_limit = d.dest + kDbPacked_len;
    int r = uzlib_uncompress(&d);
    if (r < 0 || d.dest != d.dest_limit) { free(b); return nullptr; }
    b[kDbPacked_len] = 0;
    return b;
}

static bool db_hold(void) {
    lock_acquire(&g_db_lock);
    if (!g_db) g_db = db_unpack();
    bool ok = g_db != nullptr;
    if (ok) g_db_refs++;
    lock_release(&g_db_lock);
    return ok;
}

static void db_drop(void) {
    lock_acquire(&g_db_lock);
    if (g_db_refs && --g_db_refs == 0) { free(g_db); g_db = nullptr; }
    lock_release(&g_db_lock);
}

// The records, or none when they could not be unpacked: help still lists every
// command with its help line, from the registry.
static const char *db(void) { return g_db ? g_db : ""; }
#else
static const char kDb[] =
#include "help_db.inc"
;
static bool db_hold(void) { return true; }
static void db_drop(void) {}
static const char *db(void) { return kDb; }
#endif

// One per public entry point: the records are there for as long as it lives.
struct DbHold {
    bool ok;
    DbHold() : ok(db_hold()) {}
    ~DbHold() { if (ok) db_drop(); }
};

#undef H
#undef DT
#undef F_
#undef R_

// --- reading kDb ---------------------------------------------------------------

struct Field { const char *p; unsigned n; };

static const char *rec_find(const char *name) {
    size_t n = strlen(name);
    for (const char *p = db(); *p; ) {
        if (!strncmp(p, name, n) && p[n] == '\x1f') return p;
        p = strchr(p, '\x1e');
        if (!p) break;
        p++;
    }
    return nullptr;
}

static Field field(const char *rec, int i) {
    const char *p = rec;
    for (int k = 0; k < i; k++) { while (*p != '\x1f') p++; p++; }
    const char *e = p;
    while (*e != '\x1f' && *e != '\x1e') e++;
    return {p, (unsigned)(e - p)};
}

static char rec_topic(const char *rec) { return rec ? field(rec, F_TOPIC).p[0] : 'a'; }

static const Topic *topic_by_id(char id) {
    for (unsigned i = 0; i < N_TOPICS; i++) if (kTopics[i].id == id) return &kTopics[i];
    return &kTopics[N_TOPICS - 1];
}

// --- text matching ---------------------------------------------------------------

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

// Is `w` in p[0..n), ignoring case?
static bool has_ci(const char *p, unsigned n, const char *w) {
    unsigned wl = (unsigned)strlen(w);
    if (!wl || wl > n) return false;
    for (unsigned i = 0; i + wl <= n; i++) {
        unsigned j = 0;
        while (j < wl && lower(p[i + j]) == lower(w[j])) j++;
        if (j == wl) return true;
    }
    return false;
}

static bool alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// 2 when `w` is one of the words of p[0..n), 1 when one starts with it (three
// letters at least), 0 when neither. Anything but a letter or digit separates.
static int in_words(const char *p, unsigned n, const char *w) {
    unsigned wl = (unsigned)strlen(w);
    int best = 0;
    for (unsigned i = 0; i < n; ) {
        while (i < n && !alnum(p[i])) i++;
        unsigned s = i;
        while (i < n && alnum(p[i])) i++;
        unsigned l = i - s;
        if (!l || l < wl) continue;
        unsigned j = 0;
        while (j < wl && lower(p[s + j]) == lower(w[j])) j++;
        if (j < wl) continue;
        if (l == wl) return 2;
        if (wl >= 3) best = 1;
    }
    return best;
}

// Optimal string alignment distance, giving up past `max`: a swapped pair of
// letters (pign) is one edit, as a person typing makes it.
static int distance(const char *a, const char *b, int max) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (la > 24 || lb > 24) return max + 1;
    if (la - lb > max || lb - la > max) return max + 1;
    int r0[25], r1[25], r2[25];
    int *pp = r0, *p = r1, *c = r2;
    for (int j = 0; j <= lb; j++) p[j] = j;
    for (int i = 1; i <= la; i++) {
        c[0] = i;
        int lo = c[0];
        for (int j = 1; j <= lb; j++) {
            int cost = lower(a[i - 1]) == lower(b[j - 1]) ? 0 : 1;
            int v = p[j] + 1;
            if (c[j - 1] + 1 < v) v = c[j - 1] + 1;
            if (p[j - 1] + cost < v) v = p[j - 1] + cost;
            if (i > 1 && j > 1 && lower(a[i - 1]) == lower(b[j - 2]) &&
                lower(a[i - 2]) == lower(b[j - 1]) && pp[j - 2] + 1 < v)
                v = pp[j - 2] + 1;
            c[j] = v;
            if (v < lo) lo = v;
        }
        if (lo > max) return max + 1;
        int *t = pp; pp = p; p = c; c = t;
    }
    return p[lb];
}

// --- what this image has -----------------------------------------------------------

static bool hidden(const Command *c) { return !c || !c->name || c->name[0] == '_'; }

// A package command noted while its package is not loaded.
static bool demand_find(const char *cmd, const char **help, const char **pkg) {
    const char *c, *h, *p;
    for (uint32_t i = 0; apps_demand_at(i, &c, &h, &p); i++) {
        if (strcmp(c, cmd)) continue;
        if (help) *help = h;
        if (pkg)  *pkg = p;
        return true;
    }
    return false;
}

static bool exists(const char *name) {
    const Command *c = cmd_resolve(name);
    return (c && !hidden(c)) || demand_find(name, nullptr, nullptr);
}

// Every package command once: the noted ones, then any loaded one not noted.
// `fn` gets the command, its help line, its package (nullptr if not known).
typedef void (*PkgCmdFn)(const char *cmd, const char *help, const char *pkg, void *ctx);
// Not the system commands (core/sysapps.h): they are the OS's own, listed under
// their topics as the built-ins are.
static void each_pkg_cmd(PkgCmdFn fn, void *ctx) {
    const char *c, *h, *p;
    for (uint32_t i = 0; apps_demand_at(i, &c, &h, &p); i++)
        if (!sysapps_cmd(c)) fn(c, h, p, ctx);
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *k = cmd_at(i);
        if (hidden(k) || !k->owner || demand_find(k->name, nullptr, nullptr) || sysapps_cmd(k->name)) continue;
        fn(k->name, k->help, nullptr, ctx);
    }
}

// A built-in registered under a second name with the same function and help
// line (nano, vi and vim are edit): the first of them, or nullptr. Listed as
// another name for it rather than as a row of its own.
static const Command *twin_of(const Command *c) {
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *k = cmd_at(i);
        if (!k || k == c) return nullptr;
        if (!k->owner && k->fn == c->fn && k->help && c->help && !strcmp(k->help, c->help)) return k;
    }
    return nullptr;
}

static bool is_wasm_app(const char *cmd, const char *pkg) {
    return pkg && !strcmp(pkg, "wasm") && strcmp(cmd, "wasm");
}

// --- drawing ---------------------------------------------------------------------

// One listing row: name, its help line cut to fit, and an optional tag after.
static void row(const char *name, const char *help, const char *tag) {
    if (!help) help = "";
    if (!tag) tag = "";
    int nw = (int)strlen(name);
    if (nw < 12) nw = 12;
    int avail = HW - 3 - nw - (int)strlen(tag);
    if (avail < 8) avail = 8;
    if ((int)strlen(help) > avail)
        out_multi("  %s%-12s%s %.*s...%s%s%s", C_CYAN, name, C_RESET, avail - 3, help, C_GRAY, tag, C_RESET);
    else
        out_multi("  %s%-12s%s %s%s%s%s", C_CYAN, name, C_RESET, help, C_GRAY, tag, C_RESET);
}

// Words of p[0..n) filled to the width at `indent`; '\n' starts a new line.
static void wrap(const char *p, unsigned n, int indent) {
    char line[HW + 1];
    int len = 0;
    const int width = HW - 2;
    unsigned i = 0;
    while (i < n) {
        if (p[i] == '\n' || p[i] == ' ') {
            if (p[i] == '\n' && len) { line[len] = 0; out_multi("%s", line); len = 0; }
            i++;
            continue;
        }
        unsigned s = i;
        while (i < n && p[i] != ' ' && p[i] != '\n') i++;
        int wl = (int)(i - s);
        if (len && len + 1 + wl > width) { line[len] = 0; out_multi("%s", line); len = 0; }
        if (!len) { memset(line, ' ', (size_t)indent); len = indent; }
        else line[len++] = ' ';
        if (wl > HW - len) wl = HW - len;
        memcpy(line + len, p + s, (size_t)wl);
        len += wl;
    }
    if (len) { line[len] = 0; out_multi("%s", line); }
}

// Usage-shaped lines: "form<TAB>what it does", the second part lined up.
static void forms(Field f, bool gray) {
    unsigned col = 0;
    for (unsigned i = 0; i < f.n; i++) {
        unsigned s = i, tab = 0;
        while (i < f.n && f.p[i] != '\n') { if (f.p[i] == '\t' && !tab) tab = i; i++; }
        if (tab && tab - s > col) col = tab - s;
    }
    if (col > 34) col = 34;
    const char *g = gray ? C_GRAY : "", *r = gray ? C_RESET : "";
    for (unsigned i = 0; i < f.n; i++) {
        unsigned s = i, tab = 0;
        while (i < f.n && f.p[i] != '\n') { if (f.p[i] == '\t' && !tab) tab = i; i++; }
        int fl = (int)((tab ? tab : i) - s);
        if (!tab) { out_multi("  %.*s", fl, f.p + s); continue; }
        int dl = (int)(i - tab - 1);
        const char *d = f.p + tab + 1;
        if (fl > (int)col) {
            out_multi("  %.*s", fl, f.p + s);
            out_multi("  %*s  %s%.*s%s", (int)col, "", g, dl, d, r);
        } else {
            out_multi("  %-*.*s  %s%.*s%s", (int)col, fl, f.p + s, g, dl, d, r);
        }
    }
}

// The names in a space-separated list that this image has, joined by `sep`
// into `out` and cut with " ..." to fit `cap`. Returns how many were kept.
static int existing(const char *p, unsigned n, const char *sep, char *out, unsigned cap) {
    unsigned o = 0;
    int kept = 0;
    out[0] = 0;
    for (unsigned i = 0; i < n; ) {
        while (i < n && p[i] == ' ') i++;
        unsigned s = i;
        while (i < n && p[i] != ' ') i++;
        char w[24];
        unsigned l = i - s;
        if (!l || l >= sizeof(w)) continue;
        memcpy(w, p + s, l);
        w[l] = 0;
        if (!exists(w)) continue;
        unsigned need = (o ? (unsigned)strlen(sep) : 0) + l;
        if (o + need + 4 >= cap) { strcpy(out + o, " ..."); return kept; }
        o += (unsigned)snprintf(out + o, cap - o, "%s%s", o ? sep : "", w);
        kept++;
    }
    return kept;
}

// --- the pages -------------------------------------------------------------------

static void overview(void) {
    out_info("Help, by topic. After 'help', type a topic, a command or any word.");
    const unsigned room = HW - 2 - 10 - 1;
    char keys[HW];
    for (unsigned i = 0; i < N_TOPICS; i++) {
        const Topic *t = &kTopics[i];
        existing(t->keys, (unsigned)strlen(t->keys), " ", keys, room);
        if (t->id == 'a') {
            // What is installed, which no table can know.
            struct Ctx { char *out; unsigned cap; unsigned o; bool full; };
            Ctx x{keys, room, (unsigned)strlen(keys), false};
            each_pkg_cmd([](const char *c, const char *, const char *pkg, void *v) {
                Ctx *k = (Ctx *)v;
                if (k->full || (pkg && !strcmp(pkg, "wasm") && !strcmp(c, "wasm"))) return;
                unsigned l = (unsigned)strlen(c);
                if (k->o + 1 + l + 4 >= k->cap) {
                    strcpy(k->out + k->o, " ...");
                    k->full = true;
                    return;
                }
                k->o += (unsigned)snprintf(k->out + k->o, k->cap - k->o, "%s%s", k->o ? " " : "", c);
            }, &x);
        }
        out_multi("  %s%-10s%s %s", C_CYAN, t->key, C_RESET, keys);
    }
    out_blank();
    out_multi("  %shelp <topic>%s     its commands           %shelp <command>%s  one in full",
              C_CYAN, C_RESET, C_CYAN, C_RESET);
    out_multi("  %shelp <word>%s      search: help paging    %shelp -a%s        every command",
              C_CYAN, C_RESET, C_CYAN, C_RESET);
}

// A topic's built-ins in kDb's order, which puts the everyday ones first; for
// apps, then any built-in with no record, and the packages' commands.
static void topic_rows(const Topic *t) {
    for (const char *p = db(); *p; ) {
        Field n = field(p, F_NAME);
        char name[24];
        if (field(p, F_TOPIC).p[0] == t->id && n.n < sizeof(name)) {
            memcpy(name, n.p, n.n);
            name[n.n] = 0;
            const Command *c = cmd_find(name);
            const SysCmd *s = sysapps_cmd(name);
            if (c && !c->owner && !twin_of(c)) row(c->name, c->help, nullptr);
            else if (s && exists(name))     row(s->cmd, s->help, nullptr);
        }
        p = strchr(p, '\x1e');
        if (!p) break;
        p++;
    }
    if (t->id != 'a') return;
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *c = cmd_at(i);
        if (!hidden(c) && !c->owner && !rec_find(c->name)) row(c->name, c->help, nullptr);
    }
    // Package commands, then WebAssembly apps (the commands of the 'wasm' package).
    for (int pass = 0; pass < 2; pass++) {
        struct Ctx { int pass; bool said; };
        Ctx x{pass, false};
        each_pkg_cmd([](const char *c, const char *h, const char *pkg, void *v) {
            Ctx *k = (Ctx *)v;
            bool wasm_app = is_wasm_app(c, pkg);
            if (wasm_app != (k->pass == 1)) return;
            if (!k->said) {
                out_multi("  %s%s%s", C_GRAY,
                          k->pass ? "WebAssembly apps:" : "From packages (each loads when used):", C_RESET);
                k->said = true;
            }
            char tag[28] = "";
            if (pkg && strcmp(pkg, c) && !wasm_app) snprintf(tag, sizeof(tag), "  (%s)", pkg);
            row(c, h, tag);
        }, &x);
    }
}

static void topic_page(const Topic *t, const char *typed) {
    out_info("%s", t->title);
    topic_rows(t);
    if (t->note) {
        out_blank();
        Field n{t->note, (unsigned)strlen(t->note)};
        if (strchr(t->note, '\t')) forms(n, false);
        else wrap(n.p, n.n, 2);
    }
    // What a package may do, on the boards where the answer is "everything".
    // Only there: a warning printed where it does not apply teaches people to
    // skip warnings.
    if (t->id == 'p' && !sandbox_supported()) {
        out_multi("  On this board a package runs with the OS's own privileges: install");
        out_multi("  only packages you trust. 'mpu' has the detail.");
    }
    if (typed && exists(typed))
        out_multi("  '%s' is a command too: 'man %s' is its page.", typed, typed);
}

static const Topic *find_topic(const char *w) {
    for (unsigned i = 0; i < N_TOPICS; i++) {
        const Topic *t = &kTopics[i];
        if (!strcmp(w, t->key) || in_words(t->also, (unsigned)strlen(t->also), w) == 2) return t;
    }
    return nullptr;
}

// Who may run it, from the level and forms the command registered with.
static void who_may(const Command *c) {
    const char *ft = perms_forms_text(c->forms);
    char line[200];
    if (c->level == LEVEL_SYSTEM)     snprintf(line, sizeof(line), "Needs sudo.");
    else if (c->level == LEVEL_ADMIN) snprintf(line, sizeof(line), "Admin accounts only%s%s%s",
                                               ft ? "; with sudo: " : ".", ft ? ft : "", ft ? "." : "");
    else if (ft)                      snprintf(line, sizeof(line), "Needs sudo: %s.", ft);
    else return;
    wrap(line, (unsigned)strlen(line), 2);
}

static void head_line(const char *name, const char *help) {
    if (!help || !help[0]) { out_info("%s", name); return; }
    if (4 + strlen(name) + 3 + strlen(help) <= HW) { out_info("%s - %s", name, help); return; }
    out_info("%s", name);
    wrap(help, (unsigned)strlen(help), 2);
}

static void detail_tail(const char *name, const char *rec) {
    // The other names that reach it.
    char line[HW + 1];
    unsigned o = 0;
    for (uint32_t i = 0; i < cmd_alias_count() + cmd_count(); i++) {
        const char *other = nullptr;
        if (i < cmd_alias_count()) {
            const Alias *a = cmd_alias_at(i);
            if (a && !strcmp(a->target, name)) other = a->name;
        } else {
            const Command *k = cmd_at(i - cmd_alias_count());
            const Command *t = k ? twin_of(k) : nullptr;
            if (t && !strcmp(t->name, name)) other = k->name;
        }
        if (!other) continue;
        if (o + strlen(other) + 2 > HW - 20) break;
        o += (unsigned)snprintf(line + o, sizeof(line) - o, "%s%s", o ? ", " : "", other);
    }
    if (o) out_multi("  Also typed as: %s", line);
    if (rec) {
        Field s = field(rec, F_SEE);
        char see[HW];
        if (s.n && existing(s.p, s.n, ", ", see, HW - 14)) out_multi("  See also: %s", see);
    }
    const Topic *t = topic_by_id(rec_topic(rec));
    out_multi("  Topic: %s%s%s ('help %s' for the rest)", C_CYAN, t->key, C_RESET, t->key);
}

static void detail_builtin(const Command *c, const char *typed) {
    if (typed && strcmp(typed, c->name)) out_info("'%s' is another name for %s.", typed, c->name);
    head_line(c->name, c->help);
    const char *rec = rec_find(c->name);
    if (rec) {
        Field u = field(rec, F_USAGE), a = field(rec, F_ABOUT), e = field(rec, F_EG);
        if (a.n) wrap(a.p, a.n, 2);
        if (u.n) { out_multi("Usage:"); forms(u, false); }
        if (e.n) { out_multi("Examples:"); forms(e, true); }
    }
    who_may(c);
    detail_tail(c->name, rec);
}

static void detail_pkg(const char *cmd, const char *help, const char *pkg) {
    head_line(cmd, help);
    if (is_wasm_app(cmd, pkg)) out_multi("  A WebAssembly app, run by the 'wasm' package.");
    else if (pkg)              out_multi("  From the package '%s', which loads when it is used.", pkg);
    else                       out_multi("  From a package that is loaded now.");
    out_multi("  Topic: %sapps%s ('help apps' for the rest)", C_CYAN, C_RESET);
}

// A system command's page (core/sysapps.h): a built-in's, with the level and
// forms the firmware gives it, whether or not its package is installed, and
// where it comes from.
static bool detail_sys(const char *name) {
    const char *t = cmd_alias_target(name);
    const SysCmd *s = sysapps_cmd(t ? t : name);
    if (!s) return false;
    Command k;
    k.name = s->cmd; k.help = s->help; k.fn = nullptr; k.owner = nullptr;
    k.level = (CmdLevel)s->level; k.forms = s->forms;
    detail_builtin(&k, name);
    if (exists(s->cmd)) out_multi("  %sPart of the OS, in the system package '%s', loaded when it is used.%s",
                                  C_GRAY, s->pkg, C_RESET);
    else out_multi("  Part of the OS, in the system package '%s', which is not installed here:"
                   " 'update system'.", s->pkg);
    return true;
}

// The page for `name` if it is a command of any kind. False if it is not.
static bool detail(const char *name) {
    if (detail_sys(name)) return true;
    const Command *c = cmd_resolve(name);
    if (c && !hidden(c)) {
        if (!c->owner) { detail_builtin(c, name); return true; }
        const char *pkg = nullptr;
        demand_find(c->name, nullptr, &pkg);
        detail_pkg(c->name, c->help, pkg);
        return true;
    }
    const char *h, *p;
    if (demand_find(name, &h, &p)) { detail_pkg(name, h, p); return true; }
    return false;
}

// --- search ------------------------------------------------------------------------

// How well a command matches `w`: 5 its name; 4 another name for it, or a
// word of its search words or its help line; 3 part of its name, or the start
// of one of those words; 2 inside its help line; 1 in its longer description.
// 0 is no match. A word already in the help line is not repeated in kDb.
static int score(const char *name, const char *help, const char *w) {
    if (!strcmp(name, w)) return 5;
    for (uint32_t i = 0; i < cmd_alias_count(); i++) {
        const Alias *a = cmd_alias_at(i);
        if (a && !strcmp(a->target, name) && !strcmp(a->name, w)) return 4;
    }
    if (!help) help = "";
    const char *rec = rec_find(name);
    Field k = rec ? field(rec, F_WORDS) : Field{"", 0};
    int m = in_words(k.p, k.n, w), mh = in_words(help, (unsigned)strlen(help), w);
    if (m == 2 || mh == 2) return 4;
    unsigned wl = (unsigned)strlen(w);
    if (m || mh || (wl >= 2 && has_ci(name, (unsigned)strlen(name), w))) return 3;
    if (wl >= 3 && has_ci(help, (unsigned)strlen(help), w)) return 2;
    if (wl >= 4 && rec) {
        Field a = field(rec, F_ABOUT);
        if (has_ci(a.p, a.n, w)) return 1;
    }
    return 0;
}

struct Hits { const char *w; int want; int n; const char *first; bool print; };

static void hit(Hits *h, const char *name, const char *help, const char *pkg) {
    if (score(name, help, h->w) != h->want) return;
    if (!h->n) h->first = name;
    h->n++;
    if (!h->print) return;
    char tag[28] = "";
    if (pkg && pkg[0] && strcmp(pkg, name)) snprintf(tag, sizeof(tag), "  (%s)", pkg);
    row(name, help, tag);
}

// Every match, best first; printed, or only counted. `first` gets the best one.
static int search(const char *w, bool print, const char **first) {
    int total = 0;
    for (int want = 5; want >= 1; want--) {
        Hits h{w, want, 0, nullptr, print};
        for (uint32_t i = 0; i < cmd_count(); i++) {
            const Command *c = cmd_at(i);
            if (hidden(c) || c->owner) continue;
            hit(&h, c->name, c->help, nullptr);
        }
        each_pkg_cmd([](const char *c, const char *hl, const char *pkg, void *v) {
            hit((Hits *)v, c, hl, pkg);
        }, &h);
        if (h.n && first && !*first) *first = h.first;
        total += h.n;
    }
    return total;
}

// Names a typo away from `w`: commands, other names, package commands, topics.
// Up to three of the closest go into `out`; returns how many.
static int near(const char *w, char *out, unsigned cap) {
    const int max = strlen(w) <= 4 ? 1 : 2;
    int best = max + 1, n = 0;
    unsigned o = 0;
    out[0] = 0;
    // Twice: once to find the closest distance, once to list everything at it.
    for (int pass = 0; pass < 2; pass++) {
        auto consider = [&](const char *name) {
            if (!name || name[0] == '_' || !strcmp(name, w)) return;
            int d = distance(w, name, max);
            if (pass == 0) { if (d < best) best = d; return; }
            if (d != best || n >= 3 || o + strlen(name) + 3 >= cap) return;
            for (const char *q = out; (q = strstr(q, name)) != nullptr; q++)   // once each
                if ((q == out || q[-1] == ' ') && (q[strlen(name)] == ',' || !q[strlen(name)])) return;
            o += (unsigned)snprintf(out + o, cap - o, "%s%s", o ? ", " : "", name);
            n++;
        };
        for (uint32_t i = 0; i < cmd_count(); i++) { const Command *c = cmd_at(i); if (c) consider(c->name); }
        for (uint32_t i = 0; i < cmd_alias_count(); i++) { const Alias *a = cmd_alias_at(i); if (a) consider(a->name); }
        const char *c, *h, *p;
        for (uint32_t i = 0; apps_demand_at(i, &c, &h, &p); i++) consider(c);
        for (unsigned i = 0; i < N_TOPICS; i++) consider(kTopics[i].key);
        if (best > max) return 0;
    }
    return n;
}

static int do_search(const char *w, bool fallback) {
    const char *first = nullptr;
    int n = search(w, false, &first);
    if (n == 1 && fallback) {
        out_info("'%s' is about %s:", w, first);
        detail(first);
        return 0;
    }
    if (n) {
        out_info("Commands for '%s':", w);
        search(w, true, nullptr);
        const Topic *t = find_topic(w);
        if (t) out_multi("  And the topic: help %s", t->key);
        return 0;
    }
    char sug[64];
    if (near(w, sug, sizeof(sug))) out_warn("Nothing about '%s'. Did you mean %s?", w, sug);
    else out_warn("Nothing about '%s'. 'help' has the topics; 'help -a' lists everything.", w);
    return 1;
}

// --- help -a -------------------------------------------------------------------

static void all(void) {
    for (unsigned i = 0; i < N_TOPICS; i++) {
        out_info("%s", kTopics[i].title);
        topic_rows(&kTopics[i]);
    }
    out_info("Other names");
    char line[HW + 1];
    unsigned o = 0;
    for (uint32_t i = 0; i < cmd_alias_count() + cmd_count(); i++) {
        const char *n = nullptr, *t = nullptr;
        if (i < cmd_alias_count()) {
            const Alias *a = cmd_alias_at(i);
            if (a) { n = a->name; t = a->target; }
        } else {
            const Command *k = cmd_at(i - cmd_alias_count());
            const Command *tw = k ? twin_of(k) : nullptr;
            if (tw) { n = k->name; t = tw->name; }
        }
        if (!n) continue;
        unsigned l = (unsigned)(strlen(n) + 1 + strlen(t));
        if (o && o + 2 + l > HW - 2) { out_multi("%s", line); o = 0; }
        o += (unsigned)snprintf(line + o, sizeof(line) - o, "  %s=%s", n, t);
    }
    if (o) out_multi("%s", line);
}

// --- the command -------------------------------------------------------------------

static int cmd_help(int argc, char **argv) {
    DbHold hold;
    if (!hold.ok) out_warn("Not enough memory for the full help pages; the command list follows.");
    bool apropos = !strcmp(argv[0], "apropos");
    bool man = !strcmp(argv[0], "man");
    if (argc < 2) {
        if (apropos) { out_multi("Usage: apropos <word>   commands about a word"); return 1; }
        overview();
        return 0;
    }
    const char *w = argv[1];
    if (!strcmp(w, "-a") || !strcmp(w, "all") || !strcmp(w, "--all")) { all(); return 0; }
    if (apropos || !strcmp(w, "-s") || !strcmp(w, "-k")) {
        const char *q = apropos ? w : (argc >= 3 ? argv[2] : nullptr);
        if (!q) { out_multi("Usage: help -s <word>   commands about a word"); return 1; }
        return do_search(q, false);
    }
    // `help x` is the topic when x is a topic's own name and a command too;
    // `man x` is the command. A topic's other words (jobs, wasm) give way to a
    // command or another name that is spelt the same.
    const Topic *t = find_topic(w);
    if (t && !man && (!strcmp(w, t->key) || !exists(w))) { topic_page(t, w); return 0; }
    if (detail(w)) return 0;
    if (t) { topic_page(t, nullptr); return 0; }
    return do_search(w, true);
}

bool help_usage(const char *name) {
    DbHold hold;
    const char *rec = rec_find(name);
    if (!rec) return false;
    Field u = field(rec, F_USAGE);
    if (!u.n) return false;
    out_multi("Usage:");
    forms(u, false);
    return true;
}

void help_suggest(const char *word) {
    if (!word || !word[0]) return;
    DbHold hold;
    char sug[64];
    if (near(word, sug, sizeof(sug))) out_multi("  Did you mean %s?", sug);
}

void help_register(void) {
    static const Command c{"help", "find a command: help <topic | command | word>", cmd_help, nullptr};
    cmd_register(&c);
    cmd_alias("man", "help");
    cmd_alias("?",   "help");
    cmd_alias("apropos", "help");
}
