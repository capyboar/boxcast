import { chromium } from "playwright";
import fs from "node:fs";
import { execFileSync } from "node:child_process";
import { setTimeout as sleep } from "node:timers/promises";

const base = process.env.BOXCAST_URL || "http://127.0.0.1:18080";
const probePath = process.env.BOXCAST_PROBE || "/tmp/boxcast_probe.json";
const pid = Number(process.env.BOXCAST_PID || "0");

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

function rssKb() {
  if (!pid) return 0;
  const text = fs.readFileSync(`/proc/${pid}/status`, "utf8");
  const m = text.match(/VmRSS:\s+(\d+)/);
  return m ? Number(m[1]) : 0;
}

function cpuTicks() {
  if (!pid) return 0;
  const parts = fs.readFileSync(`/proc/${pid}/stat`, "utf8").split(" ");
  return Number(parts[13]) + Number(parts[14]);
}

async function waitFor(fn, ms, label) {
  const t0 = Date.now();
  while (Date.now() - t0 < ms) {
    const v = await fn();
    if (v) return v;
    await sleep(100);
  }
  fail("timeout waiting for " + label);
}

const baselineRss = rssKb();
console.log("baseline RSS kB", baselineRss);

const browser = await chromium.launch({
  executablePath: process.env.CHROME || "/usr/bin/google-chrome",
  headless: true,
  args: [
    "--autoplay-policy=no-user-gesture-required",
    "--use-fake-ui-for-media-stream",
    "--use-fake-device-for-media-stream",
    "--ignore-certificate-errors",
  ],
});

const context = await browser.newContext({ ignoreHTTPSErrors: true });
const page = await context.newPage();
const rxTiles = [];
const rx = { audio: 0 };
const tx = { mic: 0, cam: 0 };

function jpegChroma(buf) {
  let i = 2;
  while (i + 9 < buf.length) {
    if (buf[i] !== 0xff) {
      i++;
      continue;
    }
    const marker = buf[i + 1];
    if (marker === 0xd8 || marker === 0xd9 || marker === 0x01 || (marker >= 0xd0 && marker <= 0xd7)) {
      i += 2;
      continue;
    }
    const len = (buf[i + 2] << 8) | buf[i + 3];
    if (marker === 0xc0 || marker === 0xc2) {
      const ySamp = buf[i + 11];
      return ySamp === 0x22 ? "420" : "444";
    }
    if (len < 2) break;
    i += 2 + len;
  }
  return "unknown";
}

function watch(p) {
p.on("websocket", (ws) => {
  ws.on("framesent", (ev) => {
    const buf = ev.payload;
    if (!Buffer.isBuffer(buf) || buf.length < 4) return;
    if (buf.toString("latin1", 0, 4) === "MIC0") tx.mic++;
    else if (buf[0] === 2) tx.cam++;
  });
  ws.on("framereceived", (ev) => {
    let buf = ev.payload;
    if (typeof buf === "string") buf = Buffer.from(buf, "binary");
    if (buf && buf.length >= 4 && buf.toString("latin1", 0, 4) === "AUD0") {
      rx.audio++;
      return;
    }
    if (!buf || buf.length < 12 || buf[0] !== 1) return;
    rxTiles.push({
      x: buf.readUInt16LE(2),
      y: buf.readUInt16LE(4),
      w: buf.readUInt16LE(6),
      h: buf.readUInt16LE(8),
      samp: jpegChroma(buf.subarray(10)),
      t: Date.now(),
    });
  });
});
}
watch(page);

function sample(p, x, y) {
  return p.evaluate(([sx, sy]) => {
    const c = document.getElementById("screen");
    const d = c.getContext("2d").getImageData(sx, sy, 1, 1).data;
    return { r: d[0], g: d[1], b: d[2], width: c.width, height: c.height };
  }, [x, y]);
}

const resp = await page.goto(base + "/", { waitUntil: "domcontentloaded" });
if (!resp || !resp.ok()) fail("frontend did not load");
const title = await page.title();
if (title !== "boxcast") fail("unexpected title " + title);
console.log("OK frontend load", resp.status());

const ui = await page.evaluate(() => {
  const buttons = [...document.querySelectorAll("#pill button")];
  const trap = getComputedStyle(document.getElementById("keyTrap"));
  return {
    buttons: buttons.map((b) => b.id),
    icons: buttons.every((b) => !!b.querySelector("svg")),
    camOn: document.getElementById("btnCam").classList.contains("on"),
    fontSize: trap.fontSize,
    opacity: trap.opacity,
  };
});
if (ui.buttons.join(",") !== "btnMic,btnCam" || !ui.icons) fail("unexpected controls: " + JSON.stringify(ui));
if (ui.camOn) fail("camera on by default");
if (ui.fontSize !== "16px" || ui.opacity !== "0") fail("hidden key trap styling wrong: " + JSON.stringify(ui));
console.log("OK controls and key trap");

const firstFrame = await waitFor(async () => {
  if (rxTiles.length < 8) return null;
  const px = await sample(page, 10, 10);
  return px.r >= 200 && px.g >= 200 && px.b >= 200 ? px : null;
}, 20000, "initial full-frame tiles");
if (firstFrame.width < 2 || firstFrame.height < 2) fail("canvas not sized");
console.log("OK initial frame", firstFrame);

await waitFor(() => rx.audio > 5, 10000, "websocket speaker audio frames");
console.log("OK websocket audio", rx.audio);

await sleep(500);
const before = rxTiles.length;
execFileSync(process.env.BOXCAST_PAINT || "./tests/x11_paint", ["200", "150", "64", "48", "0xff0000"]);
const dirty = await waitFor(async () => {
  const px = await sample(page, 220, 160);
  return rxTiles.length > before && px.r >= 180 && px.g <= 80 && px.b <= 80 ? px : null;
}, 8000, "dirty-rect tile update");
const smallTiles = rxTiles.slice(before);
if (smallTiles.length < 1 || smallTiles.length > 2) fail("small update sent too many tiles: " + smallTiles.length);
if (smallTiles.some((tile) => tile.samp !== "444")) fail("small update was not crisp 4:4:4: " + JSON.stringify(smallTiles));
console.log("OK small update stayed crisp", { dirty, count: smallTiles.length });

const motionStart = Date.now();
execFileSync(process.env.BOXCAST_PAINT || "./tests/x11_paint", ["40", "40", "700", "420", "0x2244aa"]);
await waitFor(() => rxTiles.some((tile) => tile.t >= motionStart && tile.samp === "420"), 5000, "motion 4:2:0 tiles");
const motionTiles = rxTiles.filter((tile) => tile.t >= motionStart && tile.samp === "420");
await waitFor(() => rxTiles.some((tile) => tile.t >= motionStart + 180 && tile.samp === "444"), 4000, "settled 4:4:4 sharpen pass");
const sharpenTiles = rxTiles.filter((tile) => tile.t >= motionStart + 180 && tile.samp === "444");
console.log("OK motion quality and sharpen", { motion: motionTiles.length, sharpen: sharpenTiles.length });

await sleep(1500);
const ticks0 = cpuTicks();
await sleep(2000);
const idleDelta = cpuTicks() - ticks0;
console.log("static connected CPU ticks/2s", idleDelta);
if (idleDelta > 40) fail("idle CPU too high while screen is static: " + idleDelta);

await page.mouse.click(120, 80);
await waitFor(() => {
  const p = readProbe();
  return p && p.clicks >= 1 && Math.abs(p.x - 120) <= 2 && Math.abs(p.y - 80) <= 2;
}, 5000, "mouse click on X11");
console.log("OK mouse", readProbe());

await page.mouse.wheel(0, 120);
await waitFor(() => readProbe()?.scrolls >= 1, 5000, "scroll on X11");
console.log("OK scroll", readProbe());

await page.keyboard.press("a");
await waitFor(() => readProbe()?.key === "a", 5000, "keyboard on X11");
await page.keyboard.press("Escape");
await waitFor(() => readProbe()?.key === "Escape", 5000, "Escape on X11");
console.log("OK keyboard", readProbe());

const clicksBefore = readProbe().clicks;
await page.click("#btnCam");
await waitFor(() => tx.cam >= 2, 8000, "camera jpeg frames");
if (!(await page.$eval("#btnCam", (b) => b.classList.contains("on")))) fail("camera did not start");
await page.click("#btnCam");
if (await page.$eval("#btnCam", (b) => b.classList.contains("on"))) fail("camera did not stop");
console.log("OK camera toggle", tx.cam);

await page.click("#btnMic");
await waitFor(() => tx.mic >= 2, 8000, "microphone PCM frames");
await page.click("#btnMic");
if (await page.$eval("#btnMic", (b) => b.classList.contains("on"))) fail("microphone did not stop");
console.log("OK microphone toggle", tx.mic);
if (readProbe().clicks !== clicksBefore) fail("control click leaked to X11");

const page2 = await context.newPage();
const seen = rxTiles.length;
watch(page2);
await page2.goto(base + "/", { waitUntil: "domcontentloaded" });
await waitFor(() => rxTiles.length > seen, 20000, "replacement session tiles");
await sleep(500);
console.log("OK single-session replacement");

await page.close();
await page2.close();
await sleep(1500);
const afterRss = rssKb();
console.log("RSS after disconnect kB", afterRss, "baseline", baselineRss);
if (baselineRss && afterRss > baselineRss + 40960) fail("RSS did not return near baseline: " + afterRss + " vs " + baselineRss);

await browser.close();
console.log("ALL CHECKS PASSED");
