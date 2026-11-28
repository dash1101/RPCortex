#include "btcred.h"

#include <string.h>
#include <stdio.h>

void btcred_hex(const uint8_t *in, size_t n, char *out) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = d[in[i] >> 4]; out[2 * i + 1] = d[in[i] & 15]; }
    out[2 * n] = 0;
}

static int nib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool unhex(const char *s, size_t len, uint8_t *out, size_t n) {
    if (len != 2 * n) return false;
    for (size_t i = 0; i < n; i++) {
        int a = nib(s[2 * i]), b = nib(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}

// An account name as users.cpp allows them: letters, digits, '_' '-' '.'.
static bool user_ok(const char *u, size_t n) {
    if (n == 0 || n >= BTCRED_USER_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = u[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return false;
    }
    return true;
}

static void clean_name(const char *in, char *out) {
    size_t o = 0;
    for (; in && *in && o + 1 < BTCRED_NAME_MAX; in++) {
        unsigned char c = (unsigned char)*in;
        out[o++] = (c > ' ' && c < 0x7f) ? (char)c : '_';
    }
    if (!o) out[o++] = '-';
    out[o] = 0;
}

// The next space-separated field of [*p, end): its start and length.
static bool field(const char **p, const char *end, const char **f, size_t *n) {
    while (*p < end && **p == ' ') (*p)++;
    if (*p >= end) return false;
    *f = *p;
    while (*p < end && **p != ' ') (*p)++;
    *n = (size_t)(*p - *f);
    return true;
}

void btcred_parse(BtCreds *t, const char *text, uint32_t len) {
    t->n = 0;
    const char *p = text, *end = text + len;
    while (p < end && t->n < BTCRED_MAX) {
        const char *eol = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        const char *q = p, *f;
        size_t fn;
        BtCred c{};
        bool good = field(&q, eol, &f, &fn) && unhex(f, fn, c.id, 16) &&
                    field(&q, eol, &f, &fn) && user_ok(f, fn);
        if (good) { memcpy(c.user, f, fn); c.user[fn] = 0; }
        good = good && field(&q, eol, &f, &fn) && unhex(f, fn, c.secret, 32) &&
               field(&q, eol, &f, &fn) && fn < BTCRED_NAME_MAX;
        if (good) {
            char tmp[BTCRED_NAME_MAX];
            memcpy(tmp, f, fn); tmp[fn] = 0;
            clean_name(tmp, c.name);
            if (!btcred_find(t, c.id)) t->c[t->n++] = c;
        }
        memset(&c, 0, sizeof(c));
        p = eol + 1;
    }
}

uint32_t btcred_serialize(const BtCreds *t, char *buf, uint32_t cap) {
    uint32_t o = 0;
    for (int i = 0; i < t->n; i++) {
        char id[33], sec[65];
        btcred_hex(t->c[i].id, 16, id);
        btcred_hex(t->c[i].secret, 32, sec);
        int k = snprintf(buf + o, cap - o, "%s %s %s %s\n", id, t->c[i].user, sec, t->c[i].name);
        memset(sec, 0, sizeof(sec));
        if (k < 0 || (uint32_t)k >= cap - o) return 0;
        o += (uint32_t)k;
    }
    if (o < cap) buf[o] = 0;
    return o;
}

const BtCred *btcred_find(const BtCreds *t, const uint8_t id[16]) {
    for (int i = 0; i < t->n; i++)
        if (memcmp(t->c[i].id, id, 16) == 0) return &t->c[i];
    return nullptr;
}

int btcred_add(BtCreds *t, const char *user, const char *name, const uint8_t id[16], const uint8_t secret[32]) {
    if (t->n >= BTCRED_MAX) return -1;
    if (!user || !user_ok(user, strlen(user))) return -2;
    BtCred &c = t->c[t->n];
    memset(&c, 0, sizeof(c));
    memcpy(c.id, id, 16);
    memcpy(c.secret, secret, 32);
    snprintf(c.user, sizeof(c.user), "%s", user);
    clean_name(name, c.name);
    t->n++;
    return 0;
}

static void drop(BtCreds *t, int i) {
    memset(&t->c[i], 0, sizeof(t->c[i]));
    for (int j = i; j + 1 < t->n; j++) t->c[j] = t->c[j + 1];
    t->n--;
    memset(&t->c[t->n], 0, sizeof(t->c[t->n]));
}

int btcred_revoke(BtCreds *t, const char *prefix, const char *by, bool admin) {
    size_t pl = prefix ? strlen(prefix) : 0;
    if (pl < 4 || pl > 32) return -3;
    int at = -1;
    for (int i = 0; i < t->n; i++) {
        char id[33];
        btcred_hex(t->c[i].id, 16, id);
        bool match = true;
        for (size_t k = 0; k < pl; k++) {
            char a = prefix[k];
            if (a >= 'A' && a <= 'F') a = (char)(a + 32);
            if (a != id[k]) { match = false; break; }
        }
        if (!match) continue;
        if (at >= 0) return -1;
        at = i;
    }
    if (at < 0) return 0;
    if (!admin && (!by || strcmp(by, t->c[at].user) != 0)) return -2;
    drop(t, at);
    return 1;
}

int btcred_remove_user(BtCreds *t, const char *user) {
    int n = 0;
    for (int i = 0; i < t->n;) {
        if (user && strcmp(t->c[i].user, user) == 0) { drop(t, i); n++; }
        else i++;
    }
    return n;
}

void btcred_wipe(BtCreds *t) {
    volatile uint8_t *p = (volatile uint8_t *)t;
    for (size_t i = 0; i < sizeof(*t); i++) p[i] = 0;
}
