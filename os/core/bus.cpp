#include "bus.h"

#include <stdlib.h>
#include <string.h>

namespace {

struct Msg {
    char     topic[BUS_TOPIC_MAX + 1];
    uint8_t  len;
    uint8_t  data[BUS_MSG_MAX];
};

struct Queue {
    const void *owner;
    char     pattern[BUS_TOPIC_MAX + 1];
    uint8_t  head, count;
    uint32_t dropped;
    Msg      m[BUS_QUEUE];
};

Queue   *g_q[BUS_SUBS_MAX];
BusStats g_stats;

bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

// Segments of letters and digits and the like, separated by single slashes.
bool segments_ok(const char *s, size_t n) {
    if (n == 0) return false;
    bool in_seg = false;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '/') {
            if (!in_seg) return false;                // leading slash, or two in a row
            in_seg = false;
        } else if (name_char(s[i])) {
            in_seg = true;
        } else {
            return false;
        }
    }
    return in_seg;                                    // not a trailing slash
}

Queue *find(const void *owner, int id) {
    if (id < 0 || id >= BUS_SUBS_MAX || !g_q[id] || g_q[id]->owner != owner) return nullptr;
    return g_q[id];
}

void drop_slot(int i) {
    free(g_q[i]);
    g_q[i] = nullptr;
    if (g_stats.subs) g_stats.subs--;
}

}  // namespace

bool bus_topic_valid(const char *topic) {
    if (!topic) return false;
    size_t n = strnlen(topic, BUS_TOPIC_MAX + 1);
    return n <= BUS_TOPIC_MAX && segments_ok(topic, n);
}

bool bus_pattern_valid(const char *pattern) {
    if (!pattern) return false;
    size_t n = strnlen(pattern, BUS_TOPIC_MAX + 1);
    if (n > BUS_TOPIC_MAX) return false;
    if (n >= 3 && pattern[n - 2] == '/' && pattern[n - 1] == '*') return segments_ok(pattern, n - 2);
    return segments_ok(pattern, n);
}

bool bus_match(const char *pattern, const char *topic) {
    size_t n = strlen(pattern);
    if (n >= 3 && pattern[n - 2] == '/' && pattern[n - 1] == '*')
        return strncmp(pattern, topic, n - 1) == 0 && strlen(topic) > n - 1;   // "gps/" then something
    return strcmp(pattern, topic) == 0;
}

int bus_sub(const void *owner, const char *pattern) {
    if (!owner || !bus_pattern_valid(pattern)) return BUS_E_ARG;
    for (int i = 0; i < BUS_SUBS_MAX; i++) {
        if (g_q[i]) continue;
        Queue *q = (Queue *)calloc(1, sizeof(Queue));
        if (!q) return BUS_E_MEMORY;
        q->owner = owner;
        strncpy(q->pattern, pattern, BUS_TOPIC_MAX);
        g_q[i] = q;
        g_stats.subs++;
        return i;
    }
    return BUS_E_FULL;
}

int bus_unsub(const void *owner, int id) {
    if (!find(owner, id)) return BUS_E_NOSUB;
    drop_slot(id);
    return BUS_OK;
}

void bus_drop_owner(const void *owner) {
    for (int i = 0; i < BUS_SUBS_MAX; i++)
        if (g_q[i] && g_q[i]->owner == owner) drop_slot(i);
}

int bus_pub(const char *topic, const void *data, uint32_t len) {
    if (!bus_topic_valid(topic) || len > BUS_MSG_MAX || (len && !data)) return BUS_E_ARG;
    g_stats.published++;
    int reached = 0;
    for (int i = 0; i < BUS_SUBS_MAX; i++) {
        Queue *q = g_q[i];
        if (!q || !bus_match(q->pattern, topic)) continue;
        if (q->count == BUS_QUEUE) {                  // full: the oldest goes
            q->head = (uint8_t)((q->head + 1) % BUS_QUEUE);
            q->count--;
            q->dropped++;
            g_stats.dropped++;
        }
        Msg *m = &q->m[(q->head + q->count) % BUS_QUEUE];
        strncpy(m->topic, topic, BUS_TOPIC_MAX);
        m->topic[BUS_TOPIC_MAX] = 0;
        m->len = (uint8_t)len;
        if (len) memcpy(m->data, data, len);
        q->count++;
        g_stats.delivered++;
        reached++;
    }
    return reached;
}

int bus_poll(const void *owner, int id, char *topic, void *buf, uint32_t cap) {
    Queue *q = find(owner, id);
    if (!q) return BUS_E_NOSUB;
    if (!q->count) return BUS_E_NONE;
    Msg *m = &q->m[q->head];
    if (topic) { memcpy(topic, m->topic, BUS_TOPIC_MAX + 1); }
    uint32_t n = m->len < cap ? m->len : cap;
    if (buf && n) memcpy(buf, m->data, n);
    int len = m->len;
    q->head = (uint8_t)((q->head + 1) % BUS_QUEUE);
    q->count--;
    return len;
}

int bus_pending(const void *owner, int id, uint32_t *dropped) {
    Queue *q = find(owner, id);
    if (!q) return BUS_E_NOSUB;
    if (dropped) *dropped = q->dropped;
    return q->count;
}

void bus_stats(BusStats *out) { *out = g_stats; }

int bus_list(BusSubInfo *out, int max) {
    int n = 0;
    for (int i = 0; i < BUS_SUBS_MAX && n < max; i++) {
        const Queue *q = g_q[i];
        if (!q) continue;
        BusSubInfo *o = &out[n++];
        o->id = i;
        o->owner = q->owner;
        memcpy(o->pattern, q->pattern, sizeof(o->pattern));
        o->pending = q->count;
        o->dropped = q->dropped;
    }
    return n;
}

void bus_reset(void) {
    for (int i = 0; i < BUS_SUBS_MAX; i++) { free(g_q[i]); g_q[i] = nullptr; }
    memset(&g_stats, 0, sizeof(g_stats));
}
