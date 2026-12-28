import { setTimeout as sleep } from "node:timers/promises";

const url = process.env.BOXCAST_WS || "ws://127.0.0.1:18081/ws";
const hiddenMs = Number(process.env.HIDDEN_MS || "1500");
const hbMs = Number(process.env.HB_MS || "4000");

function fail(msg) {
  console.error("FAIL:", msg);
  process.exit(1);
}

function openSession() {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(url);
    const state = { ws, closed: false, hb: 0 };
    ws.addEventListener("open", () => {
      ws.send(JSON.stringify({ type: "hb" }));
      resolve(state);
    });
    ws.addEventListener("close", () => {
      state.closed = true;
      if (state.hb) clearInterval(state.hb);
    });
    ws.addEventListener("error", () => reject(new Error("websocket error")));
  });
}

function startHb(state) {
  state.hb = setInterval(() => {
    if (state.ws.readyState === 1) state.ws.send(JSON.stringify({ type: "hb" }));
  }, 400);
}

function send(state, obj) {
  if (state.ws.readyState === 1) state.ws.send(JSON.stringify(obj));
}

async function waitClosed(state, ms) {
  const t0 = Date.now();
  while (Date.now() - t0 < ms) {
    if (state.closed) return true;
    await sleep(50);
  }
  return state.closed;
}

const silent = await openSession();
startHb(silent);
send(silent, { type: "vis", hidden: true });
await sleep(Math.floor(hiddenMs / 2));
if (silent.closed) fail("hidden silent session closed before idle timeout");
if (!(await waitClosed(silent, hiddenMs + 2000))) fail("hidden silent session stayed connected");
console.log("OK hidden+silent teardown");

const mic = await openSession();
startHb(mic);
send(mic, { type: "mic", on: true });
send(mic, { type: "vis", hidden: true });
await sleep(hiddenMs + 1500);
if (mic.closed) fail("hidden session with mic on was torn down");
console.log("OK hidden mic stays connected");
send(mic, { type: "mic", on: false });
if (!(await waitClosed(mic, hiddenMs + 2000))) fail("hidden session stayed up after mic off and silence");
console.log("OK hidden teardown after mic off");

const missed = await openSession();
if (!(await waitClosed(missed, hbMs + 2000))) fail("missed heartbeat did not tear down");
console.log("OK missed heartbeat teardown");

const bg = await openSession();
send(bg, { type: "mic", on: true });
send(bg, { type: "vis", hidden: true });
await sleep(hbMs + 2000);
if (bg.closed) fail("hidden mic session died after missed heartbeats");
console.log("OK hidden mic survives missed heartbeat");
bg.ws.close();

console.log("LIFECYCLE CHECKS PASSED");
