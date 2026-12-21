# The link protocol

How a program on a computer drives an RPCortex v2 device over its serial console:
run a command and get its output and exit status back, send a file, fetch a file,
list a directory. It is what [RPCortex Studio](https://github.com/dash1101/rpcortex-studio)
speaks: `rpc`, `rpc tui`, the desktop app, and the browser tool in its `web/`.

The console is built for a person: a line editor that echoes and repaints, colour,
prompts, suggestions. A program reading that has to guess where a command's output
starts and ends. Link mode is the same console with all of that switched off and
every answer framed, so nothing has to be guessed.

In short: send `0x03`, then `link` at the shell prompt; read the `HELLO` frame;
send one request per line (`EXEC`, `PUT`, `GET`, `LS`, `STAT`) and read frames until
its `OK` or `ERR`; send `BYE` to get the prompt back.

Protocol version: **4**. A host reads `proto` from `HELLO` and sends only what that
version has:

| proto | Added |
|---|---|
| 1 | `HELLO`, `PING`, `EXEC`, `PUT`, `GET`, `LS`, `STAT`, `BYE` |
| 2 | `AUTH` and the `sudo` error, for firmware where installing a package or changing `/os` or `/etc` needs sudo (PERMISSIONS.md) |
| 3 | `BRIDGE` and the fetch frames: a board with no network of its own asks the host to fetch a URL for it ("The network bridge") |
| 4 | `BTPAIR` and the `ble=` field: the Bluetooth link ("Over Bluetooth") |

On the ESP32-S3 link mode runs on the UART console and over SSH. That board has no
Bluetooth link, network bridge or network port yet (`ble=0`, `bridge=0`).

## Entering and leaving

Link mode is a shell command, `link`. It runs as whoever is logged in, with that
account's permissions, exactly as if each request had been typed at the prompt.

A host enters it from a prompt:

1. Send `0x03` (Ctrl+C) and wait about 200 ms. That abandons anything half-typed.
2. Look at what came back. If nothing did, send an empty line (`\r`) and look
   again. A login prompt ignores Ctrl+C and refuses an empty answer without
   counting it as a try.
3. Only at a shell prompt (`user@host:/path>`), send `link\r`. At a login prompt
   (`Username`) nobody is logged in: log in first, or ask the user to. Never type
   `link` at a login prompt.
4. Read until a `HELLO` frame arrives (below). Everything before it is the echo
   of the command and a one-line notice for a person; ignore it.

If the device answers `'link' is not a command`, the firmware is older than link
mode; see "Older firmware" below. A device found already in link mode (a tool
that crashed and left it there) answers a `HELLO` request with a frame.

It leaves link mode, sends a `BYE` frame (`0x1E BYE`), and the normal prompt
comes back, when:

- the host sends `BYE`;
- a `0x03` byte arrives while it is waiting for a request (so a person who typed
  `link` by accident gets out with Ctrl+C);
- the USB host stops asserting DTR (the port was closed) for 3 seconds. (Not on the
  ESP32-S3, whose console is a UART with no DTR to watch: a host there sends `BYE`.)

## Over SSH

From v2.0.700, link mode also runs on an SSH session, for a host on the same
network: the session's command is `link` (an `exec` request, as `ssh
user@board link` sends), and the requests and frames go over that channel
instead of the console. Everything above applies, with these differences:

- There is no prompt to get to. The session runs `link` straight away: read until
  the `HELLO` frame, and send nothing first. **Never send `0x03`**: on SSH it is
  the session's interrupt, which ends link mode (as closing the channel does).
- It runs as the account the session signed in as. AUTH and sudo work as on the
  console, for that session.
- It ends when the channel or the connection closes, and after **90 seconds with
  no request**: a phone that leaves the network closes nothing, and that is how
  the board finds out. A host that stays connected while idle sends `PING` (every
  30 seconds is plenty).
- One host tool at a time, across the console and SSH. A second one gets
  `Link mode is already running (one host tool at a time).` and no `HELLO`.
- The board's SSH server offers one host key (ECDSA P-256). A host pins it when
  pairing over a trusted link (`ssh server fingerprint` gives it as
  `SHA256:...`), and signs in with its own key, added to the account's
  `~/.ssh/authorized_keys`. Firmware before v2.0.700 answers `'link' talks to a
  host tool over the console, so it runs only at the prompt.`

## Over Bluetooth

On firmware with link protocol 4 whose HELLO says `ble=1` (the standard Pico W and
Pico 2 W images; a custom image built without the `blelink` feature says `ble=0`),
link mode also runs
over Bluetooth Low Energy, for a browser (Web Bluetooth) or a program nearby. The
radio carries an encrypted, mutually authenticated channel, and link mode runs
inside it exactly as it does over SSH (the list above): it starts at once with the
`HELLO` frame, it runs as the paired account, `0x03` is never sent, it ends with the
connection or after 90 seconds with no request, and it is one host tool at a time.

The channel does not use Bluetooth's own pairing or encryption, and needs neither:
the security is all in the layer described here, so it works the same in every
browser and system that can open a GATT connection.

**Pairing** happens once, over a link that is already trusted: the USB console, or
SSH. The `BTPAIR` request (below) proves the account's password and returns a
credential: a 16-byte id and a 32-byte secret, shared by the board and that one
host. The host keeps the secret (a browser keeps it as a non-extractable key and
never as bytes); the board keeps it in `/os/btlink.cfg`, which only sudo can read.
Nothing secret ever crosses the radio, and nobody in range learns anything that
helps them connect. `bt link list` shows a board's credentials, `bt link revoke
<id>` removes one, and removing the account removes its credentials too. Changing
the account's password does not (as with SSH keys): for a lost laptop, revoke its
credential.

**Off by default.** `sudo bt link on` starts it, and it stays on across restarts
until `sudo bt link off`. While on, the board advertises the service below as
`RPC <device id>`.

### The service

| | UUID | |
|---|---|---|
| Service | `de82d80e-6aa8-4de2-96bf-e3bf1102fae3` | |
| RX | `322d5cd6-5868-40e0-9a90-46c1c04b9ba1` | write, write without response: host to board |
| TX | `89328886-14ca-4517-b446-eb33f03fa12b` | notify: board to host |

Each direction is a byte stream. Writes and notifications are pieces of it (a
notification is at most the connection's ATT MTU less 3 bytes) and say nothing
about where a message starts or ends. The stream is a run of messages:

```
type (1 byte) | length (2 bytes, big-endian) | body (length bytes)
```

| Type | Name | From | Body |
|---|---|---|---|
| `0x01` | `HELLO` | host | version `0x01` (1) \| credential id (16) \| host public key (65) \| host nonce (32) |
| `0x02` | `ACCEPT` | board | board public key (65) \| board nonce (32) \| board MAC (32) |
| `0x03` | `FINISH` | host | host MAC (32) |
| `0x04` | `DATA` | either | AES-256-GCM ciphertext and its 16-byte tag; 1 to 1024 bytes of plaintext |
| `0x7F` | `REFUSED` | board | reason (1): 1 not paired, 2 busy, 3 too many attempts, try later, 4 unsupported version |

Public keys are P-256 points, uncompressed (`0x04 || x || y`). Before `FINISH` is
accepted the board reads nothing but `HELLO` and `FINISH`, each at its exact length;
anything else, or a body longer than 1040 bytes at any time, ends the connection.
`REFUSED` is the board's only plaintext message after `HELLO`, and the connection
closes after it. "Not paired" covers an unknown id and a wrong MAC alike.

### The handshake

The shape is TLS 1.3's pre-shared key with an ephemeral Diffie-Hellman exchange
(`psk_dhe_ke`): both sides prove they hold the credential's secret, the session
keys come from a fresh P-256 exchange too, so a secret stolen later cannot decrypt
a session recorded today, and every value is bound to the whole transcript.
HMAC and SHA-256 are HMAC-SHA256 and SHA-256; HKDF is RFC 5869 with SHA-256.
`dh` is the 32-byte x coordinate of the shared point; `secret` is the credential's.

```
th1    = SHA-256("RPCortex BLE link v1" || HELLO body || board public key || board nonce)
prk    = HKDF-Extract(salt = secret, ikm = dh)
mac_b  = HMAC(HKDF-Expand(prk, "board finished" || th1, 32), th1)       sent in ACCEPT
th2    = SHA-256(th1 || mac_b)
mac_h  = HMAC(HKDF-Expand(prk, "host finished" || th2, 32), th2)        sent in FINISH
th3    = SHA-256(th2 || mac_h)
key_hb = HKDF-Expand(prk, "host to board key" || th3, 32)     iv_hb = HKDF-Expand(prk, "host to board iv" || th3, 12)
key_bh = HKDF-Expand(prk, "board to host key" || th3, 32)     iv_bh = HKDF-Expand(prk, "board to host iv" || th3, 12)
```

The host checks `mac_b` before it sends `FINISH`, and gives up on a wrong one: that
is not its board. The board checks `mac_h` (in constant time) and sends nothing in
`DATA` before it has. A public key that is not a point on the curve is refused.

### Records

The n-th `DATA` message in a direction (n from 0) is sealed with that direction's key,
the nonce `iv XOR (four zero bytes || n as 8 bytes, big-endian)`, and as additional
data its own three header bytes. There is no counter on the wire: a message dropped,
repeated or reordered fails its tag, and a failed tag ends the connection. The
plaintext inside is the link protocol's bytes, requests one way and frames the other,
cut wherever is convenient. A side closes the connection before n reaches 2^32.

### Limits

One connection at a time, and it must finish the handshake within 10 seconds. At
most 6 handshakes a minute in all (each costs the board an elliptic-curve
multiplication); beyond that `REFUSED` 3. At most 8 credentials per board.

### Browsers

Web Bluetooth is in Chromium browsers (Chrome, Edge, Opera) on Windows, macOS,
ChromeOS and Android, and on Linux where the browser has it switched on
(`chrome://flags/#enable-web-bluetooth`). Firefox and Safari do not have it. The page
must be served over https or from localhost. The browser tool's copy on
rpc.phylaxlabs.app shares that site's origin, so the credentials it keeps are that
origin's.

## Framing

**Host to device:** one request per line, ending `\n` (a `\r` before it is
ignored). UTF-8; paths are passed through byte for byte. At most 1100 bytes,
counted in bytes, including the newline. The first word is the
verb; words are separated by one space. Where a request ends in a path or a
command line, that last field is the whole rest of the line, spaces included.

**Device to host:** one frame per line. **A frame starts with the byte `0x1E`**
(ASCII record separator), then the frame type, then optional fields, then `\n`.

```
0x1E TYPE [field ...] \n
```

Frames may end in `\r\n`. A frame can also follow part of a background line on
the same line, so look for `0x1E` anywhere in a line, not only at its start.

Any line that does not start with `0x1E` is not part of the protocol. Background
tasks (a service, the scheduler, a log line from the network) can still print
while link mode runs, and their lines can appear between frames. A host should
pass them on to the user or log them, never parse them. Frames are written whole
under the output lock, so a background line never lands in the middle of one.

There is no echo, no colour and no prompt in link mode.

**Every request gets exactly one final frame**, `OK` or `ERR`, after any
intermediate frames. A host sends one request, reads frames until the final one,
and only then sends the next. Requests are not pipelined.

```
0x1E OK [key=value ...]
0x1E ERR <code> <message to show a person>
```

Error codes:

| code | meaning |
|---|---|
| `badreq` | unknown verb, missing field, line too long |
| `nofile` | path does not exist (or is the wrong kind) |
| `perm` | this account may not read or change that path |
| `nospace` | the filesystem cannot hold it |
| `digest` | a transfer's SHA-256 did not match; nothing was kept |
| `toolong` | the path is longer than the device can resolve |
| `busy` | another transfer holds the console, or out of memory |
| `timeout` | the host went quiet in the middle of a transfer |
| `cancelled` | the host sent `CANCEL` |
| `io` | the filesystem refused a read or write |
| `sudo` | the request needs sudo and the session has no grace: send `AUTH`, then the request again (protocol 2) |
| `auth` | `AUTH` was given the wrong password, or the account has none (protocol 2) |
| `nobridge` | `BRIDGE on` to an image that cannot bridge (protocol 3) |
| `netoff` | `BRIDGE on` while `network off` is in force (protocol 3) |
| `full` | `BTPAIR` with 8 hosts paired already (protocol 4) |
| `unsupported` | `BTPAIR` to an image without Bluetooth (protocol 4) |

Binary data travels as **standard base64** (RFC 4648 alphabet, `=` padding) in
`D` lines and frames. Each `D` carries at most the `chunk` number of bytes from
`HELLO` (768 in protocol 1, which is 1024 base64 characters).

## Requests

### HELLO

Sent by the device unprompted on entering, and again on request.

```
> HELLO
< 0x1E HELLO proto=4 os=v2.0.1191-rc3 build=1191 board=pico arch=armv6m user=root cwd=/ chunk=768 exec_max=32768 bridge=1 ble=0 time=1797501600
< 0x1E OK
```

On entry the `HELLO` frame comes on its own, with no `OK` after it, because there
was no request. `exec_max` is the most output one `EXEC` can return; with little
memory free the device keeps less (over the console a sixteenth of free memory,
2 KB on a Pico W; over SSH and Bluetooth a quarter), so a host relies on
`truncated=` rather than on this number. `bridge=1` (protocol
3) says the image can use the host's network (see "The network bridge"). Images
without Wi-Fi use it for every web request; images with Wi-Fi (from the release after
v2.0.746-beta) say
`bridge=1` too and use it only while Wi-Fi is not joined. Older Wi-Fi images say
`bridge=0`, and so does the ESP32-S3. `ble=1` (protocol 4) says the Bluetooth link
and `BTPAIR` are there. `arch` is the package
architecture the board runs (`armv8m` on RP2350, `armv6m` on RP2040, `xtensa` on the
ESP32-S3, which runs no native packages, only a package's WebAssembly build): a host
installing a thin package picks the build for it. A fat package's slice is chosen
on the board, and a build for the wrong processor is refused there by the loader.
`cwd` is
percent-encoded (a space is `%20`, a percent sign `%25`) so that every field is
one `key=value` word. Fields may be added in later versions; a host ignores keys
it does not know.

`time` (firmware from 2026-12-15) is the board's clock in Unix seconds, UTC; it is
left out while the clock is not running. Boards have no battery-backed clock, so a
host may put it right with `EXEC date set YYYY-MM-DD HH:MM:SS` (UTC, an admin's
command) when it is off. RPC Studio does that when it is more than a minute out.

### PING

```
> PING
< 0x1E OK
```

### EXEC <command line>

Runs the line through the shell's own runner: pipes, `&&`, `;`, redirection and
aliases all work, and the same permission checks apply. Output is captured,
including status lines such as `[!] ...` (without colour), and returned when the
command finishes.

```
> EXEC ls /home
< 0x1E OUT ICBUWVBFICAgU0laRSAgIC4uLgo=
< 0x1E OUT ...
< 0x1E OK rc=0 truncated=0
```

- `OUT` frames carry the output in base64, in order.
- `rc` is 0 when the command succeeded and 1 when it reported an error.
- `truncated=1` means the output passed `exec_max` and the rest was dropped.
- Over the USB console the `OUT` frames arrive as the command prints; over SSH and
  Bluetooth they come when it has finished.
- While a command runs, the host must not send anything except a single `0x03`
  byte, which interrupts it the way Ctrl+C does at the prompt, and (protocol 3,
  once the host has offered the bridge) the lines that answer a `FETCH` frame.
  `FETCH` and the frames that go with it can arrive between the `EXEC` and its
  `OUT` frames; see "The network bridge".
- An interrupted command ends `OK rc=1`, with `[?] Interrupted.` in its output.
- A command that stops to ask a question (a yes/no confirmation) waits for keys
  the host is not sending. Use the terminal for those, or send `0x03` to give up.
- sudo never asks for a password here: the keys come from a program. A command
  with `sudo` in front runs while the session has a grace (`AUTH` starts one).
  Without one, the line stops at that command (nothing after it runs, whatever
  joins them), and the final frame is `ERR sudo` instead of `OK`, after the `OUT`
  frames. Send `AUTH`, then the same `EXEC` again. Whatever came before the sudo
  has then run twice, so a host sends one command per `EXEC` when it may need sudo.
- A command that changes the system and has no `sudo` in front is refused as it
  would be at the prompt: `OK rc=1`, with `'pkg install' changes the system. Run
  it with sudo: ...` in its output. Put `sudo` in front.

### PUT <size> <sha256> <path>

Writes a file. `sha256` is 64 hex characters of the whole file's digest.

```
> PUT 1436 9f0e...c2 /tmp/greet.app
< 0x1E READY chunk=768 window=2
> D <base64 of bytes 0..767>
> D <base64 of bytes 768..1435>
< 0x1E ACK 768
< 0x1E ACK 1436
< 0x1E OK sha=9f0e...c2
```

- The device checks the path, the permission and the free space before `READY`,
  and answers `ERR` instead if any of them fails.
- After each `D` line it writes the bytes and answers `ACK <bytes so far>`.
- `window` (firmware that sends it) is how many `D` lines may be sent before the
  first is acknowledged. With 2, the next line is already waiting while the device
  writes this one, so the round trip stops adding to every chunk (380 KB: 10.2 s
  at one at a time, 7.4 s at two). Without `window`, send one and wait for its
  `ACK`. Nothing overflows either way: USB holds the host off until there is room.
- A `D` line that arrives after the `PUT` has ended (it was sent ahead and the
  transfer then failed) is dropped without an answer.
- When `size` bytes have arrived it compares the digest. On a mismatch it removes
  the file and answers `ERR digest`.
- A path in `/os` or `/etc` needs sudo. An admin with a grace (from `AUTH`) may
  write there; without one the answer is `ERR sudo` before `READY`. An ordinary
  account gets `ERR perm` either way.
- The host may send `CANCEL` instead of a `D` line: the partial file is removed
  and the answer is `ERR cancelled`.
- 10 seconds with no line from the host ends the transfer with `ERR timeout`,
  and the partial file is removed.
- An existing file at `path` is replaced.
- A `size` of 0 makes an empty file: `READY` is followed straight away by `OK`,
  with no `D` lines.
- Measured on a Pico 2 W: about 19 KB/s. `GET` runs at about 74 KB/s.

### GET <path>

Reads a file.

```
> GET /os/registry.cfg
< 0x1E SIZE 412
< 0x1E D <base64 of bytes 0..411>
> A
< 0x1E OK sha=5b1c...7e
```

- After each `D` frame the device waits for the host to send a line starting with
  `A` before sending the next, so the host is never flooded.
- The host may send `CANCEL` instead of `A`, which ends with `ERR cancelled`.
- 10 seconds with no line ends it with `ERR timeout`.
- `sha` is the SHA-256 of the bytes sent; the host compares it with what it
  received.
- The account files, the device key, the Bluetooth link's credentials
  (`/os/btlink.cfg`) and anything in `/os/ssh`, `/os/tailnet` and `/os/page` need
  sudo to read: an admin without a grace gets `ERR sudo` (protocol 2), as `LS` and
  `STAT` of them do.
- An empty file gives `SIZE 0` and then `OK` straight away, with no `D`.

### LS <path>

```
> LS /home
< 0x1E E d 0 guest
< 0x1E E d 0 root
< 0x1E E f 412 notes.txt
< 0x1E OK n=3
```

One `E` frame per entry: `d` or `f`, the size in bytes (0 for a directory), then
the name, which may contain spaces. `.` and `..` are not listed.

### STAT <path>

```
> STAT /os/registry.cfg
< 0x1E OK type=f size=412
```

`ERR nofile` if it does not exist.

### AUTH <password> (protocol 2)

Proves the signed-in account's password, the way typing it at sudo's prompt
would, and starts the grace for this session: for the next 5 minutes (each use
starts it again) `EXEC sudo ...` runs without asking, and the file requests run
with sudo (`PUT` may write into `/os` and `/etc`, `GET` may read the account
file and the keys). The password is standard base64 of its UTF-8 bytes. The
grace ends with link mode: when the session ends (`BYE`, Ctrl+C or the port
closing), the console is back to asking.

```
> AUTH cm9vdHB3
< 0x1E OK grace=300
```

- `grace` is the number of seconds a pass counts for.
- `ERR auth` for a wrong password, after a pause: a second at first, and longer
  with every three wrong in a row (2, 4, 8, 16, then 30 seconds); every third wrong
  one in a row is logged. `ERR auth` too for an account with no password, and
  `ERR perm` for one that is not an admin: neither can use sudo at all.
- The grace ends when link mode does, so `sudo` typed at the prompt afterwards asks
  again. `sudo -k` in an `EXEC` ends it sooner.
- A host asks for the password once (`rpc` takes `$RPC_PASSWORD` if it is set),
  sends `AUTH` when a request first comes back `ERR sudo`, and repeats that
  request. Keeping the password for the rest of the connection lets it send
  `AUTH` again if the grace runs out in the middle of a long job.

### BTPAIR <password> <name> (protocol 4)

Pairs this host for the Bluetooth link ("Over Bluetooth"). Only where `HELLO`
says `ble=1`. The password is the signed-in account's, and the name is what
`bt link list` calls this host; both are standard base64 of their UTF-8 bytes,
and the name is cut to 32 bytes.

```
> BTPAIR cm9vdHB3 Q2hyb21lIG9uIGxhcHRvcA==
< 0x1E OK id=5f0c...e1 secret=9a41...07 name=RPC%20vela on=0
```

- `id` (32 hex digits) and `secret` (64) are the credential. Nothing on the board
  shows the secret again: a host that loses it pairs again.
- `name` is what the board advertises (percent-encoded, as `cwd` is), and `on` is
  whether the Bluetooth link is switched on (`sudo bt link on`).
- `ERR auth` for a wrong password, after the same growing pause as `AUTH`, and for
  an account with no password: a credential for an account anyone can sign in to would let
  anyone in range in. `ERR full` with 8 credentials already. `ERR unsupported` on
  an image without Bluetooth.
- Over SSH as over USB: either is already a trusted link. Never over Bluetooth.

### BRIDGE on | off (protocol 3)

The host says it will, or will no longer, answer the device's fetch requests.

```
> BRIDGE on
< 0x1E OK bridge=on chunk=768
> BRIDGE off
< 0x1E OK bridge=off chunk=768
```

- `BRIDGE` alone reports the state without changing it.
- `chunk` is the most bytes the device takes in one `FDATA` line.
- An image that cannot bridge (`bridge=0` in `HELLO`: Wi-Fi images up to
  v2.0.746-beta, and the ESP32-S3) answers `ERR nobridge`; any image answers
  `ERR netoff` while `network off` is in force.
- A board joined to Wi-Fi keeps using Wi-Fi with the offer standing; the bridge
  carries a request only when there is no Wi-Fi connection.
- The offer outlives `BYE`, so a host can offer it and then hand the port to a
  terminal. It ends with `BRIDGE off`, when the USB host stops asserting DTR (the
  port was closed), when a request the device sent goes unanswered, and at a
  restart. A host that is finishing with the port and will not answer any more
  sends `BRIDGE off` before `BYE`.

### BYE

```
> BYE
< 0x1E OK
< 0x1E BYE
```

The device then returns to the normal prompt.

## The network bridge (protocol 3)

A Pico or Pico 2 has no radio, and an image can be built without Wi-Fi. On those,
`pkg install <name>`, `pkg update`, `pkg upgrade`, `update check`, `update install`,
`wget`, `curl`, `runurl` and a package's `fw_http_*` calls can still reach the web
through the host the board is plugged into. The device asks the host for a URL, the
host fetches it with its own network and its own trusted certificates, and sends the
body back over the console.

The device leaves its `User-Agent` out of the request headers it forwards (below),
so the server sees the host's. When the host followed redirects, the answer carries one more header,
`X-RPC-Final-URL: <url>`, saying where it ended up; a browser on the device reads
relative links against that.

It bridges HTTP, not TCP. The device never sees a socket or a certificate over it
(an image without Wi-Fi has no TCP/IP stack and no TLS at all): it sends a method, a URL, headers
and a body, and receives a status, a few headers and the body. Redirects are
followed on the host.

### Offering it

The device sends nothing until a host has said it can answer, so a terminal program
that knows nothing of this never sees a frame.

- In link mode, `BRIDGE on` (above).
- From a terminal (`rpc term`, the browser tool's terminal), the two bytes
  `0x1E 0x1F`, sent at any time. The device answers with one frame,
  `0x1E BRIDGE on chunk=768`. The bytes are control characters: firmware without
  the bridge, the login prompt, the line editor and the full-screen programs all
  ignore them, so sending them is harmless whatever the console is doing. No
  answer within a second or two means no bridge.

The offer belongs to the USB connection, not to a login or a link session, and ends
as `BRIDGE` says.

### Who can use it

Only a command running on the console's own shell: one typed at the prompt (with the
host's terminal attached), or one run by `EXEC`. A background job, a service, a
remote login and a package's worker task cannot, because only the shell's task reads
the console; they get the same "no network" answer as before, with a line saying
why. `sudo` is unchanged: `sudo pkg install gps` still needs it, and in `EXEC` the
grace from `AUTH`.

### One fetch

Device to host, as frames:

```
0x1E FETCH <id> <method> <url>
0x1E FHDR <id> <base64 of one "Name: value" header>       zero or more
0x1E FBODY <id> <base64 of at most 768 bytes>              zero or more
0x1E FGO <id> chunk=768
```

Host to device, as lines that also start with `0x1E`:

```
0x1E FWAIT <id>                                           at once, then every 2 s until FHEAD
0x1E FHEAD <id> <status> [len=<bytes>]
0x1E FHDR <id> <base64 of one "Name: value" header>       zero or more
0x1E FDATA <id> <base64 of at most chunk bytes>           each one waits for FACK
0x1E FDONE <id> ok
0x1E FDONE <id> err <code> <message to show a person>
```

And from the device while the body arrives:

```
0x1E FACK <id> <bytes so far>
0x1E FSTOP <id>
```

- `id` is a decimal number, new for every fetch. A line with any other id is
  dropped.
- `url` is the rest of the line. Only `http://` and `https://` are ever sent.
- The device forwards the request headers it would have sent itself, less `Host`,
  `User-Agent`, `Accept-Encoding`, `Connection` and `Content-Length`. The host
  decides which to use.
- `FGO` ends the request. The host answers `FWAIT` straight away, and every 2
  seconds until it has a response, so the device can tell a slow server from a host
  that is not there.
- `FHEAD` carries the final status, after the host has followed any redirects.
  `len` is given only when the host knows exactly how many bytes it will send (a
  `Content-Length` with no content encoding); without it the body ends at `FDONE`.
  The `FHDR` lines after it are the response headers the host chose to pass on
  (`Content-Type`, `ETag`, `Last-Modified`), each under 200 bytes.
- After each `FDATA` the host waits for the device's `FACK` before sending the
  next, and sends `FDONE ok` only after the last one is acknowledged. The device
  acknowledges a chunk once it has dealt with it (written it to flash, say), so
  the host is held to the speed of the slowest part and the device holds one
  chunk at a time. `FWAIT` may come between chunks while the server is slow.
- `FDONE ok` ends a fetch that went through, whatever its status. `FDONE err`
  ends one that did not. The codes are `refused` (the host will not fetch that URL:
  not http or https, not on its allowlist), `toobig` (over the host's size cap),
  `net` (the host could not reach the server: DNS, a refused connection, a
  certificate that did not verify), `timeout` (the server went quiet), `cancelled`
  (after `FSTOP`) and `badreq`.
- `FSTOP` is the device giving up: Ctrl+C, a body bigger than it can store, a full
  filesystem. The host stops sending and answers `FDONE <id> err cancelled`. The
  device reads and drops lines until that `FDONE`, for at most 3 seconds, so a
  late `FDATA` is never read as a request or typed at the prompt.
- 10 seconds with no line from the host ends the fetch on the device with "the
  computer did not answer", and withdraws the offer.
- A `0x03` from the host during a fetch is Ctrl+C, as it is anywhere else.

The host decides what to fetch. It fetches only `http` and `https`, checks every
redirect the same way, verifies HTTPS with its own trust store, never reads its own
files on the device's behalf, may refuse anything (an allowlist, a size cap; the
host tools refuse the computer's own loopback and link-local addresses unless they
are named), and logs every request it serves.

```
< 0x1E FETCH 3 GET https://raw.githubusercontent.com/.../repo-v2/index.json
< 0x1E FGO 3 chunk=768
> 0x1E FWAIT 3
> 0x1E FHEAD 3 200 len=8121
> 0x1E FHDR 3 Q29udGVudC1UeXBlOiB0ZXh0L3BsYWlu
> 0x1E FDATA 3 ewogICJuYW1l...
< 0x1E FACK 3 768
  ...
> 0x1E FDATA 3 ...
< 0x1E FACK 3 8121
> 0x1E FDONE 3 ok
```

### In a terminal

A host that runs a terminal on the console looks for `0x1E` in what the device
prints, as a link host does, and keeps the bridge frames (`BRIDGE`, `FETCH`, `FHDR`,
`FBODY`, `FGO`, `FACK`, `FSTOP`) off the screen. Everything else, other frames
included, is shown as it comes. While a fetch is running, the host holds the keys
typed at it and sends only Ctrl+C (`0x03`), which stops the fetch.

On the device, a line that starts with `0x1E` arriving where keys are read (the
prompt, the login prompt, a program reading keys, a link request) is never taken as
keys. It is dropped up to the end of its line. Ctrl+C is never dropped.

## The network port

Firmware from v2.0.694-beta on the Picos has a second USB serial interface, named "RPCortex
Network", after every other interface (the console stays interfaces 0 and 1). It
carries nothing but the bridge's frames, in the same form as above, and no
console, so a computer can lend the board its connection without the console
being involved, and **any task on the board may use it**: a background job, a
service, a package's work. One fetch at a time; another waits its turn.

- The host opens the port (asserting DTR) and sends `0x1E 0x1F`. The board answers
  `0x1E BRIDGE on chunk=768`. Bytes that are not part of a fetch are ignored.
- The offer ends when the host closes the port (DTR drops) or stops answering in
  the middle of a fetch. A host that keeps the port open offers again from time to
  time while it is quiet, never in the middle of a fetch.
- Which way a request goes: Wi-Fi when the board has it and is joined, then this
  port, then the console's bridge (for a command typed there).
- `rpc bridge` is the host end: it serves every board's network port and refuses
  the computer's own network (private, loopback and link-local addresses) unless
  `--lan`, since the requests come from programs rather than a person.
- Tools looking for the console should leave this port alone: on Linux its
  `interface` is "RPCortex Network".

## Older firmware

Firmware without link mode answers `'link' is not a command`. A host can still:

- send a file with `put <name> <len> <sha256>` and the raw bytes, waiting for one
  `0x06` byte after every 256 bytes (see `tools/putfile.py`);
- run a command by typing it with `&& echo "MK" "<token>0" || echo "MK" "<token>1"`
  appended, and searching the output (anywhere, not only at a line start, since
  the output may not end in a newline) for `MK <token>0` or `MK <token>1`. Quoting
  the halves keeps the echo of the typed line from matching. The prompt takes at
  most 255 characters, and the line editor repaints the line as it is typed.

Both are what the tools did before this protocol existed. Neither returns an exit
status or works for files coming the other way.

## Notes for implementers

- Open the port with DTR asserted. The Pico SDK's USB console counts the host as
  connected only then, and drops output otherwise. On an ESP32-S3 board DTR and RTS
  drive the boot and reset pins: opening with both asserted leaves the board
  running, and a tool that opens with them low resets it.
- 115200 is the nominal speed. Over USB the number is ignored, but 1200 is
  special: opening the port at 1200 baud resets the board into BOOTSEL.
- Type nothing at a login prompt that was not meant for it.
- Read what is waiting rather than a fixed count. A reader that asks for 4096
  bytes and waits for its timeout when fewer arrive adds that timeout to every
  chunk's round trip; with pyserial, `read(max(1, port.in_waiting))`.
- Always read to the final `OK` or `ERR`. A host that sends its next request early
  will have it read as the answer to a question (`A`, `D`, `CANCEL`), or as part
  of a running command's input.
