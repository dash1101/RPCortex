#!/usr/bin/env python3
"""Checks for tools/features.py: what a board's standard image has, what --with and
--without turn into, what a custom image is called, and the marker a release reads."""
import json, os, shlex, subprocess, sys, tempfile, unittest
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import features as F

HERE = os.path.dirname(os.path.abspath(__file__))


def run(*args):
    p = subprocess.run([sys.executable, os.path.join(HERE, "features.py")] + list(args),
                       capture_output=True, text=True)
    return p.returncode, p.stdout, p.stderr


class Standard(unittest.TestCase):
    def test_every_board_gets_what_it_can_have(self):
        self.assertEqual(F.standard("pico2_w"), ["wifi", "bluetooth", "blelink", "btclassic", "btaudio", "ssh", "tunnel", "sd", "peripherals", "tabs"])
        # The Pico W has SSH and Bluetooth LE, and leaves Bluetooth Classic out to make room.
        self.assertEqual(F.standard("pico_w"), ["wifi", "bluetooth", "blelink", "ssh", "sd"])
        self.assertEqual(F.standard("pico2"), ["sd", "peripherals", "tabs"])
        # microSD on every board; the Pico leaves the add-on drivers out (the smallest slot).
        self.assertEqual(F.standard("pico"), ["sd"])
        chosen, _ = F.resolve("pico", with_="peripherals")
        self.assertEqual(chosen, ["sd", "peripherals"])

    def test_tabs_are_left_out_only_where_the_slot_is_small(self):
        # About 15 KB: the two RP2040 boards leave them out, and can add them.
        for b in ("pico_w", "pico"):
            self.assertNotIn("tabs", F.standard(b))
            chosen, _ = F.resolve(b, with_="tabs")
            self.assertEqual(F.variant(b, chosen), "tabs")
        for b in ("pico2_w", "pico2"):
            chosen, _ = F.resolve(b, without="tabs")
            self.assertEqual(F.variant(b, chosen), "notabs")

    def test_the_standard_image_has_no_name_of_its_own(self):
        for b in F.BOARDS:
            self.assertEqual(F.variant(b, F.standard(b)), "")

    def test_development_packages_are_never_standard(self):
        for b in F.BOARDS:
            self.assertNotIn("devpkgs", F.standard(b))

    def test_plain_boards_cannot_have_a_radio_or_ssh(self):
        for b in ("pico", "pico2"):
            for f in ("wifi", "bluetooth", "ssh"):
                with self.assertRaises(F.FeatureError):
                    F.resolve(b, with_=f)

    def test_an_unknown_board_or_feature_is_refused(self):
        with self.assertRaises(F.FeatureError):
            F.standard("esp32c6")
        with self.assertRaises(F.FeatureError):
            F.resolve("pico2_w", without="lidar")


class Esp32(unittest.TestCase):
    # The port so far: Wi-Fi and SSH, nothing else (ESP32.md).
    def test_standard_image(self):
        self.assertEqual(F.standard("esp32s3"), ["wifi", "ssh", "tabs"])
        self.assertEqual(F.variant("esp32s3", F.standard("esp32s3")), "")

    def test_what_is_not_ported_cannot_be_asked_for(self):
        for f in ("bluetooth", "btclassic", "btaudio", "sd", "peripherals", "devpkgs"):
            with self.assertRaises(F.FeatureError):
                F.resolve("esp32s3", with_=f)

    def test_without_wifi(self):
        chosen, _ = F.resolve("esp32s3", without="wifi")
        self.assertEqual(chosen, ["tabs"])
        self.assertEqual(F.variant("esp32s3", chosen), "nowifi")
        chosen, _ = F.resolve("esp32s3", without="ssh")
        self.assertEqual((chosen, F.variant("esp32s3", chosen)), (["wifi", "tabs"], "nossh"))

    def test_not_in_the_released_boards(self):
        self.assertNotIn("esp32s3", F.BOARDS)


class Resolve(unittest.TestCase):
    def test_leaving_out_bluetooth(self):
        chosen, notes = F.resolve("pico2_w", without="bluetooth")
        self.assertEqual(chosen, ["wifi", "ssh", "tunnel", "sd", "peripherals", "tabs"])
        self.assertEqual(F.variant("pico2_w", chosen), "nobt")
        self.assertEqual(notes, [])

    def test_leaving_out_wifi_takes_bluetooth_and_ssh_with_it(self):
        chosen, _ = F.resolve("pico2_w", without="wifi")
        self.assertEqual(chosen, ["sd", "peripherals", "tabs"])
        # -nowifi already says there is no Bluetooth or SSH; they are not named twice.
        self.assertEqual(F.variant("pico2_w", chosen), "nowifi")

    def test_bluetooth_without_wifi_is_refused(self):
        with self.assertRaises(F.FeatureError):
            F.resolve("pico_w", with_="bluetooth", without="wifi")

    def test_both_radios_named(self):
        chosen, _ = F.resolve("pico_w", without="wifi,bluetooth")
        self.assertEqual(chosen, ["sd"])
        self.assertEqual(F.variant("pico_w", chosen), "nowifi")

    def test_names_are_forgiving(self):
        a, _ = F.resolve("pico2_w", without=["BT", "Wi-Fi"])
        b, _ = F.resolve("pico2_w", without="bluetooth,wifi")
        c, _ = F.resolve("pico2_w", without=" wifi , bluetooth ")
        self.assertEqual(a, b)
        self.assertEqual(b, c)

    def test_ssh_without_wifi_is_refused_when_asked_for(self):
        with self.assertRaises(F.FeatureError):
            F.resolve("pico2_w", with_="ssh", without="wifi")

    def test_ssh_without_wifi_is_switched_off_for_cmake(self):
        chosen, notes = F.resolve("pico2_w", with_="ssh", without="wifi", strict=False)
        self.assertNotIn("ssh", chosen)
        self.assertTrue(any("ssh" in n for n in notes))

    def test_classic_can_be_added_on_a_pico_w(self):
        chosen, _ = F.resolve("pico_w", with_="btclassic")
        self.assertIn("btclassic", chosen)
        self.assertEqual(F.variant("pico_w", chosen), "btc")

    def test_audio_brings_classic_with_it(self):
        chosen, _ = F.resolve("pico_w", with_="btaudio")
        self.assertIn("btclassic", chosen)
        self.assertIn("btaudio", chosen)
        self.assertEqual(F.variant("pico_w", chosen), "bta")
        with self.assertRaises(F.FeatureError):
            F.resolve("pico_w", with_="btaudio", without="btclassic")

    def test_classic_alone_on_a_pico_w_keeps_ssh_and_sd(self):
        chosen, _ = F.resolve("pico_w", with_="btclassic")
        self.assertNotIn("btaudio", chosen)
        self.assertIn("ssh", chosen)
        self.assertIn("sd", chosen)

    def test_no_classic_means_no_audio(self):
        chosen, _ = F.resolve("pico2_w", without="btclassic")
        self.assertNotIn("btaudio", chosen)

    def test_no_bluetooth_means_no_classic(self):
        chosen, _ = F.resolve("pico2_w", without="bluetooth")
        self.assertNotIn("btclassic", chosen)
        self.assertEqual(F.variant("pico2_w", chosen), "nobt")

    def test_asking_both_ways_is_refused(self):
        with self.assertRaises(F.FeatureError):
            F.resolve("pico2_w", with_="sd", without="sd")

    def test_leaving_out_what_a_board_does_not_have_is_a_note_not_an_error(self):
        chosen, notes = F.resolve("pico", without="wifi")
        self.assertEqual(chosen, F.standard("pico"))
        self.assertEqual(F.variant("pico", chosen), "")
        self.assertEqual(len(notes), 1)

    def test_adding_the_development_packages(self):
        chosen, _ = F.resolve("pico", with_="dev")
        self.assertEqual(F.variant("pico", chosen), "dev")
        chosen, _ = F.resolve("pico2_w", with_="devpkgs", without="peripherals")
        self.assertEqual(F.variant("pico2_w", chosen), "noperiph-dev")

    def test_every_option_reaches_cmake(self):
        args = F.cmake_args(F.resolve("pico2_w", without="bluetooth")[0])
        self.assertEqual(len(args), len(F.FEATURES))
        self.assertIn("-DRPC_FEATURE_BLUETOOTH=OFF", args)
        self.assertIn("-DRPC_FEATURE_WIFI=ON", args)
        self.assertIn("-DRPC_DEV_PACKAGES=OFF", args)


class ForBuildSh(unittest.TestCase):
    def test_resolve_prints_what_build_sh_evaluates(self):
        rc, out, err = run("resolve", "pico2_w", "--with", "", "--without", ",bluetooth")
        self.assertEqual(rc, 0, err)
        env = dict(line.split("=", 1) for line in out.strip().splitlines())
        self.assertEqual(shlex.split(env["FEAT_TAG"]), ["nobt"])
        self.assertIn("-DRPC_FEATURE_BLUETOOTH=OFF", shlex.split(env["FEAT_CMAKE"])[0].split())

    def test_resolve_fails_with_a_reason(self):
        rc, out, err = run("resolve", "pico", "--with", "wifi")
        self.assertNotEqual(rc, 0)
        self.assertEqual(out, "")
        self.assertIn("wifi cannot be built for pico", err)

    def test_cmake_writes_settings_and_defaults_what_it_was_not_given(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "features.cmake")
            rc, _, err = run("cmake", "pico_w", out, "RPC_FEATURE_BLUETOOTH=OFF")
            self.assertEqual(rc, 0, err)
            with open(out) as fh:
                text = fh.read()
        self.assertIn("set(RPC_FEATURE_WIFI ON)", text)
        self.assertIn("set(RPC_FEATURE_BLUETOOTH OFF)", text)
        self.assertIn("set(RPC_FEATURE_SD ON)", text)
        self.assertIn("set(RPC_CAN_SD 1)", text)
        self.assertIn("set(RPC_CAN_WIFI 1)", text)
        self.assertIn("set(RPC_DEV_PACKAGES OFF)", text)
        self.assertIn('set(RPC_FEATURE_VARIANT "nobt")', text)
        # SSH is the option the SSH work added, RPC_SSH; standard on a Pico W now.
        self.assertIn("set(RPC_SSH ON)", text)
        # Classic needs Bluetooth, and is not in a Pico W's standard image anyway.
        self.assertIn("set(RPC_FEATURE_BT_CLASSIC OFF)", text)
        self.assertIn("set(RPC_STD_BT_CLASSIC 0)", text)
        self.assertIn("set(RPC_CAN_SSH 1)", text)
        self.assertIn("set(RPC_STD_SSH 1)", text)

    def test_without_wifi_cmake_gets_ssh_off(self):
        args = F.cmake_args(F.resolve("pico2_w", without="wifi")[0])
        self.assertIn("-DRPC_SSH=OFF", args)
        self.assertIn("-DRPC_SSH=ON", F.cmake_args(F.standard("pico2_w")))

    def test_cmake_refuses_a_feature_the_board_cannot_have(self):
        with tempfile.TemporaryDirectory() as d:
            rc, _, err = run("cmake", "pico2", os.path.join(d, "f.cmake"), "RPC_FEATURE_WIFI=ON")
        self.assertNotEqual(rc, 0)
        self.assertIn("wifi", err)


class Marker(unittest.TestCase):
    def test_reads_the_variant_out_of_an_image(self):
        img = b"\x00" * 100 + b"rpcimage:nowifi-nobt\x00more" + b"\xff" * 10
        self.assertEqual(F.image_variant(img), "nowifi-nobt")
        self.assertEqual(F.image_variant(b"xx rpcimage:standard\x00"), "standard")

    def test_an_image_without_a_marker(self):
        self.assertIsNone(F.image_variant(b"\x00" * 64))


class Sizes(unittest.TestCase):
    def test_saving_is_standard_minus_variant(self):
        s = {"boards": {"pico_w": {"standard": {"flash": 1000, "ram": 500},
                                   "variants": {"nobt": {"flash": 600, "ram": 300}}}}}
        self.assertEqual(F.saving(s, "pico_w", "nobt"), (400, 200))
        self.assertIsNone(F.saving(s, "pico_w", "nowifi"))
        self.assertIsNone(F.saving(None, "pico", "noperiph"))

    def test_headroom_and_an_image_that_does_not_fit(self):
        s = {"boards": {"pico_w": {"standard": {"flash": 820 * 1024, "ram": 0, "slot": 832 * 1024},
                                   "variants": {"nobt": {"flash": 700 * 1024, "ram": 0},
                                                "dev": {"flash": 851 * 1024, "ram": 0, "fits": False}}}}}
        self.assertIn("12 KB -> 132 KB", F.describe_saving(s, "pico_w", F.feature("bluetooth")))
        dev = F.describe_saving(s, "pico_w", F.feature("devpkgs"))
        self.assertIn("adds 31 KB", dev)
        self.assertIn("does NOT fit", dev)

    def test_measure_covers_every_feature_both_ways_on_every_board(self):
        # Every feature a board can have is measured: left out where its standard image
        # has it, added where it does not. A feature whose default depends on the board
        # (tabs, tunnel, btclassic, peripherals) used to be measured only one way, so
        # the RP2040 boards never got a figure for adding it.
        tags = {b: set() for b in F.ALL_BOARDS}
        for w, wo in F.measured_variants():
            for b in F.ALL_BOARDS:
                try:
                    chosen, _ = F.resolve(b, w, wo)
                except F.FeatureError:
                    continue
                tags[b].add(F.variant(b, chosen))
        for b in F.ALL_BOARDS:
            std = F.standard(b)
            for f in F.FEATURES:
                if b not in f.boards:
                    continue
                want = ("no" + f.tag) if f.name in std else None
                if want:
                    self.assertIn(want, tags[b], "%s %s" % (b, f.name))
                else:
                    chosen, _ = F.resolve(b, with_=f.name)
                    self.assertIn(F.variant(b, chosen), tags[b], "%s %s" % (b, f.name))

    def test_every_name_means_one_thing(self):
        # A feature's name or alias, a module's name, alias or package: each names exactly
        # one thing, on a computer (build.sh) and on the board (features add) alike.
        # "drivers" was an alias of peripherals when the drivers feature arrived, and
        # "pnp" one of drivers while it is also the scan module's package.
        seen = {}
        for f in F.FEATURES:
            for n in (f.name,) + tuple(f.aliases):
                self.assertNotIn(n, seen, "%s names both %s and %s" % (n, seen.get(n), f.name))
                seen[n] = f.name
        for m in F.MODULES:
            for n in {m.name, m.package} | set(m.aliases):
                self.assertNotIn(n, seen, "%s names both %s and module %s" % (n, seen.get(n), m.name))
                seen[n] = m.name

    def test_the_list_prints_without_sizes(self):
        rc, out, err = run("list")
        self.assertEqual(rc, 0, err)
        for f in F.FEATURES:
            self.assertIn(f.name, out)


class BuildConf(unittest.TestCase):
    """tools/buildconf.py, answered through a pipe, never told to build."""
    def answers(self, text, sizes=None, rc=0):
        # No measured sizes unless a test gives some, so the answers do not depend on
        # the last `tools/features.py measure`.
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "sizes.json")
            if sizes is not None:
                with open(path, "w") as fh:
                    json.dump(sizes, fh)
            p = subprocess.run([sys.executable, os.path.join(HERE, "buildconf.py")], input=text,
                               capture_output=True, text=True, timeout=30,
                               env=dict(os.environ, RPC_FEATURE_SIZES=path))
        self.assertEqual(p.returncode, rc, p.stdout + p.stderr)
        lines = p.stdout.splitlines()
        return lines[lines.index("The command:") + 1].strip(), p.stdout

    def test_enter_everywhere_is_the_standard_image(self):
        cmd, out = self.answers("\n" * 12)
        self.assertEqual(cmd, "./build.sh pico2_w")
        self.assertIn("the standard pico2_w image", out)
        self.assertIn("Not built", out)

    def test_leaving_out_bluetooth_on_a_pico_w(self):
        # board 2; keep Wi-Fi; no Bluetooth (so no Classic question); keep SSH; no
        # package networking; no drivers; no dev packages; do not build
        cmd, out = self.answers("2\n\nn\n\n\n\nn\nn\n")
        self.assertEqual(cmd, "./build.sh pico_w --without bluetooth")
        self.assertIn("rpcortex-v2-pico_w-nobt.uf2", out)
        self.assertIn("Keep SSH?", out)
        self.assertNotIn("Bluetooth Classic?", out)

    def test_adding_classic_on_a_pico_w(self):
        # board; keep Wi-Fi; keep Bluetooth; keep the Studio link; add Classic; keep SSH;
        # no package networking; no drivers; no dev; do not build
        cmd, _ = self.answers("pico_w\n\n\n\ny\n\n\n\n\nn\n")
        self.assertEqual(cmd, "./build.sh pico_w --with btclassic")

    def test_an_image_that_will_not_fit_is_not_offered(self):
        k = 1024
        sizes = {"measured_at": "a test", "boards": {"pico_w": {
            "standard": {"flash": 820 * k, "ram": 0, "slot": 832 * k},
            "variants": {"btc": {"flash": 852 * k, "ram": 0, "fits": False}}}}}
        # Pico W with Classic added; nothing else changed. No "Build it now?" answer
        # is given, and none is needed: it is not offered.
        cmd, out = self.answers("pico_w\n\n\n\ny\n\n\n\n", sizes=sizes, rc=1)
        self.assertEqual(cmd, "./build.sh pico_w --with btclassic")
        self.assertIn("will refuse it", out)
        self.assertNotIn("Build it now?", out)

    def test_no_wifi_means_no_ssh_question(self):
        cmd, out = self.answers("pico2_w\nn\n\n\n\n\nn\n")
        self.assertEqual(cmd, "./build.sh pico2_w --without wifi")
        self.assertNotIn("Keep SSH?", out)

    def test_adding_on_a_pico(self):
        # Keep microSD; peripherals are off on the Pico by default, so declining them adds nothing.
        cmd, _ = self.answers("4\n\nn\nn\nn\ny\nn\n")
        self.assertEqual(cmd, "./build.sh pico --with devpkgs")


if __name__ == "__main__":
    unittest.main()
