# Writing a package

A package is how software gets onto RPCortex without rebuilding the OS. It is a
small C++ program, built on a PC, copied to the device and installed with `pkg`.
Once installed it adds shell commands, and it can run tasks of its own, draw on
a terminal or a small display, and reach the board's hardware through the calls
the OS hands it.

This is the reference for building one. `os/apps/greet/` is the smallest real
example and `os/include/rpc_app.h` is the only header a package includes; both
are worth having open alongside this.

**In short:**

1. Write a directory of `.cpp` files against `rpc_app.h` (start from "The smallest
   one" below).
2. `tools/pkgbuild.py path/to/myapp` builds it for every Pico at once.
3. `rpc install path/to/myapp/build/myapp.app` puts it on a board over USB
   (`rpc` is RPCortex Studio's command-line tool).
4. Type its command at the prompt.

A package can also be a WebAssembly app in C or Rust, which runs on every board
that has the runtime, the ESP32-S3 included ("WebAssembly apps", below).

---

## What a package is

A package is a relocatable ELF object (`.app`). It is **never linked against the
firmware**. Every OS service it uses is declared `extern` in `rpc_app.h`, and when
the package is loaded the loader patches each call site from a table of exported
symbols (`os/api.cpp`). That table is the ABI.

Every package is built twice from the same source, once per processor:

| Target | Processor | Runs on | What it gains |
|---|---|---|---|
| `armv6m` | Cortex-M0+ | every Pico (RP2040 and RP2350) | the portable build |
| `armv8m` | Cortex-M33 | Pico 2, Pico 2 W (RP2350) | Thumb-2, hardware divide, the long multiplies and DSP instructions, and the single-precision FPU, inline instead of a call into the firmware for each |

The ESP32-S3 runs no native packages yet: only WebAssembly apps, with the runtime
built into its firmware. The RP2350 runs either build; it runs its own faster. On a sandboxed RP2350 package
every integer division, 64-bit multiply and float operation in an armv6m build
is a supervisor call into a firmware helper; in the armv8m build it is an
instruction. Measured on a Pico 2 at 150 MHz:

| | armv6m | armv8m |
|---|---|---|
| `rpcmark` (RPCMark) | 686,393 | 1,401,049 |
| `nativebench` mandel 48 (floats) | 1036 ms | 5 ms |
| `nativebench` sieve, crc32 | 8 ms, 4 ms | 7 ms, 3 ms |
| `tailnet bench` X25519 | 105 ms | 32 ms |
| `tailnet bench` ChaCha20-Poly1305 | 972 KB/s | 2641 KB/s |
| `tailnet bench` BLAKE2s | 1196 KB/s | 1359 KB/s |
| `wasm run wasmbench.wasm`: fib, mandel | 96 ms, 1270 ms | 89 ms, 199 ms |

The armv8m builds are about 3% smaller (code of every package in the tree:
414,502 bytes against 401,412). The repository lists both and a
board downloads only the one it runs best, so nothing it cannot use is ever
stored on it. For handing a package to somebody directly there is a **fat
package**: one `.app` holding every build, of which the installer keeps only the
slice the board uses (below).

## The smallest one

```cpp
#include "rpc_app.h"

RPC_APP_VER_FLAGS("greet", "1.1", RPC_APP_F_ON_DEMAND);

static int greet_cmd(int argc, char **argv) {
    fw_printf("hello from the greet package (argc=%d)\n", argc);
    return 0;
}

extern "C" int app_main(int arg) {
    (void)arg;
    rpc_register_command("greet", "say hello (from a loaded package)", greet_cmd);
    return 0;
}
```

- **`RPC_APP_VER_FLAGS(name, version, flags)`** writes a header into the package:
  a magic number, the ABI version it was built against, its name, its own version
  and its flags. `pkg` reads the version from here, so it is the one place to bump
  it. `RPC_APP_F_ON_DEMAND` means it is loaded only while its command runs (see
  "Rules that are not obvious"). `RPC_APP_VER(name, version)` is the same with no
  flags, and `RPC_APP(name)` with version `"1.0"`.
- **`app_main`** runs once, when the package loads. It is where commands are
  registered and anything that must exist before the first command is set up.
- **`rpc_register_command(name, help, fn)`** adds a shell command. The OS records
  which package owns it and removes it when the package unloads, so a package
  cannot leave a command behind that points into freed memory.
- A command function is an ordinary `int f(int argc, char **argv)`: `argv[0]` is
  the command name, the return value is the exit status.

## Building

**Anywhere, with one command.** An app is a directory of `.cpp` files written
against `os/include/rpc_app.h`. With `arm-none-eabi-gcc` on the PATH and a
checkout of this repository:

```
tools/pkgbuild.py path/to/myapp
```

```
myapp, built in 1.0 s:
  armv6m     7676 bytes  (4054 of code)  myapp/build/armv6m/myapp.app
          RAM while running: 23560 bytes (data 0, bss 8, stack 11264, heap 12288)
  armv8m     8376 bytes  (4542 of code)  myapp/build/armv8m/myapp.app
          RAM while running: 23560 bytes (data 0, bss 8, stack 11264, heap 12288)
  fat       16164 bytes  myapp/build/myapp.app   <- install this one on any board
```

The "RAM while running" line is what the package takes while a command of it runs: its
writable data and bss, the 11 KB stack (3 KB task stack and the 8 KB the firmware keeps
under a call), and the heap arena (12 KB, or what `RPC_APP_HEAP_KB` asks for; a token
256 bytes with `RPC_APP_F_NO_HEAP`). The build prints a warning when a target goes over
what it is advised to stay under (40 KB for armv6m, whose boards have the least RAM; 96 KB
for armv8m). A warning does not fail the build.

The two targets build at the same time. Each is checked the way the package
index checks it (below) and fails the build if it reaches past the ABI. Beside
each build is a `.dbg`, the same object with its symbol names, for `objdump` and
`addr2line`. Settings that belong to the app go in `pkgbuild.json` in its
directory: `name`, `targets` (to leave one out: `["armv6m"]`), `pic`, `gc`,
`c_sources`, `fast`, `flags`, and `wasm`, a WebAssembly build of the same app to
carry in the fat file as a third slice (`--wasm x.wasm` on the command line does
the same), for the boards that run no native code; `true` builds it from the
package's own sources ("A native package, built for WebAssembly", below). `tools/pkgbuild.py --help`
lists the options.

**In this tree**, the firmware's own packages are built by the same tool:

1. Put the source in `os/apps/<name>/`. One `.cpp` or several.
2. Add `rpc_add_app(<name>)` to `os/CMakeLists.txt` beside the others
   (`TARGETS armv6m` leaves the armv8m build out).
3. `./build.sh pico2_w` (or any board). The results are in `os/build_<board>/apps/`:
   `<name>.app` (armv6m), `armv8m/<name>.app` and `fat/<name>.app`. `make
   app_<name>` in the build directory rebuilds just that one.

Packages are compiled with `-Os -std=c++17 -fno-exceptions -fno-rtti
-fno-use-cxa-atexit -fno-jump-tables` and the target's processor flags
(`TARGETS` in `tools/pkgbuild.py`, the one place they are written down). The
armv8m build uses the FPU with `-mfloat-abi=softfp`: the arithmetic is done by
the FPU, but every call passes floats in core registers, as the firmware's own
code and its helper functions do, so nothing in the ABI changes meaning. Several
source files are compiled separately and partially linked (`ld -r`) into one
object, so the files stay separate units and the loader still sees one package.

**Fat packages.** A fat `.app` (`tools/fatapp.py`, which documents the format)
starts with `RPCF` and a table of slices: each one a complete thin build, byte
for byte the file the repository publishes for that target, with its SHA-256. A
board takes its own processor's slice, else armv6m on an RP2350, else
WebAssembly; it checks the slice against its hash and keeps nothing else.
`tools/fatapp.py info x.app` lists the slices, `extract` takes one out.

Checks run on every build and fail it early rather than on a device:

- **Every symbol must resolve** against `api.cpp` (`tools_checkapp.py`). A call to
  something the OS does not export, or a declaration nothing defines, is a build
  error naming the symbol.
- **It reaches the hardware only through the ABI** (`tools/pkgcheck.py`; "Checked
  when it is built", below).
- **No two files of one package may share a file-scope name** (`os/tools_checkuniq.py`,
  which the build runs for each package). Separate units make that legal
  on the device, but the host tests compile a package into one unit, where it is a
  redefinition.

## Getting it onto a device

From a PC, over the serial console, with the command-line tool
(`rpc`, from [RPCortex Studio](https://github.com/dash1101/rpcortex-studio)):

```
rpc install os/build_pico2_w/apps/greet.app
rpc exec greet
```

`rpc install` sends the file to `/tmp`, checks the sha256 of what landed, runs
`pkg install` on the device and removes the copy. Given a fat package it sends
only the slice the board runs, so that works with older firmware too.
`tools/putfile.py` does only the sending, for a device to install from by hand
(`sudo pkg install greet.app`, which takes a fat package as well).

A build for the wrong processor is refused, not run: an armv8m build on an
RP2040 is refused by the loader from its header ("built for another processor"),
and firmware from before API 1.34 refuses any armv8m build as too new. Firmware
from before fat packages refuses a fat file as "not an ELF file".

A package published to a repository is installed by name instead (`sudo pkg
install greet` on the device, or `rpc install greet`, which downloads it on the PC
so the device needs no network); `pkg update`, `sudo pkg upgrade`, `sudo pkg remove`
and `pkg list` do what they say.

In the repository's index (format 3) a package is one entry: its `url`,
`sha256` and `size` are the armv6m build (the one older firmware installs), and
a `builds` string lists the others, `"armv8m:<sha256>:<size>,wasm:<sha256>:<size>"`,
each found at `<directory of url>/<target>/<file name>` (`.wasm` for the wasm
build). A plain string on purpose: firmware before format 3 reads every key and
value inside an entry as the entry's own, nested ones included, so a nested `url`
would replace the real one there. A board picks its own processor's build, then
armv6m on an RP2350, then wasm (`os/core/repoindex.h`, `repo_pick_build`). `arch`
says which boards the entry is offered to (`armv6m` unless `meta.json` narrows it).
`RPCortex-repo/repo-v2/make_index.py` writes the index from the packages and
`meta.json`. Besides `minos` and `needs` (below), an entry may carry:

- `replaces`: packages this one takes the place of (`comet-web` replaces `browse`,
  `hwkit` replaces `gpio,i2cscan,ws2812,dht,pnp`). `sudo pkg upgrade` installs it on
  a board that has any of them and then removes those; it also removes them from a
  board where the replacement was installed by hand. The old ones go only after the
  new one is in, unless the first of them is in the new one's way: it holds the flash
  slot, is loaded, or has a task running in it (a rename such as `novad1` becoming
  `phylaxd1`, whose screen runs as a service from the slot). Then the new package is
  downloaded and its checksum proved first, the old one's services are stood aside and
  it is removed, and the new one installs into the room it left; the services start
  again, a line naming the old command running through the new one's alias
  (`pkg_replace_order`, loader-spike/firmware/pkgslot.h). A failure after that point
  costs the old package's code, never its settings or files. `pkg install` of the
  replacement by name on a board that has what it replaces does the same.
- `parts`: the entry is a group, a name for several packages (`comet` is
  `comet-web,comet-search,comet-ask`). `pkg install comet` installs each part in
  turn; a part that is itself a group is refused (one level only). The entry
  carries its first part's file, so firmware from before groups installs that part
  alone.

A package's command can also be reached as a subcommand of another word: `comet
search pico` runs the package command `comet-search` (when one by that name is
installed), the way git finds `git-<name>`. Only package commands are looked up this
way, so a built-in's own subcommands are never shadowed (`os/shell/shell.cpp`).

## The ABI

### Versions

`RPC_API_MAJOR` and `RPC_API_MINOR` in `rpc_app.h` are baked into every package.

- A **minor** bump adds calls. A package built against an older minor still runs;
  one built against a **newer** minor is refused, because it may call something
  this firmware does not have. Flash the firmware before installing a package
  built for it.
- A **major** bump removes or changes a call, and refuses every package from the
  previous major.
- 1.34 added no call: it is the firmware that runs armv8m builds (the target in
  the header, the FPU registers kept per task). An armv8m build is therefore
  always 1.34 or later, and older firmware refuses it as too new.
- 1.35 added `fw_swap_stats`.
- 1.36 added the display and drivers (`fw_display_*`).
- 1.37 added `fw_sys_info`, `fw_pkg_loaded` and `fw_key_get`, for the system packages.
- 1.38 added Bluetooth audio (`fw_bta_*`: scan, connect, play, pause, volume, status), the message bus (`fw_bus_*`: subscribe, publish, receive) and `fw_dns_local_set`, names a package answers for (MagicDNS).

New calls are only ever added at the **end** of the export table. A package
installed into a flash slot has each call's table position written into it, so
anything but an append would point existing packages at the wrong function.

### What a package needs of the firmware

The package API covers calls. Two more things a package may need are said in the
repository index, from the repository's `meta.json` (`RPCortex-repo/repo-v2/README.md`):

- `minos`: the oldest RPCortex it runs on (`"2.0.1130"`), for a package that
  depends on a fix or a behaviour of a later build that no new call shows.
- `needs`: firmware features it cannot work without, by the names `features`
  uses (`"tunnel"` for `tailnet`). Not `wifi`: a board without Wi-Fi reaches the
  network through the bridge, and `fw_http_*` works either way.

The board checks both, and the index's `abi`, before downloading anything
(`core/pkgcompat.cpp`). `pkg install` says what is missing and the way to get it
(`update check`, or `sudo features add <name>`); `pkg upgrade` leaves a newer
version this firmware cannot run where it is instead of fetching it to be refused;
`pkg search` tags it `[needs ...]` and `pkg info` lists the requirements beside the
board's own version and features.

Both keys are plain strings because every v2 firmware skips a key it does not
know: a board from before them still reads the entry and installs as it always
did, and the loader's own API check stays the last word. A package copied onto
the board (`rpc install`, `pkg install <file>`) has only that check; it now says
which API the package needs and which the firmware has. A package already
installed that a firmware cannot load (after `update rollback`, say) is not
started, and `log` says why.

### What it offers

| Area | Calls | Notes |
|---|---|---|
| Output, time, memory | `fw_printf`, `fw_log`, `fw_millis`, `fw_micros`, `fw_malloc`, `fw_free` | see Memory below |
| Commands | `rpc_register_command` | removed automatically on unload |
| Tasks | `fw_task_spawn`, `fw_task_sleep_ms`, `fw_task_yield`, `fw_task_should_stop`, `fw_task_kill`, `fw_cores`, `fw_core_id` | a task may run on either core |
| Files | `fw_file_read`/`write`/`append`/`read_at`/`size`/`copy`/`rename`/`remove`/`exists`, `fw_mkdir`, `fw_dir_count`, `fw_dir_entry`, `fw_storage_roots` | paths are absolute; the SD card is read-only |
| Registry | `fw_reg_get`, `fw_reg_set`, `fw_reg_get_int`, `fw_reg_has`, `fw_reg_save` | the persistent key-value store |
| Disk activity (1.32) | `fw_storage_io` | how busy the flash and the card were over the last second, and how much was read and written: what `iostat` shows |
| Outbound, UDP, tunnel (1.33) | `fw_tcp_connect` (with `FW_TCP_TLS`), `fw_udp_open`/`send`/`recv`/`close`, `fw_tun_open`/`read`/`write`/`close` | a connection the package opens (plain or verified TLS; read and written with `fw_tcp_recv`/`send`/`close`), datagrams both ways, and a network interface whose far side is the package, so packets it hands in reach the device's own servers. What the `tailnet` package is built on. Two TLS connections, four UDP sockets and one tunnel for the whole device |
| Swap memory (1.31) | `fw_vm_alloc`, `fw_vm_read`, `fw_vm_write`, `fw_vm_free` | a block in the swap file, read and written through an 8 KB cache; for data too big for RAM. Needs `swap on`, or on a Pico 2 and Pico 2 W Swap.Auto on (the default), which starts one for the package when it asks; freed when the package unloads |
| Swap figures (1.35) | `fw_swap_stats` | what is in swap and what it can hold, the OS's memory paged out by Swap.Auto, page-outs and page-ins, the swap file's cache hits: what `swap` and `meminfo` show, for a meter |
| Terminal UI | `fw_tui_begin` … `fw_tui_present`, `fw_tui_poll` | a full-screen grid; only changes reach the wire |
| Framebuffer | `fw_fb_*` | drawing into a frame in memory |
| Display (1.36) | `fw_display_info`, `fw_display_show`, `fw_display_release`, `fw_display_control`; for drivers `fw_display_attach`, `fw_display_wait`, `fw_display_detach` | one display for every program, whatever the panel: see The display below |
| GPIO, ADC | `fw_gpio_*`, `fw_adc_*` | `fw_gpio_usable` says which pins the board leaves free |
| Buses | `fw_i2c_*`, `fw_spi_*`, `fw_uart_*` | |
| PWM, PIO | `fw_pwm_*`, `fw_pio_*` and the instruction encoders | PIO state machines are claimed and released |
| Power | `fw_power_sleep`, `fw_power_dormant`, `fw_power_source` | |
| Network | `fw_net_*` (`fw_net_ping`, `fw_net_scan2` among them), `fw_http_get`, `fw_http_request` (1.28: any method, a body, headers, the final URL), `fw_http_download`, `fw_http_measure`, `fw_tcp_*` | verified HTTPS; TCP servers, and from 1.33 outbound TCP/TLS, UDP and a tunnel (above). The tunnel feature is not in the Pico W's standard image, where those calls fail |
| Shell | `fw_shell_run`, `fw_shell_run_detached` and `fw_shell_done`, `fw_line_read`, `fw_progress` | runs with the logged-in user's rights; never asks for a password (see below) |
| System | `fw_time_get`/`set`, `fw_random*`, `fw_sha256`, `fw_unique_id`, `fw_board`, `fw_heap_*`, `fw_clock_hz`, `fw_cpu_percent`, `fw_task_self`, `fw_task_list` (1.29), `fw_busy_wait_us`, `fw_power_min_sleep_ms`, `fw_reboot` | |
| Add-on hardware | `fw_gpio_watch`/`events`, `fw_nfc_*` | pin-change events; the NFC reader where the image has the add-on drivers |
| Bluetooth audio (1.38) | `fw_bta_scan`, `fw_bta_connect`, `fw_bta_disconnect`, `fw_bta_play`, `fw_bta_pause`, `fw_bta_volume`, `fw_bta_status` | find a speaker or headphones, connect, play a 16-bit WAV to it from flash or the SD card, pause, set the volume, and read what is going on (kept as events happen, so a screen can ask every frame). The code `btaudio` runs. Every call answers -1 on an image without Bluetooth audio. Untried with a speaker. |
| Message bus (1.38) | `fw_bus_sub`, `fw_bus_unsub`, `fw_bus_pub`, `fw_bus_recv` | small messages (64 bytes) on named topics (`gps/fix`; a subscription may end in `/*`), copied into each subscriber's queue of eight; a full queue drops its oldest, a publisher never waits, and a package's subscriptions end when it unloads. Topics are 1 to 24 characters of `a-z0-9_/.-`; 12 subscriptions for the whole device. `bus` at the shell lists the subscriptions and publishes or listens by hand |
| Local names (1.38) | `fw_dns_local_set` | hand the firmware a list of names and addresses (the tailnet package's peers); the resolver checks it before a DNS server, so `ping`, `ssh` and every package's lookups find those machines by name. Replaces the package's last list; the names go when it unloads |
| Status (1.37) | `fw_sys_info`, `fw_pkg_loaded`, `fw_key_get` | the version, image, user, counts of commands, accounts and recommended actions, the governor's base clock, the package cache and whether output is a terminal; the loaded packages; one key without taking the screen |

The C runtime the compiler assumes is exported too: integer division, 64-bit
and soft float/double arithmetic, `memcpy`/`memset`/`memmove`/`memcmp`, the
common `str*` functions and `snprintf`. There is **no** `operator new`, no
`atoi`/`strtol` and no `sprintf`/`vsnprintf`; a package that needs to parse a
number writes the few lines it takes.

## System packages

A system package is a command of the OS that lives in a package instead of the
firmware's slot: `top`, `fetch` and `settings` today (`os/apps/<name>`). The slot has
a fixed size on every board and every built-in costs some of it whether or not anybody
runs it; a system package costs filesystem instead, and RAM only while it runs.

- **Part of the OS.** Each is built with the firmware (`RPC_SYSAPPS` in
  os/CMakeLists.txt), its version is the build's (`2.0.<build>`), and
  `tools/release.py` publishes it with the release: `releases/sys/<build>/<target>.json`
  (signed like `latest.json`) and `<target>/<name>.app` beside it, one directory per
  build that a later release never overwrites. A board needs the packages of the build
  it runs, not the newest: one built for a newer ABI minor is refused by older firmware.
- **The firmware knows them without loading them.** `os/core/sysapps.cpp` lists each
  command, its package, its help line and who may run it. At boot an installed system
  package is not loaded to learn its commands; they are noted from the table, and the
  package loads when one is typed. A package has no say in its own level, so the
  table gives it: `settings` needs an admin as it did built in (`rpc_register_command`
  applies the table's level and forms by name). `help` lists them under their own
  topics and has their pages even when they are not installed (help_db.inc keeps their
  records). `os/host/sysapps_test.cpp` checks every package registers exactly what the
  table says.
- **Installing.** `update system` shows where they stand; `sudo update system install
  [name...]` fetches this build's list over Wi-Fi or through the bridge, checks its
  signature and each package's SHA-256, and installs. `update install` downloads the
  new build's into `/os/sys-<name>.new` before it restarts, and the new firmware
  installs them at its first boot. A board that boots a build whose packages are
  missing or from another build fetches them in the background once Wi-Fi is up
  (quietly; the outcome is in `logdump`). It remembers a build the
  release never published, so it does not ask again at every boot. `rpc flash`
  (RPCortex Studio) runs `sudo update system install` through its bridge after a
  flash when the board says some are missing, which covers a board with no radio.
- **Offline.** With no network and no computer, a missing one says what it is and how
  to get it; nothing a broken system needs is a system package (`update`, `pkg`,
  `rpc`/link, `fscheck`, `diag` and the rest stay in the firmware). From a computer,
  `rpc install` takes a `.app` from the release page or from `os/build_<board>/apps/`.
- **Removable.** `sudo pkg remove fetch` (or `sudo features remove fetch`) removes it
  and records that in `Sys.Removed`, so neither the boot fetch nor `update system
  install` puts it back; `sudo features add fetch` or installing it by name does.
- **Where packages cannot run** (the ESP32-S3), the same sources are compiled into the
  firmware and registered as built-ins (`shell/sysapps_builtin.cpp`). The emulator
  image (`build.sh --emu`), which has no network, carries them the way the development
  packages ship (`shell/stock.cpp`).
- **What can move.** A command can become one when it is not on the boot path, not
  needed to recover a broken board, not called by another package through
  `fw_shell_run` (a package cannot run another package's command: `logdump`, `pulse`,
  `ntp`, `sysinfo` and `edit` are called that way), and needs nothing beyond the ABI,
  or little enough that the new calls cost less than the command saves.

## Full-screen apps: rpc_tui.h

The `fw_tui_*` calls give a package text, boxes, fills and events. `os/include/rpc_tui.h`
is the layer on top that every full-screen app otherwise writes for itself:

| | |
|---|---|
| `RtList` | a scrolling list that keeps its selection on screen: arrows, Page Up/Down, Home/End, the mouse wheel, a click to select and a second click to open, a scrollbar when it does not fit. It holds no items; a callback names item *i* |
| `RtInput` | one line of text to type into: cursor keys, Home/End, Backspace/Delete, Ctrl+U, a secret mode that shows stars |
| `rt_menu` | pick one of a few things |
| `rt_confirm` | Yes or No, with No first, so Enter on its own is the safe answer |
| `rt_prompt` | a line of text in a box |
| `rt_message` | a note with OK, wrapped to fit |
| `rt_progress`, `rt_hints` | a progress bar, and the key hints along the bottom |

It is a header, included in one `.cpp`. It adds no firmware call, so it works on every
firmware with the TUI, and only the widgets a package uses take any room in it.

Widgets are drawn every frame from a rectangle the app works out from `fw_tui_size`,
rather than remembering where they were put. When the window changes size
(`FW_EV_RESIZE` over SSH, Ctrl+L on a serial line), the next frame simply comes out at
the new size. Event handlers say what happened: `RT_NONE` (not this widget's),
`RT_USED`, `RT_CHOSEN` (Enter, or a second click) or `RT_CANCEL` (Escape). The dialogs
run their own loop and return the answer.

`os/apps/tuidemo` is the worked example: a list with all of the dialogs on top of it, in
about 150 lines. `os/host/rpctui_test.cpp` tests every widget against a pretend screen.

## The display (API 1.36)

A program draws a frame with `fw_fb_*` and hands it to `fw_display_show`. Which panel
shows it is not the program's business: a **display driver**, itself a package, has
attached to the firmware and puts frames on its panel. A program written once works on
whichever one is fitted. `display` at the prompt says what is attached.

The display needs an image built with the `drivers` feature, which no standard image
has: the release's `-drv` variant images do (`features available` lists them for the
board). Without it `fw_display_info` returns 0 and a driver's `fw_display_attach`
returns -2.

`os/apps/tunes` is a whole program built this way: screens drawn with `fw_fb_*` and
shown on whatever 128x64 display is attached, an EC11 encoder decoded by a task of its
own every 2 ms, two buttons, and Bluetooth audio (`fw_bta_*`). Its screens are kept in a
file with no firmware calls but drawing, so `host/tunes_test.cpp` tests them on a
computer.

```c
#define FW_DISPLAY_MONO_VLSB  1      // the fw_fb_* layout: a byte is 8 pixels down, page-major

typedef struct FwDisplayInfo {
    unsigned size;                   // sizeof(FwDisplayInfo), set by the caller
    int      width, height;
    int      format;                 // FW_DISPLAY_MONO_VLSB
    char     name[24];               // the driver and panel, as `display` shows it
} FwDisplayInfo;

int  fw_display_info(FwDisplayInfo *info);         // 1 and filled; 0: no display attached
int  fw_display_show(const struct FwFrameBuf *f);  // 1 shown; 0 none; -1 wrong size; -2 another program has it
void fw_display_release(void);                     // give it back
int  fw_display_control(int what, int value);      // FW_DISPLAY_POWER, _CONTRAST, _INVERT; 1 passed on
```

- **Copied.** `fw_display_show` copies the frame (128x64 is 1 KB), so the program can draw
  the next one straight away. The driver sends only what changed.
- **One program at a time.** The first program to show a frame has the display until it
  calls `fw_display_release` or its task ends; another gets -2. With nobody holding it,
  `display console on` shows the last lines the console printed, so a board with a
  screen and no program for it still says something useful. Only the console is shown:
  never an SSH or Bluetooth session.
- **Sizes.** Up to 128x64, mono, in v2.0. The structs carry their size so colour panels
  can be added in v2.1 without new calls.

A **driver** is a package that runs a task (as `httpd` does) and stays loaded:

```c
typedef struct FwDisplayEvent {
    unsigned size;                   // sizeof(FwDisplayEvent), set by the caller
    int      kind;                   // FW_DISPLAY_EV_FRAME or FW_DISPLAY_EV_CONTROL
    int      what, value;            // for a control: what and its value
} FwDisplayEvent;

int  fw_display_attach(const FwDisplayInfo *info); // 1: this task is the display; 0: one is attached; -1 bad info;
                                                   // -2: no display support in this image
int  fw_display_wait(struct FwFrameBuf *into, FwDisplayEvent *ev, unsigned timeout_ms);
                                                   // 1: an event (a frame is copied into `into`); 0 timeout;
                                                   // -1: not the attached driver, or the task is stopping
void fw_display_detach(void);
```

One call to wait on, frames and controls alike, so a driver is a loop. A driver whose
task ends is detached by the firmware. `oled` in the package repository is the first:
SSD1306, SSD1309 and SH1106 over I2C.

## Drivers (API 1.36)

A **driver** is a package that puts a kind of device at the OS's service, so programs
use it without carrying code for it. Its header says so:

```c
RPC_APP_VER_FLAGS("oled", "1.0", RPC_APP_F_DRIVER | RPC_APP_DRIVER_CLASS(RPC_DRIVER_DISPLAY));
```

It registers a command with its own name that takes `start [key=value ...]` and `stop`,
runs a task and stays loaded while the task runs, and never calls into another package:
programs reach it through the firmware's hub for its class (only the display has one
so far). docs/DRIVERS.md has the rest: the classes and flag bits, `driver use`, the
repository entry, and plug and play (`driver scan` and the `pnp` package).

## Rules that are not obvious

**Memory.** On an RP2350 a package runs sandboxed, and `fw_malloc` hands out
memory from a 12 KB block that belongs to the current call and is given back
when it returns, so nothing allocated in one command survives to the next. A
task the package spawns is placed in the same sandbox, with a block of its own
for as long as it runs. A package that never calls `fw_malloc` says so with
`RPC_APP_F_NO_HEAP` in its header (firmware after v2.0.884) and gets a token block
instead, 12 KB less for every command and every task of it that is running.
`static` variables are part of the package's own
writable half and stay for as long as it is loaded, which is not for ever (next
rule). With no `operator new`, objects are constructed in place
(`new (buffer) T()`) in static storage.

**A package is loaded only while it is used.** It is loaded at boot to learn its
commands, unloaded, and loaded again when one of them is typed. Afterwards it
goes at once if its header says `RPC_APP_F_ON_DEMAND`, after 20 seconds unused
if it says nothing (every package built before this rule), and never on its own
if it says `RPC_APP_F_RESIDENT`. A task it started keeps it loaded until the task
ends, so a background server (`httpd bg`) still works with `ON_DEMAND`. When
memory runs short, idle packages are unloaded first, least recently used, before
anything that needed the memory is refused. So state kept in `static` between two
commands with nothing running is lost when the package unloads: keep it in the
registry (`fw_reg_set`) or a file, or set `RESIDENT` and pay its RAM for the
whole uptime. `apps -v` shows what each loaded package holds and why it is still
there.

**Recently used packages are cached.** A package whose use has ended may stay
loaded while memory is plentiful (at most four, together at most an eighth of the
heap), so its next start is a lookup instead of a load; it is the first thing
unloaded when anything needs the room. It starts every use from the cache the
way a fresh load would: its writable half (`static` data, `.bss`, the GOT) is put
back to how it was when `app_main` returned. So `app_main` should only register
commands and set up plain data. Opening a file or starting something there and
keeping the handle in a `static` gives every later use the same handle again;
do that in the command. On a board without the sandbox (RP2040), a package whose
`app_main` called `fw_malloc` is never cached.

```cpp
RPC_APP_VER_FLAGS("greet", "1.1", RPC_APP_F_ON_DEMAND);
```

**Long loops check `fw_task_should_stop()`.** It is how Ctrl+C and `kill` reach a
package. A loop that never asks cannot be stopped. Every `fw_*` call also tells
the watchdog the task is alive, so a loop that calls nothing for seconds at a
time is indistinguishable from a hang.

**Pointers are checked.** Every pointer a package passes into the OS is checked
against the package's own memory. A bad one fails that call; it does not reach
the OS's memory.

**A package command cannot run another package's command** through
`fw_shell_run`: the shell refuses it by name. `fw_shell_run_detached` runs a line
on a task of its own and is the way to do it. Firmware commands (`wifi`, `btaudio`,
`date` …) are fine either way.

**sudo, from a package.** A line that changes the system (`pkg install`, `service
add`, `regreset` and the rest in PERMISSIONS.md) needs `sudo` in front, as at the
prompt. A package's line never asks for the password, because the package owns
the screen and the keys: `sudo` uses the session's grace if there is one and is
refused otherwise, with a line saying to run `sudo -v` first. A package run with
sudo (`sudo mypkg setup`), or started by a service or a startup item, already runs
with it, and so does every task it spawns. Firmware from before sudo takes the
word `sudo` from an admin as it always did, so putting it in front works on both.
The file calls follow the same rule for `/os` and `/etc`: they fail for an admin's
package unless it runs with sudo. `fw_mkdir` is checked like the rest. `fw_reg_set`
of the settings that decide who gets in or what runs (the `reg` row in
PERMISSIONS.md: `System.Autonomous`, `SSH.*`, `Alias.*`, `Pkg.Repos` and the rest)
needs sudo too.

**A failed call is an answer.** File, network and bus calls return negative or
zero on failure. A package that ignores them behaves strangely rather than
crashing, which is harder to find.

## The sandbox, and how the two chips differ

On **RP2350** boards (Pico 2, Pico 2 W) a package runs unprivileged, with the
memory protection unit allowing exactly five regions: its code and read-only
data (executable, read-only), its data and bss (writable, never executable), its
call veneers, its own stack, and its own heap block. Everything else, including
the OS, the peripherals and flash, is out of reach, so hardware is only ever
touched through `fw_*` calls. A package that faults costs the command it was
running, not the device. `os/UNPRIV-DESIGN.md` has the reasoning.

On **RP2040** boards (Pico, Pico W) the memory protection unit is too coarse for
that layout, so packages run privileged with stack guards only. The armv6m build
runs on both; it simply has no fence on an RP2040.

**The FPU.** An armv8m package may use the RP2350's single-precision FPU
directly, unprivileged. Its registers belong to the task that uses them: the
scheduler keeps s16-s31 (and whether the task has any floating-point state at
all, CONTROL.FPCA) per task across every switch and core change, and a package
call keeps the firmware's own across a call that is abandoned (a fault, a stop
it ignored). The hardware saves s0-s15 and FPSCR in an exception's frame, which
the stack guard band already allows for. `selftest`'s armv8m build checks the
registers across a few thousand yields between three tasks. Double precision
is not in the FPU: a `double` is still a call into the firmware.

## Checked when it is built

Because an RP2040 has no fence, the build checks every package before it exists
(`tools/pkgcheck.py`, run by `rpc_add_app`), and the package index refuses one that
fails. A package is refused when it:

- calls anything that is not in the ABI (`os/abi_symbols.txt`);
- carries a relocation the loader does not apply;
- contains `cpsid`/`cpsie` (interrupts for the whole board), `msr` (core registers),
  `svc` (the loader builds the supervisor calls a package needs) or `bkpt`;
- in armv8m code, contains a coprocessor instruction (`mcr`, `mrc`, `mcrr`, `mrrc`,
  `cdp`, `ldc`, `stc`: the RP2350's GPIO, double-precision and redundancy
  coprocessors answer unprivileged code, and the memory protection does not cover
  them), `sg`, `bxns` or `blxns` (the Security Extension), or `vmsr` (the FPU's
  modes, which are not kept per task);
- has a header that claims another target than its code is built for;
- uses a fixed address as an address: a constant loaded or built into a register
  and then read, written or called through, when it points into the peripherals,
  the SIO block, the core's private registers, the flash or its controller, the
  OS's RAM or the boot ROM.

It warns about reads of peripheral registers and flash, `udf`, and `wfi`/`wfe`.
Float constants and ordinary pointer arithmetic are not mistaken for addresses
(`tools/test_pkgcheck.py` compiles one package per case, including those, for
both targets). Thumb-2 constants built in two halves (`movw`/`movt`) are
followed like any other. A fat package is checked slice by slice.

The guidelines that follow from it:

- **Every piece of hardware through `fw_*`.** GPIO, I2C, SPI, PWM, timers, flash and
  the radio all have calls. A register address in a package is refused even when
  it would have worked, because the next board may have something else there.
- **No interrupts, no core registers.** A package that needs something to happen
  on time uses a task (`fw_task_spawn`) and `fw_task_sleep_ms`.
- **No function pointers made from numbers.** Calls go through the ABI or the
  package's own functions.
- `./build.sh`, or `tools/pkgcheck.py os/build_<board>/apps/<name>.app` on its own, says what it
  found and where (`function+offset`, for `arm-none-eabi-objdump -d`).

**What it cannot do.** No check of native code can prove it never writes outside its
own memory: an address can be computed at run time from anything, and
`test_pkgcheck.py` keeps a case that shows exactly that getting through. This
catches mistakes and the plain kind of malice. On an RP2350 the hardware enforces
the rest. On an RP2040, the complete answer to a package nobody vouches for is
not to run it natively: write it as a WebAssembly app instead (below), which runs
checked by construction, slower, and on any board.

`havoc`, the fault-injection package, writes to flash on purpose and is the one
package let through by name (`DELIBERATE` in `tools/pkgcheck.py`), with its
findings still printed.

## Size

By default a package is copied whole into RAM when it loads. A large package can
opt in to running from flash instead (`rpc_add_app(name PIC)`), where only its
writable half and a small table stay in RAM, but there is **one flash slot** on a
Pico 2 or Pico 2 W (none on the RP2040 boards) and the first package to take it
keeps it.

A package loaded into RAM takes two allocations, its read-only half (code and
constants) and its writable half, and each must find a single free block of its
size; a booted board's largest free block is about 89 KB, far less than the free
total. So the ceiling is the largest single allocation the load makes (normally
the read-only half; the string table, the symbol table and the relocation recipe
have each been the one to fail) against the largest free block, not the package
against free memory (`loader-spike/firmware/loader.cpp`, "TWO ALLOCATIONS"). The
`wasm` package, for example, needs 72 KB in one piece, which a Pico 2 W running
Phylax D1 and tailnet does not have (53 KB, measured). `os/host/realapp_test.cpp`
measures the install cost for every package in the build and fails when one would
not install; it is worth reading its numbers when a package grows.

A download from the repository that passes its checksum and is refused only for want
of memory in one piece is not thrown away: it is kept in `/os/pkgboot/` and installed
at the next start, after the system packages and before any package loads or
service starts, when the heap is as whole as it gets with the OS up (`pkg.cpp`,
`pkg_at_boot_run`). `pkg install` and `pkg upgrade` say so and count it apart from
the failures; `pkg list` shows it as "at the next restart"; `sudo pkg remove <name>`
cancels it; a newer copy installed by hand in the meantime makes it a no-op. The
file is renamed `.try` while it installs, so an install that brings the board down
is dropped at the next start rather than tried at every one, and a maintenance boot
skips the step. Seen on a Pico 2 W (wasm 1.0 to 1.1, next to Phylax D1 and tailnet,
2026-12-17).

## Testing without a board

Packages are tested on the PC by compiling them with a fake of the calls they
use: `os/host/` has several, and `fakefw_d1.inc` is the fullest. A test drives the
package's commands or screens directly and checks what they printed, wrote or
drew. The emulator (`emu/`) runs the real firmware on an emulated RP2040 for
anything that needs the scheduler, the filesystem or the loader;
`emu/README.md` covers what it can and cannot model. `TESTING.md` covers the
host suite.

## WebAssembly apps

A WebAssembly app is the other way to write software for RPCortex: one `.wasm`
file, built from C or Rust (or anything else that targets wasm32), that runs on
every board the same way. Nothing in it is machine code. The `wasm` package
interprets it, and everything it can do outside its own memory is one of the
calls of the `rpc` import module, each of which checks the app's pointers
against that memory. So an app cannot corrupt the OS by any instruction it can
contain, on an RP2040 as on an RP2350, and the author builds once for every
board. The price is speed and room. Integer work runs about 50 times slower
than the same C compiled natively (a sieve: 52 times on a Pico, 46 on a Pico 2
W), float-heavy work 1.3 to 2.3 times slower (native code pays for software
floating point too, and on an RP2350 a supervisor call for every operation),
and an app has tens of kilobytes rather than hundreds. On the ESP32-S3 the
benchmark (wasm-sdk/c/examples/bench.c) runs 49 to 79 times slower than native
for integer work and 28 times for float work: native code there has a
single-precision FPU.

`wasm-sdk/` has the header, the Rust crate, the build scripts and the examples.

### Building one

In C, with [wasi-sdk](https://github.com/WebAssembly/wasi-sdk/releases) unpacked
anywhere and `WASI_SDK_PATH` pointing at it:

```c
#include "rpc.h"

RPC_APP("hello", "1.0", "say hello from WebAssembly");

RPC_MAIN {
    rpc_print("hello\n");
    return 0;
}
```

```
wasm-sdk/c/build.sh hello.c -o hello.wasm
```

In Rust, with `rustup target add wasm32-unknown-unknown`, a `no_std` cdylib
crate that depends on `wasm-sdk/rust/rpc` (`examples/hello` is the template):

```rust
#![no_std]
use core::fmt::Write;
rpc::app!("hello-rs", "1.0", "say hello from Rust");

#[no_mangle]
pub extern "C" fn rpc_main() -> i32 {
    let _ = writeln!(rpc::Out, "hello, {} arguments", rpc::arg_count());
    0
}
```

```
wasm-sdk/rust/build.sh path/to/crate -o hello-rs.wasm
```

- **`RPC_APP` / `rpc::app!`** names the app: its command name (lower case, up to
  19 characters), its version and a help line. It becomes the module's
  `rpc_app` custom section, which `pkg` reads as it reads an `.app`'s header.
- **`rpc_main`** is the entry point; its return value is the exit status.
- The build scripts set what a board needs: the WebAssembly 2.0 instruction set
  ("lime1") and nothing newer, a 4 KB stack, and the linker's `__heap_base` and
  `__data_end` exported, which is what lets the runtime give the app the memory
  it uses instead of whole 64 KB pages.
- **No `printf`, no `malloc`** (no `std` and no `alloc` in Rust). Both would
  import WASI, which the OS does not provide, and the module is refused at
  install; and an allocator grows memory 64 KB at a time. Static buffers,
  `rpc_print` and the small formatters in `rpc.h` (or `core::fmt` in Rust) do the
  job.
- `tools/wasmcheck.py app.wasm` checks what the package index checks: a
  well-formed module, its `rpc_app` section, imports only from `rpc` with the
  signatures the runtime gives them, an entry point, the memory markers, at most
  32 KB.

### Installing and running

```
rpc install hello.wasm           from a computer
sudo pkg install hello.wasm      on the board, from a file there
hello one two                    it is a command now
wasm run -v /home/me/hello.wasm  run one without installing it, with its numbers
wasm check|info|list
```

`pkg install` reads the module, puts it in `/os/pkg`, has the runtime load and
validate every function in it, and lists it; `pkg list` marks it
`WebAssembly`, `pkg remove` takes it out, and a repository entry with `"arch":
"wasm"` installs one by name. The `wasm` package must be installed first (`sudo pkg
install wasm`; installing an app from the repository brings it along); it is an
on-demand package, in memory only while one of its apps runs. On the ESP32-S3,
which cannot load a package, the runtime is built into the firmware instead and
there is nothing to install. It registers at most 16 apps, and each takes one of the 96 entries the OS
keeps for the commands of packages that load on demand (`DEMAND_MAX` in
`os/shell/apps.cpp`). When that table is full the runtime stays loaded, holding
its 72 KB, and the log says so. Installing an app from a repository by name,
`wasm info` and `wasm list` have been run on an ESP32-S3, not yet on a Pico;
`pkg upgrade` of an app has not been run on a board (DEVICE-UNCONFIRMED).

### What an app can call (API 1.0)

Strings are always a pointer and a length, never NUL-terminated. A pointer or a
length outside the app's memory stops the app with `trapped: rpc.<call>: buffer
outside the app's memory`; nothing behind the call runs.

| Area | Calls |
|---|---|
| Console | `write`, `read_line`, `log` |
| Arguments | `arg_count`, `arg` (0 is the command's name) |
| Time and control | `millis`, `micros`, `sleep_ms` (cut short by Ctrl+C), `should_stop`, `yield`, `exit`, `time`, `random`, `board`, `api_version` |
| Files | `file_read` (at an offset), `file_write`, `file_append`, `file_size`, `file_remove`, `file_rename`, `mkdir`, `dir_count`, `dir_entry`: a relative path is taken from the shell's working directory (`.` and `..` included); with the rights of whoever runs the app |
| Full screen | `tui_begin`, `tui_end`, `tui_size`, `tui_clear`, `tui_text`, `tui_box`, `tui_fill`, `tui_present`, `tui_poll`, `tui_refresh`: the grid native packages draw on, closed for the app if it ends without `tui_end` |
| Network | `http_get` (verified HTTPS; the network bridge on a board without Wi-Fi) |
| Settings | `reg_get`, `reg_set`: kept as `Wasm.<app>.<key>`, so an app sees only its own |
| GPIO | `gpio_usable`, `gpio_init`, `gpio_pull`, `gpio_put`, `gpio_get`: the pins the board keeps for itself are refused |

`wasm-sdk/c/rpc.h` gives each one's arguments; the Rust crate has the same names.
A new call is a new name and a minor version: an app that imports one the board's
runtime does not have is refused before it starts, naming it. Changing what a
name does would be a new module, `rpc2`.

An app that loops without calling anything is still stopped by Ctrl+C or
`kill`, and still lets the other tasks on its core run: the interpreter asks
every 4096 branches.

### Memory

An app's module, the runtime's structures for it, its linear memory and the
interpreter's 6 KB stack come from one budget: what the board has free less
16 KB for the OS, at most 64 KB. A hello peaked at 14 KB in C and 20 KB in Rust
on a Pico and a Pico 2 W alike; the full-screen Rust example needs about 26 KB.
`wasm run -v` prints the peak.

- **Pico (RP2040)**: the package's 72 KB of code is copied into RAM while an app
  runs. At the console a Pico had room for it and 40 KB for the app.
- **Pico 2, Pico 2 W (RP2350)**: the package runs sandboxed, and its heap is the
  arena its header asks for (`RPC_APP_HEAP_KB(72)`, below). A Pico 2 has over
  300 KB free (`meminfo`; no app has been run on one yet). A Pico 2 W with Wi-Fi, Bluetooth, another package in its flash slot and twenty packages ran every
  example at the console, the full-screen one included, with little to spare:
  an app much bigger than those may not start there.
- **Pico W**: not enough. Its heap is 98 KB; with nothing running, 43 KB of it was
  free and 38 KB the largest piece (through `rpc exec`), and the runtime's code
  alone is 72 KB.
- **ESP32-S3** (runtime built into the firmware): up to 4 MB, from the 8 MB of
  PSRAM, of which 4 MB is the cap and 512 KB is left to the OS; malloc puts a
  block of 4 KB or more in the PSRAM and keeps smaller ones in the chip's own RAM. An
  installed app's module is still at most 32 KB, so that it installs on every
  board; `wasm run` of a file is limited only by the budget (half of it for the
  module).
- **Through `rpc exec`** (and so `rpc install`'s check) neither Pico has the
  room: EXEC holds part of the free heap for its output while the command runs
  (a sixteenth over the console, a quarter over SSH or Bluetooth). Run apps at the console (over SSH should do too, DEVICE-UNCONFIRMED).

**`RPC_APP_HEAP_KB(kb)`** (firmware after v2.0.789) is how any sandboxed package asks
for more than the 12 KB arena: put it beside the other flags in
`RPC_APP_VER_FLAGS`. Each call into the package then gets as much of that as the
board can spare, leaving 24 KB of the heap free and two 8 KB blocks to be had
(a full-screen app's grids), and never less than 12 KB. It is a request: check what `fw_malloc` returns.
Older firmware ignores it, and on an RP2040 it changes nothing.

### A native package, built for WebAssembly

The same source can also be a WebAssembly app, for the boards that run no
native code. `wasm-sdk/c/rpc_app_wasm.cpp` implements the `fw_*` calls a package
makes on top of the `rpc` module, and `tools/pkgwasm.py` compiles the package,
unchanged, with it:

```
tools/pkgwasm.py path/to/myapp -o myapp.wasm        every .cpp in the directory
tools/pkgwasm.py path/to/myapp --c-src lib/x.c --flags =-Ilib
```

`"wasm": true` in `pkgbuild.json` has `tools/pkgbuild.py` do the same and carry
the result in the fat file as its third slice; in this tree `rpc_add_app(<name>
WASM)` does it, when the build was configured with a wasm32 clang (wasi-sdk at
`WASI_SDK_PATH`) and otherwise leaves the fat file with the native slices alone.
The name, version and fw_malloc arena come from the package's `RPC_APP_VER_FLAGS`
(`RPC_APP_HEAP_KB`, else 12 KB), and the help line from its first command.
`wasm-sdk/c/rpc_app_wasm.h` is the full list of what maps; in short:

- **The same:** console output (`fw_printf`, `snprintf`, `vsnprintf`: integers,
  strings and characters with width, precision and flags; no floating point),
  `fw_malloc`/`fw_free` (a static arena, so the app is given only the memory it
  uses), files and directories (`fw_file_copy` streamed through read and append),
  the registry, the time, the board's name, `fw_line_read`, the full screen and
  `rpc_tui.h`, `fw_http_get`, sleeping and `fw_task_should_stop`.
- **Commands:** the app is installed under the package's name and runs the
  command of that name, or the first one registered. The others are reached as
  its first argument: `gzip gunzip x.gz`, `gzip tar tzf x.tgz`, `comet-search
  comet-wiki topic`.
- **Not there, with the native failure value:** `fw_shell_run` (-1; `pwd` alone
  answers `.`, and the runtime resolves a relative name from the shell's working
  directory), `fw_reboot` (says so and ends the app with status 1),
  `fw_net_connected` (answers 1, so a failed fetch reports the request's own
  failure), `fw_progress` (does nothing). A call that is in neither list does not
  link: the package needs the native build.
- **Settings** are the app's own (`Wasm.<app>.<key>`), not shared with the native
  build of the same package.
- `__wasm__` is defined for the rare part of a package that has to differ:
  `backup` refuses a restore, which would need the reboot.

Built this way, with an 8 KB C stack (the instruction set and exports as above).
The peak is the host suite's, on a 64-bit computer with AddressSanitizer, and
overstates what a board needs (a hello that peaks at 14 KB on a Pico reads 27 KB
there); it is for comparing the packages with each other:

| Package | .wasm | Peak, host run | What it lacks |
|---|---|---|---|
| greet | 4 KB | 27 KB | |
| calc | 13 KB | 42 KB | |
| rpcmark | 6 KB | 44 KB | its scores measure the interpreter, not the chip |
| gzip (gunzip, zcat, tar) | 28 KB | 126 KB | its 48 KB arena is more than a Pico gives an app (a Pico takes the native slice) |
| tuidemo | 14 KB | 43 KB | |
| comet-search (comet-wiki) | 9 KB | 50 KB | |
| backup | 11 KB | 40 KB | `restore` (it ends in a reboot) |
| fileexp (files, fm, explorer) | 18 KB | 64 KB | opening a file (Enter runs `edit`: the screen closes and comes back with nothing done), copy and move, installing a package: each runs a shell command |

`os/host/wasmapps_test.cpp` builds these (when there is a wasm32 clang) and runs
each under the real runtime with a smoke check of what it is for. calc, greet,
rpcmark and gzip have been installed from the repository and run on an ESP32-S3;
the other four have not run on a board (DEVICE-UNCONFIRMED).

### Testing without a board

`os/host/wasmrt_test.cpp` runs the real interpreter and the real `rpc` module
against a fake of the firmware, with modules built byte by byte; run it with a
file (`wasmrt_test app.wasm args`) to run an app on the computer, which prints
what it printed and its memory peak.

## Gaps worth knowing about before starting

- **Wired audio output.** There is no PCM or I2S call. A PIO state machine can
  drive an I2S DAC and PWM can drive a simple speaker, both through calls that
  exist. Bluetooth speakers have their own calls (`fw_bta_*`, 1.38).
- **USB HID and Bluetooth GATT** are not reachable from a package.

A package that needs one of these needs an ABI addition first. Additions go at
the end of the table in `api.cpp` and of `os/abi_symbols.txt` (which
`tools/check-abi-order.py` checks), with a minor bump and a line in `CHANGELOG.md`.
