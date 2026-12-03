import { createDoorSync, SERVO_SWEEP_MS } from "../public/js/door-sync.js";

function memory() {
  const mem = new Map();
  return {
    getItem: (k) => (mem.has(k) ? mem.get(k) : null),
    setItem: (k, v) => mem.set(k, v),
  };
}

function trip(sync, { t0, rtt, serverOffset, trueDown, trueMove, uplink, echo, id }) {
  const sentAt = t0;
  const recvAt = t0 + rtt;
  const commandAt = t0 + rtt / 2 + serverOffset;
  const note = sync.noteRoundTrip({ sentAt, recvAt, serverNow: commandAt, commandAt });
  const plan = sync.planLead(note);
  const trueStart = t0 + rtt / 2 + trueDown;
  const end = trueStart + trueMove;
  const stampClient = end + uplink;
  sync.observe({
    id,
    kind: "servo",
    created_at: stampClient + serverOffset,
    cmd: "cmd",
    payload: { action: "open", phase: "done", move_ms: trueMove, since_start_ms: trueMove, cmd: "cmd", stamp: "server" },
  }, { ...note, recvAt: stampClient + echo, role: "lead", commandId: "cmd" });
  return { err: plan.startAt - trueStart, trueStart, plan };
}

const sync = createDoorSync(memory());
const errors = [];
for (let i = 0; i < 8; i++) {
  errors.push(trip(sync, {
    t0: 1_700_000_000_000 + i * 20000,
    rtt: 180,
    serverOffset: 5000,
    trueDown: 250,
    trueMove: SERVO_SWEEP_MS,
    uplink: 90,
    echo: 70,
    id: `steady-${i}`,
  }).err);
}

const noisy = createDoorSync(memory());
const noisyErr = [];
for (let i = 0; i < 10; i++) {
  const wobble = (i % 2 ? 24 : -24);
  noisyErr.push(trip(noisy, {
    t0: 1_700_000_000_000 + i * 20000,
    rtt: 220,
    serverOffset: -1200,
    trueDown: 320 + wobble,
    trueMove: 1400,
    uplink: 110,
    echo: 80,
    id: `noisy-${i}`,
  }).err);
}

const drift = createDoorSync(memory());
trip(drift, {
  t0: 1_700_000_000_000,
  rtt: 200,
  serverOffset: 100,
  trueDown: 260,
  trueMove: SERVO_SWEEP_MS,
  uplink: 100,
  echo: 60,
  id: "drift-0",
});
const slower = trip(drift, {
  t0: 1_700_000_000_000 + 20000,
  rtt: 200,
  serverOffset: 100,
  trueDown: 260,
  trueMove: SERVO_SWEEP_MS,
  uplink: 100,
  echo: 60,
  id: "drift-1",
});
const fasterNet = createDoorSync(memory());
for (let i = 0; i < 4; i++) {
  trip(fasterNet, {
    t0: 1_700_000_000_000 + i * 20000,
    rtt: 200,
    serverOffset: 100,
    trueDown: 260,
    trueMove: SERVO_SWEEP_MS,
    uplink: 100,
    echo: 60,
    id: `net-${i}`,
  });
}
const steadyNote = fasterNet.noteRoundTrip({
  sentAt: 1_700_000_100_000,
  recvAt: 1_700_000_100_200,
  serverNow: 1_700_000_100_200,
  commandAt: 1_700_000_100_200,
});
const before = fasterNet.planLead(steadyNote);
const slowNote = fasterNet.noteRoundTrip({
  sentAt: 1_700_000_200_000,
  recvAt: 1_700_000_200_400,
  serverNow: 1_700_000_200_400,
  commandAt: 1_700_000_200_400,
});
const afterSlow = fasterNet.planLead(slowNote);
const downOf = (note, plan) => plan.startAt - (note.commandAt - note.offset);
const startShift = downOf(slowNote, afterSlow) - downOf(steadyNote, before);

const closeSync = createDoorSync(memory());
const closed = closeSync.observe({
  id: "close-1",
  kind: "servo",
  created_at: 1_700_000_010_000,
  payload: { action: "auto_close", phase: "start", move_ms: 1350, since_start_ms: 0, stamp: "server" },
}, {
  recvAt: 1_700_000_010_180,
  offset: 0,
  rtt: 200,
  role: "follow",
});

function assert(cond, msg) {
  if (!cond) {
    console.error("FAIL", msg);
    console.error(JSON.stringify({ errors, noisyErr, snap: sync.snapshot(), noisy: noisy.snapshot(), slower, startShift, closed }, null, 2));
    process.exit(1);
  }
}

assert(Math.abs(errors[0]) > 20, "첫 예측은 학습 전이라 참값과 차이가 나야 한다");
assert(Math.abs(errors[7]) < 20, `8회 뒤에는 시작 시각 오차 20ms 안이어야 한다. 마지막 ${errors[7]}`);
assert(Math.abs(noisy.snapshot().downMs - 320) < 30, `흔들리는 지연의 중심을 따라야 한다. down=${noisy.snapshot().downMs}`);
assert(Math.abs(slower.err) < 20, `같은 조건의 두 번째 시도는 맞아야 한다. err=${slower.err}`);
assert(startShift > 70 && startShift < 130, `RTT가 200ms 늘면 시작을 약 100ms 늦춰야 한다. shift=${startShift}`);
assert(closed && closed.progress > 0.15 && closed.progress < 0.25, `닫힘 에코만큼 이미 진행돼야 한다. p=${closed && closed.progress}`);
assert(Math.abs(closeSync.snapshot().moveMs - 1350) < 1, "따라가는 닫힘은 열기 지연을 덮어쓰지 않는다");

const leadSync = createDoorSync(memory());
const leadNote = leadSync.noteRoundTrip({
  sentAt: 1_000,
  recvAt: 1_200,
  serverNow: 5_000,
  commandAt: 5_000,
});
const staleStart = leadSync.observe({
  id: "start-stale",
  kind: "servo",
  created_at: 5_000,
  cmd: "cmd",
  payload: { action: "open", phase: "start", move_ms: 1350, since_start_ms: 0, cmd: "cmd", stamp: "server" },
}, { ...leadNote, recvAt: 8_000, role: "lead", commandId: "cmd" });
assert(Math.abs(staleStart.startAt - 8_000) < 1, `오래된 시작 신호로 미리 열면 안 된다. start=${staleStart && staleStart.startAt}`);

const liveSync = createDoorSync(memory());
const liveStart = liveSync.observe({
  id: "start-live",
  kind: "servo",
  created_at: 1_700_000_005_000,
  cmd: "cmd",
  payload: { action: "open", phase: "start", move_ms: 1350, since_start_ms: 0, cmd: "cmd", align: "motor" },
}, { recvAt: 1_700_000_005_300, offset: 0, rtt: 200, role: "lead", commandId: "cmd" });
assert(Math.abs(liveStart.startAt - 1_700_000_005_000) < 1, `방금 찍힌 시작은 모터 시각이어야 한다. start=${liveStart && liveStart.startAt}`);

// 보드 시계가 내부 발진기로 30분 돌아도 시뮬레이션상 앞섬은 0.35초, 뒤처짐은 0.3초 안이다.
// 그 범위에서는 화면 문을 모터 시각에 맞추고, 0.5초보다 앞서면 도착 시각에 재생한다.
function motorStart(createdAt, recvAt) {
  const sync = createDoorSync(memory());
  return sync.observe({
    id: `clk-${createdAt}`,
    kind: "servo",
    created_at: createdAt,
    cmd: "cmd",
    payload: { action: "open", phase: "start", move_ms: 1440, since_start_ms: 0, cmd: "cmd", align: "motor" },
  }, { recvAt, offset: 0, rtt: 200, role: "lead", commandId: "cmd" });
}
const behind = motorStart(1_700_000_000_000, 1_700_000_000_300);
assert(Math.abs(behind.startAt - 1_700_000_000_000) < 1, `0.3초 늦은 기기 시각은 그대로 쓴다. start=${behind && behind.startAt}`);
const aheadOk = motorStart(1_700_000_000_350, 1_700_000_000_000);
assert(Math.abs(aheadOk.startAt - 1_700_000_000_000) < 1, `0.35초 앞선 시각으로 미리 열면 안 된다. start=${aheadOk && aheadOk.startAt}`);
const aheadFar = motorStart(1_700_000_000_800, 1_700_000_000_000);
assert(Math.abs(aheadFar.startAt - 1_700_000_000_000) < 1, `0.5초보다 앞선 시각은 버리고 도착 시각에 연다. start=${aheadFar && aheadFar.startAt}`);

console.log("door-sync ok", {
  firstMs: Math.round(errors[0]),
  eighthMs: Math.round(errors[7]),
  noisyDown: Math.round(noisy.snapshot().downMs),
  rttShiftMs: Math.round(startShift),
  closeProgress: Number(closed.progress.toFixed(3)),
});
