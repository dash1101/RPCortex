// The message bus: packages publish small messages on a named topic and others
// subscribe to them, so the GPS package, the radio, the tailnet node and a user
// interface can talk without each knowing the others exist.
//
//   topics    short names with slashes ("gps/fix", "bt/state"). A subscription may
//             end in "/*" ("gps/*") to take everything under it.
//   messages  up to BUS_MSG_MAX bytes, copied: nothing points into a publisher.
//   queues    each subscription has its own, BUS_QUEUE deep. A full queue drops its
//             OLDEST message and counts it, so a slow subscriber sees the latest
//             state rather than stalling a publisher, which never waits.
//   owners    a subscription belongs to a package; when the package unloads, so
//             do its subscriptions (bus_drop_owner).
//
// Pure, no locking and no allocation beyond a subscription's queue, which is taken
// when it subscribes and returned when it goes: a board that never subscribes pays
// for the table of pointers and nothing else. The caller serialises every call (one
// lock around each is enough; the copies are small).
#ifndef RPC_BUS_H
#define RPC_BUS_H

#include <stdint.h>

#define BUS_TOPIC_MAX 24      // characters, not counting the NUL
#define BUS_MSG_MAX   64
#define BUS_QUEUE     8
#define BUS_SUBS_MAX  12

enum {
    BUS_OK       = 0,
    BUS_E_ARG    = -1,        // a bad topic, length or pointer
    BUS_E_FULL   = -2,        // no room for another subscription
    BUS_E_NOSUB  = -3,        // no such subscription for this owner
    BUS_E_MEMORY = -4,
    BUS_E_NONE   = -5,        // bus_poll: nothing waiting
};

struct BusStats {
    uint32_t published;       // calls to bus_pub that were accepted
    uint32_t delivered;       // copies placed in a queue
    uint32_t dropped;         // oldest messages pushed out by a full queue
    uint8_t  subs;            // subscriptions now
};

// Whether `topic` is a name a message may be published on: 1 to BUS_TOPIC_MAX of
// [a-z0-9_/.-], no empty segment, no leading or trailing slash.
bool bus_topic_valid(const char *topic);
// Whether `pattern` is a valid subscription: a valid topic, or one ending in "/*".
bool bus_pattern_valid(const char *pattern);
// Whether a subscription to `pattern` receives a message on `topic`.
bool bus_match(const char *pattern, const char *topic);

// A subscription for `owner`: its id (0 or more), or a negative BUS_E_*. The same
// owner may hold several, and the same pattern twice (each gets its own copies).
int  bus_sub(const void *owner, const char *pattern);
int  bus_unsub(const void *owner, int id);
void bus_drop_owner(const void *owner);

// Publish. The number of queues the message reached (0 when nobody listens), or a
// negative BUS_E_ARG.
int  bus_pub(const char *topic, const void *data, uint32_t len);

// The oldest message waiting on subscription `id`, copied out: its length (which may
// be 0), the topic into `topic` (BUS_TOPIC_MAX + 1 bytes, may be null) and the bytes
// into `buf` (cap of them; a longer message is cut, never overflowed). BUS_E_NONE
// when there is nothing, BUS_E_NOSUB for an id that is not this owner's.
int  bus_poll(const void *owner, int id, char *topic, void *buf, uint32_t cap);

// How many are waiting, and how many this subscription lost to a full queue.
int  bus_pending(const void *owner, int id, uint32_t *dropped);

void bus_stats(BusStats *out);

// The subscriptions there are now, for `bus` at the shell: up to `max` into `out`,
// in id order. The number written.
struct BusSubInfo {
    int         id;
    const void *owner;
    char        pattern[BUS_TOPIC_MAX + 1];
    uint8_t     pending;
    uint32_t    dropped;
};
int  bus_list(BusSubInfo *out, int max);
// Every subscription gone and every queue returned. For tests, and a reset.
void bus_reset(void);

#endif
