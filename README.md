# boxcast

boxcast is a lightweight browser and iPad viewport for casting a sealed, isolated Linux desktop sandbox, such as a Docker container running an X11 desktop. It is a single binary written in pure C11 and carries the screen, audio, microphone, camera, input and clipboard over one WebSocket. It does not use WebRTC.

## Features

- **Event-driven capture.** XDamage and XShm capture only the regions that change. A static desktop sends no frames, and nothing is captured while no client is connected.
- **Motion-adaptive JPEG.** Large motion is sent as 4:2:0 at quality 60. About 200 ms after it settles, those tiles are resent as crisp 4:4:4 at quality 88 (configurable). Small updates are sent as 4:4:4 right away.
- **Two-way audio.** Desktop audio goes to the browser and the browser microphone goes to the host, both as 48 kHz mono PCM.
- **Virtual webcam.** The browser camera can optionally feed a v4l2loopback device on the host.
- **Input.** Mouse, drag, wheel, touch (tap, long-press right click, two-finger scroll), physical keyboard and bidirectional text clipboard.
- **Mobile and PWA friendly.** A hidden textarea keeps hardware-keyboard focus on iPadOS Safari. Going to the background releases the microphone, camera and audio context.
- **One session at a time.** A new connection cleanly replaces the previous one, and rapid reconnects tear down promptly.

## Architecture

```
Browser (web/)                         boxcast (C11)                    Host
canvas  <---- JPEG tiles --------\
WebAudio <---> AUD0 / MIC0 -------\
camera  ----> JPEG frames ---------+--- /ws ---+-- XShm / XDamage / XFixes --> X11 display
input   ----> JSON ---------------/            +-- XTest / CLIPBOARD --------> X11 display
clipboard <-> JSON --------------/             +-- PulseAudio ---------------> audio server
                                               +-- V4L2 ---------------------> v4l2loopback
```

The frontend in `web/` is embedded into the binary at build time. One event loop serves HTTP(S) and the WebSocket, while capture and audio run on their own threads and hand data over through bounded queues.

### Protocol

Everything travels over `/ws`.

| Direction | Frame | Contents |
| --- | --- | --- |
| Server → browser | Binary, first byte `1` | Tile header (x, y, w, h as little-endian uint16 at offsets 2–9) followed by a JPEG |
| Server → browser | Binary `AUD0` | 48 kHz mono s16le speaker audio |
| Browser → server | Binary `MIC0` | 48 kHz mono s16le microphone audio |
| Browser → server | Binary, first byte `2` | Camera JPEG frame |
| Server → browser | JSON `{"type":"screen",...}` | Desktop size and stream format |
| Browser → server | JSON `{"t":"m"\|"d"\|"u"\|"w"\|"k"\|"text",...}` | Pointer move/down/up, wheel, key, text |
| Both | JSON `{"t":"clip","s":...}` | Clipboard text |
| Browser → server | JSON `{"type":"hb"\|"vis"\|"mic"\|"cam"\|"bye",...}` | Heartbeat, visibility, media toggles, disconnect |

## Build

On Debian 13 or a similar distribution:

```bash
sudo apt-get install -y build-essential python3 \
  libssl-dev libturbojpeg0-dev libpulse-dev \
  libx11-dev libxtst-dev libxfixes-dev libxdamage-dev libxext-dev \
  libjson-c-dev
make
```

This produces `./boxcast`. Python 3 is only needed at build time to embed the frontend. Install `pulseaudio-utils` on the host so boxcast can find the default audio output and create the microphone sink.

## Run

Local test over plain HTTP:

```bash
./boxcast --http --bind 127.0.0.1 --port 8080
```

HTTPS with a self-signed certificate (or your own PEM files):

```bash
./scripts/gen_cert.sh certs
./boxcast --port 8443 --cert certs/cert.pem --key certs/key.pem --display :0
```

Open the address in a browser. The page connects automatically. Click or tap the page once to unlock audio playback.

> **Security:** boxcast has no built-in authentication. Anyone who can reach the port can see and control the desktop. Bind it to localhost or a private network, or put it behind an authenticating reverse proxy or VPN. Microphone, camera and clipboard access in browsers require HTTPS or localhost.

### Virtual audio and webcam

On a headless host or in a container, create virtual devices before starting boxcast:

```bash
# Virtual speaker and microphone
./scripts/setup-virtual-devices.sh

# Same, plus a virtual webcam
./scripts/setup-virtual-devices.sh --webcam
```

The script is safe to run again. It creates:

| Device | Kind | Purpose |
| --- | --- | --- |
| `output` | PulseAudio null sink, set as default sink | Virtual speaker. boxcast streams `output.monitor` to the browser. |
| `input` | PulseAudio null sink | Receives the browser microphone. Pass `--mic-sink input`. |
| `VirtualMic` | `module-remap-source` on `input.monitor`, set as default source | Virtual microphone that host applications record from. |
| `boxcast` | v4l2loopback device (`--webcam` only) | Virtual webcam. The script prints its `/dev/videoN` path. |

Then start boxcast with the matching options:

```bash
./boxcast --http --port 8080 --mic-sink input --webcam-device /dev/video0
```

Replace `/dev/video0` with the path the script printed. The same setup by hand:

```bash
pactl load-module module-null-sink sink_name=output
pactl set-default-sink output
pactl load-module module-null-sink sink_name=input
pactl load-module module-remap-source master=input.monitor source_name=VirtualMic
pactl set-default-source VirtualMic
sudo modprobe v4l2loopback exclusive_caps=1 card_label=boxcast
```

Without the script, boxcast reads the monitor of the default PulseAudio (or PipeWire-Pulse) sink and writes microphone audio to the sink named by `--mic-sink` (default `boxcast_mic`), creating it as a null sink if needed. Webcam frames are written as packed YUYV. When `--webcam-device` is set, boxcast opens the device at startup, sets it to YUYV at the configured size and writes one black frame, then keeps that file descriptor open for its whole lifetime, so the loopback format stays locked to YUYV even while no browser is sending camera frames. If the device is unavailable at startup, boxcast retries once per second. When the browser camera is turned off or a session ends, one black frame is written so readers do not keep showing the last picture. Install the v4l2loopback kernel module (for example `v4l2loopback-dkms` on Debian) before using `--webcam`.

### Command-line options

| Option | Default | Description |
| --- | --- | --- |
| `--bind ADDR` | `0.0.0.0` | Listen address |
| `--port N` | `8443` | Listen port |
| `--http` | off | Serve plain HTTP/WS instead of HTTPS/WSS |
| `--cert PATH` / `--key PATH` | | TLS certificate and private key (PEM) |
| `--display NAME` | `$DISPLAY` or `:0` | X11 display to stream |
| `--web-root DIR` | embedded | Serve the frontend from a directory |
| `--width N` / `--height N` | X11 root size | Capture size |
| `--fps N` | `30` | Active tile rate, up to 60 |
| `--quality N` | `88` | JPEG 4:4:4 quality (40–95) |
| `--pulse-monitor NAME` | default sink monitor | Desktop audio source |
| `--mic-sink NAME` | `boxcast_mic` | PulseAudio sink that receives the browser microphone |
| `--webcam-device PATH` | disabled | V4L2 output device for the browser camera |
| `--webcam-width N` / `--webcam-height N` | `1280` / `720` | Webcam frame size |
| `--heartbeat-timeout-ms N` | `10000` | Drop a client that stops sending heartbeats |
| `--hidden-timeout-ms N` | `15000` | Drop a hidden client with no audio activity |
| `--silent-rms N` | `80` | RMS level below which audio counts as silent |
| `--verbose` | off | Debug logging |
| `--help` | | Show usage |

Most options also have environment variables named `BOXCAST_*`, for example `BOXCAST_PORT`, `BOXCAST_CERT`, `BOXCAST_KEY`, `BOXCAST_DISPLAY`, `BOXCAST_FPS`, `BOXCAST_QUALITY`, `BOXCAST_MIC_SINK`, `BOXCAST_WEBCAM_DEVICE` and `BOXCAST_HTTP=1`.

### Docker

```bash
docker build -t boxcast .
docker run --rm --network host \
  -e DISPLAY=:0 \
  -e PULSE_SERVER=unix:/tmp/pulse/native \
  -v /tmp/.X11-unix:/tmp/.X11-unix \
  -v /tmp/pulse:/tmp/pulse \
  boxcast --http --port 8443
```

## Browser behavior

- **Keyboard.** Physical keys are forwarded by their `KeyboardEvent.code` as US-QWERTY keys, so the host should use a US layout. An input method running on the host receives those keystrokes. Ctrl/Cmd+A, C, V and X are sent as Ctrl shortcuts, and paste first copies the browser clipboard to the host.
- **Microphone.** Captured with an AudioWorklet, falling back to ScriptProcessorNode.
- **Backpressure.** Microphone frames are dropped when more than 64 KB is queued on the WebSocket, and camera frames above 256 KB, so a slow link does not build up latency.
- **Background.** When the page is hidden, the microphone and camera stop and the AudioContext is closed. On return a fresh AudioContext is created, and audio packets are discarded until playback is running.
- **Lifecycle.** Closing the page disconnects immediately. A hidden, silent session is closed after `--hidden-timeout-ms`. The page reconnects when it becomes visible again.

## Tests

```bash
make test
```

The integration suite needs Xvfb, xdpyinfo, PulseAudio with `pactl` and `parec`, curl, openssl, Node.js 22 or newer with npm, and Google Chrome (or set `CHROME`). It installs Playwright locally and changes the default PulseAudio sink, so run it in a disposable environment. It covers rendering, adaptive JPEG quality, idle CPU, input, audio, camera, session replacement, reconnect stress and lifecycle timeouts.

## Acknowledgements & Inspirations

boxcast was shaped by studying several excellent open-source remote desktop and streaming projects. Thank you to their authors and contributors.

- [Selkies-GStreamer](https://github.com/selkies-project/selkies) (MPL-2.0): inspiration for browser-based Linux X11 desktop streaming, virtual audio and webcam wiring, and mobile/iPadOS PWA lifecycle behavior.
- [noVNC](https://github.com/novnc/noVNC) (mainly MPL-2.0): reference for browser canvas input and pointer handling and for WebSocket desktop streaming UX.
- [TigerVNC](https://github.com/TigerVNC/tigervnc) (GPL-2.0) and [x11vnc](https://github.com/LibVNC/x11vnc) (GPL-2.0): reference for XShm and XDamage dirty-region capture and XTest input injection.
- [Sunshine](https://github.com/SunshineStream/Sunshine) (GPL-3.0, formerly LizardByte/Sunshine) and [RustDesk](https://github.com/rustdesk/rustdesk) (AGPL-3.0): architectural reference for low-latency adaptive streaming and session lifecycle handling.

### Dependencies

boxcast links dynamically against these libraries. None of them are vendored in this repository.

| Library | Used for | License |
| --- | --- | --- |
| [libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo) (libturbojpeg) | JPEG encoding and decoding | IJG, BSD-3-Clause, Zlib |
| [libX11](https://gitlab.freedesktop.org/xorg/lib/libx11) | X11 connection and clipboard | MIT/X11 |
| [libXext](https://gitlab.freedesktop.org/xorg/lib/libxext) | XShm shared-memory capture | MIT/X11 |
| [libXdamage](https://gitlab.freedesktop.org/xorg/lib/libxdamage) | Damage notifications | MIT/X11 |
| [libXfixes](https://gitlab.freedesktop.org/xorg/lib/libxfixes) | Dirty regions | MIT/X11 |
| [libXtst](https://gitlab.freedesktop.org/xorg/lib/libxtst) | XTest input injection | MIT/X11 |
| [PulseAudio](https://www.freedesktop.org/wiki/Software/PulseAudio/) (libpulse, libpulse-simple) | Audio capture and microphone playback | LGPL-2.1-or-later |
| [OpenSSL](https://github.com/openssl/openssl) (libssl, libcrypto) | TLS and the WebSocket handshake hash | Apache-2.0 |
| [json-c](https://github.com/json-c/json-c) | Control message parsing | MIT |
| [GNU C Library](https://www.gnu.org/software/libc/) (libc, libm, pthreads) | C runtime | LGPL-2.1-or-later |

Other components boxcast relies on:

- [Linux V4L2 UAPI](https://www.kernel.org/doc/html/latest/userspace-api/media/v4l/v4l2.html) (`linux/videodev2.h`, GPL-2.0-or-later WITH Linux-syscall-note OR BSD-3-Clause): webcam output interface.
- [v4l2loopback](https://github.com/v4l2loopback/v4l2loopback) (GPL-2.0): optional kernel module that provides the virtual webcam.
- [Playwright](https://github.com/microsoft/playwright) (Apache-2.0): browser automation for the integration tests.

## License

[MIT](LICENSE)
