#!/bin/sh
# Create virtual audio devices and optionally a virtual webcam for boxcast.
#
#   scripts/setup-virtual-devices.sh            # audio only
#   scripts/setup-virtual-devices.sh --webcam   # audio + v4l2loopback
#
# Then run:
#   ./boxcast --mic-sink input [--webcam-device /dev/videoN] ...
set -eu

webcam=0
case "${1:-}" in
  "") ;;
  --webcam) webcam=1 ;;
  -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
  *) echo "unknown option: $1" >&2; exit 2 ;;
esac

command -v pactl >/dev/null || { echo "pactl not found; install pulseaudio-utils" >&2; exit 1; }
pactl info >/dev/null 2>&1 || { echo "no PulseAudio or PipeWire-Pulse server is reachable" >&2; exit 1; }

has() { pactl list short "$1" | cut -f2 | grep -qx "$2"; }

# Virtual speaker. boxcast streams output.monitor to the browser.
has sinks output || pactl load-module module-null-sink \
  sink_name=output rate=48000 channels=2 sink_properties=device.description=output >/dev/null
pactl set-default-sink output

# Virtual microphone. boxcast writes browser mic audio to the "input" sink,
# and VirtualMic exposes it to host applications as a recording source.
# 48 kHz matches the rate boxcast sends and receives, avoiding resampling.
has sinks input || pactl load-module module-null-sink \
  sink_name=input rate=48000 channels=2 sink_properties=device.description=input >/dev/null
has sources VirtualMic || pactl load-module module-remap-source \
  master=input.monitor source_name=VirtualMic rate=48000 \
  source_properties=device.description=VirtualMic >/dev/null
pactl set-default-source VirtualMic

echo "Virtual speaker: output"
echo "Virtual microphone: VirtualMic (fed by sink 'input')"

if [ "$webcam" = 1 ]; then
  find_cam() {
    for f in /sys/class/video4linux/video*/name; do
      [ -r "$f" ] || continue
      if [ "$(cat "$f")" = boxcast ]; then
        d=${f%/name}
        echo "/dev/${d##*/}"
        return 0
      fi
    done
    return 1
  }
  if ! dev=$(find_cam); then
    if [ "$(id -u)" = 0 ]; then
      modprobe v4l2loopback exclusive_caps=1 card_label=boxcast
    else
      sudo modprobe v4l2loopback exclusive_caps=1 card_label=boxcast
    fi
    dev=$(find_cam) || {
      echo "v4l2loopback loaded, but no 'boxcast' device appeared; check /dev/video*" >&2
      exit 1
    }
  fi
  echo "Virtual webcam: $dev"
  echo "Run boxcast with: --mic-sink input --webcam-device $dev"
else
  echo "Run boxcast with: --mic-sink input"
fi
