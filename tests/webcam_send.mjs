import fs from "node:fs";
import { setTimeout as sleep } from "node:timers/promises";

const url = process.env.BOXCAST_WS || "ws://127.0.0.1:18082/ws";
const jpegPath = process.env.BOXCAST_JPEG || "/tmp/boxcast_cam.jpg";
const jpeg = fs.readFileSync(jpegPath);

function fail(msg) {
  console.error("FAIL:", msg);
  process.exit(1);
}

const ws = new WebSocket(url);
ws.binaryType = "arraybuffer";
await new Promise((resolve, reject) => {
  ws.addEventListener("open", resolve);
  ws.addEventListener("error", () => reject(new Error("websocket error")));
});
ws.send(JSON.stringify({ type: "hb" }));
ws.send(JSON.stringify({ type: "cam", on: true }));
const packet = new Uint8Array(1 + jpeg.length);
packet[0] = 2;
packet.set(jpeg, 1);
ws.send(packet);
await sleep(400);
if (ws.readyState !== 1) fail("session dropped after webcam frame");
ws.send(JSON.stringify({ type: "cam", on: false }));
await sleep(200);
if (ws.readyState !== 1) fail("session dropped after camera off");
ws.close();
console.log("OK webcam frame accepted", jpeg.length);
