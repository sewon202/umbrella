const { onRequest } = require("firebase-functions/v2/https");
const { defineSecret } = require("firebase-functions/params");
const { initializeApp } = require("firebase-admin/app");
const { getAuth } = require("firebase-admin/auth");
const { getFirestore } = require("firebase-admin/firestore");
const { verifySsuStudent } = require("./ssu-verify.cjs");
const {
  normalizeBucket,
  bucketStatus,
  noteFailure,
  noteCaptchaFailure,
  verifyTurnstile,
} = require("./security.cjs");

initializeApp();

const attempts = new Map();

function tooMany(studentId) {
  const now = Date.now();
  const recent = (attempts.get(studentId) || []).filter((t) => now - t < 10 * 60 * 1000);
  if (recent.length >= 5) {
    attempts.set(studentId, recent);
    return true;
  }
  recent.push(now);
  attempts.set(studentId, recent);
  return false;
}

exports.verifyStudent = onRequest(
  {
    region: "asia-northeast3",
    cors: true,
    invoker: "public",
    timeoutSeconds: 30,
    memory: "256MiB",
  },
  async (req, res) => {
    if (req.method !== "POST") {
      res.status(405).json({ error: "POST만 가능해요." });
      return;
    }
    const studentId = String((req.body && req.body.studentId) || "").trim();
    const password = String((req.body && req.body.password) || "");
    const header = String(req.get("Authorization") || "");
    const idToken = header.startsWith("Bearer ") ? header.slice(7) : "";
    if (!idToken) {
      res.status(401).json({ error: "로그인이 필요해요." });
      return;
    }
    if (tooMany(studentId || "unknown")) {
      res.status(429).json({ error: "시도가 너무 많아요. 10분 뒤에 다시 해 주세요." });
      return;
    }
    try {
      const decoded = await getAuth().verifyIdToken(idToken);
      const emailId = String(decoded.email || "").split("@")[0];
      if (!emailId || emailId !== studentId) {
        res.status(403).json({ error: "로그인한 학번으로만 인증할 수 있어요." });
        return;
      }
      const result = await verifySsuStudent({ studentId, password });
      if (!result.ok) {
        res.status(401).json({ error: result.error });
        return;
      }
      const verifiedAt = Date.now();
      await getFirestore().doc(`students/${decoded.uid}`).set({
        lmsVerified: true,
        lmsVerifiedAt: verifiedAt,
        updated_at: verifiedAt,
      }, { merge: true });
      res.json({ ok: true, studentId: result.studentId, verifiedAt });
    } catch (err) {
      console.error("verifyStudent", err && err.code ? err.code : "error");
      res.status(500).json({ error: "재학생 인증 중 오류가 발생했어요." });
    }
  }
);

const DEVICE_EMAIL = "device@umbrella.local";
const MASTER_EMAILS = new Set([
  "20262589@students.umbrella.app",
  "20269998@students.umbrella.app",
]);

async function deleteInBatches(db, docs) {
  for (let i = 0; i < docs.length; i += 400) {
    const batch = db.batch();
    docs.slice(i, i + 400).forEach((d) => batch.delete(d.ref));
    await batch.commit();
  }
}

exports.deleteStudent = onRequest(
  {
    region: "asia-northeast3",
    cors: true,
    invoker: "public",
    timeoutSeconds: 60,
    memory: "256MiB",
  },
  async (req, res) => {
    if (req.method !== "POST") {
      res.status(405).json({ error: "POST만 가능해요." });
      return;
    }
    const header = String(req.get("Authorization") || "");
    const idToken = header.startsWith("Bearer ") ? header.slice(7) : "";
    if (!idToken) {
      res.status(401).json({ error: "로그인이 필요해요." });
      return;
    }
    try {
      const decoded = await getAuth().verifyIdToken(idToken);
      const email = String(decoded.email || "").toLowerCase();
      if (email !== DEVICE_EMAIL && !MASTER_EMAILS.has(email)) {
        res.status(403).json({ error: "device 계정만 사용자를 삭제할 수 있어요." });
        return;
      }
      const uid = String((req.body && req.body.uid) || "").trim();
      if (!uid || uid.length > 128 || uid === decoded.uid) {
        res.status(400).json({ error: uid === decoded.uid ? "device 계정은 삭제할 수 없어요." : "삭제할 사용자를 지정해 주세요." });
        return;
      }

      const auth = getAuth();
      let target = null;
      try {
        target = await auth.getUser(uid);
      } catch (err) {
        if (!err || err.code !== "auth/user-not-found") throw err;
      }
      if (target && String(target.email || "").toLowerCase() === DEVICE_EMAIL) {
        res.status(400).json({ error: "device 계정은 삭제할 수 없어요." });
        return;
      }

      const db = getFirestore();
      const studentRef = db.doc(`students/${uid}`);
      const studentSnap = await studentRef.get();
      const student = studentSnap.exists ? studentSnap.data() || {} : null;
      const [byUid, byId] = await Promise.all([
        db.collection("rentals").where("studentUid", "==", uid).get(),
        student && student.studentId
          ? db.collection("rentals").where("studentId", "==", String(student.studentId)).get()
          : Promise.resolve({ docs: [] }),
      ]);
      const rentalDocs = [];
      const seen = new Set();
      for (const d of [...byUid.docs, ...byId.docs]) {
        if (seen.has(d.id)) continue;
        seen.add(d.id);
        rentalDocs.push(d);
      }
      if (!studentSnap.exists && !target && !rentalDocs.length) {
        res.status(404).json({ error: "사용자를 찾을 수 없어요." });
        return;
      }

      const active = student && student.activeRental;
      if (active && active.station && active.slot && student.studentId) {
        const umbrellaRef = db.doc(`umbrellas/${active.station}-${active.slot}`);
        const umbrellaSnap = await umbrellaRef.get();
        const rentedBy = umbrellaSnap.exists ? umbrellaSnap.data().rented_by : null;
        if (rentedBy === student.studentId) {
          await umbrellaRef.set({
            status: "in",
            rented_by: null,
            rented_at: null,
            updated_at: Date.now(),
          }, { merge: true });
        }
      }

      await deleteInBatches(db, rentalDocs);
      if (studentSnap.exists) await studentRef.delete();
      if (target) await auth.deleteUser(uid);
      res.json({ ok: true, uid });
    } catch (err) {
      console.error("deleteStudent", err && err.code ? err.code : "error");
      res.status(500).json({ error: "사용자를 삭제하지 못했어요." });
    }
  }
);

const WEB_API_KEY = process.env.WEB_API_KEY || "AIzaSyDoS0nXsS8lGBULN-U-WcLs51aqWC4lZfk";
const TURNSTILE_SECRET = defineSecret("TURNSTILE_SECRET");

function clientIp(req) {
  const forwarded = String(req.get("x-forwarded-for") || "").split(",")[0].trim();
  return forwarded || req.ip || "";
}

function stripCardSecrets(card) {
  if (!card || typeof card !== "object") return null;
  const next = { ...card };
  delete next.cvc;
  delete next.pw2;
  return next;
}

function loginProfile(uid, studentId, snap) {
  const data = snap && snap.exists ? snap.data() : {};
  const methods = Array.isArray(data.paymentMethods)
    ? data.paymentMethods.map(stripCardSecrets).filter(Boolean)
    : [];
  return {
    studentId: data.studentId || studentId,
    name: data.name || "학생",
    uid,
    activeRental: data.activeRental || null,
    unpaidFee: data.unpaidFee || null,
    lmsVerified: data.lmsVerified === true,
    lmsVerifiedAt: data.lmsVerifiedAt || null,
    paymentMethods: methods,
    defaultPaymentId: data.defaultPaymentId || "",
    paymentMethod: stripCardSecrets(data.paymentMethod),
  };
}

exports.loginGuard = onRequest(
  {
    region: "asia-northeast3",
    cors: true,
    invoker: "public",
    timeoutSeconds: 20,
    memory: "256MiB",
    secrets: [TURNSTILE_SECRET],
  },
  async (req, res) => {
    if (req.method !== "POST") {
      res.status(405).json({ error: "POST만 가능해요." });
      return;
    }
    res.set("Cache-Control", "no-store");
    const studentId = String((req.body && req.body.studentId) || "").trim();
    if (!/^\d{6,10}$/.test(studentId)) {
      res.status(400).json({ error: "학번은 숫자 6~10자리로 입력해 주세요." });
      return;
    }
    const db = getFirestore();
    const ref = db.doc(`auth_guards/${studentId}`);
    const snap = await ref.get();
    const now = Date.now();
    let data = normalizeBucket(snap.exists ? snap.data() : null, now);
    let state = bucketStatus(data, now);
    if (state.locked) {
      res.status(429).json({ error: "시도가 너무 많아요. 15분 뒤에 다시 해 주세요.", locked: true });
      return;
    }
    if (req.body && req.body.refresh === true) {
      res.json({ challengeRequired: !!state.challengeRequired, turnstile: !!state.challengeRequired });
      return;
    }
    if (state.challengeRequired) {
      const token = String((req.body && req.body.turnstileToken) || "");
      if (!token) {
        res.status(401).json({
          error: "보안 확인을 완료해 주세요.",
          challengeRequired: true,
          turnstile: true,
        });
        return;
      }
      const passed = await verifyTurnstile(token, clientIp(req));
      if (!passed) {
        data = noteCaptchaFailure(data, Date.now());
        await ref.set(data);
        state = bucketStatus(data, Date.now());
        if (state.locked) {
          res.status(429).json({ error: "시도가 너무 많아요. 15분 뒤에 다시 해 주세요.", locked: true });
          return;
        }
        res.status(401).json({
          error: "보안 확인에 실패했어요. 다시 체크해 주세요.",
          challengeRequired: true,
          turnstile: true,
        });
        return;
      }
    }
    const password = String((req.body && req.body.password) || "");
    const passwordOkLength = password.length >= 6 && password.length <= 16;
    let uid = "";
    if (passwordOkLength) {
      try {
        const resp = await fetch(
          `https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=${WEB_API_KEY}`,
          {
            method: "POST",
            headers: {
              "Content-Type": "application/json",
              // 웹 API 키는 사이트 제한이 있어서, 함수 요청에도 허용된 주소를 붙인다.
              Referer: "https://umbrella-c8cf0.web.app/",
            },
            body: JSON.stringify({
              email: `${studentId}@students.umbrella.app`,
              password,
              returnSecureToken: true,
            }),
          }
        );
        const payload = await resp.json().catch(() => ({}));
        const authError = payload.error && payload.error.message ? String(payload.error.message) : "";
        if (resp.ok && payload.localId) uid = String(payload.localId);
        else if (authError && !/INVALID_LOGIN_CREDENTIALS|EMAIL_NOT_FOUND|INVALID_PASSWORD|INVALID_EMAIL|USER_DISABLED/.test(authError)) {
          console.error("loginGuard auth", authError);
          res.status(503).json({ error: "로그인 확인 중 오류가 발생했어요." });
          return;
        }
      } catch (err) {
        console.error("loginGuard", err && err.code ? err.code : "error");
        res.status(500).json({ error: "로그인 중 오류가 발생했어요." });
        return;
      }
    }
    if (!uid) {
      data = noteFailure(data, Date.now());
      await ref.set(data);
      state = bucketStatus(data, Date.now());
      if (state.locked) {
        res.status(429).json({ error: "시도가 너무 많아요. 15분 뒤에 다시 해 주세요.", locked: true });
        return;
      }
      const body = { error: "학번 또는 비밀번호가 맞지 않아요." };
      if (state.challengeRequired) {
        body.challengeRequired = true;
        body.turnstile = true;
      }
      res.status(401).json(body);
      return;
    }
    const studentRef = db.doc(`students/${uid}`);
    const [customToken, studentSnap] = await Promise.all([
      getAuth().createCustomToken(uid).catch((err) => {
        console.error("loginGuard token", err && err.code ? err.code : "error");
        return "";
      }),
      studentRef.get(),
    ]);
    ref.delete().catch(() => {});
    res.json({ ok: true, customToken, profile: loginProfile(uid, studentId, studentSnap) });
  }
);

const resetHits = new Map();

function tooManyResets(studentId) {
  const now = Date.now();
  const prev = (resetHits.get(studentId) || []).filter((t) => now - t < 15 * 60 * 1000);
  if (prev.length >= 8) {
    resetHits.set(studentId, prev);
    return true;
  }
  prev.push(now);
  resetHits.set(studentId, prev);
  return false;
}

exports.resetPassword = onRequest(
  {
    region: "asia-northeast3",
    cors: true,
    invoker: "public",
    timeoutSeconds: 30,
    memory: "256MiB",
  },
  async (req, res) => {
    if (req.method !== "POST") {
      res.status(405).json({ error: "POST만 가능해요." });
      return;
    }
    const studentId = String((req.body && req.body.studentId) || "").trim();
    const schoolPassword = String((req.body && req.body.schoolPassword) || "");
    const password = String((req.body && req.body.password) || "");
    res.setHeader("Cache-Control", "no-store");
    if (!/^\d{6,10}$/.test(studentId)) {
      res.status(400).json({ error: "학번은 숫자 6~10자리로 입력해 주세요." });
      return;
    }
    if (!schoolPassword.trim() || schoolPassword.length > 64) {
      res.status(400).json({ error: "유세인트 비밀번호를 입력해 주세요." });
      return;
    }
    if (password.length < 6 || password.length > 16) {
      res.status(400).json({ error: "비밀번호는 6~16자리로 입력해 주세요." });
      return;
    }
    if (tooManyResets(studentId)) {
      res.status(429).json({ error: "시도가 너무 많아요. 15분 뒤에 다시 해 주세요." });
      return;
    }
    try {
      const auth = getAuth();
      let user = null;
      try {
        user = await auth.getUserByEmail(`${studentId}@students.umbrella.app`);
      } catch (err) {
        if (!err || err.code !== "auth/user-not-found") throw err;
      }
      if (!user) {
        res.status(404).json({ error: "가입된 학번이 아니에요." });
        return;
      }
      const verified = await verifySsuStudent({ studentId, password: schoolPassword });
      if (!verified.ok) {
        res.status(401).json({ error: verified.error || "학번 또는 유세인트 비밀번호가 맞지 않아요." });
        return;
      }
      await auth.updateUser(user.uid, { password });
      const verifiedAt = Date.now();
      await getFirestore().doc(`students/${user.uid}`).set({
        lmsVerified: true,
        lmsVerifiedAt: verifiedAt,
        updated_at: verifiedAt,
      }, { merge: true });
      resetHits.delete(studentId);
      res.json({ ok: true });
    } catch (err) {
      console.error("resetPassword", err && err.code ? err.code : "error");
      res.status(500).json({ error: "비밀번호를 바꾸지 못했어요." });
    }
  }
);
