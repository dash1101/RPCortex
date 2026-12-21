// core/pnp: the I2C scan behind `driver scan`, against pretend devices that keep a
// log of every byte written to them. The rules it is held to (pnp.h): presence is a
// read, never a write; an ID register is written only where the table says, and
// only the one byte; the cautious ones only with --id; nothing outside 0x08-0x77.
#include "pnp.h"

#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

static int g_checks, g_failed;
static void ck(bool ok, const char *what) {
    g_checks++;
    if (!ok) { g_failed++; printf("  FAIL: %s\n", what); }
}

// A device: an address, a register file a one-byte write points into, and what a
// read with no pointer set returns.
struct Dev {
    uint8_t addr;
    uint8_t regs[256];
    int     ptr;               // -1: no pointer written yet
};

struct Bus {
    std::vector<Dev> devs;
    std::vector<std::string> log;   // "W 76 d0", "R 3c"
    std::vector<uint8_t> touched;   // every address read or written
};

static Dev *find(Bus *b, uint8_t a) {
    for (Dev &d : b->devs) if (d.addr == a) return &d;
    return nullptr;
}

static int rd(void *ctx, uint8_t a, uint8_t *buf, unsigned n) {
    Bus *b = (Bus *)ctx;
    b->touched.push_back(a);
    char l[16]; snprintf(l, sizeof(l), "R %02x", a); b->log.push_back(l);
    Dev *d = find(b, a);
    if (!d) return -1;
    for (unsigned i = 0; i < n; i++) buf[i] = d->ptr >= 0 ? d->regs[(d->ptr + i) & 0xff] : 0xff;
    return (int)n;
}

static int wr(void *ctx, uint8_t a, const uint8_t *buf, unsigned n) {
    Bus *b = (Bus *)ctx;
    b->touched.push_back(a);
    std::string l = "W";
    char h[8];
    snprintf(h, sizeof(h), " %02x", a); l += h;
    for (unsigned i = 0; i < n; i++) { snprintf(h, sizeof(h), " %02x", buf[i]); l += h; }
    b->log.push_back(l);
    Dev *d = find(b, a);
    if (!d) return -1;
    if (n >= 1) d->ptr = buf[0];
    return (int)n;
}

static Dev dev(uint8_t a) { Dev d; d.addr = a; memset(d.regs, 0, sizeof(d.regs)); d.ptr = -1; return d; }

static int writes(const Bus &b) {
    int n = 0;
    for (const std::string &l : b.log) if (l[0] == 'W') n++;
    return n;
}

int main(void) {
    // An empty bus: 112 reads, no writes, nothing found.
    {
        Bus b;
        PnpBus bus{&b, rd, wr};
        PnpFound f[8];
        ck(pnp_scan_i2c(&bus, f, 8, false) == 0, "an empty bus finds nothing");
        ck(b.log.size() == (size_t)(PNP_LAST - PNP_FIRST + 1) && writes(b) == 0,
           "an empty bus: one read per free address and no writes");
        bool outside = false;
        for (uint8_t a : b.touched) if (a < PNP_FIRST || a > PNP_LAST) outside = true;
        ck(!outside, "the reserved addresses are never touched");
    }

    // A Phylax D1-like bus: the OLED at 0x3c, a BME280 at 0x76, an MPU-6050 at 0x68
    // and a DS3231 module (clock at 0x68 would clash; here its EEPROM at 0x57).
    {
        Bus b;
        Dev oled = dev(0x3c);
        Dev bme = dev(0x76); bme.regs[0xd0] = 0x60;
        Dev mpu = dev(0x68); mpu.regs[0x75] = 0x68;
        Dev eep = dev(0x57);
        b.devs = {oled, bme, mpu, eep};
        PnpBus bus{&b, rd, wr};
        PnpFound f[8];
        int n = pnp_scan_i2c(&bus, f, 8, false);
        ck(n == 4, "four answer");
        ck(n == 4 && f[0].addr == 0x3c && f[1].addr == 0x57 && f[2].addr == 0x68 && f[3].addr == 0x76,
           "in address order");
        ck(f[0].driver && !strcmp(f[0].driver, "oled") && !strcmp(f[0].cls, "display") && f[0].note,
           "the OLED: driver oled, class display, and a note that the panels look alike");
        ck(!f[0].id_read, "nothing is written to the OLED");
        ck(f[2].id_read && f[2].id_reg == 0x75 && f[2].id == 0x68 && strstr(f[2].device, "MPU-6050"),
           "the MPU-6050 by its WHO_AM_I");
        ck(!f[3].id_read && strstr(f[3].device, "BME280") && strstr(f[3].device, "MS5611"),
           "0x76 without --id: not read, and the candidates named, MS5611 among them");
        ck(!strcmp(f[3].driver, "bme280"), "and the driver the range suggests");
        ck(!f[1].id_read && strstr(f[1].device, "EEPROM"), "the EEPROM: read only");
        // Exactly one write: the MPU's register pointer.
        int w = 0; bool ok = true;
        for (const std::string &l : b.log) if (l[0] == 'W') { w++; ok = ok && l == "W 68 75"; }
        ck(w == 1 && ok, "the only write is 0x75 to 0x68");

        // With --id: 0x76 is read too, by its chip_id.
        Bus b2; b2.devs = {oled, bme, mpu, eep};
        PnpBus bus2{&b2, rd, wr};
        n = pnp_scan_i2c(&bus2, f, 8, true);
        ck(f[3].id_read && f[3].id_reg == 0xd0 && f[3].id == 0x60 && !strcmp(f[3].device,
           "BME280 temperature, humidity and pressure"), "--id: the BME280 by its chip_id");
        int w2 = 0; bool ok2 = true;
        for (const std::string &l : b2.log)
            if (l[0] == 'W') { w2++; ok2 = ok2 && (l == "W 68 75" || l == "W 76 d0"); }
        ck(w2 == 2 && ok2, "--id: the two register pointers and nothing else");
    }

    // A BMP280 and an unknown ID: named by ID, or left as the candidates.
    {
        Bus b;
        Dev bmp = dev(0x77); bmp.regs[0xd0] = 0x58;
        Dev clock = dev(0x68); clock.regs[0x75] = 0x12;     // a DS3231's register there
        b.devs = {bmp, clock};
        PnpBus bus{&b, rd, wr};
        PnpFound f[4];
        pnp_scan_i2c(&bus, f, 4, true);
        ck(f[1].id_read && strstr(f[1].device, "BMP280") && !strcmp(f[1].driver, "bme280"), "BMP280 at 0x77");
        ck(f[0].id_read && f[0].id == 0x12 && strstr(f[0].device, "DS3231") && !f[0].driver,
           "an ID nobody knows: the candidates stay, with no driver");
    }

    // Every address the scan writes to is in the table, with one register.
    {
        int writers = 0;
        for (int a = 0; a < 0x80; a++) {
            uint8_t r;
            if (pnp_probe_writes((uint8_t)a, true, &r)) {
                writers++;
                ck(a >= PNP_FIRST && a <= PNP_LAST, "a writer is in the free range");
            }
            // Without --id, only the ones with no caution.
            if (pnp_probe_writes((uint8_t)a, false, &r)) ck(!pnp_probe_caution((uint8_t)a), "no caution without --id");
        }
        ck(writers == 4, "four addresses take a register pointer: 0x68, 0x69, 0x76, 0x77");
        ck(pnp_probe_caution(0x76) && strstr(pnp_probe_caution(0x76), "MS5611"), "0x76's caution names the chip");
        ck(!pnp_probe_writes(0x29, true, nullptr), "0x29 is never written: a TSL2561 would clear an interrupt");
    }

    // More devices than room: counted, and the array never overrun.
    {
        Bus b;
        for (int a = 0x10; a < 0x20; a++) b.devs.push_back(dev((uint8_t)a));
        PnpBus bus{&b, rd, wr};
        PnpFound f[3];
        ck(pnp_scan_i2c(&bus, f, 3, false) == 16 && f[2].addr == 0x12, "16 counted, 3 kept");
        ck(pnp_scan_i2c(nullptr, f, 3, false) == 0, "no bus, nothing");
    }

    printf("pnp_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
