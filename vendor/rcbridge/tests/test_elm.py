"""Host tests for the ELM327 interpreter (elm.c) behind a fake DME.

The command sequences are what OBD apps send to a Wi-Fi ELM327 (RaceChrono's init: ATZ, ATE0, ATL0, ATS0, ATH0,
ATSP0/6, ATDPN, 0100, then fast PID polling, often several PIDs per request).
"""
import os
import pathlib
import subprocess
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
SRC = HERE.parent / "src"
SDK = HERE.parent / "vendor" / "nbte" / "c"


class ElmTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = os.path.join(cls.tmp.name, "elm_host")
        subprocess.run(["cc", "-std=c11", "-D_DEFAULT_SOURCE", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra", "-Werror",
                        "-I", str(SDK), "-I", str(SRC), str(SRC / "elm.c"), str(HERE / "elm_host.c"), "-o", cls.exe],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_elm(self, script, dme="direct"):
        p = subprocess.run([self.exe], input=script.encode(), capture_output=True, env={"FAKE_DME": dme}, timeout=10)
        out = p.stdout.decode()
        uds = [l[4:] for l in p.stderr.decode().splitlines() if l.startswith("UDS ")]
        stats = [l for l in p.stderr.decode().splitlines() if l.startswith("STATS")][0]
        return out, uds, stats

    @staticmethod
    def answers(out):
        """Prompt-separated answers with echo off: list of lists of lines."""
        parts = out.split(">")
        return [[l for l in part.replace("\n", "").split("\r") if l] for part in parts if part.strip("\r\n")]

    INIT = "ATZ\rATE0\rATL0\rATS0\rATH0\rATSP0\rATDPN\r"

    def test_init_sequence(self):
        out, uds, _ = self.run_elm(self.INIT)
        self.assertIn("ELM327 v1.5", out)
        a = self.answers(out)
        # ATZ is echoed (echo on at reset), ATE0 echoed too, then no echo
        self.assertEqual(a[-1], ["A6"])
        self.assertEqual(a[-2], ["OK"])
        self.assertEqual(uds, [])                     # AT commands never reach the car
        self.assertTrue(out.endswith(">"))

    def test_rpm_speed_direct(self):
        out, uds, stats = self.run_elm(self.INIT + "010C\r010D\r0105\r")
        a = self.answers(out)
        self.assertEqual(a[-3], ["410C1F40"])
        self.assertEqual(a[-2], ["410D57"])
        self.assertEqual(a[-1], ["410582"])
        self.assertIn("12: 01 0C", uds)
        self.assertIn("rpm=2000 speed=87", stats)

    def test_spaces_and_headers(self):
        out, _, _ = self.run_elm("ATE0\rATS1\rATH1\r010C\r")
        self.assertEqual(self.answers(out)[-1], ["7E8 04 41 0C 1F 40"])

    def test_multi_pid_and_count_digit(self):
        out, uds, _ = self.run_elm(self.INIT + "010C0D111\r")
        # 8 bytes do not fit a single CAN frame: printed as ISO-TP multi-frame like a real ELM327
        self.assertEqual(self.answers(out)[-1], ["008", "0:410C1F400D57", "1:1140"])
        self.assertEqual(uds[-3:], ["12: 01 0C", "12: 01 0D", "12: 01 11"])

    def test_via22_fallback_is_cached(self):
        out, uds, _ = self.run_elm(self.INIT + "010C\r010C\r0100\r", dme="via22")
        a = self.answers(out)
        self.assertEqual(a[-3], ["410C1F40"])
        self.assertEqual(a[-2], ["410C1F40"])
        self.assertEqual(a[-1], ["4100183B8001"])
        # first 010C tries 01 then 22 F40C; the second goes straight to 22 F40C
        self.assertEqual(uds.count("12: 01 0C"), 1)
        self.assertEqual(uds.count("12: 22 F4 0C"), 2)

    def test_bmw_did_tier(self):
        out, uds, _ = self.run_elm(self.INIT + "0105\r010F\r010B\r0133\r015C\r0105\r010C\r", dme="bmw")
        a = self.answers(out)
        # coolant 90 C -> 130 (0x82), IAT 30 C -> 0x46, MAP 140 kPa, baro 101 kPa, oil 102 C -> 142 (0x8E)
        self.assertEqual(a[-7:-2], [["410582"], ["410F46"], ["410B8C"], ["413365"], ["415C8E"]])
        self.assertEqual(a[-2], ["410582"])           # cached: straight to 22 4300
        self.assertEqual(a[-1], ["NO DATA"])          # rpm has no BMW source yet
        self.assertEqual(uds.count("12: 01 05"), 1)
        self.assertEqual(uds.count("12: 22 43 00"), 2)

    def test_unsupported_pid_no_data_and_cached(self):
        out, uds, _ = self.run_elm(self.INIT + "015C\r015C\r")
        a = self.answers(out)
        self.assertEqual(a[-1], ["NO DATA"])
        self.assertEqual(a[-2], ["NO DATA"])
        self.assertEqual(uds.count("12: 01 5C"), 1)   # learned NONE after the first definite refusal

    def test_dead_ecu_not_cached(self):
        out, uds, _ = self.run_elm(self.INIT + "010C\r010C\r", dme="dead")
        self.assertEqual(self.answers(out)[-1], ["NO DATA"])
        self.assertEqual(uds.count("12: 01 0C"), 2)   # a timeout is retried, not learned

    def test_vin_multiframe(self):
        out, _, _ = self.run_elm(self.INIT + "0902\r")
        a = self.answers(out)[-1]
        self.assertEqual(a[0], "014")                 # 20 bytes
        self.assertEqual(a[1], "0:490201574241")
        self.assertEqual(a[2], "1:34443331303930")
        self.assertEqual(len(a), 4)

    def test_write_services_refused_locally(self):
        out, uds, _ = self.run_elm(self.INIT + "04\r2EF19001\r3101FF00\r2701\r1101\r1002\r14FFFFFF\r85 02\r")
        self.assertEqual(uds, [])                     # nothing reached the car
        self.assertEqual(self.answers(out)[-8:], [["NO DATA"]] * 8)

    def test_header_selects_ecu(self):
        _, uds, _ = self.run_elm("ATE0\rATSH7E1\r0100\rATSH612\r22F190\rATSH6F1\r1901\r")
        self.assertEqual(uds[0], "18: 01 00")
        self.assertEqual(uds[-2], "12: 22 F1 90")
        self.assertEqual(uds[-1], "F1: 19 01")

    def test_garbage(self):
        out, uds, _ = self.run_elm("ATE0\rXYZ\r01\rATFOO\r\r")
        a = self.answers(out)
        self.assertEqual(a[1:4], [["?"], ["?"], ["?"]])
        self.assertEqual(uds, [])


if __name__ == "__main__":
    unittest.main()
