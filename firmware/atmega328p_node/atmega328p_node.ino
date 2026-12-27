// =============================================================================
//  atmega328p_node.ino  -  Edge-processing node (Perception + Edge layers)
//  IoT-Based Real-Time Health and Location Monitoring System for Cardiac Patients
//  CS335 Internet of Things - NUST SEECS
// -----------------------------------------------------------------------------
//  Board : Arduino Uno / Nano / Pro Mini 5 V (ATmega328P @ 16 MHz)
//
//  Responsibilities (deterministic, no networking on this chip):
//    1. Sample the analog pulse sensor on A0 at exactly 500 Hz (Timer1 ISR).
//    2. Smooth the samples (8-tap moving average), detect heartbeats with a
//       fixed threshold + hysteresis + minimum inter-beat interval and compute
//       BPM = 60000 / IBI[ms]                            (beat_detector.h)
//    3. Parse $GPRMC from the NEO-6M GPS: lat, lng, fix, UTC (gprmc_parser.h)
//    4. Every 10 s assemble the compact packet and send it to the ESP32
//       $CARD,seq,bpm,lat,lng,fix,utc*CS                 (packet_codec.h)
//
//  Wiring (see docs/wiring.md):
//    Pulse sensor  S  -> A0      + -> 5V     - -> GND
//    NEO-6M GPS    TX -> D0 (RX) RX -> n.c.  VCC -> 5V   GND -> GND
//    ESP32         GPIO16 (RX2) <- D1 (TX) through a 1k/2k voltage divider
//                  GND <-> GND (common ground is mandatory)
//    Beat LED      D13 (on-board LED) blinks on every detected beat
//
//  The single hardware UART is used full-duplex but in two directions:
//  RX listens to the GPS, TX talks to the ESP32. Both run at 9600 baud
//  (NEO-6M factory default). No SoftwareSerial is used, because it disables
//  interrupts while bits are shifted and would add jitter to the 2 ms
//  sampling period - the very jitter the dual-processor design avoids.
//
//  NOTE: disconnect the GPS TX wire from D0 while uploading a sketch.
// =============================================================================

#include <Arduino.h>
#include <util/atomic.h>

#include "beat_detector.h"
#include "gprmc_parser.h"
#include "packet_codec.h"

// ----------------------------- configuration --------------------------------
static const uint8_t PULSE_PIN = A0;
static const uint8_t BEAT_LED_PIN = 13;
static const uint32_t UART_BAUD = 9600;            // GPS + ESP32 link
static const uint32_t SEND_INTERVAL_MS = 10000;    // one record every 10 s
static const uint32_t GPS_STALE_MS = 5000;         // no RMC for 5 s -> no fix
static const uint16_t SAMPLE_PERIOD_MS = 2;        // 500 Hz
static const int THRESHOLD_RISE = 550;             // ADC counts (0..1023)
static const int THRESHOLD_FALL = 530;             // re-arm level (hysteresis)
static const uint32_t MIN_IBI_MS = 300;            // > 200 BPM rejected
static const uint32_t MAX_IBI_MS = 2000;           // < 30 BPM rejected

// ------------------------------- state --------------------------------------
static BeatDetector detector(THRESHOLD_RISE, THRESHOLD_FALL, MIN_IBI_MS,
                             MAX_IBI_MS);
static GprmcParser gps;

// Shared between the ISR and loop(): access only inside ATOMIC_BLOCK.
static volatile uint32_t sampleClockMs = 0;  // advances 2 ms per sample
static volatile uint16_t isrBpm = 0;
static volatile uint8_t ledOffAt = 0;        // LED pulse countdown (samples)

static uint32_t seq = 0;
static uint32_t lastSendMs = 0;
static uint32_t lastRmcMs = 0;

// -----------------------------------------------------------------------------
// Timer1 in CTC mode: 16 MHz / 64 = 250 kHz; OCR1A = 499 -> 500 Hz interrupt.
// -----------------------------------------------------------------------------
static void setupSamplingTimer() {
  noInterrupts();
  TCCR1A = 0;
  TCCR1B = 0;
  TCNT1 = 0;
  OCR1A = 499;
  TCCR1B |= (1 << WGM12);               // CTC mode
  TCCR1B |= (1 << CS11) | (1 << CS10);  // prescaler 64
  TIMSK1 |= (1 << OCIE1A);              // enable compare-match interrupt
  interrupts();
}

// 500 Hz sampling ISR. analogRead() takes ~112 us, well inside the 2 ms slot.
ISR(TIMER1_COMPA_vect) {
  sampleClockMs += SAMPLE_PERIOD_MS;
  int sample = analogRead(PULSE_PIN);
  if (detector.update(sample, sampleClockMs)) {
    digitalWrite(BEAT_LED_PIN, HIGH);
    ledOffAt = 25;  // keep LED on for 50 ms
  } else if (ledOffAt && --ledOffAt == 0) {
    digitalWrite(BEAT_LED_PIN, LOW);
  }
  isrBpm = detector.bpm();  // 0 when the signal is lost
}

// Read the GPS UART without blocking.
static void pollGps() {
  while (Serial.available() > 0) {
    if (gps.feed((char)Serial.read())) lastRmcMs = millis();
  }
  // GPS unplugged or silent: keep last position but report "no fix".
  if (gps.fix().fixValid && (uint32_t)(millis() - lastRmcMs) > GPS_STALE_MS) {
    gps.invalidate();
  }
}

static void sendPacket() {
  CardiacPacket p;
  uint16_t bpm;
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { bpm = isrBpm; }

  const GpsFix& f = gps.fix();
  p.seq = seq++;
  p.bpm = bpm;
  p.latE6 = f.latE6;
  p.lngE6 = f.lngE6;
  p.fix = f.fixValid ? 1 : 0;
  if (f.timeValid && f.dateValid) {
    formatUtc(p.utc, f.year, f.month, f.day, f.hour, f.minute, f.second);
  } else {
    p.utc[0] = '\0';  // encoded as "-"
  }

  char line[PACKET_MAX_LEN];
  size_t n = buildPacket(line, sizeof(line), p);
  if (n > 0) Serial.write((const uint8_t*)line, n);
}

void setup() {
  pinMode(BEAT_LED_PIN, OUTPUT);
  digitalWrite(BEAT_LED_PIN, LOW);
  Serial.begin(UART_BAUD);
  setupSamplingTimer();
  lastSendMs = millis();
}

void loop() {
  pollGps();
  uint32_t now = millis();
  if ((uint32_t)(now - lastSendMs) >= SEND_INTERVAL_MS) {
    lastSendMs += SEND_INTERVAL_MS;  // fixed cadence, no drift
    sendPacket();
  }
}
