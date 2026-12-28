import { setTimeout as sleep } from "node:timers/promises";
import { spawn } from "node:child_process";

const base = process.env.BOXCAST_URL || "http://127.0.0.1:18080";
const wsUrl = process.env.BOXCAST_WS || "ws://127.0.0.1:18080/ws";
const micSink = process.env.BOXCAST_MIC_SINK || "boxcast_mic";

function fail(msg) {
  console.error("FAIL:", msg);
  process.exit(1);
}

function micFrame(sample) {
  const packet = new Uint8Array(4 + 960 * 2);
  packet[0] = 0x4d;
  packet[1] = 0x49;
  packet[2] = 0x43;
  packet[3] = 0x30;
  const view = new DataView(packet.buffer);
  for (let i = 0; i < 960; i++) view.setInt16(4 + i * 2, sample, true);
  return packet;
}

async function health() {
  const ac = new AbortController();
  const timer = setTimeout(() => ac.abort(), 500);
  const t0 = Date.now();
  try {
    const res = await fetch(base + "/", { signal: ac.signal });
    if (!res.ok) fail("HTTP " + res.status);
    const dt = Date.now() - t0;
    if (dt > 500) fail("HTTP health took " + dt + " ms");
  } catch (err) {
    fail("HTTP health check hung: " + err.message);
  } finally {
    clearTimeout(timer);
  }
}

function startMonitor() {
  const proc = spawn("parec", [
    "--device", micSink + ".monitor",
    "--rate", "48000",
    "--channels", "1",
    "--format", "s16le",
    "--raw",
  ], { stdio: ["ignore", "pipe", "pipe"] });
  const chunks = [];
  proc.stdout.on("data", (chunk) => chunks.push(chunk));
  proc.stderr.on("data", () => {});
  proc.on("error", (err) => fail("parec failed: " + err.message));
  return {
    proc,
    peak() {
      const buf = Buffer.concat(chunks);
      let peak = 0;
      for (let i = 0; i + 1 < buf.length; i += 2) {
        const s = Math.abs(buf.readInt16LE(i));
        if (s > peak) peak = s;
      }
      return peak;
    },
    reset() {
      chunks.length = 0;
    },
    stop() {
      proc.kill("SIGTERM");
    },
  };
}

const monitor = startMonitor();
await sleep(150);

let audio = 0;
for (let i = 0; i < 8; i++) {
  const ws = new WebSocket(wsUrl);
  ws.binaryType = "arraybuffer";
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error("open timeout")), 3000);
    ws.addEventListener("open", () => {
      clearTimeout(timer);
      resolve();
    });
    ws.addEventListener("error", () => reject(new Error("websocket error")));
  });
  ws.addEventListener("message", (ev) => {
    if (!(ev.data instanceof ArrayBuffer)) return;
    const buf = new Uint8Array(ev.data);
    if (buf.length >= 4 && buf[0] === 0x41 && buf[1] === 0x55 && buf[2] === 0x44 && buf[3] === 0x30)
      audio++;
  });
  ws.send(JSON.stringify({ type: "hb" }));
  ws.send(JSON.stringify({ type: "mic", on: true }));
  ws.send(JSON.stringify({ t: "mic", on: true }));
  const frame = micFrame(12000);
  for (let n = 0; n < 6; n++) {
    if (ws.readyState === 1) ws.send(frame);
    await sleep(20);
  }
  await health();
  if (i === 0) {
    const deadline = Date.now() + 3000;
    let peak = 0;
    while (Date.now() < deadline) {
      peak = monitor.peak();
      if (peak >= 2000) break;
      if (ws.readyState === 1) ws.send(frame);
      await sleep(40);
    }
    if (peak < 2000) fail("mic PCM did not reach Pulse sink, peak " + peak);
    monitor.reset();
  }
  ws.send(JSON.stringify({ type: "mic", on: false }));
  ws.send(JSON.stringify({ t: "mic", on: false }));
  await sleep(250);
  monitor.reset();
  for (let n = 0; n < 8; n++) {
    if (ws.readyState === 1) ws.send(micFrame(12000));
    await sleep(20);
  }
  await sleep(300);
  if (i === 0) {
    const peak = monitor.peak();
    if (peak > 1500) fail("mic off still wrote Pulse audio, peak " + peak);
  }
  if (i % 2 === 0) ws.send(JSON.stringify({ type: "bye" }));
  ws.close();
  await sleep(40 + i * 15);
  await health();
}

monitor.stop();
if (audio < 4) fail("expected speaker AUD0 frames, got " + audio);
console.log("OK websocket audio and mic frames", { audio, cycles: 8 });
