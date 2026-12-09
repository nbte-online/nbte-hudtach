"""End-to-end on the host: RaceChrono-like ELM327 client -> rcbridge (host build) -> HSFZ -> fake-zgw DME.

fake-zgw lives in the emulator tree (~/nbtevo_emu/bimmulator/tools/fake-zgw.py, or $FAKE_ZGW); the test is
skipped when it is not there. Ports are picked free, nothing touches the network outside 127.0.0.1.
"""
import os
import shutil
import socket
import subprocess
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(os.path.dirname(HERE), "src")
FAKE_ZGW = os.environ.get("FAKE_ZGW", os.path.expanduser("~/nbtevo_emu/bimmulator/tools/fake-zgw.py"))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port, proc, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        if proc.poll() is not None:
            raise RuntimeError("process exited early")
        try:
            socket.create_connection(("127.0.0.1", port), 0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError("port %d never opened" % port)


class Elm:
    """Talks to the bridge the way RaceChrono does: command + CR, read until the '>' prompt."""

    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), 3)
        self.s.settimeout(5)

    def cmd(self, text):
        self.s.sendall(text.encode() + b"\r")
        buf = b""
        while not buf.endswith(b">"):
            chunk = self.s.recv(256)
            if not chunk:
                raise ConnectionError("bridge closed the connection")
            buf += chunk
        return [l for l in buf[:-1].decode().replace("\n", "\r").split("\r") if l.strip()]

    def close(self):
        self.s.close()


@unittest.skipUnless(os.path.exists(FAKE_ZGW), "fake-zgw.py not found")
class BridgeEndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="rcb-e2e-")
        cls.exe = os.path.join(cls.tmp, "rcbridge-host")
        subprocess.run(["cc", "-std=c11", "-D_DEFAULT_SOURCE", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra", "-Werror",
                        "-I", os.path.join(os.path.dirname(HERE), "vendor", "nbte", "c"), "-I", SRC,
                        os.path.join(SRC, "rcbridge.c"), os.path.join(SRC, "elm.c"), os.path.join(SRC, "hsfz.c"),
                        "-o", cls.exe], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def start(self, *zgw_args):
        self.state = tempfile.mkdtemp(dir=self.tmp)
        gw, self.port = free_port(), free_port()
        self.zgw = subprocess.Popen(["python3", "-I", FAKE_ZGW, "--port", str(gw), "--ident-port", str(free_port()),
                                     *zgw_args], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self.zgw.kill)
        wait_port(gw, self.zgw)
        with open(os.path.join(self.state, "rcbridge.conf"), "w") as f:
            f.write("gateway=127.0.0.1\ngw_port=%d\nlisten_port=%d\n" % (gw, self.port))
        self.bridge = subprocess.Popen([self.exe, "serve", "--state", self.state],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self.bridge.kill)
        wait_port(self.port, self.bridge)
        # wait_port's probe connection counts as a short phone session; let the bridge go back to accept()
        time.sleep(0.3)
        self.elm = Elm(self.port)
        self.addCleanup(self.elm.close)
        self.assertIn("ELM327", " ".join(self.elm.cmd("ATZ")))
        self.assertEqual(self.elm.cmd("ATE0")[-1], "OK")               # a real ELM still echoes this one
        for c in ("ATL0", "ATS0", "ATH0", "ATSP0"):
            self.assertEqual(self.elm.cmd(c), ["OK"], c)

    def status(self):
        with open(os.path.join(self.state, "status.txt")) as f:
            return f.read()

    def test_obd_dme_live_values(self):
        self.start()
        sup = self.elm.cmd("0100")
        self.assertEqual(len(sup), 1)
        self.assertTrue(sup[0].startswith("4100"), sup)
        bits = int(sup[0][4:12], 16)
        for pid in (0x05, 0x0C, 0x0D):
            self.assertTrue(bits & (1 << (32 - pid)), hex(pid))
        rpm = self.elm.cmd("010C")[0]
        self.assertTrue(rpm.startswith("410C"), rpm)
        self.assertEqual(int(rpm[4:8], 16) // 4, 800)            # fake-zgw idle without kombi feed
        self.assertEqual(self.elm.cmd("010D"), ["410D00"])
        self.assertEqual(self.elm.cmd("0105"), ["4105%02X" % (90 + 40)])
        self.assertEqual(self.elm.cmd("0161"), ["NO DATA"])
        self.assertEqual(self.elm.cmd("2E F190 00"), ["NO DATA"])  # writes never leave the bridge
        time.sleep(1.3)                                           # status is refreshed on the 1 s recv timeout
        st = self.status()
        self.assertIn("RPM 800", st)
        self.assertIn("Phone: 127.0.0.1", st)
        self.assertIn("Car: gateway 127.0.0.1", st)

    def test_bmw_only_dme_falls_back_to_dids(self):
        self.start("--no-obd")
        self.assertEqual(self.elm.cmd("0105"), ["4105%02X" % (90 + 40)])   # from DID 4300
        iat = self.elm.cmd("010F")[0]                                       # from DID 580F
        self.assertTrue(iat.startswith("410F"), iat)
        self.assertAlmostEqual(int(iat[4:6], 16) - 40, 18.5 + 12, delta=1.5)
        self.assertEqual(self.elm.cmd("010C"), ["NO DATA"])                 # no rpm DID mapping yet

    def test_stop_command(self):
        self.start()
        self.elm.close()
        p = subprocess.run([self.exe, "stop", "--state", self.state], capture_output=True, text=True, timeout=5)
        self.assertEqual(p.returncode, 0, p.stdout)
        self.bridge.wait(5)
        self.assertIn("Server: stopped", self.status())


if __name__ == "__main__":
    unittest.main()
