"""Shared helpers for the PC-side tools (Python 3.8+, standard library only).

* Python implementation of the ATmega328P -> ESP32 UART packet
  ``$CARD,<seq>,<bpm>,<lat>,<lng>,<fix>,<utc>*HH`` (mirrors packet_codec.h)
* The JSON record / multi-path PATCH body the ESP32 gateway sends to Firebase
* Metric helpers used by evaluate.py
"""
from __future__ import annotations

import math
import re
from dataclasses import dataclass
from typing import Iterable, List, Optional, Sequence

UTC_RE = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
COORD_RE = re.compile(r"^-?\d{1,3}\.\d{6}$")
UINT_RE = re.compile(r"^\d{1,10}$")

BPM_LOW = 50
BPM_HIGH = 120


@dataclass
class CardiacPacket:
    seq: int
    bpm: int
    lat: float
    lng: float
    fix: int
    utc: Optional[str] = None  # "YYYY-MM-DDThh:mm:ssZ" or None


def checksum(body: str) -> int:
    cs = 0
    for ch in body.encode("ascii"):
        cs ^= ch
    return cs


def _coord(e6: int) -> str:
    sign = "-" if e6 < 0 else ""
    a = abs(e6)
    return f"{sign}{a // 1_000_000}.{a % 1_000_000:06d}"


def build_packet(p: CardiacPacket) -> str:
    """Return the packet exactly as the ATmega328P sends it (with CR LF)."""
    lat_e6 = int(round(p.lat * 1_000_000))
    lng_e6 = int(round(p.lng * 1_000_000))
    body = f"CARD,{p.seq},{p.bpm},{_coord(lat_e6)},{_coord(lng_e6)},{1 if p.fix else 0},{p.utc or '-'}"
    return f"${body}*{checksum(body):02X}\r\n"


def parse_packet(line: str) -> Optional[CardiacPacket]:
    """Parse one packet line; returns None when it is malformed."""
    line = line.strip("\r\n")
    if not line.startswith("$") or len(line) > 96:
        return None
    star = line.rfind("*")
    if star < 0 or len(line) - star != 3:
        return None
    body = line[1:star]
    try:
        if checksum(body) != int(line[star + 1:], 16):
            return None
    except ValueError:
        return None
    f = body.split(",")
    if len(f) != 7 or f[0] != "CARD":
        return None
    seq_s, bpm_s, lat_s, lng_s, fix_s, utc_s = f[1:]
    if not (UINT_RE.match(seq_s) and UINT_RE.match(bpm_s)):
        return None
    seq, bpm = int(seq_s), int(bpm_s)
    if seq > 0xFFFFFFFF or bpm > 300:
        return None
    if not (COORD_RE.match(lat_s) and COORD_RE.match(lng_s)):
        return None
    lat, lng = float(lat_s), float(lng_s)
    if abs(lat) > 90 or abs(lng) > 180:
        return None
    if fix_s not in ("0", "1"):
        return None
    if utc_s == "-":
        utc = None
    elif UTC_RE.match(utc_s):
        utc = utc_s
    else:
        return None
    return CardiacPacket(seq, bpm, lat, lng, int(fix_s), utc)


def classify(bpm: int, low: int = BPM_LOW, high: int = BPM_HIGH) -> str:
    if bpm <= 0:
        return "no_signal"
    if bpm < low:
        return "bradycardia"
    if bpm > high:
        return "tachycardia"
    return "normal"


def record_json(p: CardiacPacket, device_ts_ms: Optional[int], low: int = BPM_LOW, high: int = BPM_HIGH) -> dict:
    """JSON record identical to the one built by esp32_gateway.ino."""
    status = classify(p.bpm, low, high)
    rec = {
        "seq": p.seq,
        "bpm": p.bpm,
        "lat": round(p.lat, 6),
        "lng": round(p.lng, 6),
        "fix": 1 if p.fix else 0,
        "gps_utc": p.utc,
        "status": status,
        "abnormal": status in ("bradycardia", "tachycardia"),
        "server_ts": {".sv": "timestamp"},
    }
    if device_ts_ms:
        rec["device_ts"] = int(device_ts_ms)
    return rec


def patch_body(p: CardiacPacket, device_ts_ms: int, gateway: dict) -> dict:
    """Atomic multi-path update: history + latest + gateway health."""
    rec = record_json(p, device_ts_ms)
    key = f"{device_ts_ms}-{p.seq}"
    return {f"readings/{key}": rec, "latest": rec, "gateway": gateway}


# ----------------------------------------------------------------- metrics ---

def haversine_m(lat1: float, lng1: float, lat2: float, lng2: float) -> float:
    r = 6371008.8
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp = p2 - p1
    dl = math.radians(lng2 - lng1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * r * math.asin(min(1.0, math.sqrt(a)))


def summary(values: Iterable[float]) -> dict:
    v = sorted(x for x in values if x is not None and math.isfinite(x))
    if not v:
        return {"n": 0, "mean": None, "p50": None, "p95": None, "min": None, "max": None}

    def q(p: float) -> float:
        idx = (len(v) - 1) * p
        lo, hi = math.floor(idx), math.ceil(idx)
        return v[lo] + (v[hi] - v[lo]) * (idx - lo)

    return {"n": len(v), "mean": sum(v) / len(v), "p50": q(0.5), "p95": q(0.95), "min": v[0], "max": v[-1]}


def reliability(seqs: Sequence[int]) -> dict:
    """Same algorithm as dashboard/js/metrics.js computeReliability()."""
    segments: List[dict] = []
    cur = None
    for s in seqs:
        if s is None or s < 0:
            continue
        if cur is None or s < cur["last"]:
            cur = {"min": s, "max": s, "last": s, "set": {s}}
            segments.append(cur)
        else:
            cur["max"] = max(cur["max"], s)
            cur["last"] = s
            cur["set"].add(s)
    received = sum(len(g["set"]) for g in segments)
    expected = sum(g["max"] - g["min"] + 1 for g in segments)
    return {
        "received": received,
        "expected": expected,
        "lost": expected - received,
        "pct": (100.0 * received / expected) if expected else None,
        "segments": len(segments),
    }
