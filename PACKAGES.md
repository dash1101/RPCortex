# Writing a package

A package is how software gets onto RPCortex without rebuilding the OS. It is a
small C++ program, built on a PC, copied to the device and installed with `pkg`.
Once installed it adds shell commands, and it can run tasks of its own, draw on
a terminal or a small display, and reach the board's hardware through the calls
the OS hands it.

This is the reference for building one. `os/apps/greet/` is the smallest real
example and `os/include/rpc_app.h` is the only header a package includes; both
are worth having open alongside this.

---

## What a package is

A package is a relocatable ELF object (`.app`). It is **never linked against the
firmware**. Every OS service it uses is declared `extern` in `rpc_app.h`, and when
the package is loaded the loader patches each call site from a table of exported
symbols (`os/api.cpp`). That table is the ABI.

Because nothing is linked, one `.app` runs on every board the OS supports: they
are all built for Cortex-M0+ (ARMv6-M), which the RP2350's ARMv8-M Baseline is a
superset of.

## The smallest one

```cpp
#include "rpc_app.h"

RPC_APP_VER("greet", "1.0");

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

- **`RPC_APP_VER(name, version)`** writes a header into the package: a magic
  number, the ABI version it was built against, its name and its own version.
  `pkg` reads the version from here, so it is the one place to bump it.
  `RPC_APP(name)` is the same with version `"1.0"`.
- **`app_main`** runs once, when the package loads. It is where commands are
  registered and anything that must exist before the first command is set up.
- **`rpc_register_command(name, help, fn)`** adds a shell command. The OS records
  which package owns it and removes it when the package unloads, so a package
  cannot leave a command behind that points into freed memory.
- A command function is an ordinary `int f(int argc, char **argv)`: `argv[0]` is
  the command name, the return value is the exit status.

## Building

1. Put the source in `os/apps/<name>/`. One `.cpp` or several.
2. Add `rpc_add_app(<name>)` to `os/CMakeLists.txt` beside the others.
3. `./build.sh pico2_w` (or any board). The result is `os/build_<board>/apps/<name>.app`;
   `make app_<name>` in the build directory rebuilds just that one.

Packages are compiled with `-mcpu=cortex-m0plus -Os -std=c++17 -fno-exceptions
-fno-rtti -fno-use-cxa-atexit`. Several source files are compiled separately and
partially linked (`ld -r`) into one object, so the files stay separate units and
the loader still sees one package.

Two checks run on every build and fail it early rather than on a device:

- **Every symbol must resolve** against `api.cpp` (`tools_checkapp.py`). A call to
  something the OS does not export, or a declaration nothing defines, is a build
  error naming the symbol.
- **No two files of one package may share a file-scope name** (`tools_checkuniq.py`).
  Separate units make that legal on the device, but the host tests compile a
  package into one unit, where it is a redefinition.

## Getting it onto a device

From a PC, over the serial console, with the command-line tool
(`rpc`, from [RPCortex Studio](https://github.com/dash1101/rpcortex-studio)):

```
rpc install os/build_pico2_w/apps/greet.app
rpc exec greet
```

`rpc install` sends the file to `/tmp`, checks the sha256 of what landed, runs
`pkg install` on the device and removes the copy. `tools/putfile.py` does only
the sending, for a device to install from by hand (`pkg install greet.app`).

A package published to a repository is installed by name instead (`pkg install
greet` on the device, or `rpc install greet`, which downloads it on the PC so the
device needs no network); `pkg update`, `pkg upgrade`, `pkg remove` and `pkg list`
do what they say.

## The ABI

### Versions

`RPC_API_MAJOR` and `RPC_API_MINOR` in `rpc_app.h` are baked into every package.

- A **minor** bump adds calls. A package built against an older minor still runs;
  one built against a **newer** minor is refused, because it may call something
  this firmware does not have. Flash the firmware before installing a package
  built for it.
- A **major** bump removes or changes a call, and refuses every package from the
  previous major.

New calls are only ever added at the **end** of the export table. A package
installed into a flash slot has each call's table position written into it, so
anything but an append would point existing packages at the wrong function.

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
| Swap memory (1.31) | `fw_vm_alloc`, `fw_vm_read`, `fw_vm_write`, `fw_vm_free` | a block in the swap file, read and written through an 8 KB cache; for data too big for RAM. Needs `swap on`; freed when the package unloads |
| Terminal UI | `fw_tui_begin` … `fw_tui_present`, `fw_tui_poll` | a full-screen grid; only changes reach the wire |
| Framebuffer | `fw_fb_*` | drawing for a small display the package pushes itself |
| GPIO, ADC | `fw_gpio_*`, `fw_adc_*` | `fw_gpio_usable` says which pins the board leaves free |
| Buses | `fw_i2c_*`, `fw_spi_*`, `fw_uart_*` | |
| PWM, PIO | `fw_pwm_*`, `fw_pio_*` and the instruction encoders | PIO state machines are claimed and released |
| Power | `fw_power_sleep`, `fw_power_dormant`, `fw_power_source` | |
| Network | `fw_net_*`, `fw_http_get`, `fw_http_download`, `fw_tcp_*` | verified HTTPS; TCP servers, and from 1.33 outbound TCP/TLS, UDP and a tunnel (below) |
| Shell | `fw_shell_run`, `fw_shell_run_detached`, `fw_line_read` | runs with the logged-in user's rights; never asks for a password (see below) |
| System | `fw_time_get`/`set`, `fw_random*`, `fw_sha256`, `fw_unique_id`, `fw_board`, `fw_heap_*`, `fw_reboot` | |

The C runtime the compiler assumes is exported too: integer division, 64-bit
and soft float/double arithmetic, `memcpy`/`memset`/`memmove`/`memcmp`, the
common `str*` functions and `snprintf`. There is **no** `operator new`, no
`atoi`/`strtol` and no `sprintf`/`vsnprintf`; a package that needs to parse a
number writes the few lines it takes.

## Full-screen apps: rpc_tui.h

The `fw_tui_*` calls give a package text, boxes, fills and events. `include/rpc_tui.h`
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

`apps/tuidemo` is the worked example: a list with all of the dialogs on top of it, in
about 150 lines. `os/host/rpctui_test.cpp` tests every widget against a pretend screen.

## Rules that are not obvious

**Memory.** On an RP2350 a package runs sandboxed, and `fw_malloc` hands out
memory from a 12 KB block that belongs to the current call and is given back
when it returns, so nothing allocated in one command survives to the next. A
task the package spawns is placed in the same sandbox, with a block of its own
for as long as it runs. `static` variables are part of the package's own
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
of the settings that decide who gets in (`System.Autonomous`, `SSH.*`, `Alias.*`,
`System.SafeBoot*`, `Pkg.Repos`) needs sudo too.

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
running, not the device. `UNPRIV-DESIGN.md` has the reasoning.

On **RP2040** boards (Pico, Pico W) the memory protection unit is too coarse for
that layout, so packages run privileged with stack guards only. The same `.app`
runs on both; it simply has no fence on an RP2040.

## Checked when it is built

Because an RP2040 has no fence, the build checks every package before it exists
(`tools/pkgcheck.py`, run by `rpc_add_app`), and the package index refuses one that
fails. A package is refused when it:

- calls anything that is not in the ABI (`os/abi_symbols.txt`);
- carries a relocation the loader does not apply;
- contains `cpsid`/`cpsie` (interrupts for the whole board), `msr` (core registers),
  `svc` (the loader builds the supervisor calls a package needs) or `bkpt`;
- uses a fixed address as an address: a constant loaded or built into a register
  and then read, written or called through, when it points into the peripherals,
  the SIO block, the core's private registers, the flash or its controller, the
  OS's RAM or the boot ROM.

It warns about reads of peripheral registers and flash, `udf`, and `wfi`/`wfe`.
Float constants and ordinary pointer arithmetic are not mistaken for addresses
(`tools/test_pkgcheck.py` compiles one package per case, including those).

The guidelines that follow from it:

- **Every piece of hardware through `fw_*`.** GPIO, I2C, SPI, PWM, timers, flash and
  the radio all have calls. A register address in a package is refused even when
  it would have worked, because the next board may have something else there.
- **No interrupts, no core registers.** A package that needs something to happen
  on time uses a task (`fw_task_spawn`) and `fw_task_sleep_ms`.
- **No function pointers made from numbers.** Calls go through the ABI or the
  package's own functions.
- `./build.sh`, or `tools/pkgcheck.py build/apps/<name>.app` on its own, says what it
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
writable half and a small table stay in RAM, but there is **one flash slot per
board** and the first package to take it keeps it.

Installing needs the package's working set in a single block of memory, and a
booted board's largest free block is about 89 KB. `os/host/realapp_test.cpp`
measures that for every package in the build and fails when one would not
install; it is worth reading its numbers when a package grows.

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
pkg install hello.wasm           on the board (sudo), from a file there
hello one two                    it is a command now
wasm run -v /home/me/hello.wasm  run one without installing it, with its numbers
wasm check|info|list
```

`pkg install` reads the module, puts it in `/os/pkg`, has the runtime load and
validate every function in it, and lists it; `pkg list` marks it
`WebAssembly`, `pkg remove` takes it out, and a repository entry with `"arch":
"wasm"` installs one by name. The `wasm` package must be installed first (`pkg
install wasm`; installing an app from the repository brings it along); it is an
on-demand package, in memory only while one of its apps runs. On the ESP32-S3,
which cannot load a package, the runtime is built into the firmware instead and
there is nothing to install. It registers at most 16 apps, and each takes one of the 32 entries the OS
keeps for commands of on-demand packages (a Pico 2 W with twenty packages and
six apps used 28). When that table is full the runtime stays loaded, holding
its 75 KB, and the log says so. Installing an app from a repository by name,
`wasm info` and `wasm list` have been run on an ESP32-S3 (2026-12-06), not yet
on a Pico; `pkg upgrade` of an app has not been run on a board
(DEVICE-UNCONFIRMED).

### What an app can call (API 1.0)

Strings are always a pointer and a length, never NUL-terminated. A pointer or a
length outside the app's memory stops the app with `trapped: rpc.<call>: buffer
outside the app's memory`; nothing behind the call runs.

| Area | Calls |
|---|---|
| Console | `write`, `read_line`, `log` |
| Arguments | `arg_count`, `arg` (0 is the command's name) |
| Time and control | `millis`, `micros`, `sleep_ms` (cut short by Ctrl+C), `should_stop`, `yield`, `exit`, `time`, `random`, `board`, `api_version` |
| Files | `file_read` (at an offset), `file_write`, `file_append`, `file_size`, `file_remove`, `file_rename`, `mkdir`, `dir_count`, `dir_entry`: absolute paths, with the rights of whoever runs the app |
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

- **Pico (RP2040)**: the package's 75 KB of code is copied into RAM while an app
  runs. At the console a Pico had room for it and 40 KB for the app.
- **Pico 2, Pico 2 W (RP2350)**: the package runs sandboxed, and its heap is the
  arena its header asks for (`RPC_APP_HEAP_KB(72)`, below). A Pico 2 has over
  300 KB free (`meminfo`; no app has been run on one yet). A Pico 2 W with Wi-Fi, Bluetooth, Nova D1 and twenty packages ran every
  example at the console, the full-screen one included, with little to spare:
  an app much bigger than those may not start there.
- **Pico W**: not enough. Its heap is 93 KB; with nothing running, 43 KB of it was
  free and 38 KB the largest piece (through `rpc exec`), and the runtime's code
  alone is 75 KB.
- **ESP32-S3** (runtime built into the firmware): up to 4 MB, from the 8 MB of
  PSRAM, of which 4 MB is the cap and 512 KB is left to the OS; malloc puts a
  block over 16 KB in the PSRAM and keeps smaller ones in the chip's own RAM. An
  installed app's module is still at most 32 KB, so that it installs on every
  board; `wasm run` of a file is limited only by the budget (half of it for the
  module).
- **Through `rpc exec`** (and so `rpc install`'s check) neither Pico has the
  room: EXEC holds a quarter of the free heap for its output while the command
  runs. Run apps at the console (over SSH should do too, DEVICE-UNCONFIRMED).

**`RPC_APP_HEAP_KB(kb)`** (firmware after v2.0.789) is how any sandboxed package asks
for more than the 12 KB arena: put it beside the other flags in
`RPC_APP_VER_FLAGS`. Each call into the package then gets as much of that as the
board can spare, leaving 24 KB of the heap free and two 8 KB blocks to be had
(a full-screen app's grids), and never less than 12 KB. It is a request: check what `fw_malloc` returns.
Older firmware ignores it, and on an RP2040 it changes nothing.

### Testing without a board

`os/host/wasmrt_test.cpp` runs the real interpreter and the real `rpc` module
against a fake of the firmware, with modules built byte by byte; run it with a
file (`wasmrt_test app.wasm args`) to run an app on the computer, which prints
what it printed and its memory peak.

## Gaps worth knowing about before starting

- **Audio output.** There is no PCM or I2S call. A PIO state machine can drive
  an I2S DAC and PWM can drive a simple speaker, both through calls that exist;
  Bluetooth speakers are reachable through the `btaudio` command with
  `fw_shell_run`. A dedicated audio-out call would be a new ABI addition.
- **Networking** is a client for HTTP(S) and a TCP server. Outbound TCP, UDP and
  HTTP methods other than GET do not exist yet.
- **USB HID and Bluetooth GATT** are not reachable from a package.

A package that needs one of these needs an ABI addition first. Additions go at
the end of the table in `api.cpp`, with a minor bump and a line in `CHANGELOG.md`.
