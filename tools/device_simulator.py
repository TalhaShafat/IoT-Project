#!/usr/bin/env python3
"""Device simulator / serial bridge for the cardiac monitoring system.

Uploads records to the Firebase Realtime Database REST API in exactly the
same format as the ESP32 gateway (one atomic multi-path PATCH per record), so
the dashboard and the database rules can be tested without hardware.

Modes
-----
simulate (default)  generate packets like the ATmega328P would
serial              read real "$CARD,..." packets from the ATmega328P over a
                    USB-serial adapter and upload them (needs `pip install pyserial`)
                    -> lets you test the edge node without the ESP32

Examples
--------
  # print what would be sent, no network
  python tools/device_simulator.py --dry-run --count 3

  # simulate one record every 10 s, with a tachycardia episode after 1 min
  python tools/device_simulator.py --db-url https://PROJECT-default-rtdb.firebaseio.com \
      --api-key WEB_API_KEY --email device@example.com --password ****** \
      --event tachycardia@6

  # bridge a real ATmega328P on COM5
  python tools/device_simulator.py --serial COM5 --db-url ... --auth DATABASE_SECRET
"""
from __future__ import annotations

import argparse
import json
import math
import random
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cardiac_common import CardiacPacket, build_packet, parse_packet, patch_body  # noqa: E402

HOME = (33.642100, 72.990300)  # NUST H-12, Islamabad


class Uploader:
    def __init__(self, db_url: str, patient: str, auth: str = "", api_key: str = "",
                 email: str = "", password: str = "", timeout: float = 10.0):
        self.db_url = db_url.rstrip("/")
        self.patient = patient
        self.static_auth = auth
        self.api_key, self.email, self.password = api_key, email, password
        self.timeout = timeout
        self.token = ""
        self.token_time = 0.0

    def _sign_in(self) -> None:
        url = ("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key="
               + urllib.parse.quote(self.api_key))
        body = json.dumps({"email": self.email, "password": self.password,
                           "returnSecureToken": True}).encode()
        req = urllib.request.Request(url, data=body, headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=self.timeout) as resp:
            self.token = json.loads(resp.read())["idToken"]
        self.token_time = time.time()

    def auth_param(self) -> str:
        if self.email:
            if not self.token or time.time() - self.token_time > 50 * 60:
                self._sign_in()
            return self.token
        return self.static_auth

    def patch(self, body: dict) -> float:
        """Send one PATCH; returns the round-trip time in ms."""
        url = f"{self.db_url}/patients/{urllib.parse.quote(self.patient)}.json"
        auth = self.auth_param()
        if auth:
            url += "?auth=" + urllib.parse.quote(auth)
        data = json.dumps(body).encode()
        req = urllib.request.Request(url, data=data, method="PATCH",
                                     headers={"Content-Type": "application/json"})
        t0 = time.perf_counter()
        with urllib.request.urlopen(req, timeout=self.timeout) as resp:
            resp.read()
        return (time.perf_counter() - t0) * 1000.0


class PatientModel:
    """Very small physiological + movement model for simulated packets."""

    def __init__(self, seed: int = 1):
        self.rng = random.Random(seed)
        self.seq = 0
        self.t = 0.0
        self.event = None  # (kind, remaining)

    def trigger(self, kind: str, n: int = 6) -> None:
        self.event = [kind, n]

    def next_packet(self, interval_s: float, loss: float) -> CardiacPacket | None:
        self.t += interval_s
        seq = self.seq
        self.seq += 1
        hr = 74 + 4 * math.sin(self.t / 180) + self.rng.gauss(0, 1.5)
        fix = 1
        if self.event:
            kind = self.event[0]
            if kind == "tachycardia":
                hr = 140 + self.rng.gauss(0, 3)
            elif kind == "bradycardia":
                hr = 44 + self.rng.gauss(0, 1.5)
            elif kind == "no_signal":
                hr = 0
            elif kind == "gps_loss":
                fix = 0
            self.event[1] -= 1
            if self.event[1] <= 0:
                self.event = None
        ang = self.t / 600 * 2 * math.pi  # ~200 m circle every 10 min
        lat = HOME[0] + 0.0009 * math.sin(ang) + self.rng.gauss(0, 2.5) / 111320
        lng = HOME[1] + 0.0011 * math.cos(ang) + self.rng.gauss(0, 2.5) / 92700
        utc = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        if self.rng.random() < loss:
            return None  # simulated packet lost on the link
        return CardiacPacket(seq, max(0, int(round(hr))), lat, lng, fix, utc)


def parse_events(specs):
    out = {}
    for s in specs or []:
        kind, _, at = s.partition("@")
        if kind not in ("tachycardia", "bradycardia", "no_signal", "gps_loss"):
            raise SystemExit(f"unknown event '{kind}'")
        out[int(at or 0)] = kind
    return out


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--db-url", help="Firebase Realtime Database URL")
    ap.add_argument("--patient", default="patient-001")
    ap.add_argument("--auth", default="", help="database secret or ID token")
    ap.add_argument("--api-key", default="", help="Firebase Web API key (with --email/--password)")
    ap.add_argument("--email", default="")
    ap.add_argument("--password", default="")
    ap.add_argument("--interval", type=float, default=10.0, help="seconds between records")
    ap.add_argument("--count", type=int, default=0, help="number of records (0 = run forever)")
    ap.add_argument("--loss", type=float, default=0.0, help="simulated link loss probability 0..1")
    ap.add_argument("--event", action="append", help="kind@record_index, e.g. tachycardia@6")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--serial", help="serial port of a real ATmega328P (bridge mode)")
    ap.add_argument("--baud", type=int, default=9600)
    ap.add_argument("--dry-run", action="store_true", help="print instead of uploading")
    args = ap.parse_args(argv)

    if not args.dry_run and not args.db_url:
        ap.error("--db-url is required unless --dry-run is given")
    if args.email and not args.api_key:
        ap.error("--email requires --api-key")
    uploader = None if args.dry_run else Uploader(
        args.db_url, args.patient, args.auth, args.api_key, args.email, args.password)

    stats = {"sent": 0, "failed": 0, "rtt": []}

    def deliver(pkt: CardiacPacket) -> None:
        device_ts = int(time.time() * 1000)
        gateway = {"rssi": -60, "queue": 0, "dropped": 0, "rejected": 0,
                   "uptime_s": int(time.monotonic()), "last_seen": {".sv": "timestamp"}}
        body = patch_body(pkt, device_ts, gateway)
        line = build_packet(pkt).strip()
        if uploader is None:
            print(line)
            print(json.dumps(body, indent=2))
            stats["sent"] += 1
            return
        try:
            rtt = uploader.patch(body)
            stats["sent"] += 1
            stats["rtt"].append(rtt)
            print(f"{line}  -> uploaded in {rtt:.0f} ms")
        except (urllib.error.URLError, OSError, KeyError, ValueError) as exc:
            stats["failed"] += 1
            print(f"{line}  -> FAILED: {exc}", file=sys.stderr)

    try:
        if args.serial:
            try:
                import serial  # type: ignore
            except ImportError:
                print("Bridge mode needs pyserial:  pip install pyserial", file=sys.stderr)
                return 2
            with serial.Serial(args.serial, args.baud, timeout=1) as port:
                print(f"Listening on {args.serial} @ {args.baud} baud (Ctrl+C to stop)")
                while args.count == 0 or stats["sent"] + stats["failed"] < args.count:
                    raw = port.readline().decode("ascii", "replace")
                    if not raw.strip():
                        continue
                    pkt = parse_packet(raw)
                    if pkt is None:
                        print(f"rejected: {raw.strip()}", file=sys.stderr)
                        continue
                    deliver(pkt)
        else:
            model = PatientModel(args.seed)
            events = parse_events(args.event)
            i = 0
            while args.count == 0 or i < args.count:
                if i in events:
                    model.trigger(events[i])
                pkt = model.next_packet(args.interval, args.loss)
                if pkt is not None:
                    deliver(pkt)
                i += 1
                if args.count == 0 or i < args.count:
                    time.sleep(0 if args.dry_run else args.interval)
    except KeyboardInterrupt:
        pass

    if stats["rtt"]:
        rtts = sorted(stats["rtt"])
        print(f"\nsent {stats['sent']}, failed {stats['failed']}, "
              f"upload RTT mean {sum(rtts) / len(rtts):.0f} ms, max {rtts[-1]:.0f} ms")
    return 0 if stats["failed"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
