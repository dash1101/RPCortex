# tailnet: a Tailscale-compatible node as a package

`tailnet` joins an RPCortex device to a Tailscale network (a "tailnet"), run by
Tailscale's own coordination server or by a self-hosted Headscale. The device gets
a 100.x address on the tailnet, and the TCP services it already runs, the SSH
server first, answer on that address from every other machine on the tailnet,
whether those machines are on the same LAN, behind NAT, or on the other side of
the world.

It is an installable package, not part of the firmware. The firmware gives it
three small groups of network calls (UDP, an outbound TCP or TLS connection, and a
virtual network interface); everything that is Tailscale lives in the package.

The protocol is Tailscale's, implemented from Tailscale's open-source client
(`tailscale.com/control/tsp`, `control/controlbase`, `control/ts2021`, `derp`,
`disco`, `wgengine/magicsock`, BSD-3-Clause) and checked against Headscale and the
official client. MicroLink (an ESP-IDF client, MIT) was read for the shape of a
small implementation; its X25519 file is the one piece of outside code carried
here (`x25519.cpp`, MIT, with its licence). Nothing here is affiliated with or
endorsed by Tailscale Inc.

## Which boards

| Board | Can it run tailnet | Why |
|---|---|---|
| Pico 2 W | **Yes**: the target | 520 KB of RAM, 232 KB of it free at idle. With the node running on tailscale.com (a TLS relay connection, nine peers) 87 KB stay free, enough for SSH sessions over the tailnet (measured below). |
| Pico W | **No** | A 96 KB heap with about 71 KB free at idle, no flash slot for packages on an RP2040 (the code is copied into RAM), and a DERP relay needs TLS. The package's code plus one TLS handshake is more than the board has. The calls exist in its image, because the package ABI is the same table everywhere, and fail the way they fail with no network. |
| Pico 2, Pico | No | No radio, so no IP stack in the image and no SSH server for a tailnet to reach. See "Boards without Wi-Fi" below for what can be done from the computer they are plugged into. |
| ESP32-S3 | Not yet | The port runs no native packages, only WebAssembly builds, and the WebAssembly API has no UDP or tunnel calls, so tailnet has no build for it. Its network layer is the same lwIP, so the firmware half below carries over; the package needs an Xtensa build once native packages run there. |

## What a minimal node needs

A node talks to three things: the coordination server ("control"), which hands out
addresses and the list of peers; a DERP relay, which carries packets when two
nodes cannot reach each other directly; and the peers themselves, over WireGuard.

### Control (ts2021)

1. **The server's key.** `GET <server>/key?v=<capver>` returns its Noise public key
   (`mkey:<hex>`). Read once with `fw_http_request` (HTTPS verified against the
   board's roots for tailscale.com) and kept.
2. **The connection.** `POST /ts2021` over plain HTTP/1.1 with
   `Upgrade: tailscale-control-protocol`, `Connection: upgrade` and the first Noise
   message base64-encoded in `X-Tailscale-Handshake`. The server answers `101` and
   then the second Noise message. Plain HTTP on port 80 is enough: the Noise layer
   authenticates the server and encrypts everything. A server reached only by
   HTTPS (Headscale on `https://host:port`) gets the same thing inside TLS.
3. **Noise.** `Noise_IK_25519_ChaChaPoly_BLAKE2s`, prologue `"Tailscale Control
   Protocol v<capver>"`, the client's static key being its machine key. After the
   handshake, records are `04 <len16 BE> <ciphertext>`, at most 4096 bytes, with a
   big-endian 64-bit counter in the nonce (`controlbase/conn.go`).
4. **The early payload.** The server may start with `ff ff ff 'T' 'S'` and a 4-byte
   big-endian length of JSON (`ts2021/conn.go`). It is read and set aside.
5. **HTTP/2 (h2c) inside Noise.** Tailscale's client uses Go's HTTP/2 transport
   over the Noise stream, so the package carries a small HTTP/2 client: the
   preface, SETTINGS and its acknowledgement, HEADERS sent as literals without
   Huffman coding, DATA, WINDOW_UPDATE (the map stream is long and would stall at
   64 KB without it), PING answered, GOAWAY and RST_STREAM honoured. Response
   headers are decoded with HPACK, including Huffman, because Go's server uses it;
   only `:status` is kept.
6. **Register.** `POST /machine/register` with the node key, the auth key and a
   small Hostinfo. The answer says whether the machine is authorized, or gives a
   URL for an interactive login.
7. **The map.** `POST /machine/map` with `Stream: true` and `Compress: ""` (no
   zstd). The answer is an endless stream of messages, each a 4-byte
   little-endian length and a JSON MapResponse. The first is the whole network
   map, then deltas and keep-alives. The JSON is parsed **as a stream**, keeping
   only what a node uses (below), because the first message is tens of kilobytes
   (Headscale's alone lists 30 DNS routes) and the package has nowhere to hold it.
8. **Endpoint updates.** When the device learns its public address (STUN), it sends
   a short `Stream: false, OmitPeers: true` map request with `Endpoints` and the
   home DERP region in `Hostinfo.NetInfo.PreferredDERP`, which is how other nodes
   find it.

The capability version sent is **131** (what Tailscale 1.92 sends). It is above
Headscale's floor (113, Tailscale 1.80) and below 152, from where the server may
expect a hybrid post-quantum WireGuard handshake this package does not do.

**What is kept from the map:** this node's addresses and name; for each peer its
node key, disco key, addresses, allowed IPs, endpoints, home DERP region and name;
the DERP regions' first node (host name, IPv4, DERP and STUN ports); and the packet
filter.

### DERP

TLS to the region's host on 443 (verified against the board's roots: Tailscale's
relays chain to ISRG Root X1, which is one of them), `GET /derp` with
`Upgrade: DERP`, then frames of `<type> <len32 BE> <payload>`. The server sends its
key; the client sends its node key and a NaCl box (X25519, XSalsa20-Poly1305)
holding `{"version":2}` sealed to the server's key; then packets go out as
`SendPacket(dst key, bytes)` and come in as `RecvPacket(src key, bytes)`. The
client answers `Ping` with `Pong` and tells the server it is home with
`NotePreferred`. A test setup without certificates (Headscale on plain HTTP)
uses `http` instead, as Tailscale's own client does with
`TS_DEBUG_USE_DERP_HTTP`.

The device keeps one DERP connection, to its home region (the one with the lowest
STUN round trip). A peer homed elsewhere is reached through a second, short-lived
connection to that peer's region, closed after a minute without traffic.

### DISCO and direct paths

Each node has a disco key, made fresh at every start. `Ping`, `Pong` and
`CallMeMaybe` messages, `"TS💬"` + sender key + nonce + NaCl box, travel over UDP
to the peer's endpoints and over DERP. A pong over UDP proves a direct path, and
WireGuard packets then go straight to that address instead of through the relay.
DERP always works; the direct path is an optimisation that is tried, kept fresh by
a ping every few seconds while traffic flows, and dropped when pongs stop.

STUN (RFC 5389 binding request to the DERP region's STUN port) tells the device
its public address, which it reports as an endpoint so peers can try it.

### WireGuard

`Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s` with a zero pre-shared key, as in the
WireGuard paper: handshake initiation (148 bytes), response (92), transport data
(little-endian counter, 2048-packet replay window), keep-alive, rekey after 120
seconds or when a peer's handshake is newer. The TAI64N timestamp in an initiation
must rise across restarts or peers drop it as a replay; a board's clock is often
unset, so the last one sent is kept in the registry and the next is always later.

Cookie replies (a peer under load asking for proof of address) are not answered;
the handshake is simply retried. Tailscale's peers send them only under a
handshake flood.

### The packet filter

Tailscale's access rules are enforced by the receiver. The map's `PacketFilter`
(source prefixes, destination ports, protocols) is applied to every packet that
arrives through the tunnel before it reaches the device's IP stack; anything not
allowed is dropped. Replies to connections the device opened are let through.

## The split between firmware and package

The package holds every protocol and every key. The firmware holds sockets, the
TLS stack it already has, and the place where packets meet lwIP.

### New package calls (ABI 1.33)

They are a firmware feature, `tunnel` (tools/features.py, shell/netpkg.cpp), in the
Pico 2 W's standard image and left out of the Pico W's, whose slot has a few KB to
spare and whose heap cannot run the package anyway; `./build.sh pico_w --with tunnel`
builds them in. Without the feature the calls are still in the table and fail as they
do with no network, and `tailnet up` says which feature is missing.

| Call | Why it cannot be done otherwise |
|---|---|
| `fw_udp_open`, `fw_udp_send`, `fw_udp_recv`, `fw_udp_close` | WireGuard, DISCO and STUN are UDP, and the ABI had none. Handles and generations as `fw_tcp_*` (a stale handle misses). |
| `fw_tcp_connect(host, port, flags, timeout)` | The DERP relay and the control server are outbound connections that stay open for hours; `fw_tcp_*` could only listen, and the HTTP client is one connection for the whole device (holding it would stop `pkg` and `update`). The handle works with the existing `fw_tcp_recv`, `fw_tcp_send` and `fw_tcp_close`. `FW_TCP_TLS` makes it a TLS connection verified against the board's roots, with the host name as SNI. |
| `fw_tun_open`, `fw_tun_read`, `fw_tun_write`, `fw_tun_close` | Decrypted packets must reach the device's own IP stack, or the SSH server never sees them. This adds an lwIP network interface with the tailnet address, a /10 mask (so replies to 100.64.0.0/10 go back out through it) and a 1280-byte MTU. Packets lwIP sends to it wait in a small queue until the package reads them; the package writes received packets in. lwIP never calls package code, which would be calling into the sandbox from the network stack. |

Nothing cryptographic was added. mbedTLS in the firmware has neither ChaCha20,
Poly1305, BLAKE2s nor Salsa20, and its X25519 is the general elliptic-curve code
with its tables. In the package they are about 6.5 KB of Cortex-M0+ code
(`tn_crypto.cpp` 5.4 KB, `x25519.cpp` 1.1 KB, measured with the package compiler
flags), cost the firmware nothing, and run on any firmware with the network calls.
X25519 runs a handful of times a minute at most; ChaCha20-Poly1305 runs per packet
and is measured on the board below.

### Inside the package

| File | What |
|---|---|
| `tn_crypto.*`, `x25519.cpp` | ChaCha20-Poly1305, BLAKE2s, HMAC and HKDF over it, X25519, the NaCl box |
| `tn_json.*` | a streaming JSON reader that keeps a path and hands values to a callback |
| `tn_h2.*` | the HTTP/2 client and HPACK decoder |
| `tn_control.*` | key fetch, ts2021 upgrade and Noise, register, the map stream |
| `tn_netmap.*` | the map: self, peers, DERP regions, filter; applies deltas |
| `tn_derp.*` | the DERP client |
| `tn_engine.*` | the data plane: WireGuard handshakes, sessions and timers, DISCO and path selection, STUN, the relays, the inbound packet filter |
| `tn_node.*` | the node: its persistent keys and settings, and the loop that runs control, the relays and the data plane on one task |
| `tn_mul.h` | 32 x 32 to 64-bit multiplication without the C library's helper |
| `tailnet.cpp` | the commands |

One daemon task runs the loop: read the control stream, the DERP connection, the
UDP socket and the tunnel, each with a short timeout, and run the timers. Shared
state is in the package's static data, which the commands also see, because a
package stays loaded while a task it started is running.

## Memory and flash

Measured on a Pico 2 W at its console, on tailscale.com (a TLS relay connection,
nine peers in the map): restart (224 KB free, the largest block 192 KB),
`tailnet up`, 20 seconds, `meminfo`. Version 0.1 is the first release, measured
on firmware v2.0.884; 0.2 came out of measuring it, on the firmware after it:

| | 0.1 | 0.2 |
|---|---|---|
| Free with the node running | 79 KB | 109 KB |
| Largest free block | 34 KB | 76 KB |
| What the node holds | 145 KB | 115 KB |

On v2.0.884 firmware 0.2 holds more, about 131 KB by estimate (not measured):
that firmware gives it the 12 KB sandbox heap regardless, and a tunnel queue of
10 KB instead of 6, though it has no UDP queue of its own (datagrams wait in
lwIP's buffers).

Where the 115 KB goes in 0.2:

| | KB |
|---|---|
| Package code, in RAM (another package held the board's one flash slot) | 48.6 |
| Package static data: the map (32 peers, 40 relay regions, the filter), 8 WireGuard sessions, path state for 8 active peers, the control connection's 4 KB receive record | 38.2 |
| The node's task: its sandbox stack (3 KB of its own and the 8 KB every package call may use; 2.4 KB used at the deepest through ten minutes with six rekeys, `mpu`) and the task's own 2 KB | 13.3 |
| The tunnel's queue in the firmware (packets at their own length) | 6 |
| The UDP socket's queue in the firmware | 4 |
| The rest: TLS state on the heap (its record buffers are lwIP's, reserved at build time), lwIP's connections | about 4 |

What 0.1 spent that 0.2 does not: a 12 KB sandbox heap the node never used
(`RPC_APP_F_NO_HEAP`), 5 KB of stack it never reached, 17 KB of static data (path
state for every peer in the map instead of the ones being talked to, a 4 KB send
record for requests under 1 KB, the register answer and three request bodies kept
whole, a 1.7 KB relay copy buffer), and 4 KB of tunnel queue spent on ACKs in
MTU-sized slots.

**Running from flash.** The board's one package slot is 256 KB and goes to the
first package that asks for it. Phylax D1 (v2.1) uses about 220 KB of it by its build
(190 KB of code, 7 KB of data initialisers and its relocation recipes), which leaves
under 40 KB; tailnet's read-only half is about 52 KB with its header and recipes.
Two packages in one slot would not fit today, and a bigger package region would
move the start of the filesystem, which erases it. On a board where no other
package holds the slot, tailnet takes it and the 48 KB of code is not in RAM.

The cryptography, measured on the board with `tailnet bench` (Cortex-M0+ code
under the sandbox, as every package runs): X25519 115 ms, ChaCha20-Poly1305 970
KB/s on 1400-byte packets, BLAKE2s 1170 KB/s. The same source compiled for the
Cortex-M33 (a scratch firmware build on a Pico 2): X25519 31 ms at -Os and 23 ms at
-O2, ChaCha20-Poly1305 2.7 and 3.2 MB/s, BLAKE2s 1.4 and 1.6 MB/s; `tn_mul.h` lowers
to UMULL there, so a package built for v8-M gets this with no change to the source.

A handshake message needs two to four X25519s, half a second at worst on the M0+.
The node does not stop for it: the static-static one is kept per peer, the
ephemeral key is made while the tunnel is quiet, and X25519 calls a hook sixteen
times per operation through which the node moves the data packets waiting on the
UDP socket and the tunnel (`tn_x25519_yield`). A handshake or disco message that
arrives meanwhile is handled as soon as that X25519 returns.

Measured over the LAN to the official client, 300 pings a second apart with the
node already talking to it, as 0.1 was measured:

| | 0.1 | 0.2 |
|---|---|---|
| Lost | 0 | 0 |
| Median | 4.6 ms | 3.7 ms |
| 99th percentile | 9.4 ms | 11.5 ms |
| Worst | 567 ms (a rekey, every two minutes) | 14.1 ms (three rekeys in the run) |

The first contact is still slow: with no keys yet there is nothing to move
while the handshake's X25519s run, and the first ping after a restart took 812
ms. On a Cortex-M33 build those X25519s would take a quarter of the time.

SSH through the tunnel, 1 MB from the board after the login: 150 KB/s, against 216
KB/s for the same SSH over the LAN; the board's own SSH cipher is most of the
time, ChaCha20-Poly1305 on the M0+ the rest.

Firmware flash for the new calls (`shell/netpkg.cpp`): about 4.5 KB of code and
500 bytes of static RAM on the Pico 2 W (24 KB left in its 1020 KB slot). The Pico W
leaves the `tunnel` feature out of its standard image (7 KB left); `--with tunnel` builds
and leaves 2 KB.
The Pico and Pico 2 carry only the stand-ins.

## State and secrets

- `/os/tailnet/state` holds the machine key and the node key (hex), the control
  URL and its key, and the last WireGuard timestamp. `/os/tailnet` is a protected
  directory, as `/os/ssh` is: only sudo reads or changes it, and `ls` does not
  list it for anyone else.
- The disco key is made at every start and never stored.
- **The auth key is never stored.** It is used once, by `sudo tailnet up --authkey`,
  to register the node key; from then on the node key is the credential. Nothing
  writes a key to the log ring or the console.

## Commands

```
sudo tailnet up --authkey <key> [--login-server <url>] [--hostname <name>]
tailnet status [-v]     this node, the control connection, DERP, each peer and its path;
                        -v: memory as it came up, handshakes, drops by reason, slow turns
tailnet ip              this node's tailnet address
tailnet ping <ip|name>  an ICMP echo through the tunnel, and the path it took
tailnet bench           how fast this board does the cryptography
sudo tailnet down       disconnect (keeps the node key; `up` again reconnects without a key)
sudo tailnet logout     forget the node (the next `up` needs an auth key)
```

`--authkey-file <file>` reads the key from a file instead (one put in `/tmp`, which
is emptied at every boot), so it never sits in the shell's history.

To start at every boot: `sudo startup add tailnet up`. A registered node starts
without waiting for Wi-Fi and connects once it has joined; the startup line runs
with sudo, which reading `/os/tailnet` needs. `tailnet run` (`up` that stays until
the node stops) is the form for `service add`, at the cost of the command's own
sandbox (about 23 KB) held for as long as it runs.

## Boards without Wi-Fi

A Pico or Pico 2 has no IP stack, so it cannot be a tailnet node by itself, and
carrying UDP over the USB link would deliver packets to nothing: there is no lwIP and
no SSH server in those images to receive them. A board without a radio is reached
through the computer it is plugged into, and that already works over a tailnet with
no new code:

1. The computer joins the tailnet with Tailscale's own client.
2. RPC Studio's `rpc gateway` (its README, "SSH to a wired board") turns one SSH key on
   that computer into a terminal on the board: an `authorized_keys` line with
   `command="rpc gateway <serial>",restrict,pty`.
3. From anywhere on the tailnet, `ssh -t <user>@<the computer's tailnet name>` lands at
   the board's own login prompt, and `rpc --host` style tools reach it the same way.

The computer's ordinary SSH server does this, not Tailscale SSH (which does not read
`authorized_keys`). What a board-level node through the bridge would add (its own
100.x address) is not worth a protocol: the board would still depend on the computer
being on, and the computer is already on the tailnet.

## What it does not do

Exit nodes, subnet routes, Taildrop, Tailscale SSH (the device's own SSH
server is reached instead, with its own accounts), IPv6, peer relays, the hybrid
post-quantum handshake, and Tailnet Lock (a tailnet with it on needs each new node
signed; this one cannot sign). A tailnet whose ACLs deny everything to the device
still lets it join; it is simply not reachable.

## Testing

- `tailnet_crypto_test`: the cryptography against RFC 8439, 7748 and 7693 and rows
  from independent implementations (`gen_tailnet_vectors.py`), with the device's
  multiply.
- `tailnet_proto_test`: the JSON reader, HPACK (RFC 7541's examples) and HTTP/2
  framing fed in pieces, the map and every kind of delta, the filter.
- `tailnet_wg_test`: two engines talking; what WireGuard and the filter must refuse
  (replays, a bad MAC, a spoofed source, a port the rules do not open), rekeying.
- `os/host/tailnet_interop_test.sh`: the package's core built for the PC, against a
  local Headscale and the official `tailscaled` in userspace mode (its own state
  directory, socket and port). It registers, reads the map, and passes traffic
  both through the DERP relay and directly. It needs both programs and says
  SKIPPED without them (`TAILNET_HEADSCALE`, `TAILNET_TAILSCALED`, `TAILNET_TAILSCALE`).
- On a Pico 2 W, by hand (no board in CI): Headscale on the LAN, then tailscale.com;
  `tailscale ping`, ICMP and `ssh` to the device's 100.x address from the official
  client, directly and with the client held to the relay
  (`TS_DEBUG_ALWAYS_USE_DERP`); `wifi off` and on, a reboot with the node started
  by a startup line.

DEVICE-UNCONFIRMED: the package running from the flash slot (the test board's slot
held Phylax D1), an interactive login (no auth key, a login URL and a follow-up),
the `tunnel` feature on a Pico W or an ESP32-S3 (both build), a relay in a second
region (every peer seen shared the board's home region or went direct).

## MagicDNS

Since tailnet 0.3, on firmware with API 1.38 (`fw_dns_local_set`). Tailscale's client answers for the names of every machine on the tailnet when the
control server says the tailnet has MagicDNS (`DNSConfig.Proxied` in the map). This
package does the same, without running a DNS server: on every map change it builds the
list of machines, each by its short name (`laptop`) and its full one
(`laptop.tailnet.example`, the base domain taken from this node's own name, which the
control server sends in full), this node included, and hands it to the firmware with
`fw_dns_local_set`. The firmware's resolver (`net_resolve`) checks that list before it
asks a DNS server, so the device's `ping`, `ssh`, `nslookup` and every package's lookups
find tailnet machines by name with no change of their own.

What it does not do: search domains (a bare `laptop` is a registered name, not a
completion of one), IPv6 names, split DNS to the tailnet's own resolvers, or names a
tailnet admin adds as extra records. A name is an exact match; the list holds 40 names
(about 20 machines); a longer tailnet's later machines are reachable by address.
`tailnet status -v` shows whether the tailnet has MagicDNS on and how many names the
board answers for. On a Pico 2 W on tailscale.com, `ping <machine>` and `nslookup
<machine>.<tailnet>.ts.net` resolved to tailnet addresses; `ssh` by name and package
lookups have not been tried on a board (DEVICE-UNCONFIRMED). The parsing and the name
table are covered on the host (`tailnet_proto_test`, `localdns_test`).

The names belong to the package that set them and go when it unloads, so they hold
while the node's task runs. Firmware before the fix to package task names (the same
release as tailnet 0.3) refused the call from the node's background task, so names
did not resolve there.
