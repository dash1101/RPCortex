# The ESP32-S3 port

Vela II runs on the RP2040 and RP2350, and on the ESP32-S3, which is a v2.0 board: a
different processor, SDK and radio under the same shell, files, accounts and network.
This is what the port involves, what works on it so far, in what order the rest comes,
and how working on it fits the same commands used for the Picos.

**Using one, in short.** The board needs 16 MB of flash and 8 MB of PSRAM (an N16R8).
Releases carry it since v2.0.1104-rc. `rpc flash latest` (RPCortex Studio after 1.8.0, not
released yet)
downloads the release's `rpcortex-<tag>-esp32s3.factory.bin`, checks it against the
release's checksum, saves the board's flash and writes the image at offset 0. By hand
it is `esptool --chip esp32s3 --after watchdog-reset write-flash 0 <file>`. Then open
the console on either USB port at 115200: first-run setup, login and the shell, as on
a Pico. From then on `update check` and `sudo update install` keep it current over
Wi-Fi, and `sudo update rollback --now` goes back. It has the shell, files, accounts and
sudo, Wi-Fi, HTTPS, SSH, WebAssembly apps (eight repository packages among them, as
WebAssembly builds of their usual source), `top`, `fetch`, `settings`, `bus`, tabs and
swap; native packages, Bluetooth, the microSD card, the USB drive and keyboard, `pulse`
and `power` are not on it yet.

## The first board: ESP32-S3 N16R8

The board the port is developed on, as `rpc esp info` reads it:

| | |
|---|---|
| Chip | ESP32-S3 (QFN56), revision v0.2: two Xtensa LX7 cores at 240 MHz, plus an LP core |
| RAM | 512 KB on the chip, and **8 MB of PSRAM** in the package (octal) |
| Flash | **16 MB**, quad SPI |
| Radio | Wi-Fi, and Bluetooth 5 (LE only: the S3 has no Bluetooth Classic). The port uses the Wi-Fi only so far |
| USB | two USB-C ports on the common DevKitC-1-style boards: one through a USB-serial chip (a CH343 here), one the S3's own USB (USB Serial/JTAG). The console answers on both |
| LED | an RGB (WS2812) LED; GPIO 48 on most N16R8 boards, to be confirmed on this one |

Notes that shape the port:

- **GPIO 33 to 37 belong to the octal PSRAM** on an N16R8 (its four upper data
  lines and its strobe; ESP-IDF's GPIO notes for the S3), and 26 to 32 to the
  flash and PSRAM bus. The package ABI's GPIO calls refuse them, with 19 and 20
  (the S3's own USB) and 43 and 44 (the console), the way the Pico W's radio pins
  are refused (os/esp32/api_gpio_esp32.cpp).
- **8 MB of PSRAM changes the memory picture.** On this board the swap file and
  most of the memory tricks the Picos need are unnecessary; large packages, a big
  screen buffer and a full TLS stack fit at once. PSRAM is slower than the chip's
  own RAM, so the kernel, stacks and interrupt paths stay in internal RAM, and big
  buffers and package data go to PSRAM.
- **No Bluetooth in the port yet.** The image is built without it: no Bluetooth
  link to RPC Studio, no Web Bluetooth, and `bt` says it is not on the ESP32 yet
  (step 7). The S3 has no Bluetooth Classic at all, so `btclassic` and `btaudio`
  will not come to this board even then.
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
   `os/build_esp32s3/`, nothing fetched) and writes two files: a merged image
   for offset 0 (bootloader, partition table and app),
   `out/rpcortex-v2-esp32s3.factory.bin`, which `rpc flash` writes, and the app
   alone, `out/rpcortex-v2-esp32s3.bin`, which is what an update downloads
   (step 9). The board is in `tools/features.py` (outside its `BOARDS`, so
   `measure` does not build it; `tools/release.py` does)
   with Wi-Fi and SSH, both standard; `--with`/`--without` work as for the Picos
   (`./build.sh esp32s3 --without wifi` makes `-nowifi`), and what is not ported
   is refused there. The standard image: a 1511 KB app (2026-12-16) in a 4032 KB
   partition. The build needs the Pico SDK checkout in `./sdk` too
   (below, under TLS).
4. **A console and a shell on the S3** (done, seen on the board 2026-12-05):
   boot banner, POST, first-run setup, login, and the shell on UART0 (the CH343
   port) at 115200, and since 2026-12-08 on the S3's own USB as well (below). Checked on the board: `ver`, `help`, `echo`, `ls`, `cat`,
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
     pins. `rpc` uses the S3's own USB port by itself when it is the only
     board attached (RPC Studio after 1.8.0, not released yet); the CH343 port, or one board of
     several, is named with `--port` or `RPC_PORT`. With RPC
     Studio after 1.6.0, `rpc exec reboot` returns as soon as the board's boot
     ROM speaks (before, it waited out its timeout). `rpc term` has not been
     tried on this board.
   - **Files over the console** (`rpc put`, `rpc get`; seen 2026-12-06): 3.8,
     7.6, 64 and 256 KB put, and 64 KB back with `get`, the SHA-256 the same
     both ways (five 64 KB round trips in a row), at about 8 KB/s, which is
     the 115200 baud of the line. Before, anything over about 4 KB failed with
     `bad or oversized D line`: the UART's receive interrupt was masked while
     littlefs erased or wrote a block, its 128-byte FIFO overflowed in about
     11 ms, and bytes went missing from the middle of a D line. The interrupt
     now runs during flash writes (`CONFIG_UART_ISR_IN_IRAM`), and the
     driver's buffer holds the link's two-line window (4 KB, internal RAM).
     There is no flow control on this port, so that buffer is all there is.
     The interrupt is the fix: three 64 KB puts went across with the old 2 KB
     buffer and the interrupt alone; the 4 KB is for the window's two lines.
   - **The console on the S3's own USB** (USB Serial/JTAG, `303a:1001`, seen
     2026-12-08): the same console as on the CH343 port, so one cable to
     either port is enough. Both ports are read; the output goes to the port
     the last key came from, and to both while nobody has typed, or when the
     computer on the USB port has gone (it is seen as gone after 250 ms
     without the host's frame counter moving: that counter stops now and then
     while the host is there, and a reply sent only to the other port lost
     the link one transfer in five before the 250 ms). `rpc put` of 1.4 MB at
     about 102 KB/s, eight in a row with the checksum the same; pretest's
     128 KB both ways at 67 to 72 KB/s up and 114 to 138 KB/s down. Things
     that differ from the CH343 port: esptool has to end with `--after
     watchdog-reset` (its default leaves the chip in its download mode, `rpc`
     passes it); that reset, and only that one, makes the USB device go away
     and come back, often as another `ttyACM` number, so a tool should name
     it by its `/dev/serial/by-id/` path; a `reboot` or an update's restart
     keeps the port. Known issue: the first open after such a reset can show
     the tail of the boot banner, echoed back by the computer's terminal
     settings before the program opening it has set them, which then reads as
     a user name at the login prompt; Enter again gives a clean prompt.
   - **Not there yet, and each says so**: Bluetooth, the microSD card and the
     add-on drivers ("Not on the ESP32 yet"), `power`, the CPU clock
     (`pulse`), the USB drive and keyboard, the network bridge, and native
     packages (`pkg` refuses an ARM one before downloading it, since this board
     calls itself `xtensa`, and `launch_loaded` refuses one from a file before
     anything jumps into it). WebAssembly apps do run: step 6.
     Seen answering on the board: `bt`, and `pkg`'s refusal (`sudo pkg install
     htop`: "htop is built for armv6m; this board is xtensa.", 2026-12-09;
     `pkg search` marks such packages `[not for this board]`). `update` works
     now (step 9). DEVICE-UNCONFIRMED: the refusal of a native package from a
     file, `power`, `pulse`, `download`, `hid` and `usbmode`.
   - **A crash** (seen 2026-12-06, on a throwaway image with a command that
     faulted on purpose): a fault, `abort()` or a failed assert goes through
     ESP-IDF's panic handler, which prints a Guru Meditation report and
     restarts (`rst:0xc`, reset reason `ESP_RST_PANIC`). The next boot says
     `Last restart was a CRASH: LoadProhibited on core 0 at 4201f1e7 (address
     00000008).` and a `Backtrace:` line, and both go into `logdump` and
     `/os/crash.log` beside the black box's report; a plain `reboot` after it
     reports nothing. The handler is wrapped (`-Wl,--wrap=esp_panic_handler`)
     to keep the exception, core, address and the first eight return
     addresses in RTC memory; `xtensa-esp32s3-elf-addr2line -e
     os/build_esp32s3/rpcortex_v2.elf` turns them into lines, and they matched
     the printed report. An `abort()` is reported with its own message. A task
     that never yields still reads as the WATCHDOG: the task watchdog sets its
     own reset reason before it panics (a 22 s spin, 2026-12-06).
   - **The chip's own RAM** is what runs short, not the PSRAM: about 140 KB
     free at idle with Wi-Fi up, the largest block 64 to 68 KB. Every task's
     16 KB FreeRTOS stack has to be there (a flash write needs it), and so do
     Wi-Fi's buffers. Since 2026-12-06 malloc gives the PSRAM anything of 4 KB
     or more (`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL`, 16 KB before), and the
     block the scheduler allocates beside each task, unused here, comes from
     the PSRAM. Measured on the board with two SSH logins and a 365 KB HTTPS
     download: the low point went from 17 KB free to 40 KB, and an SSH login
     costs about 27 KB of it. Before, two SSH logins beside a download ran it
     out: tens of KB free with no 16 KB block among them, and the board
     aborted starting the next task. A task whose stack cannot be had is now a
     failed spawn (logged as `task: no room for a 16 KB stack: ...`), which an
     SSH login answers with "cannot start another session". DEVICE-UNCONFIRMED:
     that refusal itself; with the PSRAM taking the larger blocks the soaks
     never got there.
   - **Known gaps**: `ps` shows no stack use for spawned tasks (each runs on a
     16 KB FreeRTOS stack, not the one the scheduler allocated, which is
     allocated and unused), and a task killed before it ever ran keeps its
     FreeRTOS task and stack, because its slot is recorded only once it starts;
     there is no preemption, so a task that never yields is ended by the
     watchdog restart (seen, above); `bootloader` (the ROM's download mode) is
     DEVICE-UNCONFIRMED; the power source always reads as USB (no VBUS sense on
     this board).
5. **Wi-Fi and the network layer, SSH and TLS** (done, seen on the board
   2026-12-05): `net.cpp`, `netapps.cpp`, `nettcp.cpp`, `httptransport.cpp`,
   `sshd.cpp` and `sshc.cpp` run unchanged.
   - **Wi-Fi**: the CYW43 calls the network layer makes are answered from
     `os/esp32/compat/pico/cyw43_arch.h` by `cyw43_esp32.cpp`, on `esp_wifi` and
     `esp_netif`: start the chip, station mode, a scan with a callback per result
     (handed over on the waiting task, not ESP-IDF's event task), an asynchronous
     join polled for its outcome, and the lwIP lock, `LOCK_TCPIP_CORE`, made
     recursive per task as the Pico's is (below, "lwIP's lock").
     The bootloader's entropy source is switched off before the radio starts and
     on again when it stops. Seen: first-run setup scanned (two networks), joined
     and turned on autoconnect, and every boot after rejoined by itself; `wifi
     status`, `ntp sync`, `nslookup`, `ping` (the gateway 4/4 at 4-9 ms,
     google.com 4/4 at about 16 ms), `curl` over http and https, `wget` over https
     with the certificate checked, and `pkg update` (22 packages).
   - **TLS**: the code is written against Mbed TLS 3.6, and ESP-IDF 6 ships Mbed
     TLS 4, without those interfaces. The build compiles the Pico SDK's 3.6
     (`sdk/lib/mbedtls`) and lwIP's altcp TLS layer itself, with the same
     `os/mbedtls_config.h` and the same 27 roots as the RP2350 boards. ESP-IDF links its own Mbed TLS
     into every image as well, and the two share hundreds of names, so the ESP32
     sources are compiled with `os/esp32/mbedtls_rename.h` first (`rpc3_` names,
     written by `tools_mbedtls_rename.py`; run it again if the SDK's Mbed TLS
     changes). Two copies of Mbed TLS are a large part of the 1511 KB app.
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
     the chip's own RAM is the scarce part (step 4).
   - **lwIP's lock** (fixed 2026-12-06). lwIP runs in ESP-IDF's tcpip thread
     (on core 1 here) and the OS calls it from its tasks on core 0, each call
     between `cyw43_arch_lwip_begin` and `_end`. ESP-IDF's core locking was
     off, so `LOCK_TCPIP_CORE()` was empty and nothing kept the two apart. Seen
     once: a LoadProhibited panic on core 1 in `tcpip_thread` → `tcp_input` →
     `altcp_tcp_recv` → `altcp_mbedtls_lower_recv` → `on_recv`
     (httptransport.cpp) → `pbuf_cat`, walking a receive chain whose `next` was
     garbage, because `lw_recv` freed the front of `c->rx` on core 0 while the
     tcpip thread appended to it. `CONFIG_LWIP_TCPIP_CORE_LOCKING` is on now,
     and `cyw43_esp32.cpp` refuses to build without it. ESP-IDF's lock is a
     FreeRTOS mutex that belongs to a task and does not nest, where the Pico's
     belongs to a core, so two rules follow: nothing between begin and end
     may hand the core to another OS task (none of the shell's scopes does:
     their waits are outside them), and nothing may call `esp_netif` or
     `tcpip_api_call` while holding it. The join, the one call under `NetLock`
     that reaches `esp_wifi`, lets go of it for those calls. The proof was a
     throwaway image with `CONFIG_LWIP_CHECK_THREAD_SAFETY` as well, which
     stops the board at any lwIP call made without the lock. It found one:
     the TLS configuration, made once outside the lock, which lwIP's TLS
     layer asserts on; that call takes the lock now (`tls_esp32.cpp`). A cycle
     of the soak: a 365 KB and a 119 KB download over HTTPS, `pkg remove` and
     `pkg install hello`, a `curl` over HTTPS, `hello`, `ping` to the gateway
     and to google.com, `nslookup`, `ntp sync` and a scan; every third cycle
     `wifi disconnect` and a rejoin, every fifth `wifi off`, `wifi on`, `radio
     off`, `radio on` and rejoins; all the while an SSH exec session every 6 s
     and an interactive SSH login running a command a second, logging in again
     whenever `wifi off` dropped it. 25 cycles on the checking image (49 of 50
     downloads, 24 of 25 `ntp sync`, the pool once not answering, everything
     else every time) and then 100 on the standard one (2026-12-06), with no
     assert, panic or restart (uptime 42 minutes at the end). The 100: 199 of 200 downloads, 100 of 100
     installs, removals and curls, 200 of 200 pings, 100 of 100 `nslookup`,
     `ntp sync` and scans, 33 disconnects and rejoins and 20 rounds of `wifi
     off`/`on` and `radio off`/`on`, all of them; SSH, 213 of 231 exec
     sessions (the rest turned away by the server's limits on sessions and
     connections, or cut by `wifi off`; not told apart) and 45 interactive
     logins that answered 988 commands.
   - **Known issues**: an HTTPS download now and then stops partway (`nothing
     arrived within the read timeout; handshake ok, sent 178, received 920`)
     and the next one works. Seen most often on the first download after a
     boot while SSH logins were starting (five times in seven), and once in
     the middle of the 100-cycle soak after 17305 bytes. It is older than the
     lock: a throwaway image with core locking off stalled 3 times in 3 (twice
     after the headers, once after 212 KB), the standard image 2 in 3, with
     the same trigger (a reboot, then two SSH logins and the boot's first
     download together). Not a lack of memory (40 KB of the chip's RAM free
     at the low point); not explained yet.
   - **Next**: the network bridge, which needs its own way to
     see that a host has gone (no DTR on this board). Sites on SSL.com's chain
     (`https://example.com`) were refused for want of its root; `ca_certs.pem`
     now has SSL.com TLS ECC Root CA 2022, and this build carries every root in
     it (DEVICE-UNCONFIRMED on this board).
6. **Packages.**
   - **WebAssembly apps** (done, seen on the board 2026-12-06): the same `.wasm`
     apps as on the Picos install and run here. The runtime (os/apps/wasm, WAMR's
     classic interpreter) cannot be a package on a board that cannot load one,
     so its sources are built into this firmware (`RPC_WASM_BUILTIN`, the build
     description shared through `os/apps/wasm/wamr.cmake`), its `app_main`
     renamed, and `wasm_builtin.cpp` registers its commands at boot and after
     every install and removal of an app. The package ABI calls it makes are
     api.cpp's, the same file as on the Picos with the RP2 peripherals fenced out
     (`!defined(ESP_PLATFORM)`), and the GPIO calls are
     `os/esp32/api_gpio_esp32.cpp`'s. `pkg` treats the runtime as installed, so
     `sudo pkg install hello` fetches the app and nothing else, and `pkg install
     wasm` says it is built in. An app may use up to 4 MB (module, memory and
     stack; malloc puts a block of 4 KB or more in the PSRAM), against 64 KB on a
     Pico; an installed app's module is still at most 32 KB, so it installs on
     every board. Seen: `sudo pkg install hello` and `hello-rs` from the
     repository, both run; `wasm run -v` of a local file; `pkg remove` takes the
     command away and a reinstall brings it back (15 cycles); an app spinning
     22 s (past the 16 s task watchdog) stopped by Ctrl+C, exit 130; the
     benchmark (wasm-sdk/c/examples/bench.c) at 594 ms (fib(20) 44 ms, sieve
     247, crc32 142, mandel 151), 49, 56, 79 and 28 times the same C compiled
     natively for this board (0.90, 4.43, 1.79 and 5.43 ms, from a build not
     kept). 605 ms (46, 250, 143, 154) since malloc gives the PSRAM blocks of
     4 KB and more (step 4), most likely because the app's 8 KB of memory is
     in the PSRAM now. Float work is 28 times slower here, not the Picos' 1.3
     to 2.3, because native code on the S3 has a single-precision FPU and on a
     Pico it does its floating point in software. A scratch app's calls answered as on a Pico:
     GPIO (the refusals, an output's read-back, pull-up and pull-down), file
     write and read, a write to /os refused without sudo, its own setting, and
     `http_get` over HTTPS. The full-screen calls, with wasm-sdk's Rust
     example (`keys`, 7.4 KB, put with `rpc put`) driven over the console:
     `tui_begin` took the screen and asked the terminal's size, `tui_box` and
     `tui_text` drew the box and the marker, `tui_present` sent it, `tui_poll`
     gave the arrows as 256 to 259 and `x` as 120, each moving the marker as
     it should, `millis` and `sleep_ms` ran the clock line, and `q` left through
     `tui_end` back to the prompt (2026-12-06). DEVICE-UNCONFIRMED: `tui_fill`
     and `tui_refresh` (the example does not call them), `read_line`, and
     anything wired to a pin.
   - **Packages as WebAssembly builds** (2026-12-16): a native package's
     unchanged source also builds as a `.wasm` (`tools/pkgwasm.py`, with
     `wasm-sdk/c/rpc_app_wasm.cpp` carrying its `fw_*` calls over to the
     runtime's), and the repository lists that build beside the ARM ones
     (`packages/wasm/`). greet, calc, rpcmark, gzip (with gunzip, zcat and tar),
     tuidemo, comet-search, backup and fileexp have one, so `pkg install calc`
     works here. A package's other commands are its first argument (`gzip tar
     czf ...`). Installed from the repository and run on the board: calc, greet,
     rpcmark and gzip; the other four are DEVICE-UNCONFIRMED. What each lacks
     here (fileexp's shell actions, backup's restore) is in PACKAGES.md.
   - **Native packages** (next): the Xtensa slice in fat packages, the loader's
     relocations for Xtensa, `pkgcheck` for Xtensa.
7. **Bluetooth LE** (NimBLE) and the link service.
8. **Preemption and protection** on Xtensa.
9. **Releases, updates and pretest** (done, seen on the board 2026-12-09).
   - **Releases**: `tools/release.py` builds the board with the Picos and
     publishes `rpcortex-<tag>-esp32s3.factory.bin` (kind `factory`, for a
     computer) and `rpcortex-<tag>-esp32s3.bin` (the app), which is what the
     board's `latest.json` entry (`esp32s3`, arch `xtensa`) and
     `images-esp32s3.json` point at, signed as for the Picos. No system
     packages are published for it: `top`, `fetch` and `settings` are built
     into this firmware (`RPC_SYSAPPS_BUILTIN`, `os/shell/sysapps_builtin.cpp`),
     and `update system` says so. One standard image; `features add|remove`
     lists the costs but does not switch images here.
   - **Updates** (`os/esp32/update_esp32.cpp`): the partition table has two
     app partitions, `ota_0` (4032 KB) and `ota_1` (4096 KB), and the 8 MB
     filesystem after them. `update check` and `update install` read the same
     signed list as a Pico; the app is downloaded to the filesystem, its
     SHA-256 and signature checked, then checked to be an ESP32-S3 image for
     this board, written into the partition not running with ESP-IDF's
     `esp_ota_*` calls, and made the one to boot. `update from-file <path>`
     does the same for a file put on the board. ESP-IDF's app rollback is on
     (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`): the new firmware is on trial
     until it reaches the end of its boot, and if it restarts before that the
     bootloader starts the old one, which says "The update to v... did not
     start, so this firmware was started again" and will not offer that
     version again. `update rollback` shows the firmware in the other
     partition and `update rollback --now` starts it. The recovery ladder's
     firmware rung (the fourth start in a row that does not reach a shell)
     switches to that partition too (`rollback_try_at_boot`); `failboot 3` names
     the firmware it would start. Seen: `failboot 3` took build 1184 in `ota_0`
     back to 1182 in `ota_1`, files kept. The download goes through the
     filesystem here (8 MB has room for it); the RP2350 boards'
     straight-to-partition path is not used. Seen before that: an image built to
     read a test list (`RPC_TEST_MANIFEST_URL`, served from a computer)
     updated to the standard one with `sudo update install --yes`; `update
     from-file`; an image built to restart before the end of its boot
     (`RPC_TEST_BOOTLOOP`) rolled back by itself; `sudo update rollback --now`,
     from `ota_1` to `ota_0` and its report at the next boot; `update check`
     against the published list, which has listed the board since
     v2.0.1104-rc (pretest runs it); `update install` over Wi-Fi from a signed
     list on a local server (a `-testlist` image, 2026-12-17): the board checked
     the signature, downloaded 1.5 MB into `ota_0` and started it.
     DEVICE-UNCONFIRMED: an install from the published list.
   - **pretest**: `tools/pretest.py --port <by-id path> [--flash]` flashes
     the factory image through esptool and, in place of the native selftest
     package, runs the same checks as shell commands over the link (memory,
     files, timers, a pipe, the registry, DNS, HTTPS, a certificate that has
     to be refused, a WebAssembly app, the update check) and the 128 KB link
     transfer. `tools/soak.py --load` runs on it as on a Pico.

## The workflow, the same as for the Picos

```
./build.sh esp32s3                 build (with ESP-IDF's export.sh sourced, IDF_PATH set,
                                   or ESP-IDF in ~/esp/esp-idf)
rpc flash out/rpcortex-v2-esp32s3.factory.bin
rpc flash latest                   the published image for the attached board
                                   (DEVICE-UNCONFIRMED on this board)
rpc ports                          the Picos and the ESP32 together
rpc --port <port> exec ...         the link protocol is the same
tools/pretest.py --port <by-id path> --flash
                                   the ESP32 is named; the Picos are found (step 9)
```

Before the first write to a board, `rpc` saves its whole flash to
`~/.rpcortex/backups`, so an ESP32 that arrived with something on it (this one ran
RPCortex v1) can be put back exactly: `rpc esp flash <that backup>`.
