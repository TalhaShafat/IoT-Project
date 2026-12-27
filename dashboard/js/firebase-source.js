// firebase-source.js - live data from the Firebase Realtime Database.
// -----------------------------------------------------------------------------
// Subscribes to the records written by the ESP32 gateway:
//   /patients/<id>/readings   history (ordered by server_ts)
//   /patients/<id>/gateway    gateway health
//   /patients/<id>/profile    optional patient details (name, age, condition)
// and to /.info/serverTimeOffset so the end-to-end latency is computed against
// the Firebase server clock rather than this computer's clock.
// -----------------------------------------------------------------------------
import { FIREBASE_SDK_VERSION } from './config.js';

const CDN = `https://www.gstatic.com/firebasejs/${FIREBASE_SDK_VERSION}`;

export class FirebaseSource {
  constructor({ config, patientId, historyLimit = 360, requireLogin = true }) {
    this.kind = 'live';
    this.config = config;
    this.patientId = patientId;
    this.historyLimit = historyLimit;
    this.requireLogin = requireLogin;
    this.unsubs = [];
    this.serverOffsetMs = 0;
    this.sdk = null;
  }

  async loadSdk() {
    if (this.sdk) return this.sdk;
    const [app, db, auth] = await Promise.all([
      import(`${CDN}/firebase-app.js`),
      import(`${CDN}/firebase-database.js`),
      import(`${CDN}/firebase-auth.js`),
    ]);
    this.sdk = { app, db, auth };
    this.app = app.initializeApp(this.config);
    this.db = db.getDatabase(this.app);
    this.auth = auth.getAuth(this.app);
    return this.sdk;
  }

  /** Resolves with the signed-in user, or null when none. */
  async currentUser() {
    const { auth } = await this.loadSdk();
    return new Promise((resolve) => {
      const off = auth.onAuthStateChanged(this.auth, (u) => {
        off();
        resolve(u);
      });
    });
  }

  async signIn(email, password) {
    const { auth } = await this.loadSdk();
    await auth.setPersistence(this.auth, auth.browserLocalPersistence);
    return auth.signInWithEmailAndPassword(this.auth, email, password);
  }

  async signOut() {
    const { auth } = await this.loadSdk();
    this.stop();
    await auth.signOut(this.auth);
  }

  async start(handlers) {
    const { db } = await this.loadSdk();
    const base = `patients/${this.patientId}`;

    this.unsubs.push(
      db.onValue(db.ref(this.db, '.info/serverTimeOffset'), (snap) => {
        this.serverOffsetMs = Number(snap.val()) || 0;
      }),
    );
    this.unsubs.push(
      db.onValue(db.ref(this.db, '.info/connected'), (snap) => {
        handlers.onStatus(
          snap.val() === true
            ? { state: 'live', text: 'Live – connected to Firebase' }
            : { state: 'offline', text: 'Connecting to Firebase…' },
        );
      }),
    );

    const onError = (err) =>
      handlers.onStatus({ state: 'error', text: `Firebase error: ${err.message || err}` });
    const readingsRef = db.ref(this.db, `${base}/readings`);

    // 1) History: records already stored when the page opens. Their
    //    end-to-end latency is meaningless (they were not just delivered),
    //    so receivedAt is passed as null.
    let lastTs = null;
    let lastKey = null;
    try {
      const hist = await db.get(
        db.query(readingsRef, db.orderByChild('server_ts'), db.limitToLast(this.historyLimit)),
      );
      hist.forEach((child) => {
        const raw = child.val();
        handlers.onReading(child.key, raw, null);
        if (raw && typeof raw.server_ts === 'number') {
          lastTs = raw.server_ts;
          lastKey = child.key;
        }
      });
    } catch (err) {
      onError(err);
      throw err;
    }

    // 2) Live: only children stored after the history snapshot.
    const liveQ =
      lastTs != null
        ? db.query(readingsRef, db.orderByChild('server_ts'), db.startAfter(lastTs, lastKey))
        : db.query(readingsRef, db.orderByChild('server_ts'));
    this.unsubs.push(
      db.onChildAdded(
        liveQ,
        (snap) => handlers.onReading(snap.key, snap.val(), this.now()),
        onError,
      ),
    );

    this.unsubs.push(
      db.onValue(db.ref(this.db, `${base}/gateway`), (snap) => handlers.onGateway(snap.val()), onError),
    );
    this.unsubs.push(
      db.onValue(db.ref(this.db, `${base}/profile`), (snap) => handlers.onProfile(snap.val()), () => {}),
    );
  }

  now() {
    return Date.now() + this.serverOffsetMs;
  }

  stop() {
    for (const off of this.unsubs) {
      try {
        off();
      } catch {
        /* already detached */
      }
    }
    this.unsubs = [];
  }
}
