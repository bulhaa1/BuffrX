#!/usr/bin/env bash
# Runs the packaged BuffrX inside a fresh distribution, with the system libraries installed by the distribution's own package tool
# from the package's own dependencies.
#
#   docker run --rm -v <packages>:/packages:ro -v tools/linux:/tools:ro <image> bash /tools/distro-test.sh
#   docker run --rm -v <packages>:/packages:ro -v tools/linux:/tools:ro <image> bash /tools/distro-test.sh archive
#
# `archive` runs only the plain archive and AppImage, for image-based systems whose package manager cannot install BuffrX
# (Bazzite, SteamOS); the ldd check still fails on every library the archive needs from the system.
set -euo pipefail
. /etc/os-release
mode=${1:-package}
echo "== $PRETTY_NAME"
case "$ID ${ID_LIKE:-}" in
  *fedora*) family=fedora ;;
  *arch*) family=arch ;;
  *suse*) family=suse ;;
  *debian*) family=debian ;;
  *) echo "no package list for $ID" >&2; exit 1 ;;
esac

case "$mode" in
  package|archive) ;;
  *) echo "usage: $0 [archive]" >&2; exit 2 ;;
esac

show_failure() { tail -20 /tmp/install.txt; exit 1; }

# Xvfb is test equipment, not a BuffrX dependency: archive mode adds only this to run the smoke test headless.
ensure_xvfb() {
  command -v Xvfb >/dev/null && return 0
  case "$family" in
    debian)
      export DEBIAN_FRONTEND=noninteractive
      apt-get update -q >/tmp/install.txt 2>&1
      apt-get install -qy --no-install-recommends xvfb >/tmp/install.txt 2>&1 || show_failure
      ;;
    fedora) dnf install -yq xorg-x11-server-Xvfb >/tmp/install.txt 2>&1 || show_failure ;;
    suse) zypper -nq --non-interactive install --no-recommends xorg-x11-server-Xvfb >/tmp/install.txt 2>&1 || show_failure ;;
    arch)
      pacman -Sy --noconfirm --quiet >/tmp/install.txt 2>&1
      pacman -S --noconfirm --quiet --needed xorg-server-xvfb >/tmp/install.txt 2>&1 || show_failure
      ;;
  esac
}

start_display() {
  [ -z "${screen:-}" ] || return 0
  export BUFFRX_DATA_ROOT=/tmp/data XDG_RUNTIME_DIR=/tmp/run HOME=/tmp/buffrx-home LIBGL_ALWAYS_SOFTWARE=1
  mkdir -p -m 700 "$XDG_RUNTIME_DIR" "$HOME"
  Xvfb :9 -screen 0 1280x720x24 >/dev/null 2>&1 &
  screen=$!
  trap 'kill $screen 2>/dev/null || true' EXIT
  sleep 2
}

smoke() {
  local program=$1 code=0
  DISPLAY=:9 timeout 90 dbus-run-session -- "$program" --package-smoke-test > /tmp/out.txt 2>&1 || code=$?
  grep -q BUFFRX_PACKAGE_SMOKE_OK /tmp/out.txt && [ $code = 0 ] || { tail -60 /tmp/out.txt; echo "exit $code"; exit 1; }
  tail -1 /tmp/out.txt
}

check_archive() {
  mkdir -p /buffrx
  tar -C /buffrx --strip-components=1 -xf /packages/BuffrX-*-linux-x86_64.tar.zst
  missing=$(ldd /buffrx/bin/* /buffrx/lib/*.so* /buffrx/lib/obs-modules/core/*.so 2>&1 | grep -E 'not found|error while loading' || true)
  if [ -n "$missing" ]; then echo "$missing"; exit 1; fi
  /buffrx/buffrx --version
}

smoke_archive() {
  ensure_xvfb
  start_display
  smoke /buffrx/buffrx
  # The AppImage unpacks itself where the kernel's FUSE is not allowed, as in here.
  cp /packages/BuffrX-*-linux-x86_64.AppImage /tmp/buffrx.AppImage
  APPIMAGE_EXTRACT_AND_RUN=1 /tmp/buffrx.AppImage --version
}

if [ "$mode" = archive ]; then
  check_archive
  smoke_archive
  echo "ARCHIVE_OK $PRETTY_NAME"
  exit 0
fi

case "$family" in
  debian)
    export DEBIAN_FRONTEND=noninteractive
    deb=$(ls /packages/buffrx_*_amd64.deb)
    apt-get update -q >/tmp/install.txt 2>&1
    apt-get install -qy --no-install-recommends "$deb" >/tmp/install.txt 2>&1 || show_failure
    apt-get install -qy --no-install-recommends xvfb dbus tar zstd desktop-file-utils appstream >/tmp/install.txt 2>&1 || show_failure
    ;;
  fedora)
    rpm=$(ls /packages/buffrx-*-1.x86_64.rpm)
    dnf install -y --setopt=install_weak_deps=False "$rpm" >/tmp/install.txt 2>&1 || show_failure
    dnf install -yq xorg-x11-server-Xvfb dbus-daemon tar zstd desktop-file-utils appstream >/tmp/install.txt 2>&1 || show_failure
    ;;
  suse)
    rpm=$(ls /packages/buffrx-*-1.x86_64.rpm)
    zypper -nq --no-gpg-checks --non-interactive install --no-recommends "$rpm" >/tmp/install.txt 2>&1 || show_failure
    zypper -nq --non-interactive install --no-recommends xorg-x11-server-Xvfb dbus-1-daemon tar zstd findutils desktop-file-utils AppStream >/tmp/install.txt 2>&1 || show_failure
    ;;
  arch)
    archpkg=$(ls /packages/buffrx-bin-*-1-x86_64.pkg.tar.zst)
    pacman -Sy --noconfirm --quiet >/tmp/install.txt 2>&1
    pacman -U --noconfirm "$archpkg" >/tmp/install.txt 2>&1 || show_failure
    pacman -S --noconfirm --quiet --needed xorg-server-xvfb dbus tar zstd desktop-file-utils appstream >/tmp/install.txt 2>&1 || show_failure
    ;;
esac

# The local package, installed above, carries its own dependencies and its own marker.
case "$family" in
  debian) marker=deb ;;
  fedora|suse) marker=rpm ;;
  arch) marker=arch ;;
esac
[ "$(cat /usr/lib/buffrx/package)" = "$marker" ] || { echo "package marker is '$(cat /usr/lib/buffrx/package)', expected $marker"; exit 1; }
echo "marker $marker"
[ "$(readlink /usr/bin/buffrx)" = /usr/lib/buffrx/bin/buffrx-engine ] || { echo "/usr/bin/buffrx is not the engine symlink"; exit 1; }
for file in /usr/share/applications/app.buffrx.BuffrX.desktop /usr/share/applications/app.buffrx.BuffrX.link.desktop \
            /usr/share/icons/hicolor/256x256/apps/app.buffrx.BuffrX.png /usr/share/metainfo/app.buffrx.BuffrX.metainfo.xml; do
  [ -f "$file" ] || { echo "missing $file"; exit 1; }
done

find /usr/lib/buffrx/licenses -type f | head -3
if [ "$family" = debian ]; then [ -f /usr/share/doc/buffrx/copyright ] || { echo "missing Debian copyright"; exit 1; }
else [ -f /usr/share/licenses/buffrx/BuffrX-GPL-2.0.txt ] || { echo "missing licenses folder"; exit 1; }; fi

missing=$(ldd /usr/lib/buffrx/bin/* /usr/lib/buffrx/lib/*.so* /usr/lib/buffrx/lib/obs-modules/core/*.so 2>&1 | grep -E 'not found|error while loading' || true)
if [ -n "$missing" ]; then echo "$missing"; exit 1; fi
/usr/bin/buffrx --version
desktop-file-validate /usr/share/applications/app.buffrx.BuffrX.desktop /usr/share/applications/app.buffrx.BuffrX.link.desktop
appstreamcli validate --no-net /usr/share/metainfo/app.buffrx.BuffrX.metainfo.xml

start_display
smoke /usr/bin/buffrx

# Updating over itself leaves the package in place.
case "$family" in
  debian) apt-get install -qy --no-install-recommends --reinstall "$deb" >/tmp/install.txt 2>&1 || show_failure ;;
  fedora) dnf reinstall -y --setopt=install_weak_deps=False "$rpm" >/tmp/install.txt 2>&1 || show_failure ;;
  suse) zypper -nq --no-gpg-checks --non-interactive install --no-recommends --force "$rpm" >/tmp/install.txt 2>&1 || show_failure ;;
  arch) pacman -U --noconfirm "$archpkg" >/tmp/install.txt 2>&1 || show_failure ;;
esac
[ "$(cat /usr/lib/buffrx/package)" = "$marker" ] || { echo "marker changed after reinstall"; exit 1; }
echo "reinstalled"

# The plain archive and the AppImage run beside the installed package.
check_archive
smoke_archive

# Removing the package removes everything it brought.
case "$family" in
  debian)
    apt-get purge -qy buffrx >/tmp/install.txt 2>&1 || show_failure
    if dpkg-query -W -f='${Status}\n' buffrx 2>/dev/null | grep -q 'install ok installed'; then echo "deb still installed"; exit 1; fi
    ;;
  fedora)
    dnf remove -y buffrx >/tmp/install.txt 2>&1 || show_failure
    [ -z "$(rpm -qa buffrx || true)" ] || { echo "rpm still installed"; exit 1; }
    ;;
  suse)
    zypper -nq --non-interactive remove buffrx >/tmp/install.txt 2>&1 || show_failure
    [ -z "$(rpm -qa buffrx || true)" ] || { echo "rpm still installed"; exit 1; }
    ;;
  arch)
    pacman -R --noconfirm buffrx-bin >/tmp/install.txt 2>&1 || show_failure
    [ -z "$(pacman -Q buffrx-bin 2>/dev/null || true)" ] || { echo "arch package still installed"; exit 1; }
    ;;
esac
/usr/bin/buffrx --version >/dev/null 2>&1 && { echo "/usr/bin/buffrx survived removal"; exit 1; } || true
left=$(find /usr -iname '*buffrx*' 2>/dev/null || true)
if [ -n "$left" ]; then echo "left behind after removal:"; echo "$left"; exit 1; fi
echo "reinstall and remove clean"

# The PKGBUILD builds the same package from the released archive; its .SRCINFO is the one makepkg prints.
if [ "$family" = arch ]; then
  pacman -S --noconfirm --quiet --needed fakeroot >/tmp/install.txt 2>&1 || show_failure
  id -u builder >/dev/null 2>&1 || useradd -m builder
  rm -rf /home/builder/pkg && mkdir -p /home/builder/pkg
  cp /packages/PKGBUILD /packages/.SRCINFO /packages/BuffrX-*.tar.zst /home/builder/pkg/
  chown -R builder:builder /home/builder/pkg
  printed=$(runuser -u builder -- bash -c 'cd /home/builder/pkg && makepkg --printsrcinfo')
  expected=$(cat /home/builder/pkg/.SRCINFO)
  [ "$printed" = "$expected" ] || { echo "PKGBUILD and .SRCINFO differ"; exit 1; }
  runuser -u builder -- bash -c 'cd /home/builder/pkg && makepkg -f' > /tmp/makepkg.txt 2>&1 || { tail -30 /tmp/makepkg.txt; exit 1; }
  built=$(ls /home/builder/pkg/buffrx-bin-*.pkg.tar.zst)
  pacman -U --noconfirm "$built" >/tmp/install.txt 2>&1 || show_failure
  [ "$(cat /usr/lib/buffrx/package)" = arch ] || { echo "PKGBUILD package marker wrong"; exit 1; }
  /usr/bin/buffrx --version
  pacman -R --noconfirm buffrx-bin >/tmp/install.txt 2>&1 || show_failure
  left=$(find /usr -iname '*buffrx*' 2>/dev/null || true)
  if [ -n "$left" ]; then echo "PKGBUILD files left behind:"; echo "$left"; exit 1; fi
  echo "PKGBUILD_OK"
fi
echo "DISTRO_OK $PRETTY_NAME"
