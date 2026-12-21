#!/usr/bin/env python3
"""What an RPCortex v2 image can be built with or without.

    tools/features.py list                    every feature, the boards that can have it,
                                              and what leaving it out saves on each
    tools/features.py resolve BOARD [--with a,b] [--without c,d]
                                              shell assignments build.sh evaluates
    tools/features.py cmake BOARD OUT [name=ON|OFF ...]
                                              the settings os/CMakeLists.txt includes
    tools/features.py measure [BOARD ...]     build each variant and record its size in
                                              tools/feature-sizes.json (half an hour);
                                              --no-build records the images already built

ONE TABLE, HERE. build.sh, os/CMakeLists.txt, tools/buildconf.py and tools/release.py all
read it, so a feature's name, its boards and its default cannot disagree between them. A
second copy in CMake would be the drift build.sh's slot check exists to catch.

THE STANDARD IMAGE for a board is every feature that board can have, except Bluetooth Classic
on the Pico W (it makes room for SSH) and the development packages. That is what a release
publishes.
Anything else is a custom image: its file name says how it differs
(rpcortex-v2-pico2_w-nobt.uf2), `ver` on the device says so, and tools/release.py refuses to
publish it.

THE FLASH LAYOUT DOES NOT CHANGE with the features. The firmware slot, the package slot and
the filesystem start where they always do for that board, so moving between a standard and
a custom image keeps every file. What a custom image saves is slot headroom and RAM, not
filesystem.

Only the standard library is needed.
"""

import argparse
import json
import os
import shlex
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# The measured sizes `list` and buildconf show. RPC_FEATURE_SIZES names another file, which
# the tests use so that what they check does not depend on the last measurement.
SIZES = os.environ.get("RPC_FEATURE_SIZES") or os.path.join(HERE, "feature-sizes.json")

BOARDS = ("pico2_w", "pico_w", "pico2", "pico")
# The ESP32 port (ESP32.md), built by name with ./build.sh esp32s3. Kept out of BOARDS,
# which `measure` and buildconf's menu go through: it has no feature switches. Releases
# carry it (tools/release.py lists it with the Picos).
ESP32_BOARDS = ("esp32s3",)
ALL_BOARDS = BOARDS + ESP32_BOARDS
CHIP = {"pico2_w": "RP2350", "pico2": "RP2350", "pico_w": "RP2040", "pico": "RP2040",
        "esp32s3": "ESP32-S3"}
RADIO = ("pico2_w", "pico_w")          # the boards with the CYW43 Wi-Fi and Bluetooth chip
RP2350 = ("pico2_w", "pico2")
# What the ESP32-S3 has so far: Wi-Fi and SSH. Bluetooth LE (NimBLE), the card and the
# add-on drivers are not ported, and the S3 has no Bluetooth Classic at all.
ESP32_NET = ESP32_BOARDS


class Feature:
    def __init__(self, name, tag, cmake, define, title, what, boards, default=True,
                 requires=(), aliases=(), note=""):
        self.name = name          # what --with/--without take
        self.tag = tag            # what an image name carries: -no<tag>, or -<tag> when added
        self.cmake = cmake        # the CMake option
        self.define = define      # the compile definition the source tests (always 0 or 1)
        self.title = title        # for people
        self.what = what
        self.boards = boards      # the boards that can have it at all
        self.default = default    # True: on wherever the board can have it (and its requirements are on)
        self.requires = requires
        self.aliases = aliases
        self.note = note


# In dependency order: a feature comes after everything it requires.
FEATURES = (
    Feature("wifi", "wifi", "RPC_FEATURE_WIFI", "RPC_HAS_WIFI", "Wi-Fi",
            "Wi-Fi and the network stack: lwIP, HTTPS (mbedTLS) and its trusted roots; wifi, "
            "net, ping, nslookup and ntp; and the TCP and DNS calls packages make (fw_net_*, "
            "fw_tcp_*). Without it, wget, curl, runurl, pkg install from the repository and "
            "update check and install stay, and use the computer's connection when rpc or the "
            "browser tool is attached (the link bridge).",
            RADIO + ESP32_NET, aliases=("wi-fi", "network", "net"),
            note="Left out, Bluetooth and SSH go with it, and so do the CYW43 driver and its firmware."),
    Feature("bluetooth", "bt", "RPC_FEATURE_BLUETOOTH", "RPC_HAS_BLUETOOTH", "Bluetooth",
            "btstack's Bluetooth LE and the bt command: scanning, advertising and the "
            "Bluetooth link to RPC Studio. Classic is a feature of its own, below. It runs "
            "on the radio chip's driver, which comes with Wi-Fi.",
            RADIO, requires=("wifi",), aliases=("bt",)),
    # The Bluetooth link to RPC Studio (os/shell/blelink.cpp: the GATT service, the secure
    # channel's session and `bt link`) apart from the rest of Bluetooth, about 16 KB: what
    # lets a Pico W have Bluetooth audio and the display hub in one image. Scanning,
    # advertising and Classic do not need it. Left out, Studio finds no Bluetooth link
    # (HELLO says ble=0) and uses USB, SSH or Wi-Fi as before.
    Feature("blelink", "ble", "RPC_FEATURE_BLELINK", "RPC_HAS_BLELINK", "Studio over Bluetooth",
            "The Bluetooth link to RPC Studio: pairing a browser or the phone app and "
            "talking to the board over Bluetooth LE (`bt link`). The rest of Bluetooth "
            "does not need it.",
            RADIO, requires=("bluetooth",), aliases=("btlink", "studiolink")),
    # Classic (BR/EDR), then the audio player on it, as two features. Everything RPC
    # Studio's Bluetooth link, LE scanning and advertising need is LE. Together they
    # were ~45 KB of the Pico W's slot, which is why its standard image has neither;
    # most of that is the audio (A2DP, AVDTP, SDP and the SBC encoder), so Classic
    # alone fits beside SSH there (./build.sh pico_w --with btclassic).
    Feature("btclassic", "btc", "RPC_FEATURE_BT_CLASSIC", "RPC_HAS_BT_CLASSIC",
            "Bluetooth Classic",
            "Bluetooth Classic (BR/EDR) on top of Bluetooth LE: `bt scan classic` finds "
            "phones, speakers and other Classic devices, and Bluetooth audio builds on it.",
            RADIO, requires=("bluetooth",), aliases=("classic", "br", "bredr"),
            default=lambda board: CHIP[board] == "RP2350"),
    Feature("btaudio", "bta", "RPC_FEATURE_BT_AUDIO", "RPC_HAS_BT_AUDIO",
            "Bluetooth audio",
            "btaudio, which plays a WAV file to a Bluetooth speaker or headphones: A2DP, "
            "AVDTP, SDP and the SBC encoder, on Bluetooth Classic.",
            RADIO, requires=("btclassic",), aliases=("audio", "a2dp"),
            default=lambda board: CHIP[board] == "RP2350"),
    # The CMake option is RPC_SSH, the one the SSH work introduced; it is driven
    # from here like the others. On every board with Wi-Fi, which it runs on: the
    # Pico W makes room for it by leaving Bluetooth Classic out.
    Feature("ssh", "ssh", "RPC_SSH", "RPC_HAS_SSH", "SSH",
            "The SSH server (`ssh server`) and client (`ssh`), with the key exchange, host "
            "key and ciphers they need on top of mbedTLS.",
            RADIO + ESP32_NET, requires=("wifi",)),
    # The package calls a VPN is built on (os/shell/netpkg.cpp, API 1.33): UDP, TLS
    # connections a package opens, and a tunnel interface into the network stack.
    # About 5 KB, which the Pico W's slot cannot spare and which buys it nothing:
    # its 96 KB heap cannot hold the tailnet package and a TLS relay connection
    # (apps/tailnet/DESIGN.md). Without it the calls fail as with no network.
    Feature("tunnel", "tun", "RPC_FEATURE_TUNNEL", "RPC_HAS_TUNNEL", "Package networking",
            "UDP sockets, outbound TLS connections and a tunnel interface for packages "
            "(fw_udp_*, fw_tcp_connect with FW_TCP_TLS, fw_tun_*): what the tailnet package "
            "joins a Tailscale network with.",
            RADIO + ESP32_NET, requires=("wifi",), aliases=("vpn", "udp", "pkgnet", "tailnet"),
            # The ESP32-S3 can have it (--with tunnel) but does not load native packages
            # yet (ESP32.md), so nothing in its standard image would use it.
            default=lambda board: CHIP[board] == "RP2350"),
    Feature("sd", "sd", "RPC_FEATURE_SD", "RPC_HAS_SD", "microSD",
            "The SPI microSD driver, its FAT reader, the sd command and the /sd root packages "
            "can browse.",
            BOARDS, aliases=("microsd", "sdcard")),
    Feature("peripherals", "periph", "RPC_FEATURE_PERIPHERALS", "RPC_HAS_PERIPHERALS",
            "Add-on drivers",
            "Drivers for add-on boards: NFC (PN532), iButton (1-Wire), sub-GHz (CC1101) and "
            "LoRa (SX1276), with the nfc, ibutton, subghz and lora commands and the NFC calls "
            "packages make (fw_nfc_*).",
            # Not in the RP2040 boards' standard images: their slots are the
            # smallest, and the boards these add-ons are wired to (Phylax D1) are the
            # RP2350 ones. Either can still have them: ./build.sh pico_w --with peripherals.
            BOARDS, aliases=("periph", "addons"),
            default=lambda board: CHIP[board] == "RP2350"),
    # The terminal multiplexer. Its own feature because of the two RP2040 slots: about
    # 19 KB there with each tab's history, which fits neither beside microSD
    # (--with tabs --without sd). Everywhere else it is standard.
    Feature("tabs", "tabs", "RPC_FEATURE_TABS", "RPC_HAS_TABS", "Tabs",
            "The tabs command: several shells in one terminal (the USB console or an SSH "
            "login), each with its own screen, and a bar along the top with the tabs and the "
            "time, CPU, memory, free space and disk activity.",
            BOARDS + ESP32_BOARDS, aliases=("multiplexer",),
            default=lambda board: CHIP[board] != "RP2040"),
    # The display hub (fw_display_*, the `display` command and the console on the
    # screen), the `driver` command and its I2C scan: where driver packages meet the
    # programs that use them. In no standard image yet: nothing published uses the
    # hub until Phylax D1 moves onto it, and with the multiarch and autoswap work the
    # RP2350 slots cannot carry its 8 KB for nothing (the Pico 2 W image was 4.5 KB
    # over its partition with all three). A release publishes pico2_w-nobta-drv and
    # pico2-noperiph-drv, which `sudo features add drivers` reaches as the nearest
    # published trade-off; the Pico has nosd-drv. Without it the calls answer "no display", as on a board with
    # none attached.
    Feature("drivers", "drv", "RPC_FEATURE_DRIVERS", "RPC_HAS_DRIVERS", "Drivers",
            "The display hub driver packages attach to (fw_display_*: one display for every "
            "program, and the console on it), the driver command (drivers by class, install, "
            "use) and driver scan, which finds what is on an I2C bus and suggests its driver.",
            BOARDS, aliases=("driver", "display"), default=False),
    # A Pico W whose firmware runs from the whole 1664 KB reserve instead of half of
    # it. The other half is where an update is staged and the USB drive's transfer
    # area lives, so an image with this has neither: it is updated by BOOTSEL (rpc
    # flash) only. What it buys is room: Bluetooth audio, the display hub, microSD AND
    # SSH in one image. The filesystem does not move, so a board keeps its files
    # going to and from a standard image.
    Feature("bigslot", "big", "RPC_FEATURE_BIGSLOT", "RPC_HAS_BIGSLOT", "Big firmware slot",
            "Firmware runs from the whole flash reserve, twice the room. The price: no "
            "staged updates and no USB drive, so the board is updated with rpc flash "
            "(BOOTSEL) only.",
            ("pico_w",), default=False, aliases=("big", "noupdate")),
    Feature("devpkgs", "dev", "RPC_DEV_PACKAGES", "RPC_DEV_PACKAGES", "Development packages",
            "rpcmark, probe, stress and havoc, baked into the image so a board can be tested "
            "before it has a network. For working on the OS; a release never has them.",
            BOARDS, default=False, aliases=("dev", "dev-packages", "devpackages")),
)

class Module:
    """A feature that is a package rather than part of the firmware: `features add`
    installs it with no new image and no restart, `features remove` removes it. It
    lives in the filesystem and takes RAM only while it runs (it loads on demand).
    `requires` names the firmware features it runs on."""
    def __init__(self, name, package, title, what, boards, requires=(), aliases=(), system=False):
        self.name, self.package, self.title, self.what = name, package, title, what
        self.boards, self.requires, self.aliases = boards, requires, aliases
        # A system package (os/core/sysapps.h): part of the OS, published with each
        # release and installed with the firmware rather than from the package
        # repository. `features add` fetches it from the release (`update system
        # install <name>`); every board lists it, the RP2040 ones included.
        self.system = system


# Runtime modules. The I2C scan behind `driver scan` was firmware until it was
# measured at 4.4 KB of the Pico 2 W's slot; as a package its table of chips is
# also updated from the repository without a firmware release.
MODULES = (
    Module("scan", "hwkit", "Hardware scan",
           "driver scan: what is attached to an I2C bus, and which driver goes with it "
           "(the hwkit package, which also holds gpio, i2cscan, ws2812 and dht).",
           BOARDS, requires=("drivers",), aliases=("pnp", "plugandplay")),
    # The system packages: commands of the OS kept out of the firmware's slot
    # (os/core/sysapps.cpp has the same three, with who may run each). The ESP32-S3
    # has them built in (it cannot load a package), so it is not listed.
    Module("top", "top", "top (system)", "top: memory, packages, disk and the busiest tasks.",
           BOARDS, system=True),
    Module("fetch", "fetch", "fetch (system)", "fetch: the system summary with the logo.",
           BOARDS, system=True),
    Module("settings", "settings", "settings (system)", "settings: the settings panel.",
           BOARDS, system=True),
)

BY_NAME = {}
for _f in FEATURES:
    for _n in (_f.name,) + _f.aliases:
        BY_NAME[_n] = _f


class FeatureError(Exception):
    pass


def feature(name):
    f = BY_NAME.get(name.strip().lower())
    if not f:
        raise FeatureError("no feature called '%s'. The features are: %s"
                           % (name, ", ".join(x.name for x in FEATURES)))
    return f


def split_names(text):
    """'wifi,bt' or 'wifi bt' or a list of either, into feature names. Empty parts are ignored."""
    if text is None:
        return []
    if isinstance(text, (list, tuple)):
        out = []
        for t in text:
            out += split_names(t)
        return out
    return [p for p in text.replace(",", " ").split() if p]


def check_board(board):
    if board not in ALL_BOARDS:
        raise FeatureError("no board called '%s'. The boards are: %s" % (board, ", ".join(ALL_BOARDS)))


def default_on(f, board, chosen):
    """Whether f is in the board's image when nobody asks, given what is already chosen."""
    if board not in f.boards:
        return False
    if any(r not in chosen for r in f.requires):
        return False
    return f.default(board) if callable(f.default) else bool(f.default)


def standard(board):
    """The standard image's features for a board, in table order."""
    check_board(board)
    chosen = []
    for f in FEATURES:
        if default_on(f, board, chosen):
            chosen.append(f.name)
    return chosen


def resolve(board, with_=(), without=(), strict=True):
    """The features an image gets, as (names in table order, notes).

    strict (build.sh, buildconf): asking for something impossible is an error.
    Not strict (a CMake cache left over from another configure): a feature whose
    requirement is off is switched off, with a note, rather than failing.
    """
    check_board(board)
    want = {feature(n).name for n in split_names(with_)}
    drop = {feature(n).name for n in split_names(without)}
    both = want & drop
    if both:
        raise FeatureError("asked both with and without: %s" % ", ".join(sorted(both)))

    # Asking for a feature asks for what it needs: `--with btaudio` on a Pico W, whose
    # standard image has no Classic, means Classic too. Not when the same request
    # leaves the requirement out (that stays an error below), and not for CMake,
    # which is handed every option explicitly and gets a note instead.
    if strict:
        grew = True
        while grew:
            grew = False
            for f in FEATURES:
                if f.name in want:
                    for r in f.requires:
                        if r not in want and r not in drop:
                            want.add(r)
                            grew = True

    notes = []
    chosen = []
    for f in FEATURES:
        if f.name in want:
            if board not in f.boards:
                raise FeatureError("%s cannot be built for %s; only for %s."
                                   % (f.name, board, ", ".join(f.boards)))
            missing = [r for r in f.requires if r not in chosen]
            if missing:
                if strict:
                    raise FeatureError("%s needs %s, which this image leaves out."
                                       % (f.name, " and ".join(missing)))
                notes.append("%s is off because %s is off." % (f.name, " and ".join(missing)))
                continue
            chosen.append(f.name)
        elif f.name in drop:
            # Said to a person who asked (build.sh, buildconf). CMake is always
            # handed every option, so there an OFF the board could not have is
            # no news.
            if board not in f.boards and strict:
                notes.append("%s has no %s to leave out." % (board, f.title))
        elif default_on(f, board, chosen):
            chosen.append(f.name)
    return chosen, notes


def variant(board, chosen):
    """The name a custom image carries ("" for the standard one): -no<tag> for each feature
    left out and -<tag> for each added. A feature that went only because something it needs
    went is not named again: -nowifi already says there is no Bluetooth or SSH."""
    std = standard(board)
    parts = []
    for f in FEATURES:
        if f.name in std and f.name not in chosen:
            if any(r not in chosen for r in f.requires):
                continue
            parts.append("no" + f.tag)
        elif f.name in chosen and f.name not in std:
            # Added only because something else added needs it: -bta already says
            # there is Classic under the audio.
            if any(g.name in chosen and g.name not in std and f.name in g.requires
                   for g in FEATURES):
                continue
            parts.append(f.tag)
    return "-".join(parts)


def cmake_args(chosen):
    return ["-D%s=%s" % (f.cmake, "ON" if f.name in chosen else "OFF") for f in FEATURES]


# The marker a built image carries (os/shell/imagefeatures.cpp): "rpcimage:" and then the
# variant, "standard" or the custom name, ending at the string's NUL.
MARK = b"rpcimage:"


def image_variant(data):
    """The variant a built image says it is, or None when it carries no marker."""
    i = data.find(MARK)
    if i < 0:
        return None
    j = data.find(b"\0", i)
    if j < 0:
        return None
    return data[i + len(MARK):j].decode("ascii", "replace")


def uf2_payload(data):
    """The image bytes inside a .uf2: 512-byte blocks, each carrying up to 476 bytes of
    payload at offset 32 with its length at offset 16. Concatenated, so a marker that
    straddles two blocks is still found."""
    out = bytearray()
    for i in range(0, len(data) - 511, 512):
        blk = data[i:i + 512]
        if blk[0:4] != b"UF2\n":
            continue
        n = int.from_bytes(blk[16:20], "little")
        out += blk[32:32 + min(n, 476)]
    return bytes(out)


def image_bytes(path):
    """A built image's bytes, unwrapped from the .uf2 container when it is one."""
    with open(path, "rb") as fh:
        data = fh.read()
    return uf2_payload(data) if path.endswith(".uf2") else data


# --- sizes ---------------------------------------------------------------------

def load_sizes(path=SIZES):
    try:
        with open(path) as fh:
            return json.load(fh)
    except (OSError, ValueError):
        return None


def saving(sizes, board, tag):
    """(flash bytes, static RAM bytes) a variant saves against the standard image, or None."""
    try:
        b = sizes["boards"][board]
        std, var = b["standard"], b["variants"][tag]
        return std["flash"] - var["flash"], std["ram"] - var["ram"]
    except (KeyError, TypeError):
        return None


def kb(n):
    return "%d KB" % round(n / 1024.0)


def headroom(sizes, board, tag):
    """'11 KB -> 132 KB of slot left' for a variant, or '' when the slot is not recorded.
    A variant that does not fit says so instead."""
    try:
        b = sizes["boards"][board]
        std, var = b["standard"], b["variants"][tag]
        slot = std["slot"]
    except (KeyError, TypeError):
        return ""
    if var.get("fits") is False or var.get("flash", 0) > slot:
        return "; does NOT fit the %s slot" % kb(slot)
    return "; slot headroom %s -> %s" % (kb(slot - std["flash"]), kb(slot - var["flash"]))


def describe_saving(sizes, board, f):
    """One plain phrase for what leaving out (or adding) f does on a board."""
    if f.name not in standard(board):     # added: devpkgs anywhere, SSH on a Pico W
        s = saving(sizes, board, f.tag)
        if not s:
            return "not measured"
        return ("adds %s of flash" % kb(-s[0]) +
                (" and %s of RAM" % kb(-s[1]) if abs(s[1]) >= 512 else "") +
                headroom(sizes, board, f.tag))
    s = saving(sizes, board, "no" + f.tag)
    if not s:
        return "not measured"
    text = "saves %s of flash" % kb(s[0])
    if s[1] >= 512:
        text += " and %s of RAM" % kb(s[1])
    return text + headroom(sizes, board, "no" + f.tag)


def cmd_list(_a):
    sizes = load_sizes()
    print("Features an image can be built with or without. A board's standard image has every")
    print("feature that board can have, except Bluetooth Classic on the Pico W and the development packages;")
    print("that is what a release publishes. ./build.sh <board> --without a,b  or  --with a,b")
    print("builds anything else, and tools/buildconf.py asks the questions for you.")
    print()
    for f in FEATURES:
        print("  %-12s %s%s" % (f.name, f.title,
                                "  (also spelt %s)" % ", ".join(f.aliases) if f.aliases else ""))
        for line in wrap(f.what, 78 - 6):
            print("      " + line)
        std = [b for b in f.boards if f.name in standard(b)]
        extra = [b for b in f.boards if b not in std]
        if not std:
            print("      Boards: any, never in a standard image.")
        else:
            print("      Boards: %s%s." % (", ".join(f.boards) if f.boards != BOARDS else "all",
                                          (" (standard on %s)" % ", ".join(std)) if extra else ""))
        if f.requires:
            print("      Needs: %s." % ", ".join(f.requires))
        for b in f.boards:
            print("      %-8s %s" % (b, describe_saving(sizes, b, f)))
        print()
    if sizes:
        print("Sizes measured at %s, from the .bin and the ELF's static RAM." %
              sizes.get("measured_at", "an earlier build"))
        print("They do not simply add up: leaving out Wi-Fi takes Bluetooth, SSH and the radio")
        print("driver with it. tools/features.py measure records them again.")
    else:
        print("No sizes recorded yet: tools/features.py measure builds each variant and records them.")
    return 0


def wrap(text, width):
    words, line, out = text.split(), "", []
    for w in words:
        if line and len(line) + 1 + len(w) > width:
            out.append(line)
            line = w
        else:
            line = (line + " " + w) if line else w
    if line:
        out.append(line)
    return out


# --- build.sh and CMake ----------------------------------------------------------

def cmd_resolve(a):
    try:
        chosen, notes = resolve(a.board, a.with_, a.without, strict=True)
    except FeatureError as e:
        sys.stderr.write("features: %s\n" % e)
        return 2
    tag = variant(a.board, chosen)
    print("FEAT_LIST=%s" % shlex.quote(" ".join(chosen)))
    print("FEAT_TAG=%s" % shlex.quote(tag))
    print("FEAT_CMAKE=%s" % shlex.quote(" ".join(cmake_args(chosen))))
    print("FEAT_NOTES=%s" % shlex.quote("\n".join(notes)))
    return 0


def ctable(board, chosen, sizes=None, lean=False):
    """The feature table as the firmware reads it (core/featset.h): one FT(...) row per
    feature, in table order, for this board and this image, with the sizes measured for
    this board. Written beside features.cmake at every configure (featuretab.inc), and
    by `features.py ctable` for the host tests.

    The sizes are what the feature costs on this board: for one in the standard image,
    what leaving it out saved (standard minus the no<tag> image), for one that is not,
    what adding it took (the <tag> image minus the standard one). -1 when not measured.
    They are a measurement of some earlier build, which the header says, not of this
    image: an image cannot contain its own measurement."""
    sizes = sizes if sizes is not None else (load_sizes() or {})
    std = standard(board)
    idx = {f.name: i for i, f in enumerate(FEATURES)}
    b = (sizes.get("boards") or {}).get(board) or {}
    base = b.get("standard")
    var = b.get("variants") or {}
    lines = ["// Generated by tools/features.py for %s. Not for editing." % board,
             "// FT(name, aliases, title, tag, requires mask, board can, standard, in this image,",
             "//    flash bytes, RAM bytes, fits)",
             "// FM(name, package, aliases, title, requires mask, board can, file bytes, RAM bytes,",
             "//    system): a module, a package `features add` installs (core/featset.h); system:",
             "//    one of the OS's own, from the release (core/sysapps.h)",
             '#define FEATTAB_BOARD "%s"' % board,
             '#define FEATTAB_MEASURED "%s"' % sizes.get("measured_at", "")]
    mods = b.get("modules") or {}
    for m in MODULES:
        req = 0
        for r in m.requires:
            req |= 1 << idx[r]
        size = mods.get(m.name) or {}
        lines.append('FM("%s", "%s", "%s", "%s", 0x%x, %d, %d, %d, %d)' % (
            m.name, m.package, " ".join(m.aliases), m.title, req, 1 if board in m.boards else 0,
            size.get("file", -1), size.get("ram", -1), 1 if m.system else 0))
    for f in FEATURES:
        req = 0
        for r in f.requires:
            req |= 1 << idx[r]
        flash = ram = -1
        fits = 1
        tag = ("no" + f.tag) if f.name in std else variant(board, resolve(board, [f.name], [])[0]) \
            if board in f.boards else None
        if base and tag and tag in var and "flash" not in var[tag]:
            fits = 0                      # over its partition: it did not even link
        elif base and tag and tag in var:
            v = var[tag]
            if f.name in std:
                flash, ram = base["flash"] - v["flash"], base["ram"] - v["ram"]
            else:
                flash, ram = v["flash"] - base["flash"], v["ram"] - base["ram"]
                fits = 0 if (v.get("fits") is False or v["flash"] > v.get("slot", base.get("slot", 1 << 30))) else 1
        # lean: a board that does not switch images itself (the RP2040 ones,
        # RPC_FEATURE_SWITCH=0) never reads a name back or looks one up by alias,
        # so its firmware carries neither.
        lines.append('FT("%s", "%s", "%s", "%s", 0x%x, %d, %d, %d, %d, %d, %d)' % (
            f.name, "" if lean else " ".join(f.aliases), f.title, "" if lean else f.tag, req, 1 if board in f.boards else 0,
            1 if f.name in std else 0, 1 if f.name in chosen else 0, flash, ram, fits))
    return "\n".join(lines) + "\n"


def ctable_cases(board):
    """Every feature set the board can have, as a mask over the table's rows, with the
    name features.py gives an image of it: FC(mask, "tag") lines for os/host/featset_test,
    which checks the firmware's arithmetic names each the same way and reads each name
    back to the same set."""
    idx = {f.name: i for i, f in enumerate(FEATURES)}
    can = [f for f in FEATURES if board in f.boards]
    out = []
    for bits in range(1 << len(can)):
        names = [f.name for k, f in enumerate(can) if bits & (1 << k)]
        if any(r not in names for n in names for r in feature(n).requires):
            continue
        mask = 0
        for n in names:
            mask |= 1 << idx[n]
        out.append('FC(0x%x, "%s")' % (mask, variant(board, names)))
    return "\n".join(out) + "\n"


def cmd_ctable(a):
    try:
        chosen, _ = resolve(a.board, a.with_, a.without, strict=True)
    except FeatureError as e:
        sys.stderr.write("features: %s\n" % e)
        return 2
    text = ctable(a.board, chosen)
    if a.cases:
        text += ctable_cases(a.board)
    if a.out:
        with open(a.out, "w") as fh:
            fh.write(text)
    else:
        sys.stdout.write(text)
    return 0


def cmd_cmake(a):
    """Called by os/CMakeLists.txt with whatever RPC_FEATURE_* it was given (build.sh
    always gives every one). Writes a file of set() lines for it to include."""
    with_, without = [], []
    by_cmake = {f.cmake: f for f in FEATURES}
    for kv in a.settings:
        if "=" not in kv:
            sys.stderr.write("features: expected NAME=VALUE, got '%s'\n" % kv)
            return 2
        k, v = kv.split("=", 1)
        f = by_cmake.get(k) or BY_NAME.get(k.lower())
        if not f:
            sys.stderr.write("features: no feature for '%s'\n" % k)
            return 2
        v = v.strip().upper()
        if v in ("ON", "1", "TRUE", "YES", "Y"):
            with_.append(f.name)
        elif v in ("OFF", "0", "FALSE", "NO", "N"):
            without.append(f.name)
        elif v:
            sys.stderr.write("features: %s=%s is neither ON nor OFF\n" % (k, v))
            return 2
    try:
        chosen, notes = resolve(a.board, with_, without, strict=False)
    except FeatureError as e:
        sys.stderr.write("%s\n" % e)
        return 2
    lines = ["# Written by tools/features.py when this directory was configured. Not for editing."]
    for f in FEATURES:
        lines.append("set(%s %s)" % (f.cmake, "ON" if f.name in chosen else "OFF"))
        key = f.define[len("RPC_HAS_"):] if f.define.startswith("RPC_HAS_") else f.name.upper()
        lines.append("set(RPC_CAN_%s %d)" % (key, 1 if a.board in f.boards else 0))
        lines.append("set(RPC_STD_%s %d)" % (key, 1 if f.name in standard(a.board) else 0))
    lines.append('set(RPC_FEATURE_LIST "%s")' % ";".join(chosen))
    lines.append('set(RPC_FEATURE_VARIANT "%s")' % variant(a.board, chosen))
    lines.append('set(RPC_FEATURE_NOTES "%s")' % "; ".join(notes).replace('"', "'"))
    with open(a.out, "w") as fh:
        fh.write("\n".join(lines) + "\n")
    # And the table the firmware reads (core/featset.h, the `features` command).
    with open(os.path.join(os.path.dirname(os.path.abspath(a.out)), "featuretab.inc"), "w") as fh:
        fh.write(ctable(a.board, chosen, lean=CHIP[a.board] == "RP2040"))
    return 0


# --- measuring -------------------------------------------------------------------

def measured_variants():
    """(with, without) for every variant worth measuring: each feature left out on its
    own (Wi-Fi takes what needs it along) where a standard image has it, and added on
    its own where one does not. Both for every feature, because a default can depend
    on the board: tabs is standard on the RP2350 boards and not on the RP2040 ones,
    and only both runs give a figure for each. A run that changes nothing on a board
    (adding what it already has) is skipped there by cmd_measure. Then the variants a
    release publishes (tools/release.py VARIANTS), which are combinations."""
    out = [([], [])]
    for f in FEATURES:
        if f.default is not False:
            out.append(([], [f.name]))
        out.append(([f.name], []))
    for args in release_variant_args():
        if args not in out:
            out.append(args)
    return out


def release_variant_args():
    """(with, without) for each variant tools/release.py publishes, read from its
    VARIANTS table without importing it (it needs the git tree)."""
    out = []
    try:
        sys.path.insert(0, HERE)
        import release                      # noqa: E402 (only the table is used)
        table = release.VARIANTS
    except Exception:
        return out
    finally:
        sys.path.pop(0)
    for board, variants in sorted(table.items()):
        for _tag, argv in sorted(variants.items()):
            w, wo, want = [], [], None
            for a in argv:
                if want:
                    (w if want == "with" else wo).extend(split_names(a))
                    want = None
                elif a in ("--with", "--without"):
                    want = a[2:]
            out.append((w, wo))
    return out


# The ESP32-S3's app partition (ota_0 in os/esp32/partitions.csv), which its image runs
# from: the figure build.sh checks an image against.
ESP32_SLOT = 0x3f0000
# The ELF sections that are static RAM. On the S3 the instruction RAM is carved out of
# the same internal SRAM as the heap, so code placed there counts too.
ARM_RAM = (".data", ".bss", ".tdata", ".tbss", ".uninitialized_data", ".ram_vector_table",
           ".scratch_x", ".scratch_y")
ESP_RAM = (".dram0.data", ".dram0.bss", ".noinit", ".iram0.text", ".iram0.vectors",
           ".iram0.data", ".iram0.bss", ".rtc.data", ".rtc.bss")


def static_ram(size_tool, elf, sections):
    out = subprocess.check_output([size_tool, "-A", elf], text=True)
    ram = 0
    for line in out.splitlines():
        p = line.split()
        if len(p) >= 3 and p[0] in sections:
            ram += int(p[1])
    return ram


def image_numbers(board, tag):
    suffix = ("-" + tag) if tag else ""
    if board in ESP32_BOARDS:
        d = os.path.join(ROOT, "os", "build_%s%s" % (board, suffix))
        tool = shutil.which("xtensa-esp32s3-elf-size") or "xtensa-esp32s3-elf-size"
        return {"flash": os.path.getsize(os.path.join(d, "rpcortex_v2.bin")),
                "ram": static_ram(tool, os.path.join(d, "rpcortex_v2.elf"), ESP_RAM),
                "slot": ESP32_SLOT}
    binp = os.path.join(ROOT, "out", "rpcortex-v2-%s%s.bin" % (board, suffix))
    elf = os.path.join(ROOT, "os", "build_%s%s" % (board, suffix), "rpcortex_v2.elf")
    flash = os.path.getsize(binp)
    with open(os.path.join(os.path.dirname(elf), "fw_reserve.txt")) as fh:
        slot = int(fh.read().strip()) // 2
    slotf = os.path.join(os.path.dirname(elf), "fw_slot.txt")    # A/B partitions, big slot
    if os.path.exists(slotf):
        with open(slotf) as fh:
            slot = int(fh.read().strip())
    return {"flash": flash, "ram": static_ram("arm-none-eabi-size", elf, ARM_RAM), "slot": slot}


def module_numbers(board):
    """Each module's package as the standard build made it: the file in the filesystem,
    and what it takes in RAM while it runs (its sections, text included: an RP2040
    loads a package's code into RAM, and an RP2350 its writable half)."""
    out = {}
    if board in ESP32_BOARDS:
        return out
    for m in MODULES:
        # The build the board installs: armv8m on an RP2350.
        sub = () if board in ("pico", "pico_w") else ("armv8m",)
        app = os.path.join(ROOT, "os", "build_%s" % board, "apps", *sub, m.package + ".app")
        if board not in m.boards or not os.path.exists(app):
            continue
        txt = subprocess.check_output(["arm-none-eabi-size", app], text=True).splitlines()[-1].split()
        out[m.name] = {"file": os.path.getsize(app), "ram": int(txt[0]) + int(txt[1]) + int(txt[2])}
    return out


# (board, tag) of the variants that did not even link, being over their partition.
NO_IMAGE = set()


def build_variant(boards, w, wo):
    """./build.sh for these boards and this variant. An image that builds but does not
    fit its slot stops build.sh at that board; it is noted and the rest are built in a
    second run. Anything else that fails is a real failure and stops the measuring.
    Returns the boards whose image did not fit."""
    over = []
    # The ESP32-S3 is built on its own (build.sh), and one that does not fit its
    # partition is the only failure taken as "does not fit".
    for b in [x for x in boards if x in ESP32_BOARDS]:
        cmd = ["./build.sh", b] + (["--with", ",".join(w)] if w else []) + \
              (["--without", ",".join(wo)] if wo else [])
        print("measure: %s" % " ".join(cmd), flush=True)
        t0 = time.time()
        p = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        print("measure: %.0f s" % (time.time() - t0), flush=True)
        if p.returncode != 0:
            if "OVER its" in p.stdout:
                over.append(b)
                continue
            sys.stdout.write(p.stdout[-3000:])
            raise SystemExit("measure: %s failed" % " ".join(cmd))
    left = [x for x in boards if x not in ESP32_BOARDS]
    while left:
        cmd = ["./build.sh"] + left
        if w:
            cmd += ["--with", ",".join(w)]
        if wo:
            cmd += ["--without", ",".join(wo)]
        print("measure: %s" % " ".join(cmd), flush=True)
        # The host suites build.sh runs after the images are not what is being
        # measured, and would run once per variant.
        t0 = time.time()
        p = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
                           env=dict(os.environ, RPC_SKIP_HOST_SUITES="1"))
        print("measure: %.0f s for %d image(s)" % (time.time() - t0, len(left)), flush=True)
        if p.returncode == 0:
            break
        at = [ln[4:].split()[0] for ln in p.stdout.splitlines() if ln.startswith("==> ")]
        over_slot = at and "OVER the" in p.stdout.split("==> " + at[-1], 1)[-1]
        # On RP2350 an image too big for its A/B partition stops at the link step
        # (os/CMakeLists.txt checks it), whose output build.sh does not show: built
        # again here to read it. No image comes out, so there is nothing to measure.
        if at and not over_slot:
            tag = variant(at[-1], resolve(at[-1], w, wo)[0])
            d = os.path.join(ROOT, "os", "build_%s%s" % (at[-1], "-" + tag if tag else ""))
            again = subprocess.run(["cmake", "--build", d], cwd=ROOT, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True)
            if "does not fit partition" in again.stdout:
                over_slot = True
                NO_IMAGE.add((at[-1], tag))
        if not over_slot:
            sys.stdout.write(p.stdout[-3000:])
            raise SystemExit("measure: %s failed" % " ".join(cmd))
        print("measure: %s does not fit its slot" % at[-1], flush=True)
        over.append(at[-1])
        left = left[left.index(at[-1]) + 1:]
    return over


def cmd_measure(a):
    """One build.sh run per variant, for the boards it applies to (the standard run is
    every board), then the .bin size and the static RAM of each image."""
    boards = a.boards or list(BOARDS)
    for b in boards:
        check_board(b)
    count = subprocess.check_output(["git", "rev-list", "--count", "HEAD"], cwd=ROOT, text=True).strip()
    sha = subprocess.check_output(["git", "rev-parse", "--short=8", "HEAD"], cwd=ROOT, text=True).strip()
    sizes = load_sizes() or {}
    sizes.setdefault("boards", {})
    recs = {b: {"variants": {}} for b in boards}
    for w, wo in measured_variants():
        tags = {}
        for b in boards:
            try:
                tags[b] = variant(b, resolve(b, w, wo)[0])
            except FeatureError:
                continue                  # this board cannot have it (SSH on a Pico)
        standard_run = not w and not wo
        # A run that asks for what the standard image already is, or for a variant
        # an earlier run of this measure built, changes nothing on that board.
        these = [b for b in tags if standard_run or (tags[b] and tags[b] not in recs[b]["variants"])]
        if not these:
            continue
        # --no-build records the images the last builds left in out/ and os/build_*,
        # for when they are already the ones wanted.
        over = [] if a.no_build else build_variant(these, w, wo)
        if standard_run:
            for b in these:
                recs[b]["modules"] = module_numbers(b)
        for b in these:
            if (b, tags[b]) in NO_IMAGE:
                recs[b]["variants"][tags[b]] = {"fits": False}
                continue
            n = image_numbers(b, tags[b])
            if b in over or n["flash"] > n["slot"]:
                n["fits"] = False
            if standard_run:
                recs[b]["standard"] = n
            else:
                recs[b]["variants"][tags[b]] = n
    sizes["boards"].update(recs)
    sizes["measured_at"] = "build %s (%s)" % (count, sha)
    with open(SIZES, "w") as fh:
        json.dump(sizes, fh, indent=1, sort_keys=True)
        fh.write("\n")
    print("measure: wrote %s" % os.path.relpath(SIZES, ROOT))
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description="What an RPCortex v2 image can be built with or without.")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list", help="every feature, its boards and its size")
    r = sub.add_parser("resolve", help="shell assignments for build.sh")
    r.add_argument("board")
    r.add_argument("--with", dest="with_", action="append", default=[])
    r.add_argument("--without", action="append", default=[])
    c = sub.add_parser("cmake", help="settings for os/CMakeLists.txt")
    c.add_argument("board")
    c.add_argument("out")
    c.add_argument("settings", nargs="*")
    m = sub.add_parser("measure", help="build each variant and record its size")
    m.add_argument("boards", nargs="*")
    m.add_argument("--no-build", action="store_true",
                   help="record the images already built instead of building them again")
    t = sub.add_parser("ctable", help="the table the firmware reads, for one board")
    t.add_argument("board")
    t.add_argument("--with", dest="with_", action="append", default=[])
    t.add_argument("--without", action="append", default=[])
    t.add_argument("--out")
    t.add_argument("--cases", action="store_true",
                   help="also every set the board can have, with its name (for the host test)")
    v = sub.add_parser("image-variant", help="the variant a built image says it is")
    v.add_argument("image")
    a = p.parse_args(argv)
    return {"list": cmd_list, "resolve": cmd_resolve, "cmake": cmd_cmake,
            "measure": cmd_measure, "image-variant": cmd_image_variant,
            "ctable": cmd_ctable}[a.cmd](a)


def cmd_image_variant(a):
    with open(a.image, "rb") as fh:
        v = image_variant(fh.read())
    if v is None:
        sys.stderr.write("features: %s carries no feature marker\n" % a.image)
        return 1
    print(v)
    return 0


if __name__ == "__main__":
    sys.exit(main())
