// gprmc_parser.h
// -----------------------------------------------------------------------------
// Minimal, allocation-free NMEA-0183 parser for the RMC sentence
// ($GPRMC from the u-blox NEO-6M, $GNRMC from multi-GNSS receivers).
//
// Portable C++ so it can be unit-tested on a PC. Coordinates are stored as
// signed 32-bit integers in micro-degrees (1e-6 deg ~ 0.11 m) because AVR has
// only 32-bit floats, which would lose ~1 m of precision at 8 significant
// digits.
//
// Usage: call feed(c) for every received character. When it returns true a
// complete, checksum-verified RMC sentence has been decoded into fix().
//
// $GPRMC,hhmmss.ss,A,ddmm.mmmmm,N,dddmm.mmmmm,E,spd,crs,ddmmyy,mag,mvE,mode*CS
//          1       2     3      4      5      6  7   8    9
// -----------------------------------------------------------------------------
#ifndef GPRMC_PARSER_H
#define GPRMC_PARSER_H

#include <stdint.h>

struct GpsFix {
  bool fixValid;   // status field == 'A'
  bool timeValid;  // hhmmss present
  bool dateValid;  // ddmmyy present
  int32_t latE6;   // latitude,  micro-degrees, +N / -S
  int32_t lngE6;   // longitude, micro-degrees, +E / -W
  uint8_t hour, minute, second;
  uint8_t day, month;
  uint16_t year;
};

class GprmcParser {
 public:
  static const uint8_t MAX_LEN = 100;  // NMEA max is 82 chars incl. CR/LF

  GprmcParser() : len_(0), sentences_(0), checksumErrors_(0) { clearFix(); }

  // Returns true when a valid RMC sentence was just completed.
  bool feed(char c) {
    if (c == '$') {  // start of a new sentence
      len_ = 0;
      buf_[len_++] = c;
      return false;
    }
    if (len_ == 0) return false;  // waiting for '$'
    if (c == '\r' || c == '\n') {
      buf_[len_] = '\0';
      bool ok = process();
      len_ = 0;
      return ok;
    }
    if (len_ >= MAX_LEN - 1) {  // overlong -> discard
      len_ = 0;
      return false;
    }
    buf_[len_++] = c;
    return false;
  }

  // Parse one complete sentence (with or without trailing CR/LF).
  bool parseSentence(const char* s) {
    len_ = 0;
    while (*s) {
      if (feed(*s++)) return true;
    }
    return feed('\n');
  }

  const GpsFix& fix() const { return fix_; }
  uint32_t sentenceCount() const { return sentences_; }
  uint32_t checksumErrors() const { return checksumErrors_; }

  // Mark the fix as stale (e.g. GPS unplugged). Position is kept as
  // "last known" but fixValid is cleared.
  void invalidate() { fix_.fixValid = false; }

 private:
  char buf_[MAX_LEN];
  uint8_t len_;
  GpsFix fix_;
  uint32_t sentences_;
  uint32_t checksumErrors_;

  void clearFix() {
    fix_.fixValid = fix_.timeValid = fix_.dateValid = false;
    fix_.latE6 = fix_.lngE6 = 0;
    fix_.hour = fix_.minute = fix_.second = 0;
    fix_.day = fix_.month = 0;
    fix_.year = 0;
  }

  static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  }
  static bool isDigit(char c) { return c >= '0' && c <= '9'; }

  // Two decimal digits -> value, or -1.
  static int twoDigits(const char* p) {
    if (!isDigit(p[0]) || !isDigit(p[1])) return -1;
    return (p[0] - '0') * 10 + (p[1] - '0');
  }

  // Convert "ddmm.mmmmm" / "dddmm.mmmmm" to micro-degrees (unsigned).
  // Returns false if the field is malformed.
  static bool parseCoord(const char* f, uint8_t flen, int32_t& outE6) {
    uint8_t dot = 0;
    while (dot < flen && f[dot] != '.') ++dot;
    if (dot < 3 || dot > 5) return false;  // need >= d + mm before the dot
    uint8_t degDigits = dot - 2;
    int32_t deg = 0;
    for (uint8_t i = 0; i < degDigits; ++i) {
      if (!isDigit(f[i])) return false;
      deg = deg * 10 + (f[i] - '0');
    }
    int mm = twoDigits(f + degDigits);
    if (mm < 0 || mm >= 60) return false;
    // Fractional minutes, normalised to exactly 5 decimals (1e-5 minute).
    int32_t frac = 0;
    uint8_t digits = 0;
    for (uint8_t i = dot + 1; i < flen; ++i) {
      if (!isDigit(f[i])) return false;
      if (digits < 5) {
        frac = frac * 10 + (f[i] - '0');
        ++digits;
      }
    }
    while (digits < 5) {
      frac *= 10;
      ++digits;
    }
    int32_t minutesE5 = (int32_t)mm * 100000L + frac;  // minutes * 1e5
    // 1 minute = 1/60 deg  ->  minutesE5 * 1e6 / (60 * 1e5) = minutesE5 / 6
    outE6 = deg * 1000000L + (minutesE5 + 3) / 6;
    if (degDigits == 2 && outE6 > 90000000L) return false;
    if (outE6 > 180000000L) return false;
    return true;
  }

  bool process() {
    // Locate checksum delimiter and verify XOR of chars between '$' and '*'.
    uint8_t star = 0;
    while (star < len_ && buf_[star] != '*') ++star;
    if (star + 3 > len_) return false;  // need '*' followed by two hex digits
    int h = hexVal(buf_[star + 1]);
    int l = hexVal(buf_[star + 2]);
    if (h < 0 || l < 0) return false;
    uint8_t cs = 0;
    for (uint8_t i = 1; i < star; ++i) cs ^= (uint8_t)buf_[i];
    if (cs != (uint8_t)((h << 4) | l)) {
      ++checksumErrors_;
      return false;
    }

    // Talker can be GP, GN, GL, GA, BD...; only accept the RMC message type.
    if (star < 6 || buf_[3] != 'R' || buf_[4] != 'M' || buf_[5] != 'C' ||
        buf_[6] != ',')
      return false;

    // Split into fields (pointers + lengths), field 0 = "$xxRMC".
    const char* field[13];
    uint8_t flen[13];
    uint8_t n = 0;
    uint8_t start = 0;
    for (uint8_t i = 0; i <= star && n < 13; ++i) {
      if (i == star || buf_[i] == ',') {
        field[n] = buf_ + start;
        flen[n] = i - start;
        ++n;
        start = i + 1;
      }
    }
    if (n < 10) return false;

    GpsFix f = fix_;  // keep last known position if this one has no fix

    // 1: UTC time hhmmss(.ss)
    if (flen[1] >= 6) {
      int hh = twoDigits(field[1]), mi = twoDigits(field[1] + 2),
          ss = twoDigits(field[1] + 4);
      if (hh >= 0 && hh < 24 && mi >= 0 && mi < 60 && ss >= 0 && ss < 61) {
        f.hour = (uint8_t)hh;
        f.minute = (uint8_t)mi;
        f.second = (uint8_t)ss;
        f.timeValid = true;
      }
    }
    // 9: date ddmmyy
    if (flen[9] == 6) {
      int dd = twoDigits(field[9]), mo = twoDigits(field[9] + 2),
          yy = twoDigits(field[9] + 4);
      if (dd >= 1 && dd <= 31 && mo >= 1 && mo <= 12 && yy >= 0) {
        f.day = (uint8_t)dd;
        f.month = (uint8_t)mo;
        f.year = (uint16_t)(2000 + yy);
        f.dateValid = true;
      }
    }
    // 2: status A = valid, V = void
    bool valid = (flen[2] == 1 && field[2][0] == 'A');
    if (valid) {
      int32_t lat, lng;
      bool okLat = parseCoord(field[3], flen[3], lat) && flen[4] == 1 &&
                   (field[4][0] == 'N' || field[4][0] == 'S');
      bool okLng = parseCoord(field[5], flen[5], lng) && flen[6] == 1 &&
                   (field[6][0] == 'E' || field[6][0] == 'W');
      if (okLat && okLng) {
        f.latE6 = (field[4][0] == 'S') ? -lat : lat;
        f.lngE6 = (field[6][0] == 'W') ? -lng : lng;
      } else {
        valid = false;
      }
    }
    f.fixValid = valid;
    fix_ = f;
    ++sentences_;
    return true;
  }
};

#endif  // GPRMC_PARSER_H
