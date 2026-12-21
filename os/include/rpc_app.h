// The app-facing ABI for RPCortex v2 (the real OS, not the spike).
//
// The one header an application includes. An app is a relocatable ELF object
// that never links against the firmware; it declares the services it wants as
// extern and the loader patches the call sites at load time from the symbol
// table the OS exports (firmware/api.cpp).
//
// This is a superset of the loader-spike ABI: same header/versioning mechanism,
// plus logging and — the important addition — rpc_register_command, which is how
// an installed app adds commands to the shell. That call is the C++ package
// system: a package is an app that registers commands when it runs.
#ifndef RPC_APP_H
#define RPC_APP_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// MAJOR: a symbol removed or changed — older-major apps refused.
// MINOR: a symbol added, or something a package may now rely on — older-minor
//        apps still run (everything they want is present); newer-minor apps
//        refused (they may want something absent).
//
// 1.34 added no symbol. It is the firmware that runs armv8m builds (below): the
// RP2350 keeps each task's floating-point registers across a task switch, and
// the loader reads the target from the header. A package built for armv8m is
// therefore stamped 1.34 or later, and older firmware refuses it as too new
// instead of running code it was never checked against. That holds only while
// no firmware that lacks the target check and the per-task FPU registers ever
// carries this minor or a later one: a branch that bumps the minor for some
// other reason and is released first takes 1.34, and this one moves up past it.
//
// 1.35 added fw_swap_stats (swap, for a meter).
// 1.36 added the display and drivers (fw_display_*).
// 1.37 added fw_sys_info, fw_pkg_loaded and fw_key_get: what the system packages
//      (top, fetch, settings) read that was not in the ABI before.
#define RPC_API_MAJOR 1
#define RPC_API_MINOR 38

typedef struct {
    uint32_t magic;          // RPC_APP_MAGIC
    uint16_t api_major;
    uint16_t api_minor;
    char     name[24];
    char     version[12];    // the package's own version, e.g. "1.0.0"
    uint32_t flags;          // RPC_APP_F_*; other bits reserved, and zero
} RpcAppHeader;

// Load only while one of its commands runs (firmware from v2.0.687; older
// firmware ignores the bit and keeps the package loaded as before). It is loaded
// once at boot to learn its commands, then unloaded, and loaded again each time
// one of them is typed; it goes again the moment the command returns.
//
// Firmware after v2.0.822-beta treats EVERY package this way unless it sets
// RPC_APP_F_RESIDENT; one with neither bit stays loaded for 20 seconds after
// a use, then goes. A task the package started (fw_task_spawn) keeps it loaded
// until the task ends, so a server that runs in the background may set this bit.
// What does not survive an unload is state in globals between two commands with
// no task running: keep that in the registry or a file, or set RESIDENT.
#define RPC_APP_F_ON_DEMAND 0x1u
// Stay loaded from boot until it is removed or unloaded by hand (firmware after
// v2.0.822-beta; older firmware ignores the bit). For a package whose commands
// share state in memory with nothing running. Costs its RAM for the whole
// uptime, so only when that is really needed.
#define RPC_APP_F_RESIDENT  0x2u
// The package never calls fw_malloc (firmware after v2.0.884; older firmware
// ignores the bit). On an RP2350 every package command, and every task a package
// starts, gets a sandbox heap of its own, 12 KB by default, for as long as it runs;
// with this bit it gets a token one instead and fw_malloc returns null. For a
// package that keeps its state in static data and runs a task for hours (the
// tailnet node), that is 12 KB given back for as long as the task lives.
#define RPC_APP_F_NO_HEAP   0x4u

// A driver (API 1.36): the package puts a kind of device at the OS's service (a
// display, a sensor), and `driver` lists it under its class, which is the four
// bits RPC_APP_DRIVER_CLASS sets. It registers a command with its own name that
// takes `start [key=value ...]` and `stop`, which is how `driver use` and the boot
// start it (PACKAGES.md, "Drivers"). Older firmware ignores both.
//
// Bit 24, beside the class: 0x4 is RPC_APP_F_NO_HEAP (the tailnet-slim work, in a
// tailnet package already built), and the low bits are where the next plain flags
// go. The flag bits in use: 0-2 flags, 8-15 RPC_APP_HEAP_KB, 16-19 the processor a
// package was built for (the multiarch work, API 1.34), 20-23 the driver's class,
// 24 this. drvcfg_test checks that none of them overlap.
#define RPC_APP_F_DRIVER    0x1000000u
#define RPC_APP_DRIVER_CLASS(c)  ((((uint32_t)(c)) & 0xfu) << 20)
#define RPC_APP_DRIVER_CLASS_OF(flags)  (((flags) >> 20) & 0xfu)
#define RPC_DRIVER_DISPLAY  1      // fw_display_*: the display hub
#define RPC_DRIVER_SENSOR   2      // reserved: readings (temperature, motion...)
#define RPC_DRIVER_INPUT    3      // reserved: keys, encoders, touch
#define RPC_DRIVER_RADIO    4      // reserved: sub-GHz, LoRa, NFC
#define RPC_DRIVER_STORAGE  5      // reserved: cards and other block devices

#define RPC_APP_MAGIC 0x52504341u   // 'RPCA'

// --- the processor a package was built for (API 1.34) -----------------------
//
// Bits 16-19 of the flags. Nobody writes them: the macros below set them from
// the compiler that builds the package, so a build for each target carries its
// own and cannot claim another.
//
//   0  armv6m   Cortex-M0+ (RP2040). Runs on every Pico, since ARMv8-M is a
//               superset; every package built before 1.34 is this.
//   1  armv8m   Cortex-M33 (RP2350): Thumb-2, hardware divide, the DSP
//               instructions and the single-precision FPU (softfp, so every
//               call still passes floats in core registers, as the firmware
//               does). Refused by an RP2040.
//
// Anything else is refused everywhere, as is any other ARM architecture at
// compile time: the firmware has never been checked against it.
#define RPC_APP_TARGET_SHIFT  16
#define RPC_APP_TARGET_MASK   (0xfu << RPC_APP_TARGET_SHIFT)
#define RPC_APP_TARGET_ARMV6M 0u
#define RPC_APP_TARGET_ARMV8M 1u
#if defined(__ARM_ARCH_8M_MAIN__)
  #define RPC_APP_TARGET_BITS (RPC_APP_TARGET_ARMV8M << RPC_APP_TARGET_SHIFT)
#elif defined(__ARM_ARCH_6M__) || !defined(__arm__)
  // armv6m, and anything that is not ARM at all: the host tests compile
  // packages for the computer they run on.
  #define RPC_APP_TARGET_BITS (RPC_APP_TARGET_ARMV6M << RPC_APP_TARGET_SHIFT)
#else
  #error "RPCortex packages are built for armv6m (cortex-m0plus) or armv8m (cortex-m33)"
#endif

// RPC_APP(name) defaults the version to "1.0"; RPC_APP_VER names it explicitly.
// The version travels IN the app, the way v1's pkg.ver lived in package.cfg, so
// the package manager reads it from the header rather than being told separately.
#define RPC_APP_VER(appname, ver)                                             \
    __attribute__((section(".rpc_app_header"), used))                         \
    const RpcAppHeader rpc_app_header = {                                     \
        RPC_APP_MAGIC, RPC_API_MAJOR, RPC_API_MINOR, appname, ver,             \
        RPC_APP_TARGET_BITS                                                   \
    }
#define RPC_APP(appname) RPC_APP_VER(appname, "1.0")
#define RPC_APP_VER_FLAGS(appname, ver, fl)                                   \
    __attribute__((section(".rpc_app_header"), used))                         \
    const RpcAppHeader rpc_app_header = {                                     \
        RPC_APP_MAGIC, RPC_API_MAJOR, RPC_API_MINOR, appname, ver,             \
        ((fl) & ~RPC_APP_TARGET_MASK) | RPC_APP_TARGET_BITS                   \
    }

// --- the TUI (API 1.4) ------------------------------------------------------
//
// A package draws a full screen the same way the built-in apps do. Everything
// renders into a grid the firmware owns and only the DIFFERENCE reaches the
// terminal, so a package that repaints on every keystroke still costs one row
// of escape sequences rather than two kilobytes.
//
// Mouse events arrive through the same poll as keys, already decoded, with
// coordinates counted from zero.

// kind 3 (API 1.31): the terminal changed size, x columns by y rows. The screen has
// already followed (fw_tui_size says so) and been cleared; draw it again. Only a
// remote terminal (SSH) reports it; on a serial one Ctrl+L and fw_tui_refresh ask.
#define FW_EV_RESIZE 3
typedef struct {
    unsigned char kind;    // 0 none, 1 key, 2 mouse, 3 resize (FW_EV_RESIZE)
    int           key;     // a character, or one of FW_KEY_*
    unsigned char mouse;   // 0 down, 1 up, 2 drag, 3 wheel up, 4 wheel down
    unsigned short x, y;   // zero-based cell coordinates
    unsigned char ctrl, shift, alt;
} FwTuiEvent;

// These numbers are NOT free to choose. fw_tui_poll copies the terminal layer's
// key value straight through — no translation — so each of these has to equal
// the matching entry in the firmware's own TuiKey enum (core/tuikey.h), and
// api.cpp asserts that at compile time. The gap between DELETE and ESC is the
// function keys and Ctrl+arrows the terminal also sends; the ABI does not name
// them because no package has wanted them, but the run they belong to is what
// puts Escape at 282 rather than next to Page Down.
#define FW_KEY_UP     256
#define FW_KEY_DOWN   257
#define FW_KEY_LEFT   258
#define FW_KEY_RIGHT  259
#define FW_KEY_HOME   260
#define FW_KEY_END    261
#define FW_KEY_PGUP   262
#define FW_KEY_PGDN   263
#define FW_KEY_INSERT 264
#define FW_KEY_DELETE 265
#define FW_KEY_ESC    282
// The function keys (API 1.29 names them; the values were always these).
#define FW_KEY_F1     266
#define FW_KEY_F2     267
#define FW_KEY_F3     268
#define FW_KEY_F4     269
#define FW_KEY_F5     270
#define FW_KEY_F6     271
#define FW_KEY_F7     272
#define FW_KEY_F8     273
#define FW_KEY_F9     274
#define FW_KEY_F10    275
#define FW_KEY_F11    276
#define FW_KEY_F12    277

// Enter and leave full-screen mode. ALWAYS pair them: a terminal left with
// mouse reporting on sends escape sequences to the shell for every click
// afterwards, which looks like the device typing by itself.
void fw_tui_begin(void);
void fw_tui_end(void);

// 0x0 when the screen could not start (fw_tui_begin was refused: memory, or another
// terminal has a full-screen app open; the reason is already printed). Check it right
// after fw_tui_begin, call fw_tui_end and return: there is no screen to read keys from.
void fw_tui_size(int *w, int *h);
void fw_tui_clear(void);
void fw_tui_text(int x, int y, const char *s, unsigned char attr, unsigned char fg);
void fw_tui_box(int x, int y, int w, int h, const char *title,
                unsigned char attr, unsigned char fg);
void fw_tui_fill(int x, int y, int w, int h, char ch,
                 unsigned char attr, unsigned char fg);
// Send what changed since the last call.
void fw_tui_present(void);
// One event, or 0 when nothing is waiting. Non-blocking, so the caller owns its
// own frame rate and stays responsive.
int  fw_tui_poll(FwTuiEvent *out);
// Re-ask the terminal its size and force a full repaint. Returns 1 when the
// size changed, so an app can re-lay-out. A serial line carries no resize
// notification, so this is what Ctrl+L should call.
int  fw_tui_refresh(void);

#define FW_ATTR_NORMAL  0
#define FW_ATTR_BOLD    1
#define FW_ATTR_REVERSE 2
#define FW_ATTR_DIM     4
#define FW_ATTR_UNDER   8

// --- exported services (API 1.1) -------------------------------------------
// Every entry is a permanent compatibility commitment. Adding one is a MINOR
// bump; changing or removing one is a MAJOR bump.
int      fw_printf(const char *fmt, ...);
uint32_t fw_millis(void);
void    *fw_malloc(size_t n);
void     fw_free(void *p);
void     fw_log(int level, const char *msg);            // 0 info 1 warn 2 error

// Register a shell command. The OS tags it with the calling app as owner and
// removes it automatically when the app unloads, so a package cannot leave a
// dangling command behind. Returns non-zero on success. This is the seam that
// makes an app a package.
typedef int (*RpcCommandFn)(int argc, char **argv);
int      rpc_register_command(const char *name, const char *help, RpcCommandFn fn);

// --- exported services (API 1.3) -------------------------------------------
//
// Tasks. A package's task is scheduled like any other and uses the second core
// when the board has one — a package never has to know how many there are.
typedef int (*TaskFn)(void *arg);
int      fw_task_spawn(const char *name, TaskFn fn, void *arg, uint32_t stack);
void     fw_task_yield(void);
void     fw_task_sleep_ms(uint32_t ms);
int      fw_task_self(void);
// Non-zero once this task has been asked to stop. Any loop that runs for a
// while must check it, or it cannot be killed.
int      fw_task_should_stop(void);
int      fw_task_kill(int pid);
uint32_t fw_cores(void);
// Which core this task is on RIGHT NOW. Not stable: a task with no affinity
// moves between cores, which is the whole reason a package might want to ask.
uint32_t fw_core_id(void);

// Files. Paths are absolute.
int      fw_file_write(const char *path, const void *data, uint32_t len);
uint32_t fw_file_read(const char *path, void *buf, uint32_t cap);
int      fw_file_remove(const char *path);
int      fw_file_exists(const char *path);

// Make a directory (API 1.19). littlefs does not create parents, so a package
// that keeps its files under a directory of its own has to make each level —
// and until this existed it could not make any of them.
int      fw_mkdir(const char *path);

// --- streamed file operations (API 1.23) ------------------------------------
//
// Three things the firmware already did for the shell, with no door for a
// package. Each STREAMS — the file never lands in RAM whole — so none of them
// carries the size ceiling that whole-file read-then-write did: a package
// copying a file used to read it into one buffer and write it back out, which
// capped it at a single allocation and refused anything larger by name.
//
// All three return 1 on success, 0 on failure, matching fw_file_write and
// fw_mkdir. (fw_file_read's byte count is the read-side exception, not the rule.)

// Append `len` bytes to a file, creating it if it is not there. The write-side
// mirror of fw_file_read_at: fw_file_write only ever TRUNCATES, so before this
// there was no way to grow a file without holding the whole of it in memory to
// rewrite. This is the same call the shell's `>>` redirect uses, and it refuses
// up front when the filesystem has no room rather than writing a partial tail.
int      fw_file_append(const char *path, const void *data, uint32_t len);

// Copy a file, streamed a few hundred bytes at a time. An empty source copies
// as an empty file. UNLIKE append, this does NOT check for room up front — it
// discovers a full filesystem only when a write fails partway, which means a
// failed copy can leave a TRUNCATED destination behind. A caller that cannot
// tolerate half a file (a backup, say) must remove the destination when this
// returns 0.
int      fw_file_copy(const char *from, const char *to);

// Rename or move a file or directory. The direct door that lets a package
// rename WITHOUT building a shell command line out of a filename — a name
// carrying a quote or a semicolon is just a name here, never something the
// shell could mistake for a command. Absolute paths, like everything else.
int      fw_file_rename(const char *from, const char *to);

// --- asking a question (API 1.24) -------------------------------------------

// Read one line of console input into buf (up to cap-1 bytes, NUL-terminated)
// and return its length; -1 on Ctrl+C, on a stop request, or when another
// reader already holds the console. Blocks until Enter, yielding while it
// waits, and stays interruptible throughout.
//
// Until this existed a package could only ask something by taking over the
// whole screen with fw_tui_begin, which is why backup's confirmation is a -y
// flag rather than a question. The console is a single stream that intr_check
// also polls for Ctrl+C, so this claims it for the duration and hands it back —
// a second reader helping itself to those bytes is what quietly corrupted large
// transfers before. The claim cannot outlive its owner: it is released when the
// task ends, and it carries a deadline for the case where the task survives but
// the call does not.
int      fw_line_read(char *buf, int cap);

// --- the registry (API 1.19) ------------------------------------------------
//
// A package's settings, in the same store the OS keeps its own in — so `reg`
// lists them, a factory reset clears them, and they survive an update the same
// way everything else does. Keys are dot-notation and by convention a package
// owns one prefix ("Apps.NovaD1_Home"). A value is at most 96 characters.
//
// fw_reg_get copies into the caller's buffer rather than returning a pointer:
// the string lives in firmware memory a sandboxed package cannot read, so a
// pointer would be a valid-looking address that faults on use.
//
// A write is NOT saved to flash. Changing six settings in a row should cost one
// flash write, not six, so fw_reg_save is a separate and explicit call.
int      fw_reg_get(const char *key, char *out, uint32_t cap);   // 1 if found
int      fw_reg_set(const char *key, const char *value);
int32_t  fw_reg_get_int(const char *key, int32_t def);
int      fw_reg_has(const char *key);
void     fw_reg_save(void);

// Which board this is: "pico2_w", "pico_w", "pico2", "pico" (API 1.19). A
// package is one binary for every board, so anything that differs between them
// — which GPIO the radio has taken, how many pins exist, whether there is a
// radio at all — has to be asked for at run time rather than compiled in.
int      fw_board(char *out, unsigned cap);

// The longest command line fw_shell_run will take. Matches the shell's own.
#define RPC_SHELL_LINE_MAX 256

// Run a shell command line and, optionally, capture what it printed.
//
// The whole shell: pipes, `&&`, `||`, `;` and redirection all work, because
// this is the same runner that handles a line typed at the prompt. Pass a null
// `out` to run something for its effect and ignore the output.
//
// It runs with the SESSION's privileges, exactly as if the logged-in user had
// typed it — not with the package's. A package cannot use this to gain rights
// the person at the keyboard does not have.
//
// Returns the command's exit status, or -1 if the line was refused (too long,
// or a pointer that is not the package's).
//
// IT CANNOT RUN ANOTHER PACKAGE'S COMMAND. The shell will refuse that, by name,
// and the refusal is not a limitation of this call — a package call records one
// way back out per task and a second one on the same task would overwrite it.
// fw_shell_run_detached is the answer; see below.
int      fw_shell_run(const char *line, char *out, uint32_t cap);

// --- running a command on a task of its own (API 1.22) ----------------------
//
// The same shell, on a task that is not this one, coming back immediately with a
// handle to ask about later.
//
// TWO SEPARATE REASONS TO WANT IT, and the second is the one it was built for.
//
// The obvious one is time. fw_shell_run is synchronous, and a real command takes
// tens of milliseconds at best and several seconds at worst — a network join, a
// flash write. Called from a screen's event handler it blocks the redraw with
// the previous frame still on the panel, so the device looks dead for exactly as
// long as the work takes.
//
// The one that matters is that A PACKAGE COMMAND CANNOT BE RUN ANY OTHER WAY.
// Entering package code records, on the running task, the single way back out of
// it; entering again on that same task overwrites the record and the outer call
// returns into nothing. So the shell refuses a package command dispatched from
// inside a package, and it refuses it on every task the package has — including
// one from fw_task_spawn, which deliberately puts the new task in the same
// sandbox. Everything the firmware itself provides was reachable; everything
// that happens to be shipped as a package — calc, gpio, i2cscan, dht, ws2812,
// probe — was not, and only because of how it is packaged.
//
// This task is different in the one way that matters: it starts in FIRMWARE
// code, not the package's, with no package state on it at all. A package the
// shell then dispatches into gets a fresh entry at depth zero, which is the
// invariant honoured rather than dodged — the same reason two packages can
// already run at once on two tasks.
//
// The line is copied before the call returns, so the caller's buffer is free
// immediately. `out` is NOT: it must stay valid until fw_shell_done collects the
// run, and it is written at that moment, on the calling task, rather than by the
// detached one. That is deliberate — nothing the detached task does ever touches
// package memory, so a package that is unloaded while its command is still
// running cannot be written into.
//
// Returns a handle >= 0, or -1 when the line is too long, a pointer is not the
// package's, both slots are busy with runs that have not finished, or `out` was
// asked for while another detached run is still capturing. There is ONE output
// capture in this OS, so only one detached run can be collecting output at a
// time; the second is refused up front rather than handed a silently empty
// buffer. Pass a null `out` for a command run purely for its effect, and any
// number of those can be refused only by the slot count.
//
// While a detached run is capturing, a redirect or a pipe typed at the prompt
// gets nothing — same single capture. Keep detached runs short.
int      fw_shell_run_detached(const char *line, char *out, uint32_t cap);

// Has it finished?
//
//   1   yes. `status` holds what the command returned, `out` now holds what it
//       printed, and the handle is released — asking again returns -1.
//   0   still going.
//  -1   not a handle this package has: never was, already collected, or the run
//       was reclaimed to make room.
//
// `status` may be null.
//
// POLL FROM A TASK THAT CAN SEE THE `out` BUFFER. A buffer in the package's own
// data — a static — is visible from every task it has, and is what a screen
// should use. One on a task's stack, or from fw_malloc, belongs to THAT task:
// each of a package's tasks gets its own stack and its own heap, so a buffer
// from one is not writable from another, and polling from the wrong task
// collects the run and quietly writes nothing. The status is still correct.
int      fw_shell_done(int handle, int *status);

// How busy the machine is, 0-100, sampled since anything last asked. Per CORE,
// so two cores each fully busy reads 100 rather than 200. Call it periodically
// and each answer covers the interval since the last — a status bar asking once
// a second gets a second's worth.
uint32_t fw_cpu_percent(void);

// Signal strength of the network this device is CONNECTED to, in dBm, or 0 when
// there is no reading. Negative: -50 is excellent, -70 fair, -85 poor.
int      fw_net_rssi(void);

// Read from an OFFSET, so a file bigger than anything a package can hold is
// still readable a piece at a time. Returns how many bytes were read: short at
// the end, zero past it. Added at 1.16 because fw_file_read alone capped httpd
// downloads at one buffer.
uint32_t fw_file_read_at(const char *path, uint32_t offset, void *buf, uint32_t cap);

// How big a file is, or 0 if it is absent or a directory. Enough to send a
// Content-Length before the body rather than leaving the far end to guess.
uint32_t fw_file_size(const char *path);

// Memory. fw_heap_largest is the biggest single allocation available right now —
// free bytes do not predict whether the next allocation succeeds, this does.
// --- hardware ---------------------------------------------------------------
//
// Added at 1.6, because the first three packages that needed it (gpio, i2cscan,
// dht) found there was nothing here at all — and neither is there a way to
// build the Phylax D1 suite without it.
//
// Deliberately thin. These are the SDK's own operations with the pin validated
// and the board's limits applied, not a device framework: a package that wants
// to drive a pin should not have to learn an abstraction first, and anything
// richer would have to be guessed at before there are packages to guess from.
//
// Every call validates its pin against what the board actually has. An out of
// range pin is refused rather than poked, because on RP2 a bad pin number is
// not an error, it is a different peripheral.

#define FW_PIN_IN     0
#define FW_PIN_OUT    1

#define FW_PULL_NONE  0
#define FW_PULL_UP    1
#define FW_PULL_DOWN  2

// How many GPIOs this board exposes. Packages that scan a range should ask
// rather than assume 30 — the count differs across RP2040, RP2350 and the
// wireless variants, where some pins belong to the radio.
unsigned fw_gpio_count(void);

// True when the pin is safe for a package to use. False for pins that are out
// of range, or that the board wires to something the OS owns.
int      fw_gpio_usable(unsigned pin);

int      fw_gpio_init(unsigned pin, int dir);          // FW_PIN_IN / FW_PIN_OUT
int      fw_gpio_pull(unsigned pin, int mode);         // FW_PULL_*
int      fw_gpio_put(unsigned pin, int value);
int      fw_gpio_get(unsigned pin);                    // 0/1, or -1 if refused

// Edges, counted in the firmware so a slow poll cannot miss one (API 1.19).
//
// For buttons and encoders on a screen loop that sleeps between frames. The
// interrupt stays on this side — nothing runs in package code at interrupt time
// — and what crosses is a count of edges since the last time this pin was
// asked. Up to 8 pins at once.
//
// fw_gpio_watch(pin, 0) stops watching and gives the slot back.
// fw_gpio_events returns the count and zeroes it, or -1 if the pin is not being
// watched — which is a different answer from 0, meaning "nothing has happened".
// `level` is optional and reports the pin's state right now, so a press and a
// release can be told apart in one call.
#define FW_EDGE_FALL  1
#define FW_EDGE_RISE  2
#define FW_EDGE_BOTH  3

int      fw_gpio_watch(unsigned pin, int edges);       // FW_EDGE_*, 0 to stop
int      fw_gpio_events(unsigned pin, int *level);     // count since last asked

// ADC. Channels 0-3 are GPIO 26-29; the board's temperature sensor is on the
// channel fw_adc_temp_channel() reports, which is not the same number on every
// part. Returns the raw 12-bit reading, or -1.
int      fw_adc_init(unsigned channel);
int      fw_adc_read(unsigned channel);
unsigned fw_adc_temp_channel(void);

// I2C. `bus` is 0 or 1. Returns the number of bytes moved, or negative on
// error — which is what makes a bus scan possible: a write of zero bytes to an
// address either acknowledges or does not. A transfer gives up after about
// 20 ms (plus 1 ms a byte) rather than hanging on a bus with no pull-ups.
// fw_i2c_init returns -2 when the pins cannot be that bus: GPIO n is
// I2C((n / 2) % 2), SDA on an even pin and SCL on the odd one after it.
int      fw_i2c_init(unsigned bus, unsigned sda, unsigned scl, unsigned baud);
int      fw_i2c_write(unsigned bus, unsigned addr, const void *data, unsigned len, int nostop);
int      fw_i2c_read(unsigned bus, unsigned addr, void *buf, unsigned len, int nostop);
int      fw_i2c_deinit(unsigned bus);

// Microsecond timing. fw_task_sleep_ms yields, which is right for anything
// waiting on the world and wrong for a protocol that is timed in microseconds —
// a DHT's whole conversation is over in 5 ms and a yield in the middle of it
// loses the reading.
// The system clock, in Hz. Anything that derives a rate from it has to ask:
// the default differs between the two chips and the clock is adjustable at
// runtime, so a divider worked out against an assumed frequency is right on
// exactly one board.
uint32_t fw_clock_hz(void);

uint32_t fw_micros(void);
void     fw_busy_wait_us(uint32_t us);

// --- power ------------------------------------------------------------------
//
// Added at 1.12, and unlike everything else here it STOPS THE MACHINE. Every
// task stops, the USB console drops and comes back as a new connection, and the
// system clock does not advance while the device is out — so a task deadline
// set before a sleep does not mean what it did.
//
// Refused rather than obeyed when the request makes no sense: a sleep with
// neither a duration nor a wake pin would never end, which is not a sleep.
//
// `wake_pin` of -1 means "time only". `ms` of 0 with a pin means "until the pin
// changes, however long that takes".
int fw_power_sleep(unsigned ms, int wake_pin, int wake_high);

// Deeper: more clocks stopped, more saved, longer to come back. Same rules.
int fw_power_dormant(unsigned ms, int wake_pin, int wake_high);

// The shortest sleep this board will honour, in milliseconds. Differs by chip —
// two seconds on RP2040, ten milliseconds on RP2350 — so a package that sleeps
// on a schedule has to ask rather than pick a number.
unsigned fw_power_min_sleep_ms(void);

// What is powering this board, as far as it can tell.
//
// A PACKAGE CANNOT WORK THIS OUT FOR ITSELF on a wireless board, which is why
// this exists. VBUS sense on a Pico W and a Pico 2 W is not an RP2 pin at all —
// it is GPIO 2 on the CYW43 module — and GPIO 24, where it lives on the
// non-wireless boards, is one of the four the firmware reserves for the radio
// and refuses to hand out. A package reaching for it gets a refusal, and a
// package guessing from an unwired ADC gets a confident wrong answer.
//
// FW_POWER_UNKNOWN is a real answer and the common one. It means the question
// could not be asked — the radio is down, or this board has no way to tell —
// and anything showing a power state must render that as "no reading" rather
// than as "on battery". A board whose battery sense is not wired reporting
// empty is exactly the confident wrong answer this is here to avoid.
//
// It NEVER brings the radio up to find out. Powering a radio to draw a battery
// icon would cost more than the icon is worth and would make a passive readout
// change the state of the device.
#define FW_POWER_UNKNOWN 0
#define FW_POWER_USB     1     // external power is present
#define FW_POWER_BATTERY 2     // running from the cell
int fw_power_source(void);

// --- drawing ----------------------------------------------------------------
//
// A 1-bit framebuffer, for the panels a device like this actually carries. The
// TUI layer above is text on a terminal; this is pixels in a buffer, and the
// two do not overlap.
//
// MONO_VLSB — one byte is eight VERTICAL pixels, page-major — which is what the
// SH1106, SSD1306 and SSD1309 all want, so a finished buffer goes to the panel
// as one I2C or SPI write with no repacking.
//
// The package owns the memory. fw_fb_bytes says how much a given size needs;
// where it comes from is the package's business, and that keeps allocation
// lifetime out of the ABI entirely.
struct FwFrameBuf {
    unsigned char *buf;
    int            w;
    int            h;
};

int  fw_fb_bytes(int w, int h);
void fw_fb_fill(struct FwFrameBuf *f, int colour);
void fw_fb_pixel(struct FwFrameBuf *f, int x, int y, int colour);
int  fw_fb_get(const struct FwFrameBuf *f, int x, int y);
void fw_fb_hline(struct FwFrameBuf *f, int x, int y, int len, int colour);
void fw_fb_vline(struct FwFrameBuf *f, int x, int y, int len, int colour);
void fw_fb_line(struct FwFrameBuf *f, int x0, int y0, int x1, int y1, int colour);
void fw_fb_rect(struct FwFrameBuf *f, int x, int y, int w, int h, int colour, int filled);
void fw_fb_text(struct FwFrameBuf *f, const char *s, int x, int y, int colour);
int  fw_fb_text_width(const char *s);
// `transparent` names a colour to skip, or -1 to copy every pixel — the
// difference between stamping an icon over a background and punching a hole.
void fw_fb_blit(struct FwFrameBuf *dst, const struct FwFrameBuf *src,
                int x, int y, int transparent);
void fw_fb_scroll(struct FwFrameBuf *f, int dx, int dy);

// --- the display (API 1.36) -----------------------------------------------------
//
// One display for every program, whatever the panel (PACKAGES.md, "The display"). A
// program draws with fw_fb_* and shows the frame; a driver package has attached to the
// firmware and puts it on its panel. The structs carry their own size (set `size`
// before the call), so later versions can add fields without new calls.
#define FW_DISPLAY_MONO_VLSB   1        // the fw_fb_* layout: a byte is 8 pixels down, page-major
#define FW_DISPLAY_EV_FRAME    1
#define FW_DISPLAY_EV_CONTROL  2
#define FW_DISPLAY_POWER       1        // value 0 off, 1 on
#define FW_DISPLAY_CONTRAST    2        // value 0-255
#define FW_DISPLAY_INVERT      3        // value 0 or 1

typedef struct FwDisplayInfo {
    unsigned size;                      // sizeof(FwDisplayInfo)
    int      width;
    int      height;
    int      format;                    // FW_DISPLAY_MONO_VLSB
    char     name[24];                  // the driver and panel, "oled ssd1309"
} FwDisplayInfo;

typedef struct FwDisplayEvent {
    unsigned size;                      // sizeof(FwDisplayEvent)
    int      kind;                      // FW_DISPLAY_EV_FRAME or FW_DISPLAY_EV_CONTROL
    int      what;                      // for a control: FW_DISPLAY_POWER, _CONTRAST, _INVERT
    int      value;
} FwDisplayEvent;

// Programs. info: 1 and filled, 0 no display. show copies the frame: 1 shown, 0 no
// display, -1 wrong size, -2 another program has it (until it releases or ends).
int  fw_display_info(FwDisplayInfo *info);
int  fw_display_show(const struct FwFrameBuf *f);
void fw_display_release(void);
int  fw_display_control(int what, int value);
// Drivers: a task that attaches, then loops on wait. attach: 1, 0 one is attached,
// -1 a size or format this firmware does not take (v2.0: up to 128x64 mono), -2 this
// image has no display support at all (built without the `drivers` feature). wait: 1
// an event (a frame copied into `into`), 0 timed out, -1 not the driver or stopping.
int  fw_display_attach(const FwDisplayInfo *info);
int  fw_display_wait(struct FwFrameBuf *into, FwDisplayEvent *ev, unsigned timeout_ms);
void fw_display_detach(void);

// --- PWM --------------------------------------------------------------------
//
// Backlights, buzzers, servos, motor speed. Duty is per MILLE rather than a
// float or a raw count: 0-1000 covers every real use to a tenth of a percent,
// reads the same on both chips, and keeps floating point out of the ABI where
// the calling convention differs between them.
//
// The pin decides the slice, so two pins on the same slice share a frequency —
// that is the hardware, not a limitation of this. fw_pwm_init reports the
// frequency actually achieved, which will differ from the one asked for
// because the divider is not infinitely fine.
int fw_pwm_init(unsigned pin, unsigned freq_hz);     // returns the real frequency
int fw_pwm_duty(unsigned pin, unsigned permille);    // 0-1000
int fw_pwm_stop(unsigned pin);

// --- UART -------------------------------------------------------------------
//
// Both are free: this OS puts its console on USB, so neither UART is spoken for.
// That is what makes the ESP32-C5 link possible without giving up a serial
// terminal.
//
// The read is the interesting one. It waits up to `timeout_ms` for as much as
// was asked for and returns what it got, so a caller can ask for a fixed-length
// frame without hanging if the other end stops talking mid-frame.
int fw_uart_init(unsigned bus, unsigned tx, unsigned rx, unsigned baud);
int fw_uart_write(unsigned bus, const void *data, unsigned len);
int fw_uart_read(unsigned bus, void *buf, unsigned len, unsigned timeout_ms);
int fw_uart_available(unsigned bus);                 // bytes waiting, or -1
int fw_uart_deinit(unsigned bus);

// --- system -----------------------------------------------------------------
//
// Added at 1.10. Every one of these was already in the OS and simply had no
// door: the Phylax D1 audit found urandom, hashlib, unique_id, reset and the
// clock all used and none of them reachable.

// Hardware random. Not a PRNG — this is the ring-oscillator entropy source the
// chip provides, so it is fit for a key or a nonce as well as for a game.
unsigned long fw_random(void);
void          fw_random_bytes(void *buf, unsigned len);

// This board's unique identity, as lowercase hex. Sixteen characters plus a
// terminator. Stable across reboots and reflashes — it comes from the flash
// part, not from anything the OS stores.
int fw_unique_id(char *out, unsigned cap);

// SHA-256 of one buffer. `out` takes 32 bytes.
void fw_sha256(const void *data, unsigned len, unsigned char *out);

// Restart the device. Does not return.
void fw_reboot(void);

// The wall clock. Zero-filled and 0 returned when it has never been set, which
// is the normal state on a device that has not seen a time server — so a
// package must check rather than assume the year is sensible.
struct FwTime {
    int year;      // 2026, not 126
    int month;     // 1-12
    int day;       // 1-31
    int hour;      // 0-23
    int minute;
    int second;
    int weekday;   // 0 = Sunday
};
int fw_time_get(struct FwTime *out);

// Set the wall clock (API 1.25). The fields are UTC, because that is what the clock holds: the
// time zone is an offset applied when it is shown, never when it is stored. Returns 1 when the
// clock was set, 0 when the fields are not a real date and time (the year must be 2000 to 2099)
// or the clock refused. Setting it does what the shell's `date set` does: it marks the clock as
// trustworthy, which is what turns file timestamps on, and remembers it for a cold boot.
//
// For a package that KNOWS the time better than the device does: a GPS receiver, an RTC chip, a
// time server of its own. weekday is ignored.
int fw_time_set(const struct FwTime *in);

// --- network ----------------------------------------------------------------
//
// Added at 1.9, and it was the largest gap by a wide margin. Measured against
// the v1 Phylax D1 sources, `network` appears 78 times — more than every hardware
// call in it put together — and the ABI had nothing at all.
//
// None of this is new capability. The OS already joins networks, resolves
// names, verifies TLS and streams downloads to flash; these are the doors into
// what is already there. A package cannot open a raw socket, and deliberately:
// every call here goes through the same one-owner lock and core pinning the
// shell uses, so a package doing network work cannot break the driver in the
// ways this OS has already been broken once.

#define FW_NET_SSID_MAX  33
#define FW_NET_ADDR_MAX  16

struct FwNetAp {
    char ssid[FW_NET_SSID_MAX];
    int  rssi;
    int  channel;
    int  secured;            // non-zero when it wants a password
};

// Is there a working connection right now? Reads a cached value, so it costs
// nothing and can be asked from anywhere at any time.
int fw_net_connected(void);

// The current network's name and address. Both return the length written, or 0.
int fw_net_ssid(char *out, unsigned cap);
int fw_net_ip(char *out, unsigned cap);

// Scan for access points, strongest first. Returns how many were written, or
// negative if the radio could not be used. Takes seconds.
int fw_net_scan(FwNetAp *out, unsigned max);

// A scan that keeps every radio, which fw_net_scan does not: that one merges
// beacons by NAME, drops networks with no name, and has no address to tell two
// radios of one network apart. This one is one row per BSSID, hidden networks
// included, with the radio's own address and the security the beacon declared.
//
// `sec` is the beacon's three-bit summary, not a join constant: 0x01 WEP, 0x02
// WPA, 0x04 WPA2, zero for open. `hidden` is set when the name was not heard;
// `ssid` is then empty. A network that answers a probe later in the same scan
// is reported under its name.
struct FwNetAp2 {
    uint8_t  bssid[6];
    int16_t  rssi;
    uint16_t channel;
    uint8_t  sec;
    uint8_t  hidden;
    char     ssid[FW_NET_SSID_MAX];
};

// Strongest first. Returns how many were written (at most `max`, and at most 64
// however large `max` is), or negative if the radio could not be used. Takes
// seconds, and uses the same one-owner lock as fw_net_scan.
int fw_net_scan2(FwNetAp2 *out, unsigned max);

// --- a contact reader: PN532 over I2C (API 1.27) -----------------------------------------
//
// Two calls, and nothing more than the chip's own two verbs: find a card, and talk to the one
// found. What to SAY to a card is the package's business - a Mifare Classic wants an
// authentication then a read, an NTAG wants a raw READ - so the firmware does the part that
// needs a bus and a handshake and leaves the protocol to the caller. That is also what lets the
// protocol be tested on a host against a model of the card.
//
// STATELESS. Each call takes the I2C block to the 400 kHz the chip is specified for, does its
// work under the bus lock, and puts the block back exactly as it found it; nothing stays open
// between calls, so a package that stops or is stopped leaves nothing behind. The pins come with
// every call because the firmware has no business knowing where a reader was wired.
//
// A card stays selected between calls only as long as nothing else talks to the chip, so do not
// run the `nfc` command at the same moment.

struct FwNfcTag {
    uint8_t uid[10];
    uint8_t uid_len;         // 4, 7 or 10
    uint8_t atqa[2];         // SENS_RES in the order the chip sends it
    uint8_t sak;
};

#define FW_NFC_NOCHIP   (-1) // nothing answered at the reader's address, or it stopped answering
#define FW_NFC_BADPINS  (-2) // not a pin pair an I2C block can use
#define FW_NFC_STOPPED  (-3) // the user interrupted it
// A reply that carried the chip's or card's own error: -(256 + code). 0x14 is a Mifare
// authentication error, 0x01 a timeout (a card that did not answer, or answered with a NAK).
#define FW_NFC_STATUS(code)   (-(256 + (int)(code)))
#define FW_NFC_IS_STATUS(ret) ((ret) <= -256)
#define FW_NFC_CODE(ret)      (-(ret) - 256)

// FW_NFC_RESET_FIELD: switch the reader's RF field off and on again before polling. A card that
// has halted itself (a Mifare Classic does, after a failed authentication) only answers a poll
// once it has lost power, and this is how it does.
#define FW_NFC_RESET_FIELD 1u

// Poll for an ISO14443-A card for up to `timeout_ms` (clamped to 50..30000) and select it.
// 1: one is selected and `out` is filled. 0: none arrived. Negative: FW_NFC_*.
int fw_nfc_select(unsigned sda, unsigned scl, FwNfcTag *out, unsigned timeout_ms, unsigned flags);

// InDataExchange to the selected card: send `tx` (at most 24 bytes) and take what comes back
// into `rx`. The chip adds and checks the card-side CRC, and for a Mifare Classic does the
// Crypto1 itself, so an authentication is just the command bytes: 60|61, block, six key bytes,
// four UID bytes. Returns the byte count (an answer longer than `rx_cap` is cut to it), or a
// negative FW_NFC_* value.
//
// A failed Mifare authentication leaves the card halted; select it again, with FW_NFC_RESET_FIELD,
// before the next try.
int fw_nfc_exchange(unsigned sda, unsigned scl, const void *tx, unsigned tx_len,
                    void *rx, unsigned rx_cap);

// Resolve a hostname. Returns the length written to `ip_out`, or negative.
int fw_net_resolve(const char *host, char *ip_out, unsigned cap);

// Fetch a URL into a buffer. Returns the number of bytes, or negative on
// error. HTTPS is verified against the built-in roots; an unverifiable
// connection is refused rather than downgraded, exactly as it is for the shell.
int fw_http_get(const char *url, void *buf, unsigned cap);

// Fetch a URL straight to a file, which is how anything larger than RAM is
// handled. Returns bytes written, or negative.
int fw_http_download(const char *url, const char *path);

// Fetch a URL and throw it away, reporting how much arrived and how long it
// took. Returns the byte count, or negative.
//
// For measuring a link rather than retrieving anything: the buffer form is
// bounded by the buffer and the file form needs the whole download to fit in
// flash, which a throughput test does not and should not. `ms` times the
// TRANSFER — the clock starts at the first byte, so name lookup and the TLS
// handshake are not counted against the rate — and is never zero when anything
// arrived, so dividing by it is safe.
int fw_http_measure(const char *url, uint32_t *bytes, uint32_t *ms);

// --- one HTTP request, as a browser makes them (API 1.28) --------------------
//
// fw_http_get and fw_http_download are GET only, keep nothing the server said
// about the answer, and treat anything but 2xx as a failure. A browser needs the
// rest: a method and a body (forms), the page whatever its status (a 404 page is
// a page), where it ended up after redirects (relative links are read against
// that), what kind of thing it is, and a cap that keeps the start of a page too
// big to hold instead of refusing it.
//
// The body goes to `path` (replaced). `size` comes first and is set by the
// caller to sizeof(FwHttpRequest), so fields can be added later without
// breaking a package built against this one.
//
// Through the bridge (a board without Wi-Fi, run from RPC Studio) the computer
// makes the request and follows redirects; final_url is what it reports, or
// the URL asked for when it reports nothing.
typedef struct FwHttpRequest {
    unsigned    size;             // sizeof(FwHttpRequest)
    const char *method;           // null: GET
    const char *url;
    const void *body;             // sent after the headers, or null
    unsigned    body_len;
    const char *content_type;     // of the body; null: application/x-www-form-urlencoded
    const char *user_agent;       // null: the firmware's own
    const char *path;             // where the response body is written
    unsigned    max_bytes;        // keep at most this much (the rest is not fetched); 0: no cap
    // --- the answer
    int         status;           // the HTTP status, after any redirects followed
    unsigned    bytes;            // written to `path`
    int         truncated;        // 1: max_bytes was reached
    char        final_url[256];   // where the answer came from
    char        location[256];    // a redirect that was NOT followed (a POST's 303), else ""
    char        content_type_out[64];
    char        detail[96];       // why, when the return is negative
    // --- API 1.30 (a package built against 1.28 or 1.29 has a shorter struct,
    //     and the firmware reads only as far as its `size`)
    const char *headers;          // extra request headers: "Name: value" lines, each ending
                                  // in \n (or \r\n), or null. Host, Content-Length,
                                  // Transfer-Encoding and Connection are refused; with
                                  // the firmware's own, about 300 bytes in all.
} FwHttpRequest;

// Returns the bytes written to `path` (any status), or negative when no answer
// arrived at all (no network, a refused certificate, a bad URL): `detail` says
// which, in words.
int fw_http_request(FwHttpRequest *r);

// --- directories (API 1.15) -------------------------------------------------
//
// Read BY INDEX rather than through an open/read/close handle, and that is a
// sandbox decision rather than a stylistic one. A handle needs state the
// firmware must clean up when a task dies, and it brings use-after-close and
// double-close with it — every one of which havoc found in the socket API and
// none of which can exist here. A callback would be worse still: calling INTO
// unprivileged package code is the hard direction across this boundary.
//
// The cost is that listing a directory of n entries walks it n times. For the
// sizes involved that is not worth a handle.
//
// The directory must not be changing underneath: an entry added or removed
// between calls shifts the indices after it. For a listing that matters, read
// fw_dir_count first and stop if it changes.

#define FW_NAME_MAX 64

typedef struct {
    char     name[FW_NAME_MAX];
    int      is_dir;
    uint32_t size;              // bytes; meaningless for a directory
} FwDirEntry;

// How many entries the directory has, or negative if it cannot be read.
int fw_dir_count(const char *path);

// One entry. Returns 1 when `out` was filled, 0 when `index` is past the end,
// negative when the directory cannot be read.
int fw_dir_entry(const char *path, unsigned index, FwDirEntry *out);

// --- storage roots (API 1.21) -----------------------------------------------
//
// The mount points a file browser shows at its top level. On-board flash is
// always there; an SD card comes and goes as it is inserted and pulled out, so
// a browser cannot assume a fixed set — it asks, every time it opens.
//
// This is the CONTRACT between the SD driver in the firmware and any package
// that lists files. A root is just a path prefix — "/" for flash, "/sd" for the
// card — so once a root is known, the existing fw_dir_* calls browse it with no
// further ceremony. The point of enumerating rather than hard-coding "/sd" is
// removal: a card pulled mid-browse must stop being offered, and its `present`
// flag going to 0 is how the browser learns without faulting on a dead mount.
//
// kind lets the UI draw the right icon without parsing the label.
#define FW_ROOT_FLASH 0
#define FW_ROOT_SD    1

typedef struct {
    char     label[16];         // "On-Board", "SD" — what the user reads
    char     path[24];          // "/", "/sd" — what fw_dir_* takes
    uint8_t  kind;              // FW_ROOT_FLASH | FW_ROOT_SD
    uint8_t  present;           // 1 if mounted and readable right now
    uint32_t total_kb;          // 0 if unknown
    uint32_t free_kb;           // 0 if unknown
} FwStorageRoot;

// Fill up to `max` roots, newest state each call. Returns the count written, or
// negative on error. Flash is always index 0 and always present. An SD root is
// present only while a card is mounted; it may still be RETURNED with present=0
// briefly after removal so a browser can show "card removed" rather than having
// the row vanish under the cursor.
int fw_storage_roots(FwStorageRoot *out, int max);

// --- disk activity (API 1.32) ------------------------------------------------
//
// Not how full a device is but how busy: of the last second, how much of it the
// device spent working, and how much was read and written. The figure `iostat`
// shows, and the one a disk activity light would. Every reader gets the same
// window; asking does not reset anything.
typedef struct FwStorageIo {
    uint8_t  kind;              // FW_ROOT_FLASH or FW_ROOT_SD
    uint8_t  pad[3];
    uint32_t busy_permille;     // 0..1000: share of the last second spent working
    uint32_t read_bps;          // bytes per second, over the same second
    uint32_t write_bps;
    uint32_t ops_ps;            // operations per second (reads, writes, erases)
    uint32_t read_kb_total;     // since boot
    uint32_t write_kb_total;
} FwStorageIo;

// Fill up to `max` entries: flash first, then the SD card on an image that can
// have one (present or not). Returns the count written, or negative on error.
int fw_storage_io(FwStorageIo *out, int max);

// --- TCP (API 1.14) ---------------------------------------------------------
//
// The five calls a server is built from. httpd is a package because of these,
// and a LAN scanner or the Phylax D1's networking wants the same five.
//
// A handle is a small opaque integer, never a pointer: the firmware looks it up
// in a table it owns, so the worst a bad one can do is return -1. It carries a
// generation too, so a handle kept after a close does not quietly land on
// whichever socket got the slot next.
//
// Errors are -1 for "wrong, and it will stay wrong" and -2 for "timed out or
// interrupted, try again". A package that cannot tell those apart will either
// spin on a dead socket or give up on a slow one.

// Bind and listen. Returns a handle, or -1 if the port is taken or there is no
// room. Nothing is accepted until fw_tcp_accept asks.
int fw_tcp_listen(unsigned port);

// Take the next waiting connection. Returns a connection handle, -2 if none
// arrived within the timeout (including Ctrl+C), -1 if the listener is invalid.
// Yields while it waits, so other tasks keep running.
int fw_tcp_accept(int listener, uint32_t timeout_ms);

// Read what has arrived. Returns the byte count, 0 when the peer has closed and
// there is nothing left, -2 on timeout, -1 on a broken connection.
//
// Bytes are acknowledged as they are READ, not as they arrive, so a slow reader
// slows the sender down instead of losing data.
int fw_tcp_recv(int conn, void *buf, unsigned cap, uint32_t timeout_ms);

// Write. Returns how many bytes were accepted, which may be fewer than asked
// for on a slow link. The data is copied, so the buffer is free immediately.
int fw_tcp_send(int conn, const void *buf, unsigned len);

// Close a connection or a listener. A socket left open when its task ends is
// closed for it, but a long-running package should not rely on that.
int fw_tcp_close(int handle);

// --- outbound connections, UDP and a tunnel interface (API 1.33) ---------------
//
// What a VPN client needs that a server did not: a connection the package opens
// and keeps for hours (a relay, a control server), datagrams both ways, and a way
// to hand decrypted packets to the device's own IP stack so its servers (SSH,
// httpd) answer on the tunnel's address. The tailnet package is built on these.
//
// Addresses are IPv4 in HOST order: 10.1.1.10 is 0x0A01010A.

// Connect to host:port, waiting up to timeout_ms (Ctrl+C gives up). The handle
// works with fw_tcp_recv, fw_tcp_send and fw_tcp_close. FW_TCP_TLS makes it a TLS
// connection, the server's certificate verified against the board's roots (and
// /os/ca.pem) with `host` as the name: TLS needs about 45 KB free while it shakes
// hands. Returns a handle, or -1 (no network, refused, a certificate that does not
// verify, no memory), or -2 (timed out or interrupted).
#define FW_TCP_TLS 0x1u
int fw_tcp_connect(const char *host, unsigned port, unsigned flags, uint32_t timeout_ms);

typedef struct FwAddr {
    uint32_t ip;                // host order
    uint16_t port;
    uint16_t pad;
} FwAddr;

// A UDP socket bound to `port` (0: any free port). A handle, or -1. Up to eight
// datagrams wait for fw_udp_recv; more are dropped, as a full socket buffer drops.
int fw_udp_open(unsigned port);
// One datagram. Returns len, or -1.
int fw_udp_send(int h, const FwAddr *to, const void *buf, unsigned len);
// The next datagram: its length (cut to cap), and where it came from. -2 when none
// arrived within timeout_ms (0: just look), -1 for a bad handle.
int fw_udp_recv(int h, void *buf, unsigned cap, FwAddr *from, uint32_t timeout_ms);
int fw_udp_close(int h);

// A network interface whose far side is the package: the device's IP stack sends
// packets for prefix/len out through it, and the package writes received IPv4
// packets in. One per device. `ip` is the device's address on it; the MTU is at
// least 576. Packets the stack sends wait (up to eight) for fw_tun_read. The
// interface goes when fw_tun_close is called or the task that opened it ends.
int fw_tun_open(uint32_t ip, unsigned prefix_len, unsigned mtu);
// The next packet the device sent: its length, -2 none within timeout_ms, -1 not open.
int fw_tun_read(void *buf, unsigned cap, uint32_t timeout_ms);
// A received packet into the device's IP stack. 0, or -1 (not open, malformed, no memory).
int fw_tun_write(const void *pkt, unsigned len);
int fw_tun_close(void);

// --- Bluetooth audio (API 1.38) ------------------------------------------------------
//
// A media player's calls: find a speaker or headphones, connect, play a 16-bit WAV
// from flash or the SD card to it, pause, set the volume. The same code the `btaudio`
// command runs. Every call answers FW_BTA_UNAVAILABLE (-1) on a board whose image has no
// Bluetooth audio (the Pico 2 W has it; see `features`), so a player says so and does not
// guess. Other results: -2 a bad argument or a file that is not a playable WAV, -3 the
// wrong state (not connected, already playing, nothing playing), -4 the radio or the
// speaker refused.
//
// Nothing here has been tried with a speaker (DEVICE-UNCONFIRMED at API 1.38): the code
// is the command's, moved.
#define FW_BTA_UNAVAILABLE (-1)
typedef struct FwBtaDevice {
    uint8_t addr[6];
    int8_t  rssi;
    char    name[32];                // blank when the device did not say
} FwBtaDevice;
// 1 idle (Bluetooth is up, no speaker), 2 connected, 3 playing.
typedef struct FwBtaStatus {
    uint8_t  state;
    uint8_t  volume;                 // 0 to 100
    uint8_t  addr[6];                // the speaker
    uint8_t  pad;
    char     peer[24];               // its address as text
    char     track[64];              // the file playing
    uint32_t position_ms;
    uint32_t length_ms;
    uint32_t underruns;              // times the speaker wanted audio and the file was too slow
} FwBtaStatus;
// An inquiry of `seconds` (1 to 30; it takes that long): up to `max` devices in range, the
// count.
int fw_bta_scan(FwBtaDevice *out, unsigned max, unsigned seconds);
// Pair with and connect to a speaker; waits up to ten seconds.
int fw_bta_connect(const uint8_t addr[6]);
int fw_bta_disconnect(void);
// Start playing; returns once it has started. The file is read by the firmware.
int fw_bta_play(const char *path);
// Stop; the speaker stays connected.
int fw_bta_pause(void);
// 0 to 100 sets it; a negative value only reads it. The volume, or a negative result.
int fw_bta_volume(int percent);
// What is going on. Pass sizeof(FwBtaStatus). It is kept as events happen and reading it
// never touches the radio, so a screen can draw it every frame.
int fw_bta_status(FwBtaStatus *out, unsigned size);

// --- The message bus (API 1.38) -------------------------------------------------------
//
// Packages that do not know of each other can still talk: one publishes small messages
// on a topic, the others subscribe. Topics are names such as "gps/fix" (lower case, digits
// and _ . - in segments separated by slashes, at most 24 characters); a subscription may
// end in "/*" ("gps/*") to take everything under it. A message is up to 64 bytes and is
// copied. Each subscription has its own queue of eight: a ninth message pushes the
// oldest out (a subscriber sees the latest state; a publisher never waits). A package's
// subscriptions end when it unloads.
//
// Results: a subscription id or a count (0 or more), or -1 a bad argument, -2 no more
// subscriptions (twelve in all), -3 not yours, -4 no memory, -5 nothing waiting.
#define FW_BUS_TOPIC_MAX 24
#define FW_BUS_MSG_MAX   64
int fw_bus_sub(const char *pattern);
int fw_bus_unsub(int id);
// How many subscriptions the message reached.
int fw_bus_pub(const char *topic, const void *data, unsigned len);
// The oldest waiting message: its length (the bytes beyond cap are cut), the topic into
// `topic` (FW_BUS_TOPIC_MAX + 1 bytes; may be null). Waits up to timeout_ms for one; 0
// does not wait. -5 when none came.
int fw_bus_recv(int id, char *topic, void *buf, unsigned cap, uint32_t timeout_ms);

// --- Names a package answers for (API 1.38) -------------------------------------------
//
// MagicDNS: the tailnet package hands over the name of every machine on the tailnet and
// the resolver looks there before it asks a DNS server, so `ping pi`, `ssh pi` and
// every package's name lookups find them. A name is exact and not case sensitive (give
// the short one and the full one); letters, digits, '-', '_' and '.'. A call replaces
// the whole list the package registered before; 0 names clears it, and the names go
// when the package unloads. Returns how many were taken, or -1 for a bad argument or
// no memory.
#define FW_DNS_NAME_MAX  48
#define FW_DNS_LOCAL_MAX 40
typedef struct FwDnsName {
    char     name[FW_DNS_NAME_MAX];
    uint32_t ip;                     // host order: 100.64.0.1 is 0x64400001
} FwDnsName;
int fw_dns_local_set(const FwDnsName *names, unsigned n);

// --- swap (API 1.35) ---------------------------------------------------------------
//
// What `swap` and `meminfo` say about swap, for a meter (htop's Swp line): what
// is in it, what it can hold, and how often something was found there. Swap is
// the swap file packages use (fw_vm_*) and, with Swap.Auto on, the OS's own
// idle memory paged out to the flash. Pass sizeof(FwSwapStats): later firmware
// may add fields at the end and fills only what the caller has room for.
typedef struct FwSwapStats {
    uint32_t used_kb;           // in swap now
    uint32_t size_kb;           // what it can hold now (the file, and room for page files)
    uint32_t paged_kb;          // of used_kb, the OS's memory paged out by Swap.Auto
    uint32_t page_outs, page_ins;   // since boot
    uint32_t file_kb, file_used_kb; // the swap file for packages (0 with none)
    uint32_t hits, misses;      // its cache
    uint8_t  auto_on;           // Swap.Auto
    uint8_t  file_on;
    uint8_t  pad[2];
} FwSwapStats;
// The bytes filled (at most `size`), or -1 on a bad pointer.
int fw_swap_stats(FwSwapStats *out, uint32_t size);

// Send one ICMP echo and time the reply. Returns the round trip in
// MICROSECONDS, or negative: -1 could not send, -2 no reply in time.
//
// Real ICMP, the same as the `ping` command. v1's packages timed a TCP connect
// instead and said why in a comment — MicroPython could not send an echo
// request. This is the measurement itself rather than a stand-in for it.
int fw_net_ping(const char *host, uint32_t timeout_ms);

// --- SPI --------------------------------------------------------------------
//
// Added at 1.8 because every radio and storage part worth supporting is on it:
// CC1101, SX1276, an SD card, the ESP32-C5 link. The ABI had GPIO, ADC, I2C and
// PIO and not the bus most of the hardware actually uses.
//
// Chip select is deliberately NOT handled here. Parts disagree about when it
// may be released, several need it held across a run of transfers, and some
// want a delay either side — so it stays an ordinary GPIO the package drives,
// which is both simpler and more capable than any wrapper would be.
int fw_spi_init(unsigned bus, unsigned sck, unsigned mosi, unsigned miso, unsigned baud);
int fw_spi_set_baud(unsigned bus, unsigned baud);      // returns the rate actually set
int fw_spi_write(unsigned bus, const void *data, unsigned len);
int fw_spi_read(unsigned bus, void *buf, unsigned len, unsigned char tx_fill);
int fw_spi_transfer(unsigned bus, const void *tx, void *rx, unsigned len);
int fw_spi_deinit(unsigned bus);

// --- PIO --------------------------------------------------------------------
//
// Added at 1.7, and the reason is timing. fw_busy_wait_us measures accurate to
// about a microsecond on a quiet device, which is fine for anything with tens
// of microseconds of tolerance and nowhere near enough for WS2812 (150 ns) or a
// fast display. The difference is not precision of the loop, it is that a CPU
// loop can be interrupted and a state machine cannot.
//
// A PIO program runs on its own hardware at up to the system clock, cycle
// exact, and carries on regardless of what the scheduler, the USB stack or the
// radio are doing. That is the only way this OS can promise steady output while
// it is also doing everything else.
//
// Programs arrive as ASSEMBLED 16-bit words. There is no assembler on the
// device — the encoders below build the words, so a package's program is
// readable in source and costs nothing at runtime.

#define FW_PIO_MAX_PROGRAM 32

// Shift direction for the input and output registers.
#define FW_PIO_SHIFT_LEFT   0
#define FW_PIO_SHIFT_RIGHT  1

// Claim a state machine. Returns a handle, or -1 when they are all in use —
// there are 8 on RP2040 and 12 on RP2350, shared between every package, so a
// package that takes one and never gives it back starves the rest.
int  fw_pio_claim(void);
void fw_pio_release(int h);

// Load `len` assembled words. `wrap` and `wrap_target` are instruction offsets:
// execution runs to `wrap` then jumps back to `wrap_target`, which is how a PIO
// program loops without spending an instruction on a jump.
int  fw_pio_load(int h, const unsigned short *prog, unsigned len,
                 unsigned wrap_target, unsigned wrap);

// `clk_div_x256` is the divider in 24.8 fixed point: 256 is full speed, 512 is
// half. Fixed point rather than a float so the ABI carries no floating-point
// calling convention, which differs between the two chips.
int  fw_pio_config_pins(int h, unsigned out_base, unsigned out_count,
                        unsigned set_base, unsigned set_count,
                        unsigned sideset_base, unsigned sideset_count);
int  fw_pio_config_shift(int h, int out_shift_dir, int autopull, unsigned pull_threshold);
int  fw_pio_config_clock(int h, unsigned clk_div_x256);

int  fw_pio_start(int h);
void fw_pio_stop(int h);

// FIFO. put returns 0 when the word was accepted, -1 if the queue stayed full
// for `timeout_us`. get returns 1 on a word, 0 on nothing, -1 on a bad handle.
int  fw_pio_put(int h, unsigned long value, unsigned timeout_us);
int  fw_pio_get(int h, unsigned long *out, unsigned timeout_us);

// How many state machines exist, and how many are still free.
unsigned fw_pio_count(void);
unsigned fw_pio_free(void);

// --- instruction encoders ---------------------------------------------------
//
// Header-only, so they cost no ABI surface and a package can build its program
// at compile time. `delay` is the cycles to idle after the instruction, which
// is where most of a PIO program's timing actually lives.

#define FW_PIO_DELAY(d)          (((d) & 0x1f) << 8)

// SET dst, value  — dst: 0 pins, 1 x, 2 y, 4 pindirs
#define FW_PIO_SET(dst, val, delay) \
    ((unsigned short)(0xe000u | FW_PIO_DELAY(delay) | (((dst) & 7) << 5) | ((val) & 0x1f)))

// JMP cond, addr  — cond: 0 always, 1 !x, 2 x--, 3 !y, 4 y--, 5 x!=y, 6 pin, 7 !osre
#define FW_PIO_JMP(cond, addr, delay) \
    ((unsigned short)(0x0000u | FW_PIO_DELAY(delay) | (((cond) & 7) << 5) | ((addr) & 0x1f)))

// OUT dst, count  — dst: 0 pins, 1 x, 2 y, 3 null, 4 pindirs, 5 pc, 6 isr, 7 exec
#define FW_PIO_OUT(dst, count, delay) \
    ((unsigned short)(0x6000u | FW_PIO_DELAY(delay) | (((dst) & 7) << 5) | ((count) & 0x1f)))

// IN src, count   — src: 0 pins, 1 x, 2 y, 3 null, 6 isr, 7 osr
#define FW_PIO_IN(src, count, delay) \
    ((unsigned short)(0x4000u | FW_PIO_DELAY(delay) | (((src) & 7) << 5) | ((count) & 0x1f)))

// NOP is MOV y, y — the idiom PIO uses, since it has no dedicated encoding.
#define FW_PIO_NOP(delay) \
    ((unsigned short)(0xa000u | FW_PIO_DELAY(delay) | (2 << 5) | 2))

uint32_t fw_heap_free(void);
uint32_t fw_heap_total(void);
uint32_t fw_heap_largest(void);

// Record a checkpoint that survives a crash. Anything printed is lost when the
// device hangs — it never leaves the USB buffer — so a long-running program
// should call this before each step it might not come back from. The last one
// recorded is shown in the crash report at the next boot.
void     fw_progress(const char *what);

// Entry point. Called once when the app is loaded. A command-only package can do
// its registration here and return; a foreground app can run its loop.
int app_main(int arg);

// --- the task list (API 1.29) ---------------------------------------------------
//
// What `ps` shows, for a task manager: every task, copied out at the moment of
// asking. cpu_ms only grows, so a caller that wants a percentage keeps the last
// reading and divides the difference by the time between. Returns how many
// were written (at most `max`).
typedef struct FwTaskInfo {
    int      pid;
    char     name[16];
    char     path[48];       // what it was loaded from; "(kernel)" for the firmware's own
    char     state;          // 'R' running, 'r' ready, 'S' sleeping, 'B' blocked, 'D' done
    unsigned char core;      // the core it last ran on
    unsigned char affinity;  // 0 either, 1 core 0 only, 2 core 1 only
    unsigned char pad;
    uint32_t stack_size;
    uint32_t stack_used;     // the high-water mark
    uint32_t heap_bytes;     // allocations attributed to it, when known
    uint32_t cpu_ms;         // run time so far
    uint32_t switches;       // times it has been scheduled
} FwTaskInfo;

int fw_task_list(FwTaskInfo *out, int max);

// fw_task_kill follows `kill`'s rule from API 1.29: a package can stop only what
// the person running it could. It returns 1 when asked, 0 for a task that is not
// theirs (or no such task), and -1 for one nothing may stop (the idle task, the
// shell, a task already finished).

// --- memory in the swap file (API 1.31) --------------------------------------------
//
// For data too big to keep in RAM: a block of `bytes` in the board's swap file
// (`swap`), read and written through a small cache the OS keeps. Pages are 1 KB and
// only the ones in use are in RAM, so a 200 KB block costs about what reading it a
// page at a time does. Written pages go back to the file only when they changed.
//
// fw_vm_alloc returns a handle, or a negative number: -1 no room in the swap file,
// -2 no handle free, -3 swap is off ('sudo swap on'), -4 not from a package. A
// package reaches only its own blocks, and all of them are freed when it is unloaded
// (an on-demand package: when its command ends). fw_vm_read and fw_vm_write move
// bytes inside a block and return how many, or -1 (a bad handle, a range past the
// end of the block, the swap file failing). Slower than RAM: a miss is a flash or
// card read. Keep what is touched constantly in RAM and the bulk here.
int fw_vm_alloc(uint32_t bytes);
int fw_vm_free(int h);
int fw_vm_read(int h, uint32_t off, void *buf, uint32_t n);
int fw_vm_write(int h, uint32_t off, const void *buf, uint32_t n);

// --- the system, for a status screen (API 1.37) ---------------------------------
//
// What `fetch`, `top` and `settings` show that no other call says: the firmware's
// version and image, who is running the command, counts of commands, accounts and
// recommended actions, and whether the output is going to a terminal. Pass
// sizeof(FwSysInfo) in `size` and as the second argument: later firmware may add
// fields at the end and fills only what the caller has room for.
typedef struct FwSysInfo {
    uint32_t size;              // sizeof(FwSysInfo), set by the caller
    char     os[24];            // the version, "v2.0.950-beta"
    char     codename[16];      // "Vela II"
    char     image[24];         // "standard", or the variant the image was built as
    char     user[24];          // the account this command runs as
    uint32_t uptime_s;          // since boot
    uint32_t commands;          // commands the shell has now, built in and from packages
    uint32_t users;             // accounts
    uint32_t base_mhz;          // the clock the governor goes back to (`pulse`); fw_clock_hz is now
    uint32_t tips;              // recommended actions `tips` would list
    uint32_t cached;            // bytes idle packages hold in the cache
    uint32_t screen;            // 1: this command's output is a terminal; 0: a pipe, a file, rpc exec
} FwSysInfo;
// The bytes filled (at most `size`), or -1 on a bad pointer.
int fw_sys_info(FwSysInfo *out, uint32_t size);

// The packages loaded now, as `top` lists them: up to `max`, returning how many
// were written.
typedef struct FwPkgInfo {
    char     name[24];
    uint32_t bytes;             // the memory it holds
    uint8_t  in_use;            // 1 while a command or a task of it runs; 0 idle or cached
    uint8_t  pad[3];
} FwPkgInfo;
int fw_pkg_loaded(FwPkgInfo *out, int max);

// The next key typed at this command's terminal, or -1 when none is waiting. Never
// waits. For a command that runs until a key (fetch -w) without taking the whole
// screen; a full-screen package uses fw_tui_poll. Ctrl+C is not a key here: it
// stops the command, which fw_task_should_stop reports.
int fw_key_get(void);

// --- a larger heap (firmware after v2.0.789; a header flag, not a call) -------
//
// On an RP2350 a sandboxed package's fw_malloc hands out a 12 KB arena of its
// own. A package that needs more for the length of a command asks for it in its
// header, in kilobytes (1 to 255), beside its other flags:
//
//     RPC_APP_VER_FLAGS("wasm", "1.0", RPC_APP_F_ON_DEMAND | RPC_APP_HEAP_KB(64));
//
// Each call into the package then gets as much of that as the board can spare,
// leaving 24 KB of the heap free and two 8 KB blocks to be had, never less than
// the 12 KB default, and gives it back when the call returns. It is a request, not a promise: ask
// fw_malloc and handle null. Older firmware ignores the bits and gives 12 KB. On
// an RP2040 a package's fw_malloc is the ordinary heap, and the flag changes
// nothing.
#define RPC_APP_HEAP_KB(kb) ((((uint32_t)(kb)) & 0xffu) << 8)

#ifdef __cplusplus
}
#endif

#endif  // RPC_APP_H
