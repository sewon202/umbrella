/**
 * 로그인 무차별 대입 방지와 사진 검증.
 * 인증번호 원문은 응답에 넣지 않고, 해시만 저장한다.
 */
const crypto = require("crypto");

const FAIL_BEFORE_CHALLENGE = 3; // 실패 3번까지는 유예, 네 번째 시도부터 Turnstile
const LOCK_AFTER = 10;
const CAPTCHA_FAIL_AFTER = 8;
const WINDOW_MS = 15 * 60 * 1000;
const LOCK_MS = 15 * 60 * 1000;
const CHALLENGE_MS = 3 * 60 * 1000;

const FONT = {
  0: ["01110", "10001", "10011", "10101", "11001", "10001", "01110"],
  1: ["00100", "01100", "00100", "00100", "00100", "00100", "01110"],
  2: ["01110", "10001", "00001", "00110", "01000", "10000", "11111"],
  3: ["11110", "00001", "00001", "01110", "00001", "00001", "11110"],
  4: ["00010", "00110", "01010", "10010", "11111", "00010", "00010"],
  5: ["11111", "10000", "11110", "00001", "00001", "10001", "01110"],
  6: ["01110", "10000", "11110", "10001", "10001", "10001", "01110"],
  7: ["11111", "00001", "00010", "00100", "01000", "01000", "01000"],
  8: ["01110", "10001", "10001", "01110", "10001", "10001", "01110"],
  9: ["01110", "10001", "10001", "01111", "00001", "00001", "01110"],
};

function hashSecret(value) {
  return crypto.createHash("sha256").update(String(value)).digest("hex");
}

function codesMatch(code, storedHash) {
  const got = Buffer.from(hashSecret(String(code || "").replace(/\s+/g, "")));
  const expected = Buffer.from(String(storedHash || ""));
  if (got.length !== expected.length || expected.length !== 64) return false;
  return crypto.timingSafeEqual(got, expected);
}

function captchaSvg(code) {
  const digits = String(code).split("");
  const width = 188;
  const height = 68;
  const parts = [
    `<svg xmlns="http://www.w3.org/2000/svg" width="${width}" height="${height}" viewBox="0 0 ${width} ${height}">`,
    `<rect width="100%" height="100%" rx="8" fill="#eef2f6"/>`,
  ];
  for (let n = 0; n < 6; n++) {
    const x1 = crypto.randomInt(8, width - 8);
    const y1 = crypto.randomInt(6, height - 6);
    const x2 = crypto.randomInt(8, width - 8);
    const y2 = crypto.randomInt(6, height - 6);
    parts.push(`<line x1="${x1}" y1="${y1}" x2="${x2}" y2="${y2}" stroke="#c5ced8" stroke-width="1"/>`);
  }
  digits.forEach((digit, index) => {
    const rows = FONT[digit];
    const ox = 16 + index * 34 + crypto.randomInt(-1, 2);
    const oy = 12 + crypto.randomInt(-1, 2);
    const fill = index % 2 === 0 ? "#1c2430" : "#334155";
    rows.forEach((row, y) => {
      for (let x = 0; x < row.length; x++) {
        if (row[x] !== "1") continue;
        parts.push(`<rect x="${ox + x * 4}" y="${oy + y * 4}" width="3.4" height="3.4" rx="0.6" fill="${fill}"/>`);
      }
    });
  });
  parts.push("</svg>");
  return parts.join("");
}

function makeChallenge() {
  const code = String(crypto.randomInt(0, 100000)).padStart(5, "0");
  const id = crypto.randomBytes(16).toString("hex");
  const svg = captchaSvg(code);
  return {
    id,
    codeHash: hashSecret(code),
    exp: Date.now() + CHALLENGE_MS,
    image: `data:image/svg+xml;base64,${Buffer.from(svg).toString("base64")}`,
  };
}

function freshBucket(now) {
  return { failures: 0, start: now, lockedUntil: 0, captchaFails: 0 };
}

function normalizeBucket(data, now) {
  if (!data || !data.start || now - data.start > WINDOW_MS) return freshBucket(now);
  return {
    failures: Number(data.failures) || 0,
    start: data.start,
    lockedUntil: Number(data.lockedUntil) || 0,
    captchaFails: Number(data.captchaFails) || 0,
  };
}

function noteFailure(data, now) {
  const next = { ...data, failures: (Number(data.failures) || 0) + 1 };
  if (next.failures >= LOCK_AFTER) next.lockedUntil = now + LOCK_MS;
  return next;
}

function noteCaptchaFailure(data, now) {
  const next = { ...data, captchaFails: (Number(data.captchaFails) || 0) + 1 };
  if (next.captchaFails >= CAPTCHA_FAIL_AFTER) next.lockedUntil = now + LOCK_MS;
  return next;
}

function bucketStatus(data, now) {
  const locked = !!(data.lockedUntil && data.lockedUntil > now);
  return {
    locked,
    retryAt: locked ? data.lockedUntil : 0,
    challengeRequired: locked || data.failures >= FAIL_BEFORE_CHALLENGE,
    failures: data.failures,
  };
}

function createMemoryGuard() {
  const buckets = new Map();
  const challenges = new Map();

  function bucket(key) {
    const now = Date.now();
    const next = normalizeBucket(buckets.get(key), now);
    buckets.set(key, next);
    return next;
  }

  return {
    status(key) {
      return bucketStatus(bucket(key), Date.now());
    },
    fail(key) {
      const now = Date.now();
      const data = bucket(key);
      data.failures += 1;
      if (data.failures >= LOCK_AFTER) data.lockedUntil = now + LOCK_MS;
      buckets.set(key, data);
      return bucketStatus(data, now);
    },
    captchaFail(key) {
      const now = Date.now();
      const data = bucket(key);
      data.captchaFails += 1;
      if (data.captchaFails >= CAPTCHA_FAIL_AFTER) data.lockedUntil = now + LOCK_MS;
      buckets.set(key, data);
      return bucketStatus(data, now);
    },
    reset(key) {
      buckets.delete(key);
    },
    issue() {
      const created = makeChallenge();
      challenges.set(created.id, { codeHash: created.codeHash, exp: created.exp, used: false });
      return { id: created.id, image: created.image, exp: created.exp };
    },
    take(id, code) {
      const row = challenges.get(String(id || ""));
      if (!row || row.used || row.exp < Date.now()) return "missing";
      row.used = true;
      return codesMatch(code, row.codeHash) ? "ok" : "bad";
    },
  };
}

function hashPassword(pw) {
  const salt = crypto.randomBytes(16);
  const N = 16384;
  const r = 8;
  const p = 1;
  const hash = crypto.scryptSync(String(pw), salt, 64, { N, r, p });
  return `scrypt1$${N}$${r}$${p}$${salt.toString("hex")}$${hash.toString("hex")}`;
}

function verifyPassword(pw, stored) {
  const raw = String(stored || "");
  try {
    if (raw.startsWith("scrypt1$")) {
      const parts = raw.split("$");
      if (parts.length !== 6) return false;
      const salt = Buffer.from(parts[4], "hex");
      const expected = Buffer.from(parts[5], "hex");
      if (!salt.length || expected.length !== 64) return false;
      const actual = crypto.scryptSync(String(pw), salt, expected.length, {
        N: Number(parts[1]),
        r: Number(parts[2]),
        p: Number(parts[3]),
      });
      return actual.length === expected.length && crypto.timingSafeEqual(actual, expected);
    }
    const split = raw.split(":");
    if (split.length !== 2) return false;
    const salt = Buffer.from(split[0], "hex");
    const expected = Buffer.from(split[1], "hex");
    if (!salt.length || expected.length !== 64) return false;
    const actual = crypto.scryptSync(String(pw), salt, expected.length);
    return actual.length === expected.length && crypto.timingSafeEqual(actual, expected);
  } catch (_) {
    return false;
  }
}

const DUMMY_PASSWORD_HASH = hashPassword("umbrella-login-dummy");

async function verifyTurnstile(token, ip) {
  const secret = process.env.TURNSTILE_SECRET || "";
  const response = String(token || "");
  if (!secret || !response || response.length > 2048) return false;
  const body = new URLSearchParams();
  body.set("secret", secret);
  body.set("response", response);
  if (ip) body.set("remoteip", String(ip).slice(0, 80));
  const resp = await fetch("https://challenges.cloudflare.com/turnstile/v0/siteverify", {
    method: "POST",
    headers: { "Content-Type": "application/x-www-form-urlencoded" },
    body,
  });
  const data = await resp.json().catch(() => ({}));
  return data.success === true;
}

function jpegDataUrlOk(dataUrl) {
  const s = String(dataUrl || "");
  if (s.length < 32 || s.length > 240000) return false;
  if (!/^data:image\/jpeg;base64,\/9j\/[A-Za-z0-9+/=]+$/.test(s)) return false;
  const buf = Buffer.from(s.slice("data:image/jpeg;base64,".length), "base64");
  if (buf.length < 32 || buf.length > 180000) return false;
  if (buf[0] !== 0xff || buf[1] !== 0xd8 || buf[2] !== 0xff) return false;
  const tailAt = Math.max(0, buf.length - 16);
  let eoi = false;
  for (let i = tailAt; i < buf.length - 1; i++) {
    if (buf[i] === 0xff && buf[i + 1] === 0xd9) eoi = true;
  }
  if (!eoi) return false;
  const text = buf.toString("latin1").toLowerCase();
  if (text.includes("<script") || text.includes("<html") || text.includes("<?php") || text.includes("<svg")) {
    return false;
  }
  return true;
}

module.exports = {
  FAIL_BEFORE_CHALLENGE,
  WINDOW_MS,
  LOCK_MS,
  makeChallenge,
  codesMatch,
  normalizeBucket,
  bucketStatus,
  noteFailure,
  noteCaptchaFailure,
  freshBucket,
  createMemoryGuard,
  hashPassword,
  verifyPassword,
  DUMMY_PASSWORD_HASH,
  verifyTurnstile,
  jpegDataUrlOk,
};
