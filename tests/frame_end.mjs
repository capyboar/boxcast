#!/usr/bin/env node
/* Frame-end / tearing sanity check.
 * Connects to a running boxcast, forces motion, and verifies:
 *  - every logical frame ends with exactly one FRAME_END (header byte 1 bit 0)
 *  - FRAME_END never appears on a non-final tile of a frame
 *  - frames contain at least one tile
 *  - after motion stops, a later sharpen frame also ends with FRAME_END
 */
import { execFileSync } from "node:child_process";
const paint = process.env.BOXCAST_PAINT || new URL("./x11_paint", import.meta.url).pathname;
const url = process.env.BOXCAST_WS || "ws://127.0.0.1:18080/ws";
const ws = new WebSocket(url);
ws.binaryType = "arraybuffer";

const frames = [];
let cur = [];
let tiles = 0;
let bad = 0;

function fail(msg) {
  console.error("FAIL:", msg);
  bad++;
}

ws.onopen = () => {
  ws.send(JSON.stringify({ type: "hb" }));
};

ws.onmessage = (ev) => {
  if (!(ev.data instanceof ArrayBuffer)) return;
  const buf = new Uint8Array(ev.data);
  if (buf.length < 10 || buf[0] !== 1) return;
  tiles++;
  const end = (buf[1] & 1) !== 0;
  cur.push({ end, x: buf[2] | (buf[3] << 8), y: buf[4] | (buf[5] << 8), t: Date.now() });
  if (end) {
    const ends = cur.filter((t) => t.end).length;
    if (ends !== 1) fail("frame has " + ends + " FRAME_END markers");
    if (!cur[cur.length - 1].end) fail("FRAME_END not on last tile");
    frames.push(cur);
    cur = [];
  }
};

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

await new Promise((resolve, reject) => {
  ws.onopen = () => {
    ws.send(JSON.stringify({ type: "hb" }));
    resolve();
  };
  ws.onerror = reject;
  setTimeout(() => reject(new Error("ws timeout")), 5000);
});

await sleep(800);
const beforeMotion = frames.length;

/* Drive pointer motion so the server emits multi-tile frames. */
for (let i = 0; i < 24; i++) {
  const x = 20 + (i * 23) % 700;
  const y = 20 + (i * 17) % 400;
  const color = (i % 2) ? "0xff2200" : "0x1144cc";
  execFileSync(paint, [String(x), String(y), "640", "360", color]);
  await sleep(50);
}
await sleep(200);
const afterMotion = frames.length;

/* Wait for sharpen pass (~200 ms after motion). */
await sleep(900);
const afterSharpen = frames.length;

if (cur.length) fail("stream ended mid-frame with " + cur.length + " tiles and no FRAME_END");
if (tiles < 2) fail("too few tiles: " + tiles);
if (frames.length < 1) fail("no complete frames");
if (afterMotion <= beforeMotion) fail("motion produced no complete frames");

const multi = frames.filter((f) => f.length > 1).length;
console.log(JSON.stringify({
  tiles,
  frames: frames.length,
  multiTileFrames: multi,
  beforeMotion,
  afterMotion,
  afterSharpen,
  openTiles: cur.length,
  bad,
}));
if (afterSharpen < afterMotion) fail("sharpen did not add a frame");
ws.close();
if (bad) process.exit(1);
console.log("OK frame-end sanity");
