# Security

## Reporting a problem

Report it privately on GitHub with **Report a vulnerability** under this repository's Security tab (https://github.com/dash1101/RPCortex/security/advisories/new), or email **support@phylaxlabs.app** with "security" in the subject. Please don't open
a public issue for it. A useful report has:

- the board and the output of `ver`;
- what an attacker needs (on the same network, in Bluetooth range, a signed-in
  account, a package installed) and what they get;
- steps or a proof of concept.

Reports are read by the maintainer, who replies to confirm and keeps the
reporter told how the fix is going. A fix ships in a release like any other,
with a line under **Security** in its notes; the reporter is credited there
unless they would rather not be.

## Supported versions

| Version | Fixes |
|---|---|
| The latest v2 release (v2.0 "Vela II") | Yes |
| Earlier v2 builds | Fixed by updating: `sudo update install`, or the new `.uf2` |
| v1 "Vela" (MicroPython, [RPCortex-OS](https://github.com/dash1101/RPCortex-OS)) | Reports are read; fixes are not promised |

## What counts

RPCortex runs on microcontrollers, and some limits are the hardware's. These are
the boundaries the OS does claim, and a way around any of them is a security
problem:

- **Accounts and sudo.** An ordinary account cannot read or change system files
  (`/os`, `/etc`). The commands that change the system run only through `sudo`,
  by an admin, after that admin's own password, which counts for 5 minutes in
  that session only ([PERMISSIONS.md](PERMISSIONS.md)).
- **Network logins.** SSH is off until `sudo ssh server on`; it then takes a
  password or a key listed in the account's `authorized_keys` ([SSH.md](SSH.md)).
  The Bluetooth link is off until `sudo bt link on` and accepts only hosts paired
  over a trusted link ([LINK.md](LINK.md), "Over Bluetooth").
- **`sudo network off`** stops Wi-Fi, Bluetooth, SSH and the computer's link over
  USB, across restarts, until the USB console turns it back on.
- **Updates.** A board installs nothing from an update list whose Ed25519
  signature does not check, and refuses an image whose SHA-256 does not match the
  signed list ([RELEASING.md](RELEASING.md), "Signing").
- **The package sandbox on the RP2350** (Pico 2, Pico 2 W). A package runs
  unprivileged behind the memory protection unit, its memory is never both
  writable and executable, and the OS, the peripherals, flash and the
  coprocessors are out of its reach ([PACKAGES.md](PACKAGES.md), "The sandbox").
  A package that gets out is a security problem.
- **Package checks.** `pkg install` checks each download against the SHA-256 in
  the index, and the index is not written while any native package in it fails
  `pkgcheck` (`tools/pkgcheck.py`), which refuses instructions a sandboxed package
  must not use (the one exception, `havoc`, is a fault-injection tool for
  development). WebAssembly builds are checked by `tools/wasmcheck.py` instead.

These are known and by design, so not vulnerabilities on their own:

- **Physical access is full access.** The USB serial console, BOOTSEL and the
  debug pins all give control of the board, as they do on any microcontroller.
- **On the RP2040** (Pico, Pico W) there is no sandbox: a package runs with the
  OS's own privileges. Installing a package there means trusting it.
- **`sudo update install --unsigned`** installs an unsigned update on purpose, for
  forks and mirrors. It needs sudo.
- **A computer attached with RPC Studio** works as the account signed in at the
  console, as a terminal would.
- **The ESP32-S3 build** has no memory-protection sandbox yet. It runs no native
  packages; WebAssembly apps run inside their interpreter there.

Problems in RPCortex Studio or the package index go to the same address; their
own SECURITY.md files say what they cover.
