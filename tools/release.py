#!/usr/bin/env python3
"""Cut a release: one command from "notes written" to "on GitHub and the sites".

    tools/release.py status               what the next release would be
    tools/release.py notes                the release notes as GitHub will show them
    tools/release.py cut                  dry run: every step is printed, nothing changes
    tools/release.py cut --publish        build, write, commit, tag, push, create the release
    tools/release.py image [preset|BOARD ...]  build one custom image for a board and stop: nothing
                                          is published, tagged or written to releases/ (below)
    tools/release.py criteria             RELEASING.md's v2.0 stable list, with what can be
                                          checked by a program checked (out/check.json from
                                          ./check, releases/boards.json, the notes)
    tools/release.py label beta|rc|final  how finished the next release is: v2.0.640-beta, v2.0.702-rc, v2.0.731
    tools/release.py label patch          a patch on the last release candidate: -rc2 gives -rc2.1
    tools/release.py bump minor           v2.0 -> v2.1     (edits os/kernel/kernel.h)
    tools/release.py bump major "Name"    v2.1 -> v3.0     (new codename)

CUSTOM IMAGES (`image`)
-----------------------
  tools/release.py image                       the presets, and what each leaves room for
  tools/release.py image media-player          a Pico W with Bluetooth audio, the display hub and
                                               microSD (no SSH, no Studio-over-Bluetooth link)
  tools/release.py image pico_w --with btclassic,btaudio --without ssh,sd
                                               any image, the way ./build.sh takes it
It runs ./build.sh (so the host suites run), then prints the file to flash with `rpc flash`, its size,
SHA-256 and the room left in the slot. A custom image is not offered by `update`; to publish one
it has to be a VARIANTS entry first, which is a decision about every later release.

WHERE THINGS COME FROM
----------------------
  version    os/kernel/kernel.h  (RPC_OS_MAJOR, RPC_OS_MINOR, RPC_OS_SUFFIX, RPC_OS_CODENAME):
             the number and label the NEXT release will carry
  build      the commit count at the time the images are built
  notes      the `## Unreleased` section of CHANGELOG.md
  boards     releases/boards.json (hand edited: which boards have run which build)

WHAT IT WRITES
--------------
  releases/latest.json     the manifest a device reads for `update check` (the rolling channel)
  releases/latest.json.sig its Ed25519 signature (SIGNING, below), in the same commit
  releases/images-<board>.json (and .sig) everything the release offers one board: its
                           standard image, every variant (VARIANTS) and the modules.
                           latest.json keeps only the standard images and LATEST_VARIANTS,
                           because firmware already released reads 4 KB of it at most
  releases/*.bin, *.uf2    the images that manifest points at; for an ESP32 board the .bin is
                           its app and *.factory.bin the whole image (ESP_BOARDS, below)
  releases/sys/<build>/<target>.json (and .sig), and <target>/<name>.app beside it
                           the system packages of this build (os/core/sysapps.h): commands of
                           the OS kept out of the firmware, one list per build and processor,
                           because a board fetches the ones of the build it RUNS. Never
                           overwritten by a later release
  releases/stable.json     a milestone only (no -beta/-rc label): the stable channel's
                           manifest and .sig, its images copied to releases/stable/
  releases/releases.json   the history the websites read (one entry per release)
  CHANGELOG.md             `## Unreleased` becomes a dated section; a new empty one is added
  out/release-<tag>/       versioned copies of the images and SHA256SUMS, uploaded to GitHub

A version is vMAJOR.MINOR.BUILD with its label: v2.0.640-beta. BUILD is the commit count, so
every release has a number no other release has, and the tag, the title and the device's comparison
all carry it. MINOR moves for a step in what the generation runs on or can do (v2.0 already
covers the four Picos and the ESP32-S3; Phylax D1 comes with v2.1) and MAJOR for a new
generation; `bump` does both. After a release candidate is cut, kernel.h counts the label on
(-rc, -rc2, ...), and after a milestone it goes back to -beta; that is committed. After a
beta nothing changes. A tag is
never moved or deleted by this tool. Releases v2.01-beta to v2.05-beta used the older vMAJOR.ITER
form and keep their tags.

SIGNING
-------
Firmware checks latest.json's signature before it installs anything from it
(os/core/relsig.cpp holds the public keys). The private key is never in a
repository: it is read from $RPC_SIGNING_KEY, or ~/.config/rpcortex/release-signing/primary.pem,
an Ed25519 key in PEM form (`openssl genpkey -algorithm ed25519`). Signing uses
the openssl command. A release without a key is refused, since every board that
checks would refuse it too. A dry run signs a scratch copy, so a missing or
wrong key shows up before --publish.

Only the standard library is needed, so it runs on a fresh checkout (plus the
openssl command, to sign).
"""

import argparse
import datetime
import hashlib
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
KERNEL_H = os.path.join(ROOT, "os", "kernel", "kernel.h")
CHANGELOG = os.path.join(ROOT, "CHANGELOG.md")
RELEASES = os.path.join(ROOT, "releases")
BOARDS = ("pico2_w", "pico_w", "pico2", "pico", "esp32s3")
# The boards flashed from a computer with esptool rather than through a BOOTSEL
# drive. Each has two images: <stem>.bin, the app alone, which is what an update
# writes and what latest.json's size and checksum cover (as a Pico's .bin), and
# <stem>.factory.bin, bootloader, partition table and app together for offset 0,
# which `rpc flash` writes (as a Pico's .uf2). Their system packages are built into
# the firmware (RPC_SYSAPPS_BUILTIN), so none are published for them.
ESP_BOARDS = ("esp32s3",)
# The processor each board's packages and images are for (PACKAGES.md).
ARCH = {"pico": "armv6m", "pico_w": "armv6m", "pico2": "armv8m", "pico2_w": "armv8m",
        "esp32s3": "xtensa"}


def board_arch(board):
    return ARCH[board]


def flash_kind(board):
    """What a computer writes to the board, as a release asset's kind."""
    return "factory" if board in ESP_BOARDS else "uf2"


def flash_ext(board):
    return ".factory.bin" if board in ESP_BOARDS else ".uf2"

# The custom images a release publishes beside the standard ones, by board: the
# variant's name (what the image carries inside it, tools/features.py) and the
# build.sh arguments that make it. A board running one is offered the same variant
# by `update`, and `update --variant <name>` moves a board onto one or back
# (`standard`). Each is another image to build, check and publish per release, so
# the list is kept short. Listed after the standard images everywhere, so anything
# that takes the first image for a board (the site's flasher) still gets the
# standard one.
VARIANTS = {
    # Bluetooth Classic beside SSH. Without the microSD driver since 2.0.863: with
    # it the image is 6 KB over the Pico W's 832 KB slot.
    # Without Bluetooth: 14 KB more heap on a board with 96 KB of it, for packages
    # and TLS (docs/FEATURES.md, "The variant matrix").
    "pico_w": {"btc-nosd": ["--with", "btclassic", "--without", "sd"],
               "nobt": ["--without", "bluetooth"]},
    # A Wi-Fi-only Pico 2 W: 19 KB more RAM and 138 KB less firmware. And the
    # display hub and drivers, in no standard image until Phylax D1 uses them: over
    # the partition beside everything else (measured at build 931), so in place of
    # the Bluetooth audio player, which `features add drivers` reaches as the
    # nearest published trade-off and says so.
    # And one without Bluetooth Classic (the audio player goes with it): BLE stays,
    # for Phylax D1's Bluetooth apps and the RPC Studio link, and the heap gets the
    # 5 KB Classic holds (measured, build 1112; the player's buffers are only
    # allocated while it plays) and 50 KB of flash back. Without it, `features remove btclassic` could
    # only offer `nobt`, which takes BLE too.
    "pico2_w": {"nobt": ["--without", "bluetooth"], "nobta-drv": ["--with", "drivers", "--without", "btaudio"],
                "nobtc": ["--without", "btclassic"]},
    # The Pico 2 has under 1 KB left with them beside everything else, so they come
    # in place of the add-on drivers (NFC, sub-GHz and the rest).
    "pico2": {"noperiph-drv": ["--with", "drivers", "--without", "peripherals"]},
    # The display hub and drivers on a Pico, in the room microSD leaves.
    "pico": {"nosd-drv": ["--with", "drivers", "--without", "sd"]},
}


# The variants that are also listed in latest.json. Firmware from before the
# per-board lists (images-<board>.json) reads only latest.json, and reads at most
# MANIFEST_MAX of it: a board running one of these must still be offered its own
# variant by `update` there. Every other variant is listed only in its board's list.
#
# Every RP2040 variant is here too: those boards do not read their own list (they
# change images from a computer, RPC_FEATURE_SWITCH=0), so `update` on one running a
# variant finds it only here.
LATEST_VARIANTS = {"pico_w": ("btc-nosd", "nobt"), "pico": ("nosd-drv",)}
# What firmware reads of latest.json (MANIFEST_MAX in os/shell/update_net.cpp,
# 4096 bytes less the terminator). A longer list is refused by every board already
# out there, so a release that would write one stops before writing anything.
MANIFEST_MAX = 4095
# And of a board's own list (IMAGES_MAX there).
IMAGES_MAX = 8191


def in_latest(board, variant):
    return not variant or variant in LATEST_VARIANTS.get(board, ())


def latest_entries(ota):
    """latest.json's entries: every standard image, and the LATEST_VARIANTS."""
    out = []
    for e in ota:
        b, _, var = e["name"].partition("-")
        if in_latest(b, var):
            out.append(e)
    return out


def images_manifest(board, ota, modules=()):
    """A board's own list: its standard image first, every variant published for it,
    then the modules it can install (kind "module"). The device (update_images in
    os/shell/update_net.cpp) reads the feature set of each image from its name."""
    pk = [e for e in ota if e["name"] == board] + \
         [e for e in ota if e["name"].startswith(board + "-")] + \
         [dict(m, kind="module") for m in modules]
    return {"name": "RPCortex images for %s" % board, "format": 2, "maintainer": "dash1101", "packages": pk}


# The processors packages are built for (PACKAGES.md), and the board whose build
# directory each is taken from. Every board of one processor builds them byte for
# byte the same; cut checks that.
SYS_TARGETS = {"armv6m": ("pico", "pico_w"), "armv8m": ("pico2_w", "pico2")}


def sys_app_path(board, target, name, root=None):
    """Where a board's build put one system package for `target`."""
    root = root or ROOT
    sub = () if target == "armv6m" else (target,)
    return os.path.join(root, "os", "build_%s" % board, "apps", *sub, name + ".app")


def sys_read_list(board, root=None):
    """(version, [names]) of the system packages a board's build made: the build
    directory's sysapps.txt (os/CMakeLists.txt writes it at configure)."""
    path = os.path.join(root or ROOT, "os", "build_%s" % board, "sysapps.txt")
    with open(path) as fh:
        lines = fh.read().split("\n")
    return lines[0].strip(), [n for n in lines[1].strip().split(";") if n]


def sys_url(ver, target, name):
    return RAW + "sys/%s/%s/%s.app" % (ver, target, name)


def sys_manifest(ver, target, apps):
    """One build's system packages for one processor, as firmware reads a list
    (update_system_run in os/shell/update_net.cpp): kind "system", every entry
    this build's version, each with its checksum. `apps` is [(name, bytes)]."""
    pk = [{"name": n, "ver": ver, "kind": "system", "arch": target, "author": "dash1101",
           "size": len(data), "sha256": hashlib.sha256(data).hexdigest(), "url": sys_url(ver, target, n)}
          for n, data in apps]
    return {"name": "RPCortex %s system packages (%s)" % (ver, target), "format": 2,
            "maintainer": "dash1101", "packages": pk}


def manifest_text(m):
    return json.dumps(m, indent=2)


def check_sizes(latest, lists, sys_lists=None):
    """What firmware in the field reads of latest.json, and new firmware of a board's
    list or a build's system packages. Anything over is refused by the boards, so it
    is refused here first."""
    problems = []
    for target, m in sorted((sys_lists or {}).items()):
        n = len(manifest_text(m).encode())
        if n > IMAGES_MAX:
            problems.append("sys/%s.json would be %d bytes; firmware reads at most %d" % (target, n, IMAGES_MAX))
    n = len(manifest_text(latest).encode())
    if n > MANIFEST_MAX:
        problems.append("latest.json would be %d bytes; firmware already released reads at most %d. "
                        "List the new variant in images-<board>.json only (LATEST_VARIANTS)." % (n, MANIFEST_MAX))
    for board, m in sorted(lists.items()):
        n = len(manifest_text(m).encode())
        if n > IMAGES_MAX:
            problems.append("images-%s.json would be %d bytes; firmware reads at most %d" % (board, n, IMAGES_MAX))
    return problems


def targets():
    """(board, variant) for everything a release publishes; "" is the standard image."""
    return [(b, "") for b in BOARDS] + [(b, v) for b in BOARDS for v in VARIANTS.get(b, {})]


def stable_manifest(ota, name="RPCortex stable releases"):
    """The stable channel's list: the same entries as latest.json (or a board's own
    list), each image pointing at its copy under releases/stable/."""
    pk = [dict(e, url=RAW + "stable/" + e["url"].rsplit("/", 1)[1]) for e in ota]
    return {"name": name, "format": 2, "maintainer": "dash1101", "packages": pk}


def release_assets(outdir, tag):
    """What goes on the GitHub release page. GitHub refuses a `.app` asset ("name has
    a file extension that is not allowed": it is a Mac application's), so the system
    packages go up in one zip; boards fetch them from releases/sys/ regardless."""
    import zipfile
    names = sorted(f for f in os.listdir(outdir) if f != "NOTES.md")
    apps = [f for f in names if f.endswith(".app")]
    files = [os.path.join(outdir, f) for f in names if not f.endswith(".app") and not f.endswith(".zip")]
    if apps:
        z = os.path.join(outdir, "rpcortex-%s-system-packages.zip" % tag)
        with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED) as zf:
            for f in apps:
                zf.write(os.path.join(outdir, f), f)
        files.append(z)
    return files


def published_files():
    """The image files a release keeps in releases/: every target's .bin, and the .uf2
    (an ESP32 board's .factory.bin) of those latest.json lists."""
    names = set()
    for b, v in targets():
        names.add(image_stem(b, v) + ".bin")
        if in_latest(b, v):
            names.add(image_stem(b, v) + flash_ext(b))
    return names


def stale_images(directory):
    """Images in `directory` that no current target produces: a variant renamed or
    dropped (pico_w-btc became pico_w-btc-nosd) would otherwise sit there for ever,
    looking published."""
    if not os.path.isdir(directory):
        return []
    keep = published_files()
    return sorted(os.path.join(directory, f) for f in os.listdir(directory)
                  if re.match(r"^rpcortex-v2-.*\.(bin|uf2)$", f) and f not in keep)


def image_stem(board, variant):
    return "rpcortex-v2-%s%s" % (board, "-" + variant if variant else "")


def image_files(board, variant, root=None):
    """[(kind, path)] of one built image in out/: the .bin, then what a computer
    flashes (the .uf2, or an ESP32 board's .factory.bin)."""
    stem = os.path.join(root or ROOT, "out", image_stem(board, variant))
    return [("bin", stem + ".bin"), (flash_kind(board), stem + flash_ext(board))]
RAW = "https://raw.githubusercontent.com/dash1101/RPCortex/main/releases/"
REPO_URL = "https://github.com/dash1101/RPCortex"
# The release-note categories, in the order a release shows them. RELEASING.md
# says what belongs in each. The names before v2.01-beta (Added, Known
# limitations) are still read, into New and Known issues, so an older section or
# a habit does not lose an entry.
SECTIONS = (("new", "New"), ("improved", "Improved"), ("fixed", "Fixed"),
            ("security", "Security"), ("changed", "Changed"), ("issues", "Known issues"))
ALIASES = {"added": "new", "known limitations": "issues", "improvements": "improved",
           "bug fixes": "fixed", "fixes": "fixed"}
# Everything except Known issues is something that shipped.
SHIPPED = ("new", "improved", "fixed", "security", "changed")


# --- the version -------------------------------------------------------------

def read_version(text=None):
    text = text if text is not None else open(KERNEL_H).read()

    def grab(name):
        m = re.search(r'#define\s+%s\s+"([^"]*)"' % name, text)
        if not m:
            raise SystemExit("kernel.h has no %s" % name)
        return m.group(1)
    return {"major": grab("RPC_OS_MAJOR"), "minor": grab("RPC_OS_MINOR"),
            "suffix": grab("RPC_OS_SUFFIX"), "codename": grab("RPC_OS_CODENAME")}


def display(v, build=None):
    """vMAJOR.MINOR.BUILD with its label: "v2.0.640-beta". Without a build, the line: "v2.0-beta"."""
    if build is None:
        return "v%s.%s%s" % (v["major"], v["minor"], v["suffix"])
    return "v%s.%s.%s%s" % (v["major"], v["minor"], build, v["suffix"])


def tag_for(v, build=None):
    """The tag is the version as written. Every release takes a new number, so it is unique."""
    return display(v, build)


def comparable(v, build):
    """What a device compares: MAJOR.MINOR.BUILD."""
    return "%s.%s.%s" % (v["major"], v["minor"], build)


def title_for(v, build):
    """A milestone carries its codename: 'RPCortex v2.0.990 "Vela II"'. A beta or rc does not."""
    if not v["suffix"]:
        return 'RPCortex %s "%s"' % (display(v, build), v["codename"])
    return "RPCortex %s" % display(v, build)


def bump(v, what, name=None):
    v = dict(v)
    if what == "minor":
        v["minor"] = str(int(v["minor"]) + 1)
    elif what == "major":
        if not name:
            raise SystemExit("a new major needs its codename: bump major \"Name\"")
        v["major"], v["minor"], v["codename"] = str(int(v["major"]) + 1), "0", name
    return v


# A release candidate's label: -rc, -rc2, ..., and -rcN.M for a patch on rcN
# (-rc2.1 is the first patch on rc2). A patch is still a pre-release, on the
# rolling channel only, and the candidate after it is rc N+1: -rc2.1 is
# followed by -rc3, never -rc2.2 by accident.
RC_LABEL = re.compile(r"^-rc(\d*)(?:\.(\d+))?$")


def rc_after(suffix):
    """The label of the release candidate that follows one labelled `suffix` ('' if it was not an rc)."""
    m = RC_LABEL.match(suffix or "")
    if not m:
        return "-rc"
    return "-rc%d" % ((int(m.group(1)) if m.group(1) else 1) + 1)


def rc_patch_after(suffix):
    """The label of a patch on the release candidate labelled `suffix`: -rc2 gives
    -rc2.1, -rc2.1 gives -rc2.2, plain -rc gives -rc1.1. None when `suffix` is not
    an rc (a patch is only ever on a candidate)."""
    m = RC_LABEL.match(suffix or "")
    if not m:
        return None
    n = int(m.group(1)) if m.group(1) else 1
    return "-rc%d.%d" % (n, (int(m.group(2)) if m.group(2) else 0) + 1)


def relabel(v, what, last_published=None):
    """What the next release is called. `last_published` is the label of the one before it, for counting rcs."""
    v = dict(v)
    if what == "beta":
        v["suffix"] = "-beta"
    elif what == "final":
        v["suffix"] = ""
    elif what == "rc":
        v["suffix"] = rc_after(last_published) if (last_published or "").startswith("-rc") else "-rc"
    elif what == "patch":
        p = rc_patch_after(last_published)
        if not p:
            raise SystemExit("a patch label (-rcN.M) is a patch on the last published release "
                             "candidate, and the last release was not one")
        v["suffix"] = p
    else:
        raise SystemExit("a label is beta, rc, patch or final")
    return v


def next_after(v):
    """The version to carry once `v` has been published. The build number moves on
    its own, so only the label changes: -rc becomes -rc2, and after a milestone (no
    label) the line goes back to -beta. Without that, the next cut would be another
    milestone by accident: on the stable channel, and "Latest" on GitHub. A
    milestone is only ever made on purpose, with `label final`."""
    n = dict(v)
    if (v["suffix"] or "").startswith("-rc"):
        n["suffix"] = rc_after(v["suffix"])
    elif not v["suffix"]:
        n["suffix"] = "-beta"
    return n


def write_version(v):
    s = open(KERNEL_H).read()
    for key, name in (("major", "RPC_OS_MAJOR"), ("minor", "RPC_OS_MINOR"),
                      ("suffix", "RPC_OS_SUFFIX"), ("codename", "RPC_OS_CODENAME")):
        s, n = re.subn(r'(#define\s+%s\s+")[^"]*(")' % name, r'\g<1>%s\g<2>' % v[key], s)
        if n != 1:
            raise SystemExit("could not rewrite %s" % name)
    open(KERNEL_H, "w").write(s)


# --- the changelog -----------------------------------------------------------

def parse_unreleased(text):
    """The Unreleased section as {summary, and one list per key in SECTIONS}."""
    m = re.search(r"^## Unreleased[ \t]*\n(.*?)(?=^## |\Z)", text, re.S | re.M)
    if not m:
        raise SystemExit("CHANGELOG.md has no '## Unreleased' section")
    body = m.group(1)
    out = {"summary": ""}
    for key, _ in SECTIONS:
        out[key] = []
    sm = re.search(r"^Summary:[ \t]*(.+)$", body, re.M)
    if sm:
        out["summary"] = sm.group(1).strip()
    heads = {label.lower(): key for key, label in SECTIONS}
    heads.update(ALIASES)
    cur = None
    for line in body.splitlines():
        h = re.match(r"^###\s+(.+?)\s*$", line)
        if h:
            cur = heads.get(h.group(1).lower())
            if cur is None:
                out.setdefault("_unknown_headings", []).append(h.group(1))
            continue
        b = re.match(r"^[-*]\s+(.*)$", line)
        if b and cur:
            out[cur].append(b.group(1).strip())
        elif cur and out[cur] and line.startswith("  ") and line.strip():
            out[cur][-1] += " " + line.strip()       # a wrapped bullet
    return out


def check_notes(notes):
    problems = []
    if not notes["summary"] or "[" in notes["summary"]:
        problems.append("Unreleased has no 'Summary:' line (one plain sentence, no placeholders)")
    if not any(notes[k] for k in SHIPPED):
        problems.append("Unreleased lists nothing under New, Improved, Fixed, Security or Changed")
    # A heading that is not one of the categories is not read at all, and its
    # entries would silently miss the release.
    stray = notes.get("_unknown_headings", [])
    if stray:
        problems.append("Unreleased has headings that are not categories: " + ", ".join(stray))
    # The notes describe what the OS does, not what the reader should do.
    addressed = [t for t in [notes["summary"]] + [i for k, _ in SECTIONS for i in notes[k]] if YOU.search(t)]
    if addressed:
        problems.append("Unreleased speaks to the reader ('you', 'your'); say what the OS does instead: "
                        + "; ".join(t[:60] for t in addressed[:3]))
    return problems


YOU = re.compile(r"\byou(?:r|rs|rself|'re|'ll|'ve|'d)?\b", re.I)


def roll_changelog(text, heading):
    """Turn Unreleased into a dated section and put a fresh, empty one above it."""
    m = re.search(r"^## Unreleased[ \t]*\n", text, re.M)
    fresh = "## Unreleased\n\nSummary: \n\n" + "".join("### %s\n\n" % label for _, label in SECTIONS)
    return text[:m.start()] + fresh + "## " + heading + "\n" + text[m.end():]


# What each part of a variant's name means, for the release page: what the image has
# or leaves out compared with the board's standard one.
SUFFIXES = (("nobt", "no Bluetooth at all: more memory for packages and TLS"),
            ("nobtc", "Bluetooth LE only: no Classic and no audio player, 5 KB more memory"),
            ("btc", "Bluetooth Classic (speaker audio) beside SSH"),
            ("nobta", "no Bluetooth audio player"),
            ("nosd", "no microSD driver"),
            ("noperiph", "no add-on drivers (NFC, iButton, sub-GHz, LoRa)"),
            ("drv", "the display hub and display drivers (`display`, `driver`)"))


def variant_trades(var):
    meaning = dict(SUFFIXES)
    return "; ".join(meaning.get(p, p) for p in var.split("-"))


def render_notes(entry, boards):
    """The GitHub release body."""
    n = entry["notes"]
    lines = [entry["summary"], ""]
    for key, label in SECTIONS:
        if not n[key]:
            continue
        if key == "issues":
            lines += ["<details><summary><b>Known issues</b> (%d)</summary>" % len(n[key]), ""] + \
                     ["- " + i for i in n[key]] + ["", "</details>", ""]
        else:
            lines += ["### " + label, ""] + ["- " + i for i in n[key]] + [""]
    status = {b["id"]: b for b in boards.get("boards", [])}
    lines += ["### Which file", "",
              "One image per board. On a Pico the `.uf2` is what goes on from a computer: hold BOOTSEL, "
              "plug the board in and copy the file onto the drive that appears, or `rpc flash` it with "
              "RPCortex Studio, which keeps the board's files. On an ESP32-S3 it is the `.factory.bin`, "
              "written at offset 0 by `rpc flash` (RPCortex Studio, through esptool) or by esptool; its "
              "files are kept too. The `.bin` of the same name is what `update` installs over the air, "
              "and what `update from-file` takes.", "",
              "| Board | Image | Size | Run on hardware |", "|---|---|---|---|"]
    for a in entry["assets"]:
        if a["kind"] not in ("uf2", "factory") or a.get("variant"):
            continue
        b = status.get(a["board"], {})
        ran = ("yes, build %s" % b["verified_build"]) if b.get("verified_build") else "not yet"
        lines.append("| %s | `%s` | %d KB | %s |" % (b.get("name", a["board"]), a["file"],
                                                    a["size"] // 1024, ran))
    variants = [a for a in entry["assets"] if a.get("variant") and a["kind"] in ("uf2", "bin")]
    seen, vrows = set(), []
    for a in variants:
        key = (a["board"], a["variant"])
        if key in seen:
            continue
        seen.add(key)
        stem = a["file"].rsplit(".", 1)[0]
        vrows.append("| %s | `%s` | %s |" % (status.get(a["board"], {}).get("name", a["board"]), stem,
                                             variant_trades(a["variant"])))
    if vrows:
        lines += ["", "<details><summary>Variants: the same release with a different set of features</summary>", "",
                  "A board running a variant is offered the same variant by `update`, and "
                  "`update --variant <name>` moves a board onto one or back (`standard`).", "",
                  "| Board | Image (.uf2 and .bin) | Compared with the standard image |", "|---|---|---|"] + vrows + \
                 ["", "The parts of a name: " + "; ".join("`%s` %s" % s for s in SUFFIXES) + ".", "", "</details>"]
    lines += ["", "### Upgrading", "",
              "- From a beta or release candidate: `sudo update install` on a Pico 2 W, a Pico 2 or a Pico "
              "(the Pico through the computer it is plugged into). A Pico W's filesystem is too small to "
              "hold an image, so it takes the `.uf2`, by BOOTSEL or `rpc flash`. An ESP32-S3 that ran a "
              "build from before it was published flashes the `.factory.bin` once; from then on, "
              "`sudo update install`.",
              "- From v2.00-beta to v2.05-beta: `sudo update online --force` once (those builds number "
              "themselves differently and see this one as older); after that, updates are offered as usual.",
              "- To get milestones only: `sudo update channel stable`. `update channel` shows which list a "
              "board follows; changing it installs nothing.",
              "- From v1 (MicroPython): v2 is a new firmware, flashed with the `.uf2` (the `.factory.bin` "
              "on an ESP32-S3). Copy anything worth "
              "keeping off the board first. `.rps` scripts carry over unchanged; v1's Python packages do not "
              "run on v2.",
              "", "### Checking the download", "",
              "`sha256sum -c SHA256SUMS --ignore-missing` checks whatever was downloaded beside it. "
              "`SHA256SUMS.sig` is its Ed25519 signature by the release key, the same key boards check "
              "`update` against.", ""]
    tail = "The full history is in the [changelog](%s/blob/main/CHANGELOG.md)." % REPO_URL
    if entry.get("previous") and entry.get("tag"):
        tail = "Full changelog: [%s...%s](%s/compare/%s...%s). %s" % (
            entry["previous"], entry["tag"], REPO_URL, entry["previous"], entry["tag"], tail)
    lines.append(tail)
    return "\n".join(lines) + "\n"


# --- the plumbing ------------------------------------------------------------

def sh(args, **kw):
    return subprocess.run(args, cwd=ROOT, check=True, text=True, **kw)


def out(args):
    return subprocess.check_output(args, cwd=ROOT, text=True).strip()


def build_number():
    return out(["git", "rev-list", "--count", "HEAD"])


def not_standard(board, path, expect="standard"):
    """Why the image at `path` cannot be published as `expect` for `board`, or None when it
    is. The variant is read out of the image itself (tools/features.py), so renaming a
    custom build does not get it through."""
    import features
    v = features.image_variant(features.image_bytes(path))
    shown = os.path.relpath(path, ROOT)
    how = " ".join(["./build.sh", board] + (VARIANTS.get(board, {}).get(expect, []) if expect != "standard" else []))
    if v is None:
        return ("%s carries no feature marker, so it was not built by this tree's build.sh; "
                "rebuild it with %s" % (shown, how))
    if v != expect:
        if expect == "standard":
            return ("%s is a custom image (%s). A release publishes the standard image for each "
                    "board and the variants VARIANTS lists; rebuild it with %s" % (shown, v, how))
        return "%s is the %s image, not %s; rebuild it with %s" % (shown, v, expect, how)
    return None


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def load_json(path, default):
    return json.load(open(path)) if os.path.exists(path) else default


def last_label(hist=None):
    """The label of the most recently published release ('' for a final, None if nothing is published)."""
    hist = hist if hist is not None else load_json(os.path.join(RELEASES, "releases.json"), {"releases": []})
    if not hist["releases"]:
        return None
    m = re.match(r"^v\d+\.\d+(?:\.\d+)?(-.*)?$", hist["releases"][0]["display"])
    return (m.group(1) or "") if m else ""


SIGNING_KEY = os.environ.get("RPC_SIGNING_KEY") or os.path.expanduser(
    "~/.config/rpcortex/release-signing/primary.pem")


def sign_file(path):
    """The signature file's text for `path`: 'ed25519 <key id> <base64>'.

    The key id is the first 8 hex digits of SHA-256 over the 32-byte public
    key, as os/core/relsig.cpp computes it. The signature is checked with the
    public key before it is returned, so a bad one is never published."""
    import base64
    import tempfile
    if not os.path.exists(SIGNING_KEY):
        raise SystemExit("no release signing key at %s (set RPC_SIGNING_KEY). Boards refuse "
                         "an unsigned release list, so nothing is published without one." % SIGNING_KEY)
    der = subprocess.run(["openssl", "pkey", "-in", SIGNING_KEY, "-pubout", "-outform", "DER"],
                         capture_output=True, check=True).stdout
    pub = der[-32:]
    if len(der) != 44 or not der.startswith(bytes.fromhex("302a300506032b6570032100")):
        raise SystemExit("%s is not an Ed25519 key" % SIGNING_KEY)
    kid = hashlib.sha256(pub).hexdigest()[:8]
    with tempfile.TemporaryDirectory() as tmp:
        sig = os.path.join(tmp, "sig")
        pubp = os.path.join(tmp, "pub.pem")
        subprocess.run(["openssl", "pkeyutl", "-sign", "-rawin", "-inkey", SIGNING_KEY,
                        "-in", path, "-out", sig], check=True)
        subprocess.run(["openssl", "pkey", "-in", SIGNING_KEY, "-pubout", "-out", pubp], check=True)
        ok = subprocess.run(["openssl", "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey", pubp,
                             "-in", path, "-sigfile", sig], capture_output=True)
        if ok.returncode != 0:
            raise SystemExit("the signature over %s did not verify; nothing published" % path)
        raw = open(sig, "rb").read()
    if len(raw) != 64:
        raise SystemExit("openssl gave a %d-byte signature, not 64" % len(raw))
    return "ed25519 %s %s\n" % (kid, base64.b64encode(raw).decode())


def gather_images(v, build, root=None, lenient=False):
    """(assets, ota) for every target built in out/: the GitHub release's files and
    latest.json's entries. Each image must carry this version and build and be the
    variant it is published as. `lenient` (a dry run before anything is built) skips
    what is missing or stale instead of stopping."""
    root = root or ROOT
    want = comparable(v, build).encode()
    tag = tag_for(v, build)
    assets, ota = [], []
    for b, var in targets():
        files = image_files(b, var, root)
        binp = files[0][1]
        if not all(os.path.exists(p) for _, p in files):
            if lenient:
                continue
            raise SystemExit("out/ has no image %s" % image_stem(b, var))
        data = open(binp, "rb").read()
        if want not in data:
            if lenient:
                continue
            raise SystemExit("out/%s.bin was not built as %s; rebuild it" % (image_stem(b, var), want.decode()))
        # And the image must be the STANDARD one, whatever its file is called: a
        # custom build (built without Bluetooth, with the development packages,
        # for the emulator) carries its variant inside it, and a release publishes
        # one image per board for everybody.
        bad = None
        for _, path in files:
            bad = bad or not_standard(b, path, var or "standard")
        if bad:
            if lenient:
                continue
            raise SystemExit(bad)
        for kind, path in files:
            ext = ".bin" if kind == "bin" else flash_ext(b)
            name = "rpcortex-%s-%s%s%s" % (tag, b, "-" + var if var else "", ext)
            asset = {"board": b, "kind": kind, "file": name,
                     "size": os.path.getsize(path), "sha256": sha256(path),
                     "url": "%s/releases/download/%s/%s" % (REPO_URL, tag, name), "_src": path}
            if var:
                asset["variant"] = var
            assets.append(asset)
        # A variant's entry is "<board>-<variant>": what `update` looks for on a board
        # running that variant, and never what a standard board's lookup matches.
        ota.append({"name": b + ("-" + var if var else ""), "ver": comparable(v, build),
                    # display(), not title_for(): a milestone's title already carries the
                    # codename, and the entry read 'v2.0.1091 "Vela II" Vela II'.
                    "desc": "RPCortex %s %s for %s%s" % (display(v, build), v["codename"], b,
                                                         " (%s)" % var if var else ""),
                    "author": "dash1101", "arch": board_arch(b),
                    "size": len(data), "sha256": hashlib.sha256(data).hexdigest(),
                    "url": RAW + image_stem(b, var) + ".bin"})
    return assets, ota


def esp_idf_found():
    """Where build.sh will find ESP-IDF (its rules: idf.py on the path, $IDF_PATH,
    $HOME/esp/esp-idf), or None."""
    import shutil
    if shutil.which("idf.py"):
        return "the path (idf.py)"
    for d in (os.environ.get("IDF_PATH"), os.path.join(os.path.expanduser("~"), "esp", "esp-idf")):
        if d and os.path.exists(os.path.join(d, "export.sh")):
            return d
    return None


def plan(msg, dry):
    print(("  would: " if dry else "  doing: ") + msg)

# --- the package catalogue every image ships (os/tools_stock_index.py) ---------

PKG_REPO = os.path.join(ROOT, "..", "RPCortex-repo")


def catalogue_fetch(dry):
    """Fetch the package repository beside this one, so the images are built with
    the catalogue it has PUBLISHED now, not as of whenever it was last fetched.
    A missing checkout is a refusal: the images would ship the tracked fallback."""
    if not os.path.isdir(os.path.join(PKG_REPO, ".git")):
        return ["the package repository is not checked out beside this one (../RPCortex-repo); "
                "the images would ship os/stock_index.json, which is older than what is published"]
    plan("fetch ../RPCortex-repo, so the images ship its latest published package list", dry)
    try:
        subprocess.run(["git", "-C", PKG_REPO, "fetch", "-q", "origin", "main"], check=True,
                       timeout=120, capture_output=True)
    except (OSError, subprocess.SubprocessError) as e:
        return ["could not fetch ../RPCortex-repo (%s)" % e]
    return []


def image_build_dir(board, variant):
    if board in ESP_BOARDS:
        return os.path.join(ROOT, "os", "build_%s" % board, "esp-idf", "main")
    return os.path.join(ROOT, "os", "build_%s%s" % (board, "-" + variant if variant else ""))


def catalogue_stale(boards):
    """The images whose shipped package list is not the one published now."""
    sys.path.insert(0, os.path.join(ROOT, "os"))
    import tempfile
    stale = []
    want = {}
    for b, v in boards:
        got = os.path.join(image_build_dir(b, v), "stock_index.json")
        if not os.path.exists(got):
            continue                                   # an image that ships none (Pico, Pico W)
        arch = ARCH[b]
        if arch not in want:
            with tempfile.TemporaryDirectory() as t:
                dst = os.path.join(t, "i.json")
                subprocess.run([sys.executable, os.path.join(ROOT, "os", "tools_stock_index.py"), PKG_REPO,
                                os.path.join(ROOT, "os", "stock_index.json"), dst, arch],
                               check=True, capture_output=True)
                want[arch] = open(dst, "rb").read()
        if open(got, "rb").read() != want[arch]:
            stale.append(image_stem(b, v))
    return stale



# --- commands ----------------------------------------------------------------

def cmd_status(_a):
    v = read_version()
    build = build_number()
    notes = parse_unreleased(open(CHANGELOG).read())
    print("version   %s   codename %s   build %s (the commit count now)" % (display(v, build), v["codename"], build))
    print("tag       %s   (the next release; the last published was %s)" % (
        tag_for(v, build), (load_json(os.path.join(RELEASES, "releases.json"), {"releases": []})["releases"] or [{"display": "none"}])[0]["display"]))
    print("device    compares %s" % comparable(v, build))
    print("notes     " + ", ".join("%d %s" % (len(notes[k]), label.lower()) for k, label in SECTIONS))
    for p in check_notes(notes):
        print("          not ready: " + p)
    for p in check_notes(notes):
        print("  ! " + p)
    hist = load_json(os.path.join(RELEASES, "releases.json"), {"releases": []})
    if hist["releases"]:
        last = hist["releases"][0]
        print("last      %s (build %s, %s)" % (last["display"], last["build"], last["date"]))
    boards = load_json(os.path.join(RELEASES, "boards.json"), {"boards": []})
    for b in boards["boards"]:
        print("board     %-8s %s" % (b["id"], b["status"] + (" at build %s" % b["verified_build"]
                                                              if b.get("verified_build") else "")))


def cmd_notes(_a):
    v = read_version()
    notes = parse_unreleased(open(CHANGELOG).read())
    entry = {"summary": notes["summary"], "notes": notes,
             "assets": [{"kind": flash_kind(b), "board": b, "size": 0,
                         "file": "rpcortex-%s-%s%s" % (tag_for(v, "N"), b, flash_ext(b))} for b in BOARDS]}
    print(render_notes(entry, load_json(os.path.join(RELEASES, "boards.json"), {})))


def cmd_bump(a):
    v = read_version()
    nv = bump(v, a.what, a.name)
    print("%s -> %s  (%s)" % (display(v), display(nv), nv["codename"]))
    if a.what == "major" and not a.yes:
        print("dry run; add --yes to write kernel.h")
        return
    write_version(nv)
    print("kernel.h updated. Review it, then commit.")


def cmd_label(a):
    v = read_version()
    nv = relabel(v, a.what, last_label())
    print("%s -> %s" % (display(v), display(nv)))
    write_version(nv)
    print("kernel.h updated. Review it, then commit.")


def cmd_cut(a):
    dry = not a.publish
    v = read_version()
    text = open(CHANGELOG).read()
    notes = parse_unreleased(text)
    problems = check_notes(notes)
    if problems:
        raise SystemExit("not ready:\n  " + "\n  ".join(problems))

    if out(["git", "status", "--porcelain", "--untracked-files=no"]):
        raise SystemExit("the working tree has uncommitted changes; commit them first so the "
                         "images are built from a commit")
    if out(["git", "rev-parse", "--abbrev-ref", "HEAD"]) != "main":
        raise SystemExit("releases are cut from main")

    build = build_number()                       # the count the images are built at
    commit = out(["git", "rev-parse", "HEAD"])
    tag = tag_for(v, build)
    title = title_for(v, build)
    date = datetime.date.today().isoformat()
    print("%s\n  tag %s   build %s   commit %s\n  device compares %s\n" %
          (title, tag, build, commit[:8], comparable(v, build)))
    if out(["git", "tag", "--list", tag]):
        raise SystemExit("tag %s already exists; a tag is never moved" % tag)
    hist0 = load_json(os.path.join(RELEASES, "releases.json"), {"releases": []})
    if any(r["display"] == display(v, build) for r in hist0["releases"]):
        raise SystemExit("%s is already in releases.json; commit something first" % display(v, build))

    # 0. every board ran this build's pretest (releases/boards.json, tools/boards.py
    # pretest --all --record). A dry run says what is missing; --publish stops on it.
    missing = pretest_record(build)
    if missing:
        if not dry:
            raise SystemExit("not ready: the pretest record does not match build %s:\n  %s\n"
                             "Flash and pretest every board (tools/boards.py pretest --all --flash --record), "
                             "commit releases/boards.json, then cut." % (build, "\n  ".join(missing)))
        print("  would REFUSE --publish: the pretest record does not match build %s:\n    %s" %
              (build, "\n    ".join(missing)))
    else:
        plan("pretest record: every board passed on build %s, or on a build whose source the images share" % build, dry)

    # 1. images, through the same code as ./check: every image a release publishes,
    # several at once, then the host suites once (they prove the source, which is
    # the same for every image).
    # The ESP32 board is built with ESP-IDF (build.sh esp32s3): found before the
    # Pico builds have taken their half hour, not after.
    if any(b in ESP_BOARDS for b, _ in targets()) and not a.skip_build:
        idf = esp_idf_found()
        if not idf:
            raise SystemExit("ESP-IDF was not found (idf.py on the path, $IDF_PATH, or $HOME/esp/esp-idf), "
                             "and the release builds the ESP32-S3 with it. Source its export.sh first.")
        plan("build the ESP32-S3 with ESP-IDF from %s" % idf, dry)
    problems = catalogue_fetch(dry)
    if problems:
        if not dry:
            raise SystemExit("not ready:\n  " + "\n  ".join(problems))
        print("  would REFUSE --publish: " + "; ".join(problems))
    if a.skip_build:
        plan("use the images already in out/ (they must be for build %s)" % build, dry)
    else:
        plan("tools/check.py: the %d images (%s), the host suites, the room table" % (
            len(targets()), ", ".join(image_stem(b, v)[len("rpcortex-v2-"):] for b, v in targets())), dry)
        if not dry:
            import check
            if not check.check(targets(), host=True, jobs=a.jobs, idf=check.find_idf(), require_esp32=True):
                raise SystemExit("the check failed (above); nothing was published")

    # 1b. the package list each image ships is the one published now: an image
    # built before the last package release would send its board to `pkg update`.
    stale = catalogue_stale(targets())
    if stale:
        msg = ("these images ship an older package list than ../RPCortex-repo publishes; "
               "rebuild them: " + ", ".join(stale))
        if not dry:
            raise SystemExit("not ready: " + msg)
        print("  would REFUSE --publish: " + msg)
    else:
        plan("every image ships the package list published now", dry)

    # 2. the images must be this version and build
    assets, ota = gather_images(v, build, lenient=dry and not a.skip_build)
    outdir = os.path.join(ROOT, "out", "release-" + tag)
    latest_ota = latest_entries(ota)
    lists = {b: images_manifest(b, ota) for b in BOARDS}

    # 2b. the system packages (os/core/sysapps.h): this build's, per processor, from
    # the build directories the images were just made in.
    sys_ver = comparable(v, build)
    sys_apps = {}
    for target, boards in SYS_TARGETS.items():
        got = None
        for b in boards:
            try:
                ver, names = sys_read_list(b)
            except OSError:
                continue
            if ver != sys_ver:
                if dry and not a.skip_build:
                    continue
                raise SystemExit("os/build_%s made the system packages of %s, not %s; rebuild it" % (b, ver, sys_ver))
            apps = []
            for n in names:
                path = sys_app_path(b, target, n)
                if not os.path.exists(path):
                    raise SystemExit("os/build_%s has no %s build of the system package %s" % (b, target, n))
                apps.append((n, open(path, "rb").read()))
            if got is None:
                got = apps
            elif got != apps:
                raise SystemExit("the %s system packages built for %s differ from %s's" % (target, b, boards[0]))
        if got is not None:
            sys_apps[target] = got
        elif not (dry and not a.skip_build):
            raise SystemExit("no build made the %s system packages" % target)
    sys_lists = {t: sys_manifest(sys_ver, t, apps) for t, apps in sys_apps.items()}

    problems = check_sizes({"name": "RPCortex releases", "format": 2, "maintainer": "dash1101",
                            "packages": latest_ota}, lists, sys_lists)
    if problems:
        raise SystemExit("not ready:\n  " + "\n  ".join(problems))
    plan("write releases/latest.json and the %d images it points at" % len(latest_ota), dry)
    plan("sign releases/latest.json (key %s)" % SIGNING_KEY, dry)
    for b in BOARDS:
        plan("write and sign releases/images-%s.json: %s" %
             (b, ", ".join(e["name"] for e in lists[b]["packages"])), dry)
    for target in sorted(sys_lists):
        plan("write and sign releases/sys/%s/%s.json: %s" %
             (sys_ver, target, ", ".join("%s (%d B)" % (e["name"], e["size"]) for e in sys_lists[target]["packages"])), dry)
    milestone = not v["suffix"]
    if milestone:
        plan("a milestone: also releases/stable.json, signed, and its images in releases/stable/", dry)
    plan("write out/release-%s/ with versioned names and SHA256SUMS" % tag, dry)
    stale = stale_images(RELEASES) + stale_images(os.path.join(RELEASES, "stable"))
    if stale:
        plan("remove images no target produces any more: %s" % ", ".join(os.path.relpath(p, ROOT) for p in stale), dry)

    entry = {"tag": tag, "display": display(v, build), "version": "%s.%s" % (v["major"], v["minor"]),
             "build": int(build), "commit": commit, "codename": v["codename"], "date": date,
             "prerelease": bool(v["suffix"]), "stable": not v["suffix"], "title": title, "summary": notes["summary"],
             "notes": {k: notes[k] for k, _ in SECTIONS},
             "assets": [{k: x[k] for k in x if k != "_src"} for x in assets],
             "url": "%s/releases/tag/%s" % (REPO_URL, tag)}
    if hist0["releases"]:
        entry["previous"] = hist0["releases"][0]["tag"]
    boards = load_json(os.path.join(RELEASES, "boards.json"), {"boards": []})
    body = render_notes(entry, boards)

    # 3. files
    hist_path = os.path.join(RELEASES, "releases.json")
    hist = load_json(hist_path, {"schema": 1, "releases": []})
    hist["releases"] = [r for r in hist["releases"] if r["tag"] != tag]
    hist["releases"].insert(0, entry)
    heading = "%s, %s" % (display(v, build), date)
    plan("CHANGELOG.md: Unreleased becomes '## %s'" % heading, dry)
    plan("releases/releases.json: add %s (the sites read this)" % tag, dry)

    if dry:
        # Sign a scratch copy now, so a missing or wrong key is found here
        # rather than half way through a publish.
        import tempfile
        with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as t:
            json.dump({"packages": ota}, t, indent=2)
        try:
            line = sign_file(t.name)
            print("  signing works: %s" % line.split()[1])
        finally:
            os.remove(t.name)
        print("\n--- release notes ---\n" + body)
        print("dry run: nothing was changed. Add --publish to do it.")
        return

    os.makedirs(outdir, exist_ok=True)
    sums = []
    for x in assets:
        dst = os.path.join(outdir, x["file"])
        open(dst, "wb").write(open(x["_src"], "rb").read())
        sums.append("%s  %s" % (x["sha256"], x["file"]))
    # The system packages on the GitHub release too, for a computer to install
    # from (rpc install), with their checksums in SHA256SUMS.
    for target, apps in sorted(sys_apps.items()):
        for n, data in apps:
            name = "rpcortex-%s-sys-%s-%s.app" % (tag, target, n)
            open(os.path.join(outdir, name), "wb").write(data)
            sums.append("%s  %s" % (hashlib.sha256(data).hexdigest(), name))
    open(os.path.join(outdir, "SHA256SUMS"), "w").write("\n".join(sums) + "\n")
    open(os.path.join(outdir, "SHA256SUMS.sig"), "w").write(sign_file(os.path.join(outdir, "SHA256SUMS")))
    for b, var in targets():
        # A variant only in its board's list is downloaded over the air as its .bin;
        # its .uf2 is on the GitHub release, not in the repository, which every
        # release would otherwise grow by another megabyte or two.
        for ext in (".bin", flash_ext(b)) if in_latest(b, var) else (".bin",):
            src = os.path.join(ROOT, "out", image_stem(b, var) + ext)
            if os.path.exists(src):
                open(os.path.join(RELEASES, image_stem(b, var) + ext), "wb").write(open(src, "rb").read())
    for p in stale:
        os.remove(p)
    latest = os.path.join(RELEASES, "latest.json")
    open(latest, "w").write(manifest_text({"name": "RPCortex releases", "format": 2,
                                           "maintainer": "dash1101", "packages": latest_ota}))
    # The exact bytes just written are what is signed, and what a board fetches.
    open(latest + ".sig", "w").write(sign_file(latest))
    for b in BOARDS:
        path = os.path.join(RELEASES, "images-%s.json" % b)
        open(path, "w").write(manifest_text(lists[b]))
        open(path + ".sig", "w").write(sign_file(path))
    # Each build's own directory, never overwritten: a board on this build fetches
    # these after later releases have come and gone.
    for target, apps in sorted(sys_apps.items()):
        d = os.path.join(RELEASES, "sys", sys_ver)
        os.makedirs(os.path.join(d, target), exist_ok=True)
        for n, data in apps:
            open(os.path.join(d, target, n + ".app"), "wb").write(data)
        path = os.path.join(d, target + ".json")
        open(path, "w").write(manifest_text(sys_lists[target]))
        open(path + ".sig", "w").write(sign_file(path))
    if milestone:
        # The stable channel's list. Its images are copies under stable/, because
        # the next beta overwrites the ones beside latest.json.
        sdir = os.path.join(RELEASES, "stable")
        os.makedirs(sdir, exist_ok=True)
        for b, var in targets():
            for ext in (".bin", flash_ext(b)):
                src = os.path.join(RELEASES, image_stem(b, var) + ext)
                if os.path.exists(src):
                    open(os.path.join(sdir, os.path.basename(src)), "wb").write(open(src, "rb").read())
        stable = os.path.join(RELEASES, "stable.json")
        open(stable, "w").write(manifest_text(stable_manifest(latest_ota)))
        open(stable + ".sig", "w").write(sign_file(stable))
        for b in BOARDS:
            path = os.path.join(sdir, "images-%s.json" % b)
            open(path, "w").write(manifest_text(stable_manifest(lists[b]["packages"], lists[b]["name"])))
            open(path + ".sig", "w").write(sign_file(path))
    json.dump(hist, open(hist_path, "w"), indent=2, ensure_ascii=False)
    open(os.path.join(outdir, "NOTES.md"), "w").write(body)
    open(CHANGELOG, "w").write(roll_changelog(text, heading))

    # 4. publish
    sh(["git", "add", "CHANGELOG.md", "releases"])
    sh(["git", "commit", "-q", "-m", "release: %s" % title])
    sh(["git", "tag", tag])
    sh(["git", "push", "origin", "main"])
    sh(["git", "push", "origin", tag])
    gh = ["gh", "release", "create", tag, "--title", title, "--notes-file", os.path.join(outdir, "NOTES.md")]
    # Only a milestone is "Latest" on GitHub; a beta or rc is a pre-release and says
    # so, so that it never takes Latest from the stable release before it.
    if v["suffix"]:
        gh += ["--prerelease", "--latest=false"]
    else:
        gh.append("--latest")
    files = release_assets(outdir, tag)
    sh(gh + files)
    print("\npublished %s\n%s" % (tag, entry["url"]))

    # the next release carries the next number
    # The build number moves by itself, so kernel.h changes only when a release
    # candidate's count does (-rc to -rc2). Nothing to commit otherwise.
    nxt = next_after(v)
    if nxt != v:
        write_version(nxt)
        sh(["git", "add", KERNEL_H])
        sh(["git", "commit", "-q", "-m", "version: the next release is %s" % display(nxt)])
        sh(["git", "push", "origin", "main"])
        print("kernel.h is now %s" % display(nxt))


# --- the pretest record and the stable criteria ---------------------------------

# What may change between the build the boards were pretested on and the build that
# is cut without the images being different: releases/ (the record itself, and the
# files an earlier cut wrote), documents, CI, the host suites and the host tools
# no build runs.
# Anything else is taken to reach an image.
HOST_ONLY_TOOLS = ("release.py", "pretest.py", "soak.py", "boards.py", "check.py", "worktree.sh",
                   "devsmoke.py", "benchmark.py", "bench.py", "heaptrace.py", "putfile.py", "rpc-push.sh",
                   "size-guard.py", "size-report.py", "size-baseline.json")


def not_in_image(path):
    if path.startswith(("releases/", "docs/", ".github/", "os/host/", "emu/")) or path.endswith(".md") \
            or path in ("check", "LICENSE"):
        return True
    d, _, f = path.rpartition("/")
    return d == "tools" and (f in HOST_ONLY_TOOLS or (f.startswith("test_") and f.endswith(".py")))


def commit_of_build(build, head_build=None):
    """The commit this branch was at when its count was `build`; None if there is none.
    With merges the count is not the distance back, so the first-parent line is
    walked, each commit's count read, until it reaches `build`."""
    build = int(build)
    try:
        for sha in out(["git", "rev-list", "--first-parent", "--max-count=500", "HEAD"]).split():
            n = int(out(["git", "rev-list", "--count", sha]))
            if n == build:
                return sha
            if n < build:
                return None
    except subprocess.CalledProcessError:
        pass
    return None


def pretest_record(build, boards=None, changed=None):
    """Why releases/boards.json does not show every board passing pretest on `build`:
    [] when it does. A board verified on an earlier build counts when everything
    changed since then is outside the images (the record's own commit, notes, docs).
    `changed(vbuild)` gives the paths changed since a build (git, by default)."""
    boards = boards if boards is not None else load_json(os.path.join(RELEASES, "boards.json"), {"boards": []})
    if changed is None:
        def changed(vb):
            sha = commit_of_build(vb, build)
            if not sha:
                return None
            return [p for p in out(["git", "diff", "--name-only", sha, "HEAD"]).splitlines() if p]
    by_id = {b["id"]: b for b in boards.get("boards", [])}
    problems = []
    for name in BOARDS:
        b = by_id.get(name)
        vb = (b or {}).get("verified_build")
        if not b or b.get("status") != "verified" or not vb:
            problems.append("%s: not verified in releases/boards.json" % name)
            continue
        if int(vb) == int(build):
            continue
        if int(vb) > int(build):
            problems.append("%s: verified on build %s, later than this one (%s)" % (name, vb, build))
            continue
        paths = changed(int(vb))
        if paths is None:
            problems.append("%s: verified on build %s, and that build's commit is not on this branch" % (name, vb))
            continue
        inside = [p for p in paths if not not_in_image(p)]
        if inside:
            problems.append("%s: verified on build %s; since then %s changed" % (
                name, vb, ", ".join(inside[:3]) + (" and %d more" % (len(inside) - 3) if len(inside) > 3 else "")))
    return problems


RELEASING = os.path.join(ROOT, "RELEASING.md")


def criteria_rows(text):
    """The rows of RELEASING.md's "Before v2.0 goes stable" table: (number, what, how, status)."""
    m = re.search(r"^## Before v2\.0 goes stable\s*\n(.*?)(?=^## )", text, re.S | re.M)
    if not m:
        raise SystemExit("RELEASING.md has no 'Before v2.0 goes stable' section")
    rows = []
    for line in m.group(1).splitlines():
        cells = line.split("|")
        if len(cells) >= 6 and cells[1].strip().isdigit():
            rows.append((int(cells[1].strip()), cells[2].strip(), cells[3].strip(), "|".join(cells[4:-1]).strip()))
    return rows


def machine_checks(build, record, notes, boards=None, changed=None):
    """{criterion number: (passed, what was seen)} for the ones a program can check."""
    res = {}
    commit = out(["git", "rev-parse", "HEAD"]) if record is not None else None
    fresh = record and record.get("commit") == commit and not record.get("dirty")
    why_stale = ("no ./check record" if not record else
                 "the ./check record is for %s, not this commit" % record.get("commit", "?")[:8]
                 if record.get("commit") != commit else "the ./check record is from a tree with changes")
    h = (record or {}).get("host") if fresh else None
    if not h:
        res[1] = (False, why_stale if not fresh else "no host-suite run recorded for this commit (./check)")
    else:
        res[1] = (bool(h.get("ok")), "%d passed, %d failed, %d skipped%s on this commit (one run; the item asks "
                  "for three)" % (h.get("passed", 0), h.get("failed", 0), h.get("skipped", 0),
                                 ", not run: " + " ".join(h["not_run"]) if h.get("not_run") else ""))
    if not fresh:
        res[2] = (False, why_stale)
    else:
        imgs = record.get("images", {})
        want = [image_stem(b, v)[len("rpcortex-v2-"):] for b, v in targets()]
        missing = [n for n in want if n not in imgs]
        bad = [n for n in want if n in imgs and not imgs[n].get("ok")]
        room = ", ".join("%s %s KB" % (n, imgs[n]["left_kb"]) for n in want if "left_kb" in imgs.get(n, {}))
        if missing:
            res[2] = (False, "not built on this commit: %s (./check)" % ", ".join(missing))
        else:
            res[2] = (not bad, ("FAILED: %s; " % ", ".join(bad) if bad else "") + "left: " + room)
    missing = pretest_record(build, boards, changed)
    res[3] = (not missing, "every board on build %s" % build if not missing else "; ".join(missing))
    res[10] = (bool(notes.get("issues")), "%d Known issues lines under Unreleased" % len(notes.get("issues", []))
               if notes.get("issues") else "Unreleased has no Known issues lines")
    return res


# Named custom images, for `release.py image`: board, build.sh's --with and --without, and what
# the image is for. Not variants: nothing here is published or offered by `update`.
IMAGES = {
    "media-player": ("pico_w", "btclassic,btaudio,drivers,bigslot", "blelink",
                     "Bluetooth audio, the display hub, microSD and SSH on a Pico W, in the big "
                     "slot: updated with rpc flash only"),
    "media-player-ota": ("pico_w", "btclassic,btaudio,drivers", "ssh,blelink",
                         "audio, display hub and microSD without SSH, in the normal slot (1 KB left), "
                         "so it can still update itself from a file"),
}


def _csv(text):
    return [x.strip() for x in (text or "").split(",") if x.strip()]


def cmd_image(a):
    """Build one custom image with ./build.sh and say where it is. Publishes nothing."""
    sys.path.insert(0, HERE)
    import features as F
    if not a.what:
        print("Presets (tools/release.py image <name>):")
        for n, (board, w, wo, why) in sorted(IMAGES.items()):
            print("  %-18s %s: %s" % (n, board, why))
        print("Or any image: tools/release.py image <board> --with a,b --without c,d")
        return 0
    if a.what in IMAGES:
        board, w, wo, _why = IMAGES[a.what]
        with_, without = _csv(w) + _csv(a.with_), _csv(wo) + _csv(a.without)
        without = [x for x in without if x not in _csv(a.with_)]
    else:
        board, with_, without = a.what, _csv(a.with_), _csv(a.without)
    try:
        chosen, notes = F.resolve(board, with_, without)
    except F.FeatureError as e:
        print("release.py image: %s" % e, file=sys.stderr)
        return 1
    for n in notes:
        print("  note: " + n)
    cmd = ["./build.sh", board]
    if with_:
        cmd += ["--with", ",".join(with_)]
    if without:
        cmd += ["--without", ",".join(without)]
    print("Building: " + " ".join(cmd))
    if subprocess.call(cmd, cwd=ROOT) != 0:
        print("release.py image: the build failed (or the image is over its slot); see above.", file=sys.stderr)
        return 1
    tag = F.variant(board, chosen)
    name = "rpcortex-v2-%s%s" % (board, ("-" + tag) if tag else "")
    out = os.path.join(ROOT, "out")
    for ext in (".uf2", ".bin"):
        path = os.path.join(out, name + ext)
        if os.path.exists(path):
            data = open(path, "rb").read()
            print("  %-48s %7d KB  sha256 %s" % (os.path.relpath(path, ROOT), len(data) // 1024,
                                                hashlib.sha256(data).hexdigest()[:16] + "..."))
    uf2 = os.path.join(out, name + ".uf2")
    print("\nNot published. Put it on a board with:  rpc flash %s" % (uf2 if os.path.exists(uf2) else name))
    return 0


def cmd_criteria(_a):
    import check
    build = build_number()
    rows = criteria_rows(open(RELEASING).read())
    got = machine_checks(build, check.load_record(), parse_unreleased(open(CHANGELOG).read()))
    print("RELEASING.md, Before v2.0 goes stable: build %s\n" % build)
    for n, what, how, status in rows:
        what = re.sub(r"\s+", " ", what)
        if n in got:
            ok, seen = got[n]
            print("  [%s] %2d  %s\n          %s" % ("x" if ok else "!", n, what, seen))
        else:
            print("  [ ] %2d  %s\n          by hand: %s" % (n, what, how))
    passed = all(ok for ok, _ in got.values())
    print("\n[x] checked and holds   [!] checked and does not   [ ] by hand (RELEASING.md says how)")
    return 0 if passed else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("status").set_defaults(fn=cmd_status)
    sub.add_parser("notes").set_defaults(fn=cmd_notes)
    c = sub.add_parser("cut")
    c.add_argument("--publish", action="store_true", help="really do it (default: a dry run)")
    c.add_argument("--skip-build", action="store_true", help="use the images already in out/")
    c.add_argument("--jobs", type=int, default=3, help="images built at once (default 3)")
    c.set_defaults(fn=cmd_cut)
    im = sub.add_parser("image", help="build one custom image and stop (nothing is published)")
    im.add_argument("what", nargs="?", help="a preset (media-player) or a board (pico_w); none lists the presets")
    im.add_argument("--with", dest="with_", default="", help="features to add, comma separated")
    im.add_argument("--without", default="", help="features to leave out, comma separated")
    im.set_defaults(fn=cmd_image)
    sub.add_parser("criteria", help="RELEASING.md's stable criteria, with the checkable ones checked"
                   ).set_defaults(fn=cmd_criteria)
    b = sub.add_parser("bump")
    b.add_argument("what", choices=("minor", "major"))
    b.add_argument("name", nargs="?", help="the codename, for a new major")
    b.add_argument("--yes", action="store_true")
    b.set_defaults(fn=cmd_bump)
    lb = sub.add_parser("label")
    lb.add_argument("what", choices=("beta", "rc", "patch", "final"))
    lb.set_defaults(fn=cmd_label)
    a = ap.parse_args()
    sys.exit(a.fn(a) or 0)


if __name__ == "__main__":
    main()
