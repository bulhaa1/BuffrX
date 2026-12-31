#!/usr/bin/env bash
# Puts together what a person installs, from a built runtime folder: a plain archive, an AppImage and the distribution packages
# (.deb, .rpm, Arch package plus its PKGBUILD), all from the same staged folder.
#
#   tools/linux/package.sh <runtime folder> <output folder>
#
# The programs find everything from their own place, so the folder can lie anywhere. The desktop's own parts (graphics driver,
# PipeWire, D-Bus, WebKitGTK for the editor) come from the system.
set -euo pipefail
runtime=$(realpath "${1:?runtime folder}")
out=$(realpath -m "${2:?output folder}")
root=$(realpath "$(dirname "$0")/../..")
version="${BUFFRX_PACKAGE_VERSION:-$(sed -n 's/^#define BUFFRX_VERSION "\([^"]*\)".*/\1/p' "$root/src/version.h")}"
[ -n "$version" ] || { echo "no version in src/version.h" >&2; exit 1; }
# Pre-release versions (e.g. 0.8.0-beta.1) need native sorting tokens so each package manager upgrades cleanly to 0.8.0:
# Debian and RPM use '~' (0.8.0~beta.1 < 0.8.0); Arch forbids '-' and sorts 0.8.0beta1 < 0.8.0beta2 < 0.8.0.
deb_version="${version/-/\~}"
rpm_version="${version/-/\~}"
if [[ "$version" == *-* ]]; then
  arch_base="${version%%-*}"
  arch_pre="${version#*-}"
  arch_version="${arch_base}${arch_pre//[.-]/}"
else
  arch_version="$version"
fi
name="BuffrX-$version-linux-x86_64"
stage="$out/$name"
work="$out/build"
rm -rf "$out"
mkdir -p "$stage/bin" "$stage/lib/obs-modules" "$stage/share/obs" "$stage/licenses" "$out/download"

for program in buffrx-engine buffrx-ui buffrx-share obs-ffmpeg-mux obs-nvenc-test; do install -m755 "$runtime/bin/$program" "$stage/bin/"; done
# Each library once, under the name programs ask for.
for library in avcodec avdevice avfilter avformat avutil obs obs-opengl swresample swscale vpl; do
  for link in "$runtime/lib/lib$library.so".*; do
    [ "$(basename "$link")" = "$(patchelf --print-soname "$link")" ] && install -m755 "$(realpath "$link")" "$stage/lib/$(basename "$link")"
  done
done
install -m755 "$runtime/lib/libobs-opengl.so" "$stage/lib/"  # loaded by this name
# Not on every desktop, and needed before anything starts (libobs's noise filter).
install -m755 "$(ldconfig -p | sed -n 's/.*libspeexdsp\.so\.1 .*x86-64.* => //p' | head -1)" "$stage/lib/libspeexdsp.so.1"
cp -r "$runtime/lib/obs-modules/." "$stage/lib/obs-modules/"
cp -r "$runtime/lib/game" "$stage/lib/"  # what a game started with buffrx-game loads (game_layer.cpp)
cp -r "$runtime/lib/gstreamer-1.0" "$stage/lib/"  # H.264 and HEVC for the page on systems without them (src-tauri main.rs)
cp -r "$runtime/share/obs/." "$stage/share/obs/"
cp -r "$runtime/data" "$stage/"
# The languages (locales/README.md): the words, the flags and the letters JetBrains Mono does not have.
mkdir -p "$stage/data/buffrx/locales"
for file in "$root"/locales/*.json; do
  case "${file##*/}" in source.json | notes.json | xx.json) ;; *) cp "$file" "$stage/data/buffrx/locales/" ;; esac
done
cp -r "$root"/locales/flags "$root"/locales/fonts "$stage/data/buffrx/locales/"

strip --strip-unneeded "$stage"/bin/* "$stage"/lib/*.so* "$stage"/lib/obs-modules/core/*.so "$stage"/lib/gstreamer-1.0/*.so
find "$stage/lib/game" -name '*.so' -exec strip --strip-unneeded {} +
patchelf --set-rpath '$ORIGIN/../lib' "$stage"/bin/buffrx-engine "$stage"/bin/obs-ffmpeg-mux "$stage"/bin/obs-nvenc-test
patchelf --set-rpath '$ORIGIN' "$stage"/lib/*.so*
patchelf --set-rpath '$ORIGIN/../..' "$stage"/lib/obs-modules/core/*.so
patchelf --set-rpath '$ORIGIN/..' "$stage"/lib/gstreamer-1.0/*.so

cp "$root/src/platform/linux/package/"*.desktop "$stage/"
python3 "$root/tools/l10n.py" desktop "$stage/app.buffrx.BuffrX.desktop"
cp "$root/src/platform/linux/package/app.buffrx.BuffrX.metainfo.xml" "$stage/"
cp "$root/src-tauri/icons/icon.png" "$stage/app.buffrx.BuffrX.png"
ln -s bin/buffrx-engine "$stage/buffrx"

# The texts of everything inside, at the revisions tools/linux/build-*.sh pins.
cp "$root/LICENSE" "$stage/licenses/BuffrX-GPL-2.0.txt"
cp "$runtime/imgui/LICENSE.txt" "$stage/licenses/DearImGui-MIT.txt"
licence() { curl -fL --retry 3 --silent --show-error "$2" -o "$stage/licenses/$1.txt"; }
licence OBS-GPL-2.0 https://raw.githubusercontent.com/obsproject/obs-studio/33.0.1/COPYING
licence FFmpeg-GPL-2.0 https://raw.githubusercontent.com/FFmpeg/FFmpeg/n8.1.2/COPYING.GPLv2
licence FFmpeg-LGPL-2.1 https://raw.githubusercontent.com/FFmpeg/FFmpeg/n8.1.2/COPYING.LGPLv2.1
licence x264-GPL-2.0 https://raw.githubusercontent.com/mirror/x264/eaa68fad9e5d201d42fde51665f2d137ae96baf0/COPYING
licence gst-libav-LGPL-2.1 https://raw.githubusercontent.com/GStreamer/gst-libav/1.19.2/COPYING
licence SDL-Zlib https://raw.githubusercontent.com/libsdl-org/SDL/release-3.4.22/LICENSE.txt
licence libvpl-MIT https://raw.githubusercontent.com/intel/libvpl/v2.14.0/LICENSE
licence aom-BSD-2 https://aomedia.googlesource.com/aom/+/refs/tags/v3.13.1/LICENSE?format=TEXT
base64 -d "$stage/licenses/aom-BSD-2.txt" > "$out/download/aom" && mv "$out/download/aom" "$stage/licenses/aom-BSD-2.txt"
cp /usr/share/doc/libspeexdsp1/copyright "$stage/licenses/SpeexDSP-BSD-3.txt"
licence obs-vkcapture-GPL-2.0 https://raw.githubusercontent.com/nowrep/obs-vkcapture/4e3cc672e54aebf5e6c23af00bb58c3b5aa7a0b6/LICENSE
licence SVT-AV1-BSD-3 https://gitlab.com/AOMediaCodec/SVT-AV1/-/raw/v2.3.0/LICENSE.md
python3 "$root/tools/linux/third-party-notices.py" "$stage/licenses"

# Confirm the packaged FFmpeg matches the GPL-2.0-or-later package licence.
grep -aFq 'libavcodec license: GPL version 2 or later' "$stage/lib/libavcodec.so."* || { echo "packaged libavcodec is not GPL-2.0-or-later" >&2; exit 1; }
! grep -aFq 'GPL version 3' "$stage/lib/libavcodec.so."* || { echo "packaged libavcodec reports GPL version 3" >&2; exit 1; }

# Built on this system, so this is the oldest C library the result runs on: said out loud, because it decides who can use it.
objdump -T "$stage"/bin/* "$stage"/lib/*.so* 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1

# The marker names the way BuffrX was installed; the updater reads it from the package root.
printf 'archive\n' > "$stage/package"
tar -C "$out" --sort=name --owner=0 --group=0 -caf "$out/$name.tar.zst" "$name"
tar_sha256=$(sha256sum "$out/$name.tar.zst" | cut -d' ' -f1)

printf 'appimage\n' > "$stage/package"
install -m755 "$root/tools/linux/AppRun" "$stage/AppRun"
ln -s app.buffrx.BuffrX.png "$stage/.DirIcon"
start="$out/download/runtime"
curl -fL --retry 3 --silent --show-error https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64 -o "$start"
echo "2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d  $start" | sha256sum -c -
mksquashfs "$stage" "$out/download/files" -root-owned -noappend -comp zstd -quiet -no-progress
cat "$start" "$out/download/files" > "$out/$name.AppImage"
chmod +x "$out/$name.AppImage"
rm -rf "$out/download"

# The system packages all keep the same files under /usr/lib/buffrx and add the desktop's own places.
pkgroot="$work/root"
mkdir -p "$work" "$pkgroot/usr/lib/buffrx" "$pkgroot/usr/bin" "$pkgroot/usr/share/applications" \
  "$pkgroot/usr/share/icons/hicolor/256x256/apps" "$pkgroot/usr/share/metainfo"
cp -a "$stage"/{bin,lib,share,data,licenses} "$pkgroot/usr/lib/buffrx/"
ln -s /usr/lib/buffrx/bin/buffrx-engine "$pkgroot/usr/bin/buffrx"
install -m644 "$stage/app.buffrx.BuffrX.desktop" "$stage/app.buffrx.BuffrX.link.desktop" "$pkgroot/usr/share/applications/"
install -m644 "$stage/app.buffrx.BuffrX.png" "$pkgroot/usr/share/icons/hicolor/256x256/apps/"
install -m644 "$stage/app.buffrx.BuffrX.metainfo.xml" "$pkgroot/usr/share/metainfo/"

# Debian and Ubuntu: licences in the doc folder, with copyright as Debian expects.
printf 'deb\n' > "$pkgroot/usr/lib/buffrx/package"
mkdir -p "$pkgroot/usr/share/doc/buffrx" "$pkgroot/DEBIAN"
cp -a "$pkgroot/usr/lib/buffrx/licenses/." "$pkgroot/usr/share/doc/buffrx/"
cp "$pkgroot/usr/lib/buffrx/licenses/BuffrX-GPL-2.0.txt" "$pkgroot/usr/share/doc/buffrx/copyright"
deb_size=$(du -sk "$pkgroot/usr" | cut -f1)
deb_depends='libc6 (>= 2.39), libcurl4t64 | libcurl4, libgnutls30t64 | libgnutls30, libglib2.0-0t64 | libglib2.0-0,
 libpulse0, libpipewire-0.3-0t64 | libpipewire-0.3-0, libva2, libva-drm2, libx11-6, libx11-xcb1, libxrandr2, libxcb-composite0,
 libxcb-dri3-0, libxcb-randr0, libxcb-res0, libxcb-shm0, libxcb-xfixes0, libxcb-xinerama0, libxcb-xinput0,
 libwayland-client0, libwayland-egl1, libdrm2, libegl1, libgl1, libopengl0, libgl1-mesa-dri, libpci3,
 libjansson4, libxkbcommon0, libwebkit2gtk-4.1-0, gstreamer1.0-plugins-base, gstreamer1.0-plugins-good,
 gstreamer1.0-plugins-bad, gstreamer1.0-libav, xdg-utils'
cat > "$pkgroot/DEBIAN/control" <<EOF
Package: buffrx
Version: $deb_version
Section: video
Priority: optional
Architecture: amd64
Maintainer: BuffrX <noreply@buffrx.app>
Installed-Size: $deb_size
Depends: $deb_depends
Recommends: pipewire, xdg-desktop-portal, mesa-va-drivers, intel-media-va-driver-non-free | intel-media-va-driver
Homepage: https://buffrx.app
Description: game clip recorder
 BuffrX keeps the last moments of your game and saves them as a clip.
EOF
chmod 644 "$pkgroot/DEBIAN/control"
cat > "$pkgroot/DEBIAN/postinst" <<'EOF'
#!/bin/sh
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database -q /usr/share/applications || true
fi
exit 0
EOF
cat > "$pkgroot/DEBIAN/postrm" <<'EOF'
#!/bin/sh
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database -q /usr/share/applications || true
fi
exit 0
EOF
chmod 755 "$pkgroot/DEBIAN/postinst" "$pkgroot/DEBIAN/postrm"
dpkg-deb --root-owner-group -Zxz --build "$pkgroot" "$out/buffrx_${deb_version}_amd64.deb"
rm -rf "$pkgroot/DEBIAN" "$pkgroot/usr/share/doc"
chmod 755 "$pkgroot" "$pkgroot/usr" "$pkgroot/usr/lib" "$pkgroot/usr/lib/buffrx"

# RPM, one file for Fedora and openSUSE: licences in /usr/share/licenses.
printf 'rpm\n' > "$pkgroot/usr/lib/buffrx/package"
mkdir -p "$pkgroot/usr/share/licenses/buffrx"
cp -a "$pkgroot/usr/lib/buffrx/licenses/." "$pkgroot/usr/share/licenses/buffrx/"
rpmtop="$work/rpm"
mkdir -p "$rpmtop/SOURCES" "$rpmtop/SPECS" "$rpmtop/BUILD" "$rpmtop/RPMS" "$rpmtop/SRPMS"
tar -C "$pkgroot" --owner=root --group=root -cf "$rpmtop/SOURCES/buffrx-root.tar" .
sed "s/@VERSION@/$rpm_version/g" "$root/src/platform/linux/package/buffrx.spec.in" > "$rpmtop/SPECS/buffrx.spec"
rpmbuild --define "_topdir $rpmtop" -bb "$rpmtop/SPECS/buffrx.spec" > "$work/rpmbuild.log" 2>&1 || { tail -40 "$work/rpmbuild.log"; exit 1; }
cp "$rpmtop/RPMS/x86_64/buffrx-${rpm_version}-1.x86_64.rpm" "$out/"

# Arch Linux package and the PKGBUILD that builds the same layout from the released archive.
printf 'arch\n' > "$pkgroot/usr/lib/buffrx/package"
arch_size=$(du -sb "$pkgroot/usr" | cut -f1)
cat > "$pkgroot/.PKGINFO" <<EOF
pkgname = buffrx-bin
pkgbase = buffrx-bin
pkgver = $arch_version-1
pkgdesc = Keeps the last moments of your game and saves them as a clip
url = https://buffrx.app
builddate = $(date -u +%s)
packager = BuffrX <noreply@buffrx.app>
size = $arch_size
arch = x86_64
license = GPL-2.0-or-later
depend = webkit2gtk-4.1
depend = gst-plugins-base
depend = gst-plugins-good
depend = gst-plugins-bad
depend = gst-libav
depend = gst-plugin-va
depend = curl
depend = gnutls
depend = glib2
depend = libpulse
depend = libpipewire
depend = libva
depend = libx11
depend = libxrandr
depend = libxcb
depend = wayland
depend = libdrm
depend = mesa
depend = libglvnd
depend = pciutils
depend = jansson
depend = libxkbcommon
depend = xdg-utils
optdepend = xdg-desktop-portal: screen capture on Wayland
optdepend = pipewire-pulse: audio from PipeWire
optdepend = lib32-vulkan-icd-loader: 32-bit Vulkan game capture
optdepend = lib32-libglvnd: 32-bit OpenGL game capture
provides = buffrx
conflict = buffrx
EOF
tar -C "$pkgroot" --sort=name --owner=0 --group=0 --numeric-owner -caf "$out/buffrx-bin-${arch_version}-1-x86_64.pkg.tar.zst" .PKGINFO usr
rm -f "$pkgroot/.PKGINFO"
sed -e "s/@ARCH_VERSION@/$arch_version/g" -e "s/@VERSION@/$version/g" -e "s/@TAR_SHA256@/$tar_sha256/g" "$root/src/platform/linux/package/PKGBUILD.in" > "$out/PKGBUILD"
cat > "$out/.SRCINFO" <<EOF
pkgbase = buffrx-bin
	pkgdesc = Keeps the last moments of your game and saves them as a clip
	pkgver = $arch_version
	pkgrel = 1
	url = https://buffrx.app
	arch = x86_64
	license = GPL-2.0-or-later
	depends = webkit2gtk-4.1
	depends = gst-plugins-base
	depends = gst-plugins-good
	depends = gst-plugins-bad
	depends = gst-libav
	depends = gst-plugin-va
	depends = curl
	depends = gnutls
	depends = glib2
	depends = libpulse
	depends = libpipewire
	depends = libva
	depends = libx11
	depends = libxrandr
	depends = libxcb
	depends = wayland
	depends = libdrm
	depends = mesa
	depends = libglvnd
	depends = pciutils
	depends = jansson
	depends = libxkbcommon
	depends = xdg-utils
	optdepends = xdg-desktop-portal: screen capture on Wayland
	optdepends = pipewire-pulse: audio from PipeWire
	optdepends = lib32-vulkan-icd-loader: 32-bit Vulkan game capture
	optdepends = lib32-libglvnd: 32-bit OpenGL game capture
	provides = buffrx
	conflicts = buffrx
	options = !strip
	options = !debug
	source = https://github.com/bulhaa1/BuffrX/releases/download/v$version/BuffrX-$version-linux-x86_64.tar.zst
	sha256sums = $tar_sha256

pkgname = buffrx-bin
EOF

# The one command the README gives: the AppImage, and the libraries the packages above ask for.
deb_libraries=$(printf '%s' "$deb_depends" | tr '\n' ' ' | sed -E 's/ *\([^)]*\)//g; s/ *\| */|/g; s/,/ /g; s/ +/ /g; s/libc6 //; s/^ //; s/ $//')
rpm_names() { sed -n "s/^$1: //p" "$root/src/platform/linux/package/buffrx.spec.in" | tr -d '\r' | sed -E 's/^\(([^ ]+) or ([^ ]+)\)$/\1|\2/' | tr '\n' ' '; }
rpm_libraries=$(rpm_names Requires)
rpm_extras=$(rpm_names Recommends)
arch_libraries=$(sed -n 's/^\tdepends = //p' "$out/.SRCINFO" | tr '\n' ' ')
sed -e "s/@VERSION@/$version/g" -e "s/@SHA256@/$(sha256sum "$out/$name.AppImage" | cut -d' ' -f1)/" -e "s#@DEB_LIBRARIES@#$deb_libraries fuse3#" \
  -e "s#@RPM_LIBRARIES@#${rpm_libraries}fuse3#" -e "s#@RPM_EXTRAS@#${rpm_extras% }#" -e "s#@ARCH_LIBRARIES@#${arch_libraries}fuse3#" -e 's/\r$//' \
  "$root/src/platform/linux/package/install.sh.in" > "$out/install.sh"
bash -n "$out/install.sh"
! grep -q '@[A-Z_0-9]*@' "$out/install.sh" || { echo "install.sh has a blank that was not filled in" >&2; exit 1; }

rm -rf "$work" "$stage"
files=("install.sh" "$name.tar.zst" "$name.AppImage" "buffrx_${deb_version}_amd64.deb" "buffrx-${rpm_version}-1.x86_64.rpm"
       "buffrx-bin-${arch_version}-1-x86_64.pkg.tar.zst" "PKGBUILD" ".SRCINFO")
(cd "$out" && sha256sum "${files[@]}" > SHA256SUMS && ls -l && cat SHA256SUMS)
