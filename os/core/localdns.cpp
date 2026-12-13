#include "localdns.h"
#include <stdlib.h>
#include <string.h>

namespace {
struct Slot { char name[LDNS_NAME_MAX]; uint32_t ip; const void *owner; };
Slot *g_tab;                       // allocated at the first name: a board that never joins a tailnet pays nothing
unsigned g_n;

char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

bool valid_name(const char *s) {
    size_t n = strnlen(s, LDNS_NAME_MAX);
    if (n == 0 || n >= LDNS_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return s[0] != '.';
}

// Equal, ignoring case, and ignoring one trailing dot on either.
bool same(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la && a[la - 1] == '.') la--;
    if (lb && b[lb - 1] == '.') lb--;
    if (la != lb) return false;
    for (size_t i = 0; i < la; i++) if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

void drop(const void *owner) {
    unsigned w = 0;
    for (unsigned r = 0; r < g_n; r++)
        if (g_tab[r].owner != owner) g_tab[w++] = g_tab[r];
    g_n = w;
}
}  // namespace

int ldns_replace(const void *owner, const LdnsEntry *e, unsigned n) {
    if (!owner || (n && !e) || n > LDNS_MAX) return -1;
    if (!g_tab) {
        if (!n) return 0;
        g_tab = (Slot *)calloc(LDNS_MAX, sizeof(Slot));
        if (!g_tab) return -1;
    }
    // Build the new set aside, so a list that does not fit leaves the old one standing.
    Slot fresh[LDNS_MAX];
    unsigned nf = 0;
    for (unsigned i = 0; i < n; i++) {
        if (!e[i].ip || !valid_name(e[i].name)) continue;
        bool dup = false;
        for (unsigned k = 0; k < nf; k++) if (same(fresh[k].name, e[i].name)) { dup = true; break; }
        for (unsigned k = 0; k < g_n && !dup; k++)
            if (g_tab[k].owner != owner && same(g_tab[k].name, e[i].name)) dup = true;   // first owner keeps it
        if (dup) continue;
        memcpy(fresh[nf].name, e[i].name, LDNS_NAME_MAX);
        fresh[nf].name[LDNS_NAME_MAX - 1] = 0;
        fresh[nf].ip = e[i].ip;
        fresh[nf].owner = owner;
        nf++;
    }
    drop(owner);
    unsigned take = 0;
    for (unsigned i = 0; i < nf && g_n < LDNS_MAX; i++) { g_tab[g_n++] = fresh[i]; take++; }
    if (!g_n) { free(g_tab); g_tab = nullptr; }
    return (int)take;
}

bool ldns_lookup(const char *host, uint32_t *ip) {
    if (!g_tab || !host || !host[0]) return false;
    for (unsigned i = 0; i < g_n; i++)
        if (same(g_tab[i].name, host)) { if (ip) *ip = g_tab[i].ip; return true; }
    return false;
}

void ldns_drop_owner(const void *owner) {
    if (!g_tab) return;
    drop(owner);
    if (!g_n) { free(g_tab); g_tab = nullptr; }
}

unsigned ldns_count(void) { return g_n; }
