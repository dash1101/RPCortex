// btstack's key store, kept in RAM.
//
// The Pico SDK starts btstack with a "flash bank" for what it remembers between
// connections (Classic link keys, LE bonds): two 4 KB sectors at the end of flash,
// 12 KB from the end on the RP2350 and 8 KB on the RP2040. On this OS the
// filesystem runs to the end of flash, so those sectors are littlefs blocks. And
// every radio start-up (cyw43_arch_init, so every boot that joins Wi-Fi) runs
// btstack's setup, which ERASES the first sector and writes its own header there
// whenever it does not find one. A filesystem block holding data at that moment
// is lost without a word. Seen on a Pico 2 W: btstack's header ("BTstack") at
// flash offset 0x3FD000, between sectors holding littlefs data.
//
// Moving the bank would take 8 KB of flash nobody has, and the filesystem cannot
// shrink under the devices already using it. Nothing here needs bonds to survive
// a restart: the Bluetooth link to RPC Studio authenticates in its own channel
// (LINK.md, "Over Bluetooth"), and the audio sink pairs again on its next
// connection. So the bank is RAM, with flash's rules (erased is 0xFF, a write can
// only clear bits, which btstack's deletes rely on), and nothing btstack does
// reaches the flash. This file replaces the SDK's btstack_flash_bank.c in the
// build (os/CMakeLists.txt swaps it in), and bank_test checks it against
// btstack's own TLV code.
//
// The SDK's setup passes no context, so none is used.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "hal_flash_bank.h"

#define BTBANK_SIZE 1024u   // per bank: a few link keys and LE bonds, about 40-70 bytes each

static uint8_t g_bank[2][BTBANK_SIZE];
static bool    g_ready;

static bool in_range(int bank, uint32_t off, uint32_t n) {
    return bank >= 0 && bank <= 1 && off <= BTBANK_SIZE && n <= BTBANK_SIZE - off;
}

static uint32_t bb_size(void *ctx)  { (void)ctx; return BTBANK_SIZE; }
static uint32_t bb_align(void *ctx) { (void)ctx; return 1; }

static void bb_erase(void *ctx, int bank) {
    (void)ctx;
    if (bank >= 0 && bank <= 1) memset(g_bank[bank], 0xff, BTBANK_SIZE);
}

static void bb_read(void *ctx, int bank, uint32_t off, uint8_t *buf, uint32_t n) {
    (void)ctx;
    if (!in_range(bank, off, n)) { memset(buf, 0xff, n); return; }
    memcpy(buf, &g_bank[bank][off], n);
}

static void bb_write(void *ctx, int bank, uint32_t off, const uint8_t *data, uint32_t n) {
    (void)ctx;
    if (!in_range(bank, off, n)) return;
    for (uint32_t i = 0; i < n; i++) g_bank[bank][off + i] &= data[i];
}

static const hal_flash_bank_t k_bank = { bb_size, bb_align, bb_erase, bb_read, bb_write };

const hal_flash_bank_t *pico_flash_bank_instance(void) {
    if (!g_ready) { memset(g_bank, 0xff, sizeof(g_bank)); g_ready = true; }
    return &k_bank;
}
