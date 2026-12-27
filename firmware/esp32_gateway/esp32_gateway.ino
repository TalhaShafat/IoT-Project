// =============================================================================
//  esp32_gateway.ino  -  Connectivity layer (Wi-Fi gateway to Firebase)
//  IoT-Based Real-Time Health and Location Monitoring System for Cardiac Patients
//  CS335 Internet of Things - NUST SEECS
// -----------------------------------------------------------------------------
//  Board : any ESP32 dev board (ESP32-WROOM-32 / DevKitC), Arduino-ESP32 core
//
//  Responsibilities (all network non-determinism lives on this chip):
//    1. Receive "$CARD,..." packets from the ATmega328P on UART2 (GPIO16).
//    2. Validate the checksum and fields (packet_codec.h).
//    3. Time-stamp each record on arrival (NTP-synchronised UTC, ms).
//    4. Store-and-forward: keep up to QUEUE_CAPACITY records in RAM so that a
//       Wi-Fi outage delays data instead of losing it.
//    5. Convert to JSON and upload over HTTPS to the Firebase Realtime Database
//       REST API in ONE atomic multi-path PATCH:
//         /patients/<id>/readings/<key>  (history)
//         /patients/<id>/latest          (drives the live dashboard)
//         /patients/<id>/gateway         (gateway health: RSSI, queue, ...)
//
//  Configure Wi-Fi / Firebase credentials in config.h.
// =============================================================================

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <sys/time.h>
#include <time.h>
#if __has_include(<esp_random.h>)
#include <esp_random.h>
#endif

#include "config.h"
#include "packet_codec.h"
#include "root_ca.h"

// ----------------------------- constants ------------------------------------
static const uint8_t QUEUE_CAPACITY = 32;           // ~5 min of data at 10 s
static const uint32_t HTTP_TIMEOUT_MS = 5000;
static const uint32_t BACKOFF_MIN_MS = 1000;
static const uint32_t BACKOFF_MAX_MS = 30000;
static const uint32_t WIFI_RETRY_MS = 10000;
static const uint32_t TOKEN_LIFETIME_MS = 50UL * 60UL * 1000UL;  // ID token is 60 min
static const time_t VALID_EPOCH = 1700000000;       // anything earlier = not synced
static const uint32_t NTP_GRACE_MS = 30000;         // wait this long for NTP

// ------------------------------- types --------------------------------------
struct QueuedRecord {
  CardiacPacket pkt;
  uint32_t rxMillis;  // millis() when the packet arrived from the ATmega
  int64_t rxEpochMs;  // UTC ms at arrival (0 if NTP was not yet synced)
};

// ------------------------------- state --------------------------------------
static QueuedRecord queueBuf[QUEUE_CAPACITY];
static uint8_t queueHead = 0;   // index of the oldest record
static uint8_t queueCount = 0;
static uint32_t droppedRecords = 0;
static uint32_t rejectedLines = 0;
static uint32_t uploadedRecords = 0;

static char lineBuf[PACKET_MAX_LEN + 4];
static uint8_t lineLen = 0;
static bool lineOverflow = false;

static WiFiClientSecure dbClient;
static HTTPClient http;
static uint32_t nextAttemptMs = 0;
static uint32_t backoffMs = BACKOFF_MIN_MS;
static uint32_t lastWifiCheckMs = 0;

static String idToken;
static uint32_t tokenObtainedMs = 0;
static bool tokenValid = false;
static char bootId[9];  // random id used in keys when NTP is unavailable

// ============================== helpers =====================================

static int64_t epochMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec < VALID_EPOCH) return 0;
  return (int64_t)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
}

static String u64ToString(uint64_t v) {
  char tmp[21];
  int i = 20;
  tmp[i] = '\0';
  do {
    tmp[--i] = (char)('0' + (v % 10));
    v /= 10;
  } while (v && i > 0);
  return String(&tmp[i]);
}

static String coordToString(int32_t e6) {
  char out[16];
  uint32_t a = (e6 < 0) ? (uint32_t)(-(int64_t)e6) : (uint32_t)e6;
  snprintf(out, sizeof(out), "%s%lu.%06lu", e6 < 0 ? "-" : "",
           (unsigned long)(a / 1000000UL), (unsigned long)(a % 1000000UL));
  return String(out);
}

static String jsonEscape(const char* s) {
  String o;
  for (; *s; ++s) {
    char c = *s;
    if (c == '"' || c == '\\') {
      o += '\\';
      o += c;
    } else if ((uint8_t)c < 0x20) {
      char u[7];
      snprintf(u, sizeof(u), "\\u%04x", (unsigned)(uint8_t)c);
      o += u;
    } else {
      o += c;
    }
  }
  return o;
}

// Extract the string value of "key" from a flat JSON response, tolerant of
// whitespace. Returns "" when not found. (Avoids an external JSON library.)
static String jsonStringField(const String& body, const char* key) {
  String pat = String("\"") + key + "\"";
  int k = body.indexOf(pat);
  if (k < 0) return "";
  int colon = body.indexOf(':', k + pat.length());
  if (colon < 0) return "";
  int q1 = body.indexOf('"', colon + 1);
  if (q1 < 0) return "";
  int q2 = body.indexOf('"', q1 + 1);
  if (q2 < 0) return "";
  return body.substring(q1 + 1, q2);
}

static const char* classify(uint16_t bpm) {
  if (bpm == 0) return "no_signal";
  if (bpm < BPM_LOW) return "bradycardia";
  if (bpm > BPM_HIGH) return "tachycardia";
  return "normal";
}

static void configureTls(WiFiClientSecure& c) {
#if TLS_VERIFY
  c.setCACert(GOOGLE_ROOT_CA);
#else
  c.setInsecure();
#endif
}

// ============================== queue =======================================

static void enqueue(const CardiacPacket& p) {
  if (queueCount == QUEUE_CAPACITY) {  // full: drop the oldest record
    queueHead = (uint8_t)((queueHead + 1) % QUEUE_CAPACITY);
    --queueCount;
    ++droppedRecords;
  }
  uint8_t tail = (uint8_t)((queueHead + queueCount) % QUEUE_CAPACITY);
  queueBuf[tail].pkt = p;
  queueBuf[tail].rxMillis = millis();
  queueBuf[tail].rxEpochMs = epochMs();
  ++queueCount;
}

static void dequeue() {
  if (queueCount == 0) return;
  queueHead = (uint8_t)((queueHead + 1) % QUEUE_CAPACITY);
  --queueCount;
}

// ============================ UART link =====================================

static void handleLine(const char* line) {
  CardiacPacket p;
  if (parsePacket(line, p)) {
    enqueue(p);
    Serial.printf("[link] seq=%lu bpm=%u fix=%u lat=%s lng=%s utc=%s queue=%u\n",
                  (unsigned long)p.seq, p.bpm, p.fix,
                  coordToString(p.latE6).c_str(), coordToString(p.lngE6).c_str(),
                  p.utc[0] ? p.utc : "-", queueCount);
  } else {
    ++rejectedLines;
    Serial.printf("[link] rejected line: %s\n", line);
  }
}

static void readLink() {
  while (Serial2.available() > 0) {
    char c = (char)Serial2.read();
    if (c == '\n' || c == '\r') {
      if (lineLen > 0 && !lineOverflow) {
        lineBuf[lineLen] = '\0';
        if (lineBuf[0] == '$') handleLine(lineBuf);
      }
      lineLen = 0;
      lineOverflow = false;
    } else if (lineLen < sizeof(lineBuf) - 1) {
      lineBuf[lineLen++] = c;
    } else {
      lineOverflow = true;  // discard the rest of an overlong line
    }
  }
}

// ============================ Wi-Fi / time ==================================

static void maintainWifi() {
  bool up = WiFi.status() == WL_CONNECTED;
  digitalWrite(STATUS_LED_PIN, up ? HIGH : LOW);
  if (!up && (uint32_t)(millis() - lastWifiCheckMs) > WIFI_RETRY_MS) {
    lastWifiCheckMs = millis();
    Serial.println("[wifi] reconnecting...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

// ============================ authentication ================================

static bool usingEmailAuth() { return strlen(DEVICE_EMAIL) > 0; }

// Sign in with the device account and cache the Firebase ID token.
static bool refreshToken() {
  WiFiClientSecure authClient;
  configureTls(authClient);
  HTTPClient auth;
  String url = String("https://identitytoolkit.googleapis.com/v1/"
                      "accounts:signInWithPassword?key=") + FIREBASE_API_KEY;
  if (!auth.begin(authClient, url)) return false;
  auth.setTimeout(HTTP_TIMEOUT_MS);
  auth.addHeader("Content-Type", "application/json");
  String body = String("{\"email\":\"") + jsonEscape(DEVICE_EMAIL) +
                "\",\"password\":\"" + jsonEscape(DEVICE_PASSWORD) +
                "\",\"returnSecureToken\":true}";
  int code = auth.POST(body);
  String resp = (code > 0) ? auth.getString() : String();
  auth.end();
  if (code != 200) {
    Serial.printf("[auth] sign-in failed, HTTP %d\n", code);
    return false;
  }
  idToken = jsonStringField(resp, "idToken");
  tokenValid = idToken.length() > 0;
  tokenObtainedMs = millis();
  Serial.printf("[auth] %s\n", tokenValid ? "signed in" : "no idToken in reply");
  return tokenValid;
}

// Returns the "?auth=..." query string, or "" when no auth is configured.
// Returns false if authentication is required but not available yet.
static bool authQuery(String& q) {
  q = "";
  if (usingEmailAuth()) {
    if (!tokenValid || (uint32_t)(millis() - tokenObtainedMs) > TOKEN_LIFETIME_MS) {
      if (!refreshToken()) return false;
    }
    q = String("?auth=") + idToken;
  } else if (strlen(FIREBASE_DB_SECRET) > 0) {
    q = String("?auth=") + FIREBASE_DB_SECRET;
  }
  return true;
}

// ============================== upload ======================================

static String recordJson(const QueuedRecord& r, int64_t deviceTs) {
  const CardiacPacket& p = r.pkt;
  bool abnormal = p.bpm > 0 && (p.bpm < BPM_LOW || p.bpm > BPM_HIGH);
  String j;
  j.reserve(320);
  j += "{\"seq\":";
  j += u64ToString(p.seq);
  j += ",\"bpm\":";
  j += String(p.bpm);
  j += ",\"lat\":";
  j += coordToString(p.latE6);
  j += ",\"lng\":";
  j += coordToString(p.lngE6);
  j += ",\"fix\":";
  j += String(p.fix);
  j += ",\"gps_utc\":";
  j += p.utc[0] ? (String("\"") + p.utc + "\"") : String("null");
  j += ",\"status\":\"";
  j += classify(p.bpm);
  j += "\",\"abnormal\":";
  j += abnormal ? "true" : "false";
  if (deviceTs > 0) {
    j += ",\"device_ts\":";
    j += u64ToString((uint64_t)deviceTs);
  }
  j += ",\"server_ts\":{\".sv\":\"timestamp\"}}";
  return j;
}

static bool uploadFront() {
  QueuedRecord& r = queueBuf[queueHead];

  // Records received before NTP sync get their arrival time back-dated now.
  int64_t now = epochMs();
  if (r.rxEpochMs == 0 && now > 0) {
    r.rxEpochMs = now - (int64_t)(uint32_t)(millis() - r.rxMillis);
  }

  String key;
  if (r.rxEpochMs > 0) {
    key = u64ToString((uint64_t)r.rxEpochMs) + "-" + u64ToString(r.pkt.seq);
  } else {
    key = String("nt-") + bootId + "-" + u64ToString(r.pkt.seq);
  }

  String q;
  if (!authQuery(q)) return false;

  String rec = recordJson(r, r.rxEpochMs);
  String body;
  body.reserve(rec.length() * 2 + 200);
  body += "{\"readings/";
  body += key;
  body += "\":";
  body += rec;
  body += ",\"latest\":";
  body += rec;
  body += ",\"gateway\":{\"rssi\":";
  body += String(WiFi.RSSI());
  body += ",\"queue\":";
  body += String(queueCount - 1);
  body += ",\"dropped\":";
  body += u64ToString(droppedRecords);
  body += ",\"rejected\":";
  body += u64ToString(rejectedLines);
  body += ",\"uptime_s\":";
  body += u64ToString(millis() / 1000);
  body += ",\"last_seen\":{\".sv\":\"timestamp\"}}}";

  String url = String(FIREBASE_DB_URL) + "/patients/" + PATIENT_ID + ".json" + q;
  uint32_t t0 = millis();
  if (!http.begin(dbClient, url)) return false;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  int code = http.PATCH(body);
  uint32_t dt = millis() - t0;
  if (code == 401 || code == 403) {
    tokenValid = false;  // force a new sign-in on the next attempt
    Serial.printf("[http] %d - authentication rejected (check rules / credentials)\n", code);
  }
  http.end();

  if (code == 200) {
    ++uploadedRecords;
    Serial.printf("[http] uploaded %s in %lu ms (queue %u)\n", key.c_str(),
                  (unsigned long)dt, queueCount - 1);
    dequeue();
    digitalWrite(STATUS_LED_PIN, LOW);  // short blink = upload done
    delay(20);
    digitalWrite(STATUS_LED_PIN, HIGH);
    return true;
  }
  Serial.printf("[http] upload failed, code %d after %lu ms\n", code,
                (unsigned long)dt);
  if (code < 0) dbClient.stop();  // drop a broken TLS session
  return false;
}

// =============================== setup / loop ===============================

void setup() {
  Serial.begin(115200);
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  Serial2.setRxBufferSize(1024);
  Serial2.begin(LINK_BAUD, SERIAL_8N1, LINK_RX_PIN, LINK_TX_PIN);

  snprintf(bootId, sizeof(bootId), "%08lx", (unsigned long)esp_random());

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiCheckMs = millis();

  configTime(0, 0, "pool.ntp.org", "time.google.com");  // UTC

  configureTls(dbClient);
  http.setReuse(true);  // keep the TLS session alive between uploads

  Serial.println("[boot] cardiac gateway ready, patient " PATIENT_ID);
}

void loop() {
  readLink();
  maintainWifi();

  if (queueCount > 0 && WiFi.status() == WL_CONNECTED &&
      (int32_t)(millis() - nextAttemptMs) >= 0) {
    // Give NTP up to NTP_GRACE_MS to synchronise so that records carry a
    // valid device timestamp (needed for the end-to-end latency metric).
    bool timeReady = epochMs() > 0 ||
                     (uint32_t)(millis() - queueBuf[queueHead].rxMillis) > NTP_GRACE_MS;
    if (timeReady) {
      if (uploadFront()) {
        backoffMs = BACKOFF_MIN_MS;
        nextAttemptMs = millis();
      } else {
        nextAttemptMs = millis() + backoffMs;
        backoffMs = (backoffMs * 2 > BACKOFF_MAX_MS) ? BACKOFF_MAX_MS : backoffMs * 2;
      }
    }
  }
}
