#!/usr/bin/env bash
# Runs the packaged BuffrX inside a fresh distribution, with the packages it needs installed by that distribution's own tool.
#
#   docker run --rm -v <packages>:/packages:ro -v tools/linux:/tools:ro <image> bash /tools/distro-test.sh
set -euo pipefail
. /etc/os-release
echo "== $PRETTY_NAME"
case "$ID ${ID_LIKE:-}" in
  *fedora*) dnf install -yq libcurl gnutls glib2 pulseaudio-libs pipewire-libs libva libX11 libX11-xcb libXrandr libxcb libwayland-client libwayland-egl \
              libdrm mesa-libEGL mesa-libGL mesa-dri-drivers libglvnd-opengl pciutils-libs jansson libxkbcommon webkit2gtk4.1 xorg-x11-server-Xvfb dbus-daemon tar zstd >/tmp/install.txt 2>&1 || { tail -20 /tmp/install.txt; exit 1; } ;;
  *arch*) pacman -Syu --noconfirm --quiet curl gnutls glib2 libpulse libpipewire libva libx11 libxrandr libxcb wayland libdrm mesa libglvnd pciutils jansson \
              libxkbcommon webkit2gtk-4.1 xorg-server-xvfb dbus tar zstd >/tmp/install.txt 2>&1 || { tail -20 /tmp/install.txt; exit 1; } ;;
  *suse*) zypper -nq install libcurl4 libgnutls30 libgio-2_0-0 libpulse0 libpulse-mainloop-glib0 libpipewire-0_3-0 libva2 libva-drm2 libX11-6 libX11-xcb1 libXrandr2 libxcb-composite0 \
              libxcb-randr0 libxcb-res0 libxcb-shm0 libxcb-xfixes0 libxcb-xinerama0 libxcb-xinput0 libwayland-client0 libwayland-egl1 libdrm2 Mesa-libEGL1 Mesa-libGL1 Mesa-dri \
              libglvnd libpci3 libjansson4 libxkbcommon0 libwebkit2gtk-4_1-0 xorg-x11-server-Xvfb dbus-1-daemon tar zstd >/tmp/install.txt 2>&1 || { tail -20 /tmp/install.txt; exit 1; } ;;
  *debian*) export DEBIAN_FRONTEND=noninteractive
            apt-get update -q >/tmp/install.txt
            apt-get install -qy --no-install-recommends libcurl4 'libgnutls30*' libglib2.0-0 libpulse0 libpipewire-0.3-0 libva2 libva-drm2 libx11-6 libx11-xcb1 libxrandr2 \
              libxcb-composite0 libxcb-randr0 libxcb-res0 libxcb-shm0 libxcb-xfixes0 libxcb-xinerama0 libxcb-xinput0 libwayland-client0 libwayland-egl1 libdrm2 libegl1 \
              libgl1 libopengl0 libgl1-mesa-dri libpci3 libjansson4 libxkbcommon0 libwebkit2gtk-4.1-0 xvfb dbus tar zstd >/tmp/install.txt 2>&1 || { tail -20 /tmp/install.txt; exit 1; } ;;
  *) echo "no package list for $ID" >&2; exit 1 ;;
esac
mkdir /buffrx
tar -C /buffrx --strip-components=1 -xf /packages/BuffrX-*.tar.zst
missing=$(ldd /buffrx/bin/* /buffrx/lib/*.so* /buffrx/lib/obs-modules/core/*.so 2>&1 | grep -E 'not found|^/buffrx.*:$' | grep -B1 'not found' || true)
if [ -n "$missing" ]; then echo "$missing"; exit 1; fi
/buffrx/buffrx --version
export BUFFRX_DATA_ROOT=/tmp/data XDG_RUNTIME_DIR=/tmp/run LIBGL_ALWAYS_SOFTWARE=1
mkdir -p -m 700 "$XDG_RUNTIME_DIR"
Xvfb :9 -screen 0 1280x720x24 >/dev/null 2>&1 &
screen=$!
sleep 2
code=0
DISPLAY=:9 timeout 90 dbus-run-session -- /buffrx/buffrx --package-smoke-test > /tmp/out.txt 2>&1 || code=$?
kill $screen
grep -q BUFFRX_PACKAGE_SMOKE_OK /tmp/out.txt && [ $code = 0 ] || { tail -60 /tmp/out.txt; echo "exit $code"; exit 1; }
# The AppImage unpacks itself where the kernel's FUSE is not allowed, as in here.
cp /packages/BuffrX-*.AppImage /tmp/buffrx.AppImage
APPIMAGE_EXTRACT_AND_RUN=1 /tmp/buffrx.AppImage --version
echo "DISTRO_OK $PRETTY_NAME"
