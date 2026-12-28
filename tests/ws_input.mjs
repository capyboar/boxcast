import { setTimeout as sleep } from "node:timers/promises";
import fs from "node:fs";

const url = process.env.BOXCAST_WS || "ws://127.0.0.1:18080/ws";
const probePath = process.env.BOXCAST_PROBE || "/tmp/boxcast_probe.json";

function fail(msg) {
  console.error("FAIL:", msg);
  process.exit(1);
}

function readProbe() {
  try {
    return JSON.parse(fs.readFileSync(probePath, "utf8"));
  } catch {
    return null;
  }
}

async function waitFor(fn, ms, label) {
  const t0 = Date.now();
  while (Date.now() - t0 < ms) {
    const v = fn();
    if (v) return v;
    await sleep(50);
  }
  fail("timeout waiting for " + label);
}

const ws = new WebSocket(url);
ws.binaryType = "arraybuffer";
let tiles = 0;
let audio = 0;
await new Promise((resolve, reject) => {
  ws.addEventListener("open", resolve);
  ws.addEventListener("error", () => reject(new Error("websocket error")));
});
ws.addEventListener("message", (ev) => {
  if (ev.data instanceof ArrayBuffer) {
    const buf = new Uint8Array(ev.data);
    if (buf.length >= 4 && buf[0] === 0x41 && buf[1] === 0x55 && buf[2] === 0x44 && buf[3] === 0x30) audio++;
    else if (buf[0] === 1) tiles++;
  }
});

const hb = setInterval(() => {
  if (ws.readyState === 1) ws.send(JSON.stringify({ t: "hb" }));
}, 400);
ws.send(JSON.stringify({ t: "hb" }));

await waitFor(() => tiles > 0 && audio > 0, 8000, "websocket video tiles and speaker audio");
if (ws.readyState !== 1) fail("websocket closed before input");

const before = readProbe() || { clicks: 0 };
ws.send(JSON.stringify({ t: "m", x: 140, y: 90 }));
ws.send(JSON.stringify({ t: "d", b: 1, x: 140, y: 90 }));
ws.send(JSON.stringify({ t: "u", b: 1, x: 140, y: 90 }));
const clicked = await waitFor(() => {
  const p = readProbe();
  if (p && p.clicks > (before.clicks || 0) && Math.abs(p.x - 140) <= 2 && Math.abs(p.y - 90) <= 2)
    return p;
  return null;
}, 5000, "mouse click over websocket");

ws.send(JSON.stringify({ t: "k", key: "b", code: "KeyB", down: true }));
ws.send(JSON.stringify({ t: "k", key: "b", code: "KeyB", down: false }));
const keyed = await waitFor(() => {
  const p = readProbe();
  return p && p.key === "b" ? p : null;
}, 5000, "keyboard over websocket");

if (clicked.button !== 1) fail("websocket click used unexpected button: " + clicked.button);
console.log("OK websocket input", {
  tiles,
  audio,
  x: clicked.x,
  y: clicked.y,
  clicks: clicked.clicks,
  key: keyed.key,
});

clearInterval(hb);
ws.send(JSON.stringify({ type: "bye", reason: "ws-input-test" }));
ws.close();
await sleep(200);
