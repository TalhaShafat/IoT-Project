"""Unit tests for the PC-side tools.  Run:  python -m unittest discover -s tests -v"""
import csv
import io
import json
import sys
import tempfile
import threading
import unittest
from contextlib import redirect_stdout
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import cardiac_common as cc  # noqa: E402
import device_simulator  # noqa: E402
import evaluate  # noqa: E402


class PacketCodecTests(unittest.TestCase):
    def test_matches_firmware_example(self):
        # Same packet the C++ host test prints (tests/host/test_firmware.cpp).
        p = cc.CardiacPacket(42, 78, 33.6421, 72.9903, 1, "2026-12-27T10:15:30Z")
        self.assertEqual(cc.build_packet(p),
                         "$CARD,42,78,33.642100,72.990300,1,2026-12-27T10:15:30Z*23\r\n")

    def test_round_trip_negative_and_unknown_time(self):
        p = cc.CardiacPacket(4294967295, 0, -33.8688, -151.2093, 0, None)
        line = cc.build_packet(p)
        self.assertIn(",-33.868800,-151.209300,0,-*", line)
        q = cc.parse_packet(line)
        self.assertEqual((q.seq, q.bpm, q.fix, q.utc), (4294967295, 0, 0, None))
        self.assertAlmostEqual(q.lat, -33.8688)
        self.assertAlmostEqual(q.lng, -151.2093)

    def test_rejections(self):
        good = cc.build_packet(cc.CardiacPacket(7, 70, 1.0, 2.0, 1, None)).strip()
        self.assertIsNotNone(cc.parse_packet(good))
        bad_cs = good[:-2] + ("00" if good[-2:] != "00" else "01")
        for line in [bad_cs, "", "CARD,1", "$CARD,1,2*00",
                     "$" + "x" * 120 + "*00"]:
            self.assertIsNone(cc.parse_packet(line), line)

        def mk(body):
            return f"${body}*{cc.checksum(body):02X}"
        for body in ["CARD,1,301,1.000000,2.000000,1,-",
                     "CARD,1,70,1.0000,2.000000,1,-",
                     "CARD,1,70,91.000000,2.000000,1,-",
                     "CARD,1,70,1.000000,2.000000,2,-",
                     "CARD,1,70,1.000000,2.000000,1,2026-12-27 10:15:30Z",
                     "CARX,1,70,1.000000,2.000000,1,-",
                     "CARD,1,70,1.000000,2.000000,1,-,extra"]:
            self.assertIsNone(cc.parse_packet(mk(body)), body)

    def test_classify(self):
        self.assertEqual(cc.classify(0), "no_signal")
        self.assertEqual(cc.classify(49), "bradycardia")
        self.assertEqual(cc.classify(50), "normal")
        self.assertEqual(cc.classify(120), "normal")
        self.assertEqual(cc.classify(121), "tachycardia")

    def test_record_json_shape(self):
        p = cc.CardiacPacket(3, 130, 33.6421, 72.9903, 1, "2026-12-27T10:15:30Z")
        body = cc.patch_body(p, 1798366530123, {"rssi": -60})
        self.assertEqual(set(body), {"readings/1798366530123-3", "latest", "gateway"})
        rec = body["latest"]
        self.assertEqual(rec["status"], "tachycardia")
        self.assertTrue(rec["abnormal"])
        self.assertEqual(rec["server_ts"], {".sv": "timestamp"})
        self.assertEqual(rec["device_ts"], 1798366530123)
        # Must satisfy the required children in firebase/database.rules.json
        for k in ["seq", "bpm", "lat", "lng", "fix", "server_ts"]:
            self.assertIn(k, rec)


class MetricTests(unittest.TestCase):
    def test_haversine(self):
        self.assertAlmostEqual(cc.haversine_m(0, 0, 1, 0), 111195, delta=5)
        self.assertAlmostEqual(cc.haversine_m(33.6421, 72.9903, 33.6421, 72.9903), 0.0)

    def test_summary(self):
        s = cc.summary([1, 2, 3, 4, 100])
        self.assertEqual(s["n"], 5)
        self.assertEqual(s["p50"], 3)
        self.assertAlmostEqual(s["mean"], 22)
        self.assertEqual(cc.summary([])["n"], 0)

    def test_reliability_with_loss_and_reboot(self):
        seqs = [0, 1, 2, 4, 5,   0, 1, 3]  # one lost, reboot, one lost
        r = cc.reliability(seqs)
        self.assertEqual((r["received"], r["expected"], r["lost"], r["segments"]), (8, 10, 2, 2))
        self.assertAlmostEqual(r["pct"], 80.0)
        self.assertEqual(cc.reliability([5, 5, 6])["expected"], 2)  # duplicate counted once
        self.assertIsNone(cc.reliability([])["pct"])


class EvaluateTests(unittest.TestCase):
    def _csv(self, rows):
        f = tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False, newline="", encoding="utf-8")
        w = csv.writer(f)
        w.writerow(["key", "seq", "bpm", "status", "lat", "lng", "fix", "gps_utc", "device_ts",
                    "server_ts", "dashboard_ts", "upload_latency_ms", "e2e_latency_ms"])
        w.writerows(rows)
        f.close()
        self.addCleanup(Path(f.name).unlink)
        return Path(f.name)

    def test_end_to_end_metrics(self):
        t0 = 1798366530000
        rows = []
        for i in range(10):
            if i == 4:
                continue  # lost packet
            d = t0 + i * 10000
            rows.append([f"{d}-{i}", i, 70 + i, "normal", 33.642100 + (0.00001 if i % 2 else 0), 72.990300,
                         1, "", d, d + 400, d + 900, 400, 900])
        path = self._csv(rows)
        ref = tempfile.NamedTemporaryFile("w", suffix=".csv", delete=False, newline="", encoding="utf-8")
        ref.write("time,bpm\n")
        for i in range(10):
            ref.write(f"{t0 + i * 10000 + 1000},{70 + i + 2}\n")
        ref.close()
        self.addCleanup(Path(ref.name).unlink)

        res = evaluate.evaluate(evaluate.load_csv(path), truth=(33.6421, 72.9903),
                                reference=evaluate.load_reference(Path(ref.name)))
        self.assertEqual(res["latency_e2e_ms"]["mean"], 900)
        self.assertEqual(res["latency_upload_ms"]["mean"], 400)
        self.assertEqual(res["reliability"]["lost"], 1)
        self.assertEqual(res["hr_pairs"], 9)
        self.assertAlmostEqual(res["hr_abs_error_bpm"]["mean"], 2.0)
        self.assertLess(res["position_error_m"]["max"], 1.2)
        text = evaluate.report(res)
        self.assertIn("PASS", text)
        self.assertNotIn("FAIL", text)

    def test_firebase_json_and_cli(self):
        data = {"readings": {
            "1-0": {"seq": 0, "bpm": 72, "lat": 33.6, "lng": 72.9, "fix": 1, "device_ts": 1000, "server_ts": 1500},
            "2-1": {"seq": 1, "bpm": 74, "lat": 33.6, "lng": 72.9, "fix": 1, "device_ts": 11000, "server_ts": 11600},
        }, "latest": {}}
        f = tempfile.NamedTemporaryFile("w", suffix=".json", delete=False, encoding="utf-8")
        json.dump(data, f)
        f.close()
        self.addCleanup(Path(f.name).unlink)
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = evaluate.main(["--firebase-json", f.name])
        self.assertEqual(rc, 0)
        self.assertIn("100.00 %", buf.getvalue())
        self.assertIn("mean 550 ms", buf.getvalue())

    def test_cli_output_is_ascii_safe(self):
        # Windows consoles often use cp1252; the report must print there too.
        import os
        import subprocess
        t0 = 1798366530000
        path = self._csv([[f"{t0}-0", 0, 72, "normal", 33.6421, 72.9903, 1, "", t0, t0 + 400, t0 + 900, 400, 900]])
        env = dict(os.environ, PYTHONIOENCODING="cp1252")
        out = subprocess.run([sys.executable, str(ROOT / "tools" / "evaluate.py"), "--csv", str(path),
                              "--truth", "33.6421,72.9903"], capture_output=True, env=env, text=True)
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertIn("End-to-end latency", out.stdout)

    def test_parse_time(self):
        self.assertEqual(evaluate.parse_time_ms("1798366530"), 1798366530000)
        self.assertEqual(evaluate.parse_time_ms("1798366530000"), 1798366530000)
        self.assertEqual(evaluate.parse_time_ms("1970-01-01T00:00:01Z"), 1000)
        self.assertIsNone(evaluate.parse_time_ms("not a time"))


class _MockFirebase(BaseHTTPRequestHandler):
    calls = []

    def do_PATCH(self):  # noqa: N802
        n = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(n))
        _MockFirebase.calls.append((self.path, body))
        out = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)

    def log_message(self, *args):
        pass


class SimulatorTests(unittest.TestCase):
    def test_uploads_like_the_gateway(self):
        _MockFirebase.calls = []
        server = HTTPServer(("127.0.0.1", 0), _MockFirebase)
        th = threading.Thread(target=server.serve_forever, daemon=True)
        th.start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        url = f"http://127.0.0.1:{server.server_address[1]}"
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = device_simulator.main(["--db-url", url, "--patient", "p-7", "--auth", "s3cret",
                                        "--count", "3", "--interval", "0", "--event", "tachycardia@1"])
        self.assertEqual(rc, 0)
        self.assertEqual(len(_MockFirebase.calls), 3)
        path, body = _MockFirebase.calls[1]
        u = urlparse(path)
        self.assertEqual(u.path, "/patients/p-7.json")
        self.assertEqual(parse_qs(u.query)["auth"], ["s3cret"])
        keys = [k for k in body if k.startswith("readings/")]
        self.assertEqual(len(keys), 1)
        self.assertEqual(body["latest"]["status"], "tachycardia")
        self.assertEqual(body["latest"]["seq"], 1)
        self.assertIn("last_seen", body["gateway"])

    def test_dry_run(self):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = device_simulator.main(["--dry-run", "--count", "2"])
        self.assertEqual(rc, 0)
        self.assertEqual(buf.getvalue().count("$CARD,"), 2)


class RulesTests(unittest.TestCase):
    def test_rules_file(self):
        rules = json.loads((ROOT / "firebase" / "database.rules.json").read_text())
        p = rules["rules"]["patients"]["$patientId"]
        self.assertEqual(p[".read"], "auth != null")
        self.assertIn("server_ts", p["readings"][".indexOn"])


if __name__ == "__main__":
    unittest.main()
