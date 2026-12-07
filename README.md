<p align="center">
  <a href="https://github.com/dash1101/RPCortex"><img src="RPCortex.png" alt="RPCortex"></a>
</p>

<p align="center">
  <a href="https://github.com/dash1101/RPCortex/releases"><img src="https://img.shields.io/github/v/release/dash1101/RPCortex?include_prereleases&label=Latest%20Release&color=2dd4be"></a>
  <a href="https://github.com/dash1101/RPCortex/blob/main/LICENSE"><img src="https://img.shields.io/badge/license-RPCortex-fb923c"></a>
  <a href="https://rpc.novalabs.app"><img src="https://img.shields.io/badge/docs-rpc.novalabs.app-2dd4be"></a>
  <a href="https://discord.gg/hcEWwSNDBa"><img src="https://img.shields.io/badge/chat-Discord-5865F2"></a>
</p>

# RPCortex Vela II

RPCortex is an operating system for the Raspberry Pi Pico boards, written in C++
and running straight on the chip. It puts a real shell, user accounts and a
filesystem on a microcontroller that costs a few dollars, and it loads packages
while it runs. On the wireless boards it joins Wi-Fi, speaks HTTPS and Bluetooth,
and updates itself over the air. When a boot keeps failing, it works through a
recovery ladder on its own. On the RP2350 boards packages run in a sandbox, so a
package that crashes takes down its own command and nothing else.

Vela II is the second generation. It replaces
[RPCortex v1](https://github.com/dash1101/RPCortex-OS), which ran on MicroPython.
The shell and commands will feel familiar, and `.rps` scripts carry over
unchanged. It's in beta and still changing from one release to the next.

## Highlights

- **A shell that behaves like one.** Pipes, `&&`, `;`, redirection, history, Tab
  completion, and Ctrl+C that stops whatever is running.
- **Accounts.** Salted SHA-256 passwords, admin and guest roles, system files
  that ordinary accounts can't read or change, and `sudo` for anything that
  changes the system: packages, accounts, firmware, what starts at boot. See
  [PERMISSIONS.md](PERMISSIONS.md).
- **Packages at run time.** `pkg install` fetches one from the package repository
  and its commands are live straight away. On the RP2350 each package runs
  unprivileged behind the memory protection unit, and a big one can run from
  flash to save RAM.
- **Both cores.** Background jobs, supervised services, a scheduler, `ps` and
  `kill`. A runaway task gets preempted after 250 ms.
- **Tabs.** `tabs` puts several shells in one terminal, the USB console or an SSH
  login, with a bar along the top: the tabs, and the time, CPU, memory, free space
  and disk activity. Ctrl+B c opens one, Alt+1..9 switches, Ctrl+B ? lists the rest.
  Each tab keeps its own history, which the mouse wheel or Ctrl+B [ scrolls back through.
  `iostat` shows the disk activity on its own: how busy the flash and the card
  were over the last second, and how much was read and written.
- **Networking on the W boards.** Wi-Fi, HTTPS with verified certificates, `curl`,
  NTP, Bluetooth LE, and on the Pico 2 W Bluetooth Classic too (it can play a WAV to a
  Bluetooth speaker).
- **SSH on the W boards.** `sudo ssh server on`, then `ssh root@<device>` from a
  computer on the same network; `ssh` on the device reaches other machines. Off
  until it's turned on. [SSH.md](SSH.md) has the details.
- **Files.** littlefs on the onboard flash, a USB drive mode (`download`) for
  moving files by drag and drop, and a microSD card on SPI on every board (`sd`).
- **One switch for every network.** `sudo network off` stops Wi-Fi, Bluetooth, SSH and
  the computer's connection over USB, across restarts; only the board's own USB
  console can turn it back on.
- **Updates and recovery.** `update` installs new firmware over the air and can
  roll it back. After three failed boots the device tries the cheapest fix first
  (start without packages or services), then the previous firmware. It never
  deletes files that mount; a filesystem that will not mount is rebuilt.

## Boards and requirements

| Board | Chip | RAM | Heap | Flash | Filesystem | Radio |
|---|---|---|---|---|---|---|
| **Pico 2 W** | RP2350 | 520 KB | 323 KB | 4 MB | 1792 KB | Wi-Fi, Bluetooth |
| Pico 2 | RP2350 | 520 KB | 416 KB | 4 MB | 2816 KB | none |
| Pico W | RP2040 | 264 KB | 96 KB | 2 MB | 384 KB | Wi-Fi, Bluetooth |
| Pico | RP2040 | 264 KB | 167 KB | 2 MB | 1280 KB | none |

Heap is the RAM left once the firmware's own data is in place, taken from the
build. Task stacks, packages and HTTPS sessions all come out of it.

**Minimum:** an RP2040 (dual Arm Cortex-M0+, ARMv6-M) with 264 KB of RAM and 2 MB
of flash, which means a Pico or a Pico W.

**Recommended:** a Pico 2 W. RP2350 (dual Arm Cortex-M33, ARMv8-M), 520 KB of RAM,
4 MB of flash and the radio. It's the main target and has had the most testing.
All four boards have run RPCortex: the Pico 2 W and Pico 2 for weeks, the Pico and
Pico W since December 2026.

### What each board has

| | Pico | Pico W | Pico 2 | Pico 2 W |
|---|---|---|---|---|
| Shell, accounts, sudo, packages, scripts, jobs | yes | yes | yes | yes |
| RPC Studio over USB, and its network (the bridge) | yes | yes | yes | yes |
| SSH to it through the computer it is plugged into (`rpc gateway`) | yes | yes | yes | yes |
| microSD (`sd`) | yes | yes | yes | yes |
| `network off` | yes | yes | yes | yes |
| Wi-Fi, HTTPS of its own | | yes | | yes |
| SSH server of its own | | yes | | yes |
| `tailnet`: on a Tailscale network (the `tunnel` feature) | | no (too little memory) | | yes |
| Bluetooth LE: scans, the link to RPC Studio | | yes | | yes |
| Bluetooth Classic: `bt scan classic` | | build it in | | yes |
| Bluetooth audio: `btaudio` to a speaker | | build it in, without microSD | | yes |
| Add-on drivers: NFC, iButton, sub-GHz, LoRa | build it in | build it in | yes | yes |
| `tabs`: several shells in one terminal | build it in, without microSD | build it in, without microSD | yes | yes |
| Drivers: one display for every program, `driver`, `driver scan` | the `nosd-drv` image | build it in, without microSD | the `noperiph-drv` image | the `nobta-drv` image |
| Swap: memory in a file on flash or a card (`swap`) | yes | yes | yes | yes |
| Packages sandboxed by the memory protection unit | | | yes | yes |
| Packages run from flash (large ones, Nova D1) | | | yes | yes |
| A/B firmware slots, try before you keep | | | yes | yes |

"Build it in" is a custom image (`./build.sh pico_w --with btclassic`, which keeps SSH
and microSD with 18 KB to spare; `--with btaudio --without sd`; `--with peripherals`; `--with tabs`, about 19 KB,
which needs `--without sd` beside it on both (5 KB left on a Pico, 3 KB on a Pico W);
"Choosing features" below): the RP2040 boards' firmware slots
are too small to carry everything at once. The last three rows are hardware the
RP2040 does not have. On the RP2040 a package runs with the OS's own privileges, so a
bad pointer in one can stop the whole board, and a package is copied whole into RAM.
The Pico W has the least memory: HTTPS needs about 45 KB of its 96 KB heap, so a
package that fetches from the web while the SSH server and the Bluetooth link are
both waiting for connections can run short.

The ESP32-S3 port has started: `./build.sh esp32s3` builds an image with the shell,
files, accounts, Wi-Fi, HTTPS and SSH, and no Bluetooth or native packages yet;
WebAssembly apps install and run there as on the Picos. It is not in a release;
ESP32.md has where it is going. v1 still runs there in full.

## Getting started

1. Download the `.uf2` for the board from the
   [releases page](https://github.com/dash1101/RPCortex/releases).
2. Hold BOOTSEL while plugging the board in. It shows up as a USB drive; copy the
   `.uf2` onto it and the board restarts into RPCortex.
3. Open the board's serial port in any terminal at 115200.
4. First-run setup asks five things: a root password, the owner, a device name,
   Wi-Fi (on the W boards) and the time zone. Then:

```
root@vela:/>
```

`help` shows the topics, `help <topic>` a topic's commands and `help <command>` one
in full. Any other word is a search: `help paging` finds `swap`. On the W boards, `update check` and `update install`
keep it current from then on.

## Tools for the computer

- [RPCortex Studio](https://github.com/dash1101/rpcortex-studio) is the program for Linux, macOS and Windows: a
  full-screen app for the device, and the `rpc` command-line tool. It has its own
  repository and releases, one program file per system.
- The browser tool (`web/` in RPCortex Studio, served at rpc.novalabs.app/studio) and the RPC Studio desktop app do the same in a window, over USB.

Both run commands, move files in either direction, install packages from the
repository (even on a board with no network) and flash firmware. They talk to
the board over its USB serial port using the protocol in [LINK.md](LINK.md).
A board with no network of its own can also borrow the computer's while one of
them is attached: `sudo pkg install greet`, `update check` and `wget` at its
prompt then fetch through the computer (LINK.md, "The network bridge").

## Building from source

On Linux, with CMake, the Arm GNU toolchain (`arm-none-eabi-gcc`), Python 3, g++
and `patch` (the wireless boards apply `os/patches/` to a copy of one SDK file):

```
git clone --depth 1 --branch 2.3.0 --recurse-submodules --shallow-submodules https://github.com/raspberrypi/pico-sdk.git sdk
git clone --depth 1 --branch v2.11.1 https://github.com/littlefs-project/littlefs.git littlefs
./build.sh            # all four boards, into out/
./build.sh pico2_w    # just one
```

The host test suites run at the end of every build, and an image that has
outgrown its board's firmware slot fails the build. littlefs is pinned to v2.11 so
the on-disk format stays the one v1 uses. `emu/` boots the Pico image under Renode
with no board attached.

## Choosing features

On the board itself, `features` lists every feature with what it costs there, measured,
and `sudo features add <name>` or `remove <name>` moves to the published image with that
set at the next `sudo reboot`, keeping files and settings; where none is published it
prints the `./build.sh` line that makes one (docs/FEATURES.md). On a Pico or Pico W
`features` lists the same, and the switch is made from a computer: the release's variant
`.uf2`, or a build. On a computer:

Every board's standard image has everything that board can do, except where the slot
is too small: the Pico W leaves out Bluetooth Classic and the speaker audio, to make room
for SSH (`--with btclassic` adds Classic beside SSH; the audio on top of it needs the
microSD driver's room, `--with btaudio --without sd`), and the two RP2040 boards leave out
the add-on drivers (`--with peripherals` puts them back). Some boards don't need all of it: a Pico W that
never goes online has no use for Wi-Fi, HTTPS or the package downloader, and
leaving them out gives it a lot more room. `build.sh` can build an image without
them:

```
./build.sh --features                  what can be left out, and what each one saves
./build.sh pico_w --without wifi       a Pico W with no radio at all
./build.sh pico2_w --without bluetooth
tools/buildconf.py                     asks which board and which features, then builds it
```

The features are `wifi` (and everything that needs a network, Bluetooth and SSH
included, since they run on the same radio), `bluetooth` (LE: scanning, advertising and
the link to RPC Studio), `btclassic` (Classic on top of it: `bt scan classic`),
`btaudio` (A2DP and SBC on Classic, for `btaudio`; asking for it brings Classic), `ssh`,
`tunnel` (UDP, TLS connections and a tunnel interface for packages, which the `tailnet`
package needs; left out of the Pico W's standard image), `sd` for the microSD driver, `peripherals` for the NFC, iButton, sub-GHz and LoRa
drivers, and `devpkgs`, the test packages, which only go in when asked for with
`--with devpkgs`. Leaving one out takes its code out of the image rather than
switching it off. Its commands stay behind to explain: on a Pico W built without
Wi-Fi, `wifi` says "This image was built without Wi-Fi." and `ver` lists what the
image has. The HTTP client stays in every image: without Wi-Fi, `wget`, `curl`,
`pkg install <name>` and `update` go through the network bridge when `rpc` or the
browser tool is attached, and say there is no network when not.

What it buys on the wireless boards, measured before the swap file and the
feature manager went in, which took about 9 KB more on a Pico W (its standard image
now has 33 KB left, the Pico 2 W's 77 KB; `./build.sh` prints the current figure and
`./build.sh --features` the rest). "Left" is room in the firmware slot; the memory a feature frees goes to the
heap, and a Pico W without Wi-Fi has about twice the heap it had:

| Image | Pico W | Pico 2 W |
|---|---|---|
| Standard | 775 KB, 57 KB left (with SSH, without Classic) | 927 KB, 93 KB left |
| `--without bluetooth` | 689 KB, 142 KB left (SSH stays) | 785 KB, 234 KB left, 16 KB more heap |
| `--without wifi` | 325 KB, 506 KB left | 414 KB, 605 KB left, 94 KB more heap |

A custom image is named for what it leaves out, like
`rpcortex-v2-pico_w-nobt.uf2`, so it can't be mistaken for a release, and the
release tool won't publish one. The flash layout stays the same, so a board can go
from a standard image to a custom one and back without losing its files. `update
install` always brings back the standard image.

## Writing packages

A package is a small C++ program, built on a PC and installed with `pkg`. It adds
shell commands and can run tasks, draw on the terminal and reach the hardware
through the OS. [PACKAGES.md](PACKAGES.md) covers all of it, starting from the
smallest working example.

## Documentation

- [PACKAGES.md](PACKAGES.md): writing a package, the ABI, the sandbox, size limits
- [LINK.md](LINK.md): the protocol the computer-side tools speak
- [SSH.md](SSH.md): logging in over the network, keys, and what SSH supports
- [TESTING.md](TESTING.md): what the host suites prove, and what needs a board
- [ARCHITECTURE.md](ARCHITECTURE.md): why the scheduler, sandbox and networking are built the way they are
- [RELEASING.md](RELEASING.md): version numbers and how a release is cut
- [AGENTS.md](AGENTS.md): the rules for anyone changing the code
- [CHANGELOG.md](CHANGELOG.md): what changed in each release, and the known limitations
- [emu/README.md](emu/README.md): the emulator, and what it can't model

## License

The RPCortex License. The source is public to read and learn from; anything else
needs written permission. See [LICENSE](LICENSE).

Built by [dash1101](https://github.com/dash1101) ·
[rpc.novalabs.app](https://rpc.novalabs.app) ·
[Discord](https://discord.gg/hcEWwSNDBa)

<sub>An LLM was used to assist development and cut down on time. The design and the
decisions are dash1101's, and changes are tested on real hardware before they ship.</sub>
