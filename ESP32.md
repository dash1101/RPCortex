# The ESP32 port (v2.1)

Vela II runs on the RP2040 and RP2350. The ESP32 family is the next platform, and
it is a MINOR version on its own (v2.1) because it is a different processor, SDK and
radio. This is what the port involves, in what order, and how working on it fits the
same commands used for the Picos.

## The first board: ESP32-S3 N16R8

The board the port is developed on, as `rpc esp info` reads it:

| | |
|---|---|
| Chip | ESP32-S3 (QFN56), revision v0.2: two Xtensa LX7 cores at 240 MHz, plus an LP core |
| RAM | 512 KB on the chip, and **8 MB of PSRAM** in the package (octal) |
| Flash | **16 MB**, quad SPI |
| Radio | Wi-Fi, and Bluetooth 5 (LE only: the S3 has no Bluetooth Classic) |
| USB | two USB-C ports on the common DevKitC-1-style boards: one through a USB-serial chip (a CH343 here), one the S3's own USB |
| LED | an RGB (WS2812) LED; GPIO 48 on most N16R8 boards, to be confirmed on this one |

Notes that shape the port:

- **GPIO 35, 36 and 37 belong to the octal PSRAM** on an N16R8 and cannot be used.
  The board profile marks them as taken, the way the Pico W's radio pins are.
- **8 MB of PSRAM changes the memory picture.** On this board the swap file and
  most of the memory tricks the Picos need are unnecessary; large packages, a big
  screen buffer and a full TLS stack fit at once. PSRAM is slower than the chip's
  own RAM, so the kernel, stacks and interrupt paths stay in internal RAM, and big
  buffers and package data go to PSRAM.
- **No Bluetooth Classic on the S3** (`btclassic` and `btaudio` are not offered on
  this board). Bluetooth LE and the link to RPC Studio work as on the Picos.
- The original ESP32 has Classic; the C5/C6 are RISC-V. The S3 comes first.

## What moves, and what is rewritten

Measured 2026-12-05: of the 155 OS source files (packages and host tests left out),
112 include nothing from the Pico SDK and already compile on a PC for the host test
suites. They move over unchanged: the shell, the registry, accounts, sudo, the link
protocol, SSH, TLS glue, the TUI layer, littlefs and the package loader's format
handling.

The other 43 are the port:

| Layer | RP2 today | ESP32 |
|---|---|---|
| Boot, clocks, watchdog | `main.cpp`, `kernel/`, `task_rp2.cpp` | ESP-IDF's startup; the OS runs as one FreeRTOS task per core, its own scheduler inside |
| Context switch | PendSV/ARMv6-M and ARMv8-M assembly | Xtensa windowed-register switch, or (first) cooperative tasks on FreeRTOS tasks |
| Storage | `storage.cpp` on raw flash with `flash_safe_execute` | littlefs over ESP-IDF's `esp_partition` API (the cache handles the other core) |
| USB console and drive | TinyUSB, Pico glue | TinyUSB through ESP-IDF's `tinyusb` component on the S3's own USB; the CH343 port is a plain UART console |
| Network | cyw43 + lwIP | ESP-IDF Wi-Fi + its lwIP (the same lwIP API the network layer already uses) |
| Bluetooth | btstack on cyw43 | NimBLE (ESP-IDF's LE stack) behind the same link service |
| Memory protection | MPU (RP2350), stack guards (RP2040) | ESP32-S3's PMS / world controller; stack guards first |
| Packages | ARMv6-M `.app` | an Xtensa slice of a fat package (ARCHITECTURE.md, "One package, many devices") |

`os/hal/` becomes the boundary: one header per layer, an `rp2/` and an `esp32/`
implementation, and the host build as the third, which is what keeps the boundary
honest (anything the host build needs a stub for is platform code).

## Order of work

1. **Board profile and tooling** (done): `rpc esp info | backup | flash`, `rpc
   ports` lists ESP32 boards, `rpc flash` writes an ESP image through esptool,
   backing the board up first.
2. **The HAL boundary on the RP2 side**, with no behaviour change: move the 43
   files' platform calls behind `os/hal/`. The four boards' pretest proves nothing
   moved.
3. **ESP-IDF build**: `./build.sh esp32s3` drives `idf.py` with the same feature
   table (`tools/features.py` gains the board), producing a merged image that
   `rpc flash` already knows how to write.
4. **A console and a shell on the S3**, cooperative tasks, littlefs, no network:
   the host suites' code running on the chip.
5. **Wi-Fi and the network layer**, then SSH and TLS (which come with it).
6. **Packages**: the Xtensa slice in fat packages, the loader's relocations for
   Xtensa, `pkgcheck` for Xtensa.
7. **Bluetooth LE** (NimBLE) and the link service.
8. **Preemption and protection** on Xtensa.
9. `pretest --flash` and `release.py` gain the board; signed images as on the Picos.

## The workflow, the same as for the Picos

```
./build.sh esp32s3                 build (step 3 onwards)
rpc flash out/rpcortex-v2-esp32s3.bin
rpc ports                          the Picos and the ESP32 together
rpc term / rpc exec / rpc ssh      unchanged: the link protocol is the same
tools/pretest.py --flash           every attached board, ESP32 included (step 9)
```

Before the first write to a board, `rpc` saves its whole flash to
`~/.rpcortex/backups`, so an ESP32 that arrived with something on it (this one runs
RPCortex v1) can be put back exactly: `rpc esp flash <that backup>`.
