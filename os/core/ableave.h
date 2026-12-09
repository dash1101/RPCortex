// Leaving an A/B partition for good, the last thing update_ab_switch_back does
// (shell/update.cpp, ab_leave): the running partition's first sector is erased,
// so the boot ROM finds one image, the other one, and starts it.
//
// Here rather than in update.cpp so the host can cut it at every point
// (os/host/powercut_test.cpp). It needs flash_range_program and
// flash_range_erase in scope, and it is always inlined: ab_leave runs from RAM
// with interrupts off, and a call into flash after the erase would land in the
// sector that was just erased.
#ifndef RPC_ABLEAVE_H
#define RPC_ABLEAVE_H

#include <stdint.h>
#include "hardware/flash.h"

#define AB_LEAVE_MARKS 8

// An erase cut short by a power cut does not leave the sector erased up to a
// point and untouched after it: what is left is whatever the chip had got to,
// and the block start marker (0xffffded3, stored d3 de ff ff, the first thing
// the boot ROM looks for, in the first 4 KB) can survive while the vectors and
// code around it do not. The ROM would then find two partitions it could start,
// one of them damaged, and if that is the newer it starts that one: a rollback
// cut at the wrong moment needs BOOTSEL. So the marker goes first. Programming
// is AND, so a page of 0xff with zeros only where a marker is changes those
// bytes and nothing else, and a program cut short has cleared some of the
// marker's bits or none: the marker is then gone or the partition is exactly as
// it was. Only then is the sector erased.
//
// Every marker in the sector, at any byte, not only the word the SDK's crt0
// puts at 312: an image with more than one block carries more than one.
// The reads come first, all of them, before anything is programmed.
//
// DEVICE-UNCONFIRMED: the host proves the order (powercut_test); that the boot
// ROM then passes over a partition whose marker is zero is RP2350 datasheet
// 5.9.5 and has not been cut on a board.
static inline __attribute__((always_inline))
void ab_unmark_and_erase(uint32_t part_off, const volatile uint8_t *sector0) {
    uint32_t at[AB_LEAVE_MARKS];
    uint32_t n = 0;
    for (uint32_t i = 0; i + 4 <= FLASH_SECTOR_SIZE && n < AB_LEAVE_MARKS; i++)
        if (sector0[i] == 0xd3 && sector0[i + 1] == 0xde && sector0[i + 2] == 0xff && sector0[i + 3] == 0xff)
            at[n++] = i;
    for (uint32_t k = 0; k < n; k++) {
        uint8_t page[FLASH_PAGE_SIZE];
        uint32_t in = at[k] % FLASH_PAGE_SIZE;
        for (uint32_t j = 0; j < FLASH_PAGE_SIZE; j++) page[j] = (j >= in && j < in + 4) ? 0x00 : 0xff;
        flash_range_program(part_off + at[k] - in, page, FLASH_PAGE_SIZE);
    }
    flash_range_erase(part_off, FLASH_SECTOR_SIZE);
}

#endif
