// help: every command has a topic and a page that fits, and search finds what
// people actually type.
//
// The registry here is the device's own, read out of the shell's sources: every
// Command a .cpp under shell/ or esp32/ registers, with its help line, level and
// forms, and every alias. So "every built-in has a topic" is checked against the
// commands that exist, not against a list somebody has to remember to update,
// and a record in help's table for a command that is gone fails too.
//
// shell/help.cpp is INCLUDED, as the package tests include theirs: its table and
// lookups are static, and they are what this is about. help_nodetail_test runs
// all of it again built as the RP2040 images are (RPC_HELP_DETAIL=0).
//
// Every page is printed to a file through the real output layer and read back
// with the colour codes taken out, so "fits in 80 columns" is measured on what a
// terminal would get, the "[:] " tags included.

#include "../shell/help.cpp"
#include "sysapps.h"

#include <ctype.h>
#include <stdlib.h>
#include <unistd.h>
#include <algorithm>
#include <dirent.h>
#include <string>
#include <vector>

static int checks = 0, fails = 0;
static void ck(bool c, const std::string &m) {
    checks++;
    if (!c) { fails++; printf("  FAIL: %s\n", m.c_str()); }
}

// users.cpp (which perms.cpp needs) salts with it; nothing here makes an account.
extern "C" uint32_t rpc_rand32(void) { return 4; }

// --- the packages' side: what apps.cpp would have noted --------------------------

struct Demand { const char *cmd, *help, *pkg; };
static const Demand kDemand[] = {
    {"greet",  "say hello", "greet"},
    {"browse", "read web pages as text, a page at a time", "browse"},
    {"websearch", "search the web from the shell, one result per line, with a long help line that will not fit", "websearch"},
    {"wasm",   "run WebAssembly apps (wasm run|check|info|list)", "wasm"},
    {"hello",  "a WebAssembly app", "wasm"},
};
// Then the system packages' commands, as the device notes them at boot from the
// firmware's table when their packages are installed (core/sysapps.h).
bool apps_demand_at(uint32_t i, const char **cmd, const char **help, const char **pkg) {
    uint32_t nd = sizeof(kDemand) / sizeof(kDemand[0]), ns = 0;
    const SysCmd *s = sysapps_table(&ns);
    if (i < nd) {
        if (cmd)  *cmd = kDemand[i].cmd;
        if (help) *help = kDemand[i].help;
        if (pkg)  *pkg = kDemand[i].pkg;
        return true;
    }
    i -= nd;
    if (i >= ns) return false;
    if (cmd)  *cmd = s[i].cmd;
    if (help) *help = s[i].help;
    if (pkg)  *pkg = s[i].pkg;
    return true;
}

// --- the registry, from the sources ------------------------------------------------

static std::string slurp(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return "";
    std::string s;
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0) s.append(b, n);
    fclose(f);
    return s;
}

// The string literal at s[i] (a '"'), adjacent ones joined, escapes kept as
// written except \" and \\. i is left after it.
static std::string literal(const std::string &s, size_t &i) {
    std::string out;
    while (i < s.size() && s[i] == '"') {
        i++;
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\' && i + 1 < s.size()) { out += s[i + 1]; i += 2; continue; }
            out += s[i++];
        }
        i++;
        size_t j = i;
        while (j < s.size() && (s[j] == ' ' || s[j] == '\n' || s[j] == '\t')) j++;
        if (j < s.size() && s[j] == '"') i = j;
    }
    return out;
}

struct Src { std::string name, help, file; CmdLevel level; uint8_t forms; };
static std::vector<Src> g_src;
static std::vector<std::pair<std::string, std::string>> g_aliases;

static const struct { const char *tok; uint8_t v; } kFormsTok[] = {
    {"FORMS_PKG", FORMS_PKG}, {"FORMS_UPDATE", FORMS_UPDATE}, {"FORMS_SSH", FORMS_SSH},
    {"FORMS_STARTUP", FORMS_STARTUP}, {"FORMS_TASK", FORMS_TASK}, {"FORMS_SERVICE", FORMS_SERVICE},
    {"FORMS_AUTONOMY", FORMS_AUTONOMY}, {"FORMS_MKACCT", FORMS_MKACCT}, {"FORMS_PASSWD", FORMS_PASSWD},
    {"FORMS_SAFEBOOT", FORMS_SAFEBOOT}, {"FORMS_STOCK", FORMS_STOCK}, {"FORMS_REG", FORMS_REG},
    {"FORMS_RUN", FORMS_RUN}, {"FORMS_BT", FORMS_BT}, {"FORMS_NETWORK", FORMS_NETWORK},
    {"FORMS_SWAP", FORMS_SWAP}, {"FORMS_FEATURES", FORMS_FEATURES}, {"FORMS_DRIVER", FORMS_DRIVER},
};

// Every `Command x{...}` and `Command x[] = { {...}, ... }` in one file.
static void scan_file(const std::string &path, const std::string &file) {
    std::string s = slurp(path);
    for (size_t at = 0; (at = s.find("Command ", at)) != std::string::npos; at++) {
        if (at && (isalnum((unsigned char)s[at - 1]) || s[at - 1] == '_')) continue;
        size_t i = at + 8;
        while (i < s.size() && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;   // the variable
        size_t j = i;
        while (j < s.size() && (s[j] == ' ' || s[j] == '[' || s[j] == ']' || s[j] == '=')) j++;
        if (j >= s.size() || s[j] != '{') continue;
        bool array = s.find('[', i) < j;
        // Walk to the matching close, outside string literals.
        int depth = 0;
        size_t k = j;
        size_t entry = std::string::npos;
        for (; k < s.size(); k++) {
            char c = s[k];
            if (c == '"') { size_t q = k; literal(s, q); k = q - 1; continue; }
            if (c == '/' && k + 1 < s.size() && s[k + 1] == '/') { k = s.find('\n', k); continue; }
            if (c == '{') {
                depth++;
                if (depth == (array ? 2 : 1)) entry = k;
            } else if (c == '}') {
                if (depth == (array ? 2 : 1) && entry != std::string::npos) {
                    std::string e = s.substr(entry, k - entry);
                    size_t q = e.find('"');
                    size_t first_comma = e.find(',');
                    if (q != std::string::npos && q < first_comma) {
                        Src r;
                        r.file = file;
                        r.name = literal(e, q);
                        size_t h = e.find('"', q);
                        r.help = (h != std::string::npos && e.substr(q, h - q).find_first_not_of(" ,\n\t") == std::string::npos)
                                     ? literal(e, h) : "";
                        r.level = e.find("LEVEL_SYSTEM") != std::string::npos ? LEVEL_SYSTEM
                                : e.find("LEVEL_ADMIN") != std::string::npos ? LEVEL_ADMIN : LEVEL_USER;
                        r.forms = FORMS_NONE;
                        for (auto &f : kFormsTok)
                            if (e.find(f.tok) != std::string::npos) r.forms = f.v;
                        g_src.push_back(r);
                    }
                    entry = std::string::npos;
                }
                if (--depth == 0) break;
            }
        }
        at = k;
    }
    for (size_t at = 0; (at = s.find("cmd_alias(\"", at)) != std::string::npos; at++) {
        size_t i = at + 10;
        std::string a = literal(s, i);
        while (i < s.size() && (s[i] == ',' || s[i] == ' ')) i++;
        std::string t = s[i] == '"' ? literal(s, i) : "";
        if (!a.empty() && !t.empty()) g_aliases.push_back({a, t});
    }
}

static void scan_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    std::vector<std::string> names;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() > 4 && n.substr(n.size() - 4) == ".cpp") names.push_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto &n : names) scan_file(std::string(dir) + "/" + n, n);
}

static int dummy(int, char **) { return 0; }

// Register what the sources register: the first of each name, as the device
// keeps the first (the _off stand-ins are never linked beside the real ones).
static void build_registry(void) {
    scan_dir("../shell");
    scan_dir("../esp32");
    static std::vector<Command> cmds;
    cmds.reserve(g_src.size());
    for (auto &r : g_src) {
        if (cmd_find(r.name.c_str())) continue;
        Command c{};
        c.name = strdup(r.name.c_str());
        c.help = strdup(r.help.c_str());
        c.fn = dummy;
        c.owner = nullptr;
        c.level = r.level;
        c.forms = r.forms;
        cmds.push_back(c);
        cmd_register(&cmds.back());
    }
    for (auto &a : g_aliases) {
        if (a.first == "man" || a.first == "?" || a.first == "apropos") continue;   // help_register's
        char *n = strdup(a.first.c_str()), *t = strdup(a.second.c_str());
        if (!cmd_alias(n, t)) { free(n); free(t); }      // the same alias in a real file and its _off
    }
}

// --- running help ----------------------------------------------------------------

static std::string strip(const std::string &s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\033') {
            i++;
            if (i < s.size() && s[i] == '[') {
                while (i < s.size() && !(s[i] >= '@' && s[i] <= '~' && s[i] != '[')) i++;
            }
            continue;
        }
        o += s[i];
    }
    return o;
}

// The console output of `line`, run as help's own entry is.
static std::string run(const char *line) {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", line);
    char *argv[8];
    int argc = 0;
    for (char *t = strtok(buf, " "); t && argc < 8; t = strtok(nullptr, " ")) argv[argc++] = t;
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    FILE *tmp = tmpfile();
    dup2(fileno(tmp), STDOUT_FILENO);
    if (!strcmp(argv[0], "suggest")) help_suggest(argv[1]);
    else if (!strcmp(argv[0], "usage")) help_usage(argv[1]);
    else {
        const Command *c = cmd_resolve(argv[0]);
        if (c) c->fn(argc, argv);
    }
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    rewind(tmp);
    std::string s;
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), tmp)) > 0) s.append(b, n);
    fclose(tmp);
    return strip(s);
}

static std::vector<std::string> lines(const std::string &s) {
    std::vector<std::string> v;
    size_t a = 0;
    while (a < s.size()) {
        size_t e = s.find('\n', a);
        if (e == std::string::npos) e = s.size();
        std::string l = s.substr(a, e - a);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        v.push_back(l);
        a = e + 1;
    }
    return v;
}

static bool fits(const char *what, const std::string &out) {
    bool ok = true;
    for (auto &l : lines(out)) {
        if (l.size() > HW) {
            printf("    %zu columns in '%s': %s\n", l.size(), what, l.c_str());
            ok = false;
        }
    }
    return ok;
}

static bool has(const std::string &out, const char *s) { return out.find(s) != std::string::npos; }

// The row for `name` in a listing, as the first word after the indent.
static int row_index(const std::string &out, const char *name) {
    auto v = lines(out);
    for (size_t i = 0; i < v.size(); i++) {
        const std::string &l = v[i];
        size_t a = l.find_first_not_of(' ');
        if (a == 2 && l.compare(2, strlen(name), name) == 0 &&
            (l.size() == 2 + strlen(name) || l[2 + strlen(name)] == ' '))
            return (int)i;
    }
    return -1;
}

int main(int argc, char **argv) {
    help_register();
    build_registry();
    // `help_test help swap` prints that page as a terminal would show it, with
    // the fake packages above installed: for looking at a layout, not a check.
    if (argc > 1) {
        std::string line;
        for (int i = 1; i < argc; i++) line += std::string(i > 1 ? " " : "") + argv[i];
        printf("%s", run(line.c_str()).c_str());
        return 0;
    }
    ck(g_src.size() > 100, "the sources register over a hundred commands (found " +
       std::to_string(g_src.size()) + ")");

    // --- every command has a record, a topic and a description --------------------
    const char *pending[] = {""};                  // recorded ahead of their commands
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *c = cmd_at(i);
        if (hidden(c)) continue;
        const char *rec = rec_find(c->name);
        ck(rec != nullptr, std::string(c->name) + " has a record in help.cpp's kDb (topic, words)");
        if (rec) {
            char t = rec_topic(rec);
            bool known = false;
            for (unsigned k = 0; k < N_TOPICS; k++) known |= kTopics[k].id == t;
            ck(known, std::string(c->name) + "'s topic letter is a topic");
            ck(field(rec, F_WORDS).n > 0, std::string(c->name) + " has search words");
        }
        std::string h = c->help ? c->help : "";
        ck(h.size() >= 8, std::string(c->name) + " has a help line (it is '" + h + "')");
        bool usage_shaped = h.compare(0, strlen(c->name) + 1, std::string(c->name) + " ") == 0 &&
                            h.find_first_of("<[|") != std::string::npos;
        ck(!usage_shaped,
           std::string(c->name) + "'s help line describes it rather than repeating its usage ('" + h + "')");
    }
    for (const char *p = kDb; *p; ) {
        Field n = field(p, F_NAME);
        std::string name(n.p, n.n);
        bool pend = false;
        for (const char *q : pending) pend |= name == q;
        ck(pend || cmd_find(name.c_str()) || sysapps_cmd(name.c_str()),
           "help.cpp's record '" + name + "' is a command the shell registers, or a system package's");
        Field see = field(p, F_SEE);
        std::string s(see.p, see.n);
        for (size_t a = 0; a < s.size(); ) {
            size_t e = s.find(' ', a);
            if (e == std::string::npos) e = s.size();
            std::string w = s.substr(a, e - a);
            bool okw = w.empty() || cmd_find(w.c_str()) || sysapps_cmd(w.c_str());
            for (const char *q : pending) okw |= w == q;
            ck(okw, "'" + name + "' sees also '" + w + "', which is a command");
            a = e + 1;
        }
        // Each record exactly once.
        const char *again = rec_find(name.c_str());
        ck(again == p, "'" + name + "' has one record");
        p = strchr(p, '\x1e');
        if (!p) break;
        p++;
    }

    // --- the system packages' commands (core/sysapps.h) ---------------------------
    {
        uint32_t ns = 0;
        const SysCmd *s = sysapps_table(&ns);
        for (uint32_t i = 0; i < ns; i++) {
            const char *rec = rec_find(s[i].cmd);
            ck(rec != nullptr, std::string(s[i].cmd) + " (a system package's) has a record in kDb");
            std::string pg = run((std::string("help ") + s[i].cmd).c_str());
            ck(fits("help", pg), std::string("help ") + s[i].cmd + " fits 80 columns");
            ck(has(pg, (std::string("system package '") + s[i].pkg + "'").c_str()),
               std::string("help ") + s[i].cmd + " says which system package it is in");
            ck(has(pg, "Topic: "), std::string("help ") + s[i].cmd + " names its topic");
        }
        ck(row_index(run("help tasks"), "top") >= 0, "help tasks lists top, under its own topic");
        ck(row_index(run("help system"), "settings") >= 0, "help system lists settings");
        ck(has(run("help settings"), "Admin accounts only"), "settings' page says it is an admin's, from the table");
        ck(!has(run("help apps"), "(top)") && !has(run("help apps"), "From packages (each loads when used):\n  top"),
           "the system commands are not listed again as packages'");
        ck(has(run("help neofetch"), "'neofetch' is another name for fetch"), "an alias of one reaches its page");
    }

    // --- the overview fits one 80x24 screen -------------------------------------
    std::string ov = run("help");
    ck(fits("help", ov), "the overview fits 80 columns");
    ck(lines(ov).size() <= 23, "the overview fits 24 rows, with the prompt (it is " +
       std::to_string(lines(ov).size()) + ")");
    for (unsigned k = 0; k < N_TOPICS; k++) ck(row_index(ov, kTopics[k].key) >= 0,
                                               std::string("the overview names the topic ") + kTopics[k].key);
    ck(has(ov, "swap"), "the overview shows swap, under memory");
    ck(has(ov, "greet"), "the overview's apps line names an installed package's command");
    ck(!has(ov, "  wasm "), "but not the WebAssembly runtime itself");

    // --- every topic, every page, help -a: 80 columns -----------------------------
    for (unsigned k = 0; k < N_TOPICS; k++) {
        std::string line = std::string("help ") + kTopics[k].key;
        std::string out = run(line.c_str());
        ck(fits(line.c_str(), out), line + " fits 80 columns");
        ck(lines(out).size() >= 3, line + " lists something");
    }
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *c = cmd_at(i);
        if (hidden(c)) continue;
        std::string line = std::string("man ") + c->name;
        std::string out = run(line.c_str());
        ck(fits(line.c_str(), out), line + " fits 80 columns");
        ck(has(out, "Topic: "), line + " names its topic");
    }
    for (auto &d : kDemand) {
        std::string line = std::string("help ") + d.cmd;
        ck(fits(line.c_str(), run(line.c_str())), line + " fits 80 columns");
    }
    std::string all = run("help -a");
    ck(fits("help -a", all), "help -a fits 80 columns");
    for (uint32_t i = 0; i < cmd_count(); i++) {
        const Command *c = cmd_at(i);
        if (hidden(c)) continue;
        ck(row_index(all, c->name) >= 0 || has(all, (std::string(" ") + c->name + "=").c_str()),
           std::string("help -a lists ") + c->name);
    }
    ck(row_index(all, "_pkgs") < 0, "help -a leaves out the hidden _pkgs");
    ck(has(all, "del=rm"), "help -a lists the other names");
    ck(run("help all") == all, "help all is help -a");

    // --- topics -----------------------------------------------------------------
    std::string mem = run("help memory");
    ck(row_index(mem, "swap") >= 0 && row_index(mem, "meminfo") >= 0, "help memory lists swap and meminfo");
    ck(row_index(run("help system"), "uptime") >= 0, "help system lists uptime (tools/devsmoke.py looks for it)");
    ck(row_index(run("help filesystem"), "ls") >= 0, "v1's category name filesystem still works");
    ck(row_index(run("help web"), "wget") >= 0, "and web");
    std::string apps = run("help apps");
    ck(row_index(apps, "fetch") >= 0, "help apps lists fetch");
    ck(row_index(apps, "greet") >= 0 && row_index(apps, "browse") >= 0, "and the packages' commands");
    ck(has(apps, "WebAssembly apps:") && row_index(apps, "hello") > row_index(apps, "greet"),
       "and the WebAssembly apps after them");
    ck(has(apps, "'apps' is a command too"), "a topic that is also a command says how to reach the command");
    ck(has(run("man apps"), "Usage:") && has(run("man apps"), "apps [-v]"), "man apps is the command's page");
    ck(has(run("help packages"), "privileges"), "packages warns where packages are not sandboxed");
    ck(has(run("help jobs"), "'jobs' is another name for ps"), "help jobs is ps (an alias beats a topic's other word)");
    ck(has(run("help wasm"), "run WebAssembly apps"), "help wasm is the wasm command, not the apps topic");
    ck(has(run("help webassembly"), "[:] Apps"), "help webassembly is still the apps topic");

    // --- a command's page ---------------------------------------------------------
    std::string sw = run("help swap");
    ck(has(sw, "sudo swap on [path] [KB]") && has(sw, "sudo swap off"), "help swap shows every form");
    ck(has(sw, "Needs sudo: on, off, auto on|off."), "and which need sudo, from the command's own forms");
    ck(has(sw, "See also: meminfo, freeup") == (RPC_HELP_DETAIL != 0), "and what is related (RP2350)");
    ck(has(sw, "Topic: memory"), "and its topic");
    ck(has(sw, "Examples:") == (RPC_HELP_DETAIL != 0), "examples only where RPC_HELP_DETAIL is set");
    ck(has(sw, "budget") == (RPC_HELP_DETAIL != 0), "and the longer description");
    std::string del = run("help delete");
    ck(has(del, "'delete' is another name for rm") && has(del, "rm -r <dir>"), "help delete is rm's page");
    ck(has(run("help rm"), "Also typed as: del, delete, rmdir"), "rm's page lists its other names");
    ck(has(run("help edit"), "Also typed as: nano, vi, vim"), "and edit's, its twins included");
    ck(row_index(run("help files"), "vim") < 0, "which are not rows of their own");
    ck(has(run("help pkg"), "Admin accounts only; with sudo: install"), "pkg's page says who may");
    std::string gr = run("help greet");
    ck(has(gr, "say hello") && has(gr, "package 'greet'"), "a package command has a page without loading it");
    ck(has(run("help hello"), "WebAssembly app"), "and a WebAssembly app says what it is");
    ck(has(run("usage wifi"), "wifi connect [-s] [ssid]"), "help_usage prints a command's forms for it");

    // --- search -------------------------------------------------------------------
    std::string pg = run("help page");
    int s_swap = row_index(pg, "swap"), s_browse = row_index(pg, "browse");
    ck(s_swap >= 0, "help page finds swap");
    ck(s_browse < 0 || s_swap < s_browse, "ahead of a help line that only mentions pages");
    std::string paging = run("help paging");
    ck(has(paging, "'paging' is about swap") && has(paging, "sudo swap on [path] [KB]"), "help paging opens swap's page");
    ck(has(run("help virtual"), "swap"), "help virtual finds swap");
    ck(row_index(run("help -s memory"), "swap") >= 0, "help -s memory lists swap");
    ck(row_index(run("apropos paging"), "swap") >= 0, "apropos paging lists swap");
    std::string wf = run("help -s wifi");
    ck(row_index(wf, "wifi") == 1 && row_index(wf, "net") >= 0, "help -s wifi: wifi first, then net");
    std::string dl = run("help -s delete");
    ck(row_index(dl, "rm") == 1, "help -s delete: rm first");
    ck(row_index(run("help -s password"), "passwd") >= 0, "help -s password finds passwd");
    ck(row_index(run("help -s bluetooth"), "bt") >= 0, "help -s bluetooth finds bt");
    ck(row_index(run("help -s remove"), "rm") >= 0, "help -s remove finds rm");
    ck(has(run("help gc"), "freeup"), "help gc (an alias) is freeup's page");
    ck(has(run("help tmux"), "Nothing about 'tmux'") || has(run("help tmux"), "tabs"),
       "help tmux finds tabs once it exists, and says so until then");

    // --- typos ---------------------------------------------------------------------
    ck(has(run("help swpa"), "Did you mean swap?"), "help swpa: did you mean swap");
    ck(has(run("help pign"), "ping"), "help pign: ping");
    ck(has(run("help lss"), "ls"), "help lss: ls");
    ck(has(run("help memroy"), "memory"), "help memroy: the topic memory");
    ck(has(run("suggest swpa"), "Did you mean swap?"), "an unknown command suggests the near one");
    ck(has(run("suggest gret"), "greet"), "including a package's");
    ck(run("suggest xyzzyq").empty(), "and says nothing when nothing is close");
    ck(has(run("help qqqqqqq"), "'help -a' lists everything"), "a word with no match says where to look");

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
