#!/usr/bin/env bash
# Runs a command on a desktop nobody sees: an X server with a window manager and something moving on it, a session bus and PipeWire with one output.
#
#   tools/linux/headless-desktop.sh <command> [arguments]
set -euo pipefail
if [ -z "${BUFFRX_HEADLESS:-}" ]; then
  export XDG_RUNTIME_DIR="$(mktemp -d)" BUFFRX_HEADLESS=1
  chmod 700 "$XDG_RUNTIME_DIR"
  trap 'rm -rf "$XDG_RUNTIME_DIR"' EXIT
  dbus-run-session -- xvfb-run -a -s "-screen 0 1280x720x24" bash "$0" "$@"
  exit
fi
unset BUFFRX_HEADLESS
export BUFFRX_TEST_DESKTOP=1
jobs=()
trap 'kill "${jobs[@]}" 2>/dev/null || true' EXIT
pipewire & jobs+=($!)
sleep 1
wireplumber & jobs+=($!)
pipewire-pulse & jobs+=($!)
for _ in $(seq 40); do pactl info >/dev/null 2>&1 && break; sleep 0.25; done
pactl load-module module-null-sink sink_name=buffrx_test sink_properties=device.description=Test >/dev/null
pactl set-default-sink buffrx_test
openbox >/dev/null 2>&1 & jobs+=($!)
sleep 1
glxgears -geometry 900x600+100+50 >/dev/null 2>&1 & jobs+=($!)
sleep 1
"$@"
