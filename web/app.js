(() => {
  document.documentElement.classList.toggle("standalone", Boolean(window.navigator.standalone || (window.matchMedia && window.matchMedia("(display-mode: standalone)").matches)));
  const screen = document.getElementById("screen");
  const ctx = screen.getContext("2d", { alpha: false });
  /* Offscreen backbuffer: tiles of a frame are composited here, then the whole
     frame is presented to the visible canvas in one requestAnimationFrame. */
  const back = document.createElement("canvas");
  const backCtx = back.getContext("2d", { alpha: false });
  const overlay = document.getElementById("overlay");
  const pill = document.getElementById("pill");
  const btnMic = document.getElementById("btnMic");
  const btnCam = document.getElementById("btnCam");
  const keyTrap = document.getElementById("keyTrap");
  const surface = screen;

  const state = {
    ws: null,
    deskW: 1280,
    deskH: 720,
    connected: false,
    micStream: null,
    camStream: null,
    camTimer: 0,
    camBusy: false,
    camFrames: 0,
    camGen: 0,
    camVideo: null,
    closedByUser: false,
    reconnectTimer: 0,
    reconnectDelay: 400,
    lastClip: "",
    pointers: new Map(),
    pinch: null,
    longPressTimer: 0,
    longPressFired: false,
    heartbeat: 0,
    tilesDrawn: 0,
    audioFrames: 0,
    audioCtx: null,
    nextAudioTime: 0,
    micNode: null,
    micCtx: null,
    micPending: [],
    micOpening: false,
    micGen: 0,
    micSource: null,
    micMute: null,
    micWorkletFailed: false,
  };

  function setStatus(text) {
    overlay.textContent = text;
  }

  function showOverlay(text) {
    setStatus(text);
    overlay.hidden = false;
  }

  let overlayTimer = 0;
  function hideOverlay() {
    if (overlayTimer) { clearTimeout(overlayTimer); overlayTimer = 0; }
    overlay.hidden = true;
  }

  function flashOverlay(text, ms) {
    if (overlayTimer) { clearTimeout(overlayTimer); overlayTimer = 0; }
    showOverlay(text);
    overlayTimer = setTimeout(() => {
      overlayTimer = 0;
      if (state.ws) hideOverlay();
    }, ms || 1200);
  }

  function setControls(visible) {
    pill.hidden = !visible;
  }

  function isolateControl(el) {
    ["pointerdown", "pointerup", "pointercancel", "mousedown", "mouseup", "touchstart", "touchend", "click"].forEach((type) => {
      el.addEventListener(type, (ev) => {
        ev.stopPropagation();
      });
    });
  }

  function socketBusy() {
    return !!(state.ws && (state.ws.readyState === 0 || state.ws.readyState === 1));
  }

  function scheduleReconnect() {
    if (state.closedByUser || document.hidden || state.reconnectTimer) return;
    showOverlay("Reconnecting…");
    state.reconnectTimer = setTimeout(() => {
      state.reconnectTimer = 0;
      if (!state.closedByUser && !document.hidden && !socketBusy()) {
        connect();
      }
    }, state.reconnectDelay);
    state.reconnectDelay = Math.min(state.reconnectDelay * 2, 4000);
  }

  function wsUrl() {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    return proto + "//" + location.host + "/ws";
  }

  function sendWs(obj) {
    if (state.ws && state.ws.readyState === 1) {
      state.ws.send(JSON.stringify(obj));
    }
  }

  function applyClip(msg) {
    if (!msg || msg.t !== "clip" || typeof msg.s !== "string") return;
    state.lastClip = msg.s;
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(msg.s).catch(() => {});
    }
  }

  function mapPoint(clientX, clientY) {
    const rect = screen.getBoundingClientRect();
    const vw = screen.width || state.deskW;
    const vh = screen.height || state.deskH;
    const scale = Math.min(rect.width / vw, rect.height / vh);
    const dw = vw * scale;
    const dh = vh * scale;
    const ox = rect.left + (rect.width - dw) / 2;
    const oy = rect.top + (rect.height - dh) / 2;
    let x = Math.round((clientX - ox) / scale);
    let y = Math.round((clientY - oy) / scale);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= vw) x = vw - 1;
    if (y >= vh) y = vh - 1;
    return { x, y, inside: clientX >= ox && clientX <= ox + dw && clientY >= oy && clientY <= oy + dh };
  }

  function sizeCanvas(w, h) {
    state.deskW = w || state.deskW;
    state.deskH = h || state.deskH;
    if (screen.width !== state.deskW || screen.height !== state.deskH) {
      screen.width = state.deskW;
      screen.height = state.deskH;
    }
  }

  /* Frame assembly. Server sets byte 1 bit 0 (FRAME_END) on the last tile of each
     frame. Tiles decode in parallel; a frame is committed only once FRAME_END has
     arrived and every tile of that frame has decoded. Committed frames are painted
     onto the backbuffer in order and shown atomically on the next animation frame. */
  const frames = {
    open: null,
    done: [],
    nextSeq: 1,
    presentSeq: 1,
    raf: 0,
  };

  function newFrame() {
    return { seq: frames.nextSeq++, tiles: [], left: 0, ended: false };
  }

  function resetFrames() {
    frames.open = null;
    frames.done = [];
    frames.nextSeq = 1;
    frames.presentSeq = 1;
    if (frames.raf) {
      cancelAnimationFrame(frames.raf);
      frames.raf = 0;
    }
  }

  function syncBackbuffer() {
    if (back.width !== screen.width || back.height !== screen.height) {
      back.width = screen.width;
      back.height = screen.height;
    }
  }

  function presentFrames() {
    frames.raf = 0;
    frames.done.sort((a, b) => a.seq - b.seq);
    let painted = false;
    while (frames.done.length && frames.done[0].seq === frames.presentSeq) {
      const f = frames.done.shift();
      frames.presentSeq += 1;
      syncBackbuffer();
      for (const t of f.tiles) {
        if (!t.bmp) continue;
        backCtx.drawImage(t.bmp, t.x, t.y, t.w, t.h);
        t.bmp.close();
        t.bmp = null;
        state.tilesDrawn += 1;
      }
      painted = true;
    }
    if (painted) {
      syncBackbuffer();
      ctx.drawImage(back, 0, 0);
    }
    if (frames.done.length) schedulePresent();
  }

  function schedulePresent() {
    if (!frames.raf) frames.raf = requestAnimationFrame(presentFrames);
  }

  function maybeCommit(f) {
    if (!f.ended || f.left > 0 || f.committed) return;
    f.committed = true;
    frames.done.push(f);
    schedulePresent();
  }

  function queueTile(buf) {
    if (!buf || buf.byteLength < 10) return;
    const view = new DataView(buf);
    if (view.getUint8(0) !== 1) return;
    if (!frames.open) frames.open = newFrame();
    const f = frames.open;
    const tile = {
      x: view.getUint16(2, true),
      y: view.getUint16(4, true),
      w: view.getUint16(6, true),
      h: view.getUint16(8, true),
      bmp: null,
    };
    f.tiles.push(tile);
    f.left += 1;
    const end = (view.getUint8(1) & 1) !== 0;
    const jpeg = buf.slice(10);
    createImageBitmap(new Blob([jpeg], { type: "image/jpeg" })).then((bmp) => {
      tile.bmp = bmp;
    }).catch(() => {}).then(() => {
      f.left -= 1;
      maybeCommit(f);
    });
    if (end) {
      f.ended = true;
      frames.open = null;
      maybeCommit(f);
    }
  }

  function audioContext() {
    const Ctx = window.AudioContext || window.webkitAudioContext;
    if (!Ctx) return null;
    if (!state.audioCtx) {
      state.audioCtx = new Ctx();
      state.nextAudioTime = 0;
    }
    return state.audioCtx;
  }

  function withTimeout(promise, ms) {
    return Promise.race([
      Promise.resolve(promise),
      new Promise((resolve) => setTimeout(() => resolve("timeout"), ms)),
    ]);
  }

  /* Speaker playback is pure WebAudio (AUD0). Resume the context without awaiting it. */
  function unlockAudio() {
    const ctx = audioContext();
    if (ctx && ctx.state !== "running") {
      try {
        const p = ctx.resume();
        if (p && p.catch) p.catch(() => {});
      } catch (_) {}
    }
  }

  /* Safari/iPadOS only allows audio playback to start inside a user gesture.
     Auto-connect happens without one, so retry on the first tap/key. */
  function unlockAudioOnGesture() {
    if (!state.ws) return;
    unlockAudio();
  }
  ["pointerdown", "touchend", "keydown"].forEach((type) => {
    window.addEventListener(type, unlockAudioOnGesture, { capture: true, passive: true });
  });

  /* Speaker PCM: "AUD0" + 48 kHz mono int16 little-endian samples. */
  function playSpeaker(buf) {
    if (!buf || buf.byteLength < 6 || ((buf.byteLength - 4) & 1)) return;
    const ctx = audioContext();
    /* While the AudioContext is suspended/interrupted (e.g. back from
       background before the first tap), drop packets instead of scheduling them,
       so stale audio cannot burst out once playback resumes. */
    if (!ctx || ctx.state !== "running") {
      state.nextAudioTime = 0;
      return;
    }
    const pcm = new Int16Array(buf, 4, (buf.byteLength - 4) >> 1);
    if (!pcm.length) return;
    const audio = ctx.createBuffer(1, pcm.length, 48000);
    const channel = audio.getChannelData(0);
    for (let i = 0; i < pcm.length; i++) channel[i] = pcm[i] / 32768;
    const src = ctx.createBufferSource();
    src.buffer = audio;
    src.connect(ctx.destination);
    const now = ctx.currentTime;
    if (state.nextAudioTime < now + 0.04) state.nextAudioTime = now + 0.06;
    if (state.nextAudioTime > now + 0.25) state.nextAudioTime = now + 0.06;
    src.start(state.nextAudioTime);
    state.nextAudioTime += audio.duration;
    state.audioFrames += 1;
  }

  function magicOf(buf) {
    if (!buf || buf.byteLength < 4) return "";
    const b = new Uint8Array(buf, 0, 4);
    return String.fromCharCode(b[0], b[1], b[2], b[3]);
  }

  function sessionLive() {
    return !!(state.ws && state.ws.readyState === 1);
  }

  function lockViewport() {
    window.scrollTo(0, 0);
    document.documentElement.scrollTop = 0;
    document.body.scrollTop = 0;
  }

  /* iPadOS Safari only routes hardware-keyboard events to a page while an
     editable element holds focus, so keep the invisible #keyTrap focused. */
  function focusKeyTrap() {
    if (!keyTrap) return;
    if (document.activeElement !== keyTrap) {
      try {
        keyTrap.focus({ preventScroll: true });
      } catch (_) {
        try { keyTrap.focus(); } catch (_) {}
      }
    }
    lockViewport();
  }

  function clearSelection() {
    try {
      const sel = window.getSelection && window.getSelection();
      if (sel && sel.rangeCount) sel.removeAllRanges();
    } catch (_) {}
  }

  function sendKey(key, code, down) {
    sendWs({ t: "k", key, code: code || "", down });
  }

  function tapKey(key, code) {
    sendKey(key, code, true);
    sendKey(key, code, false);
  }

  function sendCtrlCombo(letter) {
    const upper = letter.toUpperCase();
    sendKey("Control", "ControlLeft", true);
    sendKey(letter, "Key" + upper, true);
    sendKey(letter, "Key" + upper, false);
    sendKey("Control", "ControlLeft", false);
  }


  function dropLocal() {
    /* Abort any camera getUserMedia()/video.play() still in flight. */
    state.camGen += 1;
    if (state.heartbeat) {
      clearInterval(state.heartbeat);
      state.heartbeat = 0;
    }
    stopMicCapture();
    if (state.ws) {
      const ws = state.ws;
      state.ws = null;
      try { ws.close(); } catch (_) {}
    }
    if (state.micStream) {
      state.micStream.getTracks().forEach((t) => t.stop());
      state.micStream = null;
      btnMic.classList.remove("on");
    }
    stopCamera(false);
    state.connected = false;
    resetFrames();
    setControls(false);
  }

  function disconnect(reason) {
    state.closedByUser = true;
    if (state.reconnectTimer) {
      clearTimeout(state.reconnectTimer);
      state.reconnectTimer = 0;
    }
    sendWs({ type: "bye", reason: reason || "client" });
    dropLocal();
    showOverlay("Disconnected");
  }

  function connect() {
    state.closedByUser = false;
    if (state.reconnectTimer) {
      clearTimeout(state.reconnectTimer);
      state.reconnectTimer = 0;
    }
    sendWs({ type: "bye", reason: "reconnect" });
    dropLocal();
    showOverlay("Connecting…");
    unlockAudio();
    state.tilesDrawn = 0;
    state.audioFrames = 0;
    state.nextAudioTime = 0;
    const ws = new WebSocket(wsUrl());
    state.ws = ws;
    ws.binaryType = "arraybuffer";
    ws.onopen = () => {
      focusKeyTrap();
      state.reconnectDelay = 400;
      sendWs({ type: "hb" });
      sendWs({ type: "vis", hidden: document.hidden });
      state.heartbeat = setInterval(() => {
        sendWs({ type: "hb" });
      }, 2000);
    };
    ws.onmessage = async (ev) => {
      if (ev.data instanceof ArrayBuffer) {
        const buf = ev.data;
        if (magicOf(buf) === "AUD0") {
          playSpeaker(buf);
          return;
        }
        queueTile(buf);
        return;
      }
      let msg;
      try { msg = JSON.parse(ev.data); } catch (_) { return; }
      if (msg.t === "clip") {
        applyClip(msg);
        return;
      }
      if (msg.type === "screen") {
        sizeCanvas(msg.width, msg.height);
        state.connected = true;
        setControls(true);
        hideOverlay();
        focusKeyTrap();
      }
    };
    ws.onclose = () => {
      if (state.ws !== ws) return;
      state.ws = null;
      dropLocal();
      if (!state.closedByUser) scheduleReconnect();
      else showOverlay("Disconnected");
    };
    ws.onerror = () => showOverlay("Connection failed");
  }

  function sendPointer(kind, ev, button) {
    const p = mapPoint(ev.clientX, ev.clientY);
    if (!p.inside && kind === "m") return;
    sendWs({ t: kind, x: p.x, y: p.y, b: button || 1 });
  }

  function pointerButton(ev) {
    if (ev.button === 2) return 3;
    if (ev.button === 1) return 2;
    return 1;
  }

  surface.addEventListener("pointerdown", (ev) => {
    clearSelection();
    focusKeyTrap();
    surface.setPointerCapture(ev.pointerId);
    const btn = pointerButton(ev);
    state.pointers.set(ev.pointerId, {
      x: ev.clientX,
      y: ev.clientY,
      sx: ev.clientX,
      sy: ev.clientY,
      btn,
      t: Date.now(),
    });
    state.longPressFired = false;
    clearTimeout(state.longPressTimer);
    if (state.pointers.size === 1) {
      sendPointer("m", ev, btn);
      sendPointer("d", ev, btn);
      /* Long-press right-click only for stationary touch; never fire on mouse/trackpad or drags. */
      if (ev.pointerType === "touch") {
        state.longPressTimer = setTimeout(() => {
          state.longPressFired = true;
          sendPointer("u", ev, 1);
          sendPointer("d", ev, 3);
        }, 550);
      }
    } else if (state.pointers.size === 2) {
      clearTimeout(state.longPressTimer);
      sendPointer("u", ev, 1);
      const pts = [...state.pointers.values()];
      state.pinch = {
        x: (pts[0].x + pts[1].x) / 2,
        y: (pts[0].y + pts[1].y) / 2,
      };
    }
    ev.preventDefault();
  });

  surface.addEventListener("pointermove", (ev) => {
    const rec = state.pointers.get(ev.pointerId);
    if (!rec && ev.pointerType !== "mouse") return;
    if (rec) {
      if (Math.hypot(ev.clientX - rec.sx, ev.clientY - rec.sy) > 8) {
        clearTimeout(state.longPressTimer);
      }
      rec.x = ev.clientX;
      rec.y = ev.clientY;
      rec.t = Date.now();
    }
    if (state.pointers.size >= 2 && state.pinch) {
      const pts = [...state.pointers.values()];
      const x = (pts[0].x + pts[1].x) / 2;
      const y = (pts[0].y + pts[1].y) / 2;
      const dx = Math.round((x - state.pinch.x) / 12);
      const dy = Math.round((state.pinch.y - y) / 12);
      if (dx || dy) {
        sendWs({ t: "w", dx, dy });
        state.pinch = { x, y };
      }
    } else {
      sendPointer("m", ev, rec ? rec.btn : 1);
    }
    ev.preventDefault();
  });

  function endPointer(ev) {
    clearTimeout(state.longPressTimer);
    const rec = state.pointers.get(ev.pointerId);
    if (state.pointers.size >= 2) {
      state.pointers.delete(ev.pointerId);
      state.pinch = null;
      return;
    }
    if (state.longPressFired) {
      sendPointer("u", ev, 3);
    } else {
      sendPointer("u", ev, rec ? rec.btn : pointerButton(ev));
    }
    state.pointers.delete(ev.pointerId);
    ev.preventDefault();
  }
  surface.addEventListener("pointerup", endPointer);
  surface.addEventListener("pointercancel", endPointer);

  surface.addEventListener("wheel", (ev) => {
    const dy = ev.deltaY > 0 ? 1 : ev.deltaY < 0 ? -1 : 0;
    const dx = ev.deltaX > 0 ? 1 : ev.deltaX < 0 ? -1 : 0;
    if (dx || dy) sendWs({ t: "w", dx, dy });
    ev.preventDefault();
  }, { passive: false });

  surface.addEventListener("contextmenu", (ev) => ev.preventDefault());
  surface.addEventListener("mousedown", (ev) => {
    ev.preventDefault();
    clearSelection();
    focusKeyTrap();
  });
  /* WebKit starts a native selection / drag when the mouse is held and moved. */
  ["selectstart", "dragstart"].forEach((type) => {
    document.addEventListener(type, (ev) => {
      ev.preventDefault();
      clearSelection();
    });
  });
  document.addEventListener("selectionchange", () => {
    const sel = window.getSelection && window.getSelection();
    if (sel && sel.rangeCount && !sel.isCollapsed) clearSelection();
  });

  function isShortcut(ev) {
    if (!((ev.ctrlKey || ev.metaKey) && !ev.altKey)) return "";
    const m = /^Key([ACVX])$/.exec(ev.code || "");
    if (m) return m[1].toLowerCase();
    if (/^[acvxACVX]$/.test(ev.key || "")) return ev.key.toLowerCase();
    return "";
  }

  /* Physical US-QWERTY key from KeyboardEvent.code. With an IME active, iPadOS
     may report ev.key "Process" / "Unidentified" / "Dead", but ev.code still
     names the physical key. */
  const CODE_KEYS = {
    Space: " ", Minus: "-", Equal: "=", BracketLeft: "[", BracketRight: "]",
    Backslash: "\\", Semicolon: ";", Quote: "'", Backquote: "`", Comma: ",",
    Period: ".", Slash: "/",
    Enter: "Enter", NumpadEnter: "Enter", Backspace: "Backspace", Tab: "Tab",
    Escape: "Escape", Delete: "Delete", Insert: "Insert",
    ShiftLeft: "Shift", ShiftRight: "Shift", ControlLeft: "Control", ControlRight: "Control",
    AltLeft: "Alt", AltRight: "Alt", MetaLeft: "Meta", MetaRight: "Meta",
    ArrowUp: "ArrowUp", ArrowDown: "ArrowDown", ArrowLeft: "ArrowLeft", ArrowRight: "ArrowRight",
    Home: "Home", End: "End", PageUp: "PageUp", PageDown: "PageDown",
    CapsLock: "CapsLock",
  };
  const CODE_SHIFT = {
    Minus: "_", Equal: "+", BracketLeft: "{", BracketRight: "}",
    Backslash: "|", Semicolon: ":", Quote: "\"", Backquote: "~", Comma: "<",
    Period: ">", Slash: "?",
    Digit1: "!", Digit2: "@", Digit3: "#", Digit4: "$", Digit5: "%",
    Digit6: "^", Digit7: "&", Digit8: "*", Digit9: "(", Digit0: ")",
  };

  function codeToUsKey(code, shift) {
    if (!code) return null;
    let m = /^Key([A-Z])$/.exec(code);
    if (m) return shift ? m[1] : m[1].toLowerCase();
    m = /^Digit([0-9])$/.exec(code);
    if (m) return shift ? CODE_SHIFT[code] : m[1];
    m = /^Numpad([0-9])$/.exec(code);
    if (m) return m[1];
    m = /^F([1-9]|1[0-2])$/.exec(code);
    if (m) return code;
    if (Object.prototype.hasOwnProperty.call(CODE_KEYS, code)) {
      if (shift && Object.prototype.hasOwnProperty.call(CODE_SHIFT, code)) return CODE_SHIFT[code];
      return CODE_KEYS[code];
    }
    return null;
  }

  /* Direct key passthrough: every physical key goes to the remote X display as a
     raw US key, so any input method running on the host sees the keystrokes. */

  /* Anti-stuck-modifier guard: track held modifier keys, release all on blur/hide,
     reconcile against ev.*Key on every keydown, and suppress bare Meta (Cmd) on Apple
     devices so Cmd+Tab / Cmd+H never leaves X11 Super stuck (e.g. Super+D). */
  const isApple = /Mac|iPhone|iPad|iPod/i.test(navigator.platform || navigator.userAgent || "") ||
    (navigator.maxTouchPoints > 1 && /Mac/i.test(navigator.platform || ""));
  const heldMods = new Map(); /* code -> key */
  const MOD_FLAGS = {
    ShiftLeft: "shiftKey", ShiftRight: "shiftKey",
    ControlLeft: "ctrlKey", ControlRight: "ctrlKey",
    AltLeft: "altKey", AltRight: "altKey",
    MetaLeft: "metaKey", MetaRight: "metaKey",
  };

  function releaseAllModifiers() {
    if (!heldMods.size) return;
    for (const [code, key] of heldMods.entries()) {
      sendKey(key, code, false);
    }
    heldMods.clear();
  }

  function syncModifiers(ev) {
    for (const [code, key] of Array.from(heldMods.entries())) {
      const flag = MOD_FLAGS[code];
      if (flag && !ev[flag]) {
        sendKey(key, code, false);
        heldMods.delete(code);
      }
    }
  }

  function handleKey(ev, down) {
    if (!sessionLive()) return;
    if (ev.target && ev.target.closest && ev.target.closest("#pill")) return;

    const mapped = codeToUsKey(ev.code, !!ev.shiftKey);
    let key = mapped;
    if (key === null) {
      if (ev.key === "Dead" || ev.key === "Unidentified" || ev.key === "Process" || !ev.key) {
        ev.preventDefault();
        return;
      }
      key = ev.key;
    }
    const code = ev.code || "";

    const shortcut = down ? isShortcut(ev) : "";
    if (shortcut) {
      if (shortcut === "v" && navigator.clipboard && navigator.clipboard.readText) {
        navigator.clipboard.readText().then((text) => {
          if (text) sendWs({ t: "clip", s: text });
          sendCtrlCombo("v");
        }).catch(() => sendCtrlCombo("v"));
      } else {
        sendCtrlCombo(shortcut);
      }
      ev.preventDefault();
      return;
    }

    if (key === "Enter" && ev.shiftKey) {
      if (down) {
        sendKey("Shift", "ShiftLeft", true);
        sendKey("Enter", "Enter", true);
      } else {
        sendKey("Enter", "Enter", false);
        sendKey("Shift", "ShiftLeft", false);
      }
      ev.preventDefault();
      return;
    }

    /* The remote Shift key is forwarded as its own event (ShiftLeft/ShiftRight),
       and the backend derives the level from keysym + remote Shift state. Send the
       unshifted US base key so Shift is not applied twice (Shift+1 must give "!").
       codeToUsKey(..., shift) above is still used to recognise the physical key. */
    let outKey = key;
    if (mapped !== null && ev.shiftKey && !/^(Shift|Control|Alt|Meta)$/.test(key)) {
      const base = codeToUsKey(ev.code, false);
      if (base !== null) outKey = base;
    }
    if (isApple && (code === "MetaLeft" || code === "MetaRight" || outKey === "Meta")) {
      ev.preventDefault();
      return;
    }
    if (MOD_FLAGS[code]) {
      if (down) heldMods.set(code, outKey);
      else heldMods.delete(code);
    } else if (down) {
      syncModifiers(ev);
    }
    sendKey(outKey, code, down);
    ev.preventDefault();
  }

  window.addEventListener("keydown", (ev) => handleKey(ev, true), true);
  window.addEventListener("keyup", (ev) => handleKey(ev, false), true);
  window.addEventListener("blur", releaseAllModifiers);
  document.addEventListener("visibilitychange", () => {
    if (document.hidden) releaseAllModifiers();
  });

  /* Keep #keyTrap empty: never let iPadOS commit local IME text or show candidates. */
  if (keyTrap) {
    const clearTrap = (ev) => {
      if (ev && ev.cancelable && ev.type === "beforeinput") {
        try { ev.preventDefault(); } catch (_) {}
      }
      if (keyTrap.value !== "") keyTrap.value = "";
    };
    for (const type of ["beforeinput", "input", "compositionstart", "compositionupdate", "compositionend"]) {
      keyTrap.addEventListener(type, clearTrap);
    }
    keyTrap.addEventListener("focus", lockViewport);
    keyTrap.addEventListener("blur", () => {
      setTimeout(() => {
        if (sessionLive() && !document.hidden && document.activeElement !== keyTrap &&
            !(document.activeElement && document.activeElement.closest && document.activeElement.closest("#pill"))) {
          focusKeyTrap();
        }
      }, 50);
    });
  }
  function inPill(ev) {
    return !!(ev && ev.target && ev.target.closest && ev.target.closest("#pill"));
  }
  /* Do not pull focus back to #keyTrap while the tap is on the mic/cam pill. */
  window.addEventListener("touchend", (ev) => { if (sessionLive() && !inPill(ev)) focusKeyTrap(); }, { capture: true, passive: true });
  window.addEventListener("click", (ev) => { if (sessionLive() && !inPill(ev)) focusKeyTrap(); }, { capture: true, passive: true });
  window.addEventListener("focus", () => { if (sessionLive()) focusKeyTrap(); });
  document.addEventListener("visibilitychange", () => { if (!document.hidden && sessionLive()) focusKeyTrap(); });
  window.addEventListener("pageshow", () => { if (sessionLive()) focusKeyTrap(); });
  focusKeyTrap();

  window.addEventListener("scroll", lockViewport, { passive: true });
  if (window.visualViewport) {
    window.visualViewport.addEventListener("scroll", lockViewport);
    window.visualViewport.addEventListener("resize", lockViewport);
  }

  isolateControl(pill);
  [btnMic, btnCam].forEach(isolateControl);

  function stopCamera(notify) {
    if (state.camTimer) {
      clearInterval(state.camTimer);
      state.camTimer = 0;
    }
    state.camBusy = false;
    if (state.camStream) {
      state.camStream.getTracks().forEach((t) => t.stop());
      state.camStream = null;
    }
    if (state.camVideo) {
      try { state.camVideo.pause(); } catch (_) {}
      state.camVideo.srcObject = null;
      state.camVideo = null;
    }
    btnCam.classList.remove("on");
    if (notify) sendWs({ type: "cam", on: false });
  }

  async function sendCameraFrame(video, canvas, ctx) {
    if (state.camBusy || !state.camStream || !state.ws || state.ws.readyState !== 1) return;
    if (!video.videoWidth || !video.videoHeight) return;
    /* Weak-network backpressure, skip this frame instead of queueing latency. */
    if (state.ws.bufferedAmount > 65536) return;
    state.camBusy = true;
    try {
      ctx.drawImage(video, 0, 0, canvas.width, canvas.height);
      const blob = await new Promise((resolve) => canvas.toBlob(resolve, "image/jpeg", 0.78));
      if (!blob || !state.ws || state.ws.readyState !== 1) return;
      const jpeg = new Uint8Array(await blob.arrayBuffer());
      const packet = new Uint8Array(1 + jpeg.length);
      packet[0] = 2;
      packet.set(jpeg, 1);
      if (state.ws.bufferedAmount > 65536) return;
      state.ws.send(packet);
      state.camFrames++;
    } finally {
      state.camBusy = false;
    }
  }

  /* An in-flight camera open is cancelled when its generation is stale
     (disconnect, background/hide, or stopCamera path bumped camGen). */
  function camOpenCancelled(gen) {
    return gen !== state.camGen || !state.ws || state.ws.readyState !== 1 || document.hidden;
  }

  function stopStreamTracks(stream) {
    if (stream) stream.getTracks().forEach((t) => t.stop());
  }

  btnCam.addEventListener("click", async () => {
    if (state.camOpening) return;
    if (state.camStream) {
      stopCamera(true);
      flashOverlay("Camera off", 1200);
      return;
    }
    const gen = ++state.camGen;
    let stream = null;
    let video = null;
    state.camOpening = true;
    showOverlay("Starting camera…");
    try {
      stream = await navigator.mediaDevices.getUserMedia({
        video: { width: { ideal: 1280 }, height: { ideal: 720 }, facingMode: "user" },
        audio: false,
      });
      if (camOpenCancelled(gen)) {
        stopStreamTracks(stream);
        stream = null;
        hideOverlay();
        return;
      }
      video = document.createElement("video");
      video.muted = true;
      video.playsInline = true;
      video.srcObject = stream;
      await video.play();
      if (camOpenCancelled(gen)) {
        stopStreamTracks(stream);
        stream = null;
        video.srcObject = null;
        video = null;
        hideOverlay();
        return;
      }
      const canvas = document.createElement("canvas");
      canvas.width = 1280;
      canvas.height = 720;
      const camCtx = canvas.getContext("2d", { alpha: false });
      state.camStream = stream;
      state.camVideo = video;
      stream = null;
      state.camFrames = 0;
      btnCam.classList.add("on");
      sendWs({ type: "cam", on: true });
      state.camTimer = setInterval(() => { sendCameraFrame(video, canvas, camCtx); }, 66);
      flashOverlay("Camera on", 1200);
    } catch (err) {
      /* If the stream was acquired before the failure, release it. */
      stopStreamTracks(stream);
      stream = null;
      if (video) {
        try { video.pause(); } catch (_) {}
        video.srcObject = null;
      }
      if (gen !== state.camGen) {
        hideOverlay();
        return;
      }
      stopCamera(false);
      const name = err && err.name ? err.name : "Unknown error";
      flashOverlay("Couldn't start camera: " + name, 4000);
    } finally {
      state.camOpening = false;
    }
  });

  function sendMicPcm(floatSamples, inputRate) {
    if (!state.ws || state.ws.readyState !== 1 || !state.micStream) return;
    const ratio = inputRate / 48000;
    const outCount = Math.max(1, Math.floor(floatSamples.length / ratio));
    for (let i = 0; i < outCount; i++) {
      const pos = i * ratio;
      const i0 = Math.min(floatSamples.length - 1, Math.floor(pos));
      const i1 = Math.min(floatSamples.length - 1, i0 + 1);
      const frac = pos - i0;
      let s = floatSamples[i0] * (1 - frac) + floatSamples[i1] * frac;
      if (s > 1) s = 1;
      if (s < -1) s = -1;
      state.micPending.push(s < 0 ? Math.round(s * 32768) : Math.round(s * 32767));
    }
    while (state.micPending.length >= 960) {
      const chunk = state.micPending.splice(0, 960);
      const packet = new Uint8Array(4 + chunk.length * 2);
      packet[0] = 0x4d; packet[1] = 0x49; packet[2] = 0x43; packet[3] = 0x30;
      const view = new DataView(packet.buffer);
      for (let i = 0; i < chunk.length; i++) view.setInt16(4 + i * 2, chunk[i], true);
      if (state.ws.bufferedAmount > 524288) continue;
      state.ws.send(packet);
    }
  }

  function stopMicCapture() {
    state.micGen += 1;
    state.micOpening = false;
    if (state.micNode) {
      try { state.micNode.port && (state.micNode.port.onmessage = null); } catch (_) {}
      try { state.micNode.onaudioprocess = null; } catch (_) {}
      try { state.micNode.disconnect(); } catch (_) {}
      state.micNode = null;
    }
    if (state.micSource) {
      try { state.micSource.disconnect(); } catch (_) {}
      state.micSource = null;
    }
    if (state.micMute) {
      try { state.micMute.disconnect(); } catch (_) {}
      state.micMute = null;
    }
    if (state.micStream) {
      state.micStream.getTracks().forEach((t) => t.stop());
      state.micStream = null;
    }
    state.micPending = [];
    btnMic.classList.remove("on");
  }

  function showMicError(err) {
    const name = err && err.name ? err.name : "Unknown error";
    showOverlay("Couldn't start microphone: " + name);
    setTimeout(() => { if (state.ws && overlay.textContent.indexOf("Couldn't start microphone") === 0) hideOverlay(); }, 4000);
  }

  function useScriptProcessor(ctx, source, mute, gen) {
    const proc = ctx.createScriptProcessor(4096, 1, 1);
    proc.onaudioprocess = (ev) => {
      if (gen !== state.micGen) return;
      sendMicPcm(ev.inputBuffer.getChannelData(0), ctx.sampleRate);
    };
    source.connect(proc);
    proc.connect(mute);
    mute.connect(ctx.destination);
    state.micNode = proc;
  }

  /* Load a real same-origin worklet file, never a blob: URL, and give up
     after 500 ms so a stuck addModule() cannot leave the mic button dead. */
  async function attachMicNode(ctx, source, mute, gen) {
    if (ctx.audioWorklet && typeof AudioWorkletNode === "function" && !state.micWorkletFailed) {
      let ok = false;
      try {
        ok = (await withTimeout(ctx.audioWorklet.addModule("/mic-worklet.js"), 500)) === undefined;
      } catch (_) {
        ok = false;
      }
      if (gen !== state.micGen) return;
      if (ok) {
        try {
          const node = new AudioWorkletNode(ctx, "boxcast-mic");
          node.port.onmessage = (ev) => {
            if (gen !== state.micGen) return;
            sendMicPcm(ev.data, ctx.sampleRate);
          };
          source.connect(node);
          node.connect(mute);
          mute.connect(ctx.destination);
          state.micNode = node;
          return;
        } catch (_) {}
      }
      state.micWorkletFailed = true;
    }
    if (gen !== state.micGen) return;
    useScriptProcessor(ctx, source, mute, gen);
  }

  async function startMicCapture(streamPromise) {
    const stream = await streamPromise;
    if (!state.micOpening) {
      stream.getTracks().forEach((t) => t.stop());
      return false;
    }
    /* One shared AudioContext for speaker playback and mic capture. */
    const ctx = audioContext();
    if (!ctx) throw new DOMException("WebAudio unavailable", "NotSupportedError");
    state.micStream = stream;
    state.micPending = [];
    if (ctx.state !== "running") {
      try { await withTimeout(ctx.resume(), 800); } catch (_) {}
    }
    const source = ctx.createMediaStreamSource(stream);
    const mute = ctx.createGain();
    mute.gain.value = 0;
    state.micSource = source;
    state.micMute = mute;
    await attachMicNode(ctx, source, mute, state.micGen);
    return !!state.micStream && !!state.micNode;
  }

  btnMic.addEventListener("click", async () => {
    if (state.micOpening) return;
    if (state.micStream) {
      stopMicCapture();
      sendWs({ type: "mic", on: false });
      flashOverlay("Microphone off", 1200);
      return;
    }
    let streamPromise;
    try {
      if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
        throw new DOMException("getUserMedia unavailable", "NotSupportedError");
      }
      /* Ask for the microphone synchronously inside the tap, before any await,
         so iPadOS Safari still counts it as a user gesture. */
      streamPromise = navigator.mediaDevices.getUserMedia({
        audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true },
        video: false,
      });
    } catch (err) {
      showMicError(err);
      return;
    }
    state.micOpening = true;
    unlockAudio();
    showOverlay("Starting microphone…");
    try {
      const started = await startMicCapture(streamPromise);
      if (!started) return;
      state.micOpening = false;
      btnMic.classList.add("on");
      flashOverlay("Microphone on", 1200);
      sendWs({ type: "mic", on: true });
    } catch (err) {
      stopMicCapture();
      showMicError(err);
    }
  });

  function resetAudioContext() {
    if (state.audioCtx) {
      const old = state.audioCtx;
      state.audioCtx = null;
      state.nextAudioTime = 0;
      try { old.close().catch(() => {}); } catch (_) {}
    }
  }

  function reportVis() {
    if (document.hidden) {
      if (state.micStream) {
        stopMicCapture();
        sendWs({ type: "mic", on: false });
      }
      /* Also release the camera right away instead of waiting for teardown. */
      if (state.camStream || state.camOpening) {
        state.camGen += 1;
        stopCamera(true);
      }
      resetAudioContext();
      sendWs({ type: "vis", hidden: true });
      return;
    }
    /* Returning to the foreground: rebuild a clean AudioContext for full playback volume. */
    resetAudioContext();
    sendWs({ type: "vis", hidden: false });
    sendWs({ type: "mic", on: false });
    if (!socketBusy()) {
      connect();
    } else {
      unlockAudio();
    }
  }
  document.addEventListener("visibilitychange", reportVis);
  window.addEventListener("pageshow", () => {
    if (!document.hidden && !socketBusy()) connect();
  });
  window.addEventListener("pagehide", () => disconnect("pagehide"));
  window.addEventListener("beforeunload", () => disconnect("beforeunload"));
  document.addEventListener("freeze", () => disconnect("freeze"));

  connect();
})();
