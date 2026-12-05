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
   `out/rpcortex-v2-esp32s3.bin`, which `rpc flash` writes. The board is in
   `tools/features.py` (outside `BOARDS`, so no release or `measure` builds it)
   with Wi-Fi and SSH, both standard; `--with`/`--without` work as for the Picos
   (`./build.sh esp32s3 --without wifi` makes `-nowifi`), and what is not ported
   is refused there. The standard image: a 1278 KB app in a 4032 KB partition
   (485 KB without Wi-Fi). The build needs the Pico SDK checkout in `./sdk` too
   (below, under TLS).
4. **A console and a shell on the S3** (done, seen on the board 2026-12-05):
   boot banner, POST, first-run setup, login, and the shell on UART0 (the CH343
   port) at 115200. Checked on the board: `ver`, `help`, `echo`, `ls`, `cat`,
   `cp`, `rm`, `mkdir`, `tree`, `wc` through a pipe, `>` redirection, `meminfo`,
   `sysinfo`, `fetch`, `features`, `ps`, `bg`, `date set`, `sudo`, `mkacct`,
   Ctrl+C, `reboot` and `logdump`. Files, accounts and settings survive a reflash
   of the app. `sudo failboot 2` gave a maintenance start on the next boot, so the
   boot-strike count, the log ring and the clock survive a restart as on the
   Picos. How it is put together:
   - **Tasks** (`os/esp32/task_esp32.cpp`): each OS task is a FreeRTOS task
     blocked on its own semaphore, and a switch gives the next one its turn and
     waits for its own: the same one-at-a-time scheduler, with no Xtensa context
     switch to write. All OS tasks run on core 0. A finished task's FreeRTOS task
     is deleted when its slot is reused (twelve `bg` jobs in a row left free
     memory where it was).
   - **Storage**: the same littlefs and `storage.cpp`, on the 8 MB `rpcfs`
     partition through `esp_partition`; writes outside it are refused.
   - **The rest of the platform** (`os/esp32/platform_esp32.cpp`): the clock,
     keys from the UART driver, the watchdog's scratch registers in RTC memory,
     the task watchdog fed by the scheduler (16 s, a panic and a restart), the
     hardware random number generator, and the factory MAC as the board's
     unique ID.
   - **The console from a computer**: `rpc --port <the CH343 port> exec ...` and
     `--user root` from the login prompt work as on a Pico. Opening the port
     with DTR and RTS asserted, as `rpc` does, does not reset the board (six
     opens in a row left its uptime running); a tool that opens it with them
     low does reset it, because on this board they drive the boot and reset
     pins. `rpc` does not find the board by itself (it looks for the Raspberry
     Pi USB ID), so the port is named with `--port` or `RPC_PORT`. Since Studio's
     local commit "Link: a board on a USB-serial chip restarting ends the
     command", `rpc exec reboot` returns as soon as the boot ROM speaks.
     `rpc term` has not been tried on this board.
   - **Not there yet, and each says so**: Bluetooth, the microSD card and the
     add-on drivers ("Not on the ESP32 yet"), `update`, `power`, the CPU clock
     (`pulse`), the USB drive and keyboard, the network bridge, and packages (an
     ARM package is refused in `launch_loaded` before anything jumps into it).
     Seen answering on the board: `bt` and `update`. DEVICE-UNCONFIRMED: the
     package refusal, `power`, `pulse`, `download`, `hid` and `usbmode`.
   - **Known gaps**: `ps` shows no stack use for spawned tasks (each runs on a
     16 KB FreeRTOS stack, not the one the scheduler allocated, which is
     allocated and unused), and a task killed before it ever ran keeps its
     FreeRTOS task and stack, because its slot is recorded only once it starts;
     there is no preemption, so a task that never yields is ended by the
     watchdog restart (DEVICE-UNCONFIRMED: no hang was provoked); `bootloader`
     (the ROM's download mode) is DEVICE-UNCONFIRMED; the power source always
     reads as USB (no VBUS sense on this board).
5. **Wi-Fi and the network layer, SSH and TLS** (done, seen on the board
   2026-12-05): `net.cpp`, `netapps.cpp`, `nettcp.cpp`, `httptransport.cpp`,
   `sshd.cpp` and `sshc.cpp` run unchanged.
   - **Wi-Fi**: the CYW43 calls the network layer makes are answered from
     `os/esp32/compat/pico/cyw43_arch.h` by `cyw43_esp32.cpp`, on `esp_wifi` and
     `esp_netif`: start the chip, station mode, a scan with a callback per result
     (handed over on the waiting task, not ESP-IDF's event task), an asynchronous
     join polled for its outcome, and the lwIP lock. lwIP is ESP-IDF's, with core
     locking; the lock is `LOCK_TCPIP_CORE`, recursive per task as the Pico's is.
     The bootloader's entropy source is switched off before the radio starts and
     on again when it stops. Seen: first-run setup scanned (two networks), joined
     and turned on autoconnect, and every boot after rejoined by itself; `wifi
     status`, `ntp sync`, `nslookup`, `ping` (the gateway 4/4 at 4-9 ms,
     google.com 4/4 at about 16 ms), `curl` over http and https, `wget` over https
     with the certificate checked, and `pkg update` (22 packages).
   - **TLS**: the code is written against Mbed TLS 3.6, and ESP-IDF 6 ships Mbed
     TLS 4, without those interfaces. The build compiles the Pico SDK's 3.6
     (`sdk/lib/mbedtls`) and lwIP's altcp TLS layer itself, with the same
     `os/mbedtls_config.h` and the same 26 roots. ESP-IDF links its own Mbed TLS
     into every image as well, and the two share hundreds of names, so the ESP32
     sources are compiled with `os/esp32/mbedtls_rename.h` first (`rpc3_` names,
     written by `tools_mbedtls_rename.py`; run it again if the SDK's Mbed TLS
     changes). Two copies of Mbed TLS are a large part of the 1278 KB.
   - **SSH**: `sudo ssh server on`, then from a computer `ssh dash@<board>` and
     `ssh root@<board>`: exec, an interactive login with a pty, and `link` over
     an exec channel, which answers `HELLO` first (`arch=xtensa`). The server
     starts after somebody logs in at the console, as on the Picos.
   - **Found on the way**: lwIP's pool numbering differs between ESP-IDF's
     build (no altcp) and this one (altcp), so `altcp.c`'s pool came from the
     wrong pool and the first HTTP connection corrupted the heap; its one pool
     now comes from the heap. ESP-IDF's lwIP gives a raw socket the packet
     without its IP header, so `ping` read the wrong bytes and reported every
     reply lost. ESP-IDF's 5.7 KB TCP window cannot hold a 16 KB TLS record, so
     github.com stalled after the handshake; the window is now the Picos' 17.5 KB.
   - **Memory** with Wi-Fi up, after TLS: 8512 KB of heap, 8275 KB free;
     the chip's own RAM about 200 KB free in pieces, the largest 87 KB.
   - **Next**: the network bridge, which needs its own way to see that a host
     has gone (no DTR on this board); `https://example.com` is refused because
     its root (SSL.com's) is not in `ca_certs.pem`, as on the Picos.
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
rpc --port <port> exec ...         the link protocol is the same (rpc does not find the
                                   ESP32's port by itself yet)
tools/pretest.py --flash           every attached board, ESP32 included (step 9)
```

Before the first write to a board, `rpc` saves its whole flash to
`~/.rpcortex/backups`, so an ESP32 that arrived with something on it (this one runs
RPCortex v1) can be put back exactly: `rpc esp flash <that backup>`.

## Release notes, for when an ESP32 image is published

Kept here rather than under Unreleased in CHANGELOG.md, which becomes the next Pico
release's notes; no ESP32 image is published yet.

- **A first image for the ESP32-S3.** `./build.sh esp32s3` (with ESP-IDF set up)
  builds one for an ESP32-S3 with 16 MB of flash and 8 MB of PSRAM, and `rpc flash`
  writes it. On an N16R8 it boots to the same first-run setup and login as a Pico, on
  the board's USB-serial port, with the shell, files, accounts and sudo, an 8 MB
  filesystem, Wi-Fi (joined at first-run setup and again at every boot), HTTPS with
  the certificate checked, and the SSH server and client. Bluetooth, packages and
  updates are not there yet, and their commands say so.
