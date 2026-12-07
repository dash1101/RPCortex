#!/usr/bin/env bash
# The tailnet package against a real Headscale and a real tailscaled, on this
# machine (tailnet_interop.cpp says what it checks).
#
# Everything runs in a scratch directory on 127.0.0.1 with ports of its own:
# Headscale on plain HTTP with its embedded relay, and tailscaled in userspace
# mode with its own state directory, socket and UDP port, so a tailscaled the
# machine already runs is not touched. TS_DEBUG_USE_DERP_HTTP makes tailscaled
# use the relay over plain HTTP, as the package does for an http:// server;
# TS_DISABLE_PORTMAPPER keeps it from asking the router for a port mapping.
#
# Needs: headscale, tailscaled and tailscale, found on PATH or named by
# TAILNET_HEADSCALE, TAILNET_TAILSCALED and TAILNET_TAILSCALE. Without them it
# exits 77, which run_all.sh reports as skipped, never as passed.
set -u
cd "$(dirname "$0")"

HS="${TAILNET_HEADSCALE:-$(command -v headscale || true)}"
TSD="${TAILNET_TAILSCALED:-$(command -v tailscaled || true)}"
[ -z "$TSD" ] && [ -x /usr/sbin/tailscaled ] && TSD=/usr/sbin/tailscaled
TS="${TAILNET_TAILSCALE:-$(command -v tailscale || true)}"
if [ -z "$HS" ] || [ -z "$TSD" ] || [ -z "$TS" ] || [ ! -x "$HS" ] || [ ! -x "$TSD" ] || [ ! -x "$TS" ]; then
    echo "SKIPPED: needs headscale, tailscaled and tailscale (TAILNET_HEADSCALE, TAILNET_TAILSCALED, TAILNET_TAILSCALE)"
    exit 77
fi

W=$(mktemp -d)
HS_PID=""; TSD_PID=""
cleanup() {
    [ -n "$TSD_PID" ] && kill "$TSD_PID" 2>/dev/null
    [ -n "$HS_PID" ] && kill "$HS_PID" 2>/dev/null
    wait 2>/dev/null
    rm -rf "$W"
}
trap cleanup EXIT

# Ports of its own: a base from the process id, each one checked free.
free_port() {
    local p=$1
    while ss -Htuln 2>/dev/null | grep -q ":$p\b"; do p=$((p + 1)); done
    echo "$p"
}
BASE=$((20000 + ($$ % 20000)))
HTTP=$(free_port "$BASE")
STUN=$(free_port $((HTTP + 1)))
METRICS=$(free_port $((STUN + 1)))
GRPC=$(free_port $((METRICS + 1)))

mkdir -p "$W/hs" "$W/ts" "$W/root"
cat > "$W/hs/config.yaml" <<EOF
server_url: http://127.0.0.1:$HTTP
listen_addr: 127.0.0.1:$HTTP
metrics_listen_addr: 127.0.0.1:$METRICS
grpc_listen_addr: 127.0.0.1:$GRPC
grpc_allow_insecure: false
noise:
  private_key_path: $W/hs/noise.key
prefixes:
  v4: 100.64.0.0/10
  v6: fd7a:115c:a1e0::/48
  allocation: sequential
derp:
  server:
    enabled: true
    region_id: 999
    region_code: "test"
    region_name: "test relay"
    verify_clients: true
    stun_listen_addr: "127.0.0.1:$STUN"
    private_key_path: $W/hs/derp.key
    automatically_add_embedded_derp_region: true
    ipv4: 127.0.0.1
  urls: []
  paths: []
  auto_update_enabled: false
disable_check_updates: true
database:
  type: sqlite
  sqlite:
    path: $W/hs/db.sqlite
log:
  level: warn
policy:
  mode: file
  path: ""
dns:
  magic_dns: true
  base_domain: tailnet.test
  override_local_dns: false
  nameservers:
    global: []
unix_socket: $W/hs/hs.sock
unix_socket_permission: "0770"
EOF

"$HS" -c "$W/hs/config.yaml" serve > "$W/hs/log" 2>&1 &
HS_PID=$!
for _ in $(seq 50); do
    curl -s -m 1 "http://127.0.0.1:$HTTP/key?v=131" | grep -q publicKey && break
    sleep 0.2
done
hsc() { "$HS" -c "$W/hs/config.yaml" "$@"; }
hsc users create tester > /dev/null 2>&1 || { echo "headscale did not start:"; tail -5 "$W/hs/log"; exit 1; }
hsc preauthkeys create --user 1 --reusable --expiration 1h 2>/dev/null | tail -1 > "$W/peer.key"
hsc preauthkeys create --user 1 --reusable --expiration 1h 2>/dev/null | tail -1 > "$W/device.key"

TS_DEBUG_USE_DERP_HTTP=1 TS_DISABLE_PORTMAPPER=1 "$TSD" --tun=userspace-networking --statedir="$W/ts" \
    --socket="$W/ts/sock" --port=0 --no-logs-no-support > "$W/ts/log" 2>&1 &
TSD_PID=$!
for _ in $(seq 50); do [ -S "$W/ts/sock" ] && break; sleep 0.2; done
"$TS" --socket="$W/ts/sock" up --login-server="http://127.0.0.1:$HTTP" --authkey="$(cat "$W/peer.key")" \
    --hostname=peer1 --accept-dns=false > "$W/ts/up.log" 2>&1 || { echo "the peer did not come up:"; tail -5 "$W/ts/up.log"; exit 1; }
PEER_IP=$("$TS" --socket="$W/ts/sock" ip -4 2>/dev/null)
[ -n "$PEER_IP" ] || { echo "the peer has no address"; exit 1; }

CXX="${CXX:-g++} -std=c++17 -Wall -Wextra -Wno-unused-parameter -g -fsanitize=address,undefined"
T=../apps/tailnet
# shellcheck disable=SC2086
$CXX -I.. -I../include tailnet_interop.cpp tailnet_hostfw.cpp $T/tn_node.cpp $T/tn_engine.cpp $T/tn_derp.cpp \
    $T/tn_control.cpp $T/tn_h2.cpp $T/tn_json.cpp $T/tn_netmap.cpp $T/tn_crypto.cpp $T/x25519.cpp -lpthread \
    -o "$W/interop" || exit 1

TAILNET_HOST_ROOT="$W/root" TAILNET_LOCAL_IP=127.0.0.1 TAILNET_URL="http://127.0.0.1:$HTTP" \
TAILNET_AUTHKEY="$W/device.key" TAILNET_CLI="$TS --socket=$W/ts/sock" TAILNET_PEER_IP="$PEER_IP" \
    timeout 240 "$W/interop"
