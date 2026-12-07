# Drivers and plug and play

Drivers installed like packages instead of every program carrying its own, one
interface per kind of device, and a board that can tell what has been plugged into it
and offer the right driver. This document is the design; `driver`
(os/shell/driver.cpp), the display hub (os/shell/display.cpp, core/disphub) and the
`pnp` package (os/apps/pnp, core/pnp) are the parts built so far.

---

## 1. Drivers

### What a driver is

A **driver is a package** (PACKAGES.md) whose header says so:

```c
RPC_APP_VER_FLAGS("oled", "1.0", RPC_APP_F_DRIVER | RPC_APP_DRIVER_CLASS(RPC_DRIVER_DISPLAY));
```

`RPC_APP_F_DRIVER` (flag bit 24) and the four class bits (20-23) are header bits that firmware from before
API 1.36 ignores. The classes are `display`, `sensor`, `input`, `radio` and `storage`.

A package may not call into another package's code (an outer call's way out was
overwritten once, and nested package calls are refused since). So a driver cannot be a
library that programs link against. It runs its own task, and the firmware carries
work between it and the programs that use it: a **hub** per class. The display hub is
the first (PACKAGES.md, "The display"): a program draws with `fw_fb_*` and calls
`fw_display_show`; the driver attached with `fw_display_attach` loops on
`fw_display_wait` and puts each frame on its panel. A program written once works with
whichever panel is fitted. The other classes get their hubs with their first drivers:

| Class | Hub | First driver | Notes |
|---|---|---|---|
| display | `fw_display_*` (API 1.36) | `oled`: SSD1306, SSD1309, SH1106 over I2C | 128x64 mono; colour panels (ST7789) need frames handed over rather than copied: v2.1 |
| sensor | readings by name and unit, polled | `bme280` | |
| input | one event shape for keys, encoders and touch | Nova D1's encoder | |
| radio | sub-GHz and LoRa packets | the `peripherals` code, moved out | Nova D1 calls `fw_nfc_*` today |
| storage | block devices under a mount | the microSD driver | needs the mount to become a hub |

**The contract.** A driver registers a command with its own name that takes
`start [key=value ...]` and `stop`. `driver use` and the boot start it with that
command, so a driver needs nothing else from the OS to be started, stopped or
configured, and a person can run it by hand the same way.

### The command

```
driver [list]                          installed drivers and the repository's, by class
driver info <name>                     its class, version, and whether it is in use
sudo driver install <name>             from the repository
sudo driver remove <name>              stopped first if it is in use
sudo driver use <class> <name> [k=v]   the driver for that class: now and at every boot
sudo driver use <class> none           stop using one
driver scan i2c <sda> <scl> [--id]     what is attached (section 2)
```

- **Which driver serves a class** is `Driver.<Class>` in the registry: the package's name
  and its words, `oled kind=ssd1309 sda=4 scl=5`. Only sudo can write it. The line the
  boot runs is put together from a name that must be an installed driver of that class
  and words that can only be `key=value`, never from the registry text as it stands, so
  a value written by hand cannot become a command.
- **Available from the repository** means an index entry with `"kind": "driver"` and a
  `"class"`. Such entries are added to the package repository only once a firmware with
  API 1.36 is released: a package built for 1.36 is refused by older firmware.
- **Publishing a driver** to the package repository takes two changes there, made only
  once firmware with API 1.36 is released: the entry's `meta.json` gets
  `"kind": "driver", "class": "display"`, and `make_index.py` copies `class` into the
  index as it already copies `kind`. `oled` and `pnp` go up then.
- **The drivers feature.** The hub, `display`, `driver` and the scan's front end are a
  build feature, `drivers`, in no standard image yet: nothing published uses the hub
  until Nova D1 moves onto it, and its 8 KB did not fit the Pico 2 W beside the
  multiarch and autoswap work. A release publishes `pico2_w-nobta-drv` (in place of the Bluetooth audio player) and `pico2-noperiph-drv` (in place of the add-on drivers)
  (`sudo features add drivers` switches to them) and `pico-nosd-drv` (docs/FEATURES.md). Without it the commands say so and
  the `fw_display_*` calls answer "no display".

---

## 2. Plug and play

### How modules say what they are

Hobbyist modules carry no descriptor; the bus they are on and what answers there is all
there is. So identification is by bus, then address or chip select, then whatever the
chip will say about itself without being disturbed.

**I2C.** Every address from 0x08 to 0x77 is tried with a one-byte **read**: a device
acknowledges its address or does not, and a read cannot change its state (it is what
`i2cdetect` uses where a write would move an EEPROM's address pointer). Then, where it
is safe, an **ID register**:

| Address | Chips found there | ID read | What is written |
|---|---|---|---|
| 0x3C, 0x3D | SSD1306, SSD1309, SH1106 OLED controllers | none: they answer nothing that names them | nothing; the person chooses (`kind=`) and `display test` shows whether it is right |
| 0x68, 0x69 | MPU-6050/6500/9250/9255, DS3231, DS1307, PCF8523 | WHO_AM_I, register 0x75: 0x68 MPU-6050, 0x70 MPU-6500, 0x71 MPU-9250, 0x73 MPU-9255 | 0x75: a register pointer on every one of them |
| 0x76, 0x77 | BME280, BMP280, BME680, BMP180, DPS310, SPL06, MS5611 | chip_id, register 0xD0: 0x60 BME280, 0x58 BMP280, 0x61 BME680, 0x55 BMP180 | 0xD0, **only with `--id`**: an MS5611 takes every byte as a command and 0xD0 is not one of its commands |
| 0x29 | VL53L0X, TSL2561, TCS34725 | none | nothing: 0xC0, the VL53L0X's model-ID register, is a TSL2561 command that clears its interrupt |
| 0x24 | PN532 (I2C), PCF8574, MCP23017 | none | nothing; the PN532's GetFirmwareVersion is a command frame, harmless but a write, left out of a scan |
| 0x50 to 0x57 | 24Cxx EEPROMs, also on most DS3231 modules | none | nothing |

The rule the table keeps: **a probe written to an address must be harmless to every
chip known to sit there**, not just the one hoped for. Where one candidate would read
the byte differently, the probe waits for `--id` and the scan says which chip and why.
Values come from each chip's datasheet (named in core/pnp.cpp).

**SPI.** A chip select line is a choice someone made; nothing on an SPI bus answers
without one. So SPI is probed only on a chip select the board profile or the person
names, with the bus otherwise idle:

- CC1101 (sub-GHz): read the status registers PARTNUM (0x30) and VERSION (0x31) with the
  burst bit set (header byte 0xF0 and 0xF1): 0x00 and 0x14 (or 0x04 on older silicon).
  The header byte selects a read; nothing is written to the chip's registers.
- SX1276/77/78 (LoRa): RegVersion, 0x42, reads 0x12. A read (address bit 7 clear).
- A microSD card: CMD0 then CMD8. **CMD0 resets the card into SPI idle state**, so this
  is only ever done on a card the OS has not mounted, and the scan says it does it.

**UART.** Receive only, never transmit. A GPS module talks unprompted: listen at 9600
baud (then 38400, 115200) for up to two seconds for a line starting `$GP`, `$GN` or
`$GL` with a valid NMEA checksum. Anything else on the line is reported as "data, not
recognised".

### From a detection to a driver

- **The table** is part of the `pnp` package (core/pnp.cpp), so it is updated from the
  repository without a firmware release. The probing rules are in the same file and are
  tested on the host against pretend devices that log every byte written
  (os/host/pnp_test.cpp): presence is a read; an ID register is written only where the
  table says; `--id` adds only the cautious ones; nothing outside 0x08 to 0x77 is touched.
- **Driver names** in the table are package names. The repository index could also let a
  driver declare the chips it handles (`"devices": "bme280 bmp280"`) so that a new
  driver needs no new `pnp`; the probes themselves stay in `pnp`, because what is safe to
  write is a property of the address, not of the driver hoping to find something there.
- **Pins** come from the person (`driver scan i2c 4 5`) or the board profile
  (`Board.I2C` in the registry, `"<sda> <scl>"`, which only sudo can set). Nova D1's
  profiles (`novaboard`) name its buses; setting `Board.I2C` from the active profile is
  the D1 side of this. Nothing is probed on pins nobody named.
- **Consent.** A scan suggests; it never installs. `sudo driver install <name>` and
  `sudo driver use <class> <name>` are separate steps a person takes.

### What `driver scan` does today

1. Checks the two pins are free on this board (`fw_gpio_usable`) and are the SDA and SCL
   of one I2C block.
2. If a driver or a program already has that block, scans it as it stands and leaves it
   so (`--shared`). Otherwise, with only the pull-ups on and nothing driven, checks both
   lines idle high: a line held low has something on it, and the scan stops there.
3. Runs `pnp scan`: a read at every free address, the safe ID registers, then the pins go
   back to inputs with no pulls.
4. Prints each address, what it is or the candidates, the ID it read and the byte it wrote
   to read it, and the driver with its class.

DEVICE-UNCONFIRMED: no module has been on a bus during a scan. The empty bus has been
scanned on a board.

### Hot-plug or boot-time

I2C has no presence signal and most modules have no interrupt line, so true hot-plug
would mean polling the bus, which is traffic on a bus a driver may be using, forever.
The plan instead:

- **At boot, opt-in** (`Driver.Scan=on`): one presence-only scan of `Board.I2C` before
  the drivers start, and a line at the console when something answers that no installed
  driver claims.
- **On demand**: `driver scan`, and Nova D1's module screen.
- **Hot-plug where the hardware says so**: a card-detect switch for microSD, an
  interrupt or presence pin a board profile names. An edge on it runs the scan for that
  slot.
