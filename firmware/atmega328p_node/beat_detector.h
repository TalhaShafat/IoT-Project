// beat_detector.h
// -----------------------------------------------------------------------------
// Fixed-threshold heartbeat detector for an analog pulse (PPG) sensor.
//
// Portable C++ (no Arduino dependencies) so the exact same code runs on the
// ATmega328P and in the host unit tests (tests/host/test_firmware.cpp).
//
// Algorithm (as specified in the project proposal):
//   * The raw ADC samples are smoothed by an 8-tap moving average (16 ms at
//     500 Hz). This removes sensor/ADC noise that would otherwise cross the
//     threshold many times per beat; the constant 7 ms group delay does not
//     change the interval between beats.
//   * A beat is registered on the RISING crossing of a fixed threshold.
//   * Hysteresis: the signal must fall below a lower threshold before the next
//     rising crossing can be accepted (suppresses chatter around the threshold).
//   * A minimum inter-beat interval (IBI) is enforced to reject false triggers
//     (dicrotic notch, motion artefacts): an absolute minimum of 300 ms, and
//     an adaptive one of 60 % of the running mean IBI. An interval longer
//     than 160 % of the mean is treated as a missed beat. Both rules give way
//     after a few consecutive occurrences, so genuine rate changes are still
//     followed within a few seconds.
//   * BPM = 60000 / IBI[ms]. To reduce beat-to-beat jitter the reported value
//     uses the mean of the last BEAT_AVG_WINDOW intervals.
//   * If no beat is seen for SIGNAL_LOST_MS the history is cleared and bpm()
//     returns 0, meaning "no valid reading" (sensor off the finger).
// -----------------------------------------------------------------------------
#ifndef BEAT_DETECTOR_H
#define BEAT_DETECTOR_H

#include <stdint.h>

#ifndef BEAT_AVG_WINDOW
#define BEAT_AVG_WINDOW 4  // number of inter-beat intervals averaged
#endif

#ifndef BEAT_FILTER_LEN
#define BEAT_FILTER_LEN 8  // moving-average taps (keep a power of two)
#endif

class BeatDetector {
 public:
  // thresholdRise / thresholdFall are in raw ADC counts (0..1023 on a 10-bit ADC).
  BeatDetector(int thresholdRise = 550, int thresholdFall = 530,
               uint32_t minIbiMs = 300,   // 300 ms  -> max 200 BPM
               uint32_t maxIbiMs = 2000,  // 2000 ms -> min 30 BPM
               uint32_t signalLostMs = 3000)
      : rise_(thresholdRise),
        fall_(thresholdFall),
        minIbi_(minIbiMs),
        maxIbi_(maxIbiMs),
        lostMs_(signalLostMs),
        filtered_(0) {
    reset();
  }

  void reset() {
    above_ = false;
    haveLast_ = false;
    lastBeatMs_ = 0;
    lastIbi_ = 0;
    count_ = 0;
    index_ = 0;
    beats_ = 0;
    earlyIntervals_ = 0;
    earlyInInterval_ = false;
    lateRejects_ = 0;
    for (uint8_t i = 0; i < BEAT_AVG_WINDOW; ++i) ibis_[i] = 0;
    filterSum_ = 0;
    filterIdx_ = 0;
    filterFill_ = 0;
    for (uint8_t i = 0; i < BEAT_FILTER_LEN; ++i) filterBuf_[i] = 0;
  }

  // Last filtered sample (useful for plotting / tuning the threshold).
  int filtered() const { return filtered_; }

  // Feed one ADC sample taken at time nowMs. Returns true when a new, valid
  // beat (one that produced an accepted inter-beat interval) was detected.
  bool update(int rawSample, uint32_t nowMs) {
    // 8-tap moving average (integer arithmetic, no floating point on AVR).
    filterSum_ -= filterBuf_[filterIdx_];
    filterBuf_[filterIdx_] = (int16_t)rawSample;
    filterSum_ += rawSample;
    filterIdx_ = (uint8_t)((filterIdx_ + 1) % BEAT_FILTER_LEN);
    if (filterFill_ < BEAT_FILTER_LEN) ++filterFill_;
    int sample = (int)(filterSum_ / filterFill_);
    filtered_ = sample;

    // Signal-loss watchdog: no beat for too long -> forget the history.
    if (haveLast_ && (uint32_t)(nowMs - lastBeatMs_) > lostMs_) {
      restartAt(nowMs);
      haveLast_ = false;
      lastIbi_ = 0;
    }

    bool newBeat = false;
    if (!above_ && sample >= rise_) {
      above_ = true;  // rising edge
      if (!haveLast_) {
        haveLast_ = true;  // first edge: start timing, no interval yet
        lastBeatMs_ = nowMs;
      } else {
        uint32_t ibi = nowMs - lastBeatMs_;
        uint32_t mean = meanIbi();
        // Adaptive refractory period: an interval shorter than 60 % of the
        // running mean is a false trigger (late dicrotic wave, noise spike).
        uint32_t lo = minIbi_;
        if (mean > 0 && mean * 3 / 5 > lo) lo = mean * 3 / 5;
        if (ibi < lo) {
          // Too soon: ignore and keep the previous beat time. If this keeps
          // happening in consecutive intervals the rhythm genuinely sped up,
          // so restart averaging from this beat.
          if (ibi >= minIbi_ && !earlyInInterval_) {
            earlyInInterval_ = true;
            if (++earlyIntervals_ >= 3) {
              restartAt(nowMs);
            }
          }
        } else if (ibi > maxIbi_) {
          // Too slow to be trusted: restart averaging from this beat.
          restartAt(nowMs);
        } else if (count_ >= 2 && ibi > mean * 8 / 5 && lateRejects_ < 2) {
          // Much longer than the running mean: most likely a missed beat.
          // Re-synchronise on this beat without polluting the average. After
          // two consecutive long intervals accept the new, slower rhythm.
          ++lateRejects_;
          lastBeatMs_ = nowMs;
          earlyInInterval_ = false;
        } else {
          if (lateRejects_ >= 2) {
            count_ = 0;  // rhythm changed: start a fresh average
            index_ = 0;
          }
          lateRejects_ = 0;
          if (!earlyInInterval_) earlyIntervals_ = 0;
          earlyInInterval_ = false;
          lastBeatMs_ = nowMs;
          lastIbi_ = ibi;
          ibis_[index_] = ibi;
          index_ = (uint8_t)((index_ + 1) % BEAT_AVG_WINDOW);
          if (count_ < BEAT_AVG_WINDOW) ++count_;
          ++beats_;
          newBeat = true;
        }
      }
    } else if (above_ && sample < fall_) {
      above_ = false;  // falling edge re-arms the detector
    }
    return newBeat;
  }

  // Heart rate in beats per minute, rounded to the nearest integer.
  // Returns 0 when there is no valid reading.
  uint16_t bpm() const {
    uint32_t mean = meanIbi();
    if (mean == 0) return 0;
    return (uint16_t)((60000UL + mean / 2) / mean);
  }

  // Mean of the stored inter-beat intervals in ms (0 when none).
  uint32_t meanIbi() const {
    if (count_ == 0) return 0;
    uint32_t sum = 0;
    for (uint8_t i = 0; i < count_; ++i) sum += ibis_[i];
    return sum / count_;
  }

  uint32_t lastIbi() const { return lastIbi_; }
  uint32_t beatCount() const { return beats_; }
  bool hasSignal() const { return count_ > 0; }

 private:
  void restartAt(uint32_t nowMs) {
    lastBeatMs_ = nowMs;
    count_ = 0;
    index_ = 0;
    earlyIntervals_ = 0;
    earlyInInterval_ = false;
    lateRejects_ = 0;
  }

  int rise_;
  int fall_;
  uint32_t minIbi_;
  uint32_t maxIbi_;
  uint32_t lostMs_;

  bool above_;
  bool haveLast_;
  uint32_t lastBeatMs_;
  uint32_t lastIbi_;
  uint32_t ibis_[BEAT_AVG_WINDOW];
  uint8_t count_;
  uint8_t index_;
  uint32_t beats_;
  uint8_t earlyIntervals_;  // consecutive intervals containing an early trigger
  bool earlyInInterval_;    // early trigger seen since the last accepted beat
  uint8_t lateRejects_;     // consecutive "missed beat" rejections

  int16_t filterBuf_[BEAT_FILTER_LEN];
  int32_t filterSum_;
  uint8_t filterIdx_;
  uint8_t filterFill_;
  int filtered_;
};

#endif  // BEAT_DETECTOR_H
