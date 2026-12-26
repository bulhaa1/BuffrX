#!/usr/bin/env bash
# The screen-sharing portal of the hidden Wayland test desktop. Ubuntu 24.04 has 0.7.0, which refuses every request on a desktop
# without a graphics card; this one shares a screen through plain memory as well. For the test only: never packaged.
#
#   tools/linux/test-portal.sh <work folder> <prefix>
source "$(dirname "$0")/build-common.sh"
export PKG_CONFIG_PATH="$prefix/share/pkgconfig:$PKG_CONFIG_PATH"

fetch wayland-protocols https://gitlab.freedesktop.org/wayland/wayland-protocols.git 0091197f5c1b1f2c131f1410e99f9c95d50646be 1.45
meson setup "$work/wayland-protocols-build" "$work/wayland-protocols" --prefix "$prefix" -Dtests=false
meson install -C "$work/wayland-protocols-build"

fetch xdpw https://github.com/emersion/xdg-desktop-portal-wlr.git e1d5d16f0e064a0b788c5d70c11461b15ee7a4af v0.8.1
# 0.8.1 asks for GPU buffers before it shares anything, and this desktop has only plain memory
sed -i 's/} else if (ctx->screencopy_manager \&\& ctx->linux_dmabuf) {/} else if (ctx->screencopy_manager \&\& !ctx->linux_dmabuf) {\n\t} else if (ctx->screencopy_manager) {/' "$work/xdpw/src/screencast/wlr_screencast.c"
grep -q '!ctx->linux_dmabuf' "$work/xdpw/src/screencast/wlr_screencast.c"
meson setup "$work/xdpw-build" "$work/xdpw" --prefix "$prefix" --libexecdir libexec -Dwerror=false -Dsystemd=disabled -Dman-pages=disabled -Dsd-bus-provider=libsystemd
meson install -C "$work/xdpw-build"
