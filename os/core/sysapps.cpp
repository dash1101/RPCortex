#include "sysapps.h"
#include "perms.h"

#include <stdio.h>
#include <string.h>

// The order is the order `features` and `update system` list them in. A command's
// help line is the package's own (rpc_register_command), repeated here so `help`
// can show it before the package has been loaded; sysapps_test checks the two
// agree.
static const SysCmd kSys[] = {
    {"top",      "top",      "memory, packages, disk and the busiest tasks, kept up to date",
     LEVEL_USER,  FORMS_NONE},
    {"fetch",    "fetch",    "RPC Fetch: system summary with the logo",
     LEVEL_USER,  FORMS_NONE},
    {"settings", "settings", "change system settings in a panel",
     LEVEL_ADMIN, FORMS_NONE},
};
#define N_SYS (sizeof(kSys) / sizeof(kSys[0]))

const SysCmd *sysapps_table(uint32_t *n) {
    if (n) *n = (uint32_t)N_SYS;
    return kSys;
}

const SysCmd *sysapps_cmd(const char *cmd) {
    if (!cmd) return nullptr;
    for (const SysCmd &c : kSys)
        if (!strcmp(c.cmd, cmd)) return &c;
    return nullptr;
}

bool sysapps_is_pkg(const char *pkg) {
    if (!pkg) return false;
    for (const SysCmd &c : kSys)
        if (!strcmp(c.pkg, pkg)) return true;
    return false;
}

const char *sysapps_pkg_at(uint32_t i) {
    uint32_t seen = 0;
    for (uint32_t k = 0; k < N_SYS; k++) {
        bool first = true;
        for (uint32_t j = 0; j < k; j++)
            if (!strcmp(kSys[j].pkg, kSys[k].pkg)) { first = false; break; }
        if (!first) continue;
        if (seen++ == i) return kSys[k].pkg;
    }
    return nullptr;
}

// One comma-separated word at a time, with no allocation: `name` is in the list
// when some item between commas is exactly it.
bool sysapps_list_has(const char *list, const char *name) {
    if (!list || !name || !*name) return false;
    size_t nl = strlen(name);
    for (const char *p = list; *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == nl && !strncmp(p, name, nl)) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

bool sysapps_list_set(const char *list, const char *name, bool present, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    size_t len = 0, nl = name ? strlen(name) : 0;
    bool fits = true;
    auto put = [&](const char *s, size_t l) {
        if (!l) return;
        if (len + (len ? 1 : 0) + l + 1 > cap) { fits = false; return; }
        if (len) out[len++] = ',';
        memcpy(out + len, s, l);
        len += l;
        out[len] = 0;
    };
    // Every other item kept, in order; empty items and copies of `name` dropped.
    for (const char *p = list ? list : ""; *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (!(l == nl && name && !strncmp(p, name, nl))) put(p, l);
        if (!e) break;
        p = e + 1;
    }
    if (present && nl) put(name, nl);
    return fits;
}

SysAction sysapps_decide(const char *installed, const char *published, bool removed, bool named) {
    if (removed && !named) return SYS_REMOVED;
    if (installed && published && !strcmp(installed, published)) return SYS_CURRENT;
    return SYS_INSTALL;
}

bool sysapps_list_url(const char *manifest_url, const char *buildver, const char *target,
                      char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    if (!manifest_url || !buildver || !*buildver || !target || !*target) return false;
    const char *slash = strrchr(manifest_url, '/');
    if (!slash || slash == manifest_url) return false;
    int dir = (int)(slash - manifest_url) + 1;           // keeps the slash
    int n = snprintf(out, cap, "%.*ssys/%s/%s.json", dir, manifest_url, buildver, target);
    if (n < 0 || (size_t)n >= cap) { out[0] = 0; return false; }
    return true;
}
