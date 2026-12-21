#!/usr/bin/env python3
"""Check every attached board before a pre-release goes out, and keep the readings.

    tools/pretest.py                      every RPCortex board on USB
    tools/pretest.py --port /dev/ttyACM0  one board
    tools/pretest.py --user dash          log in as this account where a board asks
                                          (the password from $RPC_PASSWORD)
    tools/pretest.py --out reports/       also write <version>-<board>.md there
    tools/pretest.py --flash              first put this build's image on each board:
                                          out/rpcortex-v2-<board>.uf2, picked by what
                                          the board says it is (./build.sh first); an
                                          ESP32-S3 gets out/rpcortex-v2-esp32s3.factory.bin
                                          through esptool (rpc flash)
    tools/pretest.py --wifi-off           on a Pico W, turn the radio off for the checks,
                                          so HTTPS goes through the bridge (selftest and
                                          a TLS session do not fit its heap together),
                                          and bring it back afterwards
    tools/pretest.py --json r.json        also write the results as JSON

tools/boards.py pretest --all runs this on every attached board with the right
account, password and options for each (TESTING.md).

An ESP32-S3 is not found by itself: name its console with --port (the
/dev/serial/by-id name, which stays the same when its USB resets).

For each board it:

  * reads what it is (sysinfo, the partition it runs from);
  * installs the selftest package from this build (os/build_<board>/apps/
    selftest.app), or from the repository when there is no build, and runs it:
    memory, the filesystem, sha256, timers, tasks, the shell, the registry,
    random numbers, and the network (DNS, HTTPS, and a certificate that has to
    be refused). selftest is a native package, which an ESP32-S3 cannot load,
    so there the same ground is covered with shell commands over the link
    (esp_commands), plus a WebAssembly app installed and run and `update check`;
  * sends 128 KB to the board and fetches it back over the link, checksummed
    both ways, and reports the speed.

Every check prints PASS, FAIL or SKIP; the exit status is 1 when anything
failed. The readings (speeds, timings, free memory) are there to be compared
with the last pre-release's: a check can pass and still be twice as slow.

What it does not do: anything needing parts wired to the board, the 72-hour
soak (tools/soak.py), the Phylax D1 screen (tools/devsmoke.py), or updating
firmware. It changes nothing on a board but the selftest package, installed or
updated, and a file in /tmp that it removes; on an ESP32-S3, the hello app
(installed or reinstalled) and a Pretest.Token setting, left reading "done".
"""
import argparse
import datetime
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
STUDIO = os.environ.get("RPC_STUDIO_DIR") or os.path.join(ROOT, "..", "rpcortex-studio")
RPC = [sys.executable, os.path.join(STUDIO, "rpc.py")]


def rpc(port, user, *args, timeout=600):
    cmd = RPC + ["-p", port] + (["-u", user] if user else []) + list(args)
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    return r.returncode, r.stdout.decode("utf-8", "replace")


def boards(explicit):
    if explicit:
        return [explicit]
    sys.path.insert(0, STUDIO)
    from rpctool import transport          # noqa: E402
    found = [p for p in transport.list_candidates() if p.rpcortex]
    # The console only: a board's second port carries the network bridge.
    out = []
    for p in found:
        iface = (p.interface or "").lower()
        if "network" in iface:
            continue
        out.append(p.device)
    return out


def stable(port):
    """The board's /dev/serial/by-id name for a /dev/ttyACMn: the number can change
    when it restarts, the serial number cannot."""
    import glob
    real = os.path.realpath(port)
    for p in glob.glob("/dev/serial/by-id/*"):
        if os.path.realpath(p) == real:
            return p
    return port


def same_board(port, names=None):
    """`port`'s by-id name as it is now. The name carries the USB maker as well as
    the serial number (usb-Nova_Labs_RPCortex_<serial>-if00), and the maker changed
    to Phylax: a board flashed from before that to after it comes back under a
    new name with the same serial. Found by the serial; `port` itself when it is
    not a by-id name or nothing with its serial is there."""
    import glob
    m = re.search(r"_([^_/]+)-(if\d+)$", port)
    if not m:
        return port
    names = names if names is not None else glob.glob("/dev/serial/by-id/*")
    for p in names:
        if os.path.basename(p).endswith("_%s-%s" % (m.group(1), m.group(2))):
            return p
    return port


# The boards flashed with esptool, and the image `rpc flash` gives them: the whole
# image for offset 0 (tools/release.py, ESP_BOARDS).
ESP_BOARDS = ("esp32s3",)


def image_for(board):
    ext = ".factory.bin" if board in ESP_BOARDS else ".uf2"
    return os.path.join(ROOT, "out", "rpcortex-v2-{}{}".format(board, ext))


def flash(port, user):
    """Put this build's image for the board on it and wait for it to come back. The
    board's port, by its stable name; None when it could not be done."""
    port = stable(port)
    rc, info = rpc(port, user, "exec", "sysinfo", timeout=120)
    plat = re.search(r"Platform\s*:\s*(\S+)", info)
    if not plat:
        print("{}: did not say what board it is; not flashed".format(port))
        return None
    img = image_for(plat.group(1))
    if not os.path.exists(img):
        print("{}: no {} (./build.sh {} first); not flashed".format(port, os.path.basename(img), plat.group(1)))
        return None
    # An ESP32 is backed up first by rpc flash if this computer has no copy of it
    # (rpctool/esp.py), which takes a few minutes more.
    rc, out = rpc(port, user, "flash", img, timeout=900 if plat.group(1) in ESP_BOARDS else 300)
    print("{}: {} -> {}".format(port, os.path.basename(img), "flashed" if rc == 0 else "FAILED: " + out.strip()[-160:]))
    if rc != 0:
        return None
    # Up again when it answers a command (the first boot after a flash takes a while).
    for _ in range(30):
        time.sleep(2)
        # 90 s, not 30: a first boot after a flash can take a while, and killing
        # rpc between the username and the password left the console waiting for a
        # password nobody would type.
        port = same_board(port)
        if os.path.exists(port) and rpc(port, user, "exec", "echo up", timeout=90)[0] == 0:
            return port
    print("{}: did not come back after the flash".format(port))
    return None


def one_board(port, user, out_dir, wifi_off=False, results=None, flashed=False):
    lines, failed = [], 0
    checks = []

    def say(name, ok, text):
        nonlocal failed
        word = "PASS" if ok is True else "FAIL" if ok is False else "SKIP"
        if ok is False:
            failed += 1
        line = "  {:<10} {}  {}".format(name, word, text)
        lines.append(line)
        checks.append({"name": name, "result": word, "text": text})
        print(line)

    rc, info = rpc(port, user, "exec", "sysinfo ; update rollback")
    ver = re.search(r"OS Version\s*:\s*(\S+)", info)
    plat = re.search(r"Platform\s*:\s*(\S+)", info)
    part = re.search(r"Running\s+.*?(partition [AB])", info)
    if not ver or not plat:
        print("{}: no answer ({})".format(port, info.strip().splitlines()[-1:] or "nothing"))
        return 1, []
    version, board = ver.group(1), plat.group(1)
    head = "{} on {} ({}{})".format(version, board, port, ", " + part.group(1) if part else "")
    print(head)
    lines.append(head)
    if results is not None:
        results.update(version=version, board=board, port=port, checks=checks)

    # A Pico W's radio off, so the HTTPS checks go through the bridge. Only ever
    # on a board that SAYS it is a Pico W: on another W board this would take it
    # off its network, and whoever was reaching it over Wi-Fi with it.
    #
    # `wifi off` is sent whatever the status says: a board that has just been
    # flashed answers before it has joined its saved network, reads "off", and
    # turns the radio on half way through the checks. It is harmless when the radio
    # is already off. It goes back on afterwards when it was on, or when this run
    # flashed the board (a fresh boot would have joined).
    radio_back = False
    off = wifi_off and board == "pico_w"
    if off:
        rc, st = rpc(port, user, "exec", "wifi status", timeout=60)
        radio_back = flashed or bool(re.search(r"Radio\s*:\s*on", st))
        rc, out = rpc(port, user, "exec", "wifi off", timeout=60)
        print("  (radio off for the checks: {})".format("done" if rc == 0 else out.strip()[-80:]))
    elif wifi_off:
        print("  (--wifi-off is for a Pico W; this is a {}, left as it is)".format(board))
    try:
        _checks(port, user, board, say)
    finally:
        if radio_back:
            rc, out = rpc(port, user, "exec", "wifi autoconnect", timeout=120)
            print("  (radio back on: {})".format("rejoined" if rc == 0 else out.strip()[-80:]))
    # And the check checks itself: with the radio off, HTTPS must have gone through
    # the bridge. selftest says which way it went.
    if off:
        for c in checks:
            if c["name"] == "https" and c["result"] == "PASS" and "via Wi-Fi" in c["text"]:
                c["result"] = "FAIL"
                c["text"] += " (the radio should have been off: --wifi-off did not hold)"
                print("  https      FAIL  went over Wi-Fi although --wifi-off turned the radio off")
    failed = sum(1 for c in checks if c["result"] == "FAIL")

    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
        name = os.path.join(out_dir, "{}-{}.md".format(version, board))
        with open(name, "w") as f:
            f.write("# pretest {}\n\n{}\n\n```\n{}\n```\n".format(
                datetime.datetime.now().strftime("%Y-%m-%d %H:%M"), head, "\n".join(lines[1:])))
        print("  written to " + name)
    return failed, lines


def _checks(port, user, board, say):
    """selftest (on an ESP32-S3, esp_checks) and the link, each reported through say()."""
    if board in ESP_BOARDS:
        esp_checks(port, user, say)
    else:
        native_selftest(port, user, board, say)
    link_check(port, user, say)


def native_selftest(port, user, board, say):
    # selftest: this build's, else the repository's.
    app = os.path.join(ROOT, "os", "build_" + board, "apps", "selftest.app")
    if os.path.exists(app):
        rpc(port, user, "put", app, "/tmp/selftest.app")
        rc, out = rpc(port, user, "--sudo", "exec", "sudo pkg install /tmp/selftest.app ; rm /tmp/selftest.app")
        source = "this build"
    else:
        rc, out = rpc(port, user, "--sudo", "exec", "sudo pkg install selftest")
        source = "the repository"
    if "Installed selftest" not in out and "selftest" not in out:
        say("install", False, "selftest would not install from {}: {}".format(source, out.strip()[-120:]))
    rc, out = rpc(port, user, "exec", "selftest", timeout=300)
    seen = 0
    for m in re.finditer(r"^selftest\s+(\S+)\s+(PASS|FAIL|SKIP)\s+(.*)$", out, re.M):
        seen += 1
        say(m.group(1), {"PASS": True, "FAIL": False, "SKIP": None}[m.group(2)], m.group(3).strip())
    if not seen:
        say("selftest", False, "printed nothing a check could be read from: " + out.strip()[-160:])


LATEST_URL = "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/latest.json"


def esp_checks(port, user, say):
    """What selftest checks, for a board that cannot load it (an ESP32-S3: native
    packages are ARM code), done with the shell's own commands. Each check's
    verdict is read from what the command printed (esp_verdicts)."""
    token = "pt{}".format(int(time.time()) % 100000)
    # Just flashed, the board answers before it has joined its saved network: wait
    # for the join (up to a minute) rather than fail the network checks for it.
    for _ in range(12):
        rc, st = rpc(port, user, "exec", "wifi status", timeout=60)
        if not wifi_joining(st):
            break
        time.sleep(5)
    cmds = esp_commands(token)
    outs = {}
    for name, line in cmds:
        sudo = line.startswith("sudo ")
        t0 = time.monotonic()
        rc, out = rpc(port, user, *((["--sudo"] if sudo else []) + ["exec", line]), timeout=180)
        outs[name] = (rc, out, time.monotonic() - t0)
    host_len = None
    try:
        import urllib.request
        with urllib.request.urlopen(LATEST_URL, timeout=30) as r:
            host_len = len(r.read())
    except Exception:
        pass
    for name, ok, text in esp_verdicts(outs, token, host_len):
        say(name, ok, text)


def wifi_joining(status):
    """`wifi status` says the radio is on with no link yet: a saved network still
    being joined, worth waiting for. Off, or joined, is not."""
    return bool(re.search(r"Radio\s*:\s*on", status)) and not re.search(r"Link\s*:\s*connected", status)


def esp_commands(token):
    """(check, command line) for esp_checks, in order."""
    return [
        ("memory", "meminfo"),
        ("fs", "echo {0} > /tmp/pretest.txt ; cat /tmp/pretest.txt ; cp /tmp/pretest.txt /tmp/pretest2.txt ; "
               "wc -c /tmp/pretest2.txt ; rm /tmp/pretest.txt /tmp/pretest2.txt ; ls /tmp".format(token)),
        ("timers", "time sleep 1"),
        ("shell", "echo one two three | wc -w"),
        ("registry", "reg set Pretest.Token {0} ; reg get Pretest.Token ; reg set Pretest.Token done".format(token)),
        ("dns", "nslookup github.com"),
        ("https", "wget {} /tmp/pretest-latest.json ; wc -c /tmp/pretest-latest.json ; rm /tmp/pretest-latest.json".format(LATEST_URL)),
        ("tls", "curl https://self-signed.badssl.com/"),
        ("wasm", "sudo pkg install hello ; hello"),
        ("update", "update check"),
    ]


def esp_verdicts(outs, token, host_len=None):
    """[(check, True/False/None, what it measured)] from {check: (rc, output, seconds)}."""
    res = []

    def get(name):
        return outs.get(name, (1, "", 0.0))

    rc, out, _ = get("memory")
    free = re.search(r"Free\s*:\s*(\d+)\s*KB", out)
    big = re.search(r"Largest block\s*:\s*(\d+)\s*KB", out)
    if free and big:
        res.append(("memory", int(free.group(1)) >= 1024 and int(big.group(1)) >= 256,
                    "{} KB free, largest block {} KB".format(free.group(1), big.group(1))))
    else:
        res.append(("memory", False, "meminfo said: " + out.strip()[-120:]))

    rc, out, _ = get("fs")
    n = re.search(r"^\s*(\d+)(?:\s+\S*pretest2\.txt)?\s*$", out, re.M)   # wc -c: the count
    after = out[n.end():] if n else ""             # what ls /tmp listed once they were removed
    ok = token in out and n is not None and int(n.group(1)) == len(token) + 1 and "pretest" not in after
    res.append(("fs", ok, "written, read back, copied ({} bytes) and removed".format(n.group(1)) if ok
                else "said: " + out.strip()[-160:]))

    rc, out, _ = get("timers")
    t = re.search(r"real\s+([\d.]+)\s*s", out)
    secs = float(t.group(1)) if t else None
    res.append(("timers", secs is not None and 0.95 <= secs <= 1.3,
                "sleep 1 took {:.3f} s".format(secs) if secs is not None else "said: " + out.strip()[-120:]))

    rc, out, _ = get("shell")
    res.append(("shell", out.strip().splitlines()[-1:] == ["3"] if out.strip() else False,
                "a pipe: echo one two three | wc -w" if out.strip().endswith("3") else "said: " + out.strip()[-120:]))

    rc, out, _ = get("registry")
    res.append(("registry", out.count(token) >= 2, "set and read back" if out.count(token) >= 2 else "said: " + out.strip()[-120:]))

    rc, out, _ = get("dns")
    a = re.search(r"->\s*(\d+\.\d+\.\d+\.\d+)", out)
    res.append(("dns", bool(a), "github.com is " + a.group(1) if a else "said: " + out.strip()[-120:]))

    rc, out, secs = get("https")
    n = re.search(r"^\s*(\d+)(?:\s+\S*pretest-latest\.json)?\s*$", out, re.M)
    if n and host_len is not None:
        ok = int(n.group(1)) == host_len
        res.append(("https", ok, "latest.json, {} bytes in {:.1f} s ({} here)".format(n.group(1), secs, host_len)))
    elif n:
        res.append(("https", True, "latest.json, {} bytes in {:.1f} s (not compared: this computer could not fetch it)".format(n.group(1), secs)))
    else:
        res.append(("https", False, "said: " + out.strip()[-160:]))

    rc, out, _ = get("tls")
    # Refused for its certificate passes; a page passes nothing; anything else (no
    # network, say) is a failure that says what it was, not "accepted".
    accepted = "<html" in out.lower()
    refused = not accepted and re.search(r"certificate|does not lead to a root|verif", out, re.I)
    res.append(("tls", bool(refused), "self-signed.badssl.com refused, as it must be" if refused
                else ("self-signed.badssl.com was ACCEPTED: " if accepted else "said: ") + out.strip()[-120:]))

    rc, out, _ = get("wasm")
    ok = "Hello from WebAssembly" in out
    res.append(("wasm", ok, "hello installed and ran" if ok else "said: " + out.strip()[-160:]))

    rc, out, _ = get("update")
    # A final build before the first milestone is published reads a stable list that is
    # not there yet, and says so; that is update check working, not failing.
    ok = ("Installed" in out or "No release listed for this board" in out
          or "No stable release has been published yet" in out)
    res.append(("update", ok, " ".join(ln.strip() for ln in out.strip().splitlines()[-2:]) if ok
                else "said: " + out.strip()[-160:]))
    return res


def fs_free_kb(port, user):
    """The filesystem's free KB, from df; None when it cannot be read."""
    rc, out = rpc(port, user, "exec", "df")
    for ln in out.splitlines():
        parts = ln.split()
        if len(parts) >= 3 and parts[0] == "Free" and parts[1] == ":":
            try:
                return int(parts[2])
            except ValueError:
                return None
    return None


def link_check(port, user, say):
    # The link: 128 KB there and back, or half the free space where that is less (a
    # big-slot Pico W has 384 KB of filesystem and often under 128 KB of it free). A
    # full filesystem is not the link failing, and used to read as DIFFERED.
    size_kb = 128
    free = fs_free_kb(port, user)
    if free is not None and free // 2 < size_kb:
        size_kb = max(8, free // 2)
    data = os.urandom(size_kb * 1024)
    fd, local = tempfile.mkstemp(suffix=".bin", prefix="pretest-")
    with os.fdopen(fd, "wb") as f:
        f.write(data)
    t0 = time.monotonic()
    rc, out = rpc(port, user, "put", local, "/tmp/pretest.bin")
    t_put = time.monotonic() - t0
    if rc != 0:
        os.remove(local)
        rpc(port, user, "exec", "rm /tmp/pretest.bin")
        last = out.strip().splitlines()[-1] if out.strip() else "no answer"
        say("link", False, "{} KB up did not go: {}".format(size_kb, last[-120:]))
        return
    back = local + ".back"
    t0 = time.monotonic()
    rc2, out2 = rpc(port, user, "get", "/tmp/pretest.bin", back)
    t_get = time.monotonic() - t0
    same = os.path.exists(back) and hashlib.sha256(open(back, "rb").read()).digest() == hashlib.sha256(data).digest()
    rpc(port, user, "exec", "rm /tmp/pretest.bin")
    for p in (local, back):
        if os.path.exists(p):
            os.remove(p)
    kb = len(data) / 1024
    say("link", rc == 0 and rc2 == 0 and same,
        "{} KB up {:.1f} KB/s, down {:.1f} KB/s, {}".format(
            size_kb, kb / t_put if t_put else 0, kb / t_get if t_get else 0,
            "identical both ways" if same else "DIFFERED"))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", help="one board's console, instead of every one found")
    ap.add_argument("--user", default=os.environ.get("RPC_USER"), help="account to log in as where a board asks")
    ap.add_argument("--out", help="folder to write a report per board into")
    ap.add_argument("--flash", action="store_true",
                    help="put this build's image on each board first (out/rpcortex-v2-<board>.uf2)")
    ap.add_argument("--wifi-off", action="store_true",
                    help="on a Pico W, the radio off for the checks (HTTPS through the bridge)")
    ap.add_argument("--json", help="write the results here as JSON")
    a = ap.parse_args()
    ports = boards(a.port)
    if not ports:
        print("No RPCortex board found. Plug one in, or name it with --port.")
        return 1
    if a.flash:
        flashed = [flash(p, a.user) for p in ports]
        if None in flashed:
            print("pretest: not every board could be flashed; stopping before the checks")
            return 1
        ports = flashed
        print()
    total = 0
    report = []
    for p in ports:
        res = {"port": p}
        failed, _ = one_board(p, a.user, a.out, a.wifi_off, res, flashed=a.flash)
        res["failed"] = failed if res.get("checks") is not None else None
        report.append(res)
        total += failed
        print()
    if a.json:
        import json
        with open(a.json, "w") as f:
            json.dump(report, f, indent=2)
    print("pretest: {} board(s), {}".format(len(ports), "all passed" if not total else "{} FAILED".format(total)))
    return 1 if total else 0


if __name__ == "__main__":
    sys.exit(main())
