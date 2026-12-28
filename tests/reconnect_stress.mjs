import { setTimeout as sleep } from "node:timers/promises";
import fs from "node:fs";

const base = process.env.BOXCAST_URL || "http://127.0.0.1:18080";
const wsUrl = process.env.BOXCAST_WS || "ws://127.0.0.1:18080/ws";
const logPath = process.env.BOXCAST_LOG || "/tmp/boxcast-test/boxcast.log";
const cycles = Number(process.env.BOXCAST_STRESS_CYCLES || "24");

function fail(msg) {
  console.error("FAIL:", msg);
  process.exit(1);
}

function stoppedCount() {
  try {
    return fs.readFileSync(logPath, "utf8").split("media pipeline stopped").length - 1;
  } catch {
    return 0;
  }
}

async function health(label) {
  const ac = new AbortController();
  const timer = setTimeout(() => ac.abort(), 800);
  try {
    const res = await fetch(base + "/", { signal: ac.signal });
    if (!res.ok) fail(label + " HTTP " + res.status);
  } catch (err) {
    fail(label + " HTTP health check hung: " + err.message);
  } finally {
    clearTimeout(timer);
  }
}

function openWs() {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(wsUrl);
    const timer = setTimeout(() => reject(new Error("websocket open timeout")), 3000);
    ws.binaryType = "arraybuffer";
    ws.addEventListener("open", () => {
      clearTimeout(timer);
      ws.send(JSON.stringify({ type: "hb" }));
      resolve(ws);
    });
    ws.addEventListener("error", () => {
      clearTimeout(timer);
      reject(new Error("websocket error"));
    });
  });
}

const before = stoppedCount();
let open = null;

for (let i = 0; i < cycles; i++) {
  const hold = 50 + ((i * 37) % 451);
  const ws = await openWs();
  if (i % 4 === 3 && open && open.readyState === 1) {
    open.send(JSON.stringify({ type: "bye" }));
    open.close();
  }
  open = ws;
  await sleep(hold);
  if (i % 5 === 0) await health("cycle " + i);
  if (i % 3 !== 2) {
    ws.send(JSON.stringify({ type: "bye" }));
    ws.close();
    open = null;
  }
  await sleep(20);
}

if (open && open.readyState === 1) {
  open.send(JSON.stringify({ type: "bye" }));
  open.close();
}
await sleep(400);
await health("after stress");

const stopped = stoppedCount() - before;
if (stopped < cycles) fail("media pipeline stopped " + stopped + " times, expected at least " + cycles);

function stampMs(line) {
  const m = line.match(/^(\d\d):(\d\d):(\d\d)\.(\d+)/);
  if (!m) return null;
  return ((Number(m[1]) * 60 + Number(m[2])) * 60 + Number(m[3])) * 1000 + Number(m[4]);
}

const lines = fs.readFileSync(logPath, "utf8").split("\n");
let pending = null;
let maxStopMs = 0;
let timed = 0;
for (const line of lines) {
  const ms = stampMs(line);
  if (ms == null) continue;
  if (line.includes("session teardown:")) pending = ms;
  else if (pending != null && line.includes("media pipeline stopped")) {
    const dt = ms - pending;
    if (dt > maxStopMs) maxStopMs = dt;
    timed++;
    pending = null;
  }
}
if (timed < cycles) fail("timed only " + timed + " teardowns");
if (maxStopMs > 400) fail("teardown took " + maxStopMs + " ms, HTTP must stay responsive");
console.log("OK reconnect stress", { cycles, stopped, maxStopMs, holdMs: "50-500" });
