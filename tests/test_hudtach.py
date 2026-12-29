"""HUD Tach tests on the host (no car, no QNX toolchain):

  * the C core (src/ht_core.c): gear estimate, config parsing, frame batches (tests/test_core.c)
  * the batch lines are well-formed hudsend stream words and decode with nbte.hudterm
  * the daemon end to end: samples file (rpm kph per line) -> batch lines (a sink file instead of the HUD)

Run: python3 tools/test.py HudTach
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
APP = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(APP, "vendor"))

from nbte import hudterm                                                             # noqa: E402

CFLAGS = ["-std=c11", "-D_DEFAULT_SOURCE", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra", "-Werror",
          "-I", os.path.join(APP, "vendor", "nbte", "c"), "-I", os.path.join(APP, "vendor", "rcbridge", "src"),
          "-I", os.path.join(APP, "src")]
BIN = {}


def setUpModule():
    BIN["dir"] = tempfile.mkdtemp(prefix="hudtach-test-")
    for name, sources in {"core": ["tests/test_core.c", "src/ht_core.c"],
                          "daemon": ["src/hudtach.c", "src/ht_core.c", "vendor/rcbridge/src/hsfz.c"]}.items():
        BIN[name] = os.path.join(BIN["dir"], name)
        subprocess.run(["cc", *CFLAGS, *[os.path.join(APP, source) for source in sources], "-o", BIN[name]],
                       check=True)


def tearDownModule():
    shutil.rmtree(BIN["dir"], ignore_errors=True)


def words(line):
    """[(instance, function, data bytes)] of one batch line."""
    out = []
    for word in line.split():
        instance, function, data = word.split(":")
        out.append((int(instance, 16), int(function, 16), bytes.fromhex(data)))
    return out


def polygons(line, handle):
    """Rectangles (x0, y0, x1, y1) drawn on a handle, in order."""
    rects = []
    for _, function, data in words(line):
        if function == hudterm.IMAGE_ADD_POLYGON and int.from_bytes(data[:2], "big") == handle:
            n = data[5]
            points = [(int.from_bytes(data[6 + 4 * i:8 + 4 * i], "big", signed=True),
                       int.from_bytes(data[8 + 4 * i:10 + 4 * i], "big", signed=True)) for i in range(n)]
            xs, ys = [p[0] for p in points], [p[1] for p in points]
            rects.append((min(xs), min(ys), max(xs), max(ys)))
    return rects


def gear_rects(line):
    """The gear glyph on the twin plane 0x1F; the rpm digits sit right of it, from x 82."""
    return [r for r in polygons(line, 0x1F) if r[0] < 80]


def rpm_rects(line):
    return [r for r in polygons(line, 0x1F) if r[0] >= 80]


class Core(unittest.TestCase):
    def test_c_core(self):
        out = subprocess.run([BIN["core"]], check=True, stdout=subprocess.PIPE).stdout.decode()
        self.assertIn("all hudtach core tests passed", out)


class Daemon(unittest.TestCase):
    def run_daemon(self, samples, conf=""):
        work = tempfile.mkdtemp(dir=BIN["dir"])
        sink = os.path.join(work, "sink")
        with open(os.path.join(work, "samples"), "w") as f:
            f.write("".join("%s\n" % s for s in samples))
        with open(os.path.join(work, "hudtach.conf"), "w") as f:
            f.write("samples=%s/samples\nsink=%s\n%s" % (work, sink,
                                                      conf if "style=" in conf else "style=bar\n" + conf))
        subprocess.run([BIN["daemon"], "serve", "--state", os.path.join(work, "state"), "--dir", work], check=True,
                       timeout=20)
        lines = Path(sink).read_text().splitlines() if os.path.exists(sink) else []
        screen = Path(work, "state", "screen.txt").read_text()
        return lines, screen

    def test_frames_follow_the_engine(self):
        # 40 km/h in 2nd (37.2 rpm/kph), then 3rd, rev into the shift zone, then the same frame twice
        samples = ["1488 40", "1488 40", "1000 40", "1000 40", "6100 245", "6100 245", "6100 245"]
        lines, screen = self.run_daemon(samples)
        for line in lines:
            for instance, function, _ in words(line):
                self.assertEqual(instance, 2)
                self.assertIn(function, (hudterm.SET_VISIBILITY, hudterm.REMOVE_ALL_ITEMS, hudterm.LINE_WIDTH,
                                         hudterm.FILL_COLOR, hudterm.IMAGE_ADD_POLYGON))
        first = words(lines[0])
        self.assertEqual([f for _, f, _ in first[:5]], [hudterm.SET_VISIBILITY] * 5)   # show batch leads
        self.assertEqual(polygons(lines[0], 0x20)[-1], (0, 0, 24, 12))                # 1488 rpm of 7000
        self.assertEqual(gear_rects(lines[0]), [])                                # gear not confirmed yet
        self.assertEqual(len(rpm_rects(lines[0])), 2 + 1 + 5)                     # but the rpm is: "1.5"
        self.assertGreater(len(gear_rects(lines[1])), 1)                          # 2 confirmed
        self.assertTrue(any(f == hudterm.FILL_COLOR and d[2] == 2 for _, f, d in words(lines[-2])))  # shift: orange
        last = words(lines[-1])                                                       # the end: hide
        self.assertEqual([f for _, f, _ in last], [hudterm.REMOVE_ALL_ITEMS] * 2 + [hudterm.SET_VISIBILITY] * 3)
        self.assertEqual(len(lines), 6)          # same frame twice is not sent again
        self.assertIn("6100 rpm  245 km/h", screen)

    def test_hud_gets_the_car_look_by_default(self):
        # the 6WB HUD without style=: the comb, the gear and the rpm digits, as the 6WA draws them in the car
        lines, screen = self.run_daemon(["3000 50 7", "3000 50 7"], "style=comb\n")
        self.assertEqual(len(lines), 2)                                              # the frame, then hide
        handles = {int.from_bytes(d[:2], "big") for _, f, d in words(lines[0]) if f == hudterm.IMAGE_ADD_POLYGON}
        self.assertEqual(handles, {0x1F})                                            # the whole frame in one picture
        self.assertTrue(all(i == 2 for i, _, _ in words(lines[0])))
        comb = polygons(lines[0], 0x1F)
        self.assertEqual(min(r[0] for r in comb), 10)                                # the comb from x 10
        self.assertIn("HUD: ok", screen)

    def visibility(self, line):
        return [(int.from_bytes(d[:2], "big"), d[2]) for _, f, d in words(line) if f == hudterm.SET_VISIBILITY]

    def test_hud_frames_swap_pictures_without_erasing_the_shown_one(self):
        # each frame goes into the hidden picture, which is shown before the other is hidden; nothing is ever
        # removed from the picture on the HUD
        samples = ["1500 50 6", "1500 50 6", "3000 50 6", "3000 50 6", "2000 50 6", "2000 50 6"]
        lines, _ = self.run_daemon(samples, "style=comb\n")
        frames = [l for l in lines if any(f == hudterm.IMAGE_ADD_POLYGON for _, f, _ in words(l))]
        self.assertGreaterEqual(len(frames), 3)
        shown = None
        for line in frames:
            removed = [int.from_bytes(d[:2], "big") for _, f, d in words(line) if f == hudterm.REMOVE_ALL_ITEMS]
            drawn = {int.from_bytes(d[:2], "big") for _, f, d in words(line) if f == hudterm.IMAGE_ADD_POLYGON}
            self.assertEqual(len(drawn), 1)
            new = drawn.pop()
            self.assertNotEqual(new, shown)                                          # never the shown picture
            self.assertEqual(removed, [new])
            vis = [v for v in self.visibility(line) if v[0] in (0x1F, 0x20)]
            self.assertEqual(vis[-2:], [(new, 1), (0x20 if new == 0x1F else 0x1F, 0)])   # on first, then off
            shown = new

    def test_digits_have_their_size_without_a_layout_file(self):
        # a fresh install has no layout.conf: the digits at 100 %, not squashed to dots
        lines, _ = self.run_daemon(["3000 50 7", "3000 50 7"], "style=comb\nlayout=/nonexistent/layout.conf\n")
        gear = gear_rects(lines[0])
        self.assertTrue(gear)
        self.assertGreaterEqual(max(r[3] for r in gear) - min(r[1] for r in gear), 15)

    def test_strip_layout_draws_the_bar_alone(self):
        work = tempfile.mkdtemp(dir=BIN["dir"])
        layout = os.path.join(work, "layout.conf")
        with open(layout, "w") as f:
            f.write("strip=1\n")
        cases = [("display=6wa", 0, 5), ("style=bar", 2, 0x20),
                 ("style=comb", 2, 0x1F), ("display=cluster", 0, 0x20)]
        for config, instance, plane in cases:
            with self.subTest(config=config):
                lines, _ = self.run_daemon(["3000 50 7", "3000 50 7"], "%s\nlayout=%s\n" % (config, layout))
                drawn = {(i, int.from_bytes(d[:2], "big")) for line in lines for i, f, d in words(line)
                         if f == hudterm.IMAGE_ADD_POLYGON}
                self.assertEqual(drawn, {(instance, plane)})
                if plane == 0x1F:
                    comb = polygons(lines[0], plane)
                    self.assertLessEqual(len(comb), 2)
                    self.assertTrue(all(r[1] >= 40 for r in comb))
                    self.assertEqual(min(r[0] for r in comb), 10)

    def test_owner_settings_override_defaults_in_fresh_state(self):
        layout = os.path.join(tempfile.mkdtemp(dir=BIN["dir"]), "layout.conf")
        conf = "display=6wa\nstyle=bar\nlayout=%s\n" % layout
        for enabled in (0, 0, 1):
            with open(layout, "w") as f:
                f.write("display=hud\nstyle=comb\nenabled=%d\n" % enabled)
            lines, screen = self.run_daemon(["3000 50 7"] * 2, conf)
            if enabled:
                self.assertTrue(polygons(lines[0], 0x1F))
                self.assertTrue(all(i == 2 for i, _, _ in words(lines[0])))
            else:
                self.assertEqual(lines, [])
                self.assertIn("Tachometer: off", screen)

    def test_nav_hint_keeps_a_strip_at_the_top(self):
        # PlayNav's claim "share" from the start (the tachometer starts during a hint): a thin comb along the top of
        # the twin picture; the plane already holds the hint's arrow, so it is neither emptied nor drawn on;
        # "yielded" tells PlayNav how many rows we keep
        nav = tempfile.mkdtemp(dir=BIN["dir"])
        with open(os.path.join(nav, "hud"), "w") as f:
            f.write("share\n")
        lines, _ = self.run_daemon(["3000 50 7", "3000 50 7", "5000 50 7", "5000 50 7", "5000 50 7"],
                                   "style=comb\nnav=%s\n" % nav)
        self.assertTrue(lines)
        first = words(lines[0])
        self.assertEqual(int.from_bytes(first[0][2][:2], "big"), 0x1F)
        for line in lines:
            self.assertEqual(polygons(line, 0x20), [])                               # the arrow's plane: never ours
            self.assertNotIn((hudterm.REMOVE_ALL_ITEMS, 0x20),
                             [(f, int.from_bytes(d[:2], "big")) for _, f, d in words(line)])   # nor emptied
            for r in polygons(line, 0x1F):
                self.assertLessEqual(r[3], 9)                                        # the top 10 rows only
        self.assertGreater(len(lines), 1)                                            # 3000 -> 5000: teeth added
        self.assertNotIn(hudterm.REMOVE_ALL_ITEMS, [f for _, f, _ in words(lines[1])])

    def test_nav_hint_without_share_hands_the_hud_over(self):
        nav = tempfile.mkdtemp(dir=BIN["dir"])
        with open(os.path.join(nav, "hud"), "w") as f:
            f.write("")
        lines, _ = self.run_daemon(["3000 50 7"] * 4, "style=comb\nnav=%s\n" % nav)
        self.assertEqual(lines, [])                                                  # nothing shown, nothing drawn

    def test_stale_nav_claim_is_ignored(self):
        nav = tempfile.mkdtemp(dir=BIN["dir"])
        with open(os.path.join(nav, "hud"), "w") as f:
            f.write("share\n")
        dead = subprocess.Popen(["true"])
        dead.wait()
        with open(os.path.join(nav, "playnav.pid"), "w") as f:
            f.write("%d\n" % dead.pid)                                             # PlayNav gone, the claim left
        lines, _ = self.run_daemon(["3000 50 7", "3000 50 7"], "style=comb\nnav=%s\n" % nav)
        self.assertGreater(len(polygons(lines[0], 0x1F)), 3)                         # the full frame

    def test_show_sport_hides_it_outside_sport(self):
        drive = os.path.join(tempfile.mkdtemp(dir=BIN["dir"]), "drive")
        def mode(n):
            with open(drive, "w") as f:
                f.write("v=1 seq=1 t=%d mode=%d name=x\n" % (int(time.time()), n))
        mode(3)                                                                       # COMFORT: nothing drawn
        lines, screen = self.run_daemon(["3000 50 7", "3000 50 7"], "show=sport\ndrive=%s\n" % drive)
        self.assertEqual(lines, [])
        self.assertIn("Hidden until SPORT, now basic (3)", screen)
        mode(42)                                                 # a number we do not know: shown, not hidden
        lines, screen = self.run_daemon(["3000 50 7", "3000 50 7"], "show=sport\ndrive=%s\n" % drive)
        self.assertEqual(len(lines), 2)
        self.assertIn("mode unknown (42)", screen)
        mode(4)                                                                       # SPORT: the usual frame
        lines, _ = self.run_daemon(["3000 50 7", "3000 50 7"], "show=sport\ndrive=%s\n" % drive)
        self.assertEqual(len(lines), 2)
        layout = os.path.join(os.path.dirname(drive), "layout.conf")              # the setting kept in /var/opt
        with open(layout, "w") as f:
            f.write("bar_x=0\nshow=sport\n")
        mode(3)
        lines, _ = self.run_daemon(["3000 50 7", "3000 50 7"], "layout=%s\ndrive=%s\n" % (layout, drive))
        self.assertEqual(lines, [])
        lines, _ = self.run_daemon(["3000 50 7", "3000 50 7"], "drive=%s\n" % drive)    # default: Sport only
        self.assertEqual(lines, [])
        lines, screen = self.run_daemon(["3000 50 7", "3000 50 7"], "show=always\ndrive=%s\n" % drive)
        self.assertEqual(len(lines), 2)
        self.assertIn("gear D", screen)                                            # COMFORT: D, not the number
        mode(4)
        _, screen = self.run_daemon(["3000 50 7", "3000 50 7"], "show=always\ndrive=%s\n" % drive)
        self.assertNotIn("gear D", screen)
        mode(3)
        os.unlink(drive)                                                              # no mode known: shown
        lines, _ = self.run_daemon(["3000 50 7", "3000 50 7"], "show=sport\ndrive=%s\n" % drive)
        self.assertEqual(len(lines), 2)

    def test_nothing_until_the_engine_runs(self):
        lines, screen = self.run_daemon(["0 0", "nonsense", "0 0"])
        self.assertEqual(lines, [])
        lines, _ = self.run_daemon(["0 0", "800 0"])
        self.assertEqual(len(lines), 2)                                               # idle bar, then hide
        self.assertEqual(gear_rects(lines[0]), [])                                # standing: no gear

    def test_config(self):
        lines, _ = self.run_daemon(["3500 50", "3500 50"], "max_rpm=3500\nredline=3000\nshift=3400\ngears=70,40\n")
        rects = polygons(lines[0], 0x20)
        self.assertEqual(rects[-1], (0, 0, 120, 12))                                  # full bar
        self.assertEqual(len(gear_rects(lines[1])), 1)                            # 1st: one bar

    def test_gearbox_gear_wins_over_the_estimate(self):
        # CDS driving.gear 7 = D3 at once (no confirmation), although 1488/40 is 2nd by the ratios; 1 = N: no digit,
        # but only once it lasted (a short N between two gears does not blink)
        lines, _ = self.run_daemon(["1488 40 7", "1490 40 1", "1492 40 7"] + ["1494 40 1"] * 6)
        self.assertEqual(len(gear_rects(lines[0])), 5)                            # 3: five segments
        self.assertEqual(len(lines), 3)                                           # the short N: no redraw
        self.assertEqual(gear_rects(lines[1]), [])                                # N held: no digit

    def test_car_data_file_from_the_plugin(self):
        work = tempfile.mkdtemp(dir=BIN["dir"])
        state, sink = os.path.join(work, "state"), os.path.join(work, "sink")
        os.mkdir(state)
        with open(os.path.join(state, "cds"), "w") as f:
            f.write("3000 100 8 0\n")                                                # D4
        with open(os.path.join(work, "hudtach.conf"), "w") as f:
            f.write("sink=%s\nstyle=bar\n" % sink)
        daemon = subprocess.Popen([BIN["daemon"], "serve", "--state", state, "--dir", work])
        try:
            deadline = time.time() + 5
            while time.time() < deadline and not (os.path.exists(sink) and Path(sink).read_text().count("\n") >= 1):
                time.sleep(0.05)
            lines = Path(sink).read_text().splitlines()
            self.assertEqual(len(gear_rects(lines[0])), 4)                        # 4: four segments
            self.assertIn("gear 4  (CDS)", open(os.path.join(state, "screen.txt")).read())
        finally:
            subprocess.run([BIN["daemon"], "stop", "--state", state], stdout=subprocess.PIPE)
            daemon.wait(timeout=5)

    def test_settings_preview_and_layout(self):
        # engine off, settings screen open (state file "preview"): a sample frame at the owner's offsets, redrawn
        # when the layout file changes, gone when the preview ends
        work = tempfile.mkdtemp(dir=BIN["dir"])
        state, sink, layout = os.path.join(work, "state"), os.path.join(work, "sink"), os.path.join(work, "layout.conf")
        os.mkdir(state)
        with open(os.path.join(state, "cds"), "w") as f:
            f.write("-1 -1 -1 -1\n")                                                 # no engine data
        with open(layout, "w") as f:
            f.write("bar_x=4\ngear_y=-10\n")
        with open(os.path.join(state, "preview"), "w") as f:
            f.write("%d\n" % (time.time() + 30))
        with open(os.path.join(work, "hudtach.conf"), "w") as f:
            f.write("sink=%s\nlayout=%s\nstyle=bar\n" % (sink, layout))

        def wait_lines(count):
            deadline = time.time() + 6
            while time.time() < deadline and not (os.path.exists(sink) and Path(sink).read_text().count("\n") >= count):
                time.sleep(0.05)
            return Path(sink).read_text().splitlines() if os.path.exists(sink) else []

        daemon = subprocess.Popen([BIN["daemon"], "serve", "--state", state, "--dir", work])
        try:
            lines = wait_lines(1)
            bar = polygons(lines[0], 0x20)
            self.assertEqual(bar[-1][0], 4)                                           # lit bar from x 4
            gear = gear_rects(lines[0])
            self.assertEqual(len(gear), 5)                                            # sample gear 3
            self.assertEqual(min(r[1] for r in gear), 22 - 10)                        # moved 10 up
            with open(layout, "w") as f:
                f.write("bar_x=10\ngear_y=-10\n")
            lines = wait_lines(2)
            self.assertEqual(polygons(lines[1], 0x20)[-1][0], 10)
            with open(os.path.join(state, "preview"), "w") as f:
                f.write("0\n")
            lines = wait_lines(3)
            self.assertEqual(polygons(lines[2], 0x20), [])                            # hidden again
            self.assertIn("layout: bar 10,0 gear 0,-10", open(os.path.join(state, "hudtach.log")).read())
        finally:
            subprocess.run([BIN["daemon"], "stop", "--state", state], stdout=subprocess.PIPE)
            daemon.wait(timeout=5)


if __name__ == "__main__":
    unittest.main()
