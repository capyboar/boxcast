#!/bin/bash
set -euo pipefail
ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

PORT="${BOXCAST_TEST_PORT:-18080}"
DISP="${BOXCAST_TEST_DISPLAY:-:199}"
PROBE_JSON=/tmp/boxcast_probe.json
LOGDIR=/tmp/boxcast-test
mkdir -p "$LOGDIR"
rm -f "$PROBE_JSON"

gcc -std=c11 -O2 -Wall -Wextra -Wshadow -o "$ROOT/tests/x11_probe" "$ROOT/tests/x11_probe.c" -lX11
gcc -std=c11 -O2 -Wall -Wextra -Wshadow -o "$ROOT/tests/x11_paint" "$ROOT/tests/x11_paint.c" -lX11
gcc -std=c11 -O2 -Wall -Wextra -Wshadow -o "$ROOT/tests/make_jpeg" "$ROOT/tests/make_jpeg.c" -lturbojpeg

cleanup() {
  for pid in "${BC_PID:-}" "${LIFE_PID:-}" "${CAM_PID:-}" "${PROBE_PID:-}" "${XVFB_PID:-}"; do
    if [ -n "${pid}" ]; then kill "$pid" 2>/dev/null || true; fi
  done
}
trap cleanup EXIT

if ! xdpyinfo -display "$DISP" >/dev/null 2>&1; then
  Xvfb "$DISP" -screen 0 1280x720x24 -ac +extension DAMAGE +extension XTEST +extension XFIXES >"$LOGDIR/xvfb.log" 2>&1 &
  XVFB_PID=$!
  sleep 0.4
fi

export DISPLAY="$DISP"
pulseaudio --check 2>/dev/null || pulseaudio --start --exit-idle-time=-1 >/dev/null 2>&1 || true
sleep 0.3
pactl load-module module-null-sink sink_name=boxcast_test >/dev/null 2>&1 || true
pactl set-default-sink boxcast_test >/dev/null 2>&1 || true

"$ROOT/tests/x11_probe" "$PROBE_JSON" >"$LOGDIR/probe.log" 2>&1 &
PROBE_PID=$!
sleep 0.3

"$ROOT/boxcast" --http --port "$PORT" --display "$DISP" --fps 30 --quality 88 --verbose \
  >"$LOGDIR/boxcast.log" 2>&1 &
BC_PID=$!
sleep 0.4
BASE_RSS=$(awk '/VmRSS/{print $2}' /proc/"$BC_PID"/status)
echo "boxcast baseline RSS: ${BASE_RSS} kB"

# HTTPS smoke: frontend + WS upgrade path also works with TLS if certs exist.
if [ ! -f "$ROOT/certs/cert.pem" ]; then
  "$ROOT/scripts/gen_cert.sh" "$ROOT/certs" >/dev/null 2>&1
fi
"$ROOT/boxcast" --port 18443 --cert "$ROOT/certs/cert.pem" --key "$ROOT/certs/key.pem" \
  --display "$DISP" --fps 8 >"$LOGDIR/boxcast-tls.log" 2>&1 &
TLS_PID=$!
sleep 0.4
curl -kfsS "https://127.0.0.1:18443/" | grep -q boxcast
echo "OK HTTPS frontend"
kill "$TLS_PID" 2>/dev/null || true

if [ ! -d "$ROOT/node_modules/playwright" ]; then
  [ -f "$ROOT/package.json" ] || echo '{"private":true}' > "$ROOT/package.json"
  (cd "$ROOT" && npm install --no-fund --no-audit playwright@1.49.1)
fi

BOXCAST_URL="http://127.0.0.1:${PORT}" BOXCAST_PROBE="$PROBE_JSON" BOXCAST_PID="$BC_PID" \
  BOXCAST_PAINT="$ROOT/tests/x11_paint" \
  node "$ROOT/tests/integration.mjs"

# Input over a plain /ws client.
BOXCAST_WS="ws://127.0.0.1:${PORT}/ws" BOXCAST_PROBE="$PROBE_JSON" \
  node "$ROOT/tests/ws_input.mjs"

BOXCAST_URL="http://127.0.0.1:${PORT}" BOXCAST_WS="ws://127.0.0.1:${PORT}/ws" \
  BOXCAST_LOG="$LOGDIR/boxcast.log" \
  node "$ROOT/tests/reconnect_stress.mjs"

BOXCAST_URL="http://127.0.0.1:${PORT}" BOXCAST_WS="ws://127.0.0.1:${PORT}/ws" \
  node "$ROOT/tests/ws_audio.mjs"

# After disconnect, media pipeline must stop.
sleep 1
if ! kill -0 "$BC_PID" 2>/dev/null; then
  echo "FAIL: boxcast exited unexpectedly"
  cat "$LOGDIR/boxcast.log"
  exit 1
fi
if grep -q "media pipeline stopped" "$LOGDIR/boxcast.log"; then
  echo "OK pipeline stopped after disconnect"
else
  echo "FAIL: did not see pipeline stop log"
  cat "$LOGDIR/boxcast.log"
  exit 1
fi
if grep -q "replacing existing session" "$LOGDIR/boxcast.log"; then
  echo "OK single-session replacement logged"
fi

# Idle CPU sample
IDLE=$(ps -p "$BC_PID" -o pcpu= | tr -d ' ')
AFTER_RSS=$(awk '/VmRSS/{print $2}' /proc/"$BC_PID"/status)
echo "idle CPU after disconnect: ${IDLE}%"
echo "RSS after disconnect: ${AFTER_RSS} kB (baseline ${BASE_RSS} kB)"

# Background lifecycle: hidden+silent timeout, mic keep-alive, heartbeat.
LIFE_PORT=18081
"$ROOT/boxcast" --http --port "$LIFE_PORT" --display "$DISP" --fps 8 \
  --hidden-timeout-ms 1500 --heartbeat-timeout-ms 4000 --verbose \
  >"$LOGDIR/boxcast-life.log" 2>&1 &
LIFE_PID=$!
sleep 0.4
BOXCAST_WS="ws://127.0.0.1:${LIFE_PORT}/ws" HIDDEN_MS=1500 HB_MS=4000 \
  node "$ROOT/tests/lifecycle.mjs"
kill "$LIFE_PID" 2>/dev/null || true

# Webcam path: missing V4L2 device must warn and keep the session alive.
CAM_PORT=18082
"$ROOT/tests/make_jpeg" /tmp/boxcast_cam.jpg >/dev/null
"$ROOT/boxcast" --http --port "$CAM_PORT" --display "$DISP" --fps 8 \
  --webcam-device /dev/boxcast-missing-video --webcam-width 1280 --webcam-height 720 --verbose \
  >"$LOGDIR/boxcast-cam.log" 2>&1 &
CAM_PID=$!
sleep 0.4
BOXCAST_WS="ws://127.0.0.1:${CAM_PORT}/ws" node "$ROOT/tests/webcam_send.mjs"
if grep -q "webcam device /dev/boxcast-missing-video unavailable" "$LOGDIR/boxcast-cam.log"; then
  echo "OK missing webcam device warned"
else
  echo "FAIL: expected missing webcam warning"
  cat "$LOGDIR/boxcast-cam.log"
  exit 1
fi
kill "$CAM_PID" 2>/dev/null || true

echo "integration complete"
