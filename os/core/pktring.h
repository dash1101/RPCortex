// A ring of variable-length packets in one block of bytes.
//
// The tunnel interface (shell/netpkg.cpp) queues what lwIP sends until the package
// collects it. A ring of fixed MTU-sized slots spent 1280 bytes on every 40-byte
// TCP acknowledgement, which is most of what a remote shell sends; this keeps each
// packet at its own length, so the same memory holds many small packets or a few
// full ones. A record never wraps: when the space left at the end is too short,
// the record starts again at the beginning and the tail is marked skipped.
//
// Pure: no locking (the caller holds the lock its two sides share), no allocation.
#ifndef RPC_PKTRING_H
#define RPC_PKTRING_H

#include <stdint.h>

struct PktRing {
    uint8_t *buf;
    uint32_t size;       // bytes in buf, a multiple of 4
    uint32_t head;       // the next record to read
    uint32_t tail;       // where the next record is written
    uint32_t count;      // records queued
    uint32_t used;       // bytes in use, headers and skipped ends included
};

void pktring_init(PktRing *r, void *buf, uint32_t size);
// Room for a packet of len bytes: a pointer to copy it to, or null when it does
// not fit now (the caller drops it). pktring_commit makes it readable.
uint8_t *pktring_reserve(PktRing *r, uint32_t len);
void pktring_commit(PktRing *r, uint32_t len);
// The oldest packet, or null; pktring_pop gives its room back.
const uint8_t *pktring_peek(const PktRing *r, uint32_t *len);
void pktring_pop(PktRing *r);

#endif
