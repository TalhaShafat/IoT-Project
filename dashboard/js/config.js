// config.js - dashboard configuration
// -----------------------------------------------------------------------------
// 1. Create a Firebase project and a Realtime Database (see README.md).
// 2. Project settings > General > "Your apps" > Web app > copy the config here.
// 3. Deploy firebase/database.rules.json.
//
// While databaseURL is empty the dashboard runs in DEMO mode with a built-in
// simulated patient, so it can be explored without any hardware.
// URL parameters: ?demo=1 forces demo mode, ?patient=<id> selects a patient.
//
// The Firebase web config is not a secret (it only identifies the project);
// access control is enforced by the database security rules.
// -----------------------------------------------------------------------------

export const FIREBASE_CONFIG = {
  apiKey: '',
  authDomain: '',
  databaseURL: '', // e.g. https://my-project-default-rtdb.firebaseio.com
  projectId: '',
  appId: '',
};

export const SETTINGS = {
  // Must match PATIENT_ID in firmware/esp32_gateway/config.h
  patientId: 'patient-001',
  // true  -> caregivers sign in with Firebase Email/Password (matches the
  //          provided security rules, recommended for real patient data)
  // false -> no login (only for a database in test mode)
  requireLogin: true,
  // Default alert thresholds in BPM (caregivers can change them in the UI)
  bpmLow: 50,
  bpmHigh: 120,
  // The ATmega328P sends one record every 10 s
  expectedIntervalMs: 10000,
  // How many recent readings to load and keep in memory
  historyLimit: 360, // = 1 hour at 10 s
};

// Pinned Firebase JS SDK version (loaded from Google's CDN only in live mode)
export const FIREBASE_SDK_VERSION = '10.12.2';
