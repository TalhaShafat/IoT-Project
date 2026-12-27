// Dashboard logic tests.  Run:  node --test tests/
import assert from 'node:assert/strict';
import { test } from 'node:test';

import {
  classifyBpm, computeReliability, haversine, hasPosition, normaliseRecord,
  stats, toCsv, timeAgo, validThresholds,
} from '../dashboard/js/metrics.js';
import { DemoSource } from '../dashboard/js/demo-source.js';

test('classifyBpm uses inclusive normal range', () => {
  assert.equal(classifyBpm(0), 'no_signal');
  assert.equal(classifyBpm(NaN), 'no_signal');
  assert.equal(classifyBpm(49), 'bradycardia');
  assert.equal(classifyBpm(50), 'normal');
  assert.equal(classifyBpm(120), 'normal');
  assert.equal(classifyBpm(121), 'tachycardia');
  assert.equal(classifyBpm(95, 60, 90), 'tachycardia');
});

test('reliability handles loss, reboot and duplicates', () => {
  const recs = [0, 1, 2, 4, 5, 0, 1, 3].map((seq) => ({ seq }));
  const r = computeReliability(recs);
  assert.deepEqual([r.received, r.expected, r.lost, r.segments], [8, 10, 2, 2]);
  assert.equal(r.pct, 80);
  assert.equal(computeReliability([{ seq: 5 }, { seq: 5 }, { seq: 6 }]).expected, 2);
  assert.equal(computeReliability([]).pct, null);
});

test('stats percentiles', () => {
  const s = stats([1, 2, 3, 4, 100]);
  assert.equal(s.n, 5);
  assert.equal(s.p50, 3);
  assert.equal(s.mean, 22);
  assert.equal(stats([]).mean, null);
});

test('haversine distance', () => {
  assert.ok(Math.abs(haversine(0, 0, 1, 0) - 111195) < 5);
});

test('normaliseRecord computes both latencies', () => {
  const r = normaliseRecord('k', { seq: 1, bpm: 80, lat: 33.6, lng: 72.9, fix: 1, device_ts: 1000, server_ts: 1400 }, 1900);
  assert.equal(r.uploadLatencyMs, 400);
  assert.equal(r.e2eLatencyMs, 900);
  const h = normaliseRecord('h', { seq: 2, bpm: 80, lat: 0, lng: 0, fix: 0, server_ts: 5 }, null);
  assert.equal(h.e2eLatencyMs, null);
  assert.equal(hasPosition(h), false);
  assert.equal(normaliseRecord('x', null, 1), null);
  assert.equal(normaliseRecord('x', 'text', 1), null);
});

test('CSV export escapes and has all columns', () => {
  const r = normaliseRecord('a,"b"', { seq: 1, bpm: 130, lat: 1, lng: 2, fix: 1, device_ts: 10, server_ts: 20 }, 30);
  const csv = toCsv([r]);
  const [head, row] = csv.trim().split('\n');
  assert.equal(head.split(',').length, 13);
  assert.ok(row.startsWith('"a,""b""",1,130,tachycardia,'));
});

test('validThresholds', () => {
  assert.ok(validThresholds(50, 120));
  assert.ok(!validThresholds(120, 50));
  assert.ok(!validThresholds(10, 120));
  assert.ok(!validThresholds(50, 300));
  assert.ok(!validThresholds(NaN, 120));
});

test('timeAgo', () => {
  assert.equal(timeAgo(1000, 6000), '5 s ago');
  assert.equal(timeAgo(0, 120000), '2 min ago');
  assert.equal(timeAgo(NaN), '—');
});

test('demo source emits gateway-shaped records with history and live ticks', async () => {
  const got = [];
  const src = new DemoSource({ intervalMs: 20 });
  await new Promise((resolve) => {
    src.start({
      onReading: (key, raw, receivedAt) => {
        got.push({ key, raw, receivedAt });
        if (got.length === 62) resolve();
      },
      onGateway: () => {},
      onStatus: () => {},
      onProfile: () => {},
    });
  });
  src.stop();
  const history = got.slice(0, 60);
  assert.ok(history.every((g) => g.receivedAt === null));
  assert.ok(got.slice(60).every((g) => typeof g.receivedAt === 'number'));
  for (const { key, raw } of got) {
    const r = normaliseRecord(key, raw, null);
    for (const k of ['seq', 'bpm', 'lat', 'lng', 'fix', 'device_ts', 'server_ts']) assert.ok(k in raw, k);
    assert.ok(r.uploadLatencyMs > 0 && r.uploadLatencyMs < 3000);
  }
  // seq strictly increasing (gaps = simulated loss)
  for (let i = 1; i < got.length; i++) assert.ok(got[i].raw.seq > got[i - 1].raw.seq);
  // the back-filled history contains a tachycardia episode
  assert.ok(history.some((g) => classifyBpm(g.raw.bpm) === 'tachycardia'));
  const rel = computeReliability(got.map((g) => g.raw));
  assert.ok(rel.pct > 90);
});
