// app.js - caregiver dashboard (Application layer)
// -----------------------------------------------------------------------------
// Renders the live heart-rate + location feed written by the ESP32 gateway.
// Data source: Firebase Realtime Database (live mode) or an in-browser
// simulated patient (demo mode, used when no Firebase project is configured).
// -----------------------------------------------------------------------------
import { FIREBASE_CONFIG, SETTINGS } from './config.js';
import {
  classifyBpm, computeReliability, formatCoord, hasPosition, isAbnormal,
  normaliseRecord, recordTime, STATUS_LABEL, stats, timeAgo, toCsv, validThresholds,
} from './metrics.js';
import { DemoSource } from './demo-source.js';
import { FirebaseSource } from './firebase-source.js';

const $ = (id) => document.getElementById(id);
const STORAGE_KEY = 'cardiac-monitor-settings-v1';
const TABLE_ROWS = 50;
const TRAIL_POINTS = 90;

// ------------------------------------------------------------------ state ---
const params = new URLSearchParams(location.search);
const requestedPatient = params.get('patient');
const patientId = requestedPatient && /^[A-Za-z0-9_-]{1,64}$/.test(requestedPatient)
  ? requestedPatient
  : SETTINGS.patientId;
const firebaseConfigured = Boolean(FIREBASE_CONFIG.databaseURL && FIREBASE_CONFIG.apiKey);
const demoMode = params.get('demo') === '1' || !firebaseConfigured;

const state = {
  records: [],            // sorted by recordTime ascending
  byKey: new Map(),
  low: SETTINGS.bpmLow,
  high: SETTINGS.bpmHigh,
  sound: false,
  alerts: [],             // newest first
  activeAlert: null,
  prev: { status: null, fix: null },
  gateway: null,
  lastLiveAt: null,       // local time when the last live record arrived
  source: null,
  connState: 'offline',
  connText: '',
};

// --------------------------------------------------------------- settings ---
function loadSettings() {
  try {
    const s = JSON.parse(localStorage.getItem(STORAGE_KEY) || 'null');
    if (s && validThresholds(Number(s.low), Number(s.high))) {
      state.low = Number(s.low);
      state.high = Number(s.high);
    }
    if (s && typeof s.sound === 'boolean') state.sound = s.sound;
  } catch {
    /* storage unavailable: keep defaults */
  }
}

function saveSettings() {
  try {
    localStorage.setItem(STORAGE_KEY, JSON.stringify({ low: state.low, high: state.high, sound: state.sound }));
  } catch {
    /* ignore */
  }
}

// ---------------------------------------------------------------- helpers ---
function css(name) {
  return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
}

function fmtTime(ms, withDate = false) {
  if (!Number.isFinite(ms)) return '—';
  const d = new Date(ms);
  const t = d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
  return withDate ? `${d.toLocaleDateString()} ${t}` : t;
}

function fmtMs(ms) {
  if (!Number.isFinite(ms)) return '—';
  return ms >= 1000 ? `${(ms / 1000).toFixed(2)} s` : `${Math.round(ms)} ms`;
}

function mapsUrl(lat, lng) {
  return `https://www.google.com/maps/search/?api=1&query=${lat.toFixed(6)},${lng.toFixed(6)}`;
}

function el(tag, props = {}, children = []) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(props)) {
    if (k === 'class') e.className = v;
    else if (k === 'text') e.textContent = v;
    else if (k === 'dataset') Object.assign(e.dataset, v);
    else e.setAttribute(k, v);
  }
  for (const c of children) e.append(c);
  return e;
}

function nowRef() {
  return state.source && typeof state.source.now === 'function' ? state.source.now() : Date.now();
}

function latestRecord() {
  return state.records[state.records.length - 1] || null;
}

function lastPositioned() {
  for (let i = state.records.length - 1; i >= 0; i--) {
    if (hasPosition(state.records[i])) return state.records[i];
  }
  return null;
}

// ----------------------------------------------------------- connection UI ---
function setConn(st, text) {
  state.connState = st;
  state.connText = text;
  $('connBadge').dataset.state = st;
  $('connText').textContent = text;
}

// ------------------------------------------------------------------ chart ---
let chart = null;

function initChart() {
  if (typeof window.Chart === 'undefined') {
    $('hrChart').replaceWith(el('div', { class: 'map-fallback', text: 'Chart library unavailable (offline).' }));
    return;
  }
  const ctx = $('hrChart').getContext('2d');
  const grid = css('--border');
  const muted = css('--muted');
  chart = new window.Chart(ctx, {
    type: 'line',
    data: {
      datasets: [
        {
          label: 'Heart rate (BPM)',
          data: [],
          borderColor: css('--hr'),
          backgroundColor: css('--hr'),
          borderWidth: 2,
          tension: 0.25,
          spanGaps: false,
          pointRadius: (c) => (c.raw && c.raw.status !== 'normal' ? 4 : 2),
          pointBackgroundColor: (c) => statusColor(c.raw && c.raw.status),
          pointBorderColor: (c) => statusColor(c.raw && c.raw.status),
        },
        { label: 'High threshold', data: [], borderColor: css('--warn'), borderDash: [6, 4], borderWidth: 1.5, pointRadius: 0 },
        { label: 'Low threshold', data: [], borderColor: css('--warn'), borderDash: [6, 4], borderWidth: 1.5, pointRadius: 0 },
      ],
    },
    options: {
      animation: false,
      maintainAspectRatio: false,
      parsing: false,
      interaction: { mode: 'nearest', intersect: false, axis: 'x' },
      plugins: {
        legend: { display: false },
        tooltip: {
          filter: (item) => item.datasetIndex === 0,
          callbacks: {
            title: (items) => fmtTime(items[0].parsed.x, true),
            label: (item) => `${item.parsed.y} BPM – ${STATUS_LABEL[item.raw.status] || ''}`,
          },
        },
      },
      scales: {
        x: {
          type: 'linear',
          grid: { color: grid },
          ticks: { color: muted, maxTicksLimit: 8, callback: (v) => new Date(v).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' }) },
        },
        y: {
          suggestedMin: 30,
          suggestedMax: 160,
          grid: { color: grid },
          ticks: { color: muted },
          title: { display: true, text: 'BPM', color: muted },
        },
      },
    },
  });
}

function statusColor(status) {
  switch (status) {
    case 'tachycardia': return css('--danger');
    case 'bradycardia': return css('--warn');
    case 'no_signal': return css('--idle');
    default: return css('--hr');
  }
}

function renderChart() {
  if (!chart) return;
  const pts = state.records.map((r) => ({
    x: recordTime(r),
    y: r.bpm > 0 ? r.bpm : null,
    status: classifyBpm(r.bpm, state.low, state.high),
  }));
  chart.data.datasets[0].data = pts;
  if (pts.length) {
    const x0 = pts[0].x;
    const x1 = pts[pts.length - 1].x;
    chart.data.datasets[1].data = [{ x: x0, y: state.high }, { x: x1, y: state.high }];
    chart.data.datasets[2].data = [{ x: x0, y: state.low }, { x: x1, y: state.low }];
    chart.options.scales.x.min = x0;
    chart.options.scales.x.max = x1;
  }
  chart.update('none');
}

// -------------------------------------------------------------------- map ---
let map = null;
let marker = null;
let trail = null;
let mapCentered = false;

function initMap() {
  if (typeof window.L === 'undefined') {
    $('mapFallback').hidden = false;
    return;
  }
  const L = window.L;
  // The view is set when the first position arrives (renderMap), so no tiles
  // are fetched for a placeholder view. Without any position after 4 s a
  // default view (NUST H-12, Islamabad) is shown.
  map = L.map('map', { zoomControl: true, attributionControl: true });
  L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png', {
    maxZoom: 19,
    attribution: '&copy; OpenStreetMap contributors',
  }).addTo(map);
  trail = L.polyline([], { color: css('--accent'), weight: 3, opacity: 0.6 }).addTo(map);
  setTimeout(() => {
    if (!mapCentered) map.setView([33.6425, 72.9925], 15);
  }, 4000);
}

function renderMap() {
  const rec = lastPositioned();
  const link = $('gmapsLink');
  if (!rec) {
    link.setAttribute('aria-disabled', 'true');
    link.removeAttribute('href');
    return;
  }
  link.removeAttribute('aria-disabled');
  link.href = mapsUrl(rec.lat, rec.lng);
  if (!map) return;
  const L = window.L;
  const status = classifyBpm(rec.bpm, state.low, state.high);
  const icon = L.divIcon({
    className: '',
    html: `<div class="patient-marker" data-status="${status}" data-fix="${rec.fix}"></div>`,
    iconSize: [22, 22],
    iconAnchor: [11, 11],
  });
  const popup = el('div', {}, [
    el('strong', { text: rec.bpm > 0 ? `${rec.bpm} BPM` : 'No HR signal' }),
    el('br'),
    document.createTextNode(`${formatCoord(rec.lat)}, ${formatCoord(rec.lng)}`),
    el('br'),
    document.createTextNode(rec.fix ? `GPS fix · ${fmtTime(recordTime(rec))}` : 'Last known position (no fix)'),
  ]);
  if (!marker) {
    marker = L.marker([rec.lat, rec.lng], { icon, keyboard: false, title: 'Patient' }).addTo(map);
    marker.bindPopup(popup);
  } else {
    marker.setLatLng([rec.lat, rec.lng]);
    marker.setIcon(icon);
    marker.setPopupContent(popup);
  }
  const pts = state.records.filter((r) => r.fix === 1 && hasPosition(r)).slice(-TRAIL_POINTS).map((r) => [r.lat, r.lng]);
  trail.setLatLngs(pts);
  if (!mapCentered) {
    map.setView([rec.lat, rec.lng], 17);
    mapCentered = true;
  }
}

// ------------------------------------------------------------------ tiles ---
function renderTiles() {
  const rec = latestRecord();
  const tile = $('hrTile');
  if (!rec) return;
  const status = classifyBpm(rec.bpm, state.low, state.high);
  tile.dataset.status = status;
  $('hrValue').textContent = rec.bpm > 0 ? String(rec.bpm) : '—';
  $('hrStatus').textContent = STATUS_LABEL[status];

  const pos = lastPositioned();
  if (pos) {
    $('locValue').textContent = `${formatCoord(pos.lat)}, ${formatCoord(pos.lng)}`;
    $('locSub').textContent = rec.fix === 1
      ? `GPS fix · updated ${timeAgo(recordTime(rec), nowRef())}`
      : `No GPS fix – last known position (${timeAgo(recordTime(pos), nowRef())})`;
  } else {
    $('locValue').textContent = '—';
    $('locSub').textContent = 'Waiting for first GPS fix…';
  }

  const live = state.records.filter((r) => r.e2eLatencyMs != null);
  const e2e = stats(live.map((r) => r.e2eLatencyMs));
  const up = stats(state.records.map((r) => r.uploadLatencyMs));
  if (live.length) {
    const last = live[live.length - 1].e2eLatencyMs;
    $('latValue').textContent = fmtMs(last);
    $('latSub').textContent = `mean ${fmtMs(e2e.mean)} · p95 ${fmtMs(e2e.p95)} · n=${e2e.n} · target < 3 s`;
  } else if (up.n) {
    $('latValue').textContent = fmtMs(up.mean);
    $('latSub').textContent = `gateway → cloud (history, n=${up.n}); live value after next reading`;
  } else {
    $('latValue').textContent = '—';
    $('latSub').textContent = 'Target < 3 s';
  }

  const rel = computeReliability(state.records);
  $('relValue').textContent = rel.pct == null ? '—' : `${rel.pct.toFixed(1)} %`;
  $('relSub').textContent = rel.expected
    ? `${rel.received} / ${rel.expected} packets · ${rel.lost} lost`
    : 'Packets received / expected';

  renderDevice();
}

function renderDevice() {
  const g = state.gateway;
  const rec = latestRecord();
  const intervalMs = (state.source && state.source.intervalMs) || SETTINGS.expectedIntervalMs;
  const lastData = rec ? recordTime(rec) : null;
  const ageMs = lastData ? nowRef() - lastData : null;
  const stale = ageMs != null && ageMs > Math.max(3 * intervalMs, 30000);
  $('devValue').textContent = rec ? (stale ? 'No recent data' : 'Online') : '—';
  const parts = [];
  if (lastData) parts.push(`last record ${timeAgo(lastData, nowRef())}`);
  if (g && Number.isFinite(g.rssi)) parts.push(`Wi-Fi ${g.rssi} dBm`);
  if (g && Number.isFinite(g.queue)) parts.push(`queue ${g.queue}`);
  if (g && Number.isFinite(g.dropped) && g.dropped > 0) parts.push(`${g.dropped} dropped`);
  $('devSub').textContent = parts.length ? parts.join(' · ') : 'Gateway status';
  if (state.connState === 'live' || state.connState === 'stale') {
    if (stale) setConn('stale', `No data for ${timeAgo(lastData, nowRef()).replace(' ago', '')}`);
    else if (state.connState === 'stale') setConn('live', 'Live – connected to Firebase');
  }
}

// ------------------------------------------------------------------ table ---
function renderTable() {
  const body = $('readingsBody');
  const rows = state.records.slice(-TABLE_ROWS).reverse();
  if (!rows.length) return;
  const frag = document.createDocumentFragment();
  for (const r of rows) {
    const status = classifyBpm(r.bpm, state.low, state.high);
    const lat = r.e2eLatencyMs != null ? fmtMs(r.e2eLatencyMs) : r.uploadLatencyMs != null ? `${fmtMs(r.uploadLatencyMs)}*` : '—';
    frag.append(el('tr', {}, [
      el('td', { text: fmtTime(recordTime(r)) }),
      el('td', { text: r.seq ?? '—' }),
      el('td', { text: r.bpm > 0 ? String(r.bpm) : '—' }),
      el('td', { class: `s-${status}`, text: STATUS_LABEL[status] }),
      el('td', { class: 'mono', text: hasPosition(r) ? formatCoord(r.lat) : '—' }),
      el('td', { class: 'mono', text: hasPosition(r) ? formatCoord(r.lng) : '—' }),
      el('td', { text: r.fix ? 'Yes' : 'No' }),
      el('td', { text: lat, title: r.e2eLatencyMs != null ? 'End-to-end latency' : 'Gateway → cloud latency (historical record)' }),
    ]));
  }
  body.replaceChildren(frag);
}

// ----------------------------------------------------------------- alerts ---
function addAlert(level, title, detail, rec, { live }) {
  const alert = {
    id: `${rec.key}-${title}`,
    level,
    title,
    detail,
    time: recordTime(rec),
    lat: hasPosition(rec) ? rec.lat : null,
    lng: hasPosition(rec) ? rec.lng : null,
    acknowledged: !live,
    live,
  };
  if (state.alerts.some((a) => a.id === alert.id)) return;
  state.alerts.unshift(alert);
  if (state.alerts.length > 200) state.alerts.length = 200;
  if (live && (level === 'danger' || level === 'warn')) {
    state.activeAlert = alert;
    if (level === 'danger' && state.sound) playAlarm();
  }
}

function evaluateAlerts(rec, { live }) {
  const status = classifyBpm(rec.bpm, state.low, state.high);
  const prev = state.prev;
  const where = hasPosition(rec) ? ` at ${formatCoord(rec.lat)}, ${formatCoord(rec.lng)}` : '';
  if (isAbnormal(status) && status !== prev.status) {
    const t = status === 'tachycardia' ? 'Tachycardia' : 'Bradycardia';
    const bound = status === 'tachycardia' ? `> ${state.high}` : `< ${state.low}`;
    addAlert('danger', `${t} – ${rec.bpm} BPM`, `Heart rate ${bound} BPM${where}`, rec, { live });
  } else if (status === 'no_signal' && prev.status !== null && prev.status !== 'no_signal') {
    addAlert('warn', 'No heart-rate signal', `Pulse sensor may be off the finger${where}`, rec, { live });
  } else if (status === 'normal' && (isAbnormal(prev.status) || prev.status === 'no_signal')) {
    addAlert('info', `Heart rate normal – ${rec.bpm} BPM`, 'Back within the configured range', rec, { live });
    if (live && state.activeAlert && state.activeAlert.level === 'warn') state.activeAlert = null;
  }
  if (rec.fix === 0 && prev.fix === 1) {
    addAlert('info', 'GPS fix lost', 'Showing the last known position', rec, { live });
  } else if (rec.fix === 1 && prev.fix === 0) {
    addAlert('info', 'GPS fix restored', `Position${where}`, rec, { live });
  }
  state.prev = { status, fix: rec.fix };
}

function renderAlerts() {
  const list = $('alertList');
  $('alertCount').textContent = String(state.alerts.filter((a) => a.level !== 'info').length);
  if (!state.alerts.length) {
    list.replaceChildren(el('li', { class: 'empty', text: 'No alerts' }));
  } else {
    list.replaceChildren(...state.alerts.slice(0, 60).map((a) => {
      const li = el('li', { dataset: { level: a.level } }, [
        el('div', { class: 'a-head' }, [el('span', { text: a.title }), el('span', { class: 'a-time', text: fmtTime(a.time, true) })]),
        el('div', { text: a.detail }),
      ]);
      if (a.lat != null && a.level !== 'info') {
        li.append(el('a', { href: mapsUrl(a.lat, a.lng), target: '_blank', rel: 'noopener', text: 'Open location' }));
        li.append(document.createTextNode(' '));
      }
      if (a.level !== 'info') li.append(el('span', { class: 'ack', text: a.acknowledged ? '· acknowledged' : '· not acknowledged' }));
      return li;
    }));
  }
  const banner = $('alertBanner');
  const a = state.activeAlert;
  if (a && !a.acknowledged) {
    banner.hidden = false;
    banner.dataset.level = a.level;
    $('alertTitle').textContent = a.title;
    $('alertDetail').textContent = `${a.detail} · ${fmtTime(a.time)}`;
    const link = $('alertMapLink');
    if (a.lat != null) {
      link.hidden = false;
      link.href = mapsUrl(a.lat, a.lng);
    } else {
      link.hidden = true;
    }
  } else {
    banner.hidden = true;
  }
}

let audioCtx = null;
function playAlarm() {
  try {
    audioCtx = audioCtx || new (window.AudioContext || window.webkitAudioContext)();
    const t = audioCtx.currentTime;
    for (let i = 0; i < 3; i++) {
      const o = audioCtx.createOscillator();
      const g = audioCtx.createGain();
      o.frequency.value = 880;
      g.gain.setValueAtTime(0.0001, t + i * 0.3);
      g.gain.exponentialRampToValueAtTime(0.25, t + i * 0.3 + 0.02);
      g.gain.exponentialRampToValueAtTime(0.0001, t + i * 0.3 + 0.2);
      o.connect(g).connect(audioCtx.destination);
      o.start(t + i * 0.3);
      o.stop(t + i * 0.3 + 0.22);
    }
  } catch {
    /* audio not available */
  }
}

// ---------------------------------------------------------- data handling ---
let renderQueued = false;
function scheduleRender() {
  if (renderQueued) return;
  renderQueued = true;
  requestAnimationFrame(() => {
    renderQueued = false;
    renderAll();
  });
}

function renderAll() {
  renderTiles();
  renderChart();
  renderMap();
  renderTable();
  renderAlerts();
}

function insertSorted(rec) {
  const t = recordTime(rec);
  let i = state.records.length;
  while (i > 0 && recordTime(state.records[i - 1]) > t) i--;
  state.records.splice(i, 0, rec);
  return i === state.records.length - 1;
}

function onReading(key, raw, receivedAt) {
  const rec = normaliseRecord(key, raw, receivedAt);
  if (!rec) return;
  const existing = state.byKey.get(rec.key);
  if (existing) {
    // Same record delivered again: keep the first (true) arrival time.
    if (existing.receivedAt != null) {
      rec.receivedAt = existing.receivedAt;
      rec.e2eLatencyMs = existing.e2eLatencyMs;
    }
    const idx = state.records.indexOf(existing);
    if (idx >= 0) state.records[idx] = rec;
    state.byKey.set(rec.key, rec);
    scheduleRender();
    return;
  }
  state.byKey.set(rec.key, rec);
  const isNewest = insertSorted(rec);
  while (state.records.length > SETTINGS.historyLimit) {
    const old = state.records.shift();
    state.byKey.delete(old.key);
  }
  const live = receivedAt != null;
  if (isNewest) evaluateAlerts(rec, { live });
  if (live) {
    state.lastLiveAt = Date.now();
    const tile = $('hrTile');
    tile.classList.remove('beat');
    void tile.offsetWidth; // restart the CSS animation
    tile.classList.add('beat');
  }
  scheduleRender();
}

const handlers = {
  onReading,
  onGateway: (g) => {
    state.gateway = g && typeof g === 'object' ? g : null;
    renderDevice();
  },
  onStatus: ({ state: st, text }) => setConn(st, text),
  onProfile: (p) => {
    if (p && typeof p === 'object') {
      $('patientName').textContent = typeof p.name === 'string' ? p.name : patientId;
      const meta = [];
      if (Number.isFinite(p.age)) meta.push(`${p.age} y`);
      if (typeof p.condition === 'string') meta.push(p.condition);
      meta.push(`ID ${patientId}`);
      $('patientMeta').textContent = meta.join(' · ');
    } else {
      $('patientName').textContent = patientId;
      $('patientMeta').textContent = 'Patient ID';
    }
  },
};

// ------------------------------------------------------------- UI wiring ---
function wireUi() {
  $('lowInput').value = state.low;
  $('highInput').value = state.high;
  $('soundInput').checked = state.sound;

  $('settingsForm').addEventListener('submit', (e) => {
    e.preventDefault();
    const low = Number($('lowInput').value);
    const high = Number($('highInput').value);
    const msg = $('settingsMsg');
    if (!validThresholds(low, high)) {
      msg.textContent = 'Low must be ≥ 20, high ≤ 250, and low < high.';
      msg.classList.add('error');
      return;
    }
    state.low = low;
    state.high = high;
    state.sound = $('soundInput').checked;
    saveSettings();
    msg.classList.remove('error');
    msg.textContent = 'Saved.';
    setTimeout(() => { msg.textContent = ''; }, 2500);
    renderAll();
  });

  $('soundInput').addEventListener('change', () => {
    state.sound = $('soundInput').checked;
    saveSettings();
    if (state.sound) {
      try {
        audioCtx = audioCtx || new (window.AudioContext || window.webkitAudioContext)();
        audioCtx.resume();
      } catch {
        /* ignore */
      }
    }
  });

  $('alertAckBtn').addEventListener('click', () => {
    if (state.activeAlert) state.activeAlert.acknowledged = true;
    state.activeAlert = null;
    renderAlerts();
  });

  $('centerBtn').addEventListener('click', () => {
    const rec = lastPositioned();
    if (map && rec) map.setView([rec.lat, rec.lng], mapCentered ? Math.max(map.getZoom(), 16) : 17);
  });

  $('exportBtn').addEventListener('click', () => {
    const csv = toCsv(state.records, state.low, state.high);
    const blob = new Blob([csv], { type: 'text/csv' });
    const a = el('a', {
      href: URL.createObjectURL(blob),
      download: `cardiac_readings_${patientId}_${new Date().toISOString().slice(0, 19).replace(/[:T]/g, '-')}.csv`,
    });
    document.body.append(a);
    a.click();
    setTimeout(() => {
      URL.revokeObjectURL(a.href);
      a.remove();
    }, 1000);
  });

  // Refresh the "x s ago" texts and stale detection once per second.
  setInterval(() => {
    renderTiles();
    renderAlerts();
  }, 1000);
}

function wireDemoControls(source) {
  $('demoControls').hidden = false;
  for (const btn of document.querySelectorAll('[data-event]')) {
    btn.addEventListener('click', () => {
      source.triggerEvent(btn.dataset.event);
      source.tick(); // deliver the next reading immediately
    });
  }
  $('fastInput').addEventListener('change', (e) => source.setFast(e.target.checked));
}

// ------------------------------------------------------------------ start ---
async function startLive() {
  const source = new FirebaseSource({
    config: FIREBASE_CONFIG,
    patientId,
    historyLimit: SETTINGS.historyLimit,
    requireLogin: SETTINGS.requireLogin,
  });
  state.source = source;
  $('modeNote').textContent = `Live mode · patient ${patientId}`;
  setConn('offline', 'Loading Firebase…');
  try {
    await source.loadSdk();
  } catch (err) {
    setConn('error', 'Could not load the Firebase SDK');
    console.error(err);
    return;
  }

  const begin = async () => {
    try {
      await source.start(handlers);
    } catch (err) {
      const denied = String(err && (err.code || err.message)).toLowerCase().includes('permission');
      setConn('error', denied ? 'Access denied – check the database rules / account' : 'Could not read from Firebase');
      console.error(err);
    }
  };

  if (!SETTINGS.requireLogin) {
    await begin();
    return;
  }
  const user = await source.currentUser();
  if (user) {
    $('signOutBtn').hidden = false;
    await begin();
    return;
  }
  setConn('offline', 'Sign-in required');
  $('loginModal').hidden = false;
  $('loginEmail').focus();
  $('loginForm').addEventListener('submit', async (e) => {
    e.preventDefault();
    $('loginError').textContent = '';
    $('loginBtn').disabled = true;
    try {
      await source.signIn($('loginEmail').value.trim(), $('loginPassword').value);
      $('loginModal').hidden = true;
      $('signOutBtn').hidden = false;
      await begin();
    } catch (err) {
      $('loginError').textContent = 'Sign-in failed. Check the email and password.';
      console.warn(err);
    } finally {
      $('loginBtn').disabled = false;
    }
  });
}

function startDemo() {
  const source = new DemoSource({ intervalMs: SETTINGS.expectedIntervalMs, patientId });
  state.source = source;
  $('modeNote').textContent = firebaseConfigured
    ? 'Demo mode (forced with ?demo=1) – simulated data'
    : 'Demo mode – no Firebase project configured in js/config.js, showing simulated data';
  wireDemoControls(source);
  source.start(handlers);
}

function main() {
  loadSettings();
  handlers.onProfile(null);
  initChart();
  initMap();
  wireUi();
  $('signOutBtn').addEventListener('click', async () => {
    if (state.source && state.source.signOut) await state.source.signOut();
    location.reload();
  });
  if (demoMode) startDemo();
  else startLive();
}

main();
