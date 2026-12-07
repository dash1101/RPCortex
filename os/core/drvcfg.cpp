// See drvcfg.h.
#include "drvcfg.h"

#include <string.h>

static bool plain(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '_' || ch == '-' || ch == '.';
}

static bool word(const char *w, size_t n, bool option) {
    if (!n || n > DRVCFG_WORD_MAX) return false;
    bool eq = false;
    for (size_t i = 0; i < n; i++) {
        char ch = w[i];
        if (plain(ch)) continue;
        if (option && eq && (ch == ',' || ch == ':')) continue;    // in a value only
        if (option && ch == '=' && i > 0 && !eq) { eq = true; continue; }
        return false;
    }
    return !option || eq;
}

bool drvcfg_name_ok(const char *w) { return w && word(w, strlen(w), false); }

bool drvcfg_opts_ok(const char *opts) {
    if (!opts) return false;
    int n = 0;
    for (const char *p = opts; *p; ) {
        if (*p == ' ') { p++; continue; }
        const char *e = p;
        while (*e && *e != ' ') e++;
        if (++n > DRVCFG_OPTS_MAX || !word(p, (size_t)(e - p), true)) return false;
        p = e;
    }
    return true;
}

bool drvcfg_split(const char *value, char *name, size_t cap, const char **opts) {
    if (!value || !name || !cap || !value[0] || value[0] == ' ') return false;
    const char *sp = strchr(value, ' ');
    size_t n = sp ? (size_t)(sp - value) : strlen(value);
    if (n >= cap) return false;
    memcpy(name, value, n);
    name[n] = 0;
    if (opts) *opts = sp ? sp + 1 : "";
    return true;
}
