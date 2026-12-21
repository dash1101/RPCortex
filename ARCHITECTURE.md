# How RPCortex v2 is built, and why

This began as a plan, written after a run of reliability bugs that all traced to
one change, and most of it has since been built. "The shape now" is the summary of
the system as it is. The sections after it are kept in the order they were written,
with what landed marked as it landed, because the reasoning explains the shape of
the code, and the post-mortems at the end are the only record of bugs that cost
days each.

| Section | What it is now |
|---|---|
| The shape now | the current design, in brief |
| What should not be re-litigated, The heap, One package, many devices, Networking and the one-owner rule, The TCP window has to be bigger than a TLS record, Console input has one reader | reference: still how the code works |
| The three things worth doing, What other systems do, The package fetcher, The TUI layer, Converting v1's packages, The order | the plan, now built; kept for the reasoning |
| What the last five bugs actually were, What the restriction was, The concurrency faults | post-mortems |

## The shape now (v2.0)

What a reader new to the code needs first; the sections after it are the history
of how it got here.

- **Two cores, preemptive tasks, one owner per shared resource.** The scheduler,
  the filesystem lock, the registry lock, the network owner (`NetOwn`), the loader
  lock and the account table's lock are the places two cores meet. Every new
  shared table gets a lock or a documented reason it needs none (AGENTS.md,
  "Concurrency").
- **Firmware on RP2350 lives in two partitions** (A/B, `core/ablayout.h`). An
  update is written into the idle one while the board runs, the old one is kept,
  and a firmware that never finishes starting is switched back by the boot strike
  ladder. When the filesystem has no room for the download, it streams straight
  into the idle partition; that partition's first sector is written last, only
  after the image has matched the release's checksum as received and as read back
  from flash, so a cut-short download leaves a partition that never starts. Every
  image names its board, and the updater refuses another board's.
  RP2040 boards keep the single image and an opt-in rollback copy.
- **Packages are relocatable ELF objects** loaded into a sandbox (MPU regions on
  RP2350), calling the firmware only through the append-only ABI (`os/api.cpp`,
  PACKAGES.md). Large ones run from a flash slot.
- **Every way in is authenticated or physical.** The USB console needs a login;
  link mode (LINK.md) runs as that login over USB or SSH; SSH takes passwords or
  keys, rate-limits connections, and runs link mode for RPC Studio on a phone;
  sudo asks for the account's password and slows repeated guesses.
- **Every way out is verified.** HTTPS checks certificates against roots in flash
  (27 on the RP2350 boards and the ESP32-S3, a core 11 on RP2040) and the host's name; package and firmware
  downloads are checked by SHA-256 against an index fetched that way. Boards
  without Wi-Fi, and W boards not on Wi-Fi, go online through the computer (the
  bridge), which checks them itself. `network off` stops every one of these ways
  out at once.
- **The ESP32-S3 shares all of it but the platform layer** (`os/esp32/`, ESP32.md):
  the shell, files, accounts, link mode, Wi-Fi, HTTPS with every root and SSH run
  unchanged on ESP-IDF. Its OS tasks take turns on one core with no preemption and
  no memory protection yet, and it runs WebAssembly apps but no native packages
  (packages reach it as WebAssembly builds of the same source). Its recovery
  ladder's firmware rung starts the other app partition.
- **Proof comes in three layers:** about 165 host suites (`os/host/run_all.sh`), the
  `selftest` package and `tools/pretest.py` on every attached board before a
  release, and the soak (`tools/soak.py`) for what only shows over days.

## What the last five bugs actually were

Worth listing, because the pattern matters more than any one of them.

| Symptom | Cause |
|---|---|
| Board unbootable, needed a full erase | Flash writes racing core 1. XIP is unavailable during an erase, so the other core stalled mid-instruction-fetch and the erase was left half done |
| Hard lockup, no output | A finished task returned from `reschedule` and unwound into a trampoline with no return address |
| Never rebooted itself | Core 1's idle loop fed the watchdog, so a deadlocked core 0 sat behind a healthy core 1 |
| Rebooted every 8 s at the login prompt | Blocking input loops slept instead of yielding, so nothing fed the watchdog while a human typed |
| Escalation firing constantly | The stall timer lives in memory that survives a reset; after a reboot it measured against a timestamp from the previous run and wrapped to 49 days |

**Every one of them came from bringing core 1 online.** Not from the idea — from
landing it before the foundations that make a second core safe. The right
destination, reached in the wrong order, and the cost was several bricked boards.

That is the lesson to carry into what follows: the next two items below are both
foundations, and both should land *before* anything that builds on them.

## The three things worth doing, in order

### 1. Preemption

**Landed** — `core/preempt.{h,cpp}`, with the policy separated from the ARM
mechanism so the arithmetic is host-tested. The policy's slice is 250 ms, but
`os/task_rp2.cpp` sets it to the stall-kill threshold: a task is asked to stop
after 3 s and ended after 6, and nothing that yields is ever time-sliced. What follows is
the reasoning it was built from; the one case still outside it is a task holding
a lock or writing flash, where the decision is `PREEMPT_DEFER`.

Before it, a task that never yielded could not be stopped. The graded watchdog
*asked* it to stop and rebooted when it would not, which is honest but is not
the same as control. A `while (1)` in a package was a reboot.

What it takes is well-trodden and every RTOS does it identically:

- tasks run on the process stack (PSP) rather than the main stack (MSP)
- a periodic timer sets PendSV
- PendSV, at lowest priority, saves the interrupted context and switches

The payoff is not faster scheduling — cooperative scheduling is fine for this
workload. It is that **a runaway task becomes a killed task instead of a dead
device**, which is the difference between a package being a risk and a package
being a thing worth experimenting with.

It should stay cooperative *by default*: preemption used as a safety net, not as
the normal path, so the reasoning about shared state stays simple. Preempt only
a task that has exceeded its slice.

Cost: the context switch changes shape, `task_ctx_init` builds a full exception
frame, and everything touching shared state gets re-examined for interruption at
any instruction — which is why the locks came first and why they were worth it.

### 2. Fault isolation for packages

**Landed on ARMv8-M** — `sandbox_rp2.cpp`, five MPU regions, every ABI call a
supervisor call, every pointer range-checked. Not on ARMv6-M, and not for want
of writing it: those regions are power-of-two sized and aligned to their own
size, so five of them cost more RAM than an RP2040 has. Packages there still run
with the OS's own privileges, which is what the paragraph below describes.

A package on RP2040 runs with the same privileges as the kernel. A bad pointer
takes down the OS, and the fault handler can name the package but not contain it.

Both chips have an MPU. Even a coarse rule — a package may write to its own
image, its own stack, and its own heap allocations, and nothing else — turns most
package bugs into a killed task with a useful message. That single change is what
makes this "a good place to build packages off of" rather than a place where one
mistake costs a reflash.

This depends on preemption: containing a fault means being able to terminate the
faulting task, which needs the machinery above.

#### What an RP2040 board can and cannot do

Pico and Pico W keep more than the headline suggests:

- **Packages run.** `main.cpp` picks `LOADER_VENEER_DIRECT` instead of
  `LOADER_VENEER_SVC`, so a veneer branches straight to the firmware's address
  rather than raising an exception that names a function by index. Same `.app`
  files, same loader, the same ABI symbol table, same commands registered at
  load.
  `pkgrepo` refuses an armv8m-only package up front, which is an instruction-set
  question rather than this one.
- **Multitasking runs**, unchanged. The scheduler, both cores, affinity,
  sleeping, the job list and the graded watchdog never consult
  `sandbox_supported`.
- **Stack guards run.** There is no MSPLIM, so `mpu_rp2.cpp` spends protection
  region 0 on a 32-byte no-access block at the bottom of every stack. It catches
  the write rather than the stack pointer crossing a line.
- **Rollback runs; flash slots do not.** Packages are always copied into RAM
  (`RPC_PKG_SLOT_COUNT` is 0 on both RP2040 boards). The Pico keeps an opt-in
  rollback copy in its filesystem; the Pico W, whose 384 KB filesystem cannot hold
  an image, keeps none and is updated by flashing a `.uf2` rather than over the air
  (`RPC_OTA_IMAGES=0`). The reserves per board are in `os/CMakeLists.txt`
  (`RPC_FW_RESERVE`).

What is missing, and what each absence costs:

| Not available | Consequence |
|---|---|
| Unprivileged packages | A package reaches the task table, the command table, the peripherals and its own machine code. It is as trusted as the firmware is. |
| Package W^X | `task_app_mem_apply` is a no-op on ARMv6-M: describing a 5 KB package with power-of-two self-aligned regions costs up to 16 KB of a 264 KB part. |
| ABI pointer checks | `task_app_mem_current()` returns null for a privileged package, so `ptr_ok` passes everything. There is no region description to test a pointer against, and the package could reach the memory itself regardless. |
| Fault containment | `fault_try_contain` needs the firmware stack pointer `app_call_unpriv` parks and a separate sandbox stack to test the faulting SP against. Neither exists, so a fault inside a package reports and reboots. |
| Wedge recovery | A package command that stops responding costs a reboot. |

The last one has no fix, rather than no fix yet. A package command runs on the
shell task, so the alarm's other answer — end the task — would end the session;
and nothing respawns the shell, since `main` spawns it once and `shell_run`
never returns, so a device that ended it would come back with no console at all.
There is no call to take back either: `sandbox_abandon_call` works by aiming an
exception return at the shim that stood the firmware's stack back up, and with a
direct veneer no shim ran. Unwinding the shell's own C stack instead was
considered and rejected on two counts — the kill threshold is 6 s while the
watchdog is 16 s, a margin that dates from when a TLS handshake ran in the
radio's interrupt and held the scheduler for seconds (it runs in a task that yields
now, `shell/tlspump.cpp`, but the interrupt still decrypts records); and a package
wedged inside a flash write has core 1 parked by `flash_safe_execute`, which
unwinding would leave parked for good.

So the watchdog stays the answer and is made to explain itself: `preempt_tick`
records `BB_STUCK_PACKAGE` in the black box, which survives the reset, and the
next boot prints why nothing could be done. On the device, `mpu` reports the
whole table for the board in front of it and `help packages` says the privilege
part in one line.

### 3. Crash reporting that survives power loss

**Landed** — `core/crashlog.{h,cpp}` builds the report and `crashlog_save` in
`shell/logcmd.cpp` writes it.

The ring and the black box survive a *warm* reset, which covers the watchdog
case. They do not survive power being pulled, which is the other half. So on a
boot that detects a previous crash, the black box and the ring are written to
`/os/crash.log` as soon as the filesystem is mounted and `/os` exists, before
anything else can overwrite them. The report before it is kept as
`/os/crash.old`, so a second crash does not erase the first.

The text is host-tested (`crashlog_test`). Detecting a crash, writing the file
and rotating it across two crashes in a row has been run in the emulator, against
littlefs on its flash model. Boards have written it since: the Pico and Pico W
after a watchdog restart, and the ESP32-S3 after a panic, with the backtrace
beside the black box's report (ESP32.md, step 4). The rotation to `crash.old` on a
board is DEVICE-UNCONFIRMED.

## What should not be re-litigated

These are working and the tests back them. Changing them would be motion, not
progress.

- **Cooperative by default.** The workload is a shell and a few services. The
  yield points already exist wherever `intr_check` is called, which is everywhere
  that matters.
- **One task table, both cores.** No per-core lists, no work stealing, no
  affinity except where something genuinely needs a specific core.
- **The lock design.** Yield-not-spin is required on one core, recursion is
  required by operations built from operations, and both are tested.
- **The data/status output split.** It is what makes pipes and redirection work,
  and what keeps a background task's output off someone else's redirect.
- **Pure core, hardware at the edges.** Everything in `os/core/` compiles on the
  host with sanitizers. Every scheduler bug above was found or confirmed there.

## The heap

**What was wrong.** A Pico 2 W an hour into ordinary use had 145 KB free and 86 KB
in one piece; a TLS connection needs about 38 KB in one piece, a sandboxed package
two blocks of 12, and the next large allocation failed with half the memory free.
There is no MMU on these chips, so pages cannot be remapped to make scattered free
space look contiguous the way a desktop OS does. The free space has to be kept in
one piece in the first place.

**What the trace found** (tools/heaptrace.py on a Pico 2 W running newlib's
allocator, through the user's stress: two SSH sessions, htop, bench three times,
`pkg update`, HTTPS, browse and a WebAssembly app, then sixty fresh logins):

- The blocks that split the free space were small ones that live for the whole
  boot (22 command records of 40 to 85 bytes per demand-loaded package, made at
  boot between the package loader's temporary buffers) and medium ones that live
  as long as a session (the sandbox's stack and heap, 11 to 12 KB; htop's screen
  and the terminal's last frame, 5.7 KB each; SSH and TLS buffers, 4 to 10 KB;
  task stacks, 8 KB). Long lifetimes, landing wherever newlib's best fit put them.
- newlib's allocator also splits the top of the heap itself. It takes its arena
  from `sbrk`, gives the top back when a free leaves 128 KB there, and later asks
  `sbrk` for a whole request again rather than for what the top block lacks. Free
  space either side of the program break cannot be had as one block: `meminfo`'s
  own probe saw a 94 KB request refused, then a 121 KB one succeed.
- Allocation sizes are spread from 4 bytes to 120 KB; nearly all of the traffic
  by count is mbedTLS's bignum temporaries, which live for under a millisecond.

**What replaced it** (core/rheap.cpp, heap_rp2.cpp). The whole arena is taken at
the first allocation, so there is no break. Its free middle is one block, the
wilderness. Blocks under 2 KB are placed from the bottom, holes first and then
the wilderness's lower edge; blocks of 2 KB and over from the top, holes first and
then its upper edge. The long-lived small records and the session-length large
buffers therefore never interleave, and a block freed next to the middle gives its
space straight back to the one piece that matters. 2 KB was chosen by replaying
the trace at 512, 1024, 2048, 3072, 4096 and 8192 and with everything from the
bottom: 2048 kept the largest block at 91% of free or better at every mark, the
others between 75 and 87%.

Holes on each side are kept in two-level segregated lists (TLSF's layout), so
finding one is a few bit operations however much the heap holds, and neighbours
are merged on every free. The header is newlib's size (4 bytes, rounded to 8,
16 at least), so the same allocations take the same space.

A heap that was once full (a Pico W near its limit, or `memfrag`) has used its
wilderness up, and the space freed since may never touch the point where it ran
out. Whenever a free leaves a block bigger than the wilderness, that block becomes
the wilderness and the holes are sorted onto their sides again (a walk of the
heap, only then).

**Measured** (v2.0.838-beta, newlib, against this heap; largest block over free):

| Board | The stress | An hour of fresh logins (or console commands) |
|---|---|---|
| Pico 2 W | htop open 51% -> 96%; after bench 59% -> 94%; after `pkg update` 87% -> 95%; after HTTPS, browse and WebAssembly 52% -> 96% | 52% median, 114-174 of 217 KB -> 98% median, 214 of 217 KB |
| Pico 2 | 91-94% -> 99-100% | 92% -> 97% |
| Pico | 83-97% -> 100% | 74% -> 100% |
| Pico W | idle in SSH 83-92% -> 95% | 92% -> 95% |

The Pico W's limit is not the arrangement but the amount: with htop over SSH and
a command over the link it has 10 KB free on either heap, and a second SSH login
beside htop is refused on both. Taking everything from the bottom instead of using
both ends gave 92-94% on the Pico 2 W's stress and 86% at worst on the replayed
trace, against 94-96% and 91%: most of the gain is in leaving newlib, the rest in
the two ends. Speed (medians of seven): a small HTTPS fetch 0.294 -> 0.300 s
(a handshake makes thousands of bignum allocations, and each now takes the heap's
lock inside pico_malloc's mutex), a 365 KB one 6.56 -> 6.45 s, `rpc put` 40.5 ->
41.0 KB/s, bench the same. The heap's own
RAM: 1,400 bytes of state against newlib's 1,032 bytes of bins and about 60 of
globals; the same 4-byte header per block.

**What was not done, and why.** No slab pages for small blocks: at the replay's
worst point, all the free space outside the middle was 4.1 KB below it and 2.9 KB
above, of 85 KB free, and slab pages would have cost about what they saved. No
general compaction: nothing in C can find and rewrite every pointer to a block,
so only blocks reached through a handle can move.

**Movable blocks** (`heap_mh_*`, kernel.h). A handle, locked while it is being
used; while it is unlocked the heap may move it into a hole further from the
middle, which only ever happens when the space it leaves joins free space. The
governor's 250 ms tick runs one step, and so does an allocation about to fail
(and `apps_make_room_step`, before it unloads anything). The terminal's last
frame is movable. TLS buffers are not (mbedTLS keeps raw pointers into them), nor
are stacks, package code, sandbox arenas or network buffers. On the traced
workload the frame never once had a move worth making: the blocks that split
free space are package images, sandboxes and stacks, which cannot move, and the
placement keeps them out of the middle instead. A look that finds nothing costs
10 to 26 us on the governor's tick, and nothing at all while no movable block
exists.

**What is left.** On the RP2040 boards a package is loaded into RAM, and the
loader's working buffers (the section table, 5 KB, and its relocation windows) are
taken before the package's own blocks, so they sit above it and leave a hole of
about 13 KB there while it runs (seen on a Pico W in `pretest`'s selftest).
Taking them from the bottom instead made the Pico 2 W's replay worse (79% at
worst): the loader would have to take the package's blocks before its larger
working buffers, which means reading the section table in pieces.

## What other systems do, and what applies here

Not everything worth copying is worth copying at this size.

**Worth taking:**

- *PendSV at lowest priority for context switching* — universal in Cortex-M
  RTOSes because it is the only correct way to switch out of an interrupt.
- *A supervisor that restarts a failed service rather than the machine* —
  systemd's actual useful idea, and it fits `service` exactly once a task can be
  killed reliably. *Landed: `shell/jobs.cpp` restarts a failed service with a
  backoff, up to `SVC_MAX_RESTARTS`.*
- *A crash report written before anything else runs* — how a kernel oops survives
  to be read.

**Not worth taking at this size:**

- *Virtual memory or full process isolation.* There is no MMU, and the MPU gives
  most of the benefit for a fraction of the complexity.
- *A general IPC layer.* Two cores and a dozen tasks do not need message queues;
  shared state behind a lock is simpler and easier to reason about. *What landed
  instead is small: a topic bus for packages (`core/bus.cpp`, `fw_bus_*`, the
  `bus` command), 64-byte messages copied into a queue of eight per subscriber,
  for packages that do not know of each other. Inside the OS, shared state behind
  a lock is still the rule.*
- *Priority scheduling.* Round-robin is right until there is a task that
  genuinely must pre-empt another, and there is not one yet.

## The package fetcher

**Landed, all four stages.** TCP and TLS are in, `pkg install <name>` fetches
from the index and verifies the SHA-256 before installing, and the same client
carries `wget`, `curl`, `runurl` and OTA `update`. The plan is kept below
because the staging is why it went in without a multi-pass hunt.

It was the largest remaining gap, and the one that decided whether v2 had a
package *system* or merely ran packages. `pkg install` took a local file only;
there was no repo fetch, and the network layer was UDP alone — `ping`,
`nslookup` and `ntp`, with no TCP anywhere. v1 could install from the repo, so
this was not parity work with room to spare, it was the missing half.

It also unblocks more than itself: `wget`, `curl`, `runurl` and OTA `update` all
want the same HTTP client, so one piece of infrastructure closes five rows of the
"Still missing" table.

The concurrency rule above does not block it. A fetch runs in the foreground, in
one task, and adds no concurrent code — the same shape as `ping` today.

**In four stages, each testable before the next begins.** Built as one push, a
failure in the TLS layer and a failure in the socket layer look identical from
the shell, which is how a multi-pass hunt starts.

1. **Protocol parsing, no sockets** — URL splitting and an incremental response
   parser: status line, headers, `Content-Length`, chunked, redirects. Pure, so
   the boundary cases that matter (a header split mid-name, a chunk size
   arriving one digit at a time) are provoked directly instead of hoped for.
   *Landed: `core/httpparse.{h,cpp}`, 69 checks, every fixture fed at every
   possible split.*
2. **TCP transport over plain `http://`** — `http_get(url, sink, ctx)` streaming
   into a callback, proven against a local server before TLS is involved.
3. **TLS** — `altcp_tls` and mbedtls. `pico_mbedtls` is in the SDK, and flash was
   not the constraint then (506 KB against a 1 MB reserve; it is now).
4. **Wire up** `pkg install <name>`, `search`, `info`, `upgrade`.

Three decisions that belong at the start rather than the middle:

- **Stream, never buffer.** A `.pkg` is 5 KB for the small ones and much larger
  for a suite of tools. Bytes go to a temp file as they arrive, get verified,
  and are installed only then. This constrains the client's API shape, which is
  why it is settled at stage 2 and not discovered at stage 4.
- **TLS buffers were to be statically reserved** (the plan; they are heap blocks
  now, "The heap" says how). ~32 KB of the ~426 KB then free, claimed at boot. There is no collector here so v1's fragmentation failure cannot recur in
  the same form, but a 32 KB allocation at hour two of an uptime is still the one
  most likely to fail, and a package manager that works only on a fresh boot is
  worse than one that costs 32 KB.
- **Certificates get verified.** Shipping "verification disabled" is not a
  stage-3 shortcut to be tidied later; it is the decision most likely to become
  permanent by accident. If it is ever temporarily off it says so at runtime,
  every time, rather than in a document nobody reads twice.

On the boards with no wireless (`pico`, `pico2`), and any image built without
Wi-Fi, `pkg install <name>` goes through the network bridge instead (LINK.md,
protocol 3): the host on the console fetches the URL and the device receives the
body through the same HttpTransport seam, so the HTTP client above is unchanged.
With no host offering it, the answer is a clear "no wireless on this board",
never a link error or a hang.

The socket layer stays behind the seam `core/` already uses, so a later port
does not have to unpick it.

## The TUI layer, and making it better than v1's

**Landed** — `core/tui.cpp`, `core/tuikey.cpp`, `core/tuilist.cpp` and
`shell/tuiterm.cpp`, with `edit` and `settings` as its first two clients and
Phylax D1's whole screen system as the third. Mouse tracking is in `tuikey`.

Recorded below so the shape is not re-derived later. v1 had five
independent TUIs (`settings`, `sysmon`, `fileexp`, `editor`, `desktop`), each
drawing its own boxes and reading its own keys. The improvement is not a nicer
editor, it is that the fifth app costs almost nothing to write.

- **A framework, not two apps.** Screen ownership already exists in concept from
  v1's `appkit`; here it wants a widget layer — a list, a form field, a status
  bar, a text buffer — so `edit` and `settings` are two clients of one thing.
- **Mouse input is genuinely available.** Terminals implement xterm mouse
  tracking: `\x1b[?1000h` enables reporting and `\x1b[?1006h` selects the SGR
  encoding, after which clicks, drags and the wheel arrive as ordinary escape
  sequences on the same serial line. PuTTY supports it. It costs a decoder in
  `lineedit`, not a new transport, and the parsing is pure so it host-tests.
  Worth doing: a scroll wheel in a file list is the difference between a
  demonstration and a thing people use.
- **Preemption comes first.** A full-screen app that hangs while owning the
  terminal is the worst case for a device with one serial line.

## One package, many devices

The boards are the Pico, Pico W, Pico 2, Pico 2 W and ESP32-S3, with more to come
(a Pico Plus 2 W, the ESP32-C5, the original ESP32), and a package author should
build once, not once per board. That goal is right, and the obvious reading of it is impossible, so the
distinction matters.

**Three instruction sets, not one.** RP2040 is ARM Cortex-M0+ (ARMv6-M). RP2350
is Cortex-M33 (ARMv8-M) — and also ships RISC-V cores. ESP32 and ESP32-S3 are
Xtensa. ESP32-C5 and its siblings are RISC-V. No single block of native code
runs on all of those; that is a property of the silicon, not of the build system.

What *is* achievable is that a developer runs one build command, publishes one
file, and a user runs one `pkg install`. That is what "one build" has to mean
here, and it is worth designing for now while the format is young.

**Fat packages** (*landed*: `core/fatapp.*`, `tools/fatapp.py`, PACKAGES.md "Building").
One `.app` containing several architecture slices, the way a
universal binary works. A small directory at the front lists each slice's
architecture and offset; the loader maps the one that matches and ignores the
rest. Consequences:

- the author builds once (a script drives the per-arch compilers) and publishes
  one artifact
- `index.json` keeps one entry per package rather than one per board (as built, the
  repository serves one thin build per architecture from that entry, and the fat
  file is for handing a package to somebody directly)
- the sizes are trivial at this scale — `greet.app` is 1732 bytes, so five
  slices is still under 10 KB
- an installer may drop the slices it will never need, so the device stores one

**Where the boundary really is.** Native code is per-architecture; everything
else is not. `core/` already compiles on a host with no target hardware at all,
which is the same property that makes it portable to Xtensa. The parts that do
not move are the context switch, storage and the network layer, and those live
in the OS rather than in packages — so a package author never meets them.

**Locking a package to one board stays legitimate.** A package for one device
(Phylax D1, in v2.1) targets specific hardware and pins; a package that declares one architecture and one board is
being honest, not lazy. The index already carries `arch`, and refusing to
install where it cannot run is better than faulting later. Compatibility is a
default to make easy, not a rule to enforce.

**WebAssembly is the third answer, and it exists now** (`os/apps/wasm`, PACKAGES.md
"WebAssembly apps"). Where a fat package carries a slice per instruction set, a
`.wasm` app carries none: the `wasm` package interprets it, so the one file runs
on every board that has the runtime, and on an RP2040 it is the way to run a
program nobody vouches for, since every call it makes is checked against its own
memory. Integer work runs about 50 times slower than native code and an app has tens of kilobytes,
so it suits tools and small apps rather than drivers; native packages stay for
what needs speed or the whole ABI. The runtime is WAMR's classic interpreter,
measured against wasm3 before it was chosen (smaller code, whole-module
validation at load, no C recursion per wasm call, memory shrunk to what a module
uses). On the ESP32-S3 it is built into the firmware (82 KB of Xtensa code,
`os/esp32/wasm_builtin.cpp`), since packages do not load there yet. A native
package's source also builds as a `.wasm` (`tools/pkgwasm.py`, with
`wasm-sdk/c/rpc_app_wasm.cpp` carrying its `fw_*` calls over), carried as a third
slice of its fat file, which is how the ESP32-S3 gets packages today.

**The ABI is the other half, and it already exists.** `RpcAppHeader` carries the
API major and minor a package was built against, and the exported services are a
stated compatibility commitment — adding one is a minor bump, changing one is a
major bump. That is what stops a package built today from breaking on next
year's firmware, and it is independent of architecture.

## Converting v1's packages

The existing repo has twenty `.pkg` archives of MicroPython. They cannot run
under v2 and are not lost: each is a small program whose behaviour is already
specified by working code, so porting is transcription rather than design.

Worth doing in rough order of use: `calc`, `i2cscan`, `gpio`, `dht`, `httpd`,
`fileexp`, `sysmon`, `speedtest`, `backup`, `ask`. Several become smaller as
`.app` files than they were as Python, because the shell already provides the
formatting and argument handling each one hand-rolled. All of that list is
ported (`i2cscan`, `gpio` and `dht` now live together in `hwkit`, and `ask` is
`comet ask`). Three others never needed
porting — the editor, `ntp` and `picofetch` are firmware commands here.

Phylax D1 was explicitly out of scope until the OS was otherwise shipping: a suite
rather than a package, targeting one board, and the piece most likely to want
ABI additions. It went ahead anyway, and the second half of that prediction was
right — the ABI grew the registry calls, `fw_storage_roots`, `fw_shell_run` and
the power reading to carry it. It is `phylaxd1` in the v2 index (it replaces `novad1`, its name before), and ships with v2.1.

## Networking, and the one-owner rule

**Resolved.** The section below is kept because the reasoning is what makes the
current rule make sense, but the restriction it describes is lifted.

Two changes did it. First, only ONE task is ever inside cyw43 or lwIP: every
network operation takes `g_net_op`, an `RpcLock` that YIELDS while it waits
rather than blocking the core. Second, and more important, the questions other
tasks actually ask — is there a connection, what is the address — read a cached
struct instead of reaching into lwIP at all.

That second part is what removes the contention rather than merely managing it.
Five callers across four files ask whether the network is up: the prompt,
`sysinfo`, `compat`, `ping` and the HTTP transport. Every one of them used to
take a core-blocking lock from whatever task it happened to be on. They now read
plain memory, so they can ask from anywhere, at any time, while a download is in
flight.

A connection holds ownership from open to close, so a download and a WiFi join
can never be part-way through each other. The boot join is a background task
again, and the login prompt no longer waits on it.

## What the restriction was, and why

Worth writing down, because it cost a whole evening and the answer was
structural rather than a bug.

Moving the boot WiFi join to its own task, so the login prompt did not wait on
it, produced four different hard faults in a row — a bad data address, a null
call, corrupted registry values, a boot loop. Each looked like its own bug and
each fix revealed the next.

The cause is that **`cyw43_arch_lwip_begin` blocks the core.** It takes a mutex
by spinning, which is correct under a preemptive RTOS where the holder keeps
running on another thread. Under COOPERATIVE scheduling a task that blocks the
core on a lock held by another task on that core has stopped the only thing that
could release it. The watchdog then cleans up from wherever it happened to be,
which is why the symptom differed every time.

So: **one task, and only one, may touch cyw43 or lwIP.** Today that is whichever
task ran the command, and every network operation is therefore synchronous.

The real fix is a network task that owns every driver and lwIP call, with other
tasks posting requests to it and waiting on a result. That also gives background
downloads and a non-blocking join for free. It is not large, but it is not
something to bolt on at the end of an evening either.

Until then, two rules:

- No task other than the caller touches the network. A background join, a
  background download, a service that polls a socket — all of them need the
  network task first.
- Every cyw43 and lwIP call still needs `cyw43_arch_lwip_begin`/`end`, because
  the driver's own interrupt shares those structures. That part was missing
  entirely and is now in place.

## The TCP window has to be bigger than a TLS record

Kept because it presented as four different bugs and was one, and because the
next person to tune lwIP for RAM will reach straight for this number.

`TCP_WND` was `8 * TCP_MSS` — 11,680 bytes. A TLS record carries up to 16,384
bytes of plaintext, plus header, MAC, padding and tag: about 16.6 KB on the
wire. mbedtls cannot decrypt a PARTIAL record, and lwIP does not acknowledge
data mbedtls has not consumed. So:

- the server fills the window with part of one record
- mbedtls has nothing complete, and produces no plaintext
- nothing is consumed, so the window never advances
- the server cannot send the rest of the record

Both sides then wait until something times out. It is invisible for anything
small, because small responses arrive in small records — which is exactly how it
looked: a 1 KB manifest downloaded perfectly and a 694 KB image stopped dead at
923 bytes, one byte past the end of its 922-byte header block.

**`TCP_WND` and `MBEDTLS_SSL_IN_CONTENT_LEN` are a pair.** Reducing either
without the other reintroduces this. If RAM ever demands a smaller window, the
record size has to come down with it — which means negotiating RFC 6066
`max_fragment_length` and accepting that a server may decline.

Three earlier attempts at this were all real bugs in the receive path — refusing
data lwIP would not re-deliver, holding a buffer chain that could never drain,
acknowledging at the wrong moment — and none of them was the reason. Worth
remembering that a symptom which survives three genuine fixes is probably not
in the layer being fixed.

## The order

1. ~~Finish the current reliability pass~~ — the loader fix landed; `bench` runs
2. ~~The package fetcher~~ — done, verified by SHA-256 against the index
3. ~~Preemption~~ — `core/preempt.cpp`, a stuck task ended after 6 s, cooperative by default
4. ~~MPU isolation for packages~~ — on ARMv8-M. ARMv6-M cannot have it
5. ~~The six commands that need nothing but writing~~ — `diag`, `compat`,
   `inputstat`, `regreset`, `pkgdisable`, `pkgenable`, all in `shell/diag.cpp`
6. ~~The TUI layer, then `edit` and `settings` on top of it~~
7. ~~`.rps` scripting, matching v1's semantics~~
8. ~~Service supervision~~ — `shell/jobs.cpp` restarts a failed service, with a
   backoff
9. ~~Automatic crash-log-to-flash~~ — `/os/crash.log`, written at boot after a
   bad shutdown; seen on the Pico, the Pico W and the ESP32-S3
10. **The ESP32-S3 port**, a v2.0 board — `core/` moves unchanged; the context
    switch, storage and network layers do not. ESP32.md has the board, the
    layer-by-layer plan and the order of work. Running: the shell, files, accounts,
    Wi-Fi, TLS, SSH, WebAssembly apps (packages included, as WebAssembly builds)
    and updates over the air with a rollback (`os/esp32/`); tasks are FreeRTOS tasks
    passing one turn between them, and the network layer runs unchanged on
    ESP-IDF's radio and lwIP. Still to come: native packages, Bluetooth, preemption
    and protection

Preemption sat directly behind the fetcher rather than after it in spirit only:
a runaway package was a reboot, and that stops being a rare annoyance the moment
installing someone else's package is one command. Both are in, in that order,
which is why third-party package authoring can now be encouraged at all.

The rule that produced this order is the one still worth keeping: nothing that
increases the amount of code running *concurrently* lands before the thing that
contains it. That is the mistake this document exists to avoid repeating.

---

## The concurrency faults: one bug class, two windows

A run of hard faults has followed every pass that added background work. The
signatures looked unrelated — `PRECISERR` at assorted addresses, `INVSTATE`
with `pc=0`, a PC holding ASCII (`696672fe`), and most recently
`pc=0x00000001 lr=0x00020000 sp=20029B20`. They were treated as four bugs and
patched one at a time. They are one bug, and the patches were all downstream of
it.

`pc=0x00000001` is the clearest of them. Address 0 is the bootrom on both RP2040
and RP2350, so a branch to 1 lands in ROM and executes it with garbage
registers until a load faults — which is why the fault is reported as a data
abort at an address that has nothing to do with anything. The interesting event
is not the fault. It is the branch to 1: a `pop {pc}` that came back with a
value no compiler ever wrote there.

### The invariant that is broken

**A task is advertised as schedulable before its context is safely parked.**

`pick()` is careful about the task it selects — it claims `next` by setting
`TASK_RUNNING` inside the hardware spinlock, and the comment says so: *"claims
it; no other core will pick it."* That reasoning covers `next`. Nobody applied
it to `me`.

**Window A — the switch tail.** In `reschedule()`, `me` is parked inside the
lock but its stack pointer is not written until after the lock is released:

```
if (me->info.state == TASK_RUNNING) me->info.state = park_as;   // inside the lock
...
lock_hw_exit();                                 // me is now advertised READY
if (me) task_ctx_switch(&me->sp, next->sp);     // me->sp written HERE
```

Between those two lines the other core can `pick()` `me`, find it `TASK_READY`
with `AFFINITY_ANY`, mark it `TASK_RUNNING` and context-switch into `me->sp` —
which still holds the **stale** value from its previous park. That stack region
has been overwritten many times since. Restoring from it pops garbage into
`pc`, `lr` and the callee-saved registers, which is every signature above.

This needs no sleep and no unusual timing. A plain yield with something else
runnable is enough.

**Window B — the sleep spin.** When a task sleeps and nothing else is runnable
on its core, it waits out the deadline in a spin with the lock released:

```
if (me && me->info.state == TASK_SLEEPING) {
    uint32_t wake = me->wake_at_ms;
    lock_hw_exit();                                       // SLEEPING, and live
    while ((int32_t)(task_now_ms() - wake) < 0) { ... }
    lock_hw_enter();
    me->info.state = TASK_RUNNING;
```

`runnable_on()` treats a `TASK_SLEEPING` task whose deadline has passed as
runnable. From the moment the deadline expires until the lock is retaken, the
task is both advertised as runnable and physically executing on this core. The
other core can pick it up and run the same stack.

### Why it presents as "crashes when something runs in the background"

Both windows need a second core sampling them, and an `AFFINITY_ANY` task to
steal. Both are always present:

- `core1_main` calls `task_yield()` every 200 µs — roughly 5,000 trips through
  `pick()` per second, continuously, for the whole uptime.
- The network path sleeps constantly: `task_sleep_ms(2)` in the transport retry
  loops, `(10)` on the connect wait, `(20)` and `(50)` while polling a join. A
  download or a background join opens Window B hundreds of times a second.
- `wifi-join`, package tasks and job tasks are all `AFFINITY_ANY`. The shell is
  `AFFINITY_CORE0`, so it cannot itself be stolen — which matches the symptom
  exactly: the shell is fine until something else is running.

The collision is not a narrow race. Over a few seconds of background work it is
close to certain.

### Why the test suite is green

`host/task_test.cpp` hardcodes `task_core_count()` to 1, with the note *"single-
threaded host: the cross-core guard has nothing to guard."* Every host suite was
single-core by construction, so the entire class was invisible to all of them. A
green run and this bug are not in contradiction; the suites never looked.

### The fix

One mechanism closes both windows: a per-task `volatile bool live`, true while a
task's context is on a core, with `runnable_on()` refusing any task whose flag
is set. Fixing Window B alone leaves the common path open, and the next reflash
finds the same family of faults with a different address in it.

**Where it is cleared is the whole design.** "After the context is saved" is not
a point that exists in C: from the outgoing task's side, `task_ctx_switch` does
not return until that task is resumed, and by then the flag must be set again,
not cleared. There is no instant in its own control flow between *sp is stored*
and *the other core may pick me up*. The clear has to happen inside the switch:

```
void task_ctx_switch(void **save_sp, void *to_sp, volatile bool *live_out);
```

In `task_switch.S`, immediately after the `str` that records the stack pointer
and before the stacks are swapped — one site, in both the ARMv6-M and ARMv7-M
branches. Because the third argument arrives in `r2`, the scratch register
currently used to stage `sp` moves to `r3`:

```
    mov     r3, sp
    str     r3, [r0]        // *save_sp = sp
    dmb                     // sp must be visible before live is cleared
    movs    r3, #0
    strb    r3, [r2]        // *live_out = false
    mov     sp, r1          // switch stacks
```

**The `dmb` is not optional and the host harness cannot prove it.** The two
stores are in program order on one core, but ARM permits the other core to
observe them out of order — seeing `live == false` before the new `sp`, which
resurrects Window A exactly. A pthread harness on x86 has a far stronger memory
model than Cortex-M33 and will pass either way, so the barrier goes in from the
start rather than on the strength of a green test.

Doing it on the outgoing side also covers the `TASK_DONE` path's
`task_ctx_switch(&me->sp, back)` and the trampoline for free. The alternative —
having the incoming task clear its predecessor, as Linux does in
`finish_task_switch` — needs the clear at every resume point instead, and a
missed one leaves that task's flag set forever so `runnable_on` never picks it
again. That is a silent hang rather than a fault, and it looks exactly like the
fix having made things worse.

For completeness, the `!next` block has a fourth exit — the trailing `else` that
covers any other parked state. `reschedule` is only ever called with
`TASK_READY`, `TASK_SLEEPING` or `TASK_DONE`, all handled above, and
`runnable_on` accepts nothing else, so that path is unreachable and safe either
way.

**Deliberately not bundled:** the sleep spin should eventually stop being a spin
— a task that waits out its own deadline while holding a core is why Window B
exists at all, and a sleeper belongs parked with its deadline in the table. With
the flag in place the spin is *correct*, so that is a separate change for a
separate reflash. Two structural changes at once means a fault that persists
says nothing about which one was wrong, and that is precisely the loop this
section exists to end.

### Confirm before fixing

`bb_note_task` already records the running task, and `bb_previous()` is already
read at boot. The task name from the last crash decides this: `wifi-join`, a
package or a job task corroborates it. The shell alone would not — it is
`AFFINITY_CORE0` and cannot be stolen — and would mean something else is also
in play.

### Three findings that are separate, and not consequences of the above

**cyw43 is bound to one core, and the net task is not.** The build links
`pico_cyw43_arch_lwip_threadsafe_background`. Its async_context records
`core_num` at init and asserts on it in `process_under_lock`,
`low_priority_irq_handler` and `async_context_threadsafe_background_deinit`;
`async_context_threadsafe_background_execute_sync` has an explicit cross-core
branch guarded by `hard_assert`. Those asserts compile out in a release build,
so the wrong core does not fail loudly — it proceeds. `g_net_op` serialises
*tasks*, not cores, so the net task can begin a call on core 0 and finish it on
core 1. `wifi-join` should be `AFFINITY_CORE0`, which is one line and also takes
the net task out of the race above.

**Output is now a scheduling point.** `lock_acquire` yields when contended, so
every `out_*` call can switch tasks — a change introduced when output was
serialised, and one that has not been audited against its callers. The lwIP
receive callback is clean (it prints nothing). The fault path is not:
`task_stack_overflow` reports through `out_fatal`/`out_multi`, so a corrupt task
detected inside `reschedule` can yield back into the scheduler that just
detected it. The report of the damage must not re-enter the thing reporting it —
that path needs a non-yielding write.

**Two smaller things, worth a line each.** `crit_enter`/`crit_leave` index
`g_crit` by current core while locks are owned by tasks, and tasks migrate; a
task that takes a lock on one core and releases it on the other leaves the first
core's counter stuck. It is read only for `ps` output today, so it misreports
rather than breaks. And the lazy `if (!g_hw) g_hw = spin_lock_instance(...)` in
`lock_hw_enter` is itself racy on first concurrent use — two cores could claim
different locks. Almost certainly never fires, since core 0 is long past first
use before core 1 starts, but it is a free fix.

### The harness this needs

None of this is provable by the current suite, and everything here is meant to
be provable on the host. A two-core harness — two threads driving `reschedule()`
against a shared task table, with a spawned task that yields and sleeps in a
loop — reproduces both windows within seconds and fails before the fix. Adding
it matters more than the fix: it is what stops the next concurrency change from
shipping the same way.

### What landed

All of the above except the sleep re-architecture, which is deliberately held
back for its own reflash.

`host/smp_test.cpp` is the harness: two POSIX threads, a real mutex behind
`lock_hw_enter`, six `AFFINITY_ANY` tasks, yielding and sleeping for at least
three seconds and then until 10,000 rounds or 30 s. It counts how many cores believe they are running each task and fails
if that is ever more than one. Measured, with the `live` check commented out of
`runnable_on` and nothing else changed:

```
without the fix    10,787 tasks scheduled onto two cores at once
with the fix                0
```

Roughly 3,600 collisions a second, which is why this presented as "crashes a
little while after something starts in the background" rather than as a rare
race.

Two things the harness cannot prove, recorded so they are not mistaken for
tested. The `dmb` in `task_switch.S` is there on the strength of the
architecture — x86 will not reorder those two stores where Cortex-M33 will — and
the assembly itself was checked by disassembling both built images rather than
by running it:

```
str  r3, [r0]        // sp
dmb  sy
strb r3, [r2]        // live = false
mov  sp, r1          // stacks swap
```

Both branches, ARMv6-M and ARMv7-M, in that order.

Two changes came out of the same audit and are worth naming separately, because
neither is a consequence of the scheduler bug:

**Output stopped being a scheduling point.** The output lock was an `RpcLock`,
which yields when contended, so every print could switch tasks — including the
watchdog's report of a stalled task, which is emitted from inside `reschedule`
itself. It is now a non-yielding recursive lock keyed on core. Spinning is safe
here in a way it is not for the filesystem lock: nothing inside a single `out_*`
call yields, so on one core the holder always runs to completion and only the
other core can contend, for the length of one write. `out_panic_mode()` drops
the lock entirely once the system is on its way down, so a fault report cannot
hang waiting on a core that has already stopped.

**`crit_active` was disabling preemption, not just misreporting it.** The
counter was indexed by core while locks are held by tasks, and tasks migrate: one
taken on core 0 and released on core 1 decremented a counter that was never
incremented, leaving core 0 permanently "in a critical section". `preempt_decide`
reads that and returns `PREEMPT_DEFER`, so preemption on that core was off for
the rest of the boot. It is now counted per task. `cur()` gained a per-core memo
in the same change, since the critical check runs on every lock acquire and a
full-screen redraw takes the output lock hundreds of times.

## Console input has one reader, and the loader believes nothing

Two changes from the first beta pass on a board, recorded together because the same
discipline sits under both: a number or a byte that arrived from outside is not
believed until it has been checked against the thing it claims to describe.

### One task reads the wire

`intr_check` is how a long-running command notices Ctrl+C: it reads what is waiting on
the console, looks for 0x03, and sets everything else aside in a stash that the line
editor drains first. It is also what `fw_task_should_stop` calls, so every background
package that polls for a stop request was a second reader of the console. Phylax D1's
input and display tasks poll continuously.

That showed up three ways, all as lost keystrokes. A pasted line of about 130 bytes
lost characters from the middle (bytes n-129 of it, starting at the eighth, because the
stash held 127 and dropped the oldest). A block pasted behind a command that polls for
Ctrl+C lost its first lines and ran the rest. And a password typed at the login prompt
arrived with characters missing, because the login prompt neither held the console nor
read the stash. Stopping the two Nova tasks made every one of them go away.

The rule now: only the shell's task reads the wire in `intr_check`. The shell task runs
every command, a foreground package included, so a command polling for Ctrl+C still
sees it. Any other task sees the flag and its kill request, which is all it wants. The
stash is 512 bytes and, when it fills, the check stops reading and leaves the rest in
the USB buffer, which pushes back on the host; nothing is dropped to make room. The
line editor also holds the console claim while it waits for keys, and the login prompt
drains the stash as the editor does. The cost: a Ctrl+C typed behind a full stash of
type-ahead (about 500 bytes) is seen when the command ends.

Confirmed on the Pico 2 W: bursts of 100 to 300 bytes arrive intact with the Nova tasks
running, a 2,000-byte paste of forty commands ran all forty, and five consecutive
logouts and logins with the Nova tasks active entered the eight-character password
correctly every time.

### The loader and the numbers in the file

The package loader reads an ELF object somebody else built. Every number in it
(a relocation's offset, a section's size and alignment, a name's offset into the name
table, the index of the name table itself) is the package's, and the loader runs with
the OS's own privileges. Four of them were believed without being checked, and mutation
fuzzing of the loader found all four:

| Believed | What it allowed | Now |
|---|---|---|
| `r_offset` of a relocation | a write wherever it pointed; a misaligned access, which faults on the RP2040 | must lie inside its section, and be even for a Thumb instruction |
| a section-name offset, the name-table index | a read of whatever followed the table | the table is read with a NUL after it; an offset past the end is the empty string |
| a section's size and alignment, summed in 32 bits | a wrapped total, a small block, and a section filled into it at its claimed length | 16 MB ceiling, power-of-two alignment up to a page; refused as `LOAD_ERR_BAD_SECTION` |
| offset plus length in `read_exact` | the same wrap, in the read | summed in 64 bits |

The checks live in `reloc_site_ok`, `layout_add`, `names_ok` and `section_name`, one
each, used by the copy loader, the flash-slot installer's page pass and the writable-data
fixups. That last one matters most: those sites are recorded at install and applied by
`app_pic_load` with no second look, so the check at install is the whole defence.

`host/fuzz_loader_test.cpp` seeds from the packages `build.sh` produces and aims its
damage at the structures the loader walks. Every allocation has an inaccessible page on
both sides and must have been given back after each input, failure paths included. A
second part builds the exact edges (a relocation one byte past its section, an odd Thumb
offset, a name table with no final NUL, an alignment that is not a power of two). Twelve
of the thirteen removed fixes are caught; the thirteenth is defence in depth.
