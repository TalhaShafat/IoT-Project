// config.h - ESP32 gateway configuration
// -----------------------------------------------------------------------------
// Fill in your own values before flashing. DO NOT commit real passwords or
// secrets to a public repository (keep a local copy, or use `git update-index
// --assume-unchanged firmware/esp32_gateway/config.h`).
// -----------------------------------------------------------------------------
#ifndef GATEWAY_CONFIG_H
#define GATEWAY_CONFIG_H

// ---- Wi-Fi -----------------------------------------------------------------
#define WIFI_SSID "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

// ---- Firebase Realtime Database ----------------------------------------------
// Database URL from Firebase console > Realtime Database (no trailing slash), e.g.
//   https://my-project-default-rtdb.firebaseio.com
//   https://my-project-default-rtdb.asia-southeast1.firebasedatabase.app
#define FIREBASE_DB_URL "https://YOUR_PROJECT-default-rtdb.firebaseio.com"

// Authentication - choose ONE of the options below (leave the others empty).
//  (a) Recommended: a dedicated device account (Firebase Auth > Email/Password).
//      FIREBASE_API_KEY is the "Web API key" from Project settings.
#define FIREBASE_API_KEY ""
#define DEVICE_EMAIL ""
#define DEVICE_PASSWORD ""
//  (b) Legacy database secret (Project settings > Service accounts > Database
//      secrets). Bypasses security rules - use only for lab testing.
#define FIREBASE_DB_SECRET ""
//  (c) Leave everything empty only if the database is in "test mode".

// Patient identifier - must match the dashboard (?patient=... or config).
#define PATIENT_ID "patient-001"

// ---- Clinical alert thresholds (beats per minute) ---------------------------
#define BPM_LOW 50    // below -> bradycardia alert
#define BPM_HIGH 120  // above -> tachycardia alert

// ---- Hardware ------------------------------------------------------------------
#define LINK_RX_PIN 16  // UART2 RX  <- ATmega328P TX (through 1k/2k divider)
#define LINK_TX_PIN 17  // UART2 TX  (unused, leave unconnected)
#define LINK_BAUD 9600
#define STATUS_LED_PIN 2  // on-board LED: on = Wi-Fi connected

// ---- Security ----------------------------------------------------------------
// 1 = verify the server certificate against root_ca.h (recommended).
// 0 = skip verification (only for debugging TLS problems).
#define TLS_VERIFY 1

#endif  // GATEWAY_CONFIG_H
