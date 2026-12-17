# Releases

What a device and the websites read. Written by `tools/release.py`; nothing here is
edited by hand except `boards.json`.

| File | Read by | What it is |
|---|---|---|
| `latest.json` | a device, for `update check` | One entry per board with the size and SHA-256 of the raw image, plus the RP2040 variants (`LATEST_VARIANTS` in `tools/release.py`), which those boards find only here. Firmware reads at most 4 KB of it. The entries share their shape with a package index entry on purpose, so the same scanner reads both. |
| `latest.json.sig` | a device, before it trusts `latest.json` | Its Ed25519 signature by an RPCortex release key (RELEASING.md, Signing). |
| `images-<board>.json` and `.sig` | a Pico 2 or Pico 2 W, for `features` and `update install --variant` | Every image published for that board, the standard one and each variant, in the same shape as `latest.json`, signed the same way. |
| `rpcortex-v2-<board>.bin` | a device, for `update install` | The raw image, copied into flash directly. A variant's name says how it differs from the standard image (`rpcortex-v2-pico_w-nobt.bin`). |
| `rpcortex-v2-<board>.uf2` | the boot ROM | The same image wrapped so drag and drop works: every 256 bytes in a 512-byte block with a header. Pure overhead for an update, which is why both exist. |
| `rpcortex-v2-esp32s3.factory.bin` | esptool, `rpc flash` | The ESP32-S3's whole image (bootloader, partition table and app) for offset 0. Its `.bin` is the app alone, which is what an update writes. The filesystem is in neither, so files are kept. |
| `sys/<version>/<arch>/` and `<arch>.json` | a device, for `update system` | The system packages (`top`, `fetch`, `settings`) built for that release, one folder per processor family (`armv6m`, `armv8m`), with a signed index. |
| `stable.json` and `stable/` | a device on the stable channel | Written only when a release with no label is cut: the milestone's list, and its images, kept apart so the next beta does not overwrite them. |
| `releases.json` | the websites | The history, newest first: version, build, date, summary, notes by section, and the assets with sizes and checksums. |
| `boards.json` | the websites, the release notes | Which boards have run which build. Edited by hand when a board is tested. `flash` says how a board is written from a computer when it is not a `.uf2` through BOOTSEL (`esptool` for the ESP32-S3). |

`ver` in `latest.json` is `MAJOR.MINOR.BUILD`, for example `2.0.640`, the same string
`RPC_OS_BUILDVER` compiles into the image. `repo_version_cmp` compares it number by number,
so a later build beats an earlier one and `2.1.x` follows every `2.0.x`. The build is the
commit count at the time the images were built. (v2.01-beta to v2.05-beta wrote
`MAJOR.ITER.BUILD`, such as `2.05.635`; RELEASING.md says how a device on one moves across.)

Release flow and how to write the notes: `RELEASING.md`.
