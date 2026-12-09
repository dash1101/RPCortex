// The final copy of an update on a board without A/B partitions (the RP2040
// boards, and an RP2350 still on the old layout): the staged image, read from
// the staging slot, written over the firmware at offset 0. shell/update.cpp's
// apply_staged runs it from RAM with interrupts off.
//
// Here rather than in update.cpp so the host can cut it at every point
// (os/host/powercut_test.cpp). It needs flash_range_program and
// flash_range_erase in scope, and is always inlined: nothing in flash may be
// called once the firmware region has been erased.
//
// THE ORDER IS THE POINT. There is no second image to start, so a power cut in
// the middle cannot leave a board that runs; what it can leave is a board that
// comes back on its own as the RPI-RP2 drive, ready for the image to be copied
// on again. The boot ROM starts the firmware only if the first 256 bytes (boot2,
// the flash setup) end in their CRC-32, and when they do not it goes to USB
// boot by itself, as a board with blank flash does. So:
//
//   1. The old boot2's CRC word is programmed to zero (a page of 0xff with
//      zeros at 252..255: program is AND, so nothing else changes). From the
//      moment any bit of it clears, the ROM refuses the old firmware. A cut
//      before that leaves the old firmware whole.
//   2. The whole firmware region is erased.
//   3. Every sector but the first is written, then the first sector without its
//      first page, then that page (the new boot2, CRC last) on its own.
//
// It used to erase and then write from offset 0 up, so boot2 and the vector
// table were back first: a cut anywhere in the remaining seconds left a boot2
// the ROM accepted, jumping into a half-written image that hung, and only
// BOOTSEL (the button, held while plugging in) got the board back.
//
// A cut inside step 3's last program leaves a torn boot2, which fails its CRC
// unless every bit of it landed. DEVICE-UNCONFIRMED: the host proves the order;
// the ROM's fallback to USB boot on a bad CRC is the RP2040 datasheet's flash
// boot sequence and what a blank board does, but no copy has been cut on a
// board.
#ifndef RPC_FWCOPY_H
#define RPC_FWCOPY_H

#include <stdint.h>
#include "hardware/flash.h"

#define FWCOPY_BOOT2_CRC 252u      // where boot2's CRC-32 is, in the first page
#define FWCOPY_MARKS     8

static inline __attribute__((always_inline))
bool fwcopy_is_marker(const volatile uint8_t *p) {
    return p[0] == 0xd3 && p[1] == 0xde && p[2] == 0xff && p[3] == 0xff;
}

static inline __attribute__((always_inline))
void fwcopy_fill(uint8_t *buf, const volatile uint8_t *stage, uint32_t at, uint32_t len) {
    for (uint32_t i = 0; i < FLASH_SECTOR_SIZE; i++)
        buf[i] = (at + i < len) ? stage[at + i] : 0xff;
}

// `stage` is the staged image as readable while flash is being written (the
// SDK puts XIP back after each operation); `now0` is flash offset 0 as it is
// before anything is written; `buf` is a sector of RAM.
//
// `rp2040` picks what the boot ROM checks. The RP2040's is boot2's CRC, as
// above. The RP2350's (this copy runs there only to move a board from before
// A/B onto partitions) is a block start marker, 0xffffded3, in the first 4 KB:
// there step 1 programs every marker in the old first sector to zero instead
// (core/ableave.h explains why that is safe), and in step 3 the pages of the
// new first sector that hold a marker go last rather than page 0, so the
// vectors in front of a marker are always there before it is.
static inline __attribute__((always_inline))
void fwcopy_apply(const volatile uint8_t *stage, uint32_t len, const volatile uint8_t *now0,
                  uint8_t *buf, bool rp2040) {
    uint32_t total = (len + FLASH_SECTOR_SIZE - 1) & ~(FLASH_SECTOR_SIZE - 1);

    // 1. What the ROM checks in the old firmware, made to fail.
    if (rp2040) {
        for (uint32_t i = 0; i < FLASH_PAGE_SIZE; i++) buf[i] = (i >= FWCOPY_BOOT2_CRC) ? 0x00 : 0xff;
        flash_range_program(0, buf, FLASH_PAGE_SIZE);
    } else {
        uint32_t at[FWCOPY_MARKS], n = 0;
        for (uint32_t i = 0; i + 4 <= FLASH_SECTOR_SIZE && n < FWCOPY_MARKS; i++)
            if (fwcopy_is_marker(now0 + i)) at[n++] = i;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t in = at[k] % FLASH_PAGE_SIZE;
            for (uint32_t j = 0; j < FLASH_PAGE_SIZE; j++) buf[j] = (j >= in && j < in + 4) ? 0x00 : 0xff;
            flash_range_program(at[k] - in, buf, FLASH_PAGE_SIZE);
        }
    }

    // 2.
    flash_range_erase(0, total);

    // 3. Every sector but the first, then the first: the pages the ROM checks last.
    for (uint32_t at = FLASH_SECTOR_SIZE; at < total; at += FLASH_SECTOR_SIZE) {
        fwcopy_fill(buf, stage, at, len);
        flash_range_program(at, buf, FLASH_SECTOR_SIZE);
    }
    fwcopy_fill(buf, stage, 0, len);
    uint32_t last = 0;                             // a bit per page of the first sector
    if (rp2040) last = 1u;
    else
        for (uint32_t i = 0; i + 4 <= FLASH_SECTOR_SIZE; i++)
            if (fwcopy_is_marker(buf + i)) last |= 1u << (i / FLASH_PAGE_SIZE);
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t p = 0; p < FLASH_SECTOR_SIZE / FLASH_PAGE_SIZE; p++)
            if (((last >> p) & 1u) == (uint32_t)pass)
                flash_range_program(p * FLASH_PAGE_SIZE, buf + p * FLASH_PAGE_SIZE, FLASH_PAGE_SIZE);
}

#endif
