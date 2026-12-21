<p align="center">
  <a href="https://github.com/dash1101/RPCortex"><img src="RPCortex.png" alt="RPCortex"></a>
</p>

<p align="center">
  <a href="https://github.com/dash1101/RPCortex/releases/latest"><img src="https://img.shields.io/github/v/release/dash1101/RPCortex?label=Stable&color=2dd4be"></a>
  <a href="https://github.com/dash1101/RPCortex/releases"><img src="https://img.shields.io/github/v/release/dash1101/RPCortex?include_prereleases&label=Latest%20build&color=64748b"></a>
  <a href="https://github.com/dash1101/RPCortex/blob/main/LICENSE"><img src="https://img.shields.io/badge/license-RPCortex-fb923c"></a>
  <a href="https://rpc.phylaxlabs.app"><img src="https://img.shields.io/badge/docs-rpc.phylaxlabs.app-2dd4be"></a>
  <a href="https://discord.gg/hcEWwSNDBa"><img src="https://img.shields.io/badge/chat-Discord-5865F2"></a>
</p>

<p align="center">
  <a href="https://github.com/dash1101/RPCortex">RPCortex</a> ·
  <a href="https://github.com/dash1101/rpcortex-studio">RPCortex Studio</a> ·
  <a href="https://github.com/dash1101/RPCortex-repo">RPCortex-repo</a> ·
  <a href="https://rpc.phylaxlabs.app">rpc.phylaxlabs.app</a>
</p>

# RPCortex Vela II

RPCortex is an operating system for small, cheap boards: the Raspberry Pi Picos and
the ESP32-S3. It's written in C++ and runs straight on the chip, with no Linux
underneath. It puts a real shell, user accounts and a filesystem on a board that
costs a few dollars, and it installs packages while it runs. On the wireless boards
it joins Wi-Fi and speaks HTTPS and SSH, and most boards update themselves over the
air.

Vela II is the second generation. It replaces
[RPCortex v1](https://github.com/dash1101/RPCortex-OS), which ran on MicroPython.
The shell and commands will feel familiar, and `.rps` scripts carry over unchanged.

**Contents:** [Pick a board](#pick-a-board) ·
[Put it on the board](#put-it-on-the-board) · [First steps](#first-steps) ·
[What it does](#what-it-does) · [Tools for the computer](#tools-for-the-computer) ·
[Building from source](#building-from-source) · [Where to read more](#where-to-read-more) ·
[Reporting problems](#reporting-problems)

## Pick a board

| Board | Chip | RAM | Flash | Filesystem | Radio |
|---|---|---|---|---|---|
| **Pico 2 W** (recommended) | RP2350 | 520 KB | 4 MB | 1792 KB | Wi-Fi, Bluetooth |
| Pico 2 | RP2350 | 520 KB | 4 MB | 2816 KB | none |
| Pico W | RP2040 | 264 KB | 2 MB | 384 KB | Wi-Fi, Bluetooth |
| Pico | RP2040 | 264 KB | 2 MB | 1280 KB | none |
| ESP32-S3 (N16R8) | ESP32-S3 | 512 KB + 8 MB PSRAM | 16 MB | 8 MB | Wi-Fi |

<!-- ESP32-S3 row, notes and install steps: from ESP32.md as of 2026-12-09. -->

- **The Pico 2 W** is the main target and has had the most testing. It has the most
  memory of the Picos, the radio, and the RP2350's memory protection, which runs
  each package in a sandbox.
- **The Pico 2** is the same without the radio. It can still reach the network
  through the computer it's plugged into (see [Tools for the computer](#tools-for-the-computer)).
- **The Pico W and Pico** work, with less room. Packages run with the OS's own
  privileges there, so a bad one can stop the whole board, and the Pico W is the
  tightest of all: HTTPS alone needs about 45 KB of its RAM.
- **The ESP32-S3** (16 MB flash, 8 MB PSRAM) runs the shell, files, accounts,
  Wi-Fi, HTTPS, SSH, WebAssembly apps, tabs and swap, and updates itself over the air
  with a rollback. Packages install there as WebAssembly builds (eight from the
  repository so far, among them calc, greet and gzip). Bluetooth, the microSD card,
  native packages, the USB drive and keyboard, `pulse`, `power` and the network bridge
  aren't there yet, and their commands say so. [ESP32.md](ESP32.md) has the details.

## Put it on the board

The easiest way is [rpc.phylaxlabs.app/get](https://rpc.phylaxlabs.app/get), which picks
the right file for the board, or the [browser flasher](https://rpc.phylaxlabs.app/flash)
(Chrome, Edge or Opera), which puts it on over USB from the page. By hand:

**A Pico:**

1. Download the `.uf2` for the board from the
   [releases page](https://github.com/dash1101/RPCortex/releases)
   (`rpcortex-<version>-pico2_w.uf2` for a Pico 2 W, and so on).
2. Hold the BOOTSEL button while plugging the board in. It shows up as a USB drive.
3. Copy the `.uf2` onto that drive. The board restarts into RPCortex.

The plain file for each board is the standard image, and the one to pick. The others
are variants, named for how they differ:

| In the name | Means |
|---|---|
| `nobt` | without Bluetooth, for more free RAM |
| `btc` | with Bluetooth Classic (`bt scan classic`) |
| `nobtc` | without Bluetooth Classic or the audio player; Bluetooth LE stays |
| `nobta` | without the Bluetooth audio player (`btaudio`) |
| `nosd` | without the microSD driver |
| `noperiph` | without the add-on drivers (NFC, iButton, sub-GHz, LoRa) |
| `drv` | with drivers and the display (`driver`, `display`) |

So `rpcortex-<version>-pico_w-btc-nosd.uf2` is a Pico W image with Bluetooth Classic and
without microSD. A board can move between them and keep its files.

**An ESP32-S3:** download `rpcortex-<version>-esp32s3.factory.bin` from the releases
page (the whole flash: bootloader, partition table and the OS) and write it at offset 0
with [RPCortex Studio](https://github.com/dash1101/rpcortex-studio)
(`rpc --port <port> flash rpcortex-<version>-esp32s3.factory.bin`), which saves a backup
of the board's flash first, or with esptool
(`esptool --chip esp32s3 --after watchdog-reset write-flash 0 <that file>`).
The plain `rpcortex-<version>-esp32s3.bin` is the OS alone, for updates; written at
offset 0 it does not start. [ESP32.md](ESP32.md) covers the build and the ports.

RPCortex Studio can flash a Pico too (`rpc flash`), and keeps the files on the board
when it does.

## First steps

Open the board's serial port in any terminal (PuTTY, `screen`, `minicom`, or
`rpc tui`) at 115200 baud. On an ESP32-S3 either USB port works: its USB-serial chip or
its own USB.

The first start asks five things, all of which can be changed later: a root
password, the owner's name, a device name, Wi-Fi (on boards with a radio) and the
time zone. Then there's a prompt:

```
root@vela:/>
```

A few things worth trying first:

| Command | What it does |
|---|---|
| `help` | The topics. `help <command>` shows one command in full; any other word searches (`help paging` finds `swap`). |
| `sysinfo` | The version, board, clock, memory and storage at a glance. |
| `wifi scan`, then `wifi connect <name>` | Join a network; it asks for the password and remembers it. |
| `pkg search` | What's in the package repository. |
| `sudo pkg install greet` | Install a package; its command (`greet`) works right away. |
| `update check` | Is there a newer release? `sudo update install` puts it on (on a Pico W, whose filesystem is too small for an image, flash the new `.uf2` instead). |
| `update channel` | Which releases the board follows: `stable` (finished milestones) or `rolling` (every build, betas too). `sudo update channel stable` picks one. |
| `tabs` | Several shells in one terminal. Ctrl+B ? lists the keys. |

Anything that changes the system (packages, accounts, firmware, what starts at boot)
needs `sudo` and the password. [PERMISSIONS.md](PERMISSIONS.md) explains who can do what.

If a board stops starting properly, it recovers on its own: after two starts in a row
that never reach a shell, the third comes up without packages or services, and if that
fails too, the fourth goes back to the previous firmware where one is kept (the other
partition on a Pico 2, Pico 2 W or ESP32-S3, a saved copy on a Pico). Files that still
mount are never deleted. `help recovery` lists the tools for doing it by hand.

## What it does

- **A shell that behaves like one.** Pipes, `&&`, `;`, redirection, history, Tab
  completion, aliases, scripts, and Ctrl+C that stops whatever is running.
- **Accounts.** Salted password hashes, admin and guest roles, system files that
  ordinary accounts can't read or change, and `sudo` for anything that changes the
  system.
- **Packages at run time.** `pkg install` fetches one from the repository and its
  commands are live straight away. On the Pico 2 and Pico 2 W each package runs in a
  sandbox, so one that crashes takes down its own command and nothing else.
  WebAssembly apps run on every board but the Pico W.
- **Both cores.** Background jobs (`bg`), services, timed tasks, `ps`, `top` and
  `kill`. A task that stops yielding is asked to stop after 3 seconds and ended
  after 6, so a stuck command costs that command and not the board.
- **Tabs.** `tabs` puts several shells in one terminal (the USB console or an SSH
  login), with a bar showing the time, CPU, memory, free space and disk activity.
- **Networking on the wireless boards.** Wi-Fi, HTTPS with verified certificates,
  `curl`, `wget`, NTP, Bluetooth LE, and on the Pico 2 W Bluetooth Classic too (it can
  play a WAV to a Bluetooth speaker). The `tailnet` package puts a Pico 2 W on a
  Tailscale network.
- **SSH.** `sudo ssh server on`, then `ssh root@<device>` from a computer on the same
  network; `ssh` on the device reaches other machines. Off until turned on.
  [SSH.md](SSH.md) has the details.
- **Files.** littlefs on the onboard flash, a USB drive mode (`download`) for moving
  files by drag and drop, and a microSD card on SPI (`sd`). On a Pico 2 or Pico 2 W
  `download` asks before it uses the partition that holds the rollback copy; `-y`
  skips the question.
- **One switch for every network.** `sudo network off` stops Wi-Fi, Bluetooth, SSH
  and the computer's connection over USB, across restarts; only the board's own USB
  console can turn it back on.
- **Updates and recovery.** `update` installs new firmware over the air (on the
  Pico, through the computer it's plugged into), checked against a signed release
  list, and can roll it back. On a Pico 2 or Pico 2 W a full filesystem does not stop
  it: the download then goes straight into the partition that is not running. The
  Pico W is updated by flashing a `.uf2`. A boot that keeps failing works through a
  recovery ladder by itself, and never deletes files that still mount.

### What each board has

| | Pico | Pico W | Pico 2 | Pico 2 W | ESP32-S3 |
|---|---|---|---|---|---|
| Shell, accounts, sudo, packages, scripts, jobs | yes | yes | yes | yes | yes (WebAssembly builds of packages only) |
| RPC Studio over USB, and the network bridge | yes | yes | yes | yes | RPC Studio; no bridge yet |
| SSH to it through the computer it's plugged into (`rpc gateway`) | yes | yes | yes | yes | not tried yet |
| microSD (`sd`), swap (`swap`), `network off` | yes | yes | yes | yes | swap, `network off` |
| Wi-Fi, HTTPS and an SSH server of its own | | yes | | yes | yes |
| `tailnet`: on a Tailscale network | | no (too little memory) | | yes | no (not built for it) |
| Bluetooth LE: scans, the link to RPC Studio | | yes | | yes | not yet |
| Bluetooth Classic (`bt scan classic`) | | variant image | | yes | no (the S3 has none) |
| Bluetooth audio to a speaker (`btaudio`) | | custom image | | yes | no |
| Add-on drivers: NFC, iButton, sub-GHz, LoRa | custom image | custom image | yes | yes | not yet |
| `tabs` | custom image | custom image | yes | yes | yes |
| `driver` and `display`: one display for every program | variant image | custom image | variant image | variant image | not yet |
| Packages sandboxed by the memory protection unit | | | yes | yes | |
| Large packages run from flash | | | yes | yes | |
| A/B firmware slots: an update is tried before it is kept | | | yes | yes | yes (rollback by the bootloader) |

The last three rows are hardware the RP2040 doesn't have. On the RP2040 boards the
firmware slot is too small for everything at once, so some features need a custom
image or one of the release's variant images. On the board, `features` lists every
feature with what it costs there, and on the Pico 2 and Pico 2 W
`sudo features add <name>` switches to the published image that has it, keeping
files and settings. [docs/FEATURES.md](docs/FEATURES.md) explains how that works.

## Tools for the computer

[RPCortex Studio](https://github.com/dash1101/rpcortex-studio) is the companion
program for Linux, macOS and Windows: a full-screen app for the device (`rpc tui`), the
`rpc` command-line tool and a desktop app. There's also a browser version at
[rpc.phylaxlabs.app/studio](https://rpc.phylaxlabs.app/studio). They run commands, move
files both ways, install packages and flash firmware, over the board's USB serial port
(the protocol is in [LINK.md](LINK.md)).

A board with no network of its own can borrow the computer's while one of them is
attached: `sudo pkg install greet`, `update check` and `wget` then fetch through the
computer.

## Building from source

On Linux, with CMake, the Arm GNU toolchain (`arm-none-eabi-gcc`), Python 3, g++ and
`patch`:

```
git clone --depth 1 --branch 2.3.0 --recurse-submodules --shallow-submodules https://github.com/raspberrypi/pico-sdk.git sdk
git clone --depth 1 --branch v2.11.1 https://github.com/littlefs-project/littlefs.git littlefs
./build.sh            # the four Picos, into out/
./build.sh pico2_w    # just one
./build.sh esp32s3    # the ESP32-S3 (needs ESP-IDF set up as well)
```

The host test suites run at the end of every build, and an image that has outgrown its
board's firmware slot fails the build. littlefs is pinned to v2.11 so the on-disk
format stays the one v1 uses. `emu/` boots the Pico image under Renode with no board
attached.

### Building with other features

Every board's standard image has everything that board has room for. `build.sh` can
leave features out (for more RAM) or add ones the standard image skips:

```
./build.sh --features                  every feature, and what it costs on each board
./build.sh pico_w --without wifi       a Pico W with no radio at all
tools/buildconf.py                     asks which board and which features, then builds it
```

[docs/FEATURES.md](docs/FEATURES.md), "Building an image with other features", lists
them and says what a custom image can and can't do.

## Writing packages

A package is a small C++ program, built on a PC and installed with `pkg`. It adds shell
commands and can run tasks, draw on the terminal and reach the hardware through the OS.
A package can also be a WebAssembly app, written in C or Rust, which runs unchanged on
every board that has the runtime. [PACKAGES.md](PACKAGES.md) starts from the smallest
working example.

## Where to read more

| To find out... | Read |
|---|---|
| how to write, build and publish a package, and what the API offers | [PACKAGES.md](PACKAGES.md) |
| WebAssembly apps in C or Rust | [wasm-sdk/README.md](wasm-sdk/README.md) |
| who can do what, how sudo works, and what to do about a forgotten password | [PERMISSIONS.md](PERMISSIONS.md) |
| logging in over the network, keys, and what SSH supports | [SSH.md](SSH.md) |
| the protocol RPC Studio speaks over USB, SSH and Bluetooth | [LINK.md](LINK.md) |
| changing features on a running board, and the release's variant images | [docs/FEATURES.md](docs/FEATURES.md) |
| drivers, the display, and `driver scan` | [docs/DRIVERS.md](docs/DRIVERS.md) |
| the ESP32-S3 port | [ESP32.md](ESP32.md) |
| why the scheduler, sandbox, memory and networking work the way they do | [ARCHITECTURE.md](ARCHITECTURE.md) |
| what is tested without a board, and what needs one | [TESTING.md](TESTING.md) |
| version numbers, update channels and how a release is cut | [RELEASING.md](RELEASING.md) |
| the rules for changing the code | [AGENTS.md](AGENTS.md) |
| what changed in each release, and the known issues | [CHANGELOG.md](CHANGELOG.md) |
| the emulator, and what it can't model | [emu/README.md](emu/README.md) |

On the device itself, `help` covers every command.

## Reporting problems

Something wrong, or an idea? [Open an issue](https://github.com/dash1101/RPCortex/issues/new/choose):
the forms ask for the board, the version (`ver`) and what `logdump` says. A security
problem goes privately, as [SECURITY.md](SECURITY.md) explains. Changes are welcome;
[CONTRIBUTING.md](CONTRIBUTING.md) has how. For questions and chat, there's the
[Discord](https://discord.gg/hcEWwSNDBa).

## License

The RPCortex License. The source is public to read and learn from; anything else
needs written permission. See [LICENSE](LICENSE).

Built by [dash1101](https://github.com/dash1101) ·
[rpc.phylaxlabs.app](https://rpc.phylaxlabs.app) ·
[Discord](https://discord.gg/hcEWwSNDBa)

<sub>An LLM was used to assist development and cut down on time. The design and the
decisions are dash1101's, and changes are tested on real hardware before they ship.</sub>
