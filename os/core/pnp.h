// Plug and play, the first part: finding out what is attached to an I2C bus, and
// which driver package goes with it, without disturbing any of it.
//
// `driver scan` (shell/driver.cpp) runs this over a bus whose pins a person named
// or the board profile gives. It never guesses pins, and nothing here writes a byte
// a device could act on:
//
//   PRESENCE is a one-byte READ at each address, 0x08 to 0x77 (the ones the I2C
//   specification leaves free). A read cannot change a device's state; it is what
//   i2cdetect uses for the EEPROM range, where a write would move a memory pointer.
//   An address that answers is present. 0x00-0x07 and 0x78-0x7F are never touched.
//
//   AN ID REGISTER is read only where every chip known to sit at that address
//   treats a one-byte write as "set the register pointer" and nothing more
//   (kIdProbes in pnp.cpp, which names them): one byte written, the register's
//   number, then one byte read. Everywhere else the scan reports the address and
//   the chips that use it, and says it cannot tell them apart. Where one known chip
//   reads that byte as something else (an MS5611 at 0x76 takes every byte as a
//   command), the ID is read only when asked for (`driver scan --id`, `ids`), and
//   the scan says which chip and what the byte would be to it.
//
// What a probe writes is in the table and in what `driver scan` prints, so
// nothing about it is hidden. The bus calls are a seam (PnpBus), so the whole
// scan runs on the host against pretend devices (os/host/pnp_test.cpp), which
// also records every byte written and checks it against the table.
//
// DEVICE-UNCONFIRMED: no module has been on a bus during a scan yet. Each chip's
// ID value is from its datasheet (named in pnp.cpp); an empty bus has been scanned
// on a board.
#ifndef RPC_PNP_H
#define RPC_PNP_H

#include <stdint.h>

// The bus, as the scan sees it. Each returns the bytes moved, 0 or less when the
// address did not acknowledge (or the bus failed).
struct PnpBus {
    void *ctx;
    int (*read)(void *ctx, uint8_t addr, uint8_t *buf, unsigned n);
    int (*write)(void *ctx, uint8_t addr, const uint8_t *buf, unsigned n);
};

#define PNP_FIRST 0x08
#define PNP_LAST  0x77

// What one address turned out to be.
struct PnpFound {
    uint8_t     addr;
    bool        id_read;      // an ID register was read (and `id` holds it)
    uint8_t     id_reg;       // which register
    uint8_t     id;
    const char *device;       // "BME280 temperature, humidity, pressure"; or the candidates
    const char *driver;       // the driver package for it, or nullptr when there is none yet
    const char *cls;          // its class ("display", "sensor", ...), nullptr with no driver
    const char *note;         // anything a person must decide (panels that look alike)
};

// Scan the bus: presence at every free address, then the ID register where it is
// safe. Fills up to `max` results in address order and returns how many answered
// (which may be more than `max`). Never writes outside kIdProbes.
// `ids`: also read the ID registers that are safe for most but not all of the chips
// at an address (kIdProbes' "asked" entries).
int pnp_scan_i2c(const PnpBus *bus, PnpFound *out, int max, bool ids);

// The register-pointer write the scan makes at `addr`, if any: true and the
// register's number, or false when only a read is done there. For `driver scan` to
// say what it wrote, and for the test to hold the scan to it.
bool pnp_probe_writes(uint8_t addr, bool ids, uint8_t *reg);

// Why an ID read at `addr` is left to `--id` (the chip that reads the byte as
// something else), or nullptr when it is read anyway or not at all.
const char *pnp_probe_caution(uint8_t addr);

#endif  // RPC_PNP_H
