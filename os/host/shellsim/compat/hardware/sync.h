// The browser simulator's hardware/sync.h: the ESP32 compat's, plus the spin lock
// heap_rp2.cpp holds around the allocator. One core and no interrupts, so a lock
// with nothing to exclude.
#pragma once
#include "rpc_pico_compat.h"
typedef struct { int unused; } spin_lock_t;
#define PICO_SPINLOCK_ID_OS1 14
static inline spin_lock_t *spin_lock_instance(unsigned) { static spin_lock_t l; return &l; }
static inline uint32_t spin_lock_blocking(spin_lock_t *) { return 0; }
static inline void spin_unlock(spin_lock_t *, uint32_t) {}
