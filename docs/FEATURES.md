# Features on the fly: modules, images and the variant matrix

How a board adds or removes a feature after it has been flashed, the way a desktop
OS turns features on and off: choose, restart, and the board rearranges itself. This
is the design and the record of what was measured to arrive at it. The command is
`features` (os/shell/featurescmd.cpp); the table every part reads is
`tools/features.py`.

There are two kinds of feature, and the difference decides everything else:

- A **module** is a package. Adding one installs it, removing one removes it. No new
  image, no restart. It lives in the filesystem and takes RAM only while it runs.
- A **compiled-in feature** is whole files linked into the firmware (AGENTS.md,
  "Features: what an image is built with"). Changing one means running another
  image. `features add|remove` finds that image, downloads it, and installs it at the
  next restart.

Both appear in one list, with their measured cost.

---

## Building an image with other features

Every board's standard image has everything that board has room for. `build.sh` can
leave features out (for more RAM) or add ones the standard image skips:

```
./build.sh --features                  every feature, and what it costs on each board
./build.sh pico_w --without wifi       a Pico W with no radio at all
./build.sh pico_w --with btclassic --without sd    Classic beside SSH, in microSD's room
./build.sh pico --with tabs --without sd
tools/buildconf.py                     asks which board and which features, then builds it
```

The features are `wifi` (and everything that needs the network: Bluetooth and SSH
run on the same radio), `bluetooth` (LE), `blelink` (the Bluetooth link to RPC
Studio), `btclassic`, `btaudio`, `ssh`, `tunnel` (networking for packages, which
`tailnet` needs), `sd`, `peripherals` (the NFC, iButton, sub-GHz and LoRa drivers),
`tabs`, `drivers` (`driver` and `display`), `bigslot` (Pico W only: the firmware
takes the whole flash reserve, so the board has no staged updates and no USB drive
and is updated with `rpc flash`) and `devpkgs` (the test packages). Leaving one out takes its code out of the image; its
commands stay behind to explain (`wifi` on an image without Wi-Fi says "This image was
built without Wi-Fi."), and `ver` lists what the image has.

A custom image is named for how it differs, like `rpcortex-v2-pico_w-nobt.uf2`, and the
release tool refuses to publish one. The flash layout stays the same, so a board can go from
a standard image to a custom one and back without losing its files. `update install`
always brings back the standard image.

---

## 1. What can become a module, and what must stay compiled in

A package runs as its own code, loaded at run time, on its own task or inside the
command that called it. On RP2350 it runs unprivileged under the MPU; on RP2040 it
runs privileged but is still linked against the package ABI only (`os/abi_symbols.txt`),
never against firmware internals. So a feature can be a module when it can be written
against that ABI, without interrupt handlers, without timing tighter than a task
switch, and without static state other firmware reaches into.

| Feature | Verdict | Why, with the numbers |
|---|---|---|
| Hardware scan (`driver scan`) | **Module now** (`scan`: the `hwkit` package's `pnp` command) | Pure logic over `fw_i2c_*` and `fw_gpio_*`. In the firmware it cost 4.4 KB of the Pico 2 W's slot; as the `pnp` package it was a 6.3 KB file and about 4 KB of RAM while a scan runs. It is now part of `hwkit` (with gpio, i2cscan, ws2812 and dht; `pkg upgrade` replaces `pnp` with it), and `driver scan` still finds a `pnp` package on a board that has not upgraded. Its table of chips is updated from the repository without a firmware release. |
| Display drivers (`oled`) | Module (driver packages) | Already packages: they attach to the firmware's display hub (DRIVERS.md). |
| `top`, `fetch`, `settings` | **System packages** | Commands of the OS moved out of the slot (PACKAGES.md, "System packages"): about 9 KB of every image. Listed as modules on every board, the RP2040 ones included; `features add` fetches one from this build's release (`update system install <name>`), `features remove` removes it and keeps it removed. |
| Help detail pages | Candidate (a data module) | RP2040 images leave the long descriptions out (`RPC_HELP_DETAIL=0`): 1.4 KB of packed text. As a file the full pack is about 6 KB. Worth doing when the Pico W's slot needs the 1.4 KB back; the help code would read the pack from `/os` when present. |
| `iostat` command | Not worth it | 0.8 KB, and the counters it reads (core/iostat) are shared with the tabs bar and `htop`, so they stay. |
| Tabs | **Not yet: see section 2** | Needs about 60 firmware internals; worth it only on the Pico, through a new terminal ABI. |
| Package networking (`tunnel`) | Stays compiled in | It *is* ABI (`fw_udp_*`, `fw_tun_*`, outbound `fw_tcp_connect`) wired into lwIP's callbacks and its netif list. 4 KB. |
| SSH server and client | Stays compiled in | Runs inside lwIP's receive callbacks, on top of mbedTLS and the SSH core, and its sessions are shell tasks with their own terminals. 31 to 34 KB. A package cannot own lwIP callbacks or create login sessions. |
| microSD | Stays compiled in, for now | The card is a filesystem root the firmware mounts (`/sd`), read by `ls`, `cp` and packages. As a `storage` driver (DRIVERS.md) it needs the mount to become a hub first: v2.1. 12 to 14 KB. |
| Add-on drivers (`peripherals`: NFC, iButton, sub-GHz, LoRa) | Candidates for driver packages | Plain SPI, I2C and 1-Wire code. Packages call `fw_nfc_*` directly (Phylax D1 does, in v2.1), so NFC moves when they can use a driver instead. 14 to 15 KB. |
| Wi-Fi (cyw43 driver, lwIP, mbedTLS) | Stays compiled in | The radio driver runs from an interrupt and a background worker on the core that started it; lwIP's timers and pools are static and shared by every network user; mbedTLS's verified roots are a table in flash. 516 KB of flash and 99 KB of RAM on a Pico 2 W. |
| Bluetooth (btstack) | Stays compiled in | Its run loop is driven by the cyw43 interrupt path and keeps static state (the HCI transport, the key store in RAM: core/btbank.c). 138 KB and 19 KB of RAM on a Pico 2 W. |

The radio stacks are the bulk of every W image, and they are exactly the part that
cannot move: interrupt handlers, timing measured in microseconds, static state, and
in the cyw43 case a hard rule that only the core that initialised the chip may touch
it (ARCHITECTURE.md). That is why the image-switching half of this design exists.

---

## 2. Tabs as a module: measured, and not yet

Tabs is what a Pico or Pico W user would most like to add without reflashing, since
neither standard image has it. The numbers:

| | Pico (RP2040) | Pico W (RP2040) |
|---|---|---|
| Slot left in the standard image (build 887) | 12 KB | 11 KB |
| Adding tabs to the firmware | +19 KB: does not fit | +18 KB: does not fit |
| `--with tabs --without sd` | fits, about 7 KB left | fits, about 7 KB left |
| As a package: code in RAM (RP2040 has no flash slot for packages) | about 18 KB | about 18 KB |
| Per tab at 80x24: 8 KB stack, 3.6 KB screen, 0.6 KB else | 12.4 KB | 12.4 KB |
| Free heap in a soak at v2.0.838 (largest block) | 107 KB (80 KB) | 40 KB (37 KB), Wi-Fi up |

On the Pico W, a tabs package with two tabs would want about 43 KB, more than the
board has free with Wi-Fi up; tabs keeps 12 KB in reserve and would refuse even the
first. On the Pico it fits comfortably.

The blocker is the interface, not the bytes. `arm-none-eabi-nm -u` over tabs.cpp,
vterm, tabbar and scrollback lists about 60 firmware functions that are not package
ABI: `line_edit`, `session_attach`, `out_capture_begin_term`, `task_spawn`,
`intr_domain_new`, `sudo_grace_forget`, `heap_mh_*` and others. Exporting those would
freeze the shell's internals into the append-only ABI. The design that would work is
a small terminal interface instead:

- `fw_pty_open(cols, rows)` starts a shell task attached to the caller's session, with
  its own interrupt domain and sudo grace, whose keys come from a ring and whose output
  goes to another ring;
- `fw_pty_write`, `fw_pty_read`, `fw_pty_resize`, `fw_pty_close`;
- and the console divert tabs already uses, so other tasks' log lines do not scribble
  over the bar.

That is six calls and about 2 KB of firmware (most of it moved out of tabs.cpp), and
it is useful beyond tabs: a web terminal in `httpd` is the same thing. vterm, tabbar,
scrollback and the multiplexer then build into a `tabs` package from the same sources.
With it, tabs becomes a module on the Pico and Pico W and stays compiled in on the
RP2350 boards (where it costs 17 to 19 KB of a slot that has the room). It is the next
step, not part of this one.

---

## 3. Changing a compiled-in feature

```
sudo features add btclassic       (or: remove bluetooth, add tabs, ...)
sudo reboot
```

1. **The set.** The device works out the features wanted: what a feature needs comes
   with it (Bluetooth audio brings Classic), what needs it goes with it (no Wi-Fi: no
   Bluetooth, SSH or tunnel). core/featset.cpp does this from the table every build
   writes into the firmware (`featuretab.inc`, generated by `features.py` at configure
   time).
2. **The image.** It reads the release's list of images for this board
   (`images-<board>.json`, below) and picks the one with exactly that set, or failing
   that the one with the fewest features beyond it, never one that holds something
   being removed. An image's name is its set (`btc-nosd`: Classic, no microSD), so the
   list needs no other field. With nothing suitable published, it prints the
   `./build.sh` command that builds the exact image, and the `rpc flash` line.
3. **Staging.** The image is downloaded to `/os/update.bin` and checked against the
   SHA-256 in the signed list. `Update.Pending` notes it. Nothing else changes yet;
   `sudo features cancel` forgets it. This always goes through the filesystem, so a
   Pico 2 W with little free space says there is no room; `update install` streams
   into the idle partition in that case, but `features add|remove` does not yet
   (CHANGELOG, Known issues), and `rpc flash` of the image works.
4. **The restart.** `reboot` writes it: on RP2350 into the other A/B partition, then
   restarts into it; on RP2040 staged and copied over the firmware. Both are the path
   `update install` has always used (update.cpp), with the same checks before anything
   is erased: the staged copy against the file, the chip, and the board the image names.
5. **After.** The boot report says which image is now running and what it has. The
   flash layout does not depend on the features (AGENTS.md), so every file and setting
   stays where it was. Settings for a feature that went (the SSH server's) stay in the
   registry, unused, and are there again if it comes back.

**Try before you buy.** On RP2350 an image of a later build than the running one goes
into the other partition and the board restarts normally: the boot ROM takes the
higher version and the running firmware stays in the partition it was in, recorded,
so `update rollback` and the recovery ladder can go back to it. An image of the *same*
build (the usual case for `features add` on an up-to-date board) has the same
IMAGE_DEF version, so the boot ROM would not prefer it on a normal restart; it is
started with a flash-update boot, and the boot ROM erases the first sector of the
partition it left (RP2350 datasheet 5.1.16). That sector is saved to
`/os/ab_sector.bin` before the restart, beside the usual record of the running
firmware's length and SHA-256. `update rollback` and the ladder's second rung write it
back, check the whole partition against the record, and only then restart into it
(core/abkeep.h). A partition written over since, or a first sector that is no longer
blank, is refused as before.

On RP2040 an image of any build is written over the running one. With
`Update.Keep_Rollback` set, the running firmware is saved first and the ladder can
restore it.

**The RP2040 boards and the ESP32-S3 change images from a computer.** Their slots cannot spare the
5 KB the switching takes (reading `images-<board>.json`, the pick, staging for the
reboot), so it is compiled out there (`RPC_FEATURE_SWITCH=0`, plain `if`s on the
define). `features` on a Pico or Pico W lists what the image has and what each feature
costs, and `add`, `remove` and `available` say to build with `./build.sh <board>
--with|--without <name>` or take the release's `<board>-<variant>.uf2`, then `rpc flash`.
The dependency solving and the choice of image belong on the computer: an `rpc features
add|remove` in RPC Studio that reads the same `images-<board>.json` (or builds the exact
image) is the next step there. Every published RP2040 variant is in `latest.json`
(`LATEST_VARIANTS`), which is what `update` on those boards reads, so a board on a
variant stays on it.

**The Pico W cannot download an image at all.** Its 384 KB filesystem cannot hold an
830 KB image, so the code that would download one is left out of its firmware
(`RPC_OTA_IMAGES=0`, about 3 KB of its slot), and `update install` there says to
`rpc flash` the `.uf2`.

**ESP32-S3.** It updates over the air but does not switch images itself
(`RPC_FEATURE_SWITCH=0`): as on the RP2040 boards, `features add|remove` says how to
build the image on a computer, and `features` lists what its image has, with the sizes
measured for it.

---

## 4. The variant matrix

A board can have every combination of its features that keeps their requirements:

| Board | Possible sets | Fit the slot (estimate) |
|---|---|---|
| pico2_w | 544 | most |
| pico_w | 544 | few: 9 KB of slot left (build 1088), and Classic, tabs, the add-on drivers and the drivers hub each need more |
| pico2 | 32 | all |
| pico | 32 | a handful |
| esp32s3 | 10 | all (a 3.9 MB partition) |

Publishing all of them is out of the question:

- **Build time.** Measured on a 12-core machine: the four standard images build cold in
  90 s, a variant in 12 to 41 s. A whole release as published now (four standard images
  and four variants) built in 320 s for the first image with the host suites (about
  230 s of it is the suites) and 149 s for the other seven, about eight minutes.
  `release.py` used to run the host suites once per image, which alone would have been
  half an hour; it now runs them with the first build only. The whole matrix would be
  about nine hours.
- **Size.** Each image is published as a `.bin` (for updates) and a `.uf2` (for
  flashing): 3 MB for a Pico 2 W, 2.5 MB for a Pico W, 1.5 MB for a Pico 2, 1.1 MB for a
  Pico. The whole matrix would be over a gigabyte per release. The repository keeps every
  release's images in its history; consecutive builds of one board delta well (62
  releases of images are a 20 MB pack), but a variant against its standard image deltas
  less well than a build against the one before it.
- **The list the board reads.** Firmware already released reads at most 4095 bytes of
  `latest.json`, about nine entries. That list must stay small for those boards.

So a release publishes:

1. **Every standard image**, in `latest.json`, as now.
2. **A short list of variants** (`tools/release.py`, `VARIANTS`), chosen for what people
   actually ask for, each listed in its board's own `images-<board>.json` (signed like
   `latest.json`, with copies under `stable/` for a milestone). `LATEST_VARIANTS` names
   the few also kept in `latest.json` for firmware from before the per-board lists
   and for the RP2040 boards, which do not read their own list (today `pico_w`
   `btc-nosd` and `nobt`, and `pico` `nosd-drv`). A variant only in its board's list is committed as its
   `.bin`; its `.uf2` goes on the GitHub release only. `release.py` refuses a release
   whose `latest.json` would exceed 4095 bytes or whose board list would exceed 8191.
3. **Everything else is built for the board that wants it**, on a computer. The device
   prints the exact `./build.sh` arguments. The next step is RPC Studio doing that
   itself: `rpc image --with tabs --without sd` builds the image from a checkout (or
   asks a build service for it, keyed by board, build and feature set, so two people
   asking for the same set get the same cached file), then `rpc flash`es it. A CI job
   (GitHub Actions `workflow_dispatch` with the board and the set) is the build service
   that needs no new infrastructure: about 30 s of build per request after the SDK cache
   is warm.

The variants worth publishing, from the measurements, and all seven published (each still
has to fit when it is built at release time; `release.py` checks):

| Board | Variant | What it is for | Cost |
|---|---|---|---|
| pico_w | `btc-nosd` | Bluetooth Classic scans beside SSH | Classic +15 KB, microSD -14 KB |
| pico_w | `nobt` | 14 KB more heap on a 98 KB-heap board, for packages and TLS | -87 KB flash |
| pico2_w | `nobt` | a Wi-Fi-only board with 19 KB more RAM | -138 KB flash |
| pico | `nosd-drv` | the display hub and drivers on a Pico | drivers +8 KB, microSD -14 KB |
| pico2_w | `nobta-drv` | the display hub and drivers, in no standard image yet | +8 KB, Bluetooth audio -34 KB |
| pico2_w | `nobtc` | BLE without Bluetooth Classic and the audio player behind it | 5 KB more heap, -50 KB flash |
| pico2 | `noperiph-drv` | the same on a Pico 2 | +8 KB, add-on drivers -15 KB |

Each is a few seconds of `features add` for a person, and a few megabytes and about
30 seconds for a release. Measured in a dry run of `release.py cut`: the images committed
per release go from 11.0 MB to 13.0 MB (the three new variants' `.bin` files only), and the
GitHub release carries 17.1 MB (every image as `.bin` and `.uf2`). `latest.json` has eight
entries (the five standard images and the three above); `images-pico_w.json` has three
images, `images-pico.json` two.

What this work costs in each standard image's slot, measured with the multiarch and
autoswap work under it (slot left without this work, then with it, as `build.sh` reports
it):

| Board | Without | With | Where it goes |
|---|---|---|---|
| Pico | 6.1 KB | 5.1 KB | the size table and the `features` list; the `display`/`driver` stand-ins and their seven ABI entries |
| Pico W | 4.5 KB | 5.7 KB | the same, less the image downloads it could never do (`RPC_OTA_IMAGES=0`, about 3 KB) |
| Pico 2 | 16.2 KB | 8.8 KB | image switching (images lists, the pick, the change pending for the reboot) and the size table, about 7 KB |
| Pico 2 W | 11.7 KB | 3.2 KB | the same, about 8.5 KB |

The `drivers` feature (the display hub, `display`, `driver`, 8 KB) is in no standard
image: with it the Pico 2 W image was 4.5 KB over its partition. A release publishes it as `pico2_w-nobta-drv` and `pico2-noperiph-drv`: beside everything else it is over the Pico 2 W's partition and leaves the Pico 2 under 1 KB.

Both RP2040 boards now keep more than the 8 KB they should (build 1088: Pico 11 KB,
Pico W 9 KB), after the cold code went to `-Os` and the patched TLS sources kept that
setting.

---

## 5. What the device shows

```
> features                       (a Pico 2 running the image without tabs; the shape as of
                                  v2.0.971, the figures from build 903)
  Image notabs (pico2). Each feature's cost:
                      flash    RAM
  sd           in     13 KB   2 KB  microSD
  peripherals  in     15 KB      -  Add-on drivers
  tabs         out    19 KB      -  Tabs
  drivers      in      8 KB   2 KB  Drivers
  devpkgs      out        -      -  Development packages (too big here)
  scan         out     6 KB   4 KB  Hardware scan (module)
  Measured at build 894 (e1b89b00); a figure includes what needs it.
```

- Current firmware adds a line after the first with the whole flash use, for RPC
  Studio's image view as well as a person: `Firmware <n> KB of a <m> KB slot (<k> KB
  free); files <f> KB.`
- **Flash** is what the feature costs in this board's image: for one the standard image
  has, the standard image minus the image without it; for one it does not, the image
  with it minus the standard one. **RAM** is the static RAM (`.data`, `.bss` and the
  other RAM sections), which comes out of the heap. A feature's figure includes what goes
  with it, so Wi-Fi's includes Bluetooth, SSH and the tunnel.
- The figures come from `tools/features.py measure`, which builds every variant (each
  feature left out on its own where the standard image has it, added on its own where it
  does not, and the published combinations) and records them in
  `tools/feature-sizes.json`. Every build writes its board's rows into the firmware, with
  the build they were measured at. They describe that build, not the running one: an
  image cannot contain its own measurement. `measure` takes about half an hour cold.
- For a module, flash is the package file and RAM is what it takes while it runs. The
  system packages (`top`, `fetch`, `settings`) are listed as modules on every board.
- `features available` lists what the release offers this board: each image with what it
  adds (`+`) and leaves out (`-`) against the running one, and the modules.
- The ESP32-S3 gets the same list, measured against its own 3.9 MB app partition. Its
  static RAM includes the instruction RAM, which comes out of the same internal SRAM as
  the heap.

---

## 6. Formats

`images-<board>.json` is the package-index format `latest.json` already uses, read by the
same scanner (core/repoindex.cpp):

```json
{"name": "RPCortex images for pico_w", "format": 2, "maintainer": "dash1101",
 "packages": [
  {"name": "pico_w", "ver": "2.0.900", "size": 841044, "sha256": "...", "url": "..."},
  {"name": "pico_w-btc-nosd", "ver": "2.0.900", ...},
  {"name": "pico_w-nobt", "ver": "2.0.900", ...}
 ]}
```

A module could be listed there too (`"kind": "module"`); today the modules are ordinary
packages in the package repository, and `features add <module>` runs `pkg install`.

Firmware without per-board lists ignores them. Firmware with them reads
`images-<board>.json` first and falls back to `latest.json` when a release has none (a
404), so it also works against releases from before them.
