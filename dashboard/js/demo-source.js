// demo-source.js - in-browser simulated patient for DEMO mode.
// -----------------------------------------------------------------------------
// Produces records in exactly the JSON shape the ESP32 gateway writes to
// Firebase (seq, bpm, lat, lng, fix, gps_utc, device_ts, server_ts), so the
// rest of the dashboard runs the same code path as in live mode.
// The values are SIMULATED and only exist to demonstrate the user interface.
// -----------------------------------------------------------------------------

// A walking loop around NUST H-12, Islamabad (lat, lng).
const ROUTE = [
  [33.64232, 72.99012], [33.64312, 72.99105], [33.64395, 72.99218],
  [33.64341, 72.99331], [33.64247, 72.99402], [33.64148, 72.99335],
  [33.64091, 72.99208], [33.64129, 72.99087], [33.64232, 72.99012],
];

const WALK_SPEED_MPS = 1.1;

function mulberry32(seed) {
  let a = seed >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = a;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function segLengthM(a, b) {
  const dLat = (b[0] - a[0]) * 111320;
  const dLng = (b[1] - a[1]) * 111320 * Math.cos((a[0] * Math.PI) / 180);
  return Math.hypot(dLat, dLng);
}

const SEGMENTS = ROUTE.slice(0, -1).map((p, i) => segLengthM(p, ROUTE[i + 1]));
const LOOP_M = SEGMENTS.reduce((a, b) => a + b, 0);

function positionAt(distanceM) {
  let d = ((distanceM % LOOP_M) + LOOP_M) % LOOP_M;
  for (let i = 0; i < SEGMENTS.length; i++) {
    if (d <= SEGMENTS[i]) {
      const f = d / SEGMENTS[i];
      return [
        ROUTE[i][0] + (ROUTE[i + 1][0] - ROUTE[i][0]) * f,
        ROUTE[i][1] + (ROUTE[i + 1][1] - ROUTE[i][1]) * f,
      ];
    }
    d -= SEGMENTS[i];
  }
  return ROUTE[0];
}

function isoUtc(ms) {
  return new Date(Math.floor(ms / 1000) * 1000).toISOString().replace('.000Z', 'Z');
}

export class DemoSource {
  constructor({ intervalMs = 10000, patientId = 'patient-001', seed = 20261227 } = {}) {
    this.kind = 'demo';
    this.baseIntervalMs = intervalMs;
    this.intervalMs = intervalMs;
    this.patientId = patientId;
    this.rand = mulberry32(seed);
    this.seq = 0;
    this.event = null; // { kind, remaining }
    this.timer = null;
    this.handlers = null;
    this.t0 = Date.now();
  }

  gauss() {
    const u = Math.max(1e-9, this.rand());
    const v = this.rand();
    return Math.sqrt(-2 * Math.log(u)) * Math.cos(2 * Math.PI * v);
  }

  // Heart rate for a given time, including any active event.
  heartRate(ms) {
    const minutes = (ms - this.t0) / 60000;
    let hr = 74 + 4 * Math.sin(minutes / 3) + 1.5 * this.gauss();
    if (this.event) {
      const k = this.event.kind;
      const n = this.event.total - this.event.remaining; // progress
      if (k === 'tachycardia') hr = Math.min(148, 118 + 9 * n) + 2 * this.gauss();
      if (k === 'bradycardia') hr = 44 + 1.5 * this.gauss();
      if (k === 'no_signal') hr = 0;
    }
    return Math.max(0, Math.round(hr));
  }

  makeRecord(deviceTs, { live }) {
    // Occasionally drop a packet so the reliability metric is exercised.
    if (this.rand() < 0.012) this.seq += 1;
    const seq = this.seq++;

    const gpsLoss = this.event && this.event.kind === 'gps_loss';
    const distance = ((deviceTs - this.t0) / 1000) * WALK_SPEED_MPS + 400;
    const [lat0, lng0] = positionAt(distance);
    const noiseM = 2.5;
    const lat = lat0 + (this.gauss() * noiseM) / 111320;
    const lng = lng0 + (this.gauss() * noiseM) / (111320 * Math.cos((lat0 * Math.PI) / 180));
    if (!gpsLoss) this.lastFix = [lat, lng];
    const pos = gpsLoss ? this.lastFix || [0, 0] : [lat, lng];

    const bpm = this.heartRate(deviceTs);
    const uploadMs = 260 + Math.round(this.rand() * 420 + Math.abs(this.gauss()) * 90);
    const rec = {
      seq,
      bpm,
      lat: Number(pos[0].toFixed(6)),
      lng: Number(pos[1].toFixed(6)),
      fix: gpsLoss ? 0 : 1,
      gps_utc: isoUtc(deviceTs - 60),
      status: '',
      abnormal: false,
      device_ts: deviceTs,
      server_ts: deviceTs + uploadMs,
    };
    if (this.event) {
      this.event.remaining -= 1;
      if (this.event.remaining <= 0) this.event = null;
    } else if (live && this.rand() < 0.02) {
      // rare spontaneous episode so the alert path is visible in long demos
      this.triggerEvent(this.rand() < 0.7 ? 'tachycardia' : 'bradycardia');
    }
    return rec;
  }

  start(handlers) {
    this.handlers = handlers;
    handlers.onStatus({ state: 'demo', text: 'Demo mode – simulated patient' });
    handlers.onProfile({
      name: 'Demo Patient',
      age: 58,
      condition: 'Post-MI follow-up (simulated)',
    });

    // Back-fill the last 10 minutes so charts are populated immediately,
    // including one tachycardia episode.
    const now = Date.now();
    const n = 60;
    this.t0 = now - n * this.baseIntervalMs;
    for (let i = 0; i < n; i++) {
      const ts = this.t0 + i * this.baseIntervalMs + Math.round(this.rand() * 40);
      if (i === 24) this.triggerEvent('tachycardia');
      if (i === 47) this.triggerEvent('gps_loss', 2);
      const rec = this.makeRecord(ts, { live: false });
      handlers.onReading(`${ts}-${rec.seq}`, rec, null); // historical: no e2e latency
    }
    this.emitGateway();
    this.schedule();
  }

  schedule() {
    clearTimeout(this.timer);
    this.timer = setTimeout(() => this.tick(), this.intervalMs);
  }

  tick() {
    if (!this.handlers) return;
    const now = Date.now();
    const e2e = 380 + Math.round(this.rand() * 520);
    const deviceTs = now - e2e;
    const rec = this.makeRecord(deviceTs, { live: true });
    rec.server_ts = Math.min(rec.server_ts, now - 40);
    this.handlers.onReading(`${deviceTs}-${rec.seq}`, rec, now);
    this.emitGateway();
    this.schedule();
  }

  emitGateway() {
    this.handlers.onGateway({
      rssi: -58 - Math.round(this.rand() * 12),
      queue: 0,
      dropped: 0,
      rejected: 0,
      uptime_s: Math.round((Date.now() - this.t0) / 1000) + 3600,
      last_seen: Date.now(),
    });
  }

  /** kind: tachycardia | bradycardia | no_signal | gps_loss */
  triggerEvent(kind, readings) {
    const total = readings || { tachycardia: 6, bradycardia: 5, no_signal: 2, gps_loss: 3 }[kind] || 4;
    this.event = { kind, total, remaining: total };
  }

  /** Fast demo = one record every 2 s instead of every 10 s. */
  setFast(fast) {
    this.intervalMs = fast ? 2000 : this.baseIntervalMs;
    if (this.handlers) this.schedule();
  }

  stop() {
    clearTimeout(this.timer);
    this.handlers = null;
  }
}
