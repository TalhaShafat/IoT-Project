// packet_codec.h
// -----------------------------------------------------------------------------
// Compact delimited packet exchanged between the ATmega328P (edge node) and
// the ESP32 (Wi-Fi gateway) over UART.
//
//   $CARD,<seq>,<bpm>,<lat>,<lng>,<fix>,<utc>*HH\r\n
//
//   seq  : packet counter (uint32) - lets the cloud measure packet loss
//   bpm  : heart rate, 0 = no valid reading
//   lat  : latitude  in degrees, 6 decimals (e.g. 33.642100, -12.000001)
//   lng  : longitude in degrees, 6 decimals
//   fix  : 1 = valid GPS fix, 0 = no fix (lat/lng are then the last known
//          position, or 0,0 if the receiver has never had a fix)
//   utc  : GPS UTC timestamp "YYYY-MM-DDThh:mm:ssZ", or "-" if unknown
//   HH   : NMEA-style XOR checksum of every character between '$' and '*'
//
// Example: $CARD,42,78,33.642100,72.990300,1,2026-12-27T10:15:30Z*23
//
// IMPORTANT: this file is used by BOTH sketches. firmware/esp32_gateway/
// contains an identical copy; tests/host/test_firmware.cpp fails the build if
// the two copies ever diverge.
// -----------------------------------------------------------------------------
#ifndef PACKET_CODEC_H
#define PACKET_CODEC_H

#include <stddef.h>
#include <stdint.h>

#define PACKET_MAX_LEN 96
#define PACKET_UTC_LEN 21  // "YYYY-MM-DDThh:mm:ssZ" + NUL

struct CardiacPacket {
  uint32_t seq;
  uint16_t bpm;
  int32_t latE6;
  int32_t lngE6;
  uint8_t fix;
  char utc[PACKET_UTC_LEN];
};

namespace packet_detail {

struct Writer {
  char* buf;
  size_t cap;
  size_t len;
  bool ok;
  void put(char c) {
    if (len + 1 < cap) {
      buf[len++] = c;
      buf[len] = '\0';
    } else {
      ok = false;
    }
  }
  void putStr(const char* s) {
    while (*s) put(*s++);
  }
  void putU32(uint32_t v) {
    char tmp[11];
    uint8_t n = 0;
    do {
      tmp[n++] = (char)('0' + (v % 10));
      v /= 10;
    } while (v && n < sizeof(tmp));
    while (n) put(tmp[--n]);
  }
  void putPadded(uint32_t v, uint8_t width) {
    char tmp[11];
    for (uint8_t i = 0; i < width; ++i) {
      tmp[width - 1 - i] = (char)('0' + (v % 10));
      v /= 10;
    }
    for (uint8_t i = 0; i < width; ++i) put(tmp[i]);
  }
  void putCoord(int32_t e6) {
    uint32_t a;
    if (e6 < 0) {
      put('-');
      a = (uint32_t)(-(int64_t)e6);
    } else {
      a = (uint32_t)e6;
    }
    putU32(a / 1000000UL);
    put('.');
    putPadded(a % 1000000UL, 6);
  }
};

inline uint8_t checksum(const char* begin, const char* end) {
  uint8_t cs = 0;
  for (const char* p = begin; p < end; ++p) cs ^= (uint8_t)*p;
  return cs;
}

inline char hexDigit(uint8_t v) {
  return (char)(v < 10 ? '0' + v : 'A' + (v - 10));
}

inline int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

// Parse an unsigned decimal integer occupying exactly [p, end).
inline bool parseU32(const char* p, const char* end, uint32_t& out) {
  if (p >= end || end - p > 10) return false;
  uint64_t v = 0;
  for (; p < end; ++p) {
    if (*p < '0' || *p > '9') return false;
    v = v * 10 + (uint64_t)(*p - '0');
  }
  if (v > 0xFFFFFFFFULL) return false;
  out = (uint32_t)v;
  return true;
}

// Parse "[-]D+.dddddd" (exactly 6 decimals) into micro-degrees.
inline bool parseCoord(const char* p, const char* end, int32_t& out) {
  bool neg = false;
  if (p < end && *p == '-') {
    neg = true;
    ++p;
  }
  const char* dot = p;
  while (dot < end && *dot != '.') ++dot;
  if (dot == end || end - dot != 7) return false;
  uint32_t whole, frac;
  if (!parseU32(p, dot, whole) || !parseU32(dot + 1, end, frac)) return false;
  if (whole > 180) return false;
  int64_t v = (int64_t)whole * 1000000LL + frac;
  if (v > 180000000LL) return false;
  out = (int32_t)(neg ? -v : v);
  return true;
}

}  // namespace packet_detail

// Format the GPS date/time as "YYYY-MM-DDThh:mm:ssZ" into out[PACKET_UTC_LEN].
inline void formatUtc(char* out, uint16_t year, uint8_t month, uint8_t day,
                      uint8_t hour, uint8_t minute, uint8_t second) {
  packet_detail::Writer w = {out, PACKET_UTC_LEN, 0, true};
  out[0] = '\0';
  w.putPadded(year, 4);
  w.put('-');
  w.putPadded(month, 2);
  w.put('-');
  w.putPadded(day, 2);
  w.put('T');
  w.putPadded(hour, 2);
  w.put(':');
  w.putPadded(minute, 2);
  w.put(':');
  w.putPadded(second, 2);
  w.put('Z');
}

// Build "$CARD,...*HH\r\n" into buf. Returns the length, or 0 on overflow.
inline size_t buildPacket(char* buf, size_t cap, const CardiacPacket& p) {
  if (cap == 0) return 0;
  packet_detail::Writer w = {buf, cap, 0, true};
  buf[0] = '\0';
  w.putStr("$CARD,");
  w.putU32(p.seq);
  w.put(',');
  w.putU32(p.bpm);
  w.put(',');
  w.putCoord(p.latE6);
  w.put(',');
  w.putCoord(p.lngE6);
  w.put(',');
  w.put(p.fix ? '1' : '0');
  w.put(',');
  w.putStr(p.utc[0] ? p.utc : "-");
  uint8_t cs = packet_detail::checksum(buf + 1, buf + w.len);
  w.put('*');
  w.put(packet_detail::hexDigit(cs >> 4));
  w.put(packet_detail::hexDigit(cs & 0x0F));
  w.put('\r');
  w.put('\n');
  return w.ok ? w.len : 0;
}

// Parse one line (trailing CR/LF optional). Returns false if the line is not
// a well-formed $CARD packet with a correct checksum.
inline bool parsePacket(const char* line, CardiacPacket& out) {
  using namespace packet_detail;
  if (!line || line[0] != '$') return false;
  const char* end = line;
  while (*end && *end != '\r' && *end != '\n') ++end;
  if (end - line > PACKET_MAX_LEN) return false;

  const char* star = end;
  while (star > line && *star != '*') --star;
  if (*star != '*' || end - star != 3) return false;
  int h = hexVal(star[1]), l = hexVal(star[2]);
  if (h < 0 || l < 0) return false;
  if (checksum(line + 1, star) != (uint8_t)((h << 4) | l)) return false;

  // Split the body between '$' and '*' into 7 fields.
  const char* fs[7];
  const char* fe[7];
  uint8_t n = 0;
  const char* s = line + 1;
  for (const char* p = line + 1; p <= star; ++p) {
    if (p == star || *p == ',') {
      if (n >= 7) return false;  // too many fields
      fs[n] = s;
      fe[n] = p;
      ++n;
      s = p + 1;
    }
  }
  if (n != 7) return false;
  if (fe[0] - fs[0] != 4 || fs[0][0] != 'C' || fs[0][1] != 'A' ||
      fs[0][2] != 'R' || fs[0][3] != 'D')
    return false;

  CardiacPacket p;
  uint32_t bpm;
  if (!parseU32(fs[1], fe[1], p.seq)) return false;
  if (!parseU32(fs[2], fe[2], bpm) || bpm > 300) return false;
  p.bpm = (uint16_t)bpm;
  if (!parseCoord(fs[3], fe[3], p.latE6)) return false;
  if (p.latE6 > 90000000L || p.latE6 < -90000000L) return false;
  if (!parseCoord(fs[4], fe[4], p.lngE6)) return false;
  if (fe[5] - fs[5] != 1 || (fs[5][0] != '0' && fs[5][0] != '1')) return false;
  p.fix = (uint8_t)(fs[5][0] - '0');

  size_t ulen = (size_t)(fe[6] - fs[6]);
  if (ulen == 1 && fs[6][0] == '-') {
    p.utc[0] = '\0';
  } else if (ulen == PACKET_UTC_LEN - 1) {
    for (size_t i = 0; i < ulen; ++i) {
      char c = fs[6][i];
      bool okc = (c >= '0' && c <= '9') || c == '-' || c == ':' || c == 'T' ||
                 c == 'Z';
      if (!okc) return false;
      p.utc[i] = c;
    }
    p.utc[ulen] = '\0';
    if (p.utc[4] != '-' || p.utc[10] != 'T' || p.utc[19] != 'Z') return false;
  } else {
    return false;
  }
  out = p;
  return true;
}

#endif  // PACKET_CODEC_H
