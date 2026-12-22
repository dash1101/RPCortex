# Changelog

Newest first. Notes for the next release are written under **Unreleased** as the work
happens: one `Summary:` line in plain words, then bullets under New, Improved, Fixed,
Security, Changed and Known issues. `tools/release.py cut` turns that section into a dated entry, builds
the images, publishes the release, and updates the file the websites read. How to write
good notes is in `RELEASING.md`.

## Unreleased

Summary: 

### New

### Improved

### Fixed

### Security

### Changed

### Known issues

## v2.0.1217-rc2.1, 2026-12-22

Summary: A patch on rc2. Nova D1 is Phylax D1 (the package, its command and the USB maker name), and `pkg upgrade` moves a board across with its settings; with it, the fixes since rc2: over-the-air updates on a full Pico 2 W, signed release lists on a Pico W, and packages that wait for a restart when memory is short.

### New

- **The shell in a browser.** The real RPCortex shell, compiled to WebAssembly (`os/host/build_shell_sim.sh`), for a page on the RPCortex site: its boot, scheduler, filesystem, accounts, sudo, every built-in command and the editor are the same code a board runs, and the network, radios, USB and updates say they need a real board. The page that uses it is not published yet.
- **`pkg install` knows renamed packages.** Asked for a name that a newer entry `replaces` (`pkg install novad1`), it says what the package is called now and asks `Install phylaxd1 instead? [Y/n]`: Enter or y installs the new one, anything else installs nothing (the old one is not put beside it). Where nobody can be asked (a script, a service, RPC Studio through the link) or with `-y`, the new one is installed and the notice is still printed. It follows the index, so any later rename works the same way. Answered `n` at a Pico 2 W's console, and run through RPC Studio's link, which installs without asking.
- A package that downloads and checks out but has no room in memory next to what is running waits for the next restart, and installs then, before any package loads or service starts. On a Pico 2 W running Nova D1 and tailnet, wasm 1.1 needs 72 KB in one piece and the running board has at most 53 KB; it now installs at the next start without clearing the services by hand. `pkg list` shows what is waiting, `sudo pkg remove` cancels it, and an install that brings the board down at start is dropped rather than tried again.
- **Eight packages for the ESP32-S3.** greet, calc, rpcmark, gzip (with gunzip, zcat and tar), tuidemo, comet-search, backup and fileexp are built from their unchanged sources as WebAssembly too, and the repository lists that build beside the ARM ones (`packages/wasm/`), so `pkg install calc` on an ESP32-S3 installs it; the Picos keep their native builds. On the ESP32-S3 a package's other commands are its first argument (`gzip tar czf ...`). Installed from the repository and run on the board: calc, greet, rpcmark, gzip.
- **`bus` at the shell.** `bus` lists the message bus's counters and every subscription (its pattern, the package holding it, what waits in its queue, what it lost); `bus pub <topic> <text>` publishes, and `bus sub <pattern> [secs]` prints what arrives until Ctrl+C, text as text and anything else as hex. For trying a package that publishes or listens without writing a second one. About 2 KB of firmware on every board.
- **The clock sets itself.** A board with Wi-Fi asks `System.NTP_Server` (pool.ntp.org unless set) right after the boot join, quietly, and logs how it went; `System.Clock_Auto false` turns it off. A board without Wi-Fi gets its time from RPC Studio: the link's HELLO now says `time=` (the board's clock, Unix seconds), and Studio sets the clock when it is more than a minute out. Every board's clock was wrong before this (between two weeks and a year out). Seen on all five boards.
- Packages can take the place of others: an index entry may say `replaces` (a renamed or merged package), and `pkg upgrade` installs it on a board that has any of them, then removes those. The old ones stay until the new one is in, unless one is in its way (below, Improved).
- Package API 1.38: **Bluetooth audio** for packages (`fw_bta_*`: find a speaker, connect, play a WAV to it, pause, volume, status), the code the `btaudio` command runs, which now also has `btaudio disconnect`; and a **message bus** (`fw_bus_*`) so packages can send each other small messages on named topics without knowing of each other. Not yet tried with a speaker.
- **MagicDNS** in the tailnet package: when the tailnet has it on, every machine on it answers to its name (`ssh pi`, `ping laptop.tailnet.example`), from the device's own commands and from packages. The firmware side is `fw_dns_local_set` (API 1.38): a package hands over names, the resolver looks there before asking a DNS server.
- A feature of its own for the Bluetooth link to RPC Studio (`blelink`, on by default, so no standard image changes): left out, a Pico W has room for Bluetooth audio and the display hub together, about 16 KB (`./build.sh pico_w --with btclassic,btaudio,drivers --without ssh,blelink` keeps the microSD driver and leaves 1 KB of the slot; also leaving out `sd` leaves 15 KB; Studio then reaches the board by USB, SSH or Wi-Fi as before). The image boots and passes the board checks on a Pico W, display contract included; the audio and a real panel have not run yet.
- `tools/release.py image media-player` builds a custom image and stops: nothing is published or offered by `update`. Any image works the same way (`image pico_w --with a,b --without c`), and `image` alone lists the presets.
- A **big slot** for the Pico W (`bigslot`, for custom images only): the firmware runs from the whole 1664 KB reserve instead of half of it, which leaves room for Bluetooth audio, the display hub, microSD and SSH together (798 KB to spare). The half it takes is where an update is staged and where the USB drive's transfer area lives, so a big-slot image has neither: it is updated with `rpc flash` (BOOTSEL), and `update` and `download` say so instead of writing over the running firmware. The filesystem does not move, so a board keeps its files going to and from a standard image. `tools/release.py image media-player` builds it; `media-player-ota` is the one without SSH that stays in the normal slot.
- **tunes**, a music player package: WAV files from `/music` or the SD card to a Bluetooth speaker, drawn on a 128x64 display through the display hub, worked with an EC11 encoder and two buttons (or the keyboard, or `tunes play`, `tunes stop`, `tunes vol`, `tunes speaker`). The speaker and the volume are remembered, a track that ends starts the next, and the music keeps playing after the player is closed. The pins default to the Pico W player board's (encoder GP6, GP7, push GP8, buttons GP10 and GP11, clear of the display and the SD card) and `tunes pins` changes them.
- Native packages build as WebAssembly apps too, from the same source: `wasm-sdk/c/rpc_app_wasm.cpp` carries the `fw_*` calls a package makes over to the WebAssembly runtime's, and `tools/pkgwasm.py` (or `"wasm": true` in `pkgbuild.json`) builds the module. greet, calc, rpcmark, gzip, tuidemo, comet-search, backup and fileexp carry it as a third slice in their fat files when the build has a wasm32 clang (wasi-sdk), so they install on the ESP32-S3. What each lacks there (fileexp's shell actions, backup's restore, gzip's working directory) is in PACKAGES.md. Installed from the repository and run on an ESP32-S3: calc, greet, rpcmark and gzip; the other four have not run on a board yet.
- `tools/pkgbuild.py` prints how much RAM each build takes while it runs (data, bss, stack, heap) and warns when a target goes over what it is advised to stay under.

### Improved
- `pkg upgrade` can move a board to a package that replaces one in its way. The old one used to go only after the new one was in, which cannot work when the old one holds the flash slot (the new one went to RAM, 184 KB in one piece for Phylax D1), is loaded (it owns the command names) or runs a service (its removal was refused). In those cases the new package is now downloaded and checked first, the old one stopped and removed, and the new one installed into the room it left, with the services started again. `pkg install` of the replacement by name does the same, and `pkg upgrade` no longer upgrades a package it is about to replace. On a Pico 2 W running novad1 from the flash slot with its service: one download, novad1 out, phylaxd1 in the slot, the service running again through the `novad1` alias.
- An update or package download that is short of memory for its secure connection now stops a running driver (the OLED, say) for the length of the download, and starts it again afterwards, instead of failing. It tries with the driver running first. Only `update` and `pkg` do this; a package's own downloads never stop the display. On the media-player Pico W with the OLED driver running (39 KB free), a cold `update check` over its own Wi-Fi now succeeds, and the panel comes back by itself. If a driver does not start again, the board restarts so that everything comes back as it was.
- Boards with Bluetooth have about 7 KB more firmware room: Bluetooth's AES-128 now runs on the AES that TLS already carries, instead of a second copy with its own tables. Measured when it landed: the Pico W had 14 KB of its slot left, the Pico 2 W 13 KB. Later work has used most of that; on 2026-12-16 the standard images had 5 to 6 KB left (RELEASING.md).
- Every Pico image has about 3.5 KB more firmware room. Console output on a Pico now goes straight to the SDK's stdio driver instead of through the C library's `fwrite`, which was the only thing still using newlib's FILE layer (its buffering, locking and file table). Same bytes, same CR/LF handling. Measured at build 1193 against the same commit without it: Pico 5 to 9 KB of slot left, Pico W 10 to 14 KB, Pico 2 4 to 7 KB, Pico 2 W 5 to 8 KB. The ESP32-S3 keeps the C library's stdio.
- The Pico 2 and Pico 2 W have 8 KB more firmware room. The package catalogue they ship (what `pkg search` offers before the board has been online) is carried deflated, 4.6 KB instead of 13 KB of JSON, and unpacked only when it is written out: on a first boot, or after a firmware update that brings a different one. A board updating to this build writes its shipped catalogue once more, unless the one it has came from `pkg update`. Measured at build 1194: Pico 2 7 to 15 KB of slot left, Pico 2 W 8 to 16 KB. Checked on a Pico 2: the file it wrote is byte for byte the catalogue the build carried.
- `features` opens with the flash in one line: the firmware's size against its slot, what is left, and the filesystem's size. RPC Studio's image view reads it.

### Fixed
- The login prompt mentions the `root` and `guest` accounts only while those are the only ones; a board with its own accounts no longer suggests them.
- **A Pico 2 or Pico 2 W updates over the air with a full filesystem.** `update install` downloaded the whole image into the filesystem before writing it into the other partition, so a Pico 2 W with its usual packages (Nova D1, tailnet, comet: 452 KB free of 1.8 MB) refused a 1010 KB update with "Not enough room". When the image does not fit, it now goes straight into the partition that is not running as it arrives. That partition's first sector is written last, and only after the download has matched the release's checksum both as received and as read back from flash: a download cut short or tampered with leaves a partition that never starts and the running firmware as it was. What that partition kept to go back to is given up when the download starts rather than when it ends. With room for the file, the update goes the old way.
- **A signed release list is no longer called "not signed" when its signature simply did not download.** `update check`, `update install` and `update system` held the list in memory while they opened a second HTTPS connection for its signature, and on a Pico W with 39 KB free that second connection did not fit ("no 1632-byte block for the request"). The board then said the list was not signed and offered `--unsigned`. The signature is now downloaded first, before the list is read into memory, and a signature that cannot be downloaded is reported as not checked, refused, and never answered with `--unsigned`. Only a 404 or a file with no signature line counts as unsigned. Seen and checked on a breadboard Pico W (media-player image, build 1195).
- When a package cannot be loaded for lack of a big enough free piece, the advice names `sudo tailnet down` only when tailnet is actually loaded.
- A Pico W whose Wi-Fi does not join by itself (auto-join off, the default) no longer spends 8 KB of its heap for two minutes after every start, waiting for a network to fetch its system packages. The wait only starts when Wi-Fi will come up on its own; otherwise the log says that `sudo update system install` fetches them. On the media-player image that was the difference between 32 and 40 KB free after a start.
- `pkg upgrade` retires a package another one replaces even when the new one was installed by hand. A board with comet installed next to browse kept browse for good, since only a fresh install of the replacement ever removed the old one.
- `pkg help` shows the usage without asking for sudo.
- **Bluetooth audio answers a speaker's pairing request.** btstack leaves a pairing confirmation to the program and nothing answered it, so connecting a speaker that had not paired before waited out the timeout and failed. A request is now accepted only while a connect is running, and only from the speaker it is connecting to; any other device's request is refused and logged. An old speaker asking for a PIN gets 0000. A connect the speaker refused also counted as connected; it is checked now, and every connect logs how it went (`log`). The wait is 15 s, room for pairing. Pairing with a real speaker has not been tried yet. tunes 1.2: on the speakers screen, play connects the speaker like the push does.
- **The ESP32-S3's recovery ladder restores the previous firmware.** Its firmware rung was a stub, so a board that failed to start four times said "no saved firmware" with the firmware it ran before sitting whole in the other app partition (the one `update rollback --now` starts). That rung now switches to it, and `failboot 3` says which one it would start. Tried with `failboot 3`: build 1184 in ota_0 went back to 1182 in ota_1, files kept.
- Checking a release's signature takes 1 KB less stack. The check ran close to the end of the shell's 8 KB (7.7 KB at its peak under `update check`), so any command that called it from a little deeper overflowed the stack and the board restarted.
- **A Bluetooth Classic scan names what it finds.** Every speaker showed as an address with 0 dBm: the inquiry ran in the default mode, which reports neither the name nor the signal. It asks for both now (RSSI and extended inquiry data), and a device that still gives no name is asked for it afterwards, one at a time, within 12 s. `bt scan classic`, `tunes speaker scan` and the tunes speakers screen all show names. Seen on a Pico W: a monitor and a computer listed by name.
- **tunes 1.1: the speakers screen no longer freezes the player.** Scanning (6 s) and connecting (up to 10 s) stopped every control and left the screen as it was, so a press looked ignored. They run in the background now: the screen counts the seconds, the knob and buttons keep working, and back leaves at any time. The list starts with "Scan again" (holding the push there scans too), for a speaker switched on after the first scan. Play with no speaker connected says "Connecting..." before it connects the saved one, and with none saved opens the speakers screen. Tried on a Pico W with an OLED, an EC11 and two buttons.
- `pkg install` fetches the package list once more before saying a package is not built for this board: a list from before a build for it was published (the ESP32-S3's WebAssembly builds) gave that answer about a package it could install.
- A WebAssembly app given a relative file name now finds it from the shell's working directory, as a native command does; before, every relative name was looked for under `/` (the runtime resolves it, `.` and `..` included). Seen with gzip on the ESP32-S3 (the runtime: built in on the ESP32-S3, the `wasm` package 1.1 on the Picos).
- `gzip --help` and `tar --help` print the usage instead of "unknown option", and `--` ends gzip's options (gzip 1.1).
- Nova D1 1.8.2: with no screen wired, its GUI service gave up but left the knob-reading task running, which kept the whole package (83 KB) in memory. On a Pico 2 W with tailnet that left the largest free block at 16 KB, and the next package could not start. The task now stops with the failed start; the same board keeps a 56 KB block.
- On the Pico 2, Pico 2 W and ESP32-S3, HTTPS to sites on Cloudflare's SSL.com certificate chain (example.com among them) is trusted: SSL.com TLS ECC Root CA 2022 joins the built-in roots. The Pico and Pico W keep their shorter list, which has no slot to spare; those sites work there through RPC Studio's bridge, or with the root added to `/os/ca.pem`.
- A package's background task (one it starts with `fw_task_spawn`) lost track of its package as soon as the command that started it returned, so the message bus and the MagicDNS name table refused every call it made. The task held a pointer to the command's name in a copy on the shell's stack; each task keeps its own copy of the name now, and it is the package's name, so a command named differently from its package (`comet`) is credited to the package too.
- **tailnet 0.3**: MagicDNS works. `ping dash-pc` and `nslookup dash-pc.<tailnet>.ts.net` resolve to tailnet addresses (needs this firmware: with the old one the names were refused, as above). The package in the index had been built before MagicDNS was added to it. `tailnet status -v` shows whether the tailnet has MagicDNS on and how many names the board answers for.

- `comet` (the page reader) loads and reads pages on a Pico W: its page and history come from the heap while it runs rather than from the package's data block, which had to be found in one 30 KB piece at load and often was not, and on an RP2040 the page keeps half as many lines and links (a long page is cut, and says so).
- `comet` no longer restarts a Pico W that is on Wi-Fi. Its addresses were held on the stack, which on an RP2040 is the shell's own 8 KB, and the HTTPS handshake underneath ran off its end. They come from the heap now, and the page is given back while the next one is fetched; with the handshake reaching the certificate's signature check, the shell's stack now peaks at 6 of its 8 KB. The page itself still does not open over Wi-Fi on a Pico W (see Known issues); through RPC Studio's bridge, and over plain HTTP, it does.
- Loading a package takes 4 KB less memory: the loader's flash page is taken only by an install into a flash slot, which a Pico W never does. With an SSH session open, a Pico W had too little left to load even a small package.
- `btaudio` (and `tunes`) play mono files: the encoder is stereo, and a mono file was handed to it at half the samples it reads. A file at a rate other than 44.1 kHz is refused with the command to convert it, where it used to play at the wrong speed.
- A service that fails now leaves its exit code in the log (`service restarted after failing with exit 1`), the only trace of why when its own words went to no terminal.
- `tabs`: Ctrl+B no longer has to be followed fast. A mouse movement or a focus change from the terminal, arriving between Ctrl+B and the next key, used to cancel the prefix; it now waits.

### Security

### Changed
- **Nova D1 is Phylax D1.** The package is `phylaxd1` and so is its command; `novad1` and `d1` still answer exactly as before, so a boot service or a script that says `novad1 gui --bg` keeps working, and `phylaxd1 setup` replaces such a service rather than adding a second one. The index entry says it replaces `novad1`, so `pkg upgrade` (or `pkg install phylaxd1`) moves a board across. Settings stay where they are: the registry keys keep their `Apps.NovaD1_` names and saved files stay under `/nova` (the board's registry holds 64 keys and a package can neither list nor remove one, so copying them to new names could fill it). WiGLE exports name the device PhylaxD1 and the brand Phylax, in the same format. Moved on a Pico 2 W: novad1 1.8.1 with its screen service and changed settings, on rc2, then this build and `pkg upgrade`; phylaxd1 went into the flash slot, the settings were as they were, and `novad1` and `d1` answered. That board has no screen wired, so the screen itself was not seen.
- The USB device's maker name is Phylax instead of Nova Labs. On Linux the board's `/dev/serial/by-id` names change with the next flash (`usb-Phylax_RPCortex_<serial>-if00`); the serial number is the same, and RPC Studio and `tools/boards.py` find a board either way.

- Fewer, better named packages. `comet` is the web from the shell, one command: `comet <address or words>` reads a page, `comet search <words>`, `comet wiki <topic>` and `comet ask <question>` do the rest. `pkg install comet` installs three packages behind it, `comet-web`, `comet-search` and `comet-ask`, which load apart, so using one never loads the others' buffers (`comet search` stays at 2 KB of data). The shell finds a package's command as a subcommand of another word (`comet search` runs `comet-search`, the way git finds `git-<name>`), which any package family can use; built-in commands' own subcommands are never shadowed. The old `browse`, `www`, `search`, `websearch`, `wiki` and `ask` commands are gone. `hwkit` is gpio, i2cscan, ws2812, dht and pnp in one package with the same commands. `rpcmark` is bench, renamed (`bench` still works). `pkg upgrade` moves a board over: it installs the new package, then removes the ones it replaces. The index has a new `parts` key for a name that installs several packages.
- `driver scan` finds the pnp scan in hwkit (and still in the pnp package, for a board that has not upgraded yet).
- NovaLabs is now Phylax: the project's site is rpc.phylaxlabs.app and the contact address support@phylaxlabs.app, in the README, the licence and the issue forms. Boards are unaffected; the old address keeps working.

### Known issues

- A Pico 2 W on rc2 or earlier still needs room for the whole image (about 1 MB) to update over the air, since that firmware does the download: `pkg remove` what is not needed first, or update from a computer with `rpc flash`. From this release on, the download goes straight into the other partition when it has to.
- `features add` and `features remove` (an image with other features, applied at the next restart) still download the image into the filesystem first, and on a full Pico 2 W say there is no room. `rpc flash` with the image works.

- On the media-player Pico W image (`release.py image media-player`), HTTPS over Wi-Fi runs out of memory while the SSH server is on: the server's 8 KB is what the certificate check then lacks. SSH logins work. With the OLED app running, an SSH session leaves 10 KB free (the server takes 8 KB, a session about 21 KB more), so a package such as `tunes` does not load inside one; at the board's own console it does. Packages install through RPC Studio's bridge, or with `sudo ssh server off` for the install. Plain HTTP over Wi-Fi works. Measured again on 2026-12-17 (build 1195): GitHub now serves only a Let's Encrypt RSA chain (YR2, then Root YR cross-signed by ISRG Root X1), and checking it from cold needs about 50 KB free. With the OLED app running the board has 39 KB and `update check` cannot connect; with that app stopped (50 KB) it connects and finishes. A connection resumed from an earlier one skips the check and works. The standard Pico W image has 66 KB free and is not affected.
- On a Pico W, `comet` cannot open an HTTPS page over Wi-Fi with the reader loaded: the certificate check runs out of memory (24 KB free), and the page says so. Through the bridge it opens.
- On a Pico 2 W running the tailnet node, `comet <address>` says "Not enough memory for a page": with 61 KB free, the loaded reader leaves too little for the larger heap it asks for, and its 23 KB page does not fit the 12 KB default. `comet search`, `comet wiki` and `comet ask` work there.

## v2.0.1134-rc2, 2026-12-10

Summary: The second release candidate for the first stable release of Vela II, for the Pico, Pico W, Pico 2, Pico 2 W and ESP32-S3. Since the first, Nova D1 and the tailnet node run side by side on a Pico 2 W, the Pico and Pico W have 4 KB more firmware room, `gzip` and `tar` arrive as a package, and a package can say which RPCortex and which features it needs. The release notes list what the eight-hour soaks still show, and the stable release follows by the end of the month.

### New

- Packages can say what they need of the firmware: the oldest RPCortex they run on (`minos`) and features they cannot work without (`needs`, such as `tunnel` for `tailnet`). `pkg install` checks them, and the package API, before downloading anything, and says what is missing and how to get it ("tailnet needs 'tunnel', which this image was built without", or "needs RPCortex 2.0.1130 or later; this board runs ..."). `pkg upgrade` leaves a newer version this firmware cannot run where it is instead of fetching it to be refused, `pkg search` tags it `[needs ...]`, and `pkg info` lists the requirements. Boards on earlier builds skip the new keys and install as before.
- A Pico 2 W image without Bluetooth Classic (`pico2_w-nobtc`): BLE stays, for the RPC Studio link and Bluetooth LE apps, and Classic and the audio player behind it go, for 5 KB more memory and 50 KB less firmware. `sudo features remove btclassic` now switches to it. Before, the nearest published image was the one with no Bluetooth at all.
- A `gzip` package (`pkg install gzip`): `gzip`, `gunzip` and `zcat` for single files, and `tar czf`, `tar xzf` and `tar tzf` for folders. The formats are the standard ones. A `.gz` or `.tar.gz` made on the board opens with gzip, tar, 7-Zip or Windows' own tar, and one made on a computer opens on the board. Text shrinks to about half (a 168 KB changelog became 90 KB in 2.7 s on a Pico 2; `gzip -9` on a computer gets it to 59 KB, using eight times the memory). Extraction skips any name that would land outside the target folder, and links. An output is written as `<name>.part` and renamed only when it is whole, so Ctrl+C or a full filesystem never leaves half a file under the real name. It runs on every Pico, RP2040 and RP2350 (decompressing takes up to 39 KB, less for a small file or when memory is short, enough for anything the package itself wrote), but not on the ESP32-S3, which runs only WebAssembly packages.

### Improved

- A package built for a newer package API than the firmware's says so with both numbers ("built for package API 1.38; this firmware has 1.37") and what to do, where it said only "Not a valid package: API version mismatch". One that cannot load where nothing is printed (at a start, or loaded on demand, after `update rollback` for instance) leaves a line in `log` saying why. `pkg update` says when a repository's list is a newer format than the firmware reads.
- About 4 KB more room in the Pico and Pico W firmware slots (the Pico W 9 KB to 13 KB left), which is where every later fix for those boards comes from: the package sandbox, which those boards never had, is no longer compiled into them.
- When a package command cannot load its package, the message says why and what to do: how much memory is free against the largest single piece (a package's data loads as one piece), which packages hold the rest, and that stopping one or restarting makes room. It used to say "not enough memory in one piece?", which also showed with 146 KB free.
- 9 KB more memory on the Pico 2 W: the network receive pool holds 26 buffers instead of 32. Measured on a Pico 2 W with the tailnet node up, three downloads each: both sizes averaged 5.89 Mbit/s. (The 9% loss once measured for 26 is gone on this firmware.) With 32, `speedtest` could not start beside Nova D1 and tailnet; with 26 it does.
- Memory paged out of a background tab (Swap.Auto, on the boards with `tabs`) is compressed on its way to flash. On real tab contents a screen is stored at 10 to 15% of its size and a full 16 KB history at about 40% (`host/pagelz_test.cpp`). That means fewer erases, less filesystem used and quicker page-outs. On a Pico 2, four tabs of 1000 lines each with the heap fragmented: 6 blocks paged out and 6 brought back, none lost (each is checked against its checksum), and the first, a 17 KB history of repeated lines, stored at 7%. It frees no more RAM than before (a paged-out block is freed either way), and the Pico and Pico W, which have no `tabs`, page nothing. A block that would not shrink by a quarter, or that changes while it is being compressed, is written as it was.
- `pkg install <name>` works on a board whose package list is older than the package: when the name is not in the list, it fetches the latest list once and installs. It used to say "No package called ..." until `pkg update` had been run.
- A firmware update brings its package list with it. The list a firmware writes on a first boot is now replaced by the next firmware's, as long as `pkg update` has not fetched one since. Before, the first one stayed until `pkg update`.
- The ESP32-S3 ships the package list too, as the Pico 2 and Pico 2 W do, so `pkg search` answers before the board has been online.

### Fixed

- A package that could not load because the loader itself found no room said "out of memory" followed by a few junk characters; it now says what had no room.
- A task a package starts now fails to start, visibly, when there is no memory for its sandbox. The sandbox used to be the new task's first act, so `fw_task_spawn` returned a task number for a task that then refused to run: the package's own "could not start" path never ran, a busy flag it had set stayed set until a reboot (Nova D1's LAN, Wi-Fi, BLE, sub-GHz and USB apps all set one), and `novad1 start` printed "Running as task 13" right under the refusal. The sandbox is now taken before the task exists, and a spawn that cannot have one returns -1. Seen on a Pico 2 W running Nova D1 beside the tailnet node: the LAN scan was refused while memory was short and started normally once it was not, where before it stayed stuck.

### Security

### Changed

- A release is built with the package list the repository publishes at that moment: `tools/release.py cut` fetches the package repository first, and refuses to publish an image whose shipped list is older.

### Known issues

- Over SSH, under the soak's constant load (a login every few minutes for eight hours), 5 of 310 logins to the ESP32-S3 were reset ("connection reset by peer"), and 16 of 256 to the Pico W failed: 7 refused with "The device cannot start another session right now" and 9 reset. The Pico 2 W running Nova D1 and the tailnet node failed a larger share. No board reset or hung, and the next login worked. The cause is not found; `log` now names the reason for a refusal, but its ring is short, so read it soon after one.
- On the ESP32-S3, only WebAssembly packages install, and the repository has two so far (`hello` and `hello-rs`); htop, calc, browse, tailnet and the other native packages are built for the Picos' ARM processors. `pkg install` refuses them before downloading anything.
- The ESP32-S3 has no Bluetooth yet (no link to RPC Studio over Bluetooth, no Web Bluetooth), no microSD, no USB drive or keyboard, no network bridge, no CPU clock control (`pulse`) and no `power`; each command says it is not on the ESP32 yet. The S3 has no Bluetooth Classic at all.
- On the ESP32-S3 every OS task runs on one core, taking turns as they do on a Pico, and a task that never gives up the core is ended by the watchdog restarting the board (after 16 s). `ps` and `top` show no stack use for its tasks.
- On the ESP32-S3, `features add` and `features remove` list what each feature costs but do not switch images; one standard image is published.
- On the ESP32-S3, an HTTPS download now and then stops partway ("nothing arrived within the read timeout"), most often the first one after a restart while SSH logins are starting; the next one works.
- After a computer resets the ESP32-S3 (esptool, `rpc flash`), the first time its own USB port is opened can show the end of the boot banner typed in at the login prompt, where it reads as a user name that does not exist. Enter again gives a clean prompt.
- RPCortex Studio 1.8.0 and earlier leave an ESP32-S3 flashed over its own USB port waiting in its download mode; press its reset button or plug it in again. Later versions restart it.
- The rpc.novalabs.app Get page and browser flasher do not flash an ESP32-S3 yet; use RPCortex Studio or esptool.
- A pipe passes at most 16 KB of a command's output from one command to the next on the Pico 2 and Pico 2 W, and from 2 KB to about 7 KB on the Pico and Pico W, depending on free memory, and says "Output truncated at N bytes." The commands of a pipeline run one after another and each reader (`cat`, `grep`, `wc`, `head`, `tail`, `sort`, `uniq`) takes its whole input in memory; passing a stream would mean running the stages side by side, which is for v2.1. A redirect to a file is not limited, `wc`, `grep` and `tail` of a named file read any length, and `cp` copies a file of any size.
- On a Pico W with an SSH session open, 28 KB of memory is left in one piece, and a package larger than that which runs from memory does not load beside it (the message names what holds the rest); `selftest` is one. The Pico W image without Bluetooth (`pico_w-nobt`, 14 KB more memory) leaves 47 KB in one piece with a session open. For v2.1: Bluetooth's memory reserved only while Bluetooth is on.
- On the Pico and Pico W, `help <command>` has no longer description, examples or related commands. Packed apart from the rest of help and read one page at a time they would take 4 KB of the 9 KB the Pico W has left in its firmware slot (the Pico: 11 KB to 7 KB), which is the room every later fix for those boards has to come from. For v2.1, out of the slot. Topics, search, typo correction and every command's forms are on all four boards.
- WebAssembly apps do not run on a Pico W: the runtime is 75 KB of code, loaded into memory while an app runs, and a Pico W has 50 to 55 KB free; the RP2040 has no flash slot to run it from where it is. They run on the Pico, Pico 2 and Pico 2 W, through RPC Studio as well as at the console.
- Swap.Auto pages out only what nothing points into: on these boards, the background tabs of `tabs` and an idle full-screen app's last frame. Without a memory-management unit, stacks, package code and network buffers are used at fixed addresses and cannot be moved out and back, so swap does not stretch memory without limit: on a Pico 2 W with three `tabs` at 132x40, `tailnet` in one and `htop` in another, htop gets its sandbox but not its 12 KB screen.
- In `tabs`, most terminals (xterm, GNOME Terminal, Konsole, PuTTY) keep Shift+PgUp and Shift+PgDn for their own scrollback and never send them, most desktops take Ctrl+Alt+F1..F12 before a terminal sees them, and with the mouse on (`Tabs.Mouse`) selecting text needs Shift held, as in any program that reads the mouse. The board never receives those keys; the wheel, Ctrl+B [ and Ctrl+B with a number do the same things.
- A crash report and the boot banner are printed straight to the console, under `tabs` rather than through it: they must not depend on the part of the system that may have failed. Ctrl+B r redraws.
- Run on the computer only so far: a power cut during an RP2040 update's final copy, and during a rollback's erase on the Pico 2 and Pico 2 W; the automatic recovery putting back a same-build switch (`update rollback --now` has been tried, on a Pico 2).
- Moved to v2.1: the display and `oled` on a real panel (with Nova D1); `tailnet`'s MagicDNS, exit nodes, subnet routes, IPv6, Tailscale SSH, Tailnet Lock and WireGuard cookies, and a Pico W built `--with tunnel`; native packages on the ESP32-S3.
- On the ESP32-S3 an HTTPS handshake still runs in one piece in the network's own thread, holding the network's lock, so any task that uses the network waits for it to finish.
- On a Pico 2 W, Nova D1 needs 68 KB in one piece to load. Started after `tailnet` by hand, it can fail with 140 KB free; at a restart its service starts first and both run, with about 47 KB free and 19 to 35 KB of it in one piece: enough for the shell (`wget` over HTTPS works), not always for a third package that starts a task or makes its own HTTPS requests (the `selftest` package could not), and not always for `update check`, which can fail for want of memory there (`novad1 stop` and it works). Under load, an SSH login can be refused with "cannot start another session"; `log` says why. To update Nova D1 by hand: `sudo tailnet down`, install and start it, then `sudo tailnet up`. For v2.1, where Nova D1 takes the node in.

## v2.0.1104-rc, 2026-12-09

Summary: The ESP32-S3 joins the Picos as a supported board, with updates over the air; HTTPS from packages works on the Pico W again, a TLS handshake no longer freezes the board for seconds, a power cut at any point of a write or an update no longer loses data, and redirects keep all of a command's output.

### New

- **ESP32-S3 is a supported board.** An ESP32-S3 with 16 MB of flash and 8 MB of PSRAM (an N16R8) runs Vela II: the same first-run setup, login, shell, files, accounts and sudo as a Pico, an 8 MB filesystem, Wi-Fi, HTTPS with the certificate checked, the SSH server and client, WebAssembly apps (`sudo pkg install hello`, with up to 4 MB of memory each), `top`, `fetch` and `settings` built in, `tabs` and swap. Each release carries `rpcortex-<version>-esp32s3.factory.bin`, the whole flash, which a computer writes at offset 0 (`rpc flash` in RPCortex Studio, which saves the board's flash first, or esptool), and `rpcortex-<version>-esp32s3.bin`, the OS alone, which the board downloads to update itself. ESP32.md has the details.
- **Updates over the air on the ESP32-S3.** `update check` and `sudo update install` read the same signed release list as a Pico, check the download and write it into the app partition that is not running. A new firmware is on trial until it finishes starting; if it restarts before that, the board goes back to the one it had and says so, and that version is not offered again. `update rollback` shows the firmware kept in the other partition and `update rollback --now` starts it; `sudo update from-file <path>` installs one put on the board.
- **The ESP32-S3's console on its own USB port** as well as on its USB-serial chip, so one cable to either is enough. Replies go to the port the last key came from. Files go across it at about 100 KB/s (`rpc put`), against 8 KB/s on the USB-serial chip.
- `tools/pretest.py` and `tools/soak.py` run on the ESP32-S3: pretest flashes its factory image with `--flash` and checks it with shell commands in place of the native selftest package.
- `./check`: one command for whether a build is good. Every image a release publishes, built three at a time, the ESP32-S3 when ESP-IDF is installed (or a line saying it was skipped and why), the host suites once, and a table of the room left in each slot. A failing build is shown as the end of its own log. `--quick` is the Pico W image and the suites.
- `tools/boards.py`: the boards attached to a computer, by USB serial, with their accounts from a private config file (`~/.config/rpcortex/boards.toml`, mode 600). `boards.py pretest --all --flash` puts the build on every board that may be flashed and runs pretest on each, one at a time, with the Pico W's radio off for its HTTPS check, and prints one table. Boards are claimed first, and one somebody else has claimed or whose port is open is left alone.
- `tools/soak.py --all`: a soak on every board at once, one process and one log each, with a running summary and an END table. `--exclude` leaves a board out.
- `tools/worktree.sh <branch>`: a git worktree that builds straight away, with the SDK, littlefs and picotool linked.
- `tools/release.py criteria`: the v2.0 stable list from RELEASING.md, with the host suites, the room in each image, the pretest record and the Known issues checked.

### Improved

- `pkg search` marks a package with no build the board can run `[not for this board]`, rather than leaving `pkg install` to say so, and on the ESP32-S3 marks the WebAssembly runtime `[built in]`.
- A package whose HTTPS request could not connect now hears why, as `wget` already said: the name did not resolve, the certificate was refused, the handshake ran short of memory with how much was free. It used to get "could not connect: host:443" whatever the cause.
- `selftest` 1.6 holds 10 KB less memory while it runs: its work buffers are taken for the checks that use them and given back before the network check.
- An HTTPS request that `wifi off` ended says "Wi-Fi went off during the request", rather than blaming memory or a certificate the board does not trust.

### Fixed

- Keys typed while `tabs` was closing were lost: they went to a tab that was being closed, so a command typed straight after leaving never ran. They now wait and reach the shell `tabs` returns to.
- On a Pico 2 or Pico 2 W, `sudo failboot 3` warned that no firmware was saved to restore, then restored the one kept in the other partition, as the recovery ladder should. The warning looked only for a copy in the filesystem, which is how the Pico and Pico W keep one. It now names the kept firmware and its partition.
- On a Pico W, `update check` ended with "'sudo update install' to fetch and apply it", which that board cannot do (its filesystem cannot hold an image). It now says to `rpc flash` the release's `.uf2` from a computer.
- A package's own User-Agent now reaches the server through RPC Studio's bridge, as it does over Wi-Fi. The board dropped it before sending, so `browse`'s agent for DuckDuckGo's text version never arrived and the page could turn the request away.
- On a Pico 2 or Pico 2 W, `download` warns and asks before it uses the other firmware partition when the previous firmware is kept there to roll back to. The USB drive lives in that partition, and opening it used to give up the rollback copy without a word; `update rollback` then pointed at a partition that held a USB volume. `-y` skips the question.
- `help` had a few commands wrong. `cd` with no path goes to the home folder, not `/`; `update rollback` on its own only shows what is kept, and `update rollback --now` goes back to it; `fscheck` on its own only checks, and `fscheck --fix` puts back what is missing; and the `alias` example no longer makes a name that is already taken. `regreset`, `factoryreset` and `failboot` now say what they do and what they take.
- On an ESP32-S3 image built without Wi-Fi, first-run setup says the image has no Wi-Fi, instead of that Wi-Fi is not on the ESP32 yet.
- On a Pico or Pico W, a package running from RAM left a hole of about 15 KB above itself for as long as it ran, cut out of the free memory: the loader's working buffers were taken from the top of the heap first and the package under them. They now come from the other end and go back into the free space they came from. In `selftest` on a Pico W, the largest free block went from 15 KB to 34 KB of 37 KB free.
- On a Pico W, an HTTPS request made from inside a package failed with "not enough memory" while that package and a link session from a computer were both loaded, over Wi-Fi and through the computer alike (`selftest`'s https check, a regression in 2.0.970). Besides the hole above the package (above), the stacks of tasks a package had started were given back only at the prompt, 20 KB in `selftest`, and a request held 4 KB of its working state through the TLS handshake, when memory is shortest. Finished tasks now give their memory back before every request and whenever something is short of memory, and a request takes that 4 KB only once it is connected. `selftest` passes on a Pico W over Wi-Fi with a full TLS handshake (about 1.9 s) and through the computer with the radio off.
- `edit` would not open a file of a few hundred short lines on a Pico W: every line held 200 bytes whatever its length, so a 2 KB note took up to 38 KB, and the editor's screen did not fit after it. A line now holds about its own length (that note takes under 8 KB), and the screen is sized to the terminal, 6 KB at 80x24 where it was 12 KB.
- A line typed at the prompt, at the console, in a `tabs` tab or over SSH, can be 255 characters long; it was 127, and a longer one was refused. History keeps such a line whole in the same memory (lines are packed rather than given 128 bytes each), and `cmd &` and `bg` no longer cut a line at 127 characters, which ran something other than what was typed.
- `run x.app` runs a fat package (one file with a build for each kind of board): it reads the build for this board where it is in the file, checks its SHA-256 first, and says which builds it has when none runs here. It used to refuse the file as "not an ELF file".
- `cmd > file` and `cmd >> file` kept only as much of a command's output as fitted the capture buffer (16 KB on the Pico 2 and Pico 2 W, 2 to 7 KB on the Pico and Pico W), said "Output truncated" and counted as a success, so `cat a b > c && rm a b` deleted the only whole copy. A redirect now writes all of the output, however long: the buffer goes on into the file each time it fills, and the file is committed when the command ends, so a power cut part way through leaves the file as it was. If the file cannot take all of it (a full filesystem), the line fails with an error saying so and nothing after `&&` runs. A pipe still passes at most that buffer from one command to the next.
- A crash report printed while a command's output was going to a file or a pipe lost its last lines ("Press any key to reboot, or B for the bootloader") into the capture, and could wait for ever on the console if the other core had stopped in the middle of printing. It goes to the console now, without waiting.
- On the Pico and Pico W, a power cut in the few seconds an update spends writing the new firmware over the old (after "Writing firmware...") could leave a board that hung at power-on, which only the BOOTSEL button got back. The copy now spoils the old firmware's boot check first and writes the new one's last, so a cut anywhere in it leaves a board that comes up as the RPI-RP2 drive by itself, ready for the .uf2. The files are not touched either way. The same order covers a Pico 2 or Pico 2 W being moved onto A/B partitions.
- On the Pico 2 and Pico 2 W, a power cut while a rollback (`update rollback`, or the automatic one) cleared the running firmware to start the other could leave it half erased but still marked as startable, and the boot ROM could start it. The mark is now cleared before the erase.
- A registry larger than 4 KB (about 40 long settings) lost everything past that point at the next start, the setting the cut fell in came back shorter, and the backup copy was then written from what was left. The whole file is read now; the fullest registry is under 9 KB.
- On the Pico 2 and Pico 2 W, a power cut in the last moment of writing an update into the other partition could leave one the boot ROM would start with most of its first 4 KB blank, so the board needed BOOTSEL. The part that makes a partition startable is now written after every other byte of it.
- On the Pico 2 and Pico 2 W, switching to an image of the same build (the usual `features add`) left nothing to go back to: the boot ROM clears the start of the firmware it leaves. That start is now saved before the restart and put back by `update rollback` and by the automatic recovery, after the whole firmware is checked against its recorded SHA-256. Tried on a Pico 2: a same-build switch from partition A to B, then `update rollback --now` back to A.
- Through RPC Studio (`rpc exec`, and everything built on it), a command's output was held on the board until the command finished and cut at the size of a buffer that took a quarter of the free memory: 8 KB on a Pico W, 32 KB elsewhere. Over the USB cable it now goes to the computer as it is printed, nothing is cut, and the buffer is a sixteenth (2 KB on a Pico W). The 6 KB that gives back is what a package making a full TLS handshake was short of on a Pico W: the published `selftest` 1.5 now passes its https check there through RPC Studio, as it did at the console. Over SSH and Bluetooth the output is still sent when the command ends.
- Inside anything that was itself capturing output (a command sent by RPC Studio, an SSH login, a package running a command), a pipe that ran out of room passed on part of its input without "Output truncated", and a redirect that lost output counted as written: the check asked about the capture underneath instead of the one that had just ended.
- `tail` of a file over 16 KB showed lines from inside its first 16 KB as though they were its last; it reads the end of the file now. `wc` and `grep` of a named file read it a piece at a time and are no longer cut off at 16 KB (`grep` of a line over 511 bytes searches its first 511 and says so). Piped input is still held whole, up to the pipe's limit.
- On a Pico W with an SSH session open, HTTPS from the board (`wget`, `pkg`, a package's request) failed for memory, "no 4080-byte block for the request", with 33 KB free. The request's working state was one 4 KB block, and the memory allocator takes a block of 2 KB or more in one piece from the top of the heap, where the TLS connection had left nothing that size. It is in pieces under 2 KB now, and the part kept for a redirect is taken only when there is one. On a Pico W with a session open, `wget` (three times), `pkg update`, and `wget` run as an SSH command all work.
- An HTTPS handshake no longer stops the board while it runs. On a Pico W one held core 0 for 3.1 s (github.com) or 1.6 s (raw.githubusercontent.com, rpc.novalabs.app) in the radio's interrupt, where nothing else ran: keys typed at the console waited that long, and `ps -s` put it down to "interrupt handler 47". A task now works through it and gives the core up every 10 ms; on a Pico W the longest stretch is 31 ms, and the console answers within 61 ms through `curl` and `update check`. (`pkg update` still pauses it about 110 ms while it writes its list to flash, as before.) A full handshake with github.com takes longer for it, 5.2 to 5.6 s against 3.6 s, because the rest of the board gets its turns; one that resumes a session is quick as before. `ps -s` says what the handshakes cost and where the longest stretch ran.
- Ctrl+C during an HTTPS handshake stops it at once, and the next request works. On a Pico W, every request after one stopped that way failed ("handshake NOT DONE").
- `update check` and `pkg update` no longer hold a core for about 2 s while the release's signature is checked (1.8 s on a Pico W's core 0, 2.4 s on core 1). The check gives the core up every 10 ms; `update check` now holds one for 51 ms at most.
- HTTPS no longer stays off until a restart after one failure to set it up ("the TLS configuration could not be made", seen on a Pico W with an SSH session open, and `pkg certs install` did not clear it). The next request tries again.

### Security

- `ntp` and `ntp sync` set the clock, and `ntp server <host>` changes a System setting, but ran for any account. They now need an admin, as `date set` does. Reading is still anyone's: `date` (which needed an admin just to show the time) and `ntp show`.
- Defining or removing an alias now needs sudo, the same as `reg set Alias.*`: an alias runs in everyone's shell before any command is looked up. `alias` alone still lists them for anyone. `sudo -l` now names every setting that needs sudo and `update channel`.

### Changed

- `tools/release.py cut --publish` refuses unless `releases/boards.json` shows every board passing pretest on the build being cut, or on an earlier one whose images it shares (only notes, the record and host tools changed since). `boards.py pretest --all --record` writes it. The build goes through `./check`.
- CI runs the host suites once instead of once per board, through `./check`, on every branch.
- The GitHub release page: a "Which file" table with the standard image for each board and the variants folded under it with what each one trades, an Upgrading section, how to check the download (`SHA256SUMS`, now with `SHA256SUMS.sig` signed by the release key), a link to the full comparison with the previous release, and Known issues folded. A milestone's title carries its codename (`RPCortex v2.0.990 "Vela II"`) and only a milestone is GitHub's Latest. After a milestone is cut, the next release is a beta again unless `release.py label final` is run.

### Known issues

- On the ESP32-S3, only WebAssembly packages install, and the repository has two so far (`hello` and `hello-rs`); htop, calc, browse, tailnet and the other native packages are built for the Picos' ARM processors. `pkg install` refuses them before downloading anything.
- The ESP32-S3 has no Bluetooth yet (no link to RPC Studio over Bluetooth, no Web Bluetooth), no microSD, no USB drive or keyboard, no network bridge, no CPU clock control (`pulse`) and no `power`; each command says it is not on the ESP32 yet. The S3 has no Bluetooth Classic at all.
- On the ESP32-S3 every OS task runs on one core, taking turns as they do on a Pico, and a task that never gives up the core is ended by the watchdog restarting the board (after 16 s). `ps` and `top` show no stack use for its tasks.
- On the ESP32-S3, `features add` and `features remove` list what each feature costs but do not switch images; one standard image is published.
- On the ESP32-S3, an HTTPS download now and then stops partway ("nothing arrived within the read timeout"), most often the first one after a restart while SSH logins are starting; the next one works.
- After a computer resets the ESP32-S3 (esptool, `rpc flash`), the first time its own USB port is opened can show the end of the boot banner typed in at the login prompt, where it reads as a user name that does not exist. Enter again gives a clean prompt.
- RPCortex Studio 1.8.0 and earlier leave an ESP32-S3 flashed over its own USB port waiting in its download mode; press its reset button or plug it in again. Later versions restart it.
- The rpc.novalabs.app Get page and browser flasher do not flash an ESP32-S3 yet; use RPCortex Studio or esptool.
- A pipe passes at most 16 KB of a command's output from one command to the next on the Pico 2 and Pico 2 W, and from 2 KB to about 7 KB on the Pico and Pico W, depending on free memory, and says "Output truncated at N bytes." The commands of a pipeline run one after another and each reader (`cat`, `grep`, `wc`, `head`, `tail`, `sort`, `uniq`) takes its whole input in memory; passing a stream would mean running the stages side by side, which is for v2.1. A redirect to a file is not limited, `wc`, `grep` and `tail` of a named file read any length, and `cp` copies a file of any size.
- On a Pico W with an SSH session open, 28 KB of memory is left in one piece, and a package larger than that which runs from memory does not load beside it ("not enough memory in one piece?"); `selftest` is one. The Pico W image without Bluetooth (`pico_w-nobt`, 14 KB more memory) leaves 47 KB in one piece with a session open. For v2.1: Bluetooth's memory reserved only while Bluetooth is on.
- On the Pico and Pico W, `help <command>` has no longer description, examples or related commands. Packed apart from the rest of help and read one page at a time they would take 4 KB of the 9 KB the Pico W has left in its firmware slot (the Pico: 11 KB to 7 KB), which is the room every later fix for those boards has to come from. For v2.1, out of the slot. Topics, search, typo correction and every command's forms are on all four boards.
- WebAssembly apps do not run on a Pico W: the runtime is 75 KB of code, loaded into memory while an app runs, and a Pico W has 50 to 55 KB free; the RP2040 has no flash slot to run it from where it is. They run on the Pico, Pico 2 and Pico 2 W, through RPC Studio as well as at the console.
- Swap.Auto pages out only what nothing points into: on these boards, the background tabs of `tabs` and an idle full-screen app's last frame. Without a memory-management unit, stacks, package code and network buffers are used at fixed addresses and cannot be moved out and back, so swap does not stretch memory without limit: on a Pico 2 W with three `tabs` at 132x40, `tailnet` in one and `htop` in another, htop gets its sandbox but not its 12 KB screen.
- In `tabs`, most terminals (xterm, GNOME Terminal, Konsole, PuTTY) keep Shift+PgUp and Shift+PgDn for their own scrollback and never send them, most desktops take Ctrl+Alt+F1..F12 before a terminal sees them, and with the mouse on (`Tabs.Mouse`) selecting text needs Shift held, as in any program that reads the mouse. The board never receives those keys; the wheel, Ctrl+B [ and Ctrl+B with a number do the same things.
- A crash report and the boot banner are printed straight to the console, under `tabs` rather than through it: they must not depend on the part of the system that may have failed. Ctrl+B r redraws.
- Run on the computer only so far: a power cut during an RP2040 update's final copy, and during a rollback's erase on the Pico 2 and Pico 2 W; the automatic recovery putting back a same-build switch (`update rollback --now` has been tried, on a Pico 2).
- Moved to v2.1: the display and `oled` on a real panel (with Nova D1); `tailnet`'s MagicDNS, exit nodes, subnet routes, IPv6, Tailscale SSH, Tailnet Lock and WireGuard cookies, and a Pico W built `--with tunnel`; native packages on the ESP32-S3.
- On the ESP32-S3 an HTTPS handshake still runs in one piece in the network's own thread, holding the network's lock, so any task that uses the network waits for it to finish.

## v2.0.971-beta, 2026-12-07

Summary: Packages built for each kind of Pico from one source, twice as fast or more on the Pico 2 and Pico 2 W, and one file that installs on any board; add or remove features from the board itself, with each one's measured size; drivers by class, and one display for every program

### New

- **Turn features on and off from the board.** `features` lists every feature, in this image or out, with the flash and RAM it costs on this board, measured. `sudo features add <name>` and `sudo features remove <name>` work out what comes or goes with it, find the published image with that set (or the nearest one with more), download and check it, and install it when you next `sudo reboot`; your files and settings stay. When nothing published has the set, it tells you the `./build.sh` line that builds it. `features cancel` forgets a waiting change, and `features available` lists what the release offers your board (docs/FEATURES.md). On a Pico or Pico W, whose firmware has no room for the switching, `features` lists the same and the change is made from a computer: the release's variant `.uf2`, or a build.
- **Modules:** features that are packages rather than part of the firmware, added and removed by `features add|remove` with no restart. The first is `scan`, the hardware scan below.
- **`driver`:** the drivers installed and in the repository, by class; `sudo driver install`, `remove`, and `sudo driver use <class> <name> [key=value...]`, which starts it now and at every boot (docs/DRIVERS.md).
- **`driver scan i2c <sda> <scl>`** says what is attached to an I2C bus and which driver goes with it. It reads; it writes only an ID register's number where every chip known at that address takes it as one, and asks for `--id` where one might not. It checks the bus idles high first, and installs nothing (the `pnp` package).
- Releases list every image for a board in `images-<board>.json`, and publish more variants: the Pico W and Pico 2 W without Bluetooth (more RAM), the Pico 2 W and Pico 2 with the drivers (in place of Bluetooth audio, and of the add-on drivers), and the Pico with the drivers instead of microSD.
- Packages are built for each kind of Pico from one source: armv6m for every Pico, and armv8m for the Pico 2 and Pico 2 W, which uses the RP2350's own instructions (hardware divide, the long multiplies, the FPU) instead of a call into the firmware for each. On a Pico 2: RPCMark (`bench`) 686,000 to 1,401,000; `tailnet`'s X25519 105 ms to 32 ms and ChaCha20-Poly1305 972 to 2641 KB/s; float-heavy code about 200 times faster (nativebench's mandel 1036 ms to 5 ms); the `wasm` runtime's float work 6 times faster. The builds are about 3% smaller. `pkg install <name>` downloads only the build the board runs best, so nothing it cannot use is stored on it. Package API 1.34 (no new calls).
- Fat packages: one `.app` holding every build of a package, for handing to somebody directly. `pkg install x.app` (and `rpc install x.app`) keeps only the build for the board, checked against the hash the file carries for it.
- `tools/pkgbuild.py <app directory>` builds a package written anywhere for every target at once and makes the fat file, with the same checks the package index makes. `pkgbuild.json` in the app's directory holds its settings (leave out a target, position-independent, a WebAssembly build to carry along). PACKAGES.md, "Building".
- `selftest` 1.3: its armv8m build checks that the floating-point registers stay with their task across a few thousand task switches.
- `top`: memory (used, free, largest block, cached), the packages holding it, flash activity and the busiest tasks, redrawn in place every 2 seconds until Ctrl+C. It needs no full screen, so it runs where `htop` has no room, such as beside `tailnet` on a Pico 2 W. `top -n 1` prints once.
- Swap.Auto: when a command, a package's call or a package's sandbox cannot get memory, and idle packages have already been unloaded, the OS now pages idle memory out to the flash by itself and brings it back when it is used. What it pages is what nothing points into while it waits: a background tab's screen and history in `tabs` (written to `/os/page`, which is read-protected and emptied at every boot), and a full-screen app's last frame (dropped, not written; the next frame redraws everything). It never pages while a file is being downloaded or written, never takes the free space below a floor (1/32 of the filesystem, at least 32 KB), and keeps to a flash wear budget sized so that paging flat out for ten years stays within the flash's rated erase cycles. On the Pico 2 and Pico 2 W, a package that asks for swap memory (`fw_vm_alloc`) with no swap set up now gets one. On by default: `swap auto` shows what it did and, when it could not, why; `sudo swap auto off` turns it off; it is also under MEMORY in `settings`. A download that brings the free space near the floor while memory is paged out says so.
- Swap in `meminfo` (a line of its own), `fetch` (a Swap line: in use, room, hits) and htop 1.4 (a Swp meter). Packages read the same figures with `fw_swap_stats` (ABI 1.35).
- **The display.** A program draws a frame and shows it, and whichever display driver is attached puts it on its panel, so a program written once works with any screen (package API 1.36, PACKAGES.md "The display"). `display` says which driver is attached and what it is showing; `display console on` shows the console's last lines on the screen whenever no program is using it, so a board with a screen and no program for it still says something useful. Only the console is shown, never an SSH or Bluetooth session, and not link mode's traffic.
- **oled**, the first display driver, a package: SSD1306, SSD1309 and SH1106 panels over I2C (`oled start`, `oled test` to find out which one you have). It sends exactly the bytes Nova D1's screen code sends, which a host test checks byte for byte.
- `selftest` checks the display calls end to end with a pretend driver (selftest 1.4).
- **System packages.** `top`, `fetch` and `settings` are part of the OS but no longer take room in the firmware: each is a package that ships with every release, installs with the firmware and loads only while it runs. They work as before, `help` knows them before they are installed, and `settings` still needs an admin. `update system` shows where they stand and `sudo update system install` installs this build's from its release, over Wi-Fi or through the computer when `rpc` or the browser tool is connected. A board that starts a build whose packages are missing fetches them by itself once Wi-Fi is up, `rpc flash` installs them after a flash, and `update install` downloads the new build's before it restarts. Typing one that is not there says what it is and how to get it. `pkg list` marks them `(system)`; `sudo pkg remove fetch` (or `sudo features remove fetch`) takes one away for good, and `sudo features add fetch` brings it back. Package API 1.37 adds `fw_sys_info`, `fw_pkg_loaded` and `fw_key_get`, what they read that was not in the API.

### Improved

- Rebuilding one package is faster: its files compile side by side (Nova D1 15.8 s to 9.1 s, the wasm runtime 8.6 s to 4.0 s).
- A swap file with nothing in it no longer holds its 8 KB cache in RAM; the cache is taken when a package first puts something in it, and given back when the last block goes.
- A package's own memory requests on a Pico and Pico W (where packages are not sandboxed) now make room before failing, as the OS's own requests do: idle packages are unloaded and caches dropped first.
- `tailnet status -v` says where the node's memory went as it came up, how many handshakes it did and the slowest, what it dropped and why, and the slowest turns of its loop; `net` lists the UDP sockets, TLS connections and tunnel packages have open and what each had to drop.
- Packages that never call `fw_malloc` can say so with `RPC_APP_F_NO_HEAP` and get a token sandbox heap instead of 12 KB for every command and task of theirs that is running.
- More room in every firmware image for what comes next, with nothing you use taken away: the firmware has 35 KB free on the Pico 2 W (was 2 KB), 37 KB on the Pico 2 (was 8), 17 KB on the Pico W (was 5) and 17 KB on the Pico (was 4). The C library's scanf and time-zone code are gone (the clock is kept in UTC, as before), more of the code that waits on a person or the flash is built for size on the Pico 2 and Pico 2 W, and three commands became system packages.

- `tailnet` 0.2 holds 115 KB instead of 145 KB on a Pico 2 W on tailscale.com, and leaves a 76 KB free block instead of 34 KB, so it loads again on a board that is in use (it was refused at 97 KB free).
- `tailnet` keeps packets moving while it does a WireGuard handshake. A rekey used to stop the tunnel for up to half a second every two minutes (worst of 300 pings a second apart: 567 ms); the same 300 pings now, three rekeys among them: none lost, worst 14.1 ms. A handshake message arriving during another's arithmetic waits for it instead of being dropped.
- A package's UDP sockets and tunnel are read without entering the network stack, and datagrams no longer hold lwIP's receive buffers while they wait.
- `ps -s` says how much of core 0's longest hold was spent in an interrupt handler, not by the task it names. On the W boards the radio's network work runs in an interrupt, and its time used to read as the shell's or SSH's: on a Pico W, "1.8 s, shell, saving the registry" was the TLS handshake of a fetch running at the same moment.
- `tools/soak.py --load` uses the board between samples the way a person does (help, files, htop, the editor, tuidemo, `tabs`, package reinstalls, updates, Wi-Fi dropped and joined again, SSH sessions) and logs anything that hangs, fails or holds a core too long.

### Fixed

- In an image built without the `drivers` feature (every standard image), `selftest`'s display check failed every step, because there is no display support to attach a driver to. `fw_display_attach` now answers -2 for "no display support in this image", `selftest` 1.5 reports the check as skipped, and `oled` 1.1 says to add the drivers feature instead of blaming another driver.

- The RP2350 kept no task's floating-point registers s16-s31 across a task switch or a move to the other core, though the firmware already parks values there in code that waits (the HTTP client keeps a 64-bit constant in one across a download). Each task's are kept now, and only for a task that has used the FPU.
- `net` with the radio off (after `wifi off`) restarted the board: it entered the Wi-Fi driver's lock after the driver was gone. Nothing takes that lock with the radio off now.
- A request whose host name did not resolve (`wget`, `curl`, `pkg update`, `update check`, a package's fetch) failed with "could not connect - no error reported; handshake NOT DONE, sent 0, received 0" and a hint about the server's certificate, or about low memory under 50 KB free. It now says the name did not resolve and how (no DNS server set, no answer in time, no address for it), and each failed lookup leaves a line in `logdump`.
- Ctrl+C at the USB console did not stop a full-screen package that waits for it (`tuidemo`, and any question box drawn with `rpc_tui.h`): the key went to the app as a keystroke and nothing else. It now stops it, as it already did over SSH and in a tab; apps that take Ctrl+C as "quit" themselves (htop, browse) are unchanged.
- An SSH login with the right key could be refused ("Permission denied", and "refused publickey" in the log) when the board was short of memory: the account's key file was read into a fixed 8 KB block, and with no such block the key counted as not listed. Seen on a Pico W with one session already open. The file is now read into a block its own size, and if even that is not there the connection is closed with "the device is short of memory and could not check the key; try again", not refused.
- `logdump | tail` showed the oldest lines of the log, not the newest, and `logdump > f` kept its first 2 KB: a pipe or a redirect kept only the first 2047 bytes of a command's output. It now keeps a sixteenth of the largest free block, at least 2 KB and at most 16 KB: 16 KB on a Pico 2 or Pico 2 W, about 7 KB on a Pico, 3 KB on a Pico W at the console. The log's 48 lines are about 5 KB.
- Writing a file, appending to one and `cp` reported success without checking that the file was committed: littlefs commits on close, and a close that failed was ignored, so the write could be gone with no error. They now fail and say so.
- The watchdog's stall guard asked the task that happened to hold core 0 to stop when the stall was the radio's interrupt doing a TLS handshake (3.2 s on a Pico 2 W joining a Tailscale network: it asked the USB console's task to stop), and at 6 s would have ended it. A stall that was mostly interrupt time is now logged as such and nobody is stopped for it.
- `wc`, `head`, `tail`, `grep`, `sort` and `uniq` said "No such file" about a file that was there when they could not get memory to read it: they always asked for 16 KB, whatever the file's size. They now ask for the file's size (up to 16 KB) and say when memory is short. Found by the soak on a Pico W with SSH sessions open, where `wc` called a 2 KB file `cp` had just written missing about one time in four.
- In the editor, Ctrl+S on a board short of memory said "could not write" as if the filesystem had refused, and kept the changes unsaved. It now gives back idle packages and tries again first, and if that is not enough says it is memory ("freeup, then ^S again"). Seen in a quarter of the soak's edits on a Pico W with an SSH session open.
- A Pico 2 W running `tailnet` restarted once in a 2-hour soak: the watchdog found core 0 stuck for 16 s waiting for a lock around memory allocation. The SDK's malloc mutex sat on top of the heap's own lock and was held with no protection from the task switcher, so a task switched out while holding it could leave the next allocation on that core waiting for good. The heap's own lock already covers both cores and interrupts; the mutex is gone (DEVICE-UNCONFIRMED that the restart is gone with it: it was seen once in about 15 board-hours).
- `pkg install` of a good package on a board short of memory said "Not a valid package: out of memory" when it could not read the package's header. It now gives back idle packages and tries again first, and if that is not enough says it is short of memory, with the free and largest-block figures.

### Security

- On the Pico 2 and Pico 2 W, a sandboxed package could reach the RP2350's GPIO, double-precision and redundancy coprocessors directly, which no memory protection covers (setting any pin, the radio's included, with one instruction). They are for the firmware only now; packages keep the FPU. `pkgcheck` refuses coprocessor instructions in either build, including the ones `objdump` prints as undefined.
- `pkgcheck` follows constants Thumb-2 builds in two halves (`movw`/`movt`) and 64-bit stores to fixed addresses, and refuses a package whose header claims another processor than its code is built for.

### Changed

- The display hub, `display` and `driver` are a build feature, `drivers`, in no standard image until Nova D1 uses the hub: a release publishes them as a Pico 2 W image without the Bluetooth audio player and a Pico 2 image without the add-on drivers (`sudo features add drivers` moves to one, saying what it leaves out) and the Pico's `nosd-drv`.
- On a Pico W, `update install` now says straight away to `rpc flash` the release's `.uf2`: its filesystem has never been able to hold an image, and the code that tried is gone, which gives its firmware about 3 KB back.
- `oled` is a display driver: `driver use display oled kind=ssd1309 sda=4 scl=5`.
- `./build.sh --without drivers` now leaves out the new drivers feature (the display hub and `driver`); the add-on drivers (NFC, iButton, sub-GHz, LoRa) are `peripherals`, or `periph`, as before. `drivers` used to be another name for them.
- The package index has a `builds` field (format 3): an entry's own `url` stays the armv6m build, so firmware before this installs what it always did. An armv8m build needs firmware with package API 1.34, and an RP2040 refuses one from its header.

### Known issues

- On a Pico W, an HTTPS request made from inside a package can fail with "not enough memory" while that package and a link session from a computer are both loaded: during `selftest` the largest free block is about 17 KB. Built-in commands are not affected: `update check`, `pkg update` and `pkg install` work over Wi-Fi and through the computer. This is a regression from 2.0.884 and the next build addresses it.

- Switching to an image of the same build on a Pico 2 or Pico 2 W (the usual `features add`) cannot fall back by itself: the boot ROM clears the copy it leaves. A later build keeps the old one, as updates do. docs/FEATURES.md has the two ways to close this.
- Installing an armv8m build by name from the repository, and a fat package or an armv8m build refused on a Pico or Pico W board, have been run on the computer only so far; fat packages, the armv8m builds (Nova D1 from the flash slot included) and the FPU check have run on a Pico 2.
- `run x.app` does not take a fat package; install it with `pkg install`.
- Swap.Auto pages out what nothing points into, which on these boards is the background tabs of `tabs` (and, dropped rather than written, a full-screen app's last frame). Stacks, packages and network buffers cannot be paged without an MMU, so it does not stretch memory without limit: on a Pico 2 W with three `tabs` at 132x40, `tailnet` in one and `htop` in another, htop now gets its sandbox but not its 12 KB screen. On a Pico and Pico W, which have no `tabs`, nothing is written to page files at all, and no swap file is started for a package: Swap.Auto there only drops an idle full-screen app's frame.
- htop 1.4 needs this firmware (ABI 1.35).
- The display and `oled` have run on a Pico 2 W and a Pico 2 through the real calls, but not yet on a real panel. Nova D1's GUI keeps its own screen code for now; `oled` will not start while it runs.
- On a Pico W, each HTTPS connection stops everything else on core 0 (the USB console, SSH sessions, the shell) while the TLS handshake's arithmetic runs in the radio's interrupt: 1.6 s for raw.githubusercontent.com and 3.6 s for github.com, measured with `ps -s`. Nothing is lost and the watchdog allows 16 s, but typing and SSH output pause. The Pico 2 W does the same for about 3 s when `tailnet` connects to its control server.
- A redirect or a pipe keeps at most 16 KB of a command's output on the RP2350 boards, and from 2 KB to about 7 KB on the RP2040 boards, depending on free memory: `cat a b > c` stops there and says "Output truncated at N bytes." `cp` copies a file of any size.
- A line typed at the prompt can be at most 127 characters; a longer one is refused whole ("That line was too long to take in whole"). Lines sent by RPC Studio (`rpc exec`) are not limited this way.

## v2.0.884-beta, 2026-12-06

Summary: Join a Tailscale network with the new `tailnet` package (Pico 2 W), scroll back through each tab's history with the mouse wheel, choose between stable and rolling updates, and more firmware room on every board.

### New

- Update channels. `update channel` shows which release list a board follows, and `sudo update channel stable|rolling|default` changes it. **rolling** gets every release, betas included; **stable** gets milestones only, the first being the finished v2.0 "Vela II", then v2.1. Left unset, a beta image follows rolling and a final image follows stable. Until v2.0 is out there is no stable release, and `update check` on stable says so.
- `tailnet`, a package that joins the device to a Tailscale network (tailscale.com or a self-hosted Headscale): `sudo tailnet up --authkey <key>` gives it a 100.x address, and its SSH server and other services answer on it from every machine on the tailnet, directly when the network allows and through Tailscale's relays when it does not. `tailnet status` shows the connection, the relay and each peer's path; `tailnet ping <ip>` pings through the tunnel. `--authkey-file` keeps the key out of the shell's history, and `sudo service add tailnet run` starts it at every boot. Pico 2 W only (apps/tailnet/DESIGN.md says why the Pico W cannot hold it). Tried on a Pico 2 W on tailscale.com and on Headscale: SSH to its 100.x address works directly and through a relay.
- Packages can open outbound TCP and TLS connections (`fw_tcp_connect`, the TLS one verified against the board's roots), use UDP (`fw_udp_open`, `fw_udp_send`, `fw_udp_recv`, `fw_udp_close`) and give the device a tunnel interface whose far side is the package (`fw_tun_open`, `fw_tun_read`, `fw_tun_write`, `fw_tun_close`). ABI 1.33. They are the `tunnel` feature, in the Pico 2 W's standard image and left out of the Pico W's (`./build.sh pico_w --with tunnel`).

### Improved

- More firmware room on every board: help's pages are stored packed and unpacked only while `help` (or a usage message) is on screen. The Pico W has 11 KB left in its slot instead of 6, the Pico 13 instead of 9. The unpacked pages take about 10 KB of memory for the length of the command, 14 KB with the longer pages on the RP2350 boards, and help still lists every command if that memory is not there.
- A full-screen app (htop, the editor, browse) that is short of memory when it starts now unloads idle packages, and gives back the history `tabs` keeps, before it is refused.
- A package too big for the package cache no longer keeps a copy of its data for it while it runs. The copy is what lets a cached package start fresh, and a package over an eighth of the memory is never cached; the `tailnet` node held 54 KB that way (on a Pico 2 W, free memory with it running went from 59 KB to 96 KB).

### Fixed

- A `sudo` that cannot ask for its password (a line from `rpc exec`, RPC Studio or a script run by a program) now stops the rest of the line. The rest used to run without it before the computer sent the password and the line again, so `sudo pkg install x; rm x` deleted x before the install could use it. RPC Studio 1.7.1 also sends the password first for a line that says `sudo`, so nothing in it runs twice.
- In `tabs`, the mouse wheel scrolls back through what a tab printed, as it does in a terminal without tabs. `tabs` draws on the terminal's alternate screen, which keeps no scrollback, and reads the mouse so a click can pick a tab, which sends the wheel to the board; there it was dropped. Each tab now keeps the lines that scroll off its screen, in its own history, and the wheel, Shift+PgUp and Shift+PgDn move through it, with the bar saying how far back the view is. Any other key, or new output in the tab, returns to the live screen. Ctrl+B [ (or Ctrl+B PgUp) is a scroll mode, as in tmux: Up, Down, PgUp, PgDn, g and G move, the view stays put while output arrives, and q or Escape leave. In a full-screen program that does not read the mouse, the wheel sends Up and Down, as GNOME Terminal does (and xterm with alternateScroll). The history is kept compactly (about 30 to 45 bytes a line, colours included) and grows only as lines arrive, up to `Tabs.Scrollback` KB per tab (also in `settings`): 16 KB on a Pico 2 W and Pico 2, a few hundred lines, 4 KB on a Pico, and none on a Pico W, where two tabs and htop already take 93 of its 100 KB (`reg set Tabs.Scrollback 4` turns it on there, and then htop may not start beside two tabs). It stops growing when free memory runs down to what `tabs` keeps back for commands, and when a full-screen app or a package cannot find room, a tab's history is given back, after idle packages. It adds about 4 KB to `tabs` in flash, so on a Pico too `tabs` now needs `--without sd` beside it (`./build.sh pico --with tabs --without sd`, 5 KB left).

### Security

- `/os/tailnet`, where the tailnet package keeps the device's machine and node keys, is read only with sudo, like `/os/ssh`: whoever reads those keys can join the tailnet as the device.

### Changed

- In `tabs`, Ctrl+B [ is the scroll mode now, as in tmux; Ctrl+B < and > still scroll the bar, and Ctrl+B ] does nothing.

### Known issues

- Most terminals (xterm, GNOME Terminal, Konsole, PuTTY) keep Shift+PgUp and Shift+PgDn for their own scrollback and never send them, so in `tabs` they scroll the tab only in a terminal that passes them on. The wheel and Ctrl+B [ work everywhere.
- `tailnet` does not do MagicDNS, exit nodes, subnet routes, IPv6, Tailscale SSH or Tailnet Lock, and does not answer a peer's WireGuard cookie (sent only under a handshake flood; the handshake is retried). The ESP32-S3 builds with `--with tunnel` but does not load native packages yet, and a Pico W built `--with tunnel` has not been run.

## v2.0.864-beta, 2026-12-06

Summary: Free memory stays in one piece. The Pico boards have a new memory allocator that keeps small, long-lived blocks at one end and large ones at the other, so the free space between them is one block a TLS connection, a package or a full-screen app can use.

### New

- `meminfo -v` says where the free memory is: the free middle, and how much sits in holes below and above it.
- `ps -s` lists the longest any task held a processor core without letting others run, and the longest any task waited for one, with what the device was doing at the time. `ps -s reset` starts over.
- `time -v <command>` says where the time went: every step of loading and running a package, with how long each took.
- A measuring build that records every memory allocation for a computer to replay (`cmake -DRPC_HEAPTRACE=ON` and `tools/heaptrace.py`), for finding what breaks memory into pieces.
- `help` is rebuilt so things can be found. On its own it shows eleven topics (files, memory, system, tasks, network, packages, users, devices, recovery, shell, apps) with a few key commands each, on one 80x24 screen. `help <topic>` lists a topic's commands; `help <command>` shows every form, who may run it (from the command's own sudo rules), its other names, related commands and examples. Anything else is a search: `help paging`, `help page` and `help memory` all lead to `swap`, `help delete` to `rm`. `help -s <word>` and `apropos <word>` search on purpose, `help -a` lists everything, and a typo gets "Did you mean swap?", at the prompt too.
- Installed packages' commands and WebAssembly apps are listed under `help apps`, each with its help line, and `help <command>` answers for them without loading the package.
- `tabs` puts several shells in one terminal, the USB console or an SSH login, the way a Linux console's Ctrl+Alt+F1..F6 or tmux does. Each tab is a shell of its own, with its own screen, Ctrl+C, directory and sudo grace, and a full-screen app (htop, the editor, browse) runs in one while the others carry on. A bar along the top shows the tabs, the one in front standing out and a `+` on one with news, and on the right the time (or the uptime, before the clock is set), CPU, memory, free space and disk activity, dropped from the right when the window is narrow. Ctrl+B c opens a tab, Ctrl+B x closes one, Ctrl+B n and p or Alt+Left and Right move between them, Alt+1..9 or Ctrl+B 1..9 jump, Ctrl+B , renames, Ctrl+B < and > scroll the bar, Ctrl+B d leaves and Ctrl+B ? lists them all; a click on the bar picks a tab. The window's size is followed, on the console too. `Tabs.Prefix`, `Tabs.Widgets` and `Tabs.Mouse` (also in `settings`) change the prefix, the figures and the mouse. A tab costs about 13 KB of memory at 80x24 (its 8 KB stack and its screen), and a new one is refused, with the numbers, when it would leave too little for commands: a Pico has room for seven, a Pico W three at the console (htop still runs beside two) and two over SSH, where not even the editor fits beside one. In the standard images of the Pico 2 W and Pico 2; `./build.sh pico --with tabs` builds it in (about 15 KB), and on a Pico W `--with tabs --without sd`, which is the only way it fits there.
- `iostat` says how busy the storage is, the way a disk activity light or Windows' "active time" does: of the last second, how much the flash (and the SD card, on an image with one) spent working, how much was read and written, and how many operations that took. `iostat 1` repeats every second until Ctrl+C; `iostat -t` adds the totals since boot. Every read, program and erase is timed where it reaches the device, so littlefs's own housekeeping, package slot and update writes and the swap file all count.
- htop has an `IO` meter under `Mem` and `Dsk`, sysmon a `Disk IO` row (and `Card IO` with a card in), and `fetch` a `Disk IO` line.
- Packages can read the same figures with `fw_storage_io` (ABI 1.32). htop 1.3 and sysmon 2.4 use it.

### Improved

- Packages start again instantly. A package that has just finished stays in memory while there is plenty free (up to four, at most an eighth of the memory), and is the first thing given back when anything needs the room. `calc` takes 1 ms the second time instead of 15. It starts each time exactly as a fresh copy would. `meminfo`, `apps` and `freeup` show these packages as cached.

- With the power governor lowering the clock (on battery, or `power governor on`), a key or a command brings it back to full speed at once instead of up to a quarter of a second later.
- SSH sessions send each piece of output straight away instead of holding it for the client's acknowledgement of the last one, which a client that acknowledges slowly (Windows) turned into pauses while a full-screen app drew.
- Commands that change a setting no longer wait for the flash. The registry is written about a second after the command, while a prompt (or a connected computer's link, or an SSH prompt) is idle, instead of before the prompt comes back. On a Pico 2 W, 144 ms of the 172 ms `calc 1+1` took was that write, and htop's exit spent 128 ms on it; on a Pico 2, `calc` now takes 15 ms. Setting a value to what it already is writes nothing at all. A restart or update writes anything waiting first. Pulling the power within about a second of changing a setting can lose that one change; passwords, accounts, autonomy and Wi-Fi settings are still written at once.

- Memory no longer breaks into pieces with use. On a Pico 2 W running htop in one SSH session while another runs three benches, a package update, HTTPS, browse and two WebAssembly apps, the largest free block was as little as half of what was free and is now 94 to 96% of it (with htop open: 87 of 170 KB before, 161 of 168 KB now). The Pico 2 and the Pico keep 97 to 100% through an hour of use.
- The top of the heap is no longer split in two. newlib's allocator gave memory back to the system and asked for it again in a way that left free space either side of a line it could not use as one block; a 94 KB request could fail with 131 KB free there.
- The terminal's copy of a full-screen app's screen can be moved to join free space together while the app runs.
- `meminfo`'s largest block is exact and instant; it no longer asks for memory it expects to be refused.
- Commands that print their usage (`wifi`, `pkg`, `update`, `swap`, `grep`, `task` and about forty more) print it from help's table, so a command and its help page cannot disagree. Help lines that only repeated the usage (`kill <pid>`, `grep <pattern> <file>`...) now say what the command does.
- A full-screen app can be open on each terminal at once: htop at the console while the editor runs over SSH, or one in each tab of `tabs`. It used to be one for the whole board, and the second was turned away with "already open on another terminal". Two on the same terminal are still refused.
- The free space htop, sysmon and `fetch` show is measured again only when the filesystem has changed or five seconds have passed. Measuring it walks every file, and asked every second it was most of the reading an idle board did.

### Fixed

- An empty password at the console's login goes back to the Username prompt ("Login abandoned."). It used to ask again forever, so a console left halfway through a login (a tool cut off between the name and the password) could only be freed with the right password.

- A long `cp` held its core for the whole copy: on a fullish filesystem a 200 KB copy ran 5.5 s without letting anything else on that core run, and in an SSH login the watchdog then asked the session's shell to stop. The copy now lets other tasks run every 4 KB.
- The editor leaves when it is asked to stop (`kill`, a closed SSH login), rather than waiting for keys that are never coming.

- Colours in full-screen apps were one step off: red came out black, green red, cyan magenta, so htop's green header was red and sysmon's warnings the wrong colour. They are the colours the apps ask for now.
- Writing files no longer freezes everything else for a second at a time. A command writing a few files held a processor core for up to 1.4 s, while USB, the network and SSH on that core waited; it now lets them run between flash operations. In a ten-minute mixed session on a Pico 2 the longest hold went from 1.40 s to 0.12 s. A line of several commands also lets other work in between commands.
- `sleep` no longer keeps a processor core busy while it waits; other work on that core runs meanwhile.
- A full-screen package that ignores requests to stop can no longer outlive its SSH session or a `kill`. tuidemo left on a dropped connection kept running for good, using a sixth of a core, and its session's memory was never given back. Now a package still running two seconds after it was asked to stop has its command ended, and the screen it held is given back. tuidemo 1.4 and the dialogs in `rpc_tui.h` stop by themselves.

### Security

### Changed

- The Pico W image with Bluetooth Classic is now `pico_w-btc-nosd`, without the microSD driver: with it, the image is 6 KB over the Pico W's slot. A board on the earlier `pico_w-btc` image moves to it with `sudo update online --variant btc-nosd`; a plain update would warn and install the standard image, without Bluetooth Classic.

### Known issues

- Ctrl+Alt+F1..F12 do not switch tabs: most desktops take them before a terminal sees them. Ctrl+B and Alt are used instead.
- With the mouse on in `tabs` (`Tabs.Mouse`), selecting text in the terminal needs Shift held down, as in any program that reads the mouse.
- Something a program prints straight to the console without going through the output layer (the boot banner, a crash report) lands on top of `tabs` at the console; Ctrl+B r redraws.
- On a Pico or Pico W, a package running from RAM leaves a hole of about 13 KB above itself while it runs (the loader's working buffers were taken before it), so an HTTPS connection beside a running package can still find no block big enough.
- On the Pico and Pico W, `help <command>` has no longer description, examples or related commands: their firmware slots have the least room. Topics, search, typo correction and every command's forms are there on all four boards.

## v2.0.838-beta, 2026-12-06

Summary: Packages are in memory only while something uses them, and a board short of memory makes room instead of dropping a package's sandbox. A Pico 2 W that could not run `pkg update` after an hour of use now keeps over 140 KB free through the same load.

### New

### Improved

- Every package is loaded only while it is used. One that sets `RPC_APP_F_ON_DEMAND` goes the moment its command returns; one with no flag (every package built before) after 20 seconds unused; one that sets the new `RPC_APP_F_RESIDENT` stays. A task it started keeps it loaded until the task ends, so `httpd bg` still serves. On a Pico 2 W just booted, Nova D1, httpd, probe, tuidemo, bench and greet held 116 KB between them and the heap had 102 KB free; now nothing is loaded and 233 KB is free.
- greet, bench, probe, tuidemo, stress, havoc and httpd load only while their command runs (`RPC_APP_F_ON_DEMAND`).
- When memory is short, the stacks and heaps kept for packages between runs are given back first, then idle packages one at a time, least recently used first, and whatever needed the memory (a package's sandbox, loading a package, an HTTPS connection) tries again after each. On a Pico 2 W with htop running over one SSH session and bench run three times in another, `pkg update` failed with "not enough memory" (42 KB free, 32 KB in one piece); it now works, with 144 KB free.
- The kept stacks and heaps go back after 10 seconds unused, not when the session ends: a shell never ends, and each SSH session or console that had run a package held 23 KB that way for as long as it stayed logged in. Seen on a Pico 2 W: 25 seconds after `bench`, in the same session, the 23 KB and bench were both back (217 to 242 KB free).
- A package loaded into RAM reserves call veneers for what it imports, not one per relocation up to the whole ABI (206 of them, 3.3 KB): probe went from 9.6 KB to 7.2 KB, calc from 10 KB to 7.1 KB, bench from 2.5 KB to 1.7 KB.
- `apps -v` shows what each loaded package holds (its code, in RAM or in flash, its data, its veneers) and why it is still loaded. `freeup` also unloads the packages nobody is using.
- Wi-Fi's link watch runs on the governor's tick instead of on a task of its own that slept for the whole uptime on an 8 KB stack; the stacks of finished tasks are given back at the login prompt too. A Pico W has 55 KB free at rest instead of 43, and 41 KB instead of 28 with an SSH session open.
- 5 KB less fixed RAM on every board: the package installer's memo and the table of commands that load when used are on the heap only while needed. The table also holds 96 commands instead of 32.
- `sudo memfrag <KB>` breaks the heap into holes of that size on purpose (and `memfrag off` undoes it), to see how the board behaves when memory is free but not in one piece.
- `fetch` says how busy the CPU is right now (sampled over a quarter of a second, as `ps` does), on the CPU line.

- `pkg info` says how to run a package: a `Commands` line with every command an installed package gives the shell (browse: `browse, www, ask`), and a WebAssembly app's name. It also describes a package installed from a file that no repository lists, instead of saying there is no such package.

### Fixed

- An HTTPS connection that failed for want of memory was reported as an untrusted certificate ("its certificate does not lead to a root this board trusts") when a built-in root could not be parsed or its signature check ran out of memory. It now says it was memory, names which of the three things a connection needs was missing in the log, and makes room and tries again first.
- `pkg remove` forgets the commands of the package it removed, so typing one no longer tries to load a package that is gone.

### Security

- A package no longer runs with the OS's full privileges because there was not enough memory for its sandbox ("Not enough memory to sandbox 'bench' — it is running with full privileges"). The board makes room first; if that is not enough, a person at a terminal is told what the sandbox protects and asked "Run bench without its sandbox? [y/N]", where Enter, Ctrl+C and anything but y or yes mean no. Where nobody can answer (rpc exec, a script, a service, a startup line, a background job, a package's own task) it is refused with the reason. Seen on a Pico 2 with the heap broken into 6 KB pieces.

### Changed

- A package cannot replace itself from inside one of its own commands: `pkg install` run that way (`novad1 selfupdate` with the screen stopped did) is refused with a line saying to run it at the prompt. It used to unload the package under the very command that was running it.

### Known issues

- A Pico W with an SSH session open still cannot make an HTTPS request: the handshake needs about 38 KB in one piece and the session leaves 31 KB at that point. Over the console, with no session, it works.

## v2.0.822-beta, 2026-12-06

Summary: Installing a WebAssembly app from the repository brings the runtime it needs along with it.

### New

### Improved

- `sudo pkg install hello` for a WebAssembly app from the repository installs the `wasm` runtime first when it is missing, instead of stopping and naming a temporary download file. Seen on a Pico 2: the runtime, then the C and Rust examples, installed and ran by name.

### Fixed

### Security

### Changed

### Known issues

## v2.0.815-beta, 2026-12-05

Summary: WebAssembly apps, written once in C or Rust and run on every Pico but the Pico W; widgets for full-screen packages; a board starts its services and SSH before the login prompt; an overlong command line is refused instead of cut short.

### New

- **Widgets for full-screen packages** (`include/rpc_tui.h`): a scrolling list, a line of text to type into, a menu, a yes/no box, a prompt, a message, a progress bar and a key-hint bar, drawn from the screen's size every frame so a resized window just works. A header a package includes; no new firmware call, so it works with the firmware already out. tuidemo 1.2 is rewritten on it as the example to start from.
- **WebAssembly apps.** One `.wasm`, written in C or Rust, runs on a Pico and a Pico 2 W alike, and cannot reach the OS's memory even on an RP2040, where native packages run with the OS's own privileges: every call it makes to the outside world goes through checks against its own memory. `pkg install hello.wasm` installs one and `hello` runs it; `pkg list` marks them, `pkg remove` removes them, and Ctrl+C stops one that loops for ever. They run on the `wasm` package (WAMR's interpreter), installed from the repository with `pkg install wasm` and in memory only while an app runs; the image itself gains about 4 KB for `pkg` to handle them. An app has up to 64 KB, 40 KB on a Pico at the console, and integer work runs about 50 times slower than native code. `wasm-sdk/` has the C header, the Rust crate, build scripts and examples; PACKAGES.md, "WebAssembly apps", is the reference. Not on the Pico W (too little memory) or the ESP32-S3 yet.
- **A package can ask for a larger heap** (`RPC_APP_HEAP_KB` beside its flags). On a Pico 2 or Pico 2 W a sandboxed package's heap was always 12 KB; it now gets what it asks for, as far as the board can spare it, for the length of each call. No new call: older firmware ignores it.

### Improved

- **A board starts everything before its login prompt, not after.** Installed packages, services, startup items, the SSH server and the Bluetooth link used to wait until somebody logged in at the console, so a Pico W or Pico 2 W on a charger, with nobody at a cable, could not be reached over SSH at all. Now the login prompt comes last. First-run setup still comes first, and a maintenance boot still starts nothing. Seen on a Pico 2 W: restarted with nobody at the console and its login prompt still waiting, an SSH login worked 45 seconds later.

### Fixed

- **A command line longer than the console takes (127 characters) ran with its end cut off.** The keys that did not fit were dropped without a word, and Enter ran what was left: a long line ending in `rm /home/...` could hand `rm` a shorter path than the one typed. The console now rings the bell at the first key that does not fit, and at Enter says the line was too long and runs none of it.

### Security

### Changed

### Known issues

- A Pico W is short of memory for HTTPS from inside a package while its SSH server is on, even through RPC Studio's network bridge: about 38 KB is left in one piece and a TLS connection needs more. `ssh server off` gives it back. `wget` from the shell is not affected.
- WebAssembly apps do not run on a Pico W: its free memory (about 43 KB) is less than the runtime (75 KB of code, loaded while an app runs).
- **WebAssembly apps do not start through `rpc exec` on a Pico or Pico 2 W.** EXEC keeps a quarter of the free memory for its output while the command runs, and what is left does not hold the runtime and an app. At the console they run. `rpc install` of a `.wasm` works, but cannot have the runtime check it first; running it does.

## v2.0.789-beta, 2026-12-05

Summary: Swap on a microSD card now survives the card being pulled out, and knows its own card when it comes back.

### New

### Improved

- **Swap on a microSD card survives the card being pulled out.** While it is out, reads and writes that need the card fail cleanly, and the pages changed in the cache wait in RAM. Put the same card back and swap carries on with nothing lost; `swap` says how long it was out and how many pages are waiting. Another card, or the swap file changed on a computer, is never taken for it: the first sector of the file now carries an id written when swap starts, and a mismatch means that swap is gone, said in the log, with a fresh one started once the packages holding its blocks let go. A card swap that could not start at boot because there was no card starts when the card is in. Tested on the computer against a pretend card that is pulled, put back and swapped; not yet on a real card (DEVICE-UNCONFIRMED). A swap file made before this loses its first 1 KB to the header.

### Fixed

- An HTTPS request the board had no memory for (a TLS connection needs tens of KB) was reported as "could not connect", as if the server had refused. It says "not enough memory" now.

### Security

### Changed

### Known issues

- On a Pico W joined to Wi-Fi, an HTTPS request from inside a package (selftest's https check, for one) can fail for memory: with Wi-Fi up the Pico W has about 43 KB free, a TLS connection needs about 45 KB, and a running package holds some of what is left. `wget` from the shell works, and so does any request through RPC Studio's network bridge. The Pico 2 W is not affected.

## v2.0.785-beta, 2026-12-05

Summary: Swap memory on flash or a card, a Pico W image with Bluetooth Classic beside SSH, a feature manager, a build-time check on every package, windows that follow an SSH resize, and restarts over SSH that finish and keep the session.

### New

### Improved

- selftest 1.2 checks swap memory from a package: 24 KB through the cache came back exactly on a Pico, a read past the end and one after freeing were both refused.
- `features` on a board whose storage cannot hold a firmware download (a Pico W) says to use `rpc flash` instead of an update that cannot work there.

- **Full-screen apps follow an SSH window as it is resized.** The board already heard every window change; it now tells the app (`FW_EV_RESIZE`, API 1.31), with the app's screen resized first. browse 1.5 lays the page out again at the new width and keeps the reader near the same place (checked over SSH on a Pico 2 W: 80, then 60, then 100 columns, re-wrapped each time), and the editor and `settings` follow too. A package built before 1.31 is not sent the event and keeps its size. A serial terminal never reports a resize; Ctrl+L still asks it.

- **Swap: memory that lives in a file.** `sudo swap on` makes a swap area on internal flash (a folder of 4 KB chunks, 256 KB unless a size is given), and `sudo swap on /sd/swap.bin` uses a file on a microSD card, made once on a computer and then written in place. It starts again at every boot. Packages use it through `fw_vm_alloc`, `fw_vm_read`, `fw_vm_write` and `fw_vm_free` (ABI 1.31): a block of any size, of which only the pages in use (an 8 KB cache) are in RAM, written back only when changed. On a Pico, 48 KB through the 8 KB cache wrote at about 18 KB/s and read back at about 65 KB/s with every byte right, and swap came back after a restart. Neither chip can page by itself (there is no MMU), so this is memory a program asks for, not memory that moves on its own. The card's in-place writing is not yet confirmed on a card. `swap test` checks it on a board.

- **`features`** says what this image was built with, what the board could have and how to change it. Releases publish named variants beside the standard images (the first: a Pico W with Bluetooth Classic beside SSH, `btc`); `features available` lists what the current release offers this board and `sudo update install --variant <name>` moves to one (`standard` goes back). A board running a variant is updated to the same variant instead of quietly losing what it was built with.
- **Every package is checked before it exists.** The build refuses a package that calls outside the ABI, carries a relocation the loader does not apply, turns interrupts off, writes core registers, makes its own supervisor calls, or uses a fixed address in the peripherals, flash, the OS's RAM or the boot ROM (`tools/pkgcheck.py`); the package index refuses one too. On an RP2040 a package runs with the OS's privileges, so this is the check that comes before a board stops. It is a lint, not a proof, and PACKAGES.md says so and why.

- **A Pico W can have Bluetooth Classic and SSH together.** Classic and the speaker audio on top of it are separate features now (`btclassic`, `btaudio`): most of Classic's 45 KB was the audio. `./build.sh pico_w --with btclassic` keeps SSH and the microSD driver with 18 KB of the slot to spare, and `bt scan classic` on it found two Classic devices, the first time Classic discovery ran on a board. The audio fits too, without the microSD driver (`--with btaudio --without sd`). Asking for a feature now brings what it needs.

- **SSH clients are told before the board restarts.** `reboot`, `update` and a rollback end each SSH session with a reason ("the board is restarting") and a proper close, so `ssh` returns at once instead of holding a connection to a board that has gone until its own timeout, a minute or more. The SSH server comes back with the board, a few seconds after Wi-Fi does. RPC Studio's `rpc ssh` logs back in by itself after such a restart.

- `ps` has a CPU% column: each task's share of a core, measured over a quarter of a second, with the total under the list covering the same window. The old CPU column, the time a task has used since it began, is TIME now.
- `fetch`'s RPC mark leans like v1's PicoFetch logo.

- **Full-screen apps need half the memory they did.** Their screens were always sized for the largest terminal (100 by 40), 12 KB each and two per app, whatever the window; they are sized to the terminal now (5.8 KB each at 80 by 24) and grow when the window does. On a busy Pico 2 W `browse` could not get the memory for its screen even with 117 KB free; with this and the next change it opens.
- **`ask` is a package of its own** (ask 1.0, and browse 1.4 without it). Inside browse its 14 KB of buffers loaded with every page view. Someone who used `ask` installs it with `sudo pkg install ask`.
- `freeup` says what is holding memory: each package that stays loaded, with its size, and that `unload <name>` frees it. A full-screen app that cannot get its memory points there too.
- `which` knows a package's command that loads when it is used (it said "not found").

### Fixed

- **`reboot`, `update` and the other restarts typed over SSH could stop themselves instead of the board.** Before a restart or a firmware write the OS stops the second core, and a command typed over SSH usually runs on that core, so it stopped itself: on a Pico 2 W `sudo reboot` over SSH left the board up with its SSH server stood down (nobody could log in until it was unplugged), and an `update` started over SSH could stop part-way. Every place that stops the second core now moves to the first one before it does, or refuses before anything is written. Confirmed on a Pico 2 W: `sudo reboot` over SSH restarted it, and `rpc ssh` was logged back in 13 seconds later.

- `RPC_TEST_MANIFEST_URL=... ./build.sh` named the image once per argument (`pico_w-btc-testlist-testlist-testlist`).

- **The recovery ladder no longer formats a filesystem that mounts.** With no saved firmware to fall back to (the usual case on an RP2040), its last rung erased every file. On a Pico W whose warm restarts were looping, that took every account, setting and saved network, and the loop went on: a cold start then came straight up on the same firmware. Now it keeps starting with nothing loaded, deletes nothing, and says to unplug the board and plug it back in. A filesystem that does not mount is still rebuilt, as before.
- A boot that hangs is now reported at the next start with the step it reached ("Reached: boot: starting USB  <- it stopped here", and in `logdump`). Until now a hang during boot left nothing behind, because the black box only named tasks, and there were none yet.

- An SSH client that went without closing (a laptop shut, Wi-Fi lost) kept its session, one of the two places, until the board restarted; two of them and nobody could log in. After 30 seconds without a byte the board asks the client to answer, which an idle client does, and after two minutes with no answer the session ends.

- The first HTTPS request to a host after a while could fail with "the connection closed; handshake NOT DONE" while the next one worked: a kept TLS session the server no longer honoured failed the handshake instead of falling back. Such a request now tries once more at once with a full handshake, and the log says so.

- The CPU total (`ps`, `sysmon`) counted the idle loop as work: an idle Pico 2 W read 39% busy while every task under it showed under 2%. It reads 1% now. The clock governor already left the idle loop out.

### Security

### Changed

### Known issues

## v2.0.769-beta, 2026-12-04

Summary: SSH on the Pico W, microSD and a network off switch on every board, the Pico and Pico W tested for the first time, and repeat HTTPS about four times faster

### New

- **SSH on the Pico W.** `sudo ssh server on`, then `ssh root@<its address>` over Wi-Fi, as on the Pico 2 W. To make room, the Pico W's standard image leaves out Bluetooth Classic, which only the speaker player (`btaudio`) and `bt scan classic` use; Bluetooth LE stays, and with it the Bluetooth link to RPC Studio, LE scanning and advertising. Classic is now a feature of its own (`btclassic`): `./build.sh pico_w --with btclassic --without ssh` builds the old mix. With SSH and microSD both in, the Pico W has 44 KB of its firmware slot left.

- **microSD on every board.** The SPI microSD driver (`sd`, a card mounted at `/sd`, read-only) was on the Pico 2 and Pico 2 W only; it is on the Pico and Pico W too now (about 10 KB of each). `sd pins` shows which pins it uses and `sd pins <cs> <sck> <mosi> <miso>` changes them, refusing a combination the chip's SPI cannot do. The default is SPI0 with SCK on GP18, MOSI GP19, MISO GP16 and the card selected by GP9.
- `time <command>` says how long a command line took, as on Unix.

### Improved

- **A Pico W or Pico 2 W plugged into RPC Studio reaches the web even when it is not on Wi-Fi**: commands typed at it (`pkg`, `wget`, `update`, `browse`) use the computer's connection, as a Pico or Pico 2 always has. A board that is on Wi-Fi keeps using Wi-Fi, with its own address, exactly as before. On a Pico W it is also the faster way: Wikipedia over the computer's connection took 1.0 s against 5.3 s over the board's own Wi-Fi, where the small chip does the encryption itself.

- The Bluetooth link on the Pico W costs 8 KB less while it is on (a smaller send buffer and task stack, both measured), and the link was tested end to end on a Pico W for the first time: pairing, the handshake (1.1 s), commands, a 3 KB answer, and a tampered record ending the connection.
- **The Pico W has 25 KB more memory**: 96 KB of heap instead of 71 (leaving Bluetooth Classic out gave the last 4). The network keeps a fixed pool of receive buffers, sized for the Pico 2 W; on the Pico W it is now 18 buffers instead of 32. Downloads are no slower (a 151 KB file over HTTPS took 2.7 to 3.4 s either way), and HTTPS through RPC Studio now works there: GitHub, Wikipedia and api.github.com failed before with "certificate does not lead to a root this board trusts", which was really the board running out of memory while reading the root certificate.

- **HTTPS to a server you used a moment ago is about four times faster.** The full TLS handshake was most of every request: half a second of a 0.6 s download from GitHub, 1.3 s of 1.6 s from Google. The board now keeps the last session with each of four servers and offers it next time, and a server that takes it skips the key exchange and the certificate chain. Measured on a Pico 2 W, repeat downloads went from 0.6 s to 0.13 s from raw.githubusercontent.com, from 1.5 s to 0.33 s from www.google.com and from 2.4 s to 0.67 s from en.wikipedia.org, the same from the console and over SSH. (api.github.com does not resume sessions, so it is unchanged.) pkg, updates, browse and ask all talk to the same few servers in runs, so they all gain. A session is only offered to the server it came from, and only one from a handshake that verified is kept; about 2 KB of memory for four.

- The Pico W's firmware has room again (19 KB was left in its slot), which is what SSH and microSD now use. Its standard image leaves out the add-on board drivers (NFC, iButton, sub-GHz and LoRa, which Nova D1 uses on the Pico 2 W) and the built-in package list, as the Pico's already does; `./build.sh pico_w --with peripherals` still builds them in, and `pkg update` fetches the list over Wi-Fi the first time it is wanted. MD5, which nothing used, is gone from every image's TLS library (4 KB).

### Fixed

- Anything sent to a board over USB in exactly 64 bytes (or 128, 192...) with a pause after it waited until the next thing was sent: an `rpc exec` or RPC Studio command of exactly 58 characters hung until it timed out, and a paste of exactly 64 bytes into a terminal sat unseen until the next key. On every board since the USB receive buffer was raised to make uploads faster (the link's pipelined uploads). What the board receives now completes packet by packet again. Downloads keep their speed (a 256 KB file in 2.1 s on a Pico); uploads give some of theirs back (38 KB/s, from 53).

- On the Pico W, installing a package from RPC Studio (or anything else run through the link) failed with "out of memory" while it worked at the console. The link kept 32 KB for the command's output, out of a 71 KB heap. It now takes at most a quarter of what is free: still 32 KB on the other boards, 8 KB on the Pico W.

- On the Pico and Pico W (RP2040), every firmware flash was reported at the next start as a crash: "Last restart was the WATCHDOG - something stopped responding", and a crash report in /os/crash.log naming the usb task. The RP2040 boot ROM restarts the chip through the watchdog and marks it differently from the RP2350's, and that mark was not recognised. It is now, and a flash says "Restarted by the boot ROM" as it does on the Pico 2. Measured on a Pico and a Pico W.

- A full-screen app the board could not open (another terminal already has one, or the memory is in pieces too small for its screen) no longer sits waiting for keys that can never arrive: it says why and ends. The packages check for it from browse 1.3, htop 1.2, sysmon 2.3, fileexp 2.3 and tuidemo 1.1. A refused app can no longer draw on, or close, the screen of the one already open either; older versions of those packages now simply do nothing until they are quit. And when the memory is there but in pieces, the message now says the heap is fragmented instead of "not enough memory": `browse` takes 45 KB in one block for its pages before it opens its screen, and that can leave the rest in pieces.
- `browse --help` prints how to use it (it used to search the web for "--help").

- `df` on a filesystem it cannot measure now says to run `fscheck --scan`, which names the damaged file; deleting it gives the space back. That is what the "100% full" filesystem seen on Pico 2 Ws turned out to be: the Bluetooth stack had erased one of a large file's blocks (fixed in v2.0.746-beta), and littlefs could no longer walk that file to count the space.

### Security

- **`network off`: one switch for every network.** `sudo network off` stops Wi-Fi, Bluetooth (and with them SSH and the Bluetooth link) and the USB bridges that lend a board the computer's connection, and it stays off across restarts. `sudo network on` turns it back, and only at the board's own USB console: never over SSH or Bluetooth, so nothing on a network can undo it. `network` says which it is. `radio off` (`airplane`) stays as the radios-only lock.

- TLS uses the extended master secret (RFC 7627) again. It is on by default in the TLS library, but the board's own TLS settings replace the library's and had left it out. It ties a session's keys to the handshake that made them, which is what makes resuming a session safe.

### Changed

### Known issues

- On a Pico W with both the SSH server and the Bluetooth link switched on, a package that fetches from the web over Wi-Fi can run out of memory: HTTPS needs about 45 KB of its 96 KB. Commands typed at the board are fine, and over RPC Studio's connection the computer does that work.
- microSD on the Pico and Pico W has been set up and its pins checked, but no card has been read on one yet.

## v2.0.746-beta, 2026-11-30

Summary: A fix for a filesystem block the Bluetooth stack could erase on the Pico W and Pico 2 W, and the Bluetooth link: RPC Studio in a browser reaches a W board without a cable

### New

- The Bluetooth link: RPC Studio in a browser (Chrome, Edge) can reach a Pico W or Pico 2 W without a cable. Pair the browser once over USB (the Device tab), switch the link on with `sudo bt link on`, then "Connect over Bluetooth" on the Connect tab. Files, Run, Packages and Device all work over it. `bt link` shows it, `bt link list` the paired hosts, `bt link revoke` removes one. LINK.md, "Over Bluetooth", has the protocol.

### Improved

### Fixed

- On boards with Bluetooth (Pico W, Pico 2 W), every radio start-up could erase a block of the filesystem. The Bluetooth stack keeps its pairing records in the last flash sectors, which on RPCortex belong to the filesystem, and it wiped one whenever it did not find its own header there. Seen on a Pico 2 W: the stack's header sat 12 KB from the end of flash, between filesystem blocks. The records live in memory now and nothing the Bluetooth stack does reaches the flash. Bluetooth pairings (the audio sink's) are no longer remembered across a restart.

### Security

- The Bluetooth link is encrypted and authenticated in its own channel, not by Bluetooth pairing: a credential handed out over USB or SSH (after the account's password), then a fresh elliptic-curve exchange and AES-256-GCM for every connection, with both sides proving they hold the credential. Nothing secret crosses the air, an account without a password cannot pair, a pairing cannot be made over Bluetooth itself, removing an account removes its pairings, and the link is off until someone with sudo switches it on. The credentials are in /os/btlink.cfg, which only sudo can read.

### Changed

- The browser tool moved from `tools/web` here to `web/` in RPCortex Studio, beside the new RPC Studio desktop app, which shows the same page in a window of its own. Changing the tool no longer needs a firmware release. The site serves it at rpc.novalabs.app/studio/.

### Known issues

- Bluetooth link: from a computer whose Bluetooth adapter another program keeps scanning (here, a home-automation service), setting up a connection worked about 1 time in 6, with the board heard at -80 dBm; the page tries four times before giving up. Once connected it works: a whole session ran on a Pico 2 W from Linux. Phones, Chrome itself, and the Pico W have not been tried yet.

## v2.0.736-beta, 2026-11-28

Summary: Ask Claude from the console, and packages can send headers of their own (API 1.30)

### New

- **ask**, in the browse package (1.2): talk to Claude from the console, as v1's Ask did. `ask key`
  stores your API key in your home folder; `ask <question>` answers one question; `ask` alone is a
  conversation (`/new` starts over). It uses the Messages API with Claude Opus 5.5 by default
  (`ask model` changes it), works over Wi-Fi or through the computer, and asks for short answers so
  a reply arrives well within the device's 15-second wait. Tested end to end through the bridge
  against a stand-in with the API's shape, not yet against the real service.

- Packages can send request headers of their own (`FwHttpRequest.headers`, API 1.30): what an API
  key or a JSON API needs. Each line is checked (no line breaks inside one, and Host,
  Content-Length, Transfer-Encoding and Connection stay the firmware's), and it works the same over
  Wi-Fi and through the computer. Packages built against API 1.28 or 1.29 keep working unchanged.

### Improved

### Fixed

### Security

### Changed

- `fw_task_kill` returns -1 for a task nothing may stop (the idle task, the shell, one already
  finished), so a package can tell that from a task that is not the caller's (0). htop 1.1 says
  which.

### Known issues

## v2.0.730-beta, 2026-11-28

Summary: htop, RPC Fetch with a live mode, and packages that load only while they run, so a well-stocked board keeps its memory free

### New

- **RPC Fetch.** `fetch` (also `rpcfetch`, `neofetch`, `picofetch`) takes `-w [secs]` to redraw
  itself in place every few seconds until a key is pressed, and a colour (`fetch magenta`) as v1's
  PicoFetch did.
- **htop**, a package: the interactive process viewer laid out like the real one. A meter per
  core, memory and flash, tasks and load, a list of every task with its CPU share, stack, run time
  and where it came from, sorted by any column (F6, or P M T N, I to reverse), and F9 to stop a
  task after asking. Also answers to `top`. `pkg install htop`.
- Packages can list tasks (`fw_task_list`, API 1.29), and the header names the function keys
  (`FW_KEY_F1` to `FW_KEY_F12`).

### Improved

- Most packages now load only while their command runs (calc, gpio, dht, i2cscan, speedtest,
  websearch, backup, sysmon, htop, fileexp, ws2812, selftest), as browse already did. With all of
  them installed a Pico 2 W had 41 KB of memory free and HTTPS could not connect; now it has
  130 KB. httpd and Nova D1, which keep running in the background, stay loaded.

- `fetch` shows the power source, and the clock when the governor has lowered it.

### Fixed

- With more than about a dozen packages that load when used, the next one's commands were dropped
  without a word and the package unloaded anyway, so its command simply did not exist (`selftest`
  vanished this way). The table holds 32 commands now, and a package whose commands do not fit
  stays loaded and says so in the log.

- A package's HTTP request that got no answer at all reported a status of 0xA5A5A5A5, the stack's
  fill pattern, because the result was never initialised. It is 0 now, and selftest says "no
  answer" with the reason.

- The clock governor asked the radio chip for the power source four times a second on the W
  boards, which was all of its CPU use (0.7% of a core). It asks every 5 seconds now.

- A package setting up I2C on pins that cannot carry that bus (`i2cscan 1` used GPIO 4/5, which
  are I2C0's) hung until the stall guard stopped it. `fw_i2c_init` now refuses such pins (it
  returns -2), and every I2C read and write gives up after about 20 ms plus 1 ms a byte instead of
  waiting forever on a bus with no pull-ups.

### Security

- A package could stop any task, including the shell and the network task, whoever ran it.
  `fw_task_kill` now follows `kill`'s rule: an admin may stop anything, anyone else only what is
  theirs.

### Changed

### Known issues

## v2.0.723-beta, 2026-11-28

Summary: The device looks after its own power: idle cores sleep, a clock governor slows the CPU while quiet on battery, and `tips` recommends what is worth doing

### New

- **Recommended actions.** `tips` lists what is worth doing about this device, most important
  first, each with the command that does it: an admin account with no password, a crash on the
  last run, storage filling up, a firmware update found by `update check`, Wi-Fi never set up, the
  date not set, and power settings switched off while on battery. The login and the `settings` panel
  say how many there are. `tips dismiss <id>` hides one for that person, `tips reset` brings them
  back.
- **A clock governor.** `power governor auto` (the default) lowers the CPU clock to 48 MHz once the
  board has been quiet for 5 seconds on battery, and puts it back the moment there is work: it looks
  four times a second, and anything over half a core's worth of load is work. It never lowers the
  clock while anything timed from it is in use (an SPI, I2C or UART bus, PWM, a PIO program, the SD
  card): it reads the hardware for that, and setting any of them up puts the clock back first. `on`
  lowers it whenever quiet, plugged in too; `off` leaves the clock alone. `power status` shows the
  power source (USB or battery), what the governor is doing and why, and what is holding the clock.
  Tested on a Pico 2 W and a Pico 2 with `on`: down to the floor when quiet, back up for pretest
  (which passed at its usual speeds), and held by the SD card's bus. The battery reading and the
  current saved have not been measured: both bench boards run on USB.
- **Idle cores sleep.** A core with nothing to run used to spin at full clock: the idle task in a
  loop, core 1 with a 200 microsecond busy-wait, a sleeping task re-checking its deadline. Now it
  waits asleep until an interrupt, the other core, or at most a millisecond. The idle task sleeps
  only when nothing else is ready, and core 1 only while core 0 is idle too: sleeping beside work
  cost a package on a Pico 2 up to a fifth of its speed, and with both rules it costs nothing
  measurable (pretest's SHA-256 2084 KB/s on and off). The 128 KB transfer, command round trips,
  timers, HTTPS and ping are unchanged too. How much current it saves has not been measured.
  `power idle off` turns it off; `power status` says whether it is on.

### Improved

- An idle board no longer keeps a core busy. The USB task and the shell prompt both yielded in a
  loop forever, about a quarter of a core between them at a prompt with nothing typed. Each now
  sleeps a millisecond at a time once it has been quiet (20 ms for USB, 50 ms for the prompt), so
  typing and transfers run as before: over 20 idle seconds the USB task used 56 ms and the shell
  almost nothing.
- `fw_clock_hz` gives packages the clock their peripherals are timed from (the governor's base),
  not wherever the CPU happens to be this second.

### Fixed

### Security

### Changed

- The Pico (RP2040, no radio) standard image leaves out the add-on drivers (NFC, iButton, sub-GHz,
  LoRa) and the built-in package list, for 63 KB free in its firmware slot instead of 42. The
  drivers are for Nova D1, which runs on the Pico 2 W; `./build.sh pico --with peripherals` puts
  them back, and `pkg update` fetches the package list through the bridge the first time it is
  wanted. The other boards are unchanged.

### Known issues

- A Pico 2 W can answer pings slowly (about 150 ms) for the first one to two minutes after starting,
  with or without idle sleep and the governor; after that it is about 1 ms.
- `sd` with no card leaves the SD bus set up, and the governor stays at the base clock until the next
  start.

## v2.0.715-beta, 2026-11-27

Summary: Releases are signed, and a board checks the signature before it updates; a web server stopped and started again gets its port back at once

### New

- **Signed releases.** Every release list is signed with an RPCortex release key (Ed25519), and
  `update check` and `update install` refuse a list that is unsigned, altered, or signed by a key the
  firmware does not know, whether the board fetches it over its own Wi-Fi or through the computer.
  The list carries each image's SHA-256, so the images are covered too.
  `sudo update install --unsigned` takes an unsigned list anyway (a fork, a mirror). Installing a
  file with `update from-file`, a `.uf2` or BOOTSEL is unchanged.

### Improved

- More room on the RP2350 boards: 11 KB on the Pico 2 W and 7 KB on the Pico 2. The A/B update
  record was read with `sscanf`, which brings in about 12 KB of floating-point number parsing that
  nothing uses. A build check now refuses an image that links it.
- The Pico W and Pico carry the eleven root certificates that cover the sites the firmware and its
  packages use, and most large sites (GitHub, Google, DuckDuckGo, Wikipedia, Cloudflare, Amazon,
  Microsoft), instead of all 26: 13 KB back on the board with the least room. The RP2350 boards keep
  all 26. More can still be added in `/os/ca.pem`.

### Fixed

- `pulse set` below the default clock on a Pico 2 W made the Wi-Fi chip stop answering ("F2 not
  ready"), and the watchdog reset the board 16 seconds later. The chip's bus runs from the CPU clock
  through a fixed divider, and the bus program samples correctly only near the speed it was built
  for. The divider now follows the clock, keeping the bus at or under its usual speed, and the clock
  is changed with the bus held still. Tested on a Pico 2 W from 48 to 250 MHz with pings and a
  download at each, and with a boot clock. `pulse status` shows the bus speed. Not yet tried on a
  Pico W.
- `httpd stop` and then `httpd` on the same port was refused for two minutes ("may already be in
  use"): the connections it had served were still waiting out TCP's TIME_WAIT. A listener can take
  the port back at once now; a port another server is listening on is still refused.
- The account table had no lock while SSH and sudo checked passwords on one task and `mkacct`,
  `passwd` or `rmuser` changed it on another. It has one now, and readers get a copy of a name
  rather than a pointer into a table that a removal shifts.
- The table of detached runs is locked, since a package's task and the line it runs on can change
  it from both cores.
- Two packages loading at once on two tasks could tag each other's commands with the wrong owner.
  The owner is kept per task now.

### Security

- Release lists are signed and checked (above).

### Changed

- Checking release signatures adds about 6 KB to the RP2040 images: the Pico and Pico W have 48 KB
  left in their firmware slot, the Pico 2 W 128 KB and the Pico 2 106 KB.
- `update install` takes `--unsigned`.

### Known issues

## v2.0.709-beta, 2026-11-27

Summary: Each firmware image now says which board it is for, and the updater refuses one for another board; a selftest package checks a board in one command

### New

- `selftest` (in the package repository): checks a board in one command and prints a reading for each part: memory, a file written and read back by checksum, timers, tasks, the shell, the registry, random numbers, and the network, including that a certificate nobody should trust is refused. `selftest quick` leaves the network out.

### Improved

### Fixed

- The updater refuses firmware built for a different board. A Pico 2 and a Pico 2 W have the same chip, so the image for one went onto the other without complaint, then started, stopped answering, and stayed that way: it got far enough each time to count as started, so the board never switched back by itself. Every image now names its board, and `update online`, `update from-file` and RPC Studio's `rpc flash` (1.5.2 and later) refuse a mismatch with the reason. Images from before this release carry no name and are let through as before.

### Security

### Changed

### Known issues

## v2.0.705-beta, 2026-11-27

Summary: Security release: HTTPS certificates are now checked, SSH is harder to flood, and sudo is slower to guess. Update every board that uses Wi-Fi

### New

### Improved

### Fixed

- Two package installs at once (an SSH session and the console) shared one download file, and each could overwrite or delete the other's.
- Two packages loading at the same time could use the same working memory for relocating; loads now take turns.
- A log line written by both processor cores at once could come out as one garbled line.

### Security

- **HTTPS certificates were not checked.** The board accepted any certificate, so someone on the same network as a Wi-Fi board (a rogue access point, or a spoofed router) could have served it a firmware update or a package, with a checksum to match. Every HTTPS connection is now checked against the board's trusted roots and the host's name, and a server that fails is refused before anything is sent, with the reason ("for another name", "not a root this board trusts"). Boards that go online through RPC Studio were not affected: the computer checks those. Dates are still not checked, since the board's clock is often unset.
- The trusted roots grew from 3 to 26, enough for GitHub, Google, Wikipedia, DuckDuckGo, Cloudflare, Amazon and Microsoft sites, and they cost flash, not memory: the board reads the one a connection needs when it needs it. `/os/ca.pem` now holds only roots you add (PEM, sudo to change); `pkg certs` lists what is trusted.
- SSH limits how often connections may start: 6 per 30 seconds from one address and 12 in all, refused before any cryptography and logged once, so a flood of connections can no longer keep the board busy. A client that has not finished connecting after 15 seconds gives its place back.
- A wrong sudo password pauses longer each time it happens in a row (up to 30 seconds), which matters now that link mode's sign-in for sudo can come over SSH.

### Changed

- An HTTPS site whose certificate does not lead to one of the 26 trusted roots is refused rather than fetched. If one you need is refused, add its root to `/os/ca.pem` with sudo.

### Known issues

## v2.0.700-beta, 2026-11-26

Summary: RPCortex Studio on a phone can pair with a board and reach it over Wi-Fi: link mode runs over SSH

### New

- Link mode runs over SSH (`ssh user@board link`), so a host tool on the same network can do everything it does over the USB cable: files, packages, commands, updates. RPCortex Studio for Android uses it to reach a paired board over Wi-Fi. On SSH it ends when the connection closes, or after 90 seconds with no request (hosts send `PING` to stay), so a phone that leaves the network does not hold a session; one host tool at a time, across the console and SSH. LINK.md, "Over SSH".

### Improved

### Fixed

### Security

### Changed

- A command run directly over SSH (`ssh user@board command`) now gets what the client sends as its input, as a shell session does; before, it was thrown away.

### Known issues

## v2.0.697-beta, 2026-11-26

Summary: RP2350 boards keep two firmware partitions: updates go into the idle one, the old firmware stays to go back to, and a firmware that will not start is undone by itself

### New

- Two firmware partitions on RP2350 boards (Pico 2, Pico 2 W), on by default. An update is written into the partition that is not running, while the board keeps working, and the board restarts into it; the firmware it replaced stays in the other partition, so `update rollback --now` goes back to it, at no cost to the filesystem. If new firmware fails to start four times, the board switches back to the previous one by itself. A board is moved onto the partitions by its next update, and the `.uf2` sets them up when flashed (any board, whatever it held). The flash after the firmware does not move: files, packages and settings stay. `update rollback` says which partition is running and what is kept. RP2040 boards are unchanged.

### Improved

### Fixed

### Security

### Changed

### Known issues

## v2.0.694-beta, 2026-11-25

Summary: a network port, so rpc bridge keeps a board online for everything on it, and browse loads on a board that has been up a while

### New

- A network port: a second USB serial interface, "RPCortex Network", that carries only RPC Studio's connection. With `rpc bridge` running on the computer it is plugged into, the board is online all the time, for everything on it (background jobs, services, packages, Nova D1's menus), not only for commands typed at its console, and the console stays free. Every image has it: on a board with Wi-Fi it is used whenever Wi-Fi is not joined. Requests to the computer's own network are refused unless `rpc bridge --lan`.

- `meminfo -v` lists the largest free blocks, not just the largest: a package load needs its code and its data at once, and whether both fit is what decides it.

### Improved

### Fixed

- `browse` would not load at times ("could not be loaded ... not enough memory in one piece") on a board that had been up a while, with an SSH session open or Nova D1 loaded: it needed 43 KB in one piece and the largest was 31 KB. browse 1.1 keeps a page's text in a file and only what is on screen in memory (30 KB), and pages can be four times longer. The package loader's own working memory is now several small pieces instead of one 21 KB block, so it no longer takes the large hole a package needs.

### Security

### Changed

### Known issues

## v2.0.689-beta, 2026-11-25

Summary: browse puts the web on the console (links, forms and search, over Wi-Fi or through RPC Studio), and big packages can load only while they run

### New

- For package authors, API 1.28: `fw_http_request`, one HTTP request as a browser makes them: a method and a body, the page whatever its status, where it ended up after redirects, its content type, and a cap that keeps the start of a page too big to hold.

- `browse`, a package: the web as text on the console. Type an address or a site's name (`google` opens www.google.com) or some words to search, move between the links and boxes with the arrow keys, type into a box, press Enter; Left goes back. It shows what a page's HTML says (text, links, headings, lists, forms) and runs no JavaScript, so Google, which refuses every browser without it, has its searches sent to DuckDuckGo's text version, and the page says so. `browse -d <url>` prints a page and its links for scripts. On a board without Wi-Fi it goes online through RPC Studio. `pkg install browse`.

### Improved

- A package can load only while its command runs (`RPC_APP_F_ON_DEMAND` in its header): it is loaded once to learn its commands, then unloaded, and loaded again each time one of them is typed. `browse` does, so installing it costs nothing at rest (78 KB otherwise, from boot to power-off); `apps` lists such packages as "loads when used".

- The package loader asks for the larger half of a package first. It assumed the code was always larger; a package with a big buffer turned that round, and the code took the one hole the data needed.

### Fixed

- `fw_http_get` gave a package -1 for any reply bigger than its buffer, instead of the buffer full: the size was passed on as a limit, and the fetch refused the piece that would have filled it.

### Security

### Changed

- A board without Wi-Fi now says where its network comes from: a web request with no computer attached answers "No network. This board goes online through RPC Studio" and names the ways in (rpc term, rpc exec, the Studio app, the browser tool), first-boot setup says the same, and ping, nslookup, ntp and lanscan, which need a network of the board's own, say that web requests still work. websearch 2.3 says it too.

### Known issues

## v2.0.684-beta, 2026-11-25

Summary: lanscan finds the devices on your network, files move to and from a computer faster, and updates no longer keep a copy of the old firmware unless asked

### New

- `lanscan` lists the devices on the Wi-Fi network the board is on: each one's address and hardware address, which one is the router, and whether it answers on port 22, so a computer running SSH stands out (`-p` checks another port, `-n` none). It asks with ARP, which every device on a local network has to answer, and asks twice so phones asleep on power saving are not missed. A /24 takes about 12 seconds.

### Improved

- Sending files from a computer is about 45% faster (35 to 51 KB/s over USB on a Pico 2 W) and reading them back about twice as fast (75 to 167 KB/s). The USB console takes 512 bytes at a time instead of 64, and a `PUT` lets the computer send the next piece while the device writes the last (`READY ... window=2`, LINK.md). Studio 1.2 and later use it; older tools keep working one piece at a time.

- Writing files is about 9% faster: the filesystem programs flash a kilobyte at a time instead of 256 bytes, so it stops to park the other core a quarter as often. Copying a 380 KB file on a Pico 2 W went from 4.96 to 4.51 s, and most of what is left is the flash chip erasing (36 ms for every 4 KB), which no setting changes.

- 18 KB more memory for packages and everything else: the package loader's working buffers were held for the life of the device to be used for a second while a package loads. They are taken from the heap for the load and given back after.

### Fixed

- A crash report could name the wrong package, or none: the package being run was one setting for the whole device, so a package working on the other core, or a built-in command a package ran, changed or cleared it. Each task keeps its own now, and a task a package starts is reported as that package.

### Security

### Changed

- A copy of the old firmware is no longer kept on every update. It is as big as the firmware (848 KB of a Pico 2 W's 1792 KB filesystem), and it was taken whether or not anyone would roll back; with it off, an update also clears a copy left by earlier firmware. 'Keep rollback' in `settings` (`Update.Keep_Rollback`) turns it back on, and `sudo update rollback --save` still keeps one by hand.

### Known issues

## v2.0.676-beta, 2026-11-23

Summary: Nova D1 in the background keeps its controls when a computer connects or Ctrl+C is pressed at the console

### New

### Improved

### Fixed

- Nova D1 run in the background (`novad1 gui --bg`) lost its knob and buttons the moment anything sent the console a Ctrl+C: `rpc` connecting does, and so does stopping any command at the prompt. Its input task shared the console's Ctrl+C, and the prompt raised it for a few milliseconds even when only clearing a line. Background tasks (`bg` jobs, services, and whatever a command leaves running when it returns) no longer answer the console's Ctrl+C; `kill` still stops them, and a command in the foreground still stops on Ctrl+C with its helper tasks.

### Security

### Changed

### Known issues

## v2.0.673-beta, 2026-11-23

Summary: files over USB and the network bridge are about 50% faster, finished background jobs give their memory back, a fresh board installs from the package list it shipped with, and every image is 4.5 KB smaller

### New

### Improved

- Every image is about 4.5 KB smaller: the package list it ships with is minified (1.6 KB), and a second printf engine that came in with `mallinfo` and was never used is gone (about 3 KB). The Pico image has 64 KB of its slot free again.
- A background job gives its memory back when it finishes. It used to keep its stack and its package memory (37 KB for a job that ran a package, on a board with 319 KB) until somebody cleared it with `kill` or its slot was needed. Its line in `ps` and `jobs`, and its exit status, stay as before.
- Files sent to a board over USB arrive about 50% faster: `rpc put` went from 24 to 37 KB/s, and a download through the network bridge from 16.9 to 11.0 s for 382 KB. The console used to be read one byte per call, each a trip through the USB stack, and receiving a line took longer than writing it to flash. Link mode and the bridge read it a buffer at a time now, and give back anything past the line they wanted, so a command's Ctrl+C and keys typed during a download still arrive, in order.

### Fixed

- v2.0.640-beta to v2.0.664-beta shipped a package list naming Nova D1 1.8.0 before it was published, so on a freshly flashed board `pkg install novad1` failed its checksum. An image now carries the list as published, and `pkg install` that meets a list older than the repository (a package updated since it was fetched, or the one an older image shipped with) fetches the current list and tries once more, instead of stopping at "Checksum mismatch".
- Two tasks loading or unloading packages at the same time (a background job beside the prompt) could register one package twice, or free a table slot another was filling. The resident package table has its own lock for those changes now; looking a package up stays lock-free.
- A download bigger than the free space streamed everything that fitted (25 s for 848 KB through the bridge) before failing with a bare "could not write". A body announced as too big is refused before its first byte now, and `wget` says how big it is and how much room there is, or how far it got when the disk filled part way.

### Security

### Changed

- `websearch` 2.2 (its source is here, in os/apps): `wiki` and `search` work on a board without Wi-Fi, through the computer, and with no network say both ways to get one.

### Known issues

## v2.0.664-beta, 2026-11-23

Summary: the browser tool points at RPCortex Studio

### New

### Improved

### Fixed

- The browser tool, opened in a browser without Web Serial, still told you to `pip install -e tools/rpc`, which is gone. It links to RPCortex Studio's download instead.

### Security

### Changed

### Known issues

## v2.0.661-beta, 2026-11-23

Summary: the computer-side tools, `rpc` and `rpc tui`, move to RPCortex Studio, their own repository with a program for each system

### New

### Improved

### Fixed

### Security

### Changed

- `rpc` and `rpc tui` moved to a repository of their own, [RPCortex Studio](https://github.com/dash1101/rpcortex-studio), with their history, and get a program file per system there (Linux, macOS and Windows, with `SHA256SUMS`). `tools/rpc` is gone from this repository; the browser tool and LINK.md stay. The host suites run Studio's tests from a checkout beside this one (`RPC_STUDIO_DIR`), and say so when there is none.
- Studio 1.0.0 fixes a crash on quitting `rpc tui` under Python 3.12 and older, which the copy in this repository still had.

### Known issues

## v2.0.658-beta, 2026-11-23

Summary: a board with no network of its own can use the computer's connection, `rpc tui` is a full-screen program for a device, and the browser tool updates firmware and packages

### New

- The browser tool has a Firmware tab. It shows the device's version against the latest release, the release notes, and which boards have run it, and it updates three ways: over the air (`sudo update online` through link mode), from the computer (the page downloads the image, checks it and sends it over the cable, so a board with no Wi-Fi updates too), or by writing the `.uf2` onto the BOOTSEL drive, with "save it and drag it there" always on offer. It waits for the board to restart and says what it runs afterwards.
- The Firmware tab spots a device on v2.01-beta to v2.05-beta, which reads the new version numbers as older, says so, and moves it across with `--force`. It compares versions exactly as the device does.
- `rpc tui` is a full-screen program for a device, on Linux, macOS and Windows. It talks to the device over the link protocol, so it is a real bridge and not a wrapper that types commands. Six screens: the device and its health, files side by side with this computer, packages beside the repository, firmware against the latest release, the log and tasks, and the device's own console. It asks for the sudo password in a masked prompt when the device wants it, finds the board again after an unplug or a reboot, and lets a long copy or update be cancelled with Esc. It looks like Orbit, with its themes, and remembers the one picked. On Windows it needs `pip install windows-curses`, and says so.
- `rpc backup --with-system` keeps what a backup used to leave behind: the settings and saved Wi-Fi networks, the accounts, the device key and the SSH host key. It reads them with sudo. `rpc restore` puts them back only after naming each file and asking, then restarts the device without saving, so the restored settings stay. The saved Wi-Fi passwords open only with the device key they were sealed under, so on a different device they work only when the key from the backup goes back too.
- Every backup now ends by listing what it left out, and the option that adds each part.
- A board with no network of its own (a Pico, a Pico 2, or an image built without Wi-Fi) can use the computer's connection. With `rpc term`, `rpc exec` or the browser tool attached, `sudo pkg install <name>`, `pkg update`, `pkg upgrade`, `update check`, `sudo update install`, `wget`, `curl` and `runurl` just work: the board asks, the computer fetches the URL (checking HTTPS with its own certificates) and sends the file back over the cable. It is on by default; `rpc --no-bridge` turns it off, `--bridge-allow` limits it to some hosts and `--bridge-max` caps its size (8 MB unless told). The browser tool bridges what a web page may read, which covers the package repository and the update images.
- Link protocol 3: the `BRIDGE` request and the fetch frames that carry this, in LINK.md.

### Improved

- The browser tool's Firmware tab offers an over-the-air update on an image without Wi-Fi: the device downloads through the page, over the network bridge.
- `wget`, `curl`, `runurl`, `pkg install <name>`, `pkg update`, `pkg upgrade` and `update check` and `install` are in every image now, not only those with Wi-Fi. They cost about 18 KB on a Pico (79 KB of slot left before, about 61 KB after) and nothing on the Pico W and Pico 2 W.
- `pkg install <name>` on a board that has never fetched the package list fetches it first, instead of saying to run `pkg update`.
- `rpc term` and the browser tool's terminal keep the bridge's traffic off the screen, and hold what is typed while a download runs, sending it once it ends. Ctrl+C still goes straight through and stops the download.
- `update from-file <image> --yes` applies an image without stopping to ask, as `update online --yes` does, so a host tool can run it. The browser tool uses it to update a board from the computer in one step, and still types the command at the prompt on firmware from before it.
- The browser tool's Packages tab lists what is installed against the repository, with Update all (one password, asked first), Update and Remove for each package, and each package's architecture and ABI. `armv8m` packages are offered only to a Pico 2 or Pico 2 W.
- The browser tool shows a failure on the tab it happened on, says plainly when another program has the port open, takes Enter in the password box (it used to cancel), moves between tabs with the arrow keys, fits a phone's width, and has a light, dark or system colour switch.

### Fixed

- The last check before an update overwrites the firmware accepted an image built for either chip on either chip. It knows which layout belongs to which chip now (RP2040: the vector table at 0x100; RP2350: the table at 0 and a picobin block), so an image for the wrong chip is refused before anything is written. Tested on the host against every board's release image.
- `sreboot` restarted with a bare watchdog reset, so the next start reported a hang and saved a crash report. It is a deliberate restart now, and still the one that saves nothing first, which is what `rpc restore` needs.
- The browser tool froze when a serial port closed cleanly instead of with an error: its reader asked the finished stream for more, for ever. It treats that as the port going away now.

### Security

- The network bridge lets the computer decide what a board may fetch: only `http` and `https` (checked on every redirect), never a file on the computer, and not the computer's own `localhost` or a link-local address unless named with `--bridge-allow`. `sudo pkg install` still needs sudo, and the computer logs every request it serves.

### Changed

### Known issues

- `rpc tui` has run on Linux only. Windows needs `pip install windows-curses`; macOS and Windows are untested.
- Over the bridge, the browser can fetch from raw.githubusercontent.com (the package list, every package and the firmware images) but not GitHub release downloads, which do not allow it; the device is told so, and `rpc term` fetches them.
- `update install` on a custom image built without a feature installs the board's standard image, with every feature.

## v2.0.640-beta, 2026-11-21

Summary: version numbers become vMAJOR.MINOR.BUILD (this is v2.0.640-beta; a device on v2.01 to v2.05 moves across with `sudo update online --force`), Nova D1 1.8.0, and a Bluetooth scan no longer holds up the network.

### New

### Improved

### Fixed

- A Bluetooth scan held the network for the whole scan, so for its 6 seconds nothing else could use it and an SSH session's output stood still. It holds it only to start and stop the scan now.
### Security

### Changed

- Nova D1 is 1.8.0, the first version of the package since 1.7.1 in August: the sub-GHz library, NFC dumps, GPS waypoints and clock, the Wi-Fi scan and WiGLE wardrive, the built-in apps and sudo.
- Versions are three numbers now: `v2.0.640-beta` is generation 2, line 0, build 640. The build is the commit count, so every release has a number of its own; the middle number moves for a step in what the OS runs on (v2.1 will be the ESP32 port), and the label (`-beta`, `-rc`, none) says how finished it is. `ver` and the banner show it whole, with no separate build line. v2.00-beta to v2.05-beta keep their names. **A device on v2.01-beta to v2.05-beta sees the new numbers as older, so it moves across once with `sudo update online --force`**; after that, updates are offered as usual.
### Known issues

## v2.05-beta (build 635), 2026-11-20

Summary: images built with only the features a board needs, downloads three times faster, and more stack headroom for commands sent by host tools.

### New

- An image can be built without the parts a board does not need: `./build.sh pico_w --without wifi` (Bluetooth and SSH go with it) leaves a Pico W 529 KB of its firmware slot free instead of 75, and 93 KB more memory. `bluetooth`, `ssh`, `sd` and `peripherals` (the NFC, iButton, sub-GHz and LoRa drivers) can be left out the same way; `./build.sh --features` lists them with what each saves, and `tools/buildconf.py` asks the questions. `ver` lists the features an image was built with, a command whose feature was left out says so, and a custom image is named for what it leaves out and is never published as a release. Custom images have not yet run on a board.

### Improved

- Downloads to a file are about three times faster: 866 KB over HTTPS in 16.5 s, where it took 54.8 s, which is now as fast as the network delivers it. Every packet written used to walk the whole filesystem twice to check the file still fitted; it is measured when the file opens and every 256 KB, and estimated in between. A download that does not fit is still refused before the disk is full, and leaves no partial file.
- On the Pico and Pico 2, the network commands (`wget`, `curl`, `pkg update`, `update check` and the rest) say the board has no wireless hardware instead of trying, and the code behind them is no longer in those images, which are about 15 KB smaller.

### Fixed

- Pinging the device's own address, or 127.0.0.1, timed out. Packets to itself go through a loopback now, as on a computer, and answer in about half a millisecond.
- A command sent by a host tool ran close to the end of the console's stack: an HTTPS fetch or a package install through `rpc` peaked at 7.3 KB of 8 KB. The shell keeps its alias and redirect buffers off the stack while a command runs, and the fetch keeps its 5 KB of working state on the heap, so the same commands now peak at 4.1 KB. A redirect to a path too long to hold is an error instead of a write to the wrong place.

### Security

### Changed

### Known issues

## v2.04-beta (build 622), 2026-11-20

Summary: sudo, SSH with Ed25519 keys and per-session history, and fixes for SSH sessions losing the network, a crash on wifi off, and downloads that blocked everything else.

### New

- An SSH session keeps its own command history: up-arrow brings back that session's lines, never another person's, and `history` lists the terminal it is typed at.
- SSH accepts Ed25519 keys, which is what `ssh-keygen` makes unless told otherwise, so a computer's usual key logs in. A login with one takes about 2 seconds on a Pico 2 W, against 1.8 with ECDSA. The device's own `ssh` client also accepts a server's Ed25519 host key.
- `sudo` works the way it does on a computer. `sudo <command>` asks for the account's own password and runs that one command with sudo; the password counts for 5 minutes in that session, each use starting the time again. `sudo -v` asks now, `sudo -k` forgets it, and `sudo -l` lists what needs it. See `PERMISSIONS.md`.
- Link protocol 2 adds `AUTH`, so a host tool can give the password for sudo, and `ERR sudo` when a request needs it. `rpc` and the browser tool ask for the password once, the first time the device says so, and try again (`rpc --sudo` asks first; `$RPC_PASSWORD` is used if set). `tools/benchmark.py` and `tools/devsmoke.py` take `--password-file`, and skip the package steps and say so without one.

### Improved

- The Pico W and Pico 2 W keep their radio firmware compressed and unpack it on its way to the chip, which frees 76 KB of flash on both. A Pico W had 7 KB of its firmware slot left and now has 83 KB; a Pico 2 W goes from 105 KB to 181 KB. Every 2 KB of the firmware is checked before it is sent, so a damaged copy stops the radio from starting, with the reason in the log, instead of reaching the chip. Starting the radio borrows about 3.3 KB of memory while it unpacks and gives it back. Tested on a computer against the original firmware; not yet run on a board, so how much longer the radio takes to start is not measured yet.

### Fixed

- `ls -l`, `ls -la` and `ls -lh` took the flag for a folder name. The listing is already the long one, so those flags are accepted; an unknown one is an error.
- A command run over SSH without a terminal (`ssh dev ls > list.txt`) got the colour codes meant for a screen. They are left out when no pty was asked for.
- A login straight after another session ended could be turned away as "two sessions already". It now waits the moment the old session takes to finish: 30 logins in a row beside an open session all got in.
- `wget`, `curl`, `pkg` and `update` could not follow a redirect to a long URL: GitHub's release downloads go to a signed address of about 940 characters, which was dropped, so the 302 read as "server refused". A Location of up to 1 KB is followed now (a longer one is refused, never cut short), and the fetch keeps that state on the heap, not the stack. A download stopped with Ctrl+C says "cancelled" instead of "connection lost".
- After a restart, network commands in an SSH session failed with "Could not reach the wireless chip from this task": ping, curl and nslookup alike. A task moving to the radio's core was handed straight back to the core it was leaving whenever that core had nothing else to run, so the move never happened. The scheduler now takes it off that core.
- `wifi off` with the SSH server on restarted v2.03-beta (a hard fault in the server, then the watchdog). Every connection is now closed before the radio goes down, and the SSH server listens again after `wifi connect`.
- `ping` held the network for its whole run and paused between pings without letting anything else run on its core, and a download held the network from its first byte to its last. Over SSH that meant ping's lines arrived all at once at the end, and a Ctrl+C typed during a download could not reach the device until it finished. They now hold the network only while they use it: a download in one session and a ping in another both run, line by line, and Ctrl+C stops a download in under a second. Name lookups no longer hold it while they wait either.
- Two pings at once (the console and an SSH session) could read each other's replies. Each has its own now.
- `~` did not mean the home directory: `cd ~` and `ls ~/notes` looked for a file called `~`. It is expanded as a shell does (`~` and `~/...`, not inside quotes), Tab completes after `~/`, and a bare `cd` goes home instead of to `/`.
- `factoryreset` said that reflashing the firmware clears the accounts. It does not; the files are kept. The way back from a forgotten password is a maintenance boot (`safeboot`), where sudo at the console does not ask, and `PERMISSIONS.md` says what to do when nobody can sign in at all.
- `download <file>` asked whether the account could change the file rather than read it, so an ordinary account could not take a copy of a file it can `cat`.

### Security

- Sudo is not passed on to a script an ordinary account could have changed. A service, startup item or staged command that runs a script from `/nova/scripts`, `/tmp` or a home runs it without sudo (and logs it); only scripts in `/os` or `/etc`, or one a person ran with `sudo script`, keep it. Nova D1's self-update script moved to `/etc` for this. A password given to a host tool (`AUTH`) now stops counting when link mode ends, instead of leaving the console able to sudo for five more minutes.
- Commands that change the system need `sudo` and the admin's own password, root's included: installing, removing and upgrading packages (and `stock`), accounts (`rmuser`, `usermod`, `mkacct --admin`, another user's `passwd`), firmware (`update install`, `from-file`, `rollback --now`), what starts at boot (`startup`, `service`, `task` changes), `ssh server on` and `off`, `autonomy on` and `off`, `regreset`, `factoryreset`, `failboot`, a command staged with `safeboot`, and `reg set` of the settings that decide who gets in. Being signed in as an admin was enough before, and autonomy signs root in with no password at all. Reading, Wi-Fi, a restart and the rest of the everyday commands are as they were. The table is in `PERMISSIONS.md`.
- Changing anything in `/os` or `/etc` needs sudo for an admin too, from a command, a package or a host tool. The OS's own writes (settings, accounts, an install) are unaffected.
- Reading the account file (its password hashes can be guessed offline), the device key that seals saved Wi-Fi passwords, and the SSH host key needs sudo for an admin too. Otherwise being signed in by autonomy, or over SSH with a key, was a way to the very password sudo asks for.
- sudo never asks for a password where nobody can answer: a background job, a package, the host tools' `EXEC`, or an SSH command without a terminal (`ssh dev 'sudo ...'`, which says to use `ssh -t`). They use the session's 5 minutes, or are refused with one line saying to run `sudo -v` first. Startup items, services and scheduled tasks run with sudo, since only sudo could have put them there.
- A package run by an ordinary account could set `System.SafeBoot` and `System.SafeBootCmd`, and the next restart would run any command it liked as the console's user; it could also change where `pkg install` fetches from. Both are closed, and an admin's package needs sudo for those and the other settings that decide who gets in.
- `put`, and a package's `fw_mkdir`, did not ask whether the account may write where they were pointed. They ask now, like every other write.
- On the Pico and Pico W, where a package runs with the OS's own privileges, `run` of a package file needs sudo. Installed packages are unaffected.
- An ordinary account can change its own password with `passwd`, as the command always meant to allow; it needed an admin before. An account with no password still cannot give itself one.

### Changed

- `pkg install`, `ssh server on` and the other commands in `PERMISSIONS.md` now need `sudo` in front; without it they say so and do nothing. Scripts, startup items and host-tool commands that ran them need the word added (startup items, services and scheduled tasks already run with sudo).
- A password given to sudo, or to the commands that asked for one before (`mkacct`, `autonomy`), counts for 5 minutes instead of 2, and for that session only: the console and each SSH login have their own.
- `autonomy on` asks for the password before the warning rather than after, since `sudo` asks first.
- Nova D1's screen, run as a service, installs packages, resets settings and edits services as before. Started by hand it needs `sudo -v` at the console first. `novad1 setup` and `novad1 selfupdate` are `sudo novad1 setup` and `sudo novad1 selfupdate` now, and say so when run without it.
- The backup package keeps its snapshots in `/etc/backups`, so `backup create` and `backup restore` need `sudo` in front.
- sudo costs about 5.8 KB of flash on every board and 140 bytes of memory. With the radio firmware compressed, the Pico W has 77 KB of its slot left, the Pico 2 W 178 KB and the Pico 64 KB.

### Known issues

- sudo has been run on a Pico 2 W at the console, through `rpc` and over SSH with and without a terminal; not yet on a Pico, a Pico W or a Pico 2, and the emulator suites that now run `sudo -v` first have not been run.

## v2.03-beta (build 598), 2026-11-20

Summary: SSH on the Pico 2 W, a fix every TCP server on the device needed, and how this build measures against the first release.

### New

- `tools/benchmark.py` measures a board (boot, memory, console traffic, ping, HTTPS, upload, a package install, the CPU benchmark and a set of reliability scenarios) and compares two firmwares in percent. It drives old firmware through the prompt, so it runs on v2.00-beta too.
- SSH, on the Pico 2 W. `ssh server on` lets a computer log in with `ssh root@<device>` and get the device's shell (pipes, Tab, colours, Ctrl+C for the running command), or run one command and get its exit status. `ssh user@host` logs the device in somewhere else, with the host's key shown and remembered in `~/.ssh/known_hosts` on first use and a changed key refused. `ssh keygen` gives a user a key of their own. Key exchange curve25519-sha256 and ecdh-sha2-nistp256, an ECDSA host key, AES-GCM and AES-CTR with HMAC-SHA2-256, strict key exchange, re-keying; logins by key (ECDSA P-256, RSA with SHA-2) or password. Off until turned on, two sessions at most, no forwarding, and accounts without a password (guest as shipped) cannot log in. Wrong passwords are slowed down, six tries end a connection, and many failures in a minute shut everyone out for a minute; every login and refusal is logged. Costs 32 KB of flash on a Pico 2 W (119 KB of its slot left), and about 25 KB of memory per session, an 8 KB stack included, plus 8 KB for the server's own task while it runs. Proven on a computer against the real OpenSSH client and server, every algorithm forced in turn; not yet run on a board. See `SSH.md`.

### Improved

- `wifi power` shows the mode the chip reports beside the one that was set, so the two can be compared.
- Measured against v2.00-beta, the first release, on the same Pico 2 W with `tools/benchmark.py` (USB power, a clean boot with no packages, SSH off). Ping from a computer on the same network averages 1.1 ms where it was 94 ms (86x faster), and the worst of 40 is 2.4 ms where it was 363 ms. On battery, `wifi power auto` picks balanced, which measured about 150 ms.
- Boot to a mounted filesystem takes 2.2 s, down from 3.2 s (30% faster).
- Typing at the console sends back 2.7 bytes per key, down from 75 (96% less). It matters most on a UART console.
- An HTTPS request (`curl -I https://github.com`) takes 1.26 s, down from 2.21 s (43% faster).
- Copying a file to the board runs at 18 KB/s, up from 9.5 KB/s (89% faster). That compares link mode with typing through the old firmware's prompt, which is what a host tool gets from each.
- 304 KB is free after boot, up from 295 KB (3% more), and the largest free block is 302 KB, up from 290 KB (4% more).
- Installing Nova D1 1.7.1 from the repository, download included, takes 22.6 s, down from 23.7 s (5% faster). The CPU benchmark (`bench`) is 1% higher, within its noise.
- Seven things that went wrong on v2.00-beta are now checked by the benchmark, and all of them work: `;` inside a script, `wc -l`, a looping script under `bg` (it restarted the board), a package's output through a pipe, a file name of 40 characters or more, `rm` of a system folder (it removed `/usb`), and `compat` with the radio off (it restarted the board).

### Fixed

- A TCP connection to the device lost whatever it sent before the program serving it got round to accepting it. A package's TCP server could miss the start of a request, and an SSH client's opening line was always lost. A connection that was reset while it waited also left a dangling pointer behind. Both are fixed for every TCP server on the device.
- `cat` of a file without a final newline added one into pipes, redirects and host tools as well as on screen, so `cat a > b` and `ssh dev cat f > f` changed the file. It only adds one on a screen now.
- `wifi power`, when the power source had not been read yet (just after the radio came back on), took it to be a battery and could turn power saving on while plugged in. It asks the chip instead.

### Security

- An ordinary account can no longer change anything in `/os` or `/etc` (startup items, services and scheduled tasks, installed packages and their index, the trusted certificates, a staged update: all of it runs as the console's user at the next boot), nor anything in another user's home, and it cannot read another user's `~/.ssh`. Reading is otherwise as before. `/os/ssh`, where the SSH host key lives, is closed to everyone but an admin. `/etc` used to be open to every account, which was a way to root at the next restart; with SSH it would have been one from the network.
- `kill` by an ordinary account stops only its own tasks: from a remote login, that login's; at the console, the ones that follow the console. The SSH server, another person's session and the device's services are an admin's to stop.
- Defining or removing an alias needs an admin now. Aliases are expanded in everyone's shell before any command is looked up, so an ordinary account could put `exit=<anything>` in front of the admin; a built-in alias (`exit`, `id`, `exec`) can no longer be shadowed at all.
- A package run by an ordinary account can no longer write the settings that decide who gets in (`System.Autonomous`, `System.Setup`, `SSH.*`, `Alias.*`), and one run from a remote login only its own (`Apps.*`; not `User.*`, which is the console user's). Before, any package anybody could `run` could set the device to boot straight into root's shell.

### Changed

- Who a command runs as belongs to the task now, not to the console. A remote login's shell, and everything it starts, acts for that login's user, in its own working directory, with its own Ctrl+C; every other task follows whoever is signed in at the console, as before. So a guest logged in over SSH stays a guest while root is at the serial port, and a remote root does not make the console's guest an admin. `logout` in a remote session ends that session and leaves the console alone. Each task carries 160 bytes more for this (about 2 KB in all).
- A full-screen app belongs to the terminal that opened it; one started on a second terminal while another is open is refused instead of drawing into the first.
- The identity and security changes above cost the Pico W 2.8 KB of its slot (15.5 KB left); SSH itself is not built there.

### Known issues

- The filesystem part of `bench` scores 108 against 120 on v2.00-beta (10% slower). v2.00-beta rebuilt from source scored 112 to 117 on the same board, and one firmware varies from 100 to 126 between boots, so part of the gap is the state of the filesystem, but it has not been traced.
- For the first few seconds of traffic after joining a network, pings can average 60 to 80 ms whatever the power setting; the chip reports power saving off throughout, and it settles to about 1 ms.

## v2.02-beta (build 582), 2026-11-20

Summary: A small fix release: the browser tool shows the RPCortex mark instead of its own lettering.

### New

### Improved

### Fixed

- The browser tool (`tools/web`, and the Tool page on rpc.novalabs.app) spelled RPCortex in its own gradient lettering. It shows the RPCortex R mark now, the same one as the website.

### Security

### Changed

### Known issues

- Only the Pico 2 W has run this build. The Pico 2, Pico W and Pico images build and pass the image checks; the Pico image boots in the emulator.
- A saved rollback copy takes most of a Pico 2 W's filesystem; the next update removes it to make room.
- SSH has not been run on a board. The protocol and the device's server code are proven against OpenSSH on a computer; the sockets, the radio and the timings are not.
- An SSH key exchange runs on the console's core, so anyone who can reach the port can keep that core busy by connecting over and over, before logging in. Leave the server off on networks that are not trusted.
- Output printed over SSH while a command holds the filesystem or the network is held back 8 KB at a time and cut beyond that, with a note (`curl` to the screen of a big page, `ls` of a huge directory).

## v2.01-beta (build 578), 2026-11-20

Summary: The first Vela II update: tools to drive a board from a computer, Wi-Fi that answers in about a millisecond, smaller packages, and a long list of fixes found by testing on a real Pico 2 W.

### New

- `link`: a mode for programs on a computer to drive the board over USB. They can run a command and get its output and exit status back, send and fetch files with a SHA-256 check (about 19 KB/s up and 74 KB/s down on a Pico 2 W) and list folders. The protocol is in LINK.md.
- `rpc`, a command-line tool for Linux, macOS and Windows (`tools/rpc`), and a browser tool over Web Serial (`tools/web`). Both run commands, copy files both ways, back up and restore a board, install packages from the repository even when the board has no network, and open a terminal; `rpc` can also flash firmware. They use `link`.
- `wifi power` chooses how hard the radio saves power: `auto` (the default), `off`, `balanced` or `save`. `auto` keeps the radio listening while the board has USB power and saves power on battery, switching by itself.
- Services are supervised. A service that fails is started again after 2 seconds, then 4, 8, 16 and 32, and is given up on after five failures in a row; a minute of normal running clears the count. A service that was killed or finished cleanly is left alone. `service status` shows each one, and every restart is in the log.
- Package API 1.25, `fw_time_set`: a package can set the clock. Nova D1's GPS screen uses it to set the time from the satellites.
- Package API 1.26, `fw_net_scan2`: a Wi-Fi scan with one row per access point, hidden networks included, with the channel and the security it advertises. Nova D1's wardrive uses it to write a WiGLE file.
- Package API 1.27, `fw_nfc_select` and `fw_nfc_exchange`: a package can find a card on a PN532 reader and talk to it. Nova D1's NFC app uses them to dump Mifare Classic and NTAG cards. Not yet run against a reader.
- `subghz tx @<file>` sends the timings in a file, so a saved `.sub` can be replayed.
- Version numbers are now `vMAJOR.ITER` with the build beside them, like `v2.01-beta (build 561)`. Every release takes the next number, and the label (`-beta`, `-rc`, none) says how finished it is. `tools/release.py` cuts a release, and the websites read the release history from `releases/releases.json`.

### Improved

- Wi-Fi replies about a hundred times faster on USB power. A ping from a PC next to the router went from an average of 157 ms (up to 559 ms) to about 1 ms. The radio's power saving was making it doze between beacons; see `wifi power` above.
- 14 KB more free memory on every board. Buffers that sat reserved the whole time the device ran, but were only used by one command (the boot scan, `download`, the USB drive's import, the task and service lists, Tab's list of matches), are now taken only while that command runs.
- Packages are 7 to 19% smaller on disk and to download (Nova D1 went from 440 KB to 365 KB). The build drops symbol names the loader never reads, and keeps the full file beside each one as `<name>.dbg` for debugging.
- Typing at the console sends back what was typed rather than the whole prompt and line again for every key: 130 bytes for a 48 character command, where it used to be 3,604. It matters most on a UART console and for pasted text.
- Boot is about a second faster when no terminal is open (after a reboot, or on battery). It used to wait up to three seconds for one; it now waits for the computer to see the device, then only briefly.
- Loading a big package reads much less of its file (a traced Nova D1 load and install went from 77 MB of reads to 10 MB). On a Pico 2 W an install is about 10% faster, since writing flash is most of it; the RP2040's copy into RAM gains more.
- `wc` takes `-l`, `-w` and `-c`, counts several files with a total, and counts a named file even when a pipe is also feeding it. `capture n wc -l file` in a script now gives a number.
- A freshly flashed board no longer opens its log with "Last restart was the WATCHDOG, something stopped responding". A restart by the boot ROM after a flash is recognised and noted as what it is.
- Usage messages, and `logdump`'s own note about dropped lines, no longer go into the 48-line log, where a few typos could push out the boot and crash entries it is there to keep.

### Fixed

- `;`, `&&` and `||` only worked at the prompt. In scripts, `bg`, services, scheduled tasks and from packages, `a ; b` ran as one command called `a`. They work everywhere now.
- A package command's output can be piped, redirected and captured. `greet | wc` used to count nothing, and a package run by another package or a host tool printed straight to the console.
- A script run with `bg` froze the whole board. The script interpreter used about 5 KB of stack before running a line and a background job had 3 KB. The interpreter's state is on the heap now, and background jobs, services and the scheduler get the same 8 KB stack as the shell.
- `compat` and `pkg certs` froze a Pico 2 W whose radio had not been switched on, until the watchdog restarted it. They say the radio is off instead.
- A file or folder name of 40 characters or more was quietly dropped from a path, so the path meant its parent instead: `touch /tmp/<long name>` made a file called `/tmp`, and `rm -r /home/root/<long name>` would have removed the whole home folder. Long names are kept whole, and a path too long to handle is refused with "Path too long".
- `rm -r` could not remove a folder holding a name of 64 characters or more, and two `rm -r` running at once (one in the background) could interfere. A factory reset had the same name limit.
- Tab completion of a path dropped the folder that was typed: `ls /ho` became `ls home/`, a different path. It keeps it now (`ls /home/`, `ls ../os/`).
- `/tmp` is really emptied at every boot. Folders inside it were skipped and stayed for ever.
- After first-run setup, `/home/root` and `/home/guest` did not exist until the next boot.
- The Pico and Pico W images stopped right after POST: the RP2040 stack guard sat on bytes the scheduler reads at every task switch, and it was set up as a region smaller than that chip allows. Fixed and checked in the emulator; real RP2040 boards are still to be tried.
- `download` only sometimes ended on the first key; most keys were taken by its own Ctrl+C check and came back at the next prompt (a `q` turned into `qls`).
- `compat` warned "0 bytes free on the boot stack" on every board. It was measuring the wrong stack.
- `kill 1` said "It is the shell"; pid 1 is init. Each is now named for what it is.
- `df` no longer reports a failed measurement as a full disk. When the filesystem cannot say how full it is, `df` says so and suggests `fscheck`.
- The boot recovery ladder (start with nothing loaded after three failed starts, then the saved firmware, then a rebuild) could never run on a board, because the failure count was kept in a register the SDK overwrites first. It now works, confirmed on a Pico 2 W along with `update rollback` both ways.
- A build the device rolled back from is now really refused by `update check`.
- Two tasks using the filesystem at once could leave littlefs pointing at freed memory: reading a file in pieces (rollback checks, WAV playback, `fw_file_read_at`) skipped the filesystem lock. Likely the cause of a filesystem that read 100% full until a big file was deleted. Every littlefs call takes the lock now, and the build fails if one ever does not.
- Saving settings while a package changed one on the other core could write stray memory into `/os/registry.cfg`, or mark a setting saved that was not. The same applies to the accounts file and per-user settings.
- A package could read half of one setting and half of another if the setting changed at that moment.
- More races between tasks and cores, each found and fixed: a package command called after its package was unloaded; pipes inside a package's command getting another task's output; two tasks getting the same pid; one command's error clearing another's (so `cp x y && rm x` could remove `x` after a failed copy); the package loader's working buffers, the task and service lists and the scheduler's table shared between tasks; two I2C transfers on one bus at once.
- A task started by a package could run on less stack than its firmware calls need (on RP2040, and on RP2350 for packages built without veneer gates).

### Security

- `rm`, `mv` and `rename` refuse `/` and the system folders (`/os`, `/os/pkg`, `/etc`, `/home`, `/tmp`, `/usb`) themselves, even for root, and say how to empty one instead. `rm /tmp` used to delete it without a word, and nothing stopped `rm -r /os`, which removes every account and package.
- `mkdir` asks the same permission question as every other command that writes; a guest could make folders inside protected ones.

### Changed

- `bg` jobs, services and the scheduler take 8 KB of memory each instead of 3 KB, because they run full shell lines (eight services is 64 KB). A package task that runs outside the sandbox takes what it asks for plus 8 KB. Starting one fails cleanly if memory is short.
- Two `pkg install` at once, or two `download` at once, are refused with a message instead of interfering. `download` only runs at the prompt.
- The update channel compares `MAJOR.ITER.BUILD`, for example `2.01.486`. An older device that compares `2.0.0.483` still updates into it.

### Known issues

- Only the Pico 2 W has run this build. The Pico 2, Pico W and Pico images build and pass the image checks; the Pico image boots in the emulator.
- A saved rollback copy takes most of a Pico 2 W's filesystem; the next update removes it to make room.
- The Pico W has only about 12 KB left in its firmware slot.

## v2.00-beta — "Vela II" (build 483, 2026-10-28)

The rewrite. RPCortex was MicroPython for four versions; this one is C++, and
almost everything underneath is different even though the shell is deliberately
familiar.

It is **in beta**. It boots, joins a network, installs and runs packages, serves
web pages, and updates itself over the air — all confirmed on real hardware. It
is also changing week to week, and the list of what is missing is at the bottom
rather than buried.

This entry is the narrative for the first release of the generation, v2.00-beta, which
was published on GitHub on 2026-10-28 as the tag `v2.0.0`. What changed in each later
release is in the dated sections above it.

---

### The headline

**No interpreter.** At 230 MHz, the clock v1's score of 5,000–6,000 was taken at (v1's
boot-clock setting was not reliable, so it was set by hand), a Pico 2 W scores about
**1.05 million** on RPCMark: roughly 190 times as fast, on the same workload at the same
clock. That is not a typo and it is not a projection — `bench` runs the same workload as
`tools/bench.py` does on v1, same iteration counts, so the two numbers are the same
measurement taken twice. At the 150 MHz v2 starts at it scores about 700,000, and the score
follows the clock almost exactly: 900,000 at 200 MHz, 1.1 million at 250 MHz (`pulse set`,
or `pulse boot` to keep it).

**A bad package costs a command, not the device.** This is the part with no
equivalent in v1 at all. On RP2350 a package runs unprivileged, with the memory
protection unit describing exactly five regions it may touch, and every pointer
it hands the firmware range-checked against those regions. All three ways a
package can misbehave are contained and confirmed on hardware:

| The package… | The cost |
|---|---|
| Uses a bad pointer | The command. A report names it; the shell carries on. |
| Stops responding entirely | The command. A timer takes the call back. |
| Runs out of its own stack | The command. |
| Asks for something that does not exist | Nothing. The call is refused. |

That last row sounds trivial and is not: `havoc` is a package built to attack
the ABI from inside the sandbox, and it runs 62 checks that all have to come
back as clean refusals.

**One image, drag and drop.** No firmware to flash and then files to paste on
top of it. Hold BOOTSEL, drop a `.uf2`, done — and after that the device
updates itself.

---

### What is new that v1 never had

- **Both cores.** v1 could not use core 1 at all; MicroPython's heap is not
  safe across cores. An unpinned task here lives on core 1 about 99% of the
  time.
- **A task manager.** `ps` shows pid, state, core, stack used against
  allocated, CPU time and where each task was started from. `kill` stops one.
  On v1 a misbehaving background service could only be found by rebooting.
- **Crash reporting that survives the crash.** A log ring and a black box in
  memory the reset does not clear, so the next boot says what the last run was
  doing when it stopped. v1 lost everything on reboot. After a bad shutdown the
  next boot also writes the black-box record and the log to `/os/crash.log`, so a
  crash survives the power being pulled as well.
- **A USB drive.** `download` presents a real FAT volume, so files move by drag
  and drop in both directions instead of over the serial line.
- **Bluetooth.** The same chip does both radios. v1 could not reach Classic at
  all — MicroPython's module is BLE only — so anything that plays audio was out
  of reach. `bt` scans, advertises and names what answers, on LE and Classic;
  `btaudio` is an A2DP source, reading a WAV off flash and playing it to a
  speaker. A2DP is four layers deep — L2CAP, AVDTP, A2DP, then SBC — which is
  why it sits in the firmware rather than in a package.
- **A runaway task is a killed task.** A task that holds a core past its 250 ms
  slice is taken off it by a timer. Scheduling stays cooperative by default, so
  the reasoning about shared state is unchanged; preemption is the safety net,
  not the normal path. On v1 a `while True:` was a reboot.
- **A memory card.** `sd` mounts one at `/sd`, and it is a second volume rather
  than a second set of commands — `ls`, `cp`, `tree` and a script all reach it
  through the same paths. Read-only FAT12/16/32, RP2350 boards only, and it has
  not yet been run against a real card.
- **The parts a handheld is made of.** `nfc` and `ibutton` for the two contact
  readers, `subghz` for a CC1101 and `lora` for an SX1276. They are firmware
  rather than packages because those buses are shared, and arbitration is not
  something one package can do on behalf of the rest of the system.
- **Settings that belong to a person.** `User.`-prefixed registry keys are
  per-account, so two people on one device do not overwrite each other.
- **A package can run a shell command** and read back what it printed
  (`fw_shell_run`) — but not from inside another package command, which used to
  overwrite the outer call's way home and is now refused.
- **A package can run from flash rather than from RAM.** The read-only half of a
  position-independent package — code, constants and the veneers into the
  firmware — holds no absolute address, so it is written to a flash slot once and
  executed where it lies. Only the writable half is resident: Nova D1 goes from
  174 KB to 62 KB. RP2350 boards only, and the parts of it a host cannot reach —
  the chip, fetching instructions out of XIP flash, and handing the memory
  protection unit a flash base — are listed as unconfirmed in `pkgslot.h` and
  have not been answered by a board. A slot reaches the firmware by index, so a
  firmware update that reordered or dropped an ABI symbol would leave those
  indices naming the wrong functions — the one corruption that does not fault, it
  just makes a package's own subcommands stop matching. The slot now records a
  fingerprint of the ABI table it was built against; a boot whose table no longer
  matches refuses the slot and loads that package from its `.app` instead, so an
  over-the-air update can never quietly break a slot-resident package. Append-only
  additions leave the fingerprint intact, so an ordinary update keeps the slot.
- **A Nova D1 app is one text file.** A `.napp` in `/nova/apps` is a short header
  and a dozen rows of `Label = shell command`. Nothing runs when one is
  installed, and nothing is executed afterwards either — the file is read. That
  is the whole security story, and it is also forced: one package call per task,
  and a Nova D1 screen is already inside one, so a screen cannot call into
  somebody else's package. What an app reaches instead is the firmware command
  surface — the radios, the contact readers, the network, the filesystem. What
  it cannot reach is the tools that happen to be packaged: `gpio`, `i2cscan`,
  `dht`, `ws2812`. A faulty app is listed with the reason it will not open
  rather than quietly dropped.
- **Protected files.** The registry, the user list, their backups and the device
  key are closed to every account except an admin: not readable, not changeable,
  and not reachable through a directory or a wildcard (`rm -r /os`, `rm /os/*`).
  That covers the shell commands, redirects, the editor, the USB drive and the
  file calls a package makes, so a guest cannot read saved secrets or edit the
  user list into making themselves an admin. v1 had no such protection.
- **Real background work.** v1's `task run` entered a foreground scheduler: it
  was scheduled tasks or an interactive shell, not both. Here the timer is just
  another task.
- **Interruptible everything.** Ctrl+C stops any command instantly, because the
  interrupt check and the scheduler yield are the same call.
- **The package loader refuses a damaged or hostile package instead of trusting it.**
  Fuzzing it found four faults, all in how it believed numbers read from the file: a
  relocation offset past the end of its section was a write wherever it pointed, and
  an odd one a misaligned read that faults on RP2040; a section-name offset past the
  end of the name table was a read from wherever it landed; and a section size or
  alignment that wrapped the 32-bit layout total allocated a small block and then
  filled it at the claimed size. Each is now a refusal with a reason. The packages
  `build.sh` produces load exactly as before.
- **Pastes and passwords arrive whole.** Only the shell's own task reads the
  console, so a background package polling for a stop request cannot take
  keystrokes meant for the prompt (it used to: pasted lines lost characters and a
  password typed at the login prompt arrived short). Anything typed while a
  command runs waits in a 512-byte stash, then in the USB buffer, which holds
  the rest back from the host when it fills. The login prompt and the line editor
  both read the stash first.
- **PIO, SPI and I2C for packages**, which is what makes drivers possible
  without touching the firmware.
- **It puts itself back together.** Settings and accounts are written twice, so
  a file that stops reading is restored from the copy beside it rather than
  lost. Every file the OS owns is read at boot, because a bad flash block on
  littlefs does not return wrong data — it returns nothing at all — and one that
  cannot be read is removed and rebuilt. `fscheck --scan` reads the rest.
- **Firmware rollback.** An update saves the version it replaces, and `update
  rollback` writes it back. Files and settings are untouched; only the firmware
  changes.
- **A device that recovers on its own.** Three starts that never reach a shell
  and it tries the cheapest fix first: load nothing — no packages, services or
  startup items, which is what breaks a working device most often. Still
  failing, it restores the saved firmware. Only when there is nothing left to
  restore does it rebuild the filesystem, which is the step that actually costs
  something. v1 had none of this: a device that would not boot needed another
  computer. Confirmed on a Pico 2 W (`failboot 2` and `failboot 3` stand in for the
  failed starts): the third start loads nothing, and the fourth verifies the saved
  image, writes it back and comes up on the older build. Getting there found that
  the ladder had never been reachable: the start count lived in a watchdog scratch
  register that the SDK's own watchdog setup overwrites before the count is read,
  so every start counted as the first. It is kept in a register nothing else
  touches now. A restart that is not a failure (a hang the watchdog ended, a
  crash) counts once and is cleared when the shell comes up.

### What matches v1

The filesystem commands down to `ls`'s exact columns. Text processing. Accounts
with salted SHA-256, roles and the guided first run. The shell: pipes, `&&`,
`||`, `;`, redirection, quoting (single and double; a quote opens only at the start
of a word, so `wifi connect Dad's WiFi` and `echo don't` keep their apostrophes),
history, the aliases. `wifi` with all its
subcommands, `ping`, `nslookup`, `ntp`. `startup`, `task`, `service`, `watch`.
The `.rps` scripting language, unchanged — scripts carry over as they are. Idle auto-logout
(`Shell.Idle_Logout`, minutes, off by default). `curl` takes all of v1's flags: `-X`, `-d`, `-H`,
`-I`, `-v`, `-s`, `-o` and `--timeout`. `pulse boot <MHz>` sets the clock the device
starts at, and it does apply it: a start that follows one which did not finish skips
it and says so, so a clock that hangs the board cannot do it twice running.
`pulse boot off` turns it off.

And the console itself: v1's tagged output, colours and boot banner, checked
byte for byte against the original escape sequences.

---

### Boards

| Board | Image | Filesystem | Sandbox | Card |
|---|---|---|---|---|
| Pico 2 W | 855 KB | 1.75 MB | yes | yes |
| Pico 2 | 352 KB | 2.75 MB | yes | yes |
| Pico W | 805 KB | 384 KB | no | no |
| Pico | 297 KB | 1.25 MB | no | no |

The image figures are the shipped `.bin` sizes, and the development build is the
largest one gets, so it is what every flash slot is sized against; the table they come from is
in `os/CMakeLists.txt`, next to the slot sizes it justifies. "Card" is a microSD
slot, which is built for the RP2350 boards only.

The RP2350 images build the scheduler, the sandbox and the package-call path at
-O3, and everything that waits on a serial line, a radio or a flash write (the
shell commands, the Bluetooth, TLS and TCP/IP stacks, littlefs and the USB and
FAT code) at -Os. That took the Pico 2 W image from 1009 KB to 855 KB, leaving
169 KB of its 1024 KB slot free; `-DRPC_COLD_SIZE=OFF` builds the old way to
compare. The RP2040 images were already built at -Os.

**The RP2040 images have not been booted.** They build, both image checks pass
on them, and the flash layout was verified by reading the constant back out of
the compiled firmware — but no Pico or Pico W has run one. Every hardware
result quoted above is from a Pico 2 W.

The RP2040 boards are back. v1.0 had to drop them because the multitasking
build did not fit in 264 KB of RAM; without an interpreter it does. They have no
package sandbox — ARMv6-M protection regions are power-of-two sized and aligned
to their own size, so the five a package needs cost more RAM than those boards
have — and packages there run with the OS's own privileges.

---

### Known limitations

- **HTTPS needs about 45 KB of free memory.** A handshake holds the session, the
  certificate chain and the key exchange in the heap. Measured on a Pico 2 W: 41 KB
  free failed and 47 KB worked. A board with Nova D1 and every developer package
  loaded used to boot with 41 KB; it now boots with 69 KB. A handshake that runs out
  says so and gives the numbers, and `unload` or a restart brings the room back.
- **A Ctrl+C behind a full stash of type-ahead waits.** Input that arrives while a
  command runs is kept, up to about 500 bytes beyond the USB buffer; past that the
  check stops reading, so a Ctrl+C typed after a very large paste is seen when the
  command ends. Nothing typed is dropped to make room.
- **A rollback copy takes most of the filesystem.** `update install` saves the running
  firmware before it applies the new one (seen on a Pico 2 W: "Rollback copy saved:
  v2.0.0 (854 KB)"), and that copy is a file of 854 KB on a 1792 KB filesystem. The next
  update over the air removes it to make room and saves the running one again.
  `update from-file` leaves the file it was given where it is, so there is not room for
  both, and it says so and carries on without a rollback copy. Restoring a saved copy
  (`update rollback --now`, and the automatic restore after failed starts) has been run on a
  Pico 2 W in both directions, 483 to 481 by hand and 486 to 481 by the ladder; the restored
  image is the one that was saved, checked against its recorded SHA-256 before it is written.
- **A filesystem that reads 100% full with a saved firmware copy on it.** Seen twice on a
  Pico 2 W, once after `update from-file` and once after an update over the air: `df`
  reported 0 KB free of 1792 KB with about 1.3 MB of files on it, every write was refused
  ("Could not write"), and `fscheck` found nothing wrong. Removing the large saved image
  (`rm /os/rollback.img`, or `rm` of the file given to `update from-file`) gave back
  1164 KB at once. It has not been reproduced since (75 hours of uptime on the next build
  and a second update over the air were normal), and the cause is not known. The updater
  now drops the saved copy and measures the room again when a download does not fit.
- **Saved Wi-Fi passwords are sealed, not unbreakable.** They are stored
  encrypted under a per-device key (`/os/device.key`, left out of backups), so a
  copy of the registry, a backup or a support dump no longer shows them, and an
  ordinary account cannot read the key or the registry (see "Protected files").
  The key is in the same flash as the passwords, so someone holding the whole
  device can still recover one: there is no secure element to put it in.
- **No package sandbox on RP2040.** Not an omission — ARMv6-M protection regions
  are power-of-two sized and aligned to their own size, so the five a package
  needs cost more RAM than those boards have. Packages there run with the OS's
  own privileges. `mpu` says which a board is doing.
- **The RP2040 images have never been booted.** As above: they build and they
  fit, and that is all anyone can say for them.
- **The card driver has never seen a card.** The command sequence that brings
  one up is host-tested against a fake card written from the specification, and
  the filesystem against volumes `fsck.fat` approves of. The electrical and
  timing layer is unproven and the source says so.
- **A task inside a lock or a flash write cannot be taken off its core.**
  Everything else can, at 250 ms. The exception is the case where interrupting
  costs more than waiting.
- **The wireless driver's lock is keyed on the core, and the OS works around
  it rather than fixing it.** cyw43's own mutex treats two tasks on one core as
  the same owner and makes a task on the other core wait in a `__wfe` with no
  timeout. Everything that reaches the radio therefore goes through one
  operation lock which migrates the caller to the core the chip came up on —
  `os/shell/netown.h` states the rule and every entry checks it, with `wifi`
  reporting a count of any that got through without it. The count is zero. The
  underlying SDK behaviour is unchanged and a new call site added carelessly
  can still reintroduce it.
- **`put` needs a sender that waits.** The device acknowledges each 256 bytes
  once they are on flash; `tools/putfile.py` waits for that and verifies a
  sha256, and is the only sender worth using. Bytes pasted by hand still work
  and are still unverified.
- **Not every v1 package has been ported.** The ones that have are in
  `repo-v2/index.json`; the rest are transcription rather than design, but they
  are still the distance left to parity.
- **No ESP32-S3.** v1 runs there; this does not yet. The portable core moves
  unchanged, but the context switch, storage and network layers do not.
- **Beta.** If something does not match the device, the device is right.

---

### Upgrading from v1

v2 replaces the firmware entirely, so installing it removes MicroPython and
everything stored under it. Anything worth keeping has to come off first —
`download` on v1, or whatever route is already in use.

Scripts carry over. Packages do not: a v1 `.pkg` is Python source and there is
no Python here.
