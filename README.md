# IoT-Based Real-Time Health and Location Monitoring System for Cardiac Patients

**CS335 Internet of Things – NUST SEECS (BESE-14A)**  
Abdul Hadi Asad · Muhammad Sohaib Sarwar · Mustafa Hamad · Talha Shafat — Instructor: Dr. Fatima Abdullah

A low-cost wearable node measures **heart rate** (analog pulse sensor) and **position** (NEO-6M GPS),
fuses both into one timestamped record **at the edge**, and streams it to **Firebase** every 10 s.
Caregivers watch a live web dashboard where every abnormal reading arrives already paired with the
patient's location.

**Live dashboard (demo mode):** https://talhashafat.github.io/IoT-Project/

![Dashboard](docs/images/dashboard_overview.png)

---

## Architecture

| Layer | Component | Function | Code |
|---|---|---|---|
| Perception | Pulse sensor (A0), NEO-6M GPS (UART) | Analog PPG waveform; NMEA sentences | — |
| Edge processing | ATmega328P (Arduino Uno/Nano) | 500 Hz sampling, filtering, beat detection, BPM, `$GPRMC` parsing, packet assembly | [`firmware/atmega328p_node`](firmware/atmega328p_node) |
| Connectivity | ESP32 (Wi-Fi) | UART receive, validation, NTP timestamp, store-and-forward queue, JSON, HTTPS upload | [`firmware/esp32_gateway`](firmware/esp32_gateway) |
| Cloud / application | Firebase Realtime Database + web dashboard | Storage, security rules, live caregiver dashboard with map, alerts and metrics | [`firebase`](firebase), [`dashboard`](dashboard) |

```
 Pulse sensor ──A0──┐                        ┌──────────── HTTPS (TLS, auth) ─────────────┐
                    ▼                        │                                            ▼
               ATmega328P ──UART 9600──▶  ESP32  ──Wi-Fi──▶  Firebase RTDB  ──live──▶  Dashboard
                    ▲   "$CARD,seq,bpm,lat,lng,fix,utc*CS"      /patients/<id>/…          (browser)
 NEO-6M GPS ──UART──┘
```

**Why two processors?** The ATmega328P does the timing-critical work (a Timer1 interrupt samples the
sensor every 2 ms exactly) and never touches the network; the ESP32 absorbs the non-deterministic
delays of Wi-Fi, TLS and retries. BPM is computed on-device, so only a ~60-byte record is sent instead
of a raw waveform.

## Repository layout

```
firmware/
  atmega328p_node/   atmega328p_node.ino, beat_detector.h, gprmc_parser.h, packet_codec.h
  esp32_gateway/     esp32_gateway.ino, config.h, packet_codec.h (identical copy), root_ca.h
dashboard/           index.html, css/, js/ (app, metrics, demo-source, firebase-source, config)
firebase/            database.rules.json
tools/               device_simulator.py, evaluate.py, cardiac_common.py
tests/               host/test_firmware.cpp, test_tools.py, dashboard.test.mjs
docs/                wiring.md, firebase_setup.md, images/
```

## Quick start

### 1. Try the dashboard (no hardware, no Firebase)
Open the [live demo](https://talhashafat.github.io/IoT-Project/) or serve locally:
```bash
python -m http.server 8000      # then open http://localhost:8000/dashboard/
```
With no Firebase project configured the dashboard runs a simulated patient. The demo controls let you
trigger tachycardia, bradycardia, sensor-off and GPS-loss events.

### 2. Firebase
Follow [`docs/firebase_setup.md`](docs/firebase_setup.md): create a Realtime Database, deploy
`firebase/database.rules.json`, create a **device** account and **caregiver** accounts
(Email/Password), and paste the web config into [`dashboard/js/config.js`](dashboard/js/config.js).

### 3. Hardware and firmware
Wire the parts as in [`docs/wiring.md`](docs/wiring.md).

| Sketch | Board (Arduino IDE / arduino-cli FQBN) | Notes |
|---|---|---|
| `firmware/atmega328p_node` | Arduino Uno or Nano (`arduino:avr:uno`) | Disconnect the GPS TX wire from D0 while uploading |
| `firmware/esp32_gateway` | ESP32 Dev Module (`esp32:esp32:esp32`) | Edit `config.h` first (Wi-Fi, database URL, device account) |

No external libraries are needed. The ESP32 prints its progress on the USB serial monitor (115200 baud).

### 4. Test without the ESP32 or without any hardware
```bash
# simulate a patient and upload exactly like the gateway does
python tools/device_simulator.py --db-url https://<project>-default-rtdb.firebaseio.com \
    --api-key <web-api-key> --email device@example.com --password <pw> --event tachycardia@6

# bridge a real ATmega328P connected over USB (pip install pyserial)
python tools/device_simulator.py --serial COM5 --db-url ... --auth <database-secret>
```

## Packet format (ATmega328P → ESP32)

```
$CARD,<seq>,<bpm>,<lat>,<lng>,<fix>,<utc>*HH\r\n
$CARD,42,78,33.642100,72.990300,1,2026-12-27T10:15:30Z*23
```
`seq` counts packets (used to measure loss), `bpm` = 0 means no valid reading, coordinates have 6
decimals (stored internally as integer micro-degrees), `fix` is 1/0, `utc` is the GPS time or `-`,
`HH` is an NMEA-style XOR checksum.

## Firebase data model

```
patients/<patientId>/
  readings/<deviceTs>-<seq>: { seq, bpm, lat, lng, fix, gps_utc, status, abnormal, device_ts, server_ts }
  latest:   { …same as the newest reading… }
  gateway:  { rssi, queue, dropped, rejected, uptime_s, last_seen }
  profile:  { name, age, condition }            (optional, entered by the caregiver)
```
Each upload is one atomic multi-path `PATCH`. `device_ts` is the NTP time at which the gateway received
the packet; `server_ts` is set by Firebase (`{".sv":"timestamp"}`).

## Evaluation

| Parameter (proposal) | How it is measured | Tool |
|---|---|---|
| End-to-end latency (< 3 s) | dashboard arrival time (Firebase server clock) − gateway receive time | dashboard tile, `evaluate.py` |
| Heart-rate accuracy (±5 BPM) | MAE vs a reference pulse oximeter, readings matched within 5 s | `evaluate.py --reference oximeter.csv` |
| Positioning error (< 10 m) | haversine distance from a surveyed point, fixes only | `evaluate.py --truth lat,lng` |
| Delivery reliability | received / expected sequence numbers over a 1-hour run | dashboard tile, `evaluate.py` |

Procedure: run the system, click **Export CSV** on the dashboard, then
`python tools/evaluate.py --csv export.csv --truth 33.642100,72.990300 --reference oximeter.csv`.

## Tests

```bash
g++ -std=c++11 -Wall -Wextra -O2 tests/host/test_firmware.cpp -o test_firmware && ./test_firmware
python -m unittest discover -s tests -v
node --test tests/*.test.mjs
```
* **Firmware logic** (same headers as the sketches): packet codec, GPRMC parser, beat detector incl.
  45 synthetic-PPG trials (40–180 BPM, three noise levels) → mean absolute error 0.36 BPM, worst 3.5 BPM.
* **Tools**: codec parity with the firmware, metrics, evaluation, simulator against a mock Firebase server.
* **Dashboard**: metrics, CSV export, demo data source.
* **CI** ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) runs all of the above and compiles
  both sketches with `arduino-cli` for the Uno and the ESP32.

## Security notes
* Security rules allow reads/writes only for signed-in accounts and validate every field.
* The gateway verifies the server certificate (Google Trust Services roots in `root_ca.h`).
* Never commit real Wi-Fi passwords or device credentials: keep `config.h` changes local.
* The Firebase *web* config in `dashboard/js/config.js` is not a secret; access is controlled by the rules.

*This is a university prototype, not a certified medical device.*
