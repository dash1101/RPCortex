#!/usr/bin/env python3
"""Say when a board's firmware image grew more than it should have.

build.sh prints how much of the update slot is left, and that number only means
something to somebody who remembers what it was last time. A change that looked
like a few lines once cost 16 KB, because the board is built at -O3 and the
compiler unrolled a small loop into every function that called it; it showed up
as "149 KB left" where the build before had said 165, and nothing pointed at it.

So each board's image size is kept in tools/size-baseline.json, which is
committed, and every build compares against it. Growth past the threshold is
said out loud, with the way to look into it. It never fails the build: an image
is allowed to grow, as long as somebody decided it should.

    size-guard.py check  <board> <image.bin>     print a line if it moved a lot
    size-guard.py update <board> <image.bin>     record this size as the baseline
    size-guard.py refresh [<out dir>]            record every standard image in out/
"""
import json
import os
import sys

THRESHOLD = 8 * 1024        # bytes; a normal feature is well under this


def baseline_path():
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "size-baseline.json")


def load():
    try:
        with open(baseline_path()) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


BOARDS = ("pico2_w", "pico_w", "pico2", "pico")
REFRESH = "tools/size-guard.py refresh"


def save(base):
    with open(baseline_path(), "w") as f:
        json.dump(base, f, indent=2, sort_keys=True)
        f.write("\n")


def refresh(outdir):
    """Every standard image found in `outdir` becomes its board's baseline."""
    base = load()
    done = []
    for b in BOARDS:
        img = os.path.join(outdir, "rpcortex-v2-%s.bin" % b)
        if os.path.exists(img):
            base[b] = os.path.getsize(img)
            done.append("%s %d KB" % (b, base[b] // 1024))
    save(base)
    print("    baselines now: " + (", ".join(done) or "none found in " + outdir))
    return 0 if done else 1


def main():
    if len(sys.argv) in (2, 3) and sys.argv[1] == "refresh":
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        return refresh(sys.argv[2] if len(sys.argv) == 3 else os.path.join(root, "out"))
    if len(sys.argv) != 4 or sys.argv[1] not in ("check", "update"):
        print("\n".join(__doc__.strip().splitlines()[-3:]))
        return 2
    mode, board, image = sys.argv[1:]
    size = os.path.getsize(image)
    base = load()

    if mode == "update":
        base[board] = size
        save(base)
        print("    baseline for %s is now %d KB" % (board, size // 1024))
        return 0

    if board not in base:
        print("    no size baseline for %s yet: tools/size-guard.py update %s %s (or, after a full\n"
              "    build, %s records every board)" % (board, board, image, REFRESH))
        return 0
    delta = size - base[board]
    if delta > THRESHOLD:
        print("    [?] %s grew %d KB since the recorded baseline (%d KB -> %d KB)."
              % (board, delta // 1024, base[board] // 1024, size // 1024))
        print("        tools/size-report.py shows where; if the growth is wanted,")
        print("        tools/size-guard.py update %s %s records it (%s: every board)."
              % (board, image, REFRESH))
    elif delta < -THRESHOLD:
        print("    %s is %d KB smaller than its baseline; tools/size-guard.py update %s %s records\n"
              "    the saving (%s: every board)." % (board, -delta // 1024, board, image, REFRESH))
    return 0


if __name__ == "__main__":
    sys.exit(main())
