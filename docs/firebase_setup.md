# Firebase setup

1. **Create a project** at <https://console.firebase.google.com> (Google Analytics not needed).
2. **Realtime Database** → *Create database* → pick a location → start in **locked mode**.
   Copy the database URL (e.g. `https://my-project-default-rtdb.firebaseio.com` or
   `https://my-project-default-rtdb.asia-southeast1.firebasedatabase.app`).
3. **Security rules** → replace the rules with the contents of
   [`firebase/database.rules.json`](../firebase/database.rules.json) → *Publish*.
   (Or with the Firebase CLI: `firebase deploy --only database` – `firebase.json` points to the file.)
4. **Authentication** → *Get started* → enable **Email/Password**. Under *Users* add
   * one **device** account for the ESP32 (e.g. `device-001@yourdomain`), and
   * one account per **caregiver / doctor**.
5. **Project settings → General → Your apps → Web app (`</>`)** → register an app and copy the
   config object into [`dashboard/js/config.js`](../dashboard/js/config.js) (`apiKey`, `authDomain`,
   `databaseURL`, `projectId`, `appId`). The *Web API key* shown there is also `FIREBASE_API_KEY`
   in the ESP32 `config.h`.
6. **ESP32** – in `firmware/esp32_gateway/config.h` set `WIFI_SSID`, `WIFI_PASSWORD`,
   `FIREBASE_DB_URL`, `FIREBASE_API_KEY`, `DEVICE_EMAIL`, `DEVICE_PASSWORD` and `PATIENT_ID`.
7. Optional patient details: in the database console add
   `patients/patient-001/profile = { "name": "…", "age": 60, "condition": "…" }`.
8. Open the dashboard (locally or on GitHub Pages) and sign in with a caregiver account.

## Hosting the dashboard

* **GitHub Pages** – repository *Settings → Pages → Deploy from a branch → `main` / root*.
  The root `index.html` redirects to `dashboard/`.
* **Firebase Hosting** – `firebase deploy --only hosting` (public folder `dashboard`).
* Add the hosting domain under *Authentication → Settings → Authorized domains*.

## Free-tier budget

One patient produces 8,640 records/day of ~300 bytes (≈ 2.6 MB/day, ≈ 78 MB/month of storage),
well inside the Spark plan's 1 GB storage / 10 GB per month download. Old readings can be exported
(*Export JSON*) and deleted periodically.
