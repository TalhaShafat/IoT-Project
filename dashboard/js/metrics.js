// metrics.js - pure functions used by the dashboard (and its unit tests).
// No DOM access here, so the logic can be tested with `node --test`.

/** Classify a heart-rate value. 0 means "no valid reading". */
export function classifyBpm(bpm, low = 50, high = 120) {
  if (!Number.isFinite(bpm) || bpm <= 0) return 'no_signal';
  if (bpm < low) return 'bradycardia';
  if (bpm > high) return 'tachycardia';
  return 'normal';
}

export const STATUS_LABEL = {
  normal: 'Normal',
  bradycardia: 'Bradycardia',
  tachycardia: 'Tachycardia',
  no_signal: 'No signal',
};

/** True when the status should raise a clinical alert. */
export function isAbnormal(status) {
  return status === 'bradycardia' || status === 'tachycardia';
}

/** Has this record ever carried a usable position? */
export function hasPosition(rec) {
  return (
    rec != null &&
    Number.isFinite(rec.lat) &&
    Number.isFinite(rec.lng) &&
    !(rec.lat === 0 && rec.lng === 0) &&
    Math.abs(rec.lat) <= 90 &&
    Math.abs(rec.lng) <= 180
  );
}

/**
 * Packet-delivery reliability from sequence numbers.
 * Records must be in chronological order. The gateway uploads its queue
 * first-in-first-out, so within one power cycle seq only increases; the
 * ATmega's counter restarts at 0 after a reboot, so a decrease in seq starts
 * a new segment. Within a segment expected = max - min + 1. A repeated seq
 * (same packet seen twice) is counted once.
 */
export function computeReliability(records) {
  const seqs = records
    .map((r) => r.seq)
    .filter((s) => Number.isInteger(s) && s >= 0);
  if (seqs.length === 0) return { received: 0, expected: 0, lost: 0, pct: null, segments: 0 };
  const segments = [];
  let cur = null;
  for (const s of seqs) {
    if (cur === null || s < cur.last) {
      cur = { min: s, max: s, last: s, set: new Set([s]) };
      segments.push(cur);
    } else {
      cur.max = Math.max(cur.max, s);
      cur.last = s;
      cur.set.add(s);
    }
  }
  let received = 0;
  let expected = 0;
  for (const seg of segments) {
    received += seg.set.size;
    expected += seg.max - seg.min + 1;
  }
  const lost = expected - received;
  return { received, expected, lost, pct: expected ? (100 * received) / expected : null, segments: segments.length };
}

/** Summary statistics for a list of numbers (e.g. latencies in ms). */
export function stats(values) {
  const v = values.filter((x) => Number.isFinite(x)).sort((a, b) => a - b);
  if (v.length === 0) return { n: 0, mean: null, p50: null, p95: null, min: null, max: null };
  const q = (p) => {
    const idx = (v.length - 1) * p;
    const lo = Math.floor(idx);
    const hi = Math.ceil(idx);
    return v[lo] + (v[hi] - v[lo]) * (idx - lo);
  };
  const mean = v.reduce((a, b) => a + b, 0) / v.length;
  return { n: v.length, mean, p50: q(0.5), p95: q(0.95), min: v[0], max: v[v.length - 1] };
}

/** Great-circle distance in metres (haversine). */
export function haversine(lat1, lng1, lat2, lng2) {
  const R = 6371008.8;
  const toRad = (d) => (d * Math.PI) / 180;
  const dLat = toRad(lat2 - lat1);
  const dLng = toRad(lng2 - lng1);
  const a =
    Math.sin(dLat / 2) ** 2 +
    Math.cos(toRad(lat1)) * Math.cos(toRad(lat2)) * Math.sin(dLng / 2) ** 2;
  return 2 * R * Math.asin(Math.min(1, Math.sqrt(a)));
}

/** Normalise a raw database record into the shape the UI uses. */
export function normaliseRecord(key, raw, receivedAt) {
  if (raw == null || typeof raw !== 'object') return null;
  const num = (x) => (typeof x === 'number' && Number.isFinite(x) ? x : null);
  const rec = {
    key: String(key),
    seq: Number.isInteger(raw.seq) ? raw.seq : null,
    bpm: num(raw.bpm) ?? 0,
    lat: num(raw.lat),
    lng: num(raw.lng),
    fix: raw.fix === 1 || raw.fix === true ? 1 : 0,
    gpsUtc: typeof raw.gps_utc === 'string' ? raw.gps_utc : null,
    deviceTs: num(raw.device_ts),
    serverTs: num(raw.server_ts),
    receivedAt: num(receivedAt),
  };
  // Upload latency: gateway arrival -> stored in Firebase (both NTP/UTC).
  rec.uploadLatencyMs =
    rec.deviceTs != null && rec.serverTs != null ? rec.serverTs - rec.deviceTs : null;
  // End-to-end latency: gateway arrival -> rendered on this dashboard.
  rec.e2eLatencyMs =
    rec.deviceTs != null && rec.receivedAt != null ? rec.receivedAt - rec.deviceTs : null;
  return rec;
}

/** The best timestamp available for ordering / display. */
export function recordTime(rec) {
  return rec.deviceTs ?? rec.serverTs ?? rec.receivedAt ?? 0;
}

function csvCell(v) {
  if (v == null) return '';
  const s = String(v);
  return /[",\n\r]/.test(s) ? `"${s.replace(/"/g, '""')}"` : s;
}

/** CSV export used for the evaluation (tools/evaluate.py reads this). */
export function toCsv(records, low = 50, high = 120) {
  const header = [
    'key', 'seq', 'bpm', 'status', 'lat', 'lng', 'fix', 'gps_utc',
    'device_ts', 'server_ts', 'dashboard_ts', 'upload_latency_ms', 'e2e_latency_ms',
  ];
  const rows = records.map((r) => [
    r.key, r.seq, r.bpm, classifyBpm(r.bpm, low, high), r.lat, r.lng, r.fix, r.gpsUtc,
    r.deviceTs, r.serverTs, r.receivedAt, r.uploadLatencyMs, r.e2eLatencyMs,
  ].map(csvCell).join(','));
  return [header.join(','), ...rows].join('\n') + '\n';
}

/** Human-friendly "x s ago". */
export function timeAgo(ms, now = Date.now()) {
  if (!Number.isFinite(ms)) return '—';
  const s = Math.max(0, Math.round((now - ms) / 1000));
  if (s < 60) return `${s} s ago`;
  const m = Math.floor(s / 60);
  if (m < 60) return `${m} min ago`;
  const h = Math.floor(m / 60);
  if (h < 48) return `${h} h ago`;
  return `${Math.floor(h / 24)} d ago`;
}

export function formatCoord(v) {
  return Number.isFinite(v) ? v.toFixed(6) : '—';
}

/** Validate threshold settings typed by the user. */
export function validThresholds(low, high) {
  return Number.isFinite(low) && Number.isFinite(high) && low >= 20 && high <= 250 && low < high;
}
