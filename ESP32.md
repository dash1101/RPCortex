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
   moved. Not done yet. Until it is, the ESP32 build answers the Pico SDK calls
   the shared files still make from `os/esp32/compat/` (below), which is also the
   list of what the HAL has to cover.
3. **ESP-IDF build** (done, 2026-12-05): `./build.sh esp32s3` runs `idf.py` on
   the project in `os/esp32/` (build directory and generated sdkconfig in
   `os/build_esp32s3/`, nothing fetched) and writes a merged image for offset 0,
   `out/rpcortex-v2-esp32s3.bin`. The first one: a 468 KB app in a 4032 KB
   partition, 532 KB merged. Not yet in the feature table: `tools/features.py`
   does not know the board, and `--with`/`--without` are refused for it.
4. **A console and a shell on the S3** (done, first pass, seen on the board
   2026-12-05): boot banner, POST, first-run setup, login, and the shell on UART0
   (the CH343 port) at 115200. Checked on the board: `ver`, `help`, `echo`, `ls`,
   `cat`, `cp`, `rm`, `mkdir`, `tree`, `wc` through a pipe, `>` redirection,
   `meminfo`, `sysinfo`, `fetch`, `ps`, `bg`, `date set`, `sudo`, Ctrl+C, `reboot`
   and `logdump`. Files, accounts and settings survive a reflash of the app.
   `sudo failboot 2` gave a maintenance start on the next boot, so the boot-strike
   count, the log ring and the clock survive a restart as on the Picos. How it is
   put together:
   - **Tasks** (`os/esp32/task_esp32.cpp`): each OS task is a FreeRTOS task
     blocked on its own semaphore, and a switch gives the next one its turn and
     waits for its own: the same one-at-a-time scheduler, with no Xtensa context
     switch to write. All OS tasks run on core 0; core 1 is left to ESP-IDF. A
     finished task's FreeRTOS task is deleted when its slot is reused (twelve
     `bg` jobs in a row left free memory where it was).
   - **Storage**: the same littlefs and `storage.cpp`, on the 8 MB `rpcfs`
     partition through `esp_partition`; writes outside it are refused.
   - **The rest of the platform** (`os/esp32/platform_esp32.cpp`): the clock,
     keys from the UART driver, the watchdog's scratch registers in RTC memory,
     the task watchdog fed by the scheduler (16 s, a panic and a restart), the
     hardware random number generator with the bootloader's entropy source on,
     and the factory MAC as the board's unique ID.
   - **Memory**, measured at the prompt: 8569 KB of heap, 8474 KB free; the
     PSRAM is one 8063 KB block, and the chip's own RAM about 400 KB free in
     pieces (the largest 203 KB).
   - **Not there yet, and each says so** (`os/esp32/esp32_off.cpp` and the same
     stand-ins a Pico image without a feature uses): Wi-Fi, SSH, Bluetooth, the
     microSD card and the add-on drivers, `update`, `power`, the CPU clock
     (`pulse`), the USB drive and keyboard, `wget`/`curl`, the network bridge,
     and packages (an ARM package is refused in `launch_loaded` before anything
     jumps into it). Seen answering on the board: `wifi`, `ssh`, `bt` and
     `update`. DEVICE-UNCONFIRMED: the package refusal, `power`, `pulse`,
     `download`, `hid`, `usbmode`, `wget`, `curl`, `runurl`, and first-run
     setup's "Wi-Fi is not on the ESP32 yet" line (setup ran on the board before
     that line was added).
   - **Known gaps**: `ps` shows no stack use for spawned tasks (each runs on a
     16 KB FreeRTOS stack, not the one the scheduler allocated, which is
     allocated and unused), and a task killed before it ever ran keeps its
     FreeRTOS task and stack, because its slot is recorded only once it starts;
     there is no preemption, so a task that never yields
     is ended by the watchdog restart (DEVICE-UNCONFIRMED: no hang was provoked);
     `bootloader` (the ROM's download mode) is DEVICE-UNCONFIRMED; opening the
     CH343 port restarts the board, because its DTR and RTS lines drive the boot
     and reset pins (a console has to be opened with both held low, and still
     restarts it once). `rpc term`, `rpc exec` and the link protocol have not
     been tried on this board.
5. **Wi-Fi and the network layer**, then SSH and TLS (which come with it). The
   random number generator's entropy source must be switched off before the
   radio starts (`bootloader_random_disable`); the radio is the entropy then.
   Core 1 is free for the Wi-Fi stack. The network bridge needs its own way to
   see that a host has gone, since DTR is not available on this board.
6. **Packages**: the Xtensa slice in fat packages, the loader's relocations for
   Xtensa, `pkgcheck` for Xtensa.
7. **Bluetooth LE** (NimBLE) and the link service.
8. **Preemption and protection** on Xtensa.
9. `pretest --flash` and `release.py` gain the board; signed images as on the Picos.

## The workflow, the same as for the Picos

```
./build.sh esp32s3                 build (with ESP-IDF's export.sh sourced, or IDF_PATH set)
rpc flash out/rpcortex-v2-esp32s3.bin
rpc ports                          the Picos and the ESP32 together
rpc term / rpc exec / rpc ssh      unchanged: the link protocol is the same
tools/pretest.py --flash           every attached board, ESP32 included (step 9)
```

Before the first write to a board, `rpc` saves its whole flash to
`~/.rpcortex/backups`, so an ESP32 that arrived with something on it (this one runs
RPCortex v1) can be put back exactly: `rpc esp flash <that backup>`.
