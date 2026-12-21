#!/usr/bin/env python3
"""Checks for tools/release.py: the parts that decide what a release says and is called."""
import hashlib
import os
import sys, tempfile, unittest
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import release as r

KH = '''#define RPC_OS_MAJOR    "2"
#define RPC_OS_MINOR    "0"
#define RPC_OS_SUFFIX   "-beta"
#define RPC_OS_CODENAME "Vela II"
'''
LOG = '''# Changelog

## Unreleased

Summary: Faster boot, and a fix for a hang.

### Added

- A thing that was added
  and wrapped onto a second line.

### Fixed

- A hang
- Another

### Known limitations

- Something open

## v2.00 (beta)

old text
'''

class Version(unittest.TestCase):
    def test_reads_kernel_h(self):
        v = r.read_version(KH)
        self.assertEqual((v["major"], v["minor"], v["suffix"], v["codename"]), ("2", "0", "-beta", "Vela II"))
    def test_the_build_is_the_third_number(self):
        v = r.read_version(KH)
        self.assertEqual(r.display(v), "v2.0-beta")
        self.assertEqual(r.display(v, 640), "v2.0.640-beta")
        self.assertEqual(r.tag_for(v, 640), "v2.0.640-beta")
        self.assertEqual(r.comparable(v, 640), "2.0.640")
        self.assertEqual(r.title_for(v, 640), "RPCortex v2.0.640-beta")
    def test_final_drops_the_label(self):
        v = r.relabel(r.read_version(KH), "final")
        self.assertEqual(r.tag_for(v, 1203), "v2.0.1203")
        self.assertEqual(r.title_for(v, 1203), 'RPCortex v2.0.1203 "Vela II"')    # a milestone: its codename
    def test_minor_steps_and_does_not_stop_at_nine(self):
        v = r.read_version(KH)
        self.assertEqual(r.display(r.bump(v, "minor"), 700), "v2.1.700-beta")
        v["minor"] = "9"
        self.assertEqual(r.display(r.bump(v, "minor")), "v2.10-beta")
    def test_major_resets_minor_and_needs_a_name(self):
        v = r.read_version(KH); v["suffix"] = ""; v["minor"] = "3"
        n = r.bump(v, "major", "Orion")
        self.assertEqual((r.display(n, 1), n["codename"]), ("v3.0.1", "Orion"))
        with self.assertRaises(SystemExit): r.bump(v, "major")

class Labels(unittest.TestCase):
    def v(self, suffix):
        v = r.read_version(KH); v["suffix"] = suffix
        return v
    def test_beta_then_final_drops_the_label(self):
        self.assertEqual(r.display(r.relabel(self.v("-beta"), "final"), 9), "v2.0.9")
        self.assertEqual(r.display(r.relabel(self.v(""), "beta"), 9), "v2.0.9-beta")
    def test_a_first_rc_is_plain_and_later_ones_count(self):
        self.assertEqual(r.display(r.relabel(self.v("-beta"), "rc", "-beta")), "v2.0-rc")
        self.assertEqual(r.display(r.relabel(self.v("-rc"), "rc", "-rc")), "v2.0-rc2")
        self.assertEqual(r.display(r.relabel(self.v("-rc2"), "rc", "-rc2")), "v2.0-rc3")
        self.assertEqual(r.display(r.relabel(self.v("-rc3"), "rc", None)), "v2.0-rc")
    def test_after_a_release_only_an_rc_or_a_milestone_changes(self):
        b = self.v("-beta")
        self.assertEqual(r.next_after(b), b)                      # nothing to commit
        self.assertEqual(r.display(r.next_after(self.v("-rc"))), "v2.0-rc2")
        self.assertEqual(r.display(r.next_after(self.v("-rc2"))), "v2.0-rc3")
        # After a milestone the line is a beta again: the next cut is not a second
        # milestone (stable channel, GitHub's Latest) unless `label final` says so.
        self.assertEqual(r.display(r.next_after(self.v(""))), "v2.0-beta")
    def test_the_label_of_the_last_published_release(self):
        self.assertEqual(r.last_label({"releases": [{"display": "v2.0.702-rc2"}]}), "-rc2")
        self.assertEqual(r.last_label({"releases": [{"display": "v2.0.731"}]}), "")
        h = {"releases": [{"display": "v2.03-rc2"}, {"display": "v2.02"}]}
        self.assertEqual(r.last_label(h), "-rc2")
        self.assertEqual(r.last_label({"releases": [{"display": "v2.02"}]}), "")
        self.assertIsNone(r.last_label({"releases": []}))
    def test_a_patch_on_a_release_candidate(self):
        # -rcN.M: a patch on rcN. It is a pre-release, the candidate after it is
        # rc N+1, and a second patch is .2.
        self.assertEqual(r.display(r.relabel(self.v("-rc3"), "patch", "-rc2")), "v2.0-rc2.1")
        self.assertEqual(r.display(r.relabel(self.v("-rc3"), "patch", "-rc2.1")), "v2.0-rc2.2")
        self.assertEqual(r.display(r.relabel(self.v("-rc2"), "patch", "-rc")), "v2.0-rc1.1")
        with self.assertRaises(SystemExit): r.relabel(self.v("-beta"), "patch", "-beta")
        with self.assertRaises(SystemExit): r.relabel(self.v("-beta"), "patch", "")
        self.assertEqual(r.display(r.next_after(self.v("-rc2.1"))), "v2.0-rc3")
        self.assertEqual(r.display(r.next_after(self.v("-rc2.2"))), "v2.0-rc3")
        self.assertEqual(r.display(r.relabel(self.v("-rc2.1"), "rc", "-rc2.1")), "v2.0-rc3")
        self.assertEqual(r.last_label({"releases": [{"display": "v2.0.1210-rc2.1"}]}), "-rc2.1")
        self.assertEqual(r.tag_for(self.v("-rc2.1"), 1210), "v2.0.1210-rc2.1")
        self.assertEqual(r.title_for(self.v("-rc2.1"), 1210), "RPCortex v2.0.1210-rc2.1")
        self.assertEqual(r.comparable(self.v("-rc2.1"), 1210), "2.0.1210")

    def test_the_rc_after_something_that_was_not_an_rc_is_the_first(self):
        for was in ("-beta", "", None):
            self.assertEqual(r.rc_after(was), "-rc")
    def test_a_bad_label_is_refused(self):
        with self.assertRaises(SystemExit): r.relabel(self.v(""), "gold")

class Notes(unittest.TestCase):
    def test_parse(self):
        n = r.parse_unreleased(LOG)
        self.assertEqual(n["summary"], "Faster boot, and a fix for a hang.")
        # The fixture uses the names from before v2.01-beta, read as aliases.
        self.assertEqual(n["new"], ["A thing that was added and wrapped onto a second line."])
        self.assertEqual(n["fixed"], ["A hang", "Another"])
        self.assertEqual(n["issues"], ["Something open"])
        self.assertEqual(n["changed"], [])
        self.assertEqual(r.check_notes(n), [])
    def test_an_empty_template_is_not_ready(self):
        empty = LOG.replace("Faster boot, and a fix for a hang.", "").replace("- A thing", "").replace("- A hang", "").replace("- Another", "")
        self.assertTrue(r.check_notes(r.parse_unreleased(empty)))
    def test_a_summary_with_nothing_listed_is_not_ready(self):
        p = r.check_notes({"summary": "Something happened.", "new": [], "improved": [], "fixed": [], "security": [], "changed": [], "issues": ["open"]})
        self.assertTrue(any("nothing" in x for x in p))
    def test_a_placeholder_summary_is_not_ready(self):
        self.assertTrue(r.check_notes({"summary": "[what changed]", "new": ["x"], "improved": [], "fixed": [], "security": [], "changed": [], "issues": []}))
    def test_roll_keeps_old_sections_and_adds_a_fresh_one(self):
        out = r.roll_changelog(LOG, "v2.00-beta (build 486) — 2026-10-30")
        self.assertEqual(out.count("## Unreleased"), 1)
        self.assertIn("## v2.00-beta (build 486) — 2026-10-30\n\nSummary: Faster boot", out)
        self.assertIn("## v2.00 (beta)\n\nold text", out)
        self.assertEqual(r.parse_unreleased(out)["summary"], "")
    def test_notes_render(self):
        n = r.parse_unreleased(LOG)
        e = {"summary": n["summary"], "notes": n, "assets": [{"kind": "uf2", "board": "pico2_w", "file": "f.uf2", "size": 2048}]}
        body = r.render_notes(e, {"boards": [{"id": "pico2_w", "name": "Pico 2 W", "verified_build": 486}]})
        self.assertIn("### Fixed", body); self.assertIn("- A hang", body)
        self.assertIn("| Pico 2 W | `f.uf2` | 2 KB | yes, build 486 |", body)

class ReleasePage(unittest.TestCase):
    ASSETS = [{"kind": "uf2", "board": "pico_w", "file": "rpcortex-v2.0.990-pico_w.uf2", "size": 2048},
              {"kind": "bin", "board": "pico_w", "file": "rpcortex-v2.0.990-pico_w.bin", "size": 1024},
              {"kind": "uf2", "board": "pico_w", "variant": "btc-nosd",
               "file": "rpcortex-v2.0.990-pico_w-btc-nosd.uf2", "size": 2048},
              {"kind": "bin", "board": "pico_w", "variant": "btc-nosd",
               "file": "rpcortex-v2.0.990-pico_w-btc-nosd.bin", "size": 1024}]

    def body(self, **kw):
        n = r.parse_unreleased(LOG)
        e = dict({"summary": n["summary"], "notes": n, "assets": self.ASSETS}, **kw)
        return r.render_notes(e, {"boards": [{"id": "pico_w", "name": "Pico W", "verified_build": 990}]})

    def test_the_standard_images_are_one_table_and_the_variants_are_folded(self):
        b = self.body()
        table = b[b.index("### Which file"):b.index("<details><summary>Variants")]
        self.assertIn("`rpcortex-v2.0.990-pico_w.uf2`", table)
        self.assertNotIn("btc-nosd", table)
        folded = b[b.index("<details><summary>Variants"):]
        self.assertIn("`rpcortex-v2.0.990-pico_w-btc-nosd`", folded)
        self.assertIn("Bluetooth Classic", folded)
        self.assertIn("no microSD driver", folded)
        self.assertEqual(folded.count("btc-nosd`"), 1)        # once, not once per .uf2 and .bin
        self.assertIn("BOOTSEL", b)
        self.assertIn("`rpc flash`", b)
        self.assertIn("A Pico W's filesystem is too small", b)    # it is not updated over the air

    def test_known_issues_are_folded_and_upgrading_and_checking_are_there(self):
        b = self.body()
        self.assertIn("<details><summary><b>Known issues</b> (1)</summary>", b)
        self.assertNotIn("### Known issues", b)
        self.assertIn("update online --force", b)
        self.assertIn("update channel stable", b)
        self.assertIn("sha256sum -c SHA256SUMS --ignore-missing", b)

    def test_the_full_changelog_links_the_comparison(self):
        b = self.body(tag="v2.0.990", previous="v2.0.971-beta")
        self.assertIn("/compare/v2.0.971-beta...v2.0.990", b)
        self.assertNotIn("/compare/", self.body())

    def test_every_variant_part_is_explained(self):
        for board, vs in r.VARIANTS.items():
            for var in vs:
                for part in var.split("-"):
                    self.assertIn(part, dict(r.SUFFIXES), "%s-%s" % (board, var))

    def test_notes_that_speak_to_the_reader_are_refused(self):
        n = r.parse_unreleased(LOG.replace("- A hang", "- Your board no longer hangs"))
        self.assertTrue(any("'you'" in p for p in r.check_notes(n)))
        n = r.parse_unreleased(LOG.replace("- A hang", "- A hang in layout code"))   # "you" inside a word is fine
        self.assertEqual(r.check_notes(n), [])


class Categories(unittest.TestCase):
    STD = LOG.replace("### Added", "### New").replace("### Known limitations", "### Known issues")

    def test_every_category_parses(self):
        text = "## Unreleased\n\nSummary: Things.\n\n" + "".join(
            "### %s\n\n- one %s\n\n" % (label, key) for key, label in r.SECTIONS)
        n = r.parse_unreleased(text)
        for key, _ in r.SECTIONS:
            self.assertEqual(n[key], ["one " + key])
        self.assertEqual(r.check_notes(n), [])

    def test_a_heading_that_is_not_a_category_stops_the_release(self):
        text = self.STD.replace("### Fixed", "### Fixed (unreleased)")
        n = r.parse_unreleased(text)
        self.assertTrue(any("not categories" in p for p in r.check_notes(n)))

    def test_known_issues_alone_is_not_a_release(self):
        n = r.parse_unreleased("## Unreleased\n\nSummary: Hm.\n\n### Known issues\n\n- open\n")
        self.assertTrue(r.check_notes(n))

    def test_the_fresh_section_has_every_category_in_order(self):
        out = r.roll_changelog(self.STD, "v2.01-beta (build 600) - 2026-11-20")
        fresh = out[out.index("## Unreleased"):out.index("## v2.01-beta")]
        heads = [l[4:] for l in fresh.splitlines() if l.startswith("### ")]
        self.assertEqual(heads, [label for _, label in r.SECTIONS])

    def test_notes_render_in_category_order(self):
        text = "## Unreleased\n\nSummary: S.\n\n### Fixed\n\n- f\n\n### Security\n\n- s\n\n### New\n\n- n\n"
        n = r.parse_unreleased(text)
        body = r.render_notes({"summary": "S.", "notes": n, "assets": []}, {"boards": []})
        self.assertLess(body.index("### New"), body.index("### Fixed"))
        self.assertLess(body.index("### Fixed"), body.index("### Security"))


def uf2(payload):
    """Wrap bytes in UF2 blocks the way the SDK's tools do: 256 bytes per 512-byte block."""
    out = b""
    chunks = [payload[i:i + 256] for i in range(0, len(payload), 256)]
    for n, c in enumerate(chunks):
        hdr = (b"UF2\n" + (0x9E5D5157).to_bytes(4, "little") + (0).to_bytes(4, "little")
               + (0x10000000 + 256 * n).to_bytes(4, "little") + len(c).to_bytes(4, "little")
               + n.to_bytes(4, "little") + len(chunks).to_bytes(4, "little") + (0).to_bytes(4, "little"))
        out += hdr + c.ljust(476, b"\0") + (0x0AB16F30).to_bytes(4, "little")
    return out


class OnlyTheStandardImage(unittest.TestCase):
    """A custom build (fewer features, the development packages, the emulator) is refused
    whatever its file is called: the variant is read out of the image."""
    def image(self, d, name, body):
        p = os.path.join(d, name)
        with open(p, "wb") as fh:
            fh.write(body)
        return p

    def test_the_standard_image_passes(self):
        with tempfile.TemporaryDirectory() as d:
            p = self.image(d, "a.bin", b"\0" * 300 + b"rpcimage:standard\0" + b"\xff" * 300)
            self.assertIsNone(r.not_standard("pico2_w", p))

    def test_a_custom_image_is_refused_and_says_what_it_is(self):
        with tempfile.TemporaryDirectory() as d:
            p = self.image(d, "rpcortex-v2-pico2_w.bin", b"\0" * 300 + b"rpcimage:nobt\0")
            why = r.not_standard("pico2_w", p)
        self.assertIn("custom image (nobt)", why)
        self.assertIn("./build.sh pico2_w", why)

    def test_a_published_variant_passes_as_itself_and_only_as_itself(self):
        with tempfile.TemporaryDirectory() as d:
            p = self.image(d, "rpcortex-v2-pico_w-btc-nosd.bin", b"\0" * 300 + b"rpcimage:btc-nosd\0")
            self.assertIsNone(r.not_standard("pico_w", p, "btc-nosd"))
            self.assertIn("custom image (btc-nosd)", r.not_standard("pico_w", p))
            q = self.image(d, "rpcortex-v2-pico_w.bin", b"\0" * 300 + b"rpcimage:standard\0")
            why = r.not_standard("pico_w", q, "btc-nosd")
        self.assertIn("not btc-nosd", why)
        self.assertIn("./build.sh pico_w --with btclassic --without sd", why)

    def test_variants_come_after_every_standard_image(self):
        t = r.targets()
        self.assertEqual(t[:len(r.BOARDS)], [(b, "") for b in r.BOARDS])
        self.assertIn(("pico_w", "btc-nosd"), t[len(r.BOARDS):])
        self.assertEqual(r.image_stem("pico_w", "btc-nosd"), "rpcortex-v2-pico_w-btc-nosd")
        self.assertEqual(r.image_stem("pico", ""), "rpcortex-v2-pico")

    def test_every_variant_resolves_to_its_own_name(self):
        import features as F
        for b, vs in r.VARIANTS.items():
            for v, args in vs.items():
                w = [args[i + 1] for i in range(len(args)) if args[i] == "--with"]
                wo = [args[i + 1] for i in range(len(args)) if args[i] == "--without"]
                chosen, _ = F.resolve(b, with_=",".join(w), without=",".join(wo))
                self.assertEqual(F.variant(b, chosen), v, "%s %s" % (b, args))

    def test_an_image_with_no_marker_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            p = self.image(d, "a.bin", b"\0" * 600)
            self.assertIn("no feature marker", r.not_standard("pico", p))

    def test_the_uf2_is_read_through_its_blocks(self):
        # The marker straddles the boundary between the first two blocks, so only an
        # unwrapped read can find it.
        body = b"\0" * 250 + b"rpcimage:emu\0" + b"\xff" * 300
        with tempfile.TemporaryDirectory() as d:
            p = self.image(d, "a.uf2", uf2(body))
            self.assertIn("custom image (emu)", r.not_standard("pico", p))
            p = self.image(d, "b.uf2", uf2(body.replace(b"rpcimage:emu", b"rpcimage:standard")))
            self.assertIsNone(r.not_standard("pico", p))



class StableChannel(unittest.TestCase):
    def test_stable_list_points_at_its_own_copies(self):
        ota = [{"name": "pico2_w", "ver": "2.0.900", "url": r.RAW + "rpcortex-v2-pico2_w.bin", "sha256": "ab"},
               {"name": "pico_w-btc-nosd", "ver": "2.0.900", "url": r.RAW + "rpcortex-v2-pico_w-btc-nosd.bin", "sha256": "cd"}]
        m = r.stable_manifest(ota)
        self.assertEqual([e["url"] for e in m["packages"]],
                         [r.RAW + "stable/rpcortex-v2-pico2_w.bin", r.RAW + "stable/rpcortex-v2-pico_w-btc-nosd.bin"])
        self.assertEqual([e["sha256"] for e in m["packages"]], ["ab", "cd"], "same images, same hashes")
        self.assertEqual(ota[0]["url"], r.RAW + "rpcortex-v2-pico2_w.bin", "latest.json's entries are untouched")
        self.assertEqual(m["format"], 2)

class ImageLists(unittest.TestCase):
    """latest.json stays as small as firmware already released reads; every variant
    and module goes in its board's own list."""
    def ota(self):
        out = []
        for b, var in r.targets():
            name = b + ("-" + var if var else "")
            out.append({"name": name, "ver": "2.0.999", "desc": "RPCortex v2.0.999-beta Vela II for %s" % name,
                        "author": "dash1101", "arch": "armv8m", "size": 1018232, "sha256": "ab" * 32,
                        "url": r.RAW + r.image_stem(b, var) + ".bin"})
        return out

    def test_latest_has_the_standard_images_and_only_the_older_variants(self):
        names = [e["name"] for e in r.latest_entries(self.ota())]
        self.assertEqual(names[:len(r.BOARDS)], list(r.BOARDS))
        for n in names[len(r.BOARDS):]:
            b, _, var = n.partition("-")
            self.assertIn(var, r.LATEST_VARIANTS.get(b, ()))

    def test_latest_fits_what_released_firmware_reads(self):
        m = {"name": "RPCortex releases", "format": 2, "maintainer": "dash1101",
             "packages": r.latest_entries(self.ota())}
        self.assertLessEqual(len(r.manifest_text(m).encode()), r.MANIFEST_MAX)
        lists = {b: r.images_manifest(b, self.ota()) for b in r.BOARDS}
        self.assertEqual(r.check_sizes(m, lists), [])

    def test_every_rp2040_variant_is_in_latest(self):
        # The RP2040 boards never read images-<board>.json (RPC_FEATURE_SWITCH=0).
        for b in ("pico", "pico_w"):
            for v in r.VARIANTS.get(b, {}):
                self.assertTrue(r.in_latest(b, v), "%s-%s must be in latest.json" % (b, v))

    def test_too_long_a_latest_is_refused(self):
        many = self.ota() * 4
        m = {"name": "RPCortex releases", "format": 2, "maintainer": "dash1101", "packages": many}
        problems = r.check_sizes(m, {})
        self.assertTrue(problems and "latest.json" in problems[0])

    def test_a_board_list_has_its_own_images_standard_first_then_modules(self):
        mods = [{"name": "helpdetail", "ver": "2.0.999", "url": r.RAW + "help.pak", "sha256": "cd" * 32}]
        for b in r.BOARDS:
            m = r.images_manifest(b, self.ota(), mods)
            names = [e["name"] for e in m["packages"]]
            self.assertEqual(names[0], b)
            for n in names[1:-1]:
                self.assertTrue(n.startswith(b + "-"), n)
            self.assertEqual(m["packages"][-1]["kind"], "module")
            vs = [n[len(b) + 1:] for n in names[1:-1]]
            self.assertEqual(sorted(vs), sorted(r.VARIANTS.get(b, {})))

    def test_a_variant_name_reads_back_to_its_features(self):
        # What the device does with a name (core/featset): parse it back into the
        # set build.sh was asked for.
        import features as F
        for b, vs in r.VARIANTS.items():
            for v, args in vs.items():
                w = [args[i + 1] for i in range(len(args)) if args[i] == "--with"]
                wo = [args[i + 1] for i in range(len(args)) if args[i] == "--without"]
                chosen, _ = F.resolve(b, with_=",".join(w), without=",".join(wo))
                self.assertEqual(F.variant(b, chosen), v)



class SystemPackages(unittest.TestCase):
    """A build's system packages (os/core/sysapps.h): one list per processor, at a
    path of the build's own, in the shape update_system_run reads."""
    APPS = [("top", b"\x7fELF top"), ("fetch", b"\x7fELF fetch" * 100), ("settings", b"\x7fELF settings")]

    def test_the_list_names_this_build_and_each_checksum(self):
        m = r.sys_manifest("2.0.950", "armv8m", self.APPS)
        self.assertEqual([e["name"] for e in m["packages"]], ["top", "fetch", "settings"])
        for (n, data), e in zip(self.APPS, m["packages"]):
            self.assertEqual(e["ver"], "2.0.950")
            self.assertEqual(e["kind"], "system")
            self.assertEqual(e["arch"], "armv8m")
            self.assertEqual(e["size"], len(data))
            self.assertEqual(e["sha256"], hashlib.sha256(data).hexdigest())
            # Where firmware looks: beside latest.json, under the build and processor
            # (core/sysapps.cpp, sysapps_list_url, puts the list one level up).
            self.assertEqual(e["url"], r.RAW + "sys/2.0.950/armv8m/%s.app" % n)

    def test_each_processor_reads_from_its_own_boards(self):
        # The ESP32-S3's are built into its firmware (RPC_SYSAPPS_BUILTIN): none to publish.
        self.assertEqual(set(r.SYS_TARGETS), {"armv6m", "armv8m"})
        self.assertEqual(sorted(r.SYS_TARGETS["armv6m"] + r.SYS_TARGETS["armv8m"]),
                         sorted(b for b in r.BOARDS if b not in r.ESP_BOARDS))
        self.assertTrue(r.sys_app_path("pico", "armv6m", "top", "/x").endswith("os/build_pico/apps/top.app"))
        self.assertTrue(r.sys_app_path("pico2_w", "armv8m", "top", "/x").endswith("os/build_pico2_w/apps/armv8m/top.app"))

    def test_the_build_list_is_read(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "os", "build_pico"))
            open(os.path.join(d, "os", "build_pico", "sysapps.txt"), "w").write("2.0.950\ntop;fetch;settings\n")
            self.assertEqual(r.sys_read_list("pico", d), ("2.0.950", ["top", "fetch", "settings"]))

    def test_a_list_firmware_could_not_read_is_refused(self):
        m = {"name": "x", "format": 2, "maintainer": "dash1101", "packages": []}
        big = r.sys_manifest("2.0.950", "armv6m", [("top%d" % i, b"x") for i in range(60)])
        problems = r.check_sizes(m, {}, {"armv6m": big})
        self.assertTrue(problems and "sys/armv6m.json" in problems[0], problems)
        self.assertEqual(r.check_sizes(m, {}, {"armv6m": r.sys_manifest("2.0.950", "armv6m", self.APPS)}), [])


class ReleaseAssets(unittest.TestCase):
    def test_app_files_go_up_in_one_zip(self):
        # GitHub refuses a .app asset ("file extension that is not allowed").
        import zipfile
        with tempfile.TemporaryDirectory() as d:
            for f in ("a.bin", "a.uf2", "x-top.app", "x-fetch.app", "SHA256SUMS", "NOTES.md"):
                open(os.path.join(d, f), "w").write("x")
            names = [os.path.basename(f) for f in r.release_assets(d, "v9")]
            self.assertFalse([n for n in names if n.endswith(".app")])
            self.assertNotIn("NOTES.md", names)
            self.assertIn("rpcortex-v9-system-packages.zip", names)
            z = zipfile.ZipFile(os.path.join(d, "rpcortex-v9-system-packages.zip"))
            self.assertEqual(sorted(z.namelist()), ["x-fetch.app", "x-top.app"])


def _boards(**builds):
    return {"boards": [{"id": b, "status": "verified", "verified_build": n} for b, n in builds.items()]}


class PretestRecord(unittest.TestCase):
    ALL = dict(pico2_w=975, pico_w=975, pico2=975, pico=975, esp32s3=975)

    def test_every_board_on_this_build_passes(self):
        self.assertEqual(r.pretest_record(975, _boards(**self.ALL), lambda vb: self.fail("no diff needed")), [])

    def test_a_missing_or_unverified_board_is_named(self):
        b = dict(self.ALL)
        del b["pico"]
        got = r.pretest_record(975, _boards(**b), lambda vb: [])
        self.assertEqual(len(got), 1)
        self.assertIn("pico:", got[0])

    def test_an_earlier_build_counts_when_only_notes_and_the_record_changed(self):
        b = dict(self.ALL, pico=973)
        self.assertEqual(r.pretest_record(975, _boards(**b), lambda vb: [
            "releases/boards.json", "CHANGELOG.md", "releases/latest.json", "tools/release.py",
            "tools/test_boards.py", ".github/workflows/ci.yml"]), [])

    def test_an_earlier_build_does_not_count_when_the_source_changed(self):
        b = dict(self.ALL, pico=973)
        got = r.pretest_record(975, _boards(**b), lambda vb: ["releases/boards.json", "os/shell/net.cpp",
                                                               "tools/features.py"])
        self.assertEqual(len(got), 1)
        self.assertIn("os/shell/net.cpp, tools/features.py", got[0])

    def test_a_build_not_on_this_branch_or_a_later_one_does_not_count(self):
        self.assertTrue(r.pretest_record(975, _boards(**dict(self.ALL, pico=970)), lambda vb: None))
        self.assertTrue(r.pretest_record(975, _boards(**dict(self.ALL, pico=976)), lambda vb: []))

    def test_the_tools_a_build_runs_are_inside_the_image(self):
        for p in ("tools/features.py", "tools/pkgbuild.py", "tools/fatapp.py", "build.sh", "os/CMakeLists.txt"):
            self.assertFalse(r.not_in_image(p), p)
        for p in ("tools/check.py", "tools/test_check.py", "docs/FEATURES.md", "README.md", "releases/x.bin",
                  "check", "os/host/run_all.sh", "LICENSE", "emu/run-tests.sh", "tools/size-guard.py"):
            self.assertTrue(r.not_in_image(p), p)


class StaleImages(unittest.TestCase):
    def test_the_esp32_whole_image_is_kept(self):
        self.assertIn("rpcortex-v2-esp32s3.factory.bin", r.published_files())
        self.assertIn("rpcortex-v2-esp32s3.bin", r.published_files())

    def test_an_image_no_target_produces_is_found_and_the_rest_are_kept(self):
        with tempfile.TemporaryDirectory() as d:
            keep = sorted(r.published_files())
            for f in keep + ["rpcortex-v2-pico_w-btc.bin", "rpcortex-v2-pico_w-btc.uf2", "latest.json"]:
                open(os.path.join(d, f), "w").close()
            self.assertEqual([os.path.basename(p) for p in r.stale_images(d)],
                             ["rpcortex-v2-pico_w-btc.bin", "rpcortex-v2-pico_w-btc.uf2"])
        self.assertIn("rpcortex-v2-pico_w-btc-nosd.bin", r.published_files())
        self.assertNotIn("rpcortex-v2-pico2_w-nobt.uf2", r.published_files())    # only in its own list


class Criteria(unittest.TestCase):
    def test_the_stable_table_is_read_from_releasing_md(self):
        rows = r.criteria_rows(open(r.RELEASING).read())
        self.assertEqual([n for n, *_ in rows], list(range(1, len(rows) + 1)))
        self.assertGreaterEqual(len(rows), 10)
        self.assertIn("host suites", rows[0][1])


def fake_image(var, build="999", esp=False):
    """Bytes that pass for a built image: the version string release.py looks for and
    the variant marker, after an ESP image header when `esp`."""
    head = b"\xe9\x05\x02\x40" + b"\0" * 8 + b"\x09\x00" if esp else b""
    return head + b"\0" * 300 + ("2.0.%s\0" % build).encode() + ("rpcimage:%s\0" % (var or "standard")).encode() + b"\xff" * 64


class Esp32Board(unittest.TestCase):
    """The ESP32-S3 is a board of the release: flashed from a computer with esptool,
    from its whole image (bootloader, partition table and app: .factory.bin at offset
    0), and updated from the app alone (.bin), as a Pico has its .uf2 and .bin."""
    V = {"major": "2", "minor": "0", "suffix": "-beta", "codename": "Vela II"}

    def test_it_is_a_board_of_the_release(self):
        self.assertIn("esp32s3", r.BOARDS)
        self.assertEqual(r.ESP_BOARDS, ("esp32s3",))
        self.assertIn(("esp32s3", ""), r.targets())

    def test_each_board_says_its_processor(self):
        self.assertEqual([r.board_arch(b) for b in ("pico", "pico_w", "pico2", "pico2_w", "esp32s3")],
                         ["armv6m", "armv6m", "armv8m", "armv8m", "xtensa"])

    def test_the_files_of_each_board(self):
        self.assertEqual(r.image_files("esp32s3", "", "/x"),
                         [("bin", "/x/out/rpcortex-v2-esp32s3.bin"),
                          ("factory", "/x/out/rpcortex-v2-esp32s3.factory.bin")])
        self.assertEqual(r.image_files("pico_w", "nobt", "/x"),
                         [("bin", "/x/out/rpcortex-v2-pico_w-nobt.bin"),
                          ("uf2", "/x/out/rpcortex-v2-pico_w-nobt.uf2")])
        self.assertEqual(r.flash_ext("esp32s3"), ".factory.bin")
        self.assertEqual(r.flash_ext("pico2"), ".uf2")

    def write_out(self, d, build="999"):
        os.makedirs(os.path.join(d, "out"))
        for b, var in r.targets():
            for kind, path in r.image_files(b, var, d):
                data = fake_image(var, build, esp=b in r.ESP_BOARDS)
                if kind == "uf2":
                    data = uf2(data)
                open(path, "wb").write(data)

    def test_gather_lists_the_esp_app_for_updates_and_the_whole_image_for_computers(self):
        with tempfile.TemporaryDirectory() as d:
            self.write_out(d)
            assets, ota = r.gather_images(self.V, "999", root=d)
            app = open(os.path.join(d, "out", "rpcortex-v2-esp32s3.bin"), "rb").read()
            whole = open(os.path.join(d, "out", "rpcortex-v2-esp32s3.factory.bin"), "rb").read()
        e = [x for x in ota if x["name"] == "esp32s3"]
        self.assertEqual(len(e), 1)
        e = e[0]
        self.assertEqual(e["arch"], "xtensa")
        self.assertEqual(e["url"], r.RAW + "rpcortex-v2-esp32s3.bin")
        self.assertEqual((e["size"], e["sha256"]), (len(app), hashlib.sha256(app).hexdigest()))
        self.assertEqual(e["ver"], "2.0.999")
        mine = {a["kind"]: a for a in assets if a["board"] == "esp32s3"}
        self.assertEqual(sorted(mine), ["bin", "factory"], "no .uf2 for the ESP32-S3")
        self.assertEqual(mine["factory"]["file"], "rpcortex-v2.0.999-beta-esp32s3.factory.bin")
        self.assertEqual(mine["factory"]["sha256"], hashlib.sha256(whole).hexdigest())
        self.assertEqual(mine["factory"]["url"], r.REPO_URL + "/releases/download/v2.0.999-beta/"
                         "rpcortex-v2.0.999-beta-esp32s3.factory.bin")
        self.assertEqual(mine["bin"]["file"], "rpcortex-v2.0.999-beta-esp32s3.bin")
        # And the Picos are as they were.
        arch = {x["name"]: x["arch"] for x in ota}
        self.assertEqual((arch["pico"], arch["pico_w"], arch["pico2"], arch["pico2_w"]),
                         ("armv6m", "armv6m", "armv8m", "armv8m"))
        self.assertEqual(sorted(a["kind"] for a in assets if a["board"] == "pico2" and "variant" not in a), ["bin", "uf2"])
        self.assertIn("esp32s3", [x["name"] for x in r.latest_entries(ota)])

    def test_a_milestone_entry_names_its_codename_once(self):
        # The title of a milestone carries the codename in quotes; the entry's
        # description added it again ('v2.0.999 "Vela II" Vela II for pico').
        final = dict(self.V, suffix="")
        with tempfile.TemporaryDirectory() as d:
            self.write_out(d)
            _, ota = r.gather_images(final, "999", root=d)
            _, beta = r.gather_images(self.V, "999", root=d)
        desc = {x["name"]: x["desc"] for x in ota}
        self.assertEqual(desc["pico"], "RPCortex v2.0.999 %s for pico" % final["codename"])
        self.assertEqual(desc["pico"].count(final["codename"]), 1)
        self.assertEqual({x["name"]: x["desc"] for x in beta}["pico"],
                         "RPCortex v2.0.999-beta %s for pico" % final["codename"])

    def test_gather_refuses_an_esp_image_of_another_build_or_variant(self):
        with tempfile.TemporaryDirectory() as d:
            self.write_out(d)
            open(os.path.join(d, "out", "rpcortex-v2-esp32s3.factory.bin"), "wb").write(fake_image("nossh", esp=True))
            with self.assertRaises(SystemExit) as cm:
                r.gather_images(self.V, "999", root=d)
            self.assertIn("nossh", str(cm.exception))
        with tempfile.TemporaryDirectory() as d:
            self.write_out(d)
            open(os.path.join(d, "out", "rpcortex-v2-esp32s3.bin"), "wb").write(fake_image("", "998", esp=True))
            with self.assertRaises(SystemExit) as cm:
                r.gather_images(self.V, "999", root=d)
            self.assertIn("esp32s3", str(cm.exception))
        with tempfile.TemporaryDirectory() as d:
            self.write_out(d)
            os.remove(os.path.join(d, "out", "rpcortex-v2-esp32s3.factory.bin"))
            with self.assertRaises(SystemExit):
                r.gather_images(self.V, "999", root=d)
            # A dry run before anything is built skips what is not there yet.
            assets, ota = r.gather_images(self.V, "999", root=d, lenient=True)
            self.assertNotIn("esp32s3", [x["name"] for x in ota])

    def test_the_notes_say_how_each_board_is_flashed(self):
        e = {"summary": "S.", "notes": {k: [] for k, _ in r.SECTIONS},
             "assets": [{"kind": "uf2", "board": "pico2_w", "file": "p.uf2", "size": 2048},
                        {"kind": "bin", "board": "esp32s3", "file": "e.bin", "size": 1024},
                        {"kind": "factory", "board": "esp32s3", "file": "e.factory.bin", "size": 4096}]}
        boards = {"boards": [{"id": "pico2_w", "name": "Pico 2 W", "verified_build": 990},
                             {"id": "esp32s3", "name": "ESP32-S3", "verified_build": 990}]}
        body = r.render_notes(e, boards)
        self.assertIn("| ESP32-S3 | `e.factory.bin` | 4 KB | yes, build 990 |", body)
        self.assertNotIn("`e.bin`", body)
        self.assertIn("rpc flash", body)
        self.assertIn("esptool", body)

    def test_the_marker_is_read_out_of_the_whole_image(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "rpcortex-v2-esp32s3.factory.bin")
            open(p, "wb").write(b"\xe9" + b"\xff" * 0x10000 + fake_image("nossh", esp=True))
            self.assertIn("custom image (nossh)", r.not_standard("esp32s3", p))
            self.assertIn("./build.sh esp32s3", r.not_standard("esp32s3", p))
            open(p, "wb").write(b"\xe9" + b"\xff" * 0x10000 + fake_image("", esp=True))
            self.assertIsNone(r.not_standard("esp32s3", p))


class CustomImage(unittest.TestCase):
    """`release.py image`: builds with build.sh, names the file features.py names, publishes nothing."""

    def run_image(self, argv, rc=0):
        import io
        import contextlib
        from types import SimpleNamespace
        calls = []
        real = r.subprocess.call
        r.subprocess.call = lambda cmd, cwd=None: (calls.append(cmd), rc)[1]
        out = io.StringIO()
        try:
            a = SimpleNamespace(what=argv[0] if argv else None, with_="", without="")
            for k, v in zip(argv[1::2], argv[2::2]):
                setattr(a, "with_" if k == "--with" else "without", v)
            with contextlib.redirect_stdout(out):
                code = r.cmd_image(a)
        finally:
            r.subprocess.call = real
        return code, calls, out.getvalue()

    def test_no_argument_lists_the_presets_and_builds_nothing(self):
        code, calls, out = self.run_image([])
        self.assertEqual((code, calls), (0, []))
        self.assertIn("media-player", out)

    def test_the_preset_is_the_build_that_was_flashed(self):
        code, calls, out = self.run_image(["media-player"])
        self.assertEqual(code, 0)
        self.assertEqual(calls, [["./build.sh", "pico_w", "--with", "btclassic,btaudio,drivers,bigslot",
                                  "--without", "blelink"]])
        self.assertIn("Not published", out)

    def test_extra_features_are_added_to_a_preset(self):
        _, calls, _ = self.run_image(["media-player", "--without", "sd"])
        self.assertIn("blelink,sd", calls[0])

    def test_any_board_and_a_bad_feature_is_refused_before_a_build(self):
        code, calls, _ = self.run_image(["pico2", "--with", "drivers"])
        self.assertEqual((code, calls[0][:2]), (0, ["./build.sh", "pico2"]))
        code, calls, _ = self.run_image(["pico_w", "--with", "bogus"])
        self.assertEqual((code, calls), (1, []))

    def test_a_failed_build_is_a_failure(self):
        code, _, _ = self.run_image(["media-player"], rc=2)
        self.assertEqual(code, 1)


if __name__ == "__main__":
    unittest.main()
