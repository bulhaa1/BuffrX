#!/usr/bin/env bash
# Runs a command on a desktop nobody sees, with something moving on it, a session bus and PipeWire with one output.
#
#   tools/linux/headless-desktop.sh [--wayland] <command> [arguments]     (BUFFRX_TEST_PORTAL=<program> replaces the system's portal,
#                                                                             BUFFRX_TEST_SCREEN=3440x1440 is another screen,
#                                                                             BUFFRX_TEST_RENDERER=gles2 draws with the graphics card)
#
# X11: Xvfb with openbox. --wayland: sway without a screen, with XWayland and a portal that hands out the one screen unasked.
set -euo pipefail
if [ -z "${BUFFRX_HEADLESS:-}" ]; then
  export XDG_RUNTIME_DIR="$(mktemp -d)" BUFFRX_HEADLESS=x11
  chmod 700 "$XDG_RUNTIME_DIR"
  trap 'fusermount3 -uz "$XDG_RUNTIME_DIR/doc" 2>/dev/null || true; rm -rf "$XDG_RUNTIME_DIR" || true' EXIT
  if [ "$1" = --wayland ]; then
    shift
    unset DISPLAY
    export BUFFRX_HEADLESS=wayland XDG_CURRENT_DESKTOP=sway XDG_SESSION_TYPE=wayland XDG_CONFIG_HOME="$XDG_RUNTIME_DIR/config"
    dbus-run-session -- bash "$0" "$@"
  else
    unset WAYLAND_DISPLAY
    dbus-run-session -- xvfb-run -a -s "-screen 0 ${BUFFRX_TEST_SCREEN:-1280x720}x24" bash "$0" "$@"
  fi
  exit
fi
desktop=$BUFFRX_HEADLESS
unset BUFFRX_HEADLESS
export BUFFRX_TEST_DESKTOP=$desktop
jobs=()
trap 'kill "${jobs[@]}" 2>/dev/null || true' EXIT
pipewire & jobs+=($!)
sleep 1
wireplumber & jobs+=($!)
pipewire-pulse & jobs+=($!)
for _ in $(seq 40); do pactl info >/dev/null 2>&1 && break; sleep 0.25; done
pactl load-module module-null-sink sink_name=buffrx_test sink_properties=device.description=Test >/dev/null
pactl set-default-sink buffrx_test
if [ "$desktop" = wayland ]; then
  mkdir -p "$XDG_CONFIG_HOME/sway" "$XDG_CONFIG_HOME/xdg-desktop-portal-wlr" "$XDG_CONFIG_HOME/xdg-desktop-portal"
  printf 'output HEADLESS-1 resolution %s\nxwayland force\ndefault_border none\nfor_window [class=".*"] floating enable\n' "${BUFFRX_TEST_SCREEN:-1280x720}" > "$XDG_CONFIG_HOME/sway/config"
  printf '[screencast]\noutput_name=HEADLESS-1\nchooser_type=none\nmax_fps=30\n' > "$XDG_CONFIG_HOME/xdg-desktop-portal-wlr/config"
  printf '[preferred]\ndefault=wlr\n' > "$XDG_CONFIG_HOME/xdg-desktop-portal/portals.conf"
  WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=${BUFFRX_TEST_RENDERER:-pixman} sway > "$XDG_RUNTIME_DIR/sway.log" 2>&1 & jobs+=($!)
  for _ in $(seq 40); do
    socket=$(find "$XDG_RUNTIME_DIR" -maxdepth 1 -name 'wayland-*' -type s | head -1)
    [ -n "$socket" ] && break
    sleep 0.25
  done
  [ -n "$socket" ] || { cat "$XDG_RUNTIME_DIR/sway.log"; exit 1; }
  export WAYLAND_DISPLAY="$(basename "$socket")"
  for x in /tmp/.X11-unix/X*; do [ -S "$x" ] && export DISPLAY=":${x##*X}"; done
  dbus-update-activation-environment WAYLAND_DISPLAY DISPLAY XDG_CURRENT_DESKTOP XDG_CONFIG_HOME XDG_RUNTIME_DIR
  # test-portal.sh made it: it answers for the one the system would start.
  if [ -n "${BUFFRX_TEST_PORTAL:-}" ]; then "$BUFFRX_TEST_PORTAL" -l DEBUG > "${BUFFRX_TEST_PORTAL_LOG:-/dev/null}" 2>&1 & jobs+=($!); fi
else
  openbox >/dev/null 2>&1 & jobs+=($!)
fi
sleep 1
glxgears -geometry 900x600+100+50 >/dev/null 2>&1 & jobs+=($!)
sleep 1
"$@"
