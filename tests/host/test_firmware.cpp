// test_firmware.cpp
// -----------------------------------------------------------------------------
// Host-side unit tests for the portable firmware logic. The SAME headers that
// are compiled into the ATmega328P and ESP32 sketches are compiled here with a
// desktop C++ compiler, so the beat detector, GPS parser and packet codec are
// verified without hardware.
//
// Build & run from the repository root:
//   g++ -std=c++11 -Wall -Wextra -O2 tests/host/test_firmware.cpp -o test_firmware
//   ./test_firmware
//
// Also writes tests/host/bpm_accuracy.csv (used for the report's accuracy chart).
// -----------------------------------------------------------------------------
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../firmware/atmega328p_node/beat_detector.h"
#include "../../firmware/atmega328p_node/gprmc_parser.h"
#include "../../firmware/atmega328p_node/packet_codec.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++g_checks;                                                            \
    if (!(cond)) {                                                         \
      ++g_failures;                                                        \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
    }                                                                      \
  } while (0)

#define CHECK_EQ_INT(a, b)                                                 \
  do {                                                                     \
    ++g_checks;                                                            \
    long long va = (long long)(a), vb = (long long)(b);                    \
    if (va != vb) {                                                        \
      ++g_failures;                                                        \
      std::printf("  FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__,     \
                  __LINE__, #a, #b, va, vb);                               \
    }                                                                      \
  } while (0)

// ---------------------------------------------------------------- helpers ---

static std::string nmeaWithChecksum(const std::string& body) {
  unsigned char cs = 0;
  for (size_t i = 0; i < body.size(); ++i) cs ^= (unsigned char)body[i];
  char tail[8];
  std::snprintf(tail, sizeof(tail), "*%02X", cs);
  return "$" + body + tail;
}

static bool readFile(const char* path, std::string& out) {
  FILE* f = std::fopen(path, "rb");
  if (!f) return false;
  char buf[4096];
  size_t n;
  out.clear();
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  std::fclose(f);
  return true;
}

// Deterministic PRNG (same results on every compiler / platform).
struct Rng {
  unsigned long long s;
  explicit Rng(unsigned long long seed) : s(seed) {}
  double uniform() {  // (0,1)
    s = s * 6364136223846793005ULL + 1442695040888963407ULL;
    return ((s >> 11) + 0.5) / 9007199254740992.0;
  }
  double gauss() {
    double u1 = uniform(), u2 = uniform();
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
  }
};

// ------------------------------------------------------- packet codec tests ---

static void testPacketCodec() {
  std::printf("[packet_codec]\n");
  CardiacPacket p;
  p.seq = 42;
  p.bpm = 78;
  p.latE6 = 33642100;
  p.lngE6 = 72990300;
  p.fix = 1;
  formatUtc(p.utc, 2026, 12, 27, 10, 15, 30);
  CHECK(std::strcmp(p.utc, "2026-12-27T10:15:30Z") == 0);

  char buf[PACKET_MAX_LEN];
  size_t n = buildPacket(buf, sizeof(buf), p);
  CHECK(n > 0);
  const char* expected = "$CARD,42,78,33.642100,72.990300,1,2026-12-27T10:15:30Z*";
  CHECK(std::strncmp(buf, expected, std::strlen(expected)) == 0);
  CHECK(buf[n - 2] == '\r' && buf[n - 1] == '\n');
  std::printf("  example packet: %s", buf);

  CardiacPacket q;
  CHECK(parsePacket(buf, q));
  CHECK_EQ_INT(q.seq, 42);
  CHECK_EQ_INT(q.bpm, 78);
  CHECK_EQ_INT(q.latE6, 33642100);
  CHECK_EQ_INT(q.lngE6, 72990300);
  CHECK_EQ_INT(q.fix, 1);
  CHECK(std::strcmp(q.utc, "2026-12-27T10:15:30Z") == 0);

  // Negative coordinates, maximum seq, unknown time, no reading.
  p.seq = 4294967295UL;
  p.bpm = 0;
  p.latE6 = -33868800;   // Sydney
  p.lngE6 = -151209300;  // (mirrored, west)
  p.fix = 0;
  p.utc[0] = '\0';
  n = buildPacket(buf, sizeof(buf), p);
  CHECK(n > 0);
  CHECK(std::strstr(buf, ",-33.868800,-151.209300,0,-*") != nullptr);
  CHECK(parsePacket(buf, q));
  CHECK_EQ_INT(q.seq, 4294967295UL);
  CHECK_EQ_INT(q.latE6, -33868800);
  CHECK_EQ_INT(q.lngE6, -151209300);
  CHECK_EQ_INT(q.fix, 0);
  CHECK(q.utc[0] == '\0');

  // Small magnitudes keep their leading zeros: 0.000001 and -0.050000.
  p.latE6 = 1;
  p.lngE6 = -50000;
  n = buildPacket(buf, sizeof(buf), p);
  CHECK(std::strstr(buf, ",0.000001,-0.050000,") != nullptr);
  CHECK(parsePacket(buf, q) && q.latE6 == 1 && q.lngE6 == -50000);

  // Overflow of a too-small buffer is reported, not truncated silently.
  char tiny[20];
  CHECK(buildPacket(tiny, sizeof(tiny), p) == 0);

  // Rejections.
  std::string good = buf;
  std::string bad = good;
  bad[7] = (bad[7] == '1') ? '2' : '1';  // corrupt a digit -> checksum mismatch
  CHECK(!parsePacket(bad.c_str(), q));
  CHECK(!parsePacket("", q));
  CHECK(!parsePacket("CARD,1,2,3", q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,70,1.000000,2.000000,1").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,70,1.000000,2.000000,1,-,9").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARX,1,70,1.000000,2.000000,1,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,301,1.000000,2.000000,1,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,70,1.0000,2.000000,1,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,70,91.000000,2.000000,1,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,70,1.000000,181.000000,1,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,70,1.000000,2.000000,2,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,-1,70,1.000000,2.000000,1,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,7a,1.000000,2.000000,1,-").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,1,70,1.000000,2.000000,1,2026-12-27 10:15:30Z").c_str(), q));
  CHECK(!parsePacket(nmeaWithChecksum("CARD,99999999999,70,1.000000,2.000000,1,-").c_str(), q));
  CHECK(parsePacket(nmeaWithChecksum("CARD,7,70,1.000000,2.000000,1,-").c_str(), q));
  // Lower-case checksum digits are accepted.
  std::string lc = nmeaWithChecksum("CARD,7,70,1.000000,2.000000,1,-");
  for (size_t i = lc.size() - 2; i < lc.size(); ++i)
    if (lc[i] >= 'A' && lc[i] <= 'F') lc[i] = (char)(lc[i] - 'A' + 'a');
  CHECK(parsePacket(lc.c_str(), q));
}

// ------------------------------------------------------------ GPRMC tests ---

static void testGprmc() {
  std::printf("[gprmc_parser]\n");
  GprmcParser gps;
  // Classic NMEA reference sentence (checksum 6A).
  CHECK(gps.parseSentence(
      "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A\r\n"));
  CHECK(gps.fix().fixValid);
  CHECK_EQ_INT(gps.fix().latE6, 48117300);   // 48 + 7.038/60
  CHECK_EQ_INT(gps.fix().lngE6, 11516667);   // 11 + 31/60
  CHECK_EQ_INT(gps.fix().hour, 12);
  CHECK_EQ_INT(gps.fix().minute, 35);
  CHECK_EQ_INT(gps.fix().second, 19);
  CHECK_EQ_INT(gps.fix().day, 23);
  CHECK_EQ_INT(gps.fix().month, 3);
  // Two-digit years are mapped to 20yy (valid for GPS receivers until 2099).
  CHECK_EQ_INT(gps.fix().year, 2094);

  // NEO-6M style output with 5-decimal minutes, NUST H-12 Islamabad.
  // 33 deg 38.5260 min N = 33.642100, 72 deg 59.4180 min E = 72.990300
  GprmcParser g2;
  std::string s = nmeaWithChecksum(
      "GPRMC,101530.00,A,3338.52600,N,07259.41800,E,0.021,,271226,,,A");
  CHECK(g2.parseSentence(s.c_str()));
  CHECK(g2.fix().fixValid);
  CHECK_EQ_INT(g2.fix().latE6, 33642100);
  CHECK_EQ_INT(g2.fix().lngE6, 72990300);
  CHECK_EQ_INT(g2.fix().year, 2026);
  CHECK_EQ_INT(g2.fix().month, 12);
  CHECK_EQ_INT(g2.fix().day, 27);

  // Status V (no fix): time updates, last known position is retained.
  s = nmeaWithChecksum("GPRMC,101540.00,V,,,,,,,271226,,,N");
  CHECK(g2.parseSentence(s.c_str()));
  CHECK(!g2.fix().fixValid);
  CHECK_EQ_INT(g2.fix().latE6, 33642100);
  CHECK_EQ_INT(g2.fix().second, 40);

  // Southern / western hemisphere and the GN talker id (multi-GNSS).
  GprmcParser g3;
  s = nmeaWithChecksum("GNRMC,000000.00,A,3352.12800,S,15112.55800,W,0.0,,010127,,,A");
  CHECK(g3.parseSentence(s.c_str()));
  CHECK_EQ_INT(g3.fix().latE6, -33868800);
  CHECK_EQ_INT(g3.fix().lngE6, -151209300);
  CHECK_EQ_INT(g3.fix().year, 2027);

  // Bad checksum is rejected and counted; other sentence types are ignored.
  GprmcParser g4;
  CHECK(!g4.parseSentence(
      "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6B"));
  CHECK_EQ_INT(g4.checksumErrors(), 1);
  CHECK(!g4.parseSentence(nmeaWithChecksum(
      "GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,").c_str()));
  CHECK(!g4.fix().fixValid);
  // Malformed coordinate with status A -> not a valid fix.
  CHECK(g4.parseSentence(nmeaWithChecksum("GPRMC,123519,A,48x7.038,N,01131.000,E,,,230394,,").c_str()));
  CHECK(!g4.fix().fixValid);
  // Minutes >= 60 are invalid.
  CHECK(g4.parseSentence(nmeaWithChecksum("GPRMC,123519,A,4875.000,N,01131.000,E,,,230394,,").c_str()));
  CHECK(!g4.fix().fixValid);

  // Streaming: a realistic burst of mixed sentences, byte by byte, with noise
  // before the first '$'.
  GprmcParser g5;
  std::string stream = "garbage\r\n" +
      nmeaWithChecksum("GPGSV,3,1,11,03,03,111,00,04,15,270,00,06,01,010,00,13,06,292,00") + "\r\n" +
      nmeaWithChecksum("GPRMC,101530.00,A,3338.52600,N,07259.41800,E,0.021,,271226,,,A") + "\r\n" +
      nmeaWithChecksum("GPVTG,,T,,M,0.021,N,0.039,K,A") + "\r\n";
  int completed = 0;
  for (size_t i = 0; i < stream.size(); ++i)
    if (g5.feed(stream[i])) ++completed;
  CHECK_EQ_INT(completed, 1);
  CHECK(g5.fix().fixValid);
  CHECK_EQ_INT(g5.fix().latE6, 33642100);

  // Invalidate() (used when the GPS goes silent) keeps the last position.
  g5.invalidate();
  CHECK(!g5.fix().fixValid);
  CHECK_EQ_INT(g5.fix().lngE6, 72990300);
}

// ------------------------------------------------------ beat detector tests ---

// Synthetic photoplethysmogram resembling the analog pulse sensor output:
// a systolic peak + a dicrotic wave per beat, AC-coupled around mid-scale
// (512), with respiratory baseline wander, heart-rate variability and
// Gaussian noise, quantised to the 10-bit ADC range.
struct PpgSim {
  double hr;          // nominal heart rate (BPM)
  double amplitude;   // ADC counts
  double noise;       // noise standard deviation, ADC counts
  double hrv;         // relative beat-to-beat jitter (e.g. 0.03 = 3 %)
  Rng rng;
  std::vector<double> beatTimes;  // seconds

  PpgSim(double hr_, double amp, double noise_, double hrv_, unsigned long long seed)
      : hr(hr_), amplitude(amp), noise(noise_), hrv(hrv_), rng(seed) {}

  void generateBeats(double duration) {
    double t = 0.25;
    while (t < duration + 2.0) {
      beatTimes.push_back(t);
      double ibi = 60.0 / hr * (1.0 + hrv * rng.gauss());
      t += ibi;
    }
  }

  static double shape(double dt, double ibi) {
    if (dt < 0) return 0;
    double k = ibi < 0.8 ? ibi / 0.8 : 1.0;  // compress the wave at high HR
    double a = (dt - 0.12 * k) / (0.05 * k);
    double b = (dt - 0.36 * k) / (0.07 * k);
    return std::exp(-a * a) + 0.35 * std::exp(-b * b);
  }

  int sample(double t) {
    // Sum the contributions of the two most recent beats.
    double v = 0;
    size_t i = 0;
    while (i + 1 < beatTimes.size() && beatTimes[i + 1] <= t) ++i;
    for (size_t j = (i > 0 ? i - 1 : 0); j <= i && j < beatTimes.size(); ++j) {
      double ibi = (j + 1 < beatTimes.size()) ? beatTimes[j + 1] - beatTimes[j] : 60.0 / hr;
      v += shape(t - beatTimes[j], ibi);
    }
    double ibiNow = 60.0 / hr;
    double k = ibiNow < 0.8 ? ibiNow / 0.8 : 1.0;
    double mean = (0.05 * k + 0.35 * 0.07 * k) * 1.7724538509 / ibiNow;  // DC removal
    double x = 512.0 + amplitude * (v - mean) +
               15.0 * std::sin(6.283185307179586 * 0.25 * t) + noise * rng.gauss();
    int adc = (int)std::lround(x);
    if (adc < 0) adc = 0;
    if (adc > 1023) adc = 1023;
    return adc;
  }

  // Ground truth that matches what the detector reports: 60000 / mean of the
  // last BEAT_AVG_WINDOW true inter-beat intervals completed before time t.
  double trueBpmAt(double t) const {
    size_t i = 0;
    while (i + 1 < beatTimes.size() && beatTimes[i + 1] <= t) ++i;
    if (i < BEAT_AVG_WINDOW) return 0;
    double span = beatTimes[i] - beatTimes[i - BEAT_AVG_WINDOW];
    return 60.0 * BEAT_AVG_WINDOW / span;
  }
};

struct AccuracyResult {
  double mae;
  double maxErr;
  int readings;
  int missing;
  int falseBeats;
};

static AccuracyResult runAccuracy(double hr, double noise, unsigned long long seed) {
  const double duration = 120.0;  // seconds per trial
  PpgSim sim(hr, 220.0, noise, 0.03, seed);
  sim.generateBeats(duration);
  BeatDetector det;  // firmware defaults
  AccuracyResult r = {0, 0, 0, 0, 0};
  double sumErr = 0;
  uint32_t nowMs = 0;
  const int samples = (int)(duration * 500);
  for (int k = 1; k <= samples; ++k) {
    nowMs += 2;  // 500 Hz, as in the Timer1 ISR
    double t = nowMs / 1000.0;
    det.update(sim.sample(t), nowMs);
    // The firmware reports one reading every 10 s; start after a 10 s warm-up.
    if (nowMs % 10000 == 0 && nowMs >= 10000) {
      uint16_t bpm = det.bpm();
      double truth = sim.trueBpmAt(t);
      if (bpm == 0) {
        ++r.missing;
        continue;
      }
      double e = std::fabs(bpm - truth);
      sumErr += e;
      if (e > r.maxErr) r.maxErr = e;
      ++r.readings;
    }
  }
  size_t trueBeats = 0;
  for (size_t i = 0; i < sim.beatTimes.size(); ++i)
    if (sim.beatTimes[i] <= duration) ++trueBeats;
  long extra = (long)det.beatCount() - (long)trueBeats;
  r.falseBeats = extra > 0 ? (int)extra : 0;
  r.mae = r.readings ? sumErr / r.readings : 1e9;
  return r;
}

static void testBeatDetectorBasics() {
  std::printf("[beat_detector basics]\n");
  // Ideal square pulses every 800 ms -> exactly 75 BPM.
  BeatDetector d;
  uint32_t t = 0;
  int beats = 0;
  for (int i = 0; i < 5000; ++i) {
    t += 2;
    int phase = (int)(t % 800);
    int v = (phase < 100) ? 800 : 400;
    if (d.update(v, t)) ++beats;
  }
  CHECK_EQ_INT(d.bpm(), 75);
  CHECK_EQ_INT(d.lastIbi(), 800);
  CHECK(beats >= 10);

  // Double-peaked pulse (second peak 150 ms after the first) must not double
  // count: the 300 ms minimum inter-beat interval rejects it.
  BeatDetector d2;
  t = 0;
  for (int i = 0; i < 5000; ++i) {
    t += 2;
    int phase = (int)(t % 1000);
    int v = (phase < 60 || (phase >= 150 && phase < 200)) ? 800 : 400;
    d2.update(v, t);
  }
  CHECK_EQ_INT(d2.bpm(), 60);

  // Hysteresis: chatter between 540 and 560 around the 550 threshold never
  // drops below the 530 re-arm level, so only one beat is registered per
  // real pulse.
  BeatDetector d3;
  t = 0;
  int registered = 0;
  for (int i = 0; i < 2500; ++i) {
    t += 2;
    int phase = (int)(t % 1000);
    int v;
    if (phase < 300) v = (i % 2) ? 560 : 540;  // chattering plateau
    else v = 400;
    if (d3.update(v, t)) ++registered;
  }
  CHECK_EQ_INT(d3.bpm(), 60);
  if (registered > 4) std::printf("  registered=%d\n", registered);
  CHECK(registered <= 4);

  // Signal lost: a flat line for > 3 s returns 0 BPM ("no reading").
  for (int i = 0; i < 2000; ++i) {
    t += 2;
    d3.update(512, t);
  }
  CHECK_EQ_INT(d3.bpm(), 0);
  CHECK(!d3.hasSignal());

  // Recovery after signal loss.
  for (int i = 0; i < 4000; ++i) {
    t += 2;
    d3.update(((t % 600) < 80) ? 800 : 400, t);
  }
  CHECK_EQ_INT(d3.bpm(), 100);

  // Sudden rate changes are followed (the adaptive refractory and
  // missed-beat rules must give way): 60 -> 110 BPM and 110 -> 55 BPM.
  {
    BeatDetector d5;
    uint32_t tt = 0, phaseStart = 0, period = 1000;
    for (int i = 0; i < 5000; ++i) {  // 10 s at 60 BPM
      tt += 2;
      if (tt - phaseStart >= period) phaseStart += period;
      d5.update((tt - phaseStart) < 80 ? 800 : 400, tt);
    }
    CHECK_EQ_INT(d5.bpm(), 60);
    period = 545;  // ~110 BPM
    phaseStart = tt;
    for (int i = 0; i < 5000; ++i) {  // 10 s
      tt += 2;
      if (tt - phaseStart >= period) phaseStart += period;
      d5.update((tt - phaseStart) < 80 ? 800 : 400, tt);
    }
    CHECK_EQ_INT(d5.bpm(), 110);
    period = 1090;  // ~55 BPM
    phaseStart = tt;
    for (int i = 0; i < 5000; ++i) {  // 10 s
      tt += 2;
      if (tt - phaseStart >= period) phaseStart += period;
      d5.update((tt - phaseStart) < 80 ? 800 : 400, tt);
    }
    CHECK_EQ_INT(d5.bpm(), 55);
  }

  // A single missed beat (one pulse too weak to cross the threshold) does
  // not corrupt the reading.
  {
    BeatDetector d6;
    uint32_t tt = 0;
    for (int i = 0; i < 6000; ++i) {
      tt += 2;
      uint32_t ph = tt % 800, beatNo = tt / 800;
      int v = (ph < 80 && beatNo != 9) ? 800 : 400;  // beat #9 missing
      d6.update(v, tt);
      if (tt > 8000 && tt < 8600) CHECK_EQ_INT(d6.bpm(), 75);
    }
    CHECK_EQ_INT(d6.bpm(), 75);
  }

  // millis() wrap-around (uint32 overflow after ~49.7 days) is harmless.
  BeatDetector d4;
  t = 0xFFFFFFFFUL - 3000;
  for (int i = 0; i < 4000; ++i) {
    t += 2;
    d4.update(((t % 750) < 80) ? 800 : 400, t);
  }
  CHECK_EQ_INT(d4.bpm(), 80);
}

static void testBeatDetectorAccuracy() {
  std::printf("[beat_detector accuracy on synthetic PPG]\n");
  FILE* csv = std::fopen("tests/host/bpm_accuracy.csv", "w");
  if (csv) std::fprintf(csv, "true_hr,noise_counts,mae_bpm,max_err_bpm,readings,missing,false_beats\n");
  const double noises[] = {0.0, 10.0, 20.0};
  double worstMae = 0;
  double sumMae = 0;
  int trials = 0;
  std::printf("  %-6s %-6s %-8s %-8s %-8s %-8s\n", "HR", "noise", "MAE", "max", "missing", "false");
  for (int hr = 40; hr <= 180; hr += 10) {
    for (int n = 0; n < 3; ++n) {
      AccuracyResult r = runAccuracy(hr, noises[n], 1000ULL + hr * 7 + n);
      std::printf("  %-6d %-6.0f %-8.2f %-8.2f %-8d %-8d\n", hr, noises[n], r.mae, r.maxErr,
                  r.missing, r.falseBeats);
      if (csv)
        std::fprintf(csv, "%d,%.0f,%.3f,%.3f,%d,%d,%d\n", hr, noises[n], r.mae, r.maxErr,
                     r.readings, r.missing, r.falseBeats);
      // Proposal target: within +/-5 BPM.
      CHECK(r.mae <= 5.0);
      CHECK(r.maxErr <= 5.0);
      CHECK_EQ_INT(r.missing, 0);
      if (r.mae > worstMae) worstMae = r.mae;
      sumMae += r.mae;
      ++trials;
    }
  }
  if (csv) std::fclose(csv);
  std::printf("  overall mean MAE = %.2f BPM, worst-case MAE = %.2f BPM over %d trials\n",
              sumMae / trials, worstMae, trials);
}

// ------------------------------------------------- shared header identity ---

static void testSharedHeaderCopies() {
  std::printf("[shared headers]\n");
  std::string a, b;
  bool okA = readFile("firmware/atmega328p_node/packet_codec.h", a);
  bool okB = readFile("firmware/esp32_gateway/packet_codec.h", b);
  if (!okA || !okB) {
    std::printf("  (skipped: run from the repository root to compare files)\n");
    return;
  }
  CHECK(a == b);  // both sketches must speak exactly the same protocol
}

int main() {
  testPacketCodec();
  testGprmc();
  testBeatDetectorBasics();
  testBeatDetectorAccuracy();
  testSharedHeaderCopies();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
