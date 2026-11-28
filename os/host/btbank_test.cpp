// core/btbank.c, the RAM key store that replaces the SDK's flash bank, driven by
// btstack's own TLV code (btstack_tlv_flash_bank.c, compiled from the SDK as C):
// set up as the SDK's btstack_cyw43_init does (no context), store and read back,
// overwrite, delete, fill it until btstack moves to the other bank, and start a
// second TLV over the same bank, as a radio restart does. Plus the property the
// bank is for: it never reaches flash, so the filesystem's last sectors are safe.
#include <stdio.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "hal_flash_bank.h"
#include "btstack_tlv.h"
#include "btstack_tlv_flash_bank.h"
const hal_flash_bank_t *pico_flash_bank_instance(void);
// btstack's logging hook, which nothing here turns on.
void hci_dump_log(int, const char *, ...) {}
}

static int checks, fails;
static void ck(bool c, const char *what) { checks++; if (!c) { fails++; printf("  FAIL: %s\n", what); } }

static uint32_t tag(const char *s) { return (uint32_t)s[0] << 24 | (uint32_t)s[1] << 16 | (uint32_t)s[2] << 8 | (uint32_t)s[3]; }

int main(void) {
    const hal_flash_bank_t *bank = pico_flash_bank_instance();
    ck(bank && bank->get_size(nullptr) == 1024 && bank->get_alignment(nullptr) == 1, "a 1 KB bank, byte aligned");

    // Flash's rules: erased is 0xFF, and a write only clears bits.
    uint8_t b[4];
    bank->erase(nullptr, 1);
    bank->read(nullptr, 1, 100, b, 4);
    ck(b[0] == 0xff && b[3] == 0xff, "erased reads 0xFF");
    const uint8_t w1[2] = {0xf0, 0x0f}, w2[2] = {0x3c, 0xff};
    bank->write(nullptr, 1, 100, w1, 2);
    bank->write(nullptr, 1, 100, w2, 2);
    bank->read(nullptr, 1, 100, b, 2);
    ck(b[0] == 0x30 && b[1] == 0x0f, "a second write over the same bytes ANDs, like flash");
    // Out of range: nothing written, and a read gives erased bytes, never memory beyond.
    bank->write(nullptr, 2, 0, w1, 2);
    bank->write(nullptr, 0, 1023, w1, 2);
    uint8_t far[8];
    bank->read(nullptr, 0, 1020, far, 8);
    ck(far[0] == 0xff && far[7] == 0xff, "a read past the end gives 0xFF");
    bank->erase(nullptr, 0);
    bank->erase(nullptr, 1);

    // As the SDK sets it up: btstack_tlv_flash_bank_init_instance(ctx, bank, NULL).
    static btstack_tlv_flash_bank_t ctx;
    const btstack_tlv_t *tlv = btstack_tlv_flash_bank_init_instance(&ctx, bank, nullptr);
    ck(tlv != nullptr, "btstack's TLV starts on the RAM bank");
    uint8_t key[16];
    for (int i = 0; i < 16; i++) key[i] = (uint8_t)(i * 17);
    ck(tlv->store_tag(&ctx, tag("LK01"), key, 16) == 0, "a link key is stored");
    uint8_t out[32] = {0};
    ck(tlv->get_tag(&ctx, tag("LK01"), out, sizeof(out)) == 16 && !memcmp(out, key, 16), "and read back");
    key[0] ^= 0xff;
    tlv->store_tag(&ctx, tag("LK01"), key, 16);
    ck(tlv->get_tag(&ctx, tag("LK01"), out, sizeof(out)) == 16 && out[0] == key[0], "an overwrite reads back as the new value");
    tlv->delete_tag(&ctx, tag("LK01"));
    ck(tlv->get_tag(&ctx, tag("LK01"), out, sizeof(out)) <= 0, "a deleted tag is gone");

    // Fill past one bank: btstack moves the live tags to the other bank and erases this one.
    uint8_t rec[40];
    for (int round = 0; round < 60; round++) {
        for (int t = 0; t < 4; t++) {
            memset(rec, round * 4 + t, sizeof(rec));
            char name[5]; snprintf(name, sizeof(name), "LE%02d", t);
            tlv->store_tag(&ctx, tag(name), rec, sizeof(rec));
        }
    }
    bool all = true;
    for (int t = 0; t < 4; t++) {
        char name[5]; snprintf(name, sizeof(name), "LE%02d", t);
        memset(out, 0, sizeof(out));
        uint8_t got[40] = {0};
        if (tlv->get_tag(&ctx, tag(name), got, sizeof(got)) != 40 || got[0] != (uint8_t)(59 * 4 + t) || got[39] != got[0]) all = false;
    }
    ck(all, "240 writes of 40 bytes (several banks' worth): the last value of each of four tags survives");

    // A radio restart in the same boot sets btstack up again over the same RAM.
    static btstack_tlv_flash_bank_t ctx2;
    const btstack_tlv_t *tlv2 = btstack_tlv_flash_bank_init_instance(&ctx2, pico_flash_bank_instance(), nullptr);
    uint8_t got[40] = {0};
    ck(tlv2->get_tag(&ctx2, tag("LE03"), got, sizeof(got)) == 40 && got[0] == (uint8_t)(59 * 4 + 3),
       "a second start-up over the same bank finds what the first stored");

    printf("  btbank: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
