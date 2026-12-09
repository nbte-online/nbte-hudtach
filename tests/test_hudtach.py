"""HUD Tach tests on the host (no car, no QNX toolchain):

  * the C core (src/ht_core.c): gear estimate, config parsing, frame batches (tests/test_core.c)
  * the batch lines are well-formed hudsend stream words and decode with nbte.hudterm
  * the daemon end to end: samples file (rpm kph per line) -> batch lines (a sink file instead of the HUD)

Run: python3 tools/test.py HudTach
"""
import os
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
            f.write("samples=%s/samples\nsink=%s\n%s" % (work, sink, conf))
        subprocess.run([BIN["daemon"], "serve", "--state", os.path.join(work, "state"), "--dir", work], check=True,
                       timeout=20)
        lines = open(sink).read().splitlines() if os.path.exists(sink) else []
        screen = open(os.path.join(work, "state", "screen.txt")).read()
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
        self.assertEqual(polygons(lines[0], 0x1F), [])                                # gear not confirmed yet
        self.assertGreater(len(polygons(lines[1], 0x1F)), 1)                          # 2 confirmed
        self.assertTrue(any(f == hudterm.FILL_COLOR and d[2] == 2 for _, f, d in words(lines[-2])))  # shift: orange
        last = words(lines[-1])                                                       # the end: hide
        self.assertEqual([f for _, f, _ in last], [hudterm.REMOVE_ALL_ITEMS] * 2 + [hudterm.SET_VISIBILITY] * 3)
        self.assertEqual(len(lines), 6)          # same frame twice is not sent again
        self.assertIn("6100 rpm  245 km/h", screen)

    def test_nothing_until_the_engine_runs(self):
        lines, screen = self.run_daemon(["0 0", "nonsense", "0 0"])
        self.assertEqual(lines, [])
        lines, _ = self.run_daemon(["0 0", "800 0"])
        self.assertEqual(len(lines), 2)                                               # idle bar, then hide
        self.assertEqual(polygons(lines[0], 0x1F), [])                                # standing: no gear

    def test_config(self):
        lines, _ = self.run_daemon(["3500 50", "3500 50"], "max_rpm=3500\nredline=3000\nshift=3400\ngears=70,40\n")
        rects = polygons(lines[0], 0x20)
        self.assertEqual(rects[-1], (0, 0, 120, 12))                                  # full bar
        self.assertEqual(len(polygons(lines[1], 0x1F)), 1)                            # 1st: one bar

    def test_gearbox_gear_wins_over_the_estimate(self):
        # CDS driving.gear 7 = D3 at once (no confirmation), although 1488/40 is 2nd by the ratios; 1 = N: no digit
        lines, _ = self.run_daemon(["1488 40 7", "1488 40 1"])
        self.assertEqual(len(polygons(lines[0], 0x1F)), 5)                            # 3: five segments
        self.assertEqual(polygons(lines[1], 0x1F), [])

    def test_car_data_file_from_the_plugin(self):
        work = tempfile.mkdtemp(dir=BIN["dir"])
        state, sink = os.path.join(work, "state"), os.path.join(work, "sink")
        os.mkdir(state)
        with open(os.path.join(state, "cds"), "w") as f:
            f.write("3000 100 8 0\n")                                                # D4
        with open(os.path.join(work, "hudtach.conf"), "w") as f:
            f.write("sink=%s\n" % sink)
        daemon = subprocess.Popen([BIN["daemon"], "serve", "--state", state, "--dir", work])
        try:
            deadline = time.time() + 5
            while time.time() < deadline and not (os.path.exists(sink) and open(sink).read().count("\n") >= 1):
                time.sleep(0.05)
            lines = open(sink).read().splitlines()
            self.assertEqual(len(polygons(lines[0], 0x1F)), 4)                        # 4: four segments
            self.assertIn("gear 4  (CDS)", open(os.path.join(state, "screen.txt")).read())
        finally:
            subprocess.run([BIN["daemon"], "stop", "--state", state], stdout=subprocess.PIPE)
            daemon.wait(timeout=5)


if __name__ == "__main__":
    unittest.main()
