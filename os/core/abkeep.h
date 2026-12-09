// The firmware an A/B switch left behind, when the boot ROM cleared its first
// sector. Pure (no flash, no files) so the host tests can check it; update.cpp
// does the reading and writing.
//
// An image of the SAME build as the running one (the usual `features add`) has
// the same IMAGE_DEF version, so the boot ROM would not prefer it on a normal
// restart: it is started with a flash-update boot, and the boot ROM then erases
// the first 4 KB of the partition it left (RP2350 datasheet 5.1.16). The rest
// of the old firmware is still there. update.cpp saves that sector to the
// filesystem before the restart; going back writes it into place again, once
// the partition with the saved sector in it hashes to what was recorded.
#ifndef RPC_ABKEEP_H
#define RPC_ABKEEP_H

#include <stdint.h>
#include <stdbool.h>

#define AB_KEEP_SECTOR 4096u

enum AbKeep {
    AB_KEEP_GONE = 0,      // neither as it is nor with the saved sector: written over
    AB_KEEP_INTACT,        // the partition hashes to the record as it is
    AB_KEEP_RESTORABLE,    // it does once the saved sector is written back
};

// `part` is the partition as it reads now, `len` the firmware's length and
// `sha` the SHA-256 recorded before the restart. `saved` is the sector saved
// then, or null. A restorable partition must read erased where the saved
// sector goes: anything else there was written after the switch, and putting
// the old sector over it is not going back, it is a third thing.
AbKeep ab_keep_check(const uint8_t *part, uint32_t len, const uint8_t sha[32],
                     const uint8_t *saved, void (*alive)(void));

#endif  // RPC_ABKEEP_H
