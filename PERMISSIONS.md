# Permissions and sudo

Three kinds of command. Anything a signed-in account may run, things that need an
admin, and things that change the system: packages, accounts, firmware, what starts
at boot, the network login, and the files in `/os` and `/etc`. The third kind runs
only as `sudo <command>`, by an admin, after that admin's own password.

```
root@vela:/> pkg install gps
[!] 'pkg install' changes the system. Run it with sudo: sudo pkg install gps
root@vela:/> sudo pkg install gps
Password for root, to run 'pkg install' ••>  ••••••
[@] [pkg] Installed gps 1.2
```

Why it is there: being signed in as an admin is not proof that anybody knows the
password. Autonomy signs root in at boot with no prompt, and a session left open
at the serial port is the same. So the commands that would let somebody keep the
device ask every time, and the everyday ones (reading, Wi-Fi, a restart) do not.

## sudo

- `sudo <command>` asks for the signed-in account's password (not root's), three
  tries, on the terminal the command came from, then runs that one command with
  sudo. A wrong password is followed by a pause, and three of them are logged.
- A password counts for **5 minutes** in that session, and each use starts the time
  again, so a run of commands asks once. The console is one session and each SSH
  login is another: a password typed in one does nothing for the others. Somebody
  else signing in at the console starts without it.
- `sudo -v` asks now. `sudo -k` forgets it. `sudo -l` lists what needs sudo.
- Only an admin can use sudo. An ordinary account typing it is refused without being
  asked anything, and the attempt is logged. An account with no password (`guest`)
  cannot authorise anything.
- A redirect after a sudo'd command is written with that sudo:
  `sudo echo 1 > /etc/flag` works. (A shell on a computer would not do that.)
- There is no `sudo -u` and no sudoers file: every admin may use sudo, and it always
  acts as that admin.

## What needs what

| Command | Anyone | Admin | Admin with sudo |
|---|---|---|---|
| `pkg` | | `list`, `search`, `info`, `update` (the list only), `repo`, `certs` | `install`, `remove`, `upgrade`, `repo add`/`remove`, `certs install` |
| `stock` | `list` | | installing a built-in package |
| `run` | a script; a package on a Pico 2 or Pico 2 W | | a package on a Pico, Pico W or ESP32-S3, where packages would run with the OS's own privileges |
| `update` | | `check`, `rollback` (what is saved), `system` (where the system packages stand), `channel` (which list it follows) | `install`, `from-file`, `rollback --now`, `--save`, `--forget`, `system install`, `channel <name>` |
| `features` | the list, `available` | | `add`, `remove` (another firmware image, at the next reboot; or a module's package), `cancel` |
| `driver` | `list`, `info` | `scan` (it drives the pins it is given) | `install`, `remove`, `use` (started at every boot) |
| `ssh` | the client, `keygen`, `pubkey`, `server status`, `server fingerprint` | | `server on`, `off`, `port`, `rekey` |
| `autonomy` | | `status` | `on`, `off` |
| `network` | | `status` | `off`; `on`, and only at the board's own USB console |
| `bt` | | `status`, `scan`, `advertise`, `link` (status), `link list`, `link revoke` | `link on`, `link off` |
| `swap` | its status, `swap test`, `swap auto` (what Swap.Auto did) | | `on`, `off`, `auto on`, `auto off` |
| `startup` | | `list` | `add`, `remove`, `clear`, `run` |
| `task` | | `list` | `add`, `remove`, `clear`, `start`, `stop`, `reload` |
| `service` | | `list`, `status` | `add`, `remove`, `clear`, `start` |
| `mkacct` | | an ordinary account (asks the password too) | `--admin` |
| `passwd` | your own (an account with no password cannot give itself one) | | somebody else's: `sudo passwd <name>` |
| `usermod`, `rmuser` | | | every form |
| `regreset`, `factoryreset`, `failboot`, `memfrag` | | | every form |
| `safeboot` | | a plain restart into maintenance | with a command to run there |
| `reg` | | reading; setting anything else | `set` of `System.Autonomous`, `System.Setup`, `System.Active_User`, `System.SafeBoot*`, `System.NetworkLock`, `SSH.*`, `BT.Link`, `Alias.*`, `Pkg.Repos`, `Driver.*`, `Board.*`, `Update.Pending` |
| Files in `/os` and `/etc` | reading (but not the account file, the registry, the device key, `/os/btlink.cfg`, `/os/ssh`, `/os/tailnet` or `/os/page`) | reading, but not the account file, the device key, `/os/btlink.cfg`, `/os/ssh`, `/os/tailnet` or `/os/page` | changing anything: `rm`, `mv`, `cp`, `touch`, `mkdir`, `rename`, `edit`, a redirect, `put`, link's `PUT`, a package's file calls; reading the account file, the device key, the Bluetooth link's credentials, the SSH host key, the tailnet keys and swapped-out memory |

Everything else is as it was. `reboot`, `wifi`, `radio`, `date`, `pulse`,
`settings`, `unload`, `pkgdisable`, `pkgenable`, `fscheck`, `alias` and the rest of
the admin commands need an admin and no sudo; `ls`, `cat`, `ps` and the rest need
nobody in particular.

The system packages (`top`, `fetch`, `settings`: PACKAGES.md, "System packages") keep
the levels they had built in. A package cannot give its command a level, so the
firmware's table of system commands (os/core/sysapps.cpp) does, by name, whoever
registers it: `settings` needs an admin whether it is built in or a package.

A few that might look as if they belong in the last column, and why they do not:

- `pkg update` only fetches the list of what is available. Installing from it needs sudo.
- `fscheck --fix` puts back missing directories and rewrites the backup copies of the
  settings and accounts. It removes nothing anybody made.
- `pkgdisable` and `pkgenable` only decide whether a package that is already
  installed loads at boot. They are what to reach for when a package stops the device
  starting, so they stay one step away.
- `bootloader` restarts into USB flashing mode. Any computer on the USB cable can do
  that anyway (by opening the port at 1200 baud), so a password on it would protect
  nothing.

`sudo -l` prints a short form of this list from the commands themselves.

### System files

`/os` and `/etc` hold everything the device runs as the console's account at the next
start: startup items, services and scheduled tasks, installed packages and their
index, the trusted certificates, a staged update. An ordinary account can never
change them. An admin can, with sudo.

Reading is as it was, with one exception: the account file (its salted password
hashes can be guessed offline), the device key that seals the saved Wi-Fi
passwords, and the SSH host key need sudo to read, for an admin too. Otherwise
being signed in, by autonomy or over SSH with a key, would be a way to the very
password sudo asks for.

Those rules are for a person's commands, a package's file calls and the host tools'
`PUT` and `GET`. The OS's own reads and writes are not commands and are not asked:
saving the settings and the account file, checking a password at login, the SSH
server loading its key, `sudo pkg install` writing `/os/pkg`, an update staging its
image.

## Work nobody is watching

Startup items, services, scheduled tasks and a command staged for a maintenance boot
run **with sudo already**. They come from `/etc` and from settings only sudo can
write, so whoever put them there proved the password doing it. Whatever they start
runs with it too.

Nothing is ever asked for where nobody can answer. A `bg` job, a package's worker, a
line a package runs (`fw_shell_run`) and the host tools' `EXEC` never prompt. They
use the session's 5 minutes if it has them (a `bg` job belongs to the session that
started it), and otherwise are refused with one line:

```
[!] sudo needs a password and this job has no terminal; run `sudo -v` first.
```

A package run with sudo (`sudo mypkg setup`) runs its own lines with it. One run
without sudo cannot ask for the password, so it either uses the session's grace or
is refused. A package that runs as a service has sudo already; started by hand, the
same work needs `sudo -v` at the console first.

Sudo is not passed on to a script that an ordinary account could have changed. A
service or startup item that runs a script from `/tmp`, a home or any other folder
an ordinary account can write, runs it as its admin but without sudo, and the log
says so. Sudo carries
into a script only when it sits in `/os` or `/etc`, where only sudo can write, or
when a person typed `sudo script ...` for that very command. A package that keeps a
script to run at boot puts it in `/etc` for this reason.

## Over SSH

A remote login is its own session, with its own 5 minutes. In a session with a
terminal, sudo asks on that terminal as at the console. A command run without one,
`ssh dev 'sudo pkg install gps'`, is refused, because the password would be typed
into something that echoes it or stores it in a script:

```
[!] sudo needs a terminal to ask for the password; connect with ssh -t.
```

`ssh -t dev 'sudo pkg install gps'` asks for it. A login never inherits sudo from
whatever started its task.

## The host tools

`rpc` and the browser tool send `AUTH` (link protocol 2, see LINK.md) the first time
the device says a request needs sudo, with the password asked for once (or taken
from `$RPC_PASSWORD` for `rpc`), and then repeat the request. `rpc --sudo` asks
first, for a long job that should not stop half way. With older firmware they ask
nothing, because there is nothing to ask.

The network bridge (LINK.md, protocol 3) changes none of this. A board without Wi-Fi
that fetches through the host still runs `sudo pkg install` and `sudo update
install` with sudo, asked for at its own prompt in `rpc term` and through `AUTH`
from `rpc exec`; the host only fetches the bytes, and decides which URLs it will.

## Forgotten passwords

Physical presence is enough, and it is the only way.

- **In a maintenance boot, sudo at the console does not ask.** `safeboot` restarts
  into one (as does the recovery ladder after failed starts). At the console's own
  prompt there, `sudo usermod root passwd` sets a new password with no old one.
  It says so on the screen and in the log. Nothing a remote login can do
  reaches it: the SSH server stays off in a maintenance boot, a remote session is
  asked as usual even if the server is started there, and background jobs and the
  host tools' `EXEC` are not let through either.
- **If no admin can sign in at all** (autonomy off, and the only admin's password
  forgotten), the accounts can only be cleared by erasing the filesystem, and every
  file goes with them. Hold BOOTSEL, plug the board in, and erase from the start of
  the filesystem to the end of the flash with `picotool erase -r <from> <to>`. The
  filesystem starts after the firmware reserve and the package slots, counted from
  0x10000000; a build writes both sizes (`fw_reserve.txt`, `pkg_region.txt` in its
  build directory). The next start runs first-run setup. On an ESP32-S3 the
  filesystem is the `rpcfs` partition (os/esp32/partitions.csv: 8 MB from
  0x800000), so `esptool.py erase_region 0x800000 0x800000` is the same step there
  (DEVICE-UNCONFIRMED: not yet run on a board). Reflashing the firmware on its own
  keeps the files, and the accounts with them.

This is deliberate. Anybody who can hold the board can reflash it with firmware of
their own, so a password the console could not get round would protect nothing and
could lose the owner their device.

## Testing

`os/host/perms_test` holds every rule above to what it says, and checks that the
shell's own sources register each command with the level the tests are about.
`os/host/sudo_test` runs the gate, the password, the grace, the background job, the
service, SSH with and without a terminal, link's `AUTH` and the maintenance boot on
real task switches. `ssh_interop_test.sh` does the SSH part against a real OpenSSH
client. What only a board can show (the prompt on a real terminal, the recovery
boot) is in TESTING.md.
