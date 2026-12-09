#!/usr/bin/env python3
"""Is this build good? One command for the answer.

    ./check                     every image a release publishes (the four standard
                                images and each VARIANT), the ESP32-S3, the host
                                suites, and a table of the room left in each slot
    ./check --quick             one image (pico_w, the tightest) and the host suites
    ./check --board pico_w      that board's standard image and its variants
    ./check --board pico_w-nobt one variant; --board esp32s3 the ESP32-S3; repeatable
    ./check --no-host           the images only
    ./check --host-only         the host suites only, against what was built last
    ./check --no-esp32          leave the ESP32-S3 out
    ./check --jobs 2            how many images build at once (default 3)
    ./check --idf <dir>         the ESP-IDF checkout (default $IDF_PATH, then ~/esp/esp-idf)
    ./check --setup             make this worktree build-ready (tools/worktree.sh --setup)

Images build in parallel, each with its own log in out/check/<image>.log and the
host suites in out/check/host.log. A build that fails is shown as the end of its
own log, word for word, never filtered. The host suites run once, after the
images, because realapp_test and fuzz_loader_test load the packages a build makes.

The exit status is 0 only when everything that ran passed and the Pico W's
standard image keeps RELEASING.md's 8 KB of its slot. The ESP32-S3 is built only
where ESP-IDF is found; otherwise it says SKIPPED and why, and that is not a
failure unless --require-esp32 is given.

Every run updates out/check.json: the commit, whether the tree was clean, and
what passed. `tools/release.py criteria` reads it; tools/release.py cut builds
through the same code.
"""
import argparse
import datetime
import json
import math
import os
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import release  # noqa: E402  (BOARDS, VARIANTS, targets(), image_stem())

LOGDIR = os.path.join(ROOT, "out", "check")
RECORD = os.path.join(ROOT, "out", "check.json")
# RELEASING.md, "Before v2.0 goes stable", item 2: the Pico W keeps 8 KB of its slot.
FLOOR_KB = 8
FLOOR_BOARD = "pico_w"
ESP = "esp32s3"
TAIL = 60           # lines of a failing build's log shown


# --- what to build -----------------------------------------------------------

def name_of(board, variant):
    return board + ("-" + variant if variant else "")


def parse_name(name):
    """'pico_w' -> ('pico_w', ''); 'pico_w-nobt' -> ('pico_w', 'nobt'). Unknown names are refused."""
    if name == ESP:
        return (ESP, "")
    for b, v in release.targets():
        if name == name_of(b, v):
            return (b, v)
    known = list(dict.fromkeys([name_of(b, v) for b, v in release.targets()] + [ESP]))
    raise SystemExit("no image called %s; these are: %s" % (name, ", ".join(known)))


def choose(boards, quick, esp32):
    """The (board, variant) list to build, in release order."""
    if boards:
        out = []
        for n in boards:
            if n in release.BOARDS:          # a board: its standard image and its variants
                out += [(b, v) for b, v in release.targets() if b == n]
            else:
                out.append(parse_name(n))
        return list(dict.fromkeys(out))
    if quick:
        return [(FLOOR_BOARD, "")]
    # The ESP32-S3 is one of the release's boards (release.BOARDS), so it is in
    # targets() already; --no-esp32 takes it out.
    picos = [(b, v) for b, v in release.targets() if b != ESP]
    return picos + ([(ESP, "")] if esp32 else [])


def build_args(board, variant):
    return ["./build.sh", board] + (release.VARIANTS[board][variant] if variant else [])


# --- ESP-IDF -----------------------------------------------------------------

def find_idf(given=None):
    """The ESP-IDF checkout to source, or None. build.sh sources $IDF_PATH/export.sh
    itself when idf.py is not on the path, so this only has to find one."""
    for d in (given, os.environ.get("IDF_PATH"), os.path.expanduser("~/esp/esp-idf")):
        if d and os.path.isfile(os.path.join(d, "export.sh")):
            return os.path.abspath(d)
    return None


def esp_slot():
    """ota_0's size from os/esp32/partitions.csv: the partition the app runs from."""
    path = os.path.join(ROOT, "os", "esp32", "partitions.csv")
    with open(path) as f:
        for line in f:
            cols = [c.strip() for c in line.split("#")[0].split(",")]
            if len(cols) >= 5 and cols[0] == "ota_0":
                return int(cols[4], 0)
    raise SystemExit("%s has no ota_0 partition" % path)


# --- room in the slot --------------------------------------------------------

def _read(path):
    with open(path) as f:
        return f.read()


def room(board, variant, root=None):
    """(image bytes, slot bytes) for a built image, read from its build directory
    the way build.sh reads them; None when it has not been built."""
    root = root or ROOT
    if board == ESP:
        app = os.path.join(root, "os", "build_" + ESP, "rpcortex_v2.bin")
        return (os.path.getsize(app), esp_slot()) if os.path.exists(app) else None
    d = os.path.join(root, "os", "build_" + name_of(board, variant))
    img = os.path.join(root, "out", release.image_stem(board, variant) + ".bin")
    if not os.path.exists(img) or not os.path.exists(os.path.join(d, "fw_reserve.txt")):
        return None
    slot = int(_read(os.path.join(d, "fw_reserve.txt")).strip()) // 2
    if os.path.exists(os.path.join(d, "fw_slot.txt")):
        slot = int(_read(os.path.join(d, "fw_slot.txt")).strip())
    return os.path.getsize(img), slot


def verdict(board, variant, size, slot):
    """'ok', 'low' (under the floor: shown, not failed) or 'FAIL'."""
    left = slot - size
    if left < 0:
        return "FAIL"
    if left < FLOOR_KB * 1024:
        return "FAIL" if (board, variant) == (FLOOR_BOARD, "") else "low"
    return "ok"


def size_table(rows):
    """rows: [(name, size, slot, verdict)] -> the table's lines."""
    out = ["%-22s %9s %9s %9s" % ("image", "size KB", "slot KB", "left KB")]
    for name, size, slot, v in rows:
        note = {"ok": "", "low": "  under %d KB" % FLOOR_KB,
                "FAIL": "  FAIL: under %d KB" % FLOOR_KB if slot >= size else "  FAIL: over the slot"}[v]
        out.append("%-22s %9d %9d %9d%s" % (name, size // 1024, slot // 1024, (slot - size) // 1024, note))
    return out


# --- running things ----------------------------------------------------------

def tail(path, n=TAIL):
    try:
        with open(path, errors="replace") as f:
            return f.read().splitlines()[-n:]
    except OSError:
        return []


def run_logged(args, log, env=None):
    """Run args from the repository root with stdout and stderr in `log`. The exit status."""
    os.makedirs(os.path.dirname(log), exist_ok=True)
    with open(log, "w") as f:
        f.write("$ %s\n" % " ".join(args))
        f.flush()
        return subprocess.run(args, cwd=ROOT, stdout=f, stderr=subprocess.STDOUT,
                              env=env or os.environ.copy()).returncode


def build_one(board, variant, jobs_each, idf, say):
    """Build one image. A dict: name, ok, seconds, log, and why when it was skipped."""
    name = name_of(board, variant)
    log = os.path.join(LOGDIR, name + ".log")
    env = dict(os.environ, RPC_SKIP_HOST_SUITES="1", RPC_BUILD_JOBS=str(jobs_each))
    if board == ESP:
        if not idf:
            r = {"name": name, "ok": None, "seconds": 0, "log": None,
                 "why": "ESP-IDF not found: set IDF_PATH, or --idf <dir>, or install it at ~/esp/esp-idf"}
            say("  SKIPPED %-20s %s" % (name, r["why"]))
            return r
        env["IDF_PATH"] = idf
    t0 = time.time()
    rc = run_logged(build_args(board, variant), log, env)
    r = {"name": name, "ok": rc == 0, "seconds": round(time.time() - t0), "log": log}
    if rc == 0:
        say("  ok      %-20s %4ds" % (name, r["seconds"]))
    else:
        say("  FAILED  %-20s %4ds  (exit %d; the whole log: %s)\n%s" % (
            name, r["seconds"], rc, os.path.relpath(log, ROOT),
            "\n".join("    | " + ln for ln in tail(log))))
    return r


def build_all(items, jobs=3, idf=None, say=print):
    """Build every (board, variant) in `items`, `jobs` at a time. Results in the same order."""
    jobs = max(1, min(jobs, len(items) or 1))
    each = max(2, math.ceil((os.cpu_count() or 4) / jobs))
    lock = threading.Lock()

    def locked(text):
        with lock:
            say(text)
            sys.stdout.flush()
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        futs = [pool.submit(build_one, b, v, each, idf, locked) for b, v in items]
        return [f.result() for f in futs]


def parse_host(text):
    """What run_all.sh's output says: passed, failed, skipped, the suites not run, the failing lines."""
    import re
    res = {"passed": 0, "failed": 0, "skipped": 0, "not_run": [], "failures": []}
    m = None
    for m in re.finditer(r"^\s*(\d+) passed, (\d+) failed(?:, (\d+) skipped)?\s*$", text, re.M):
        pass
    if m:
        res["passed"], res["failed"] = int(m.group(1)), int(m.group(2))
        res["skipped"] = int(m.group(3) or 0)
    lines = text.splitlines()
    for i, ln in enumerate(lines):
        s = re.match(r"^\s{2}(\S+)\s+(.*)$", ln)
        if not s:
            continue
        if s.group(2).startswith("not run"):
            res["not_run"].append(s.group(1))
        elif "FAILED" in s.group(2).split()[:1] or s.group(2).startswith("FAIL"):
            block = [ln]
            for nxt in lines[i + 1:]:
                if not nxt.startswith("      "):
                    break
                block.append(nxt)
            res["failures"].append("\n".join(block))
    res["ok"] = bool(m) and res["failed"] == 0
    return res


def run_host(say=print):
    log = os.path.join(LOGDIR, "host.log")
    t0 = time.time()
    rc = run_logged(["os/host/run_all.sh"], log)
    with open(log, errors="replace") as f:
        text = f.read()
    res = parse_host(text)
    res["ok"] = res["ok"] and rc == 0
    res["seconds"] = round(time.time() - t0)
    res["log"] = log
    summary = "%d passed, %d failed, %d skipped" % (res["passed"], res["failed"], res["skipped"])
    if res["not_run"]:
        summary += ", not run: " + ", ".join(res["not_run"])
    if res["ok"]:
        say("  ok      host suites          %4ds  %s" % (res["seconds"], summary))
    else:
        say("  FAILED  host suites          %4ds  %s  (the whole log: %s)" % (
            res["seconds"], summary, os.path.relpath(log, ROOT)))
        shown = res["failures"] or ["    | " + ln for ln in tail(log)]
        for block in shown:
            say(block)
    return res


# --- the record --------------------------------------------------------------

def git(*args):
    return subprocess.run(["git"] + list(args), cwd=ROOT, capture_output=True, text=True).stdout.strip()


def tree_state():
    return {"commit": git("rev-parse", "HEAD"), "build": int(git("rev-list", "--count", "HEAD") or 0),
            "dirty": bool(git("status", "--porcelain", "--untracked-files=no"))}


def merge_record(old, new):
    """Fold a run into the record. Results from a run of the same clean commit are kept
    beside it, so a --quick after a full run still leaves the full run's images there;
    anything from another commit, or from a tree with changes, is dropped."""
    same = (old and old.get("commit") == new["commit"] and not old.get("dirty") and not new["dirty"])
    rec = dict(old) if same else {"images": {}, "host": None}
    rec.update({k: new[k] for k in ("commit", "build", "dirty", "date")})
    rec.setdefault("images", {}).update(new.get("images", {}))
    if new.get("host") is not None:
        rec["host"] = new["host"]
    return rec


def load_record(path=RECORD):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


# --- the whole check ---------------------------------------------------------

def check(items, host=True, jobs=3, idf=None, require_esp32=False, say=print):
    """Build `items`, run the host suites, print the table. True when everything passed."""
    state = tree_state()
    state["date"] = datetime.datetime.now().astimezone().isoformat(timespec="seconds")
    say("check: %s, build %d%s" % (state["commit"][:8], state["build"],
                                   ", with uncommitted changes" if state["dirty"] else ""))
    ok = True
    images = {}
    if items:
        say("images (%d, %d at a time; logs in %s):" % (len(items), max(1, min(jobs, len(items))),
                                                       os.path.relpath(LOGDIR, ROOT)))
        results = build_all(items, jobs, idf, say)
        rows = []
        for (b, v), r in zip(items, results):
            if r["ok"] is None:
                images[r["name"]] = {"ok": None, "why": r["why"]}
                if require_esp32:
                    ok = False
                continue
            if not r["ok"]:
                images[r["name"]] = {"ok": False}
                ok = False
                continue
            got = room(b, v)
            if not got:
                images[r["name"]] = {"ok": False, "why": "built, but no image or slot size was found"}
                say("  FAILED  %s: built, but no image or slot size was found" % r["name"])
                ok = False
                continue
            size, slot = got
            v_ = verdict(b, v, size, slot)
            rows.append((r["name"], size, slot, v_))
            images[r["name"]] = {"ok": v_ != "FAIL", "size": size, "slot": slot, "left_kb": (slot - size) // 1024}
            ok = ok and v_ != "FAIL"
        if rows:
            say("")
            for line in size_table(rows):
                say("  " + line)
    hres = None
    if host:
        say("")
        hres = run_host(say)
        ok = ok and hres["ok"]
    rec = merge_record(load_record(), dict(state, images=images,
                                           host={k: hres[k] for k in ("ok", "passed", "failed", "skipped", "not_run")}
                                           if hres else None))
    os.makedirs(os.path.dirname(RECORD), exist_ok=True)
    with open(RECORD, "w") as f:
        json.dump(rec, f, indent=2)
    skipped = [n for n, r in images.items() if r.get("ok") is None]
    say("")
    say("check: %s%s" % ("PASSED" if ok else "FAILED",
                         "  (SKIPPED: %s)" % ", ".join(skipped) if skipped else ""))
    return ok


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("--quick", action="store_true", help="one image (pico_w, or the --board given) and the host suites")
    ap.add_argument("--board", action="append", default=[], help="a board, an image (pico_w-nobt) or esp32s3; repeatable")
    ap.add_argument("--no-host", action="store_true", help="leave the host suites out")
    ap.add_argument("--host-only", action="store_true", help="only the host suites")
    ap.add_argument("--no-esp32", action="store_true", help="leave the ESP32-S3 out")
    ap.add_argument("--require-esp32", action="store_true", help="fail, not skip, when ESP-IDF is missing")
    ap.add_argument("--jobs", type=int, default=3, help="images built at once (default 3)")
    ap.add_argument("--idf", help="the ESP-IDF checkout")
    ap.add_argument("--setup", action="store_true", help="make this worktree build-ready, then stop")
    a = ap.parse_args(argv)
    sys.stdout.reconfigure(line_buffering=True)     # read as it comes, through tee in CI
    if a.setup:
        return subprocess.call([os.path.join(HERE, "worktree.sh"), "--setup", ROOT])
    if a.quick and len(a.board) > 1:
        ap.error("--quick builds one image")
    items = [] if a.host_only else choose(a.board, a.quick, not a.no_esp32)
    if a.quick and a.board:
        items = [parse_name(a.board[0]) if a.board[0] not in release.BOARDS else (a.board[0], "")]
    idf = find_idf(a.idf) if any(b == ESP for b, _ in items) else None
    return 0 if check(items, host=not a.no_host, jobs=a.jobs, idf=idf,
                      require_esp32=a.require_esp32) else 1


if __name__ == "__main__":
    sys.exit(main())
