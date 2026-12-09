#!/usr/bin/env python3
"""The boards on this computer: which is which, who has them, and pretest on all of them.

    tools/boards.py list                         every attached board: what it is, its
                                                 port, its claim, and whether a program
                                                 has its port open
    tools/boards.py pretest --all                pretest on every board the config allows
    tools/boards.py pretest --all --flash        put this build on each first (never on a
                                                 board whose config says flash = false)
    tools/boards.py pretest --board pico_w       one board, by type or serial (repeatable)
    tools/boards.py pretest --all --record       and write the build each board passed on
                                                 into releases/boards.json
    tools/boards.py claim <serial|board> --minutes 60
    tools/boards.py release <serial|board>       give back a claim (only your own)
    tools/boards.py claims                       every claim in the lock directory

Accounts, passwords and what each board may be put through come from a config
file that is never in the repository, ~/.config/rpcortex/boards.toml by default
(--config, or $RPC_BOARDS_CONFIG). It must be readable by its owner only (mode
600), because it holds passwords. Passwords go to rpc in the environment, never
on a command line, and are blanked out of anything this prints. A board is found
by its USB serial number (/dev/serial/by-id), so ttyACM numbers moving after a
restart do not matter.

    [host]
    python = "<a Python with pyserial>"      # rpc and soak need pyserial
    lock_dir = "<dir>"                       # claims shared with other people and tools

    [[board]]
    serial = "CA1AD872F9D9CC80"
    board = "pico2"                          # pico, pico_w, pico2, pico2_w, esp32s3
    name = "Pico 2"
    user = "dash"
    password = "..."
    flash = false        # optional: never flashed by these tools
    soak = false         # optional: left out of soak.py --all
    pretest = false      # optional: left out of pretest --all
    wifi_off = true      # optional: a Pico W's radio off for pretest (HTTPS via the bridge)
    ssid = "net"         # optional: the saved network soak.py joins
    v2 = false           # optional: not running RPCortex v2; nothing is sent to it

CLAIMS
------
One file per board in the lock directory ($RPC_BOARD_LOCKS, else the config's
lock_dir, else <temp>/rpcortex-boardlocks), named by its serial number. Every
command that drives a board claims it first and gives it back afterwards; a board
claimed by somebody else, or whose port another program has open, is left alone
and shown as busy. A claim names its owner and when it ends. It is made with
O_EXCL, so two claims cannot both win; one that has ended can be taken over, and
`release` removes a claim only when it is yours. Claims are per session, so the
owner is required: --owner, or $RPC_CLAIM_OWNER. A free-text claim from before
this tool ("perf until 14:20") has no date and is treated as held until it is
removed by hand.
"""
import argparse
import datetime
import fcntl
import glob
import json
import os
import re
import secrets
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_CONFIG = os.path.join("~", ".config", "rpcortex", "boards.toml")
BY_ID = "/dev/serial/by-id"
KINDS = ("pico", "pico_w", "pico2", "pico2_w", "esp32s3")


# --- the config --------------------------------------------------------------

def config_path(given=None):
    return os.path.expanduser(given or os.environ.get("RPC_BOARDS_CONFIG") or DEFAULT_CONFIG)


def load_config(path):
    """The config as {"host": {...}, "board": [...]}. Refused when anyone but its
    owner can read it, or when an entry is not one this understands."""
    try:
        import tomllib
    except ImportError:
        raise SystemExit("reading %s needs Python 3.11 or later (tomllib)" % path)
    if not os.path.exists(path):
        raise SystemExit("no board config at %s. Write one (tools/boards.py --help shows the form) "
                         "and make it readable by you only: chmod 600 %s" % (path, path))
    mode = os.stat(path).st_mode & 0o777
    if mode & 0o077:
        raise SystemExit("%s holds passwords and is readable by others (mode %o): chmod 600 %s"
                         % (path, mode, path))
    with open(path, "rb") as f:
        cfg = tomllib.load(f)
    cfg.setdefault("host", {})
    cfg.setdefault("board", [])
    seen = set()
    for b in cfg["board"]:
        if not b.get("serial") or b.get("board") not in KINDS:
            raise SystemExit("%s: every [[board]] needs a serial and a board (one of %s)"
                             % (path, ", ".join(KINDS)))
        if b["serial"] in seen:
            raise SystemExit("%s: serial %s is listed twice" % (path, b["serial"]))
        seen.add(b["serial"])
        b.setdefault("name", b["board"])
    return cfg


def passwords(cfg):
    return [b["password"] for b in cfg["board"] if len(b.get("password") or "") >= 3]


def redact(text, secrets_):
    for s in secrets_:
        text = text.replace(s, "*****")
    return text


def ensure_pyserial(cfg, argv=None):
    """rpc and soak need pyserial. When this Python lacks it and the config names one
    that has it, start again under that one."""
    try:
        import serial  # noqa: F401
        return
    except ImportError:
        pass
    # Compared and started by the path as written, not where it leads: a venv's
    # python is usually a link to the system one, and only its own path finds the
    # venv's packages. The marker stops a second attempt from going round again.
    py = os.path.expanduser(cfg["host"].get("python") or "")
    if py and os.path.exists(py) and os.path.abspath(py) != os.path.abspath(sys.executable) \
            and not os.environ.get("RPC_BOARDS_REEXEC"):
        os.environ["RPC_BOARDS_REEXEC"] = "1"
        os.execv(py, [py] + (argv or sys.argv))
    raise SystemExit("pyserial is not installed for %s; run this with a Python that has it, or name "
                     "one as python = \"...\" under [host] in the board config" % sys.executable)


# --- what is attached --------------------------------------------------------

def by_id_names(root=BY_ID):
    return sorted(glob.glob(os.path.join(root, "*")))


def console_for(serial, names):
    """A board's console in /dev/serial/by-id: the -if00 name that carries its serial."""
    for n in names:
        base = os.path.basename(n)
        if base.endswith("_%s-if00" % serial):
            return n
    return None


def unknown_consoles(cfg, names):
    """Consoles on USB that no [[board]] names: (serial, path)."""
    known = {b["serial"] for b in cfg["board"]}
    out = []
    for n in names:
        m = re.match(r"^usb-.*_([^_]+)-if00$", os.path.basename(n))
        if m and m.group(1) not in known:
            out.append((m.group(1), n))
    return out


def port_users(port, proc="/proc"):
    """Other programs with this port open: [(pid, command)]. Two programs on one
    console garble each other, so an open port is a busy board, claim or not."""
    try:
        real = os.path.realpath(port)
    except OSError:
        return []
    me = os.getpid()
    users = []
    for fd in glob.glob(os.path.join(proc, "[0-9]*", "fd", "*")):
        try:
            if os.readlink(fd) != real:
                continue
        except OSError:
            continue
        pid = int(fd.split(os.sep)[-3])
        if pid == me:
            continue
        try:
            with open(os.path.join(proc, str(pid), "cmdline"), "rb") as f:
                cmd = f.read().replace(b"\0", b" ").decode("utf-8", "replace").strip()
        except OSError:
            cmd = "?"
        if (pid, cmd) not in users:
            users.append((pid, cmd[:80]))
    return users


def select(cfg, wanted, everything, exclude=(), purpose=None):
    """The [[board]] entries asked for: --all, or each --board given as a type or a
    serial. `purpose` ("pretest", "soak") leaves out boards whose config says no."""
    if not everything and not wanted:
        raise SystemExit("say which boards: --all, or --board <type or serial>")
    picked = []
    for b in cfg["board"]:
        if b["serial"] in exclude or b["board"] in exclude:
            continue
        if everything or b["serial"] in wanted or b["board"] in wanted:
            picked.append(b)
    for w in wanted:
        if not any(w in (b["serial"], b["board"]) for b in cfg["board"]):
            raise SystemExit("no board %s in the config" % w)
    return picked


# --- claims ------------------------------------------------------------------

def lock_dir(cfg=None):
    d = os.environ.get("RPC_BOARD_LOCKS") or ((cfg or {}).get("host", {}).get("lock_dir"))
    return os.path.expanduser(d) if d else os.path.join(tempfile.gettempdir(), "rpcortex-boardlocks")


def owner_of(given=None):
    o = given or os.environ.get("RPC_CLAIM_OWNER")
    if not o:
        raise SystemExit("say who is claiming the boards: --owner <name>, or RPC_CLAIM_OWNER=<name>. "
                         "Claims are per session, so a name every session shares would let one give "
                         "back another's.")
    if not re.match(r"^[\w.@:+-]{1,64}$", o):
        raise SystemExit("an owner is one word (letters, digits, . _ - @ : +)")
    return o


def parse_claim(text):
    """A claim file's {owner, expires (epoch seconds or None), legacy}."""
    kv = dict(ln.split("=", 1) for ln in text.splitlines() if "=" in ln and not ln.startswith(" "))
    if "expires" in kv and "owner" in kv:
        try:
            exp = datetime.datetime.fromisoformat(kv["expires"].strip()).timestamp()
        except ValueError:
            exp = None
        return {"owner": kv["owner"].strip(), "expires": exp, "legacy": exp is None,
                "token": kv.get("token", "").strip()}
    # The older free-text form, "<who> until HH:MM", sometimes with a date after it.
    # With a date it ends then; without one it is held until removed by hand.
    first = text.strip().splitlines()[0] if text.strip() else "?"
    m = re.search(r"^(.*?)\s+until\s+(\d{1,2}):(\d{2})(?:\s+\(?(\d{4}-\d{2}-\d{2})\)?)?", first)
    exp = None
    if m and m.group(4):
        try:
            exp = datetime.datetime.strptime("%s %s:%s" % (m.group(4), m.group(2), m.group(3)),
                                             "%Y-%m-%d %H:%M").timestamp()
        except ValueError:
            exp = None
    return {"owner": (m.group(1) if m else first)[:60], "expires": exp, "legacy": exp is None,
            "token": "", "text": first[:60]}


def describe_claim(c, now=None):
    now = now or time.time()
    if c["legacy"]:
        return "%s (no date: held until removed)" % (c.get("text") or c["owner"])
    left = c["expires"] - now
    when = datetime.datetime.fromtimestamp(c["expires"]).strftime("%Y-%m-%d %H:%M")
    return "%s until %s%s" % (c["owner"], when, "" if left > 0 else " (ended)")


class _DirLock:
    """flock on <dir>/.lock while a claim is read and changed."""

    def __init__(self, d):
        os.makedirs(d, exist_ok=True)
        self.f = open(os.path.join(d, ".lock"), "a")

    def __enter__(self):
        fcntl.flock(self.f, fcntl.LOCK_EX)
        return self

    def __exit__(self, *exc):
        fcntl.flock(self.f, fcntl.LOCK_UN)
        self.f.close()


def read_claim(d, serial):
    path = os.path.join(d, serial)
    try:
        with open(path) as f:
            return parse_claim(f.read())
    except FileNotFoundError:
        return None


def claim(d, serial, owner, minutes, now=None):
    """(True, token) when `owner` now holds the board, (False, the claim in the way) when not.
    A claim of the owner's own is extended; one that has ended is taken over."""
    now = now or time.time()
    path = os.path.join(d, serial)
    with _DirLock(d):
        c = read_claim(d, serial)
        token = secrets.token_hex(8)
        if c:
            mine = c["owner"] == owner and not c["legacy"]
            if not mine and (c["legacy"] or c["expires"] > now):
                return False, c
            if mine and c.get("token"):
                token = c["token"]
            os.unlink(path)                   # ours to extend, or ended
        exp = datetime.datetime.fromtimestamp(now + minutes * 60).astimezone()
        body = ("%s until %s\nowner=%s\nexpires=%s\ntoken=%s\npid=%d\nsince=%s\n" % (
            owner, exp.strftime("%H:%M (%Y-%m-%d)"), owner, exp.isoformat(timespec="seconds"), token,
            os.getpid(), datetime.datetime.fromtimestamp(now).astimezone().isoformat(timespec="seconds")))
        try:
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
        except FileExistsError:               # somebody without the lock got there first
            return False, read_claim(d, serial) or {"owner": "?", "expires": None, "legacy": True}
        with os.fdopen(fd, "w") as f:
            f.write(body)
        return True, token


def release(d, serial, owner):
    """Give back a claim. Only the owner's own is removed: (True, None) or (False, why)."""
    with _DirLock(d):
        c = read_claim(d, serial)
        if not c:
            return True, None
        if c["legacy"] or c["owner"] != owner:
            return False, "claimed by %s, not %s; left as it is" % (describe_claim(c), owner)
        os.unlink(os.path.join(d, serial))
        return True, None


def all_claims(d):
    out = []
    for p in sorted(glob.glob(os.path.join(d, "*"))):
        base = os.path.basename(p)
        if base.startswith(".") or base == "README" or not os.path.isfile(p):
            continue
        with open(p) as f:
            out.append((base, parse_claim(f.read())))
    return out


def busy(d, b, port, owner=None, now=None):
    """Why this board cannot be used right now, or None."""
    c = read_claim(d, b["serial"])
    now = now or time.time()
    if c and (c["legacy"] or c["expires"] > now) and c["owner"] != owner:
        return "claimed by " + describe_claim(c, now)
    users = port_users(port) if port else []
    if users:
        return "port open in pid %d (%s)" % users[0]
    return None


# --- commands ----------------------------------------------------------------

def table(rows, heads):
    w = [max(len(str(x)) for x in col) for col in zip(heads, *rows)] if rows else [len(h) for h in heads]
    fmt = "  ".join("%%-%ds" % n for n in w)
    out = [fmt % tuple(heads), fmt % tuple("-" * n for n in w)]
    out += [fmt % tuple(str(x) for x in r) for r in rows]
    return [ln.rstrip() for ln in out]


def cmd_list(a, cfg):
    names = by_id_names()
    d = lock_dir(cfg)
    rows = []
    for b in cfg["board"]:
        port = console_for(b["serial"], names)
        c = read_claim(d, b["serial"])
        users = port_users(port) if port else []
        notes = []
        if b.get("v2") is False:
            notes.append("not v2")
        if b.get("flash") is False:
            notes.append("no flash")
        if b.get("soak") is False:
            notes.append("no soak")
        if b.get("wifi_off"):
            notes.append("radio off for pretest")
        rows.append((b["board"], b["serial"], b.get("user", "-"), "yes" if port else "no",
                     describe_claim(c) if c else "-",
                     "pid %d" % users[0][0] if users else "-", ", ".join(notes)))
    for serial, port in unknown_consoles(cfg, names):
        rows.append(("?", serial, "-", "yes", "-", "-", "not in the config"))
    print("\n".join(table(rows, ("board", "serial", "account", "attached", "claim", "port open", "notes"))))
    print("\nconfig %s, claims in %s" % (config_path(a.config), d))
    return 0


def cmd_claims(a, cfg):
    d = lock_dir(cfg)
    rows = [(s, describe_claim(c)) for s, c in all_claims(d)]
    print("\n".join(table(rows, ("serial", "claim"))) if rows else "no claims in %s" % d)
    return 0


def _serials(cfg, names):
    out = []
    for n in names:
        hit = [b["serial"] for b in cfg["board"] if n in (b["serial"], b["board"])]
        out += hit or [n]
    return out


def cmd_claim(a, cfg):
    owner = owner_of(a.owner)
    d = lock_dir(cfg)
    rc = 0
    for s in _serials(cfg, a.boards):
        ok, got = claim(d, s, owner, a.minutes)
        print("%s  %s" % (s, ("claimed by %s for %d minutes" % (owner, a.minutes)) if ok
                          else "NOT claimed: " + describe_claim(got)))
        rc |= 0 if ok else 1
    return rc


def cmd_release(a, cfg):
    owner = owner_of(a.owner)
    d = lock_dir(cfg)
    rc = 0
    for s in _serials(cfg, a.boards):
        ok, why = release(d, s, owner)
        print("%s  %s" % (s, "released" if ok else "NOT released: " + why))
        rc |= 0 if ok else 1
    return rc


def build_of(version):
    m = re.search(r"\d+\.\d+\.(\d+)", version or "")
    return int(m.group(1)) if m else None


def record(results, path=None):
    """Write the build each board passed pretest on into releases/boards.json."""
    path = path or os.path.join(ROOT, "releases", "boards.json")
    with open(path) as f:
        data = json.load(f)
    changed = []
    for r in results:
        build = build_of(r.get("version"))
        if r.get("verdict") != "PASS" or not build:
            continue
        for b in data["boards"]:
            if b["id"] == r["board"]:
                b["status"], b["verified_build"] = "verified", build
                changed.append("%s at %d" % (b["id"], build))
    with open(path, "w") as f:
        f.write(json.dumps(data, indent=2, ensure_ascii=False) + "\n")
    return changed


def pretest_one(b, port, a, cfg, owner, secrets_):
    """Claim, pretest, give back. A result dict for the table."""
    res = {"board": b["board"], "serial": b["serial"], "flashed": "-", "version": "-",
           "verdict": "SKIP", "detail": ""}
    if b.get("v2") is False:
        res["detail"] = "not running v2 (v2 = false in the config): nothing sent"
        return res
    if not port:
        res["detail"] = "not attached"
        return res
    d = lock_dir(cfg)
    why = busy(d, b, port, owner)
    if why:
        res["detail"] = why
        return res
    ok, got = claim(d, b["serial"], owner, a.minutes)
    if not ok:
        res["detail"] = "claimed by " + describe_claim(got)
        return res
    try:
        flash = a.flash and b.get("flash") is not False
        if a.flash and not flash:
            res["flashed"] = "no (flash = false)"
        out_json = os.path.join(tempfile.mkdtemp(prefix="pretest-"), "r.json")
        cmd = [sys.executable, os.path.join(HERE, "pretest.py"), "--port", port, "--json", out_json]
        if b.get("user"):
            cmd += ["--user", b["user"]]
        if flash:
            cmd.append("--flash")
        if b.get("wifi_off"):
            cmd.append("--wifi-off")
        if a.out:
            cmd += ["--out", a.out]
        env = dict(os.environ)
        env.pop("RPC_PASSWORD", None)
        if b.get("password"):
            env["RPC_PASSWORD"] = b["password"]
        print("== %s %s (%s, as %s)%s" % (b["board"], b["serial"], b["name"], b.get("user", "-"),
                                          ", flashing first" if flash else ""))
        sys.stdout.flush()
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, cwd=ROOT)
        for line in p.stdout:
            sys.stdout.write("   " + redact(line.decode("utf-8", "replace"), secrets_))
            sys.stdout.flush()
        rc = p.wait()
        try:
            with open(out_json) as f:
                rep = json.load(f)[0]
        except (OSError, ValueError, IndexError):
            rep = {}
        if flash:
            res["flashed"] = "yes" if rep.get("version") else "FAILED"
        checks = rep.get("checks") or []
        failed = [c["name"] for c in checks if c["result"] == "FAIL"]
        res["version"] = rep.get("version", "-")
        res["build"] = build_of(rep.get("version"))
        if rc == 0 and checks and not failed:
            res["verdict"] = "PASS"
            res["detail"] = "%d checks" % sum(1 for c in checks if c["result"] == "PASS")
            sk = [c["name"] for c in checks if c["result"] == "SKIP"]
            if sk:
                res["detail"] += ", skipped " + " ".join(sk)
            link = [c["text"] for c in checks if c["name"] == "link"]
            if link:
                res["detail"] += "; " + link[0].split(",")[0].replace("128 KB ", "")
        else:
            res["verdict"] = "FAIL"
            res["detail"] = ("failed " + " ".join(failed)) if failed else "pretest exit %d" % rc
        return res
    finally:
        release(d, b["serial"], owner)


def cmd_pretest(a, cfg):
    owner = owner_of(a.owner)
    ensure_pyserial(cfg)
    picked = select(cfg, a.board, a.all, a.exclude)
    if a.all:
        picked = [b for b in picked if b.get("pretest") is not False]
    names = by_id_names()
    secrets_ = passwords(cfg)
    results = []
    # One at a time: two boards restarting into BOOTSEL at once is one too many,
    # and the link speeds are only comparable when nothing else shares the bus.
    for b in picked:
        results.append(pretest_one(b, console_for(b["serial"], names), a, cfg, owner, secrets_))
        print()
    rows = [(r["board"], r["serial"], r["flashed"], r["version"], r["verdict"], r["detail"]) for r in results]
    print("\n".join(table(rows, ("board", "serial", "flashed", "running", "result", "detail"))))
    if a.record:
        changed = record(results)
        print("\nreleases/boards.json: %s" % (", ".join(changed) if changed else "nothing passed, nothing written"))
    failed = [r for r in results if r["verdict"] == "FAIL"]
    tested = [r for r in results if r["verdict"] != "SKIP"]
    print("\npretest: %d board(s) tested, %s" % (len(tested), "%d FAILED" % len(failed) if failed
                                                 else "all passed" if tested else "none could be tested"))
    return 1 if failed or not tested else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("--config", help="the board config (default %s, or $RPC_BOARDS_CONFIG)" % DEFAULT_CONFIG)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list", help="every attached board").set_defaults(fn=cmd_list)
    sub.add_parser("claims", help="every claim").set_defaults(fn=cmd_claims)
    for name, fn in (("claim", cmd_claim), ("release", cmd_release)):
        c = sub.add_parser(name)
        c.add_argument("boards", nargs="+", help="serial numbers or board types")
        c.add_argument("--owner", help="who (default $RPC_CLAIM_OWNER)")
        if name == "claim":
            c.add_argument("--minutes", type=int, default=60)
        c.set_defaults(fn=fn)
    p = sub.add_parser("pretest", help="tools/pretest.py on each board")
    p.add_argument("--all", action="store_true", help="every board in the config that is attached")
    p.add_argument("--board", action="append", default=[], help="a type or serial; repeatable")
    p.add_argument("--exclude", action="append", default=[], help="a type or serial to leave out; repeatable")
    p.add_argument("--flash", action="store_true", help="put this build on each board first")
    p.add_argument("--out", help="folder for a report per board")
    p.add_argument("--record", action="store_true", help="write each pass into releases/boards.json")
    p.add_argument("--owner", help="who is claiming the boards (default $RPC_CLAIM_OWNER)")
    p.add_argument("--minutes", type=int, default=30, help="how long each claim lasts (default 30)")
    p.set_defaults(fn=cmd_pretest)
    a = ap.parse_args(argv)
    sys.stdout.reconfigure(line_buffering=True)
    cfg = load_config(config_path(a.config))
    return a.fn(a, cfg)


if __name__ == "__main__":
    sys.exit(main())
