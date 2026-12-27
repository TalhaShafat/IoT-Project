#!/usr/bin/env python3
"""Compute the four evaluation parameters from the project proposal.

1. End-to-end latency      (target < 3 s)
2. Heart-rate accuracy     (target MAE within +/-5 BPM vs a reference oximeter)
3. Positioning error       (target < 10 m in open sky)
4. Data-delivery reliability (% of transmitted packets stored in Firebase)

Input: the CSV exported from the dashboard ("Export CSV" button) and/or a JSON
export of /patients/<id> (or its /readings child) from the Firebase console.

Examples
--------
  python tools/evaluate.py --csv cardiac_readings.csv
  python tools/evaluate.py --firebase-json export.json --truth 33.642100,72.990300
  python tools/evaluate.py --csv run.csv --reference oximeter.csv --match-window 5

The reference CSV needs two columns: ``time`` (ISO-8601 UTC or epoch ms) and
``bpm`` - e.g. readings written down from a pulse oximeter during the trial.
"""
from __future__ import annotations

import argparse
import csv
import json
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cardiac_common import haversine_m, reliability, summary  # noqa: E402

TARGET_LATENCY_MS = 3000
TARGET_MAE_BPM = 5
TARGET_POS_M = 10


def _num(v) -> Optional[float]:
    if v is None or v == "":
        return None
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def parse_time_ms(v: str) -> Optional[float]:
    v = (v or "").strip()
    if not v:
        return None
    try:
        x = float(v)
        return x * 1000 if x < 1e11 else x  # seconds or milliseconds
    except ValueError:
        pass
    try:
        dt = datetime.fromisoformat(v.replace("Z", "+00:00"))
    except ValueError:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    return dt.timestamp() * 1000


def load_csv(path: Path) -> List[Dict]:
    out = []
    with path.open(newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            rec = {
                "key": row.get("key"),
                "seq": int(row["seq"]) if (row.get("seq") or "").isdigit() else None,
                "bpm": _num(row.get("bpm")) or 0,
                "lat": _num(row.get("lat")),
                "lng": _num(row.get("lng")),
                "fix": 1 if row.get("fix") in ("1", "true", "True") else 0,
                "device_ts": _num(row.get("device_ts")),
                "server_ts": _num(row.get("server_ts")),
                "dashboard_ts": _num(row.get("dashboard_ts")),
            }
            out.append(rec)
    return out


def load_firebase_json(path: Path) -> List[Dict]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(data, dict) and "readings" in data and isinstance(data["readings"], dict):
        data = data["readings"]
    if not isinstance(data, dict):
        raise SystemExit("unexpected JSON structure: expected the readings object")
    out = []
    for key, r in data.items():
        if not isinstance(r, dict):
            continue
        out.append({
            "key": key,
            "seq": r.get("seq") if isinstance(r.get("seq"), int) else None,
            "bpm": _num(r.get("bpm")) or 0,
            "lat": _num(r.get("lat")),
            "lng": _num(r.get("lng")),
            "fix": 1 if r.get("fix") == 1 else 0,
            "device_ts": _num(r.get("device_ts")),
            "server_ts": _num(r.get("server_ts")),
            "dashboard_ts": None,
        })
    return out


def record_time(r: Dict) -> float:
    for k in ("device_ts", "server_ts", "dashboard_ts"):
        if r.get(k) is not None:
            return r[k]
    return 0.0


def evaluate(records: List[Dict], truth=None, reference=None, match_window_s: float = 5.0) -> Dict:
    records = sorted(records, key=record_time)
    res: Dict = {"records": len(records)}

    e2e = [r["dashboard_ts"] - r["device_ts"] for r in records
           if r.get("dashboard_ts") is not None and r.get("device_ts") is not None]
    upload = [r["server_ts"] - r["device_ts"] for r in records
              if r.get("server_ts") is not None and r.get("device_ts") is not None]
    res["latency_e2e_ms"] = summary(e2e)
    res["latency_upload_ms"] = summary(upload)

    res["reliability"] = reliability([r["seq"] for r in records])

    if truth is not None:
        errs = [haversine_m(r["lat"], r["lng"], truth[0], truth[1]) for r in records
                if r["fix"] == 1 and r["lat"] is not None and r["lng"] is not None]
        res["position_error_m"] = summary(errs)

    if reference:
        pairs = []
        for t_ref, bpm_ref in reference:
            best, best_dt = None, None
            for r in records:
                if r["bpm"] <= 0:
                    continue
                dt = abs(record_time(r) - t_ref) / 1000
                if dt <= match_window_s and (best_dt is None or dt < best_dt):
                    best, best_dt = r, dt
            if best is not None:
                pairs.append((bpm_ref, best["bpm"]))
        res["hr_pairs"] = len(pairs)
        res["hr_abs_error_bpm"] = summary(abs(a - b) for a, b in pairs)
    return res


def load_reference(path: Path):
    out = []
    with path.open(newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            t = parse_time_ms(row.get("time", ""))
            b = _num(row.get("bpm"))
            if t is not None and b is not None:
                out.append((t, b))
    return out


def _fmt(v, unit="", digits=1):
    return "-" if v is None else f"{v:.{digits}f}{unit}"


def report(res: Dict) -> str:
    lines = ["| Parameter | Result | Target | Verdict |", "|---|---|---|---|"]
    e2e = res["latency_e2e_ms"]
    up = res["latency_upload_ms"]
    if e2e["n"]:
        ok = e2e["p95"] < TARGET_LATENCY_MS
        lines.append(f"| End-to-end latency (n={e2e['n']}) | mean {_fmt(e2e['mean'], ' ms', 0)}, "
                     f"p95 {_fmt(e2e['p95'], ' ms', 0)}, max {_fmt(e2e['max'], ' ms', 0)} | < 3000 ms | "
                     f"{'PASS' if ok else 'FAIL'} |")
    if up["n"]:
        lines.append(f"| Gateway -> cloud latency (n={up['n']}) | mean {_fmt(up['mean'], ' ms', 0)}, "
                     f"p95 {_fmt(up['p95'], ' ms', 0)} | (part of the above) | - |")
    if "hr_abs_error_bpm" in res:
        h = res["hr_abs_error_bpm"]
        ok = h["n"] > 0 and h["mean"] <= TARGET_MAE_BPM
        lines.append(f"| Heart-rate MAE (pairs={res['hr_pairs']}) | {_fmt(h['mean'], ' BPM', 2)} "
                     f"(max {_fmt(h['max'], ' BPM', 1)}) | <= 5 BPM | {'PASS' if ok else 'FAIL'} |")
    if "position_error_m" in res:
        p = res["position_error_m"]
        ok = p["n"] > 0 and p["mean"] < TARGET_POS_M
        lines.append(f"| Positioning error (fixes={p['n']}) | mean {_fmt(p['mean'], ' m')}, "
                     f"p95 {_fmt(p['p95'], ' m')} | < 10 m | {'PASS' if ok else 'FAIL'} |")
    rel = res["reliability"]
    lines.append(f"| Data-delivery reliability | {_fmt(rel['pct'], ' %', 2)} "
                 f"({rel['received']}/{rel['expected']}, {rel['lost']} lost) | report | - |")
    return "\n".join(lines)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--csv", type=Path, action="append", default=[], help="dashboard CSV export")
    ap.add_argument("--firebase-json", type=Path, help="Firebase JSON export")
    ap.add_argument("--truth", help="ground-truth position 'lat,lng'")
    ap.add_argument("--reference", type=Path, help="reference oximeter CSV (time,bpm)")
    ap.add_argument("--match-window", type=float, default=5.0, help="seconds for HR matching")
    ap.add_argument("--json", action="store_true", help="print raw JSON results")
    args = ap.parse_args(argv)

    records: List[Dict] = []
    for p in args.csv:
        records += load_csv(p)
    if args.firebase_json:
        records += load_firebase_json(args.firebase_json)
    if not records:
        ap.error("no records: pass --csv and/or --firebase-json")
    # The same record can appear in several exports; keep one per key.
    uniq = {}
    for r in records:
        k = r.get("key") or f"{r.get('device_ts')}-{r.get('seq')}"
        if k not in uniq or (uniq[k].get("dashboard_ts") is None and r.get("dashboard_ts") is not None):
            uniq[k] = r
    records = list(uniq.values())

    truth = None
    if args.truth:
        try:
            lat_s, lng_s = args.truth.split(",")
            truth = (float(lat_s), float(lng_s))
        except ValueError:
            ap.error("--truth must look like 33.642100,72.990300")
    reference = load_reference(args.reference) if args.reference else None

    res = evaluate(records, truth, reference, args.match_window)
    if args.json:
        print(json.dumps(res, indent=2, default=list))
    else:
        print(f"Records analysed: {res['records']}\n")
        print(report(res))
    return 0


if __name__ == "__main__":
    sys.exit(main())
