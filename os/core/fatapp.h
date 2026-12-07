// Fat packages: one .app file holding a build of the same package for each
// kind of board, of which a board keeps only the one it runs best.
//
// The format, the rule for choosing and the tools that make one are in
// tools/fatapp.py, which is the reference; this is the same thing for the
// device, and the two are kept in step (fatapp_test checks a file the Python
// wrote). In short, little-endian:
//
//     0  "RPCF"   4  format (1)   6  slice count (1-8)
//     8  per slice, 52 bytes: target (12, NUL-padded), offset, size, SHA-256
//
// Firmware from before fat packages reads the file as an ELF object or a
// WebAssembly module, finds it is neither, and refuses it ("not an ELF file").
//
// Pure: no storage, no hardware. pkg.cpp reads the header and copies the slice.
#ifndef RPC_FATAPP_H
#define RPC_FATAPP_H

#include <stdint.h>
#include <stdbool.h>

#define FATAPP_FORMAT   1
#define FATAPP_MAX      8
#define FATAPP_HEAD     8
#define FATAPP_ENTRY    52
#define FATAPP_HEAD_MAX (FATAPP_HEAD + FATAPP_MAX * FATAPP_ENTRY)

struct FatSlice {
    char     target[12];      // armv6m, armv8m, wasm, xtensa; NUL-terminated here
    uint32_t offset;
    uint32_t size;
    uint8_t  sha256[32];
};

// Whether the first bytes of a file are a fat package's.
bool fatapp_is(const uint8_t *head, uint32_t n);

// Read the slice table from the first `n` bytes of a file `file_size` long.
// Returns how many slices (filled into out[0..]), or -1 for anything a device
// must not trust: another format, a slice outside the file, a repeated target.
int fatapp_parse(const uint8_t *head, uint32_t n, uint32_t file_size,
                 FatSlice *out, int max);

// How well a build for `target` runs on a board whose processor is `my_arch`:
// 3 its own, 2 armv6m on an armv8m board (ARMv8-M runs ARMv6-M code), 1
// WebAssembly (every board, through the wasm package), 0 not at all. The
// package repository's builds are chosen by the same table (repoindex).
int fatapp_rank(const char *target, const char *my_arch);

// The slice to install on a `my_arch` board, or -1 when it runs none of them.
int fatapp_pick(const FatSlice *s, int count, const char *my_arch);

#endif  // RPC_FATAPP_H
