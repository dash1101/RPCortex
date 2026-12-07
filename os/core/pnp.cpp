// Plug and play: what is on an I2C bus. See pnp.h for the rules every probe keeps.
#include "pnp.h"

#include <stddef.h>

// --- what may answer where -------------------------------------------------------
//
// Address ranges and the parts commonly found there, from the parts' datasheets. A
// range lists every part a hobbyist module puts there that this table knows of, so
// a person is told the candidates rather than a guess. `driver` names the driver
// package when one exists (or is designed: `driver scan` says whether the
// repository has it), with its class.
struct Known {
    uint8_t     lo, hi;
    const char *device;
    const char *driver;
    const char *cls;
    const char *note;
};

static const Known kKnown[] = {
    {0x0d, 0x0d, "QMC5883L compass", nullptr, nullptr, nullptr},
    {0x1e, 0x1e, "HMC5883L compass", nullptr, nullptr, nullptr},
    {0x20, 0x23, "PCF8574 / MCP23017 pin expander", nullptr, nullptr, nullptr},
    // A PN532 board in I2C mode answers at 0x24 (0x48 in 8-bit terms), inside the
    // expanders' range: both are listed. Its driver is the firmware's own `nfc`.
    {0x24, 0x24, "PN532 NFC reader, or a PCF8574 / MCP23017 pin expander", "nfc", "built-in",
     "nfc is in the firmware (the add-on drivers feature), not a package"},
    {0x25, 0x27, "PCF8574 / MCP23017 pin expander (an LCD backpack at 0x27)", nullptr, nullptr, nullptr},
    // TSL2561 is why there is no ID read here: its command byte 0xC0 would clear
    // an interrupt. VL53L0X reads its model ID at 0xC0.
    {0x29, 0x29, "VL53L0X distance sensor, or a TSL2561 / TCS34725 light sensor", nullptr, nullptr, nullptr},
    {0x38, 0x3b, "PCF8574A pin expander, or an AHT10/20 sensor at 0x38", nullptr, nullptr, nullptr},
    // SSD1306, SSD1309 and SH1106 share these and answer nothing that names them.
    {0x3c, 0x3d, "OLED panel (SSD1306, SSD1309 or SH1106)", "oled", "display",
     "the three cannot be told apart: 'driver use display oled kind=ssd1309', then 'display test'"},
    {0x3e, 0x3f, "PCF8574A pin expander (an LCD backpack at 0x3f)", nullptr, nullptr, nullptr},
    {0x40, 0x40, "INA219 current sensor, HTU21D / Si7021 humidity, or PCA9685 PWM", nullptr, nullptr, nullptr},
    {0x41, 0x43, "INA219 current sensor or PCA9685 PWM", nullptr, nullptr, nullptr},
    {0x44, 0x45, "SHT3x temperature and humidity", nullptr, nullptr, nullptr},
    {0x48, 0x4b, "ADS1115 ADC, TMP102 / LM75 thermometer or PCF8591", nullptr, nullptr, nullptr},
    {0x50, 0x57, "EEPROM (24Cxx), also on most DS3231 clock modules", nullptr, nullptr, nullptr},
    {0x5a, 0x5a, "MLX90614 thermometer or CCS811 air quality", nullptr, nullptr, nullptr},
    {0x5c, 0x5c, "BH1750 light sensor (also 0x23) or AM2320", nullptr, nullptr, nullptr},
    {0x60, 0x60, "Si5351 clock generator or MCP4725 DAC", nullptr, nullptr, nullptr},
    {0x68, 0x69, "MPU-6050/6500/9250 motion sensor, or a DS3231 / DS1307 / PCF8523 clock", nullptr, nullptr, nullptr},
    {0x70, 0x77, "TCA9548A I2C multiplexer", nullptr, nullptr, nullptr},
    {0x76, 0x77, "BME280 / BMP280 / BME680 / BMP180, DPS310, SPL06 or MS5611 pressure sensor",
     "bme280", "sensor", nullptr},
};

// --- ID registers that are safe to read -------------------------------------------
//
// One byte written (the register's number) and one read. `asked`: one chip known at
// the address does not treat the byte as a register pointer, so it is read only
// with --id, and `caution` says which and why.
struct IdValue { uint8_t id; const char *device; const char *driver; const char *cls; };

struct IdProbe {
    uint8_t        lo, hi, reg;
    bool           asked;
    const char    *caution;
    const IdValue *ids;
    int            n;
};

// 0x68/0x69, WHO_AM_I at 0x75 (InvenSense MPU-6050 register map 4.32: 0x68;
// MPU-6500 and MPU-9250 register maps: 0x70 and 0x71; MPU-9255: 0x73). The clocks
// that share the address (DS3231, DS1307, PCF8523) take the first byte of a write
// as the register pointer and nothing else, so reading it changes nothing there.
static const IdValue kMpu[] = {
    {0x68, "MPU-6050 motion sensor", nullptr, nullptr},
    {0x70, "MPU-6500 motion sensor", nullptr, nullptr},
    {0x71, "MPU-9250 motion sensor", nullptr, nullptr},
    {0x73, "MPU-9255 motion sensor", nullptr, nullptr},
};
// 0x76/0x77, chip_id at 0xD0 (Bosch BME280 datasheet 5.4.1: 0x60; BMP280 3.3.1 and
// 4.3.1: 0x58, engineering samples 0x56/0x57; BME680 5.3.4: 0x61; BMP180 5.4: 0x55).
// DPS310 and SPL06 keep registers below 0x40, and 0xD0 only moves their pointer.
// An MS5611 reads every byte written as a command, and 0xD0 is not one of its
// commands (MS5611-01BA03 datasheet, "Commands"): undefined, so asked for.
static const IdValue kBosch[] = {
    {0x60, "BME280 temperature, humidity and pressure", "bme280", "sensor"},
    {0x58, "BMP280 temperature and pressure", "bme280", "sensor"},
    {0x56, "BMP280 (engineering sample)", "bme280", "sensor"},
    {0x57, "BMP280 (engineering sample)", "bme280", "sensor"},
    {0x61, "BME680 gas, temperature, humidity and pressure", nullptr, nullptr},
    {0x55, "BMP180 temperature and pressure", nullptr, nullptr},
};

static const IdProbe kIdProbes[] = {
    {0x68, 0x69, 0x75, false, nullptr, kMpu, (int)(sizeof(kMpu) / sizeof(kMpu[0]))},
    {0x76, 0x77, 0xd0, true,
     "an MS5611 at this address would take the byte 0xD0 as a command it does not have",
     kBosch, (int)(sizeof(kBosch) / sizeof(kBosch[0]))},
};

static const Known *known(uint8_t a) {
    // The last match wins: a narrow entry after a wide one (0x76 inside 0x70-0x77).
    const Known *k = nullptr;
    for (const Known &x : kKnown)
        if (a >= x.lo && a <= x.hi) k = &x;
    return k;
}

static const IdProbe *id_probe(uint8_t a) {
    for (const IdProbe &p : kIdProbes)
        if (a >= p.lo && a <= p.hi) return &p;
    return nullptr;
}

bool pnp_probe_writes(uint8_t addr, bool ids, uint8_t *reg) {
    const IdProbe *p = id_probe(addr);
    if (!p || (p->asked && !ids)) return false;
    if (reg) *reg = p->reg;
    return true;
}

const char *pnp_probe_caution(uint8_t addr) {
    const IdProbe *p = id_probe(addr);
    return p && p->asked ? p->caution : nullptr;
}

int pnp_scan_i2c(const PnpBus *bus, PnpFound *out, int max, bool ids) {
    if (!bus || !bus->read) return 0;
    int found = 0;
    for (int a = PNP_FIRST; a <= PNP_LAST; a++) {
        uint8_t b = 0;
        if (bus->read(bus->ctx, (uint8_t)a, &b, 1) <= 0) continue;
        if (found < max && out) {
            PnpFound &f = out[found];
            const Known *k = known((uint8_t)a);
            f.addr = (uint8_t)a;
            f.id_read = false;
            f.id_reg = 0;
            f.id = 0;
            f.device = k ? k->device : nullptr;
            f.driver = k ? k->driver : nullptr;
            f.cls = k ? k->cls : nullptr;
            f.note = k ? k->note : nullptr;
            uint8_t reg;
            if (bus->write && pnp_probe_writes((uint8_t)a, ids, &reg) &&
                bus->write(bus->ctx, (uint8_t)a, &reg, 1) > 0 &&
                bus->read(bus->ctx, (uint8_t)a, &b, 1) > 0) {
                f.id_read = true;
                f.id_reg = reg;
                f.id = b;
                const IdProbe *p = id_probe((uint8_t)a);
                for (int i = 0; i < p->n; i++) {
                    if (p->ids[i].id != b) continue;
                    f.device = p->ids[i].device;
                    f.driver = p->ids[i].driver;
                    f.cls = p->ids[i].cls;
                    break;
                }
            }
        }
        found++;
    }
    return found;
}
