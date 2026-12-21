# Releasing

How a change becomes a release, and how a release reaches the devices, GitHub and the
websites. Everything here is driven by `tools/release.py`; `tools/release.py --help` lists
its commands.

## Versions

`vMAJOR.MINOR.BUILD`, with a label until it is final: `v2.0.640-beta`.

- **BUILD** is the commit count when the images were built. It rises on its own and is never typed
  by hand, so every release has a number no other release has and a later one is always newer.
- **MINOR** moves for a step in what the generation runs on or can do: v2.1 is the next one, and
  Phylax D1 moves there. It does not move for each release.
- **MAJOR** is a generation. It is the only thing with a codename (v1 Vela, v2 Vela II) and it
  changes when the platform does: a new kernel, a new package ABI. A release never breaks packages;
  a change that would is a new MAJOR.
- **The label** says how finished a release is:

  | Release | Meaning |
  |---|---|
  | `v2.0.640-beta` | A beta of v2.0, built at commit 640. |
  | `v2.0.702-rc`, `v2.0.715-rc2` | Release candidates; each further one counts up. |
  | `v2.0.1210-rc2.1` | A patch on rc2 (`-rcN.M`): a fix release between two candidates. Still a pre-release, rolling only; the next candidate after it is rc3. |
  | `v2.0.731` | No longer a beta: the label is dropped. |
  | `v2.1.800-beta` | The next minor, a beta again until it settles. |

- Devices compare `MAJOR.MINOR.BUILD` (`2.0.640`), so a later release always beats an earlier one.
  The label is not part of the comparison.

**Earlier releases.** v2.00-beta (tag `v2.0.0`) through v2.05-beta used `vMAJOR.ITER`, an iteration
count. They keep their tags and their notes. A device running one of them compares `2.05.635` with
`2.0.640` and sees the new form as older, so it moves across once with `sudo update online --force`
(or a reflash); after that, updates are offered as usual.

**Builds are not releases.** Only what is cut with `tools/release.py` is published; `ver` shows the
build of whatever is running, so the builds in between are told apart by their number.

The version in `os/kernel/kernel.h` is the line and label the **next** release will carry (MAJOR,
MINOR, label); the build is added when it is cut. `tools/release.py label beta|rc|final` changes the
label (counting release candidates automatically), `label patch` makes the next release a patch on
the last published candidate (`-rc2` gives `-rc2.1`, `-rc2.1` gives `-rc2.2`), and `bump minor` /
`bump major "Name"` move the line. After a candidate or a patch on one is cut, `kernel.h` steps to
the next candidate (`-rc2` and `-rc2.1` both become `-rc3`).

## Channels and milestones

A board follows one of two release lists:

- **rolling**: every release, betas and release candidates too (`releases/latest.json`).
- **stable**: milestones only (`releases/stable.json`). Milestone 1 is the finished v2.0 "Vela II";
  milestone 2 is v2.1, with a name of its own.

A release with no label (`release.py label final`, then `cut`) is a milestone: it goes to both lists,
and its images are copied to `releases/stable/` so the next beta does not overwrite them. Each
milestone gets a name and a direction of its own.

On a board, `update channel` shows which list it reads, and `sudo update channel stable|rolling|default`
changes it. Left unset, a beta or rc image follows rolling and a final image follows stable, so
testers keep getting every build and everyone else gets milestones. Changing the channel never
installs anything; a board on stable that runs a newer beta stays on it until stable passes it.

## Before v2.0 goes stable

v2.0 "Vela II" is the first release on the stable channel: what every board that has not asked
for betas will be offered, and what people will judge the OS by. `release.py label final` waits
until every item below holds for the build about to be released, and the third release candidate
(`-rc3`) is the last one before it. Each item says how it is checked.
The status column is a snapshot, and says which build it was taken on; anything measured on an
earlier build counts only as a guide.

v2.0's boards are the four Picos and the ESP32-S3; everywhere this list says "each board" or "all
boards" it means all five. Phylax D1 is not part of v2.0: it moves to v2.1, and nothing in this list
waits on it.

| # | What must be true | How it is checked | Status (dated per entry) |
|---|---|---|---|
| 1 | The host suites pass, three runs in a row, nothing skipped but the suites that need outside tools. | `os/host/run_all.sh` | **Met on rc2; one run on the rc3 line.** 2026-12-21, v2.0-rc2.1 (builds 1209 and 1211, main after the Phylax D1 rename): 164 suites passed and two skipped (`tailnet_interop`, and the WebAssembly apps without wasi-sdk), one run each; three in a row not run on this build. 2026-12-16, the rc3 line: 164 suites passed and one skipped, one run; the three in a row are still to be run on the build being released. 2026-12-10, the v2.0 candidate: `./check` once more on the rc2 build (1132), 158 suites passed and one skipped; before that three times in a row on c9aa36d (build 1126), 158 suites passed each time and one skipped (`tailnet_interop`, which needs Headscale and tailscaled); before it on 906553c (build 1124), the same. `release.py criteria` keeps only the latest run, so the three are recorded here. |
| 2 | Every published image builds and fits, with room left: the four standard images and each of `VARIANTS`. The Pico W keeps at least 8 KB of its slot. | `./build.sh` and `./build.sh pico_w --with btclassic --without sd` | **Met on rc2; partly measured on the rc3 line.** 2026-12-21, v2.0-rc2.1 (build 1212), standard images: Pico 7 KB left of 384 KB, Pico W 12 KB of 832 KB, Pico 2 13 KB of 508 KB, Pico 2 W 15 KB of 1020 KB, the ESP32-S3 app 1514 KB in its 4032 KB partition (2517 KB left); the variants were not built (`cut` builds them). 2026-12-16, the rc3 line, standard images: Pico 6 KB left of its 384 KB slot, Pico 2 5 KB of 508 KB, Pico 2 W 6 KB of 1020 KB; the ESP32-S3 app 1511 KB in its 4032 KB partition (2520 KB left). The Pico W and the variants were not measured on that build. 2026-12-10, builds 1126 and 1132, the same numbers: Pico W 10 KB left, Pico 2 W 14 KB, Pico 2 15 KB, Pico 12 KB; the variants 9 KB (`btc-nosd`) and up; the ESP32-S3 2529 KB. Package compatibility (`minos`, `needs`) took 2.1 KB of the Pico W's. |
| 3 | `pretest` passes on all four boards running the release build, and no reading is clearly worse than the last report. | `tools/pretest.py --flash --out <dir>` | **Met** on the four attached boards for v2.0-rc2.1 (2026-12-21, build 1212, `boards.py pretest --record`): Pico 2 W (14 checks, HTTPS over its own Wi-Fi), Pico 2 (13) and Pico (12) through the bridge, ESP32-S3 (11) all pass; the Pico W was not attached and was not tested. Against build 1176: the same results, readings within a few per cent (the Pico 2 W's largest free block in the memory check 13 KB against 23 KB, with phylaxd1 and tailnet installed where it had novad1; 147 KB free and 85 KB in one piece idle). The Pico 2 and Pico came back from the flash under their new USB name (Phylax) and pretest waited on the old one; fixed in pretest.py, then checked without a second flash. Before that: (2026-12-10, build 1132, the rc2 build; build 1126 before it): all five pass again, the same way; on the Pico 2 W with both running, `update check` failed for want of memory and passed with Phylax D1 stopped (Known issues). Build 1118: all five pass, the Pico, Pico W and Pico 2 (13, 12, 13 checks) flashed by `boards.py pretest`, the ESP32-S3 (11) and the Pico 2 W (14, HTTPS over its own Wi-Fi) by hand. The Pico 2 W passed with Phylax D1 and `tailnet` stopped; with both running, `selftest` could not start a task or make its own HTTPS request for want of memory (Known issues). Earlier (2026-12-09, build 1103, the first release candidate): all five boards pass, the Pico 2 W too (14 checks, HTTPS over its own Wi-Fi), the Pico, Pico W, Pico 2 (13, 12, 13) and the ESP32-S3 (11). Readings as build 1068's; 16 KB file writes 6 to 9% slower on the Picos, one sample each. |
| 4 | Each board has run at least 8 hours of mixed use with no reset, no hang and no failed HTTPS request after a join; free memory and the largest free block end where they started, give or take what a cached package holds. The W boards run with Wi-Fi drops and SSH sessions. | `tools/soak.py --load` (with `--ssid` and `--ssh` on the W boards), the END line and every STUCK, FAIL, SLOW and RESET in the log | **Met except the Pico 2 W** (2026-12-09, 8 hours each with `--load`, no reset anywhere, free memory and the largest block ending where they started): Pico W (1087, `--ssid`) every action passed, 137 of 137 joins with HTTPS straight after, 59 KB free and 48 KB in one piece from start to end; Pico (1088) every action passed, 134 to 141 KB free; ESP32-S3 (1088, `--ssid`) every action passed, `tabs` 266 of 266, 125 of 125 joins with HTTPS; Pico 2 (1088) every action but one `tabs` (290 of 291). That one was a bug and a soak artifact together, both fixed: keys typed while `tabs` closed went to a closing tab (fa50951), and the soak stopped reading the port for 15 s so the board dropped the prompt (f42ebf5); a key sent with Ctrl+B d was lost 10 of 10 times before and reaches the shell 10 of 10 after. The Pico 2 W has not soaked on this build (its 72-hour run is on an earlier one). |
| 5 | The Pico 2 W runs 72 hours joined to Wi-Fi with no reset and no leak. | `tools/soak.py --hours 72 --ssid <net>` | **Not yet**: the last 72-hour run was build 486, in October, before the new allocator, `tabs`, the package cache and `tailnet`. |
| 6 | No known bug loses data: files, the registry and its written-behind changes, accounts and saved Wi-Fi survive a power cut and a firmware update. | The open bugs, and a power cut during a soak on one board | **Partly** (stable-fixes, 2026-12-09): `powercut_test` cuts the power at every erase and program, and inside each, of file writes, appends, copies and renames (749 cut points), the registry and accounts with saved Wi-Fi (127), each update staging path (about 205 each), a long redirect, a rollback and the RP2040 final copy; at every cut the files and settings are the old or the new, never lost or mixed, and the board starts the old firmware, the new or (RP2040) the boot ROM's drive. Fixed from it: a registry over 4 KB cut short, the A/B partition's startable part written before the rest, a rollback's erase of a still-startable partition, the RP2040 final copy, and a redirect kept only 16 KB. On boards, 2026-12-10: the power pulled by hand from all five (Pico, Pico W, Pico 2, Pico 2 W, ESP32-S3) while each was writing a file in a loop over its console; every one started again and kept every write it had acknowledged, in order, with nothing torn, and the Pico 2 W brought its services (Phylax D1, tailnet) back. One cut per board, at no chosen moment: the cut points are `powercut_test`'s job. |
| 7 | Updating works on the release build: over the air from the previous release on the Pico 2 W and Pico 2 (A/B, rollback, the recovery ladder), `rpc flash` on the RP2040 boards, the signed list checked. | `update install`, `update rollback --now`, `failboot`, `rpc flash` on each board | **Met except the Pico 2 W** (2026-12-09): a Pico 2 on 971 updated over the air to a final-labelled 2.0.1092 from the signed stable list (partition B), and `sudo update rollback --now` took it back (partition A). The ladder on the same pair: `failboot 2` gave a maintenance start (build 1098: no packages, services or startup items), and `failboot 3` on 1092 switched back to 971 in partition A by itself (the boot and ladder code is the same in 1092 and the release build). `failboot 3`'s warning had said nothing was saved to restore; it names the kept partition now (d64643a, read on the board at 1099). `rpc flash` put 1098 on the Pico, Pico W, Pico 2 and ESP32-S3 in the final pretest; a Pico W on 971 checked the signed list and was told to `rpc flash`. The Pico 2 W has not run any of this on the release build: only its owner flashes it. |
| 8 | The stable list works end to end: the lists a final cut writes (`releases/stable.json`, each board's `stable/images-<board>.json`, signed) are offered to a board of the previous release on `update channel stable`, and it installs and starts the new image. | `cut` writes the lists only with `--publish`, so this is checked before it: `release.py label final` in a throwaway worktree (`tools/worktree.sh`), the lists written and signed by `release.py`'s own functions (`gather_images`, `stable_manifest`, `sign_file`) into a local web server, and a `-testlist` image of the previous release reading them | **Met** (2026-12-09, build 1092 labelled final in a throwaway worktree): the lists were written and signed by `release.py`'s own functions and served locally. A Pico 2 on 971 with `update channel stable` was offered 2.0.1092 and installed it from `stable/`, both lists' signatures checked; a Pico W on 971 was offered it and told to `rpc flash`. Found on the way: the entries named the codename twice (d939820), and a Pico W's `update check` said to `update install` (e97b153). Not exercised: the system-package lists (`sys/<version>/`), which the local server did not have. |
| 9 | No core is held for more than 2 seconds in the soak, except where a Known issues line says why. | The SLOW lines and `ps -s` in the soak log | **Met** on the Pico W (build 1087, 8 hours): the longest hold all run was 1.57 s, the radio's start at boot. `ps -s` after a reboot names `wifi-join` (1,544 ms, at pc `best_effort_wfe_or_timeout` from `sem_acquire_block_until`): `cyw43_arch_init` loads the chip's firmware and the SDK's `cyw43_delay_ms` waits in `async_context_wait_until`, which sleeps the core rather than yielding. Once a boot (and at `radio on`), not while running. Making that wait yield would let core 0's other tasks run while the driver's lock is held, and one that then waited on that lock would block the core with no way back; that is a v2.1 change, not a release-week one. The TLS handshake's hold (3.2 s before) is gone: it yields every 10 ms. The ESP32-S3 (0.42 s), Pico 2 (0.50 s) and Pico (0.45 s) hold under 0.5 s on build 1088; the Pico 2 W has not run this build. |
| 10 | Every Known issues line in the notes since the last milestone is fixed, written down as accepted for v2.0, or moved to the task list. | CHANGELOG.md | **Met** (2026-12-09, build 1088): each line of 2.0.864, 2.0.884 and 2.0.971 is fixed (Unreleased, Fixed), written down under Unreleased, Known issues, as accepted with its reason, or moved to v2.1 there. The last, the TLS handshake's hold on a Pico W's core 0, is fixed: the handshake runs in a task that yields every 10 ms. |
| 11 | The documents describe the release build: README's board table, PACKAGES.md's ABI version, `help` for every command, TESTING.md, this file; `releases/boards.json` names the release build as verified for each board. | `help_test`, a read-through, boards.json | **Met except the Pico 2 W's entry** (2026-12-09; for v2.0-rc2.1 boards.json names build 1212 for the Pico 2 W, Pico 2, Pico and ESP32-S3, and the Pico W's earlier build): `help_test` passes; README's board table has all five boards; PACKAGES.md is at API 1.37, as `rpc_app.h` is; the docs were read against the code (c41353b). boards.json names build 1099 for the Pico, Pico W, Pico 2 and ESP32-S3, and 970 for the Pico 2 W until it is flashed and pretested. |

## When a release is cut

- **Every push of `main` to GitHub is a release.** Commit locally as the work happens, and when it
  is time to publish, `tools/release.py cut --publish` builds, tags, pushes and creates the GitHub
  release in one go. Nothing reaches `main` on GitHub without a version number of its own.
- **An urgent fix goes out on its own**, straight away, as its own release. It is not held back
  for other work that is not ready.
- The build number makes each release's version its own. The label says how finished the line is:
  `-beta`, then `-rc` and `-rc2` and so on, then no label (see Versions above).
- The `Summary:` line names the most important change first. A release with only Fixed and
  Security entries is a fix release and its summary says so ("Fixes for ..."). One with New
  entries leads with the biggest new thing.

## Writing the notes as the work happens

`CHANGELOG.md` starts with an **Unreleased** section. Anything a person using the device, a
package author, or someone on the website would notice goes in it when the change lands, not at
release time. Every entry goes under exactly one of six categories, always in this order:

```
## Unreleased

Summary: One plain sentence on what this release is.

### New
### Improved
### Fixed
### Security
### Changed
### Known issues
```

| Category | What goes in it | Example |
|---|---|---|
| **New** | Something that did not exist before: a command, a feature, a package API call, a supported board, a tool. | `link`: a mode for programs on a computer to run commands and move files. |
| **Improved** | Something that already existed and now works better: faster, smaller, less memory, clearer messages, easier to use. Say by how much. | Packages are 7 to 19% smaller on disk (Phylax D1 440 KB to 365 KB). |
| **Fixed** | Something that was wrong. Say what was wrong and what is true now. | `wc -l file` said "No such file: -l". It counts lines now. |
| **Security** | Anything about who can do what, or what is exposed: permission checks, accounts, passwords, network services, certificates. A security fix goes here, not under Fixed. | `mkdir` now asks the same permission question as every other command that writes. |
| **Changed** | Something that now behaves differently in a way a person may need to act on: a renamed or removed command, a different default, a package API change, a new file layout. Anything that breaks existing use goes here, and says what to do. | `download` only runs at the prompt; in the background it never saw a key. |
| **Known issues** | Open problems a reader would otherwise trip over, and anything that has not run on real hardware yet. | The Pico and Pico W images have not been booted on a board. |

Guidelines for an entry:

- One line, or two when it needs them. Say what a person sees, not how it was built.
- Name the command or the screen: "`update check` no longer offers a build the device rolled back
  from", not "fixed the refused marker".
- Use numbers when there are some (sizes, times, before and after).
- Write it plainly, the way it would be said out loud. No dashes used as punctuation; use commas,
  periods or parentheses.
- The `Summary:` line becomes the headline of the release, so write it for someone who reads only
  that line. A placeholder or an empty summary stops the release, and so does a heading that is
  not one of the six categories (its entries would otherwise be left out).
- The older names `Added` and `Known limitations` are still read, as New and Known issues.

## Cutting a release

1. Be on `main` with everything committed, and Unreleased written.
2. `tools/release.py status` shows the version, the build the images would carry, the notes and the
   board status.
3. `tools/release.py cut` is a dry run. It prints every step and the release notes exactly as GitHub
   will show them, and changes nothing.
   Before publishing, `./check`, then flash the new images onto every board and pretest them:
   `tools/boards.py pretest --all --flash --record --out <dir>` (a board whose config says
   `flash = false` is flashed by hand first, `rpc flash`). It installs and runs the `selftest`
   package on each board (memory, filesystem, timers, tasks, the shell, the registry, and the
   network: DNS, HTTPS, and a certificate that must be refused) and times a 128 KB transfer each
   way. Any FAIL stops the release; compare the readings with the last report, since a check can
   pass and still be slower. `--record` writes each pass into `releases/boards.json`: commit it.
   `cut --publish` refuses unless every board is recorded on the build being cut, or on an
   earlier one when nothing that reaches an image has changed since (`releases/`, documents, CI,
   the host suites and the host-only tools are all that may). `tools/release.py criteria` shows
   the stable list with these checked.
   Do not edit the source while `release.py` builds: it builds the working tree.
4. `tools/release.py cut --publish` then:
   - builds each board's standard image and every variant in `VARIANTS` through `./check`, several
     at once, then the host suites once,
   - checks each image was built as this version and build,
   - writes `releases/latest.json` and the images it points at, which is what `update install` reads,
     and each board's `releases/images-<board>.json` (every image for that board, variants included),
   - signs `latest.json` and each board's list, and writes the `.sig` beside each (Signing, below),
   - for a release with no label, writes `releases/stable.json` and copies its images to
     `releases/stable/` (Channels and milestones, above),
   - writes this build's system packages and their signed lists, `releases/sys/<version>/<arch>.json`
     (`sys/2.0.1134/armv8m.json`) with the `.app` files in `<arch>/` beside it (PACKAGES.md, "System
     packages"); a later release leaves them in place, because a board fetches the ones of the build it runs,
   - writes versioned copies, the system packages in one zip, and `SHA256SUMS` for the GitHub release,
   - turns Unreleased into a dated section of `CHANGELOG.md` and adds a fresh one,
   - adds the release to `releases/releases.json`, which the websites read,
   - commits, tags (the version as written: `v2.0.971-beta`), pushes, and creates the GitHub release,
   - then, after a release candidate, steps `kernel.h` to the next one (`-rc` becomes `-rc2`), and
     after a milestone puts it back to `-beta`, so the next cut is not a second milestone by
     accident; that is committed and pushed. After a beta nothing changes: the build number moves
     by itself.

`tools/release.py notes` prints the release notes from Unreleased as GitHub will show them, and
`cut --skip-build` uses the images already in `out/` (they must be for the build being cut).
`tools/release.py image <preset>` (or `image <board> --with ... --without ...`) builds one custom
image and stops: nothing is tagged, published or offered by `update`; `image` alone lists the presets.

A tag is never moved or deleted by the tool. A mistake in a release is fixed by the next one.

## Signing

Firmware checks that `latest.json` is signed by an RPCortex release key before `update check` or
`update install` uses it, over the board's own Wi-Fi or through the bridge. The list names each
image's SHA-256, so a signed list covers the images as well.

- **Two keys**, Ed25519. The primary signs every release. The backup stays offline and signs only if
  the primary is lost; firmware accepts either, so losing one key never strands a board. The public
  halves are in `os/core/relsig.cpp`. Replacing a key means a release, signed by a key the boards
  already trust, whose firmware lists the new one.
- **The private keys are never in a repository.** `release.py` reads `$RPC_SIGNING_KEY`, or
  `~/.config/rpcortex/release-signing/primary.pem`, and signs with the `openssl` command. A dry run
  signs a scratch copy, so a missing key shows up before `--publish`. Without a key nothing is
  published, because every board that checks would refuse the list.
- **`latest.json.sig`** is one line per signature, `ed25519 <key id> <base64>`, the key id being the
  first 8 hex digits of SHA-256 of the public key. Committed with `latest.json`, in the same commit.
- **The override** is `sudo update install --unsigned`: for someone running their own fork or a mirror.
  `update from-file`, a `.uf2` and BOOTSEL never read the list and are unchanged.
- **A test image** that reads its list from elsewhere: `RPC_TEST_MANIFEST_URL=<url> ./build.sh <board>`.
  It is named `-testlist` and `release.py` refuses it.

## Where a release shows up

| Place | How it updates |
|---|---|
| A device | `update check` reads `releases/latest.json` from `main` (on the stable channel, `releases/stable.json`; for a variant, its board's `images-<board>.json`). It is live the moment the release commit is pushed. |
| The GitHub release | Created by `cut --publish`: the summary, the notes by section, an install table with each board's hardware status, the images and `SHA256SUMS`. |
| The websites: release list, Get page, version on the home page | Read `releases/releases.json` and `releases/boards.json` from `main` in the browser. Nothing is edited on either site for an ordinary release. |
| `CHANGELOG.md` | Rolled by the tool. |

## What is still done by hand

- **`releases/boards.json`**, when a board is tested: set `status` to `verified` and
  `verified_build` to the build that was run. The Get page and the release notes show it.
  A board that is not listed as verified is shown as not yet booted.
- **A new major** also needs its docs set (one per major, with "since v2.4" notes where behaviour
  differs) and its codename page on the site. `bump major "Name"` prints a reminder.
- **Package releases** are separate: `package.cfg`, the rebuilt `.pkg` and `repo/index.json`, as
  described in the package repository.

## Rules

- `releases/releases.json` and `releases/latest.json` are generated. Fix the notes in
  `CHANGELOG.md` and the code, not the generated files.
- Each release gets its own tag, named by its version. There is no moving "latest beta" tag.
- A release is cut from a commit that passes CI. The tool refuses a dirty tree.
- The first release, `v2.00-beta`, was published before this tool existed, under the tag `v2.0.0`. It is
  in `releases/releases.json` as `v2.00-beta`, and the tag stays as it is.
