#!/usr/bin/env bash
# Puts together what a person installs, from a built runtime folder: a plain archive and an AppImage with the same content.
#
#   tools/linux/package.sh <runtime folder> <output folder>
#
# The programs find everything from their own place, so the folder can lie anywhere. The desktop's own parts (graphics driver,
# PipeWire, D-Bus, WebKitGTK for the editor) come from the system.
set -euo pipefail
runtime=$(realpath "${1:?runtime folder}")
out=$(realpath -m "${2:?output folder}")
root=$(realpath "$(dirname "$0")/../..")
version=$(sed -n 's/^#define BUFFRX_VERSION "\([0-9.]*\)".*/\1/p' "$root/src/version.h")
[ -n "$version" ] || { echo "no version in src/version.h" >&2; exit 1; }
name="BuffrX-$version-linux-x86_64"
stage="$out/$name"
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
cp -r "$runtime/share/obs/." "$stage/share/obs/"
cp -r "$runtime/data" "$stage/"

strip --strip-unneeded "$stage"/bin/* "$stage"/lib/*.so* "$stage"/lib/obs-modules/core/*.so
patchelf --set-rpath '$ORIGIN/../lib' "$stage"/bin/buffrx-engine "$stage"/bin/obs-ffmpeg-mux "$stage"/bin/obs-nvenc-test
patchelf --set-rpath '$ORIGIN' "$stage"/lib/*.so*
patchelf --set-rpath '$ORIGIN/../..' "$stage"/lib/obs-modules/core/*.so

cp "$root/src/platform/linux/package/"*.desktop "$stage/"
cp "$root/src-tauri/icons/icon.png" "$stage/app.buffrx.BuffrX.png"
ln -s bin/buffrx-engine "$stage/buffrx"

# The texts of everything inside, at the revisions tools/linux/build-*.sh pins. The Rust crates' and the page's own notices are
# still to come: no release leaves without them.
cp "$root/LICENSE" "$stage/licenses/BuffrX-GPL-2.0.txt"
cp "$runtime/imgui/LICENSE.txt" "$stage/licenses/DearImGui-MIT.txt"
licence() { curl -fL --retry 3 --silent --show-error "$2" -o "$stage/licenses/$1.txt"; }
licence OBS-GPL-2.0 https://raw.githubusercontent.com/obsproject/obs-studio/33.0.1/COPYING
licence FFmpeg-GPL-2.0 https://raw.githubusercontent.com/FFmpeg/FFmpeg/n8.1.2/COPYING.GPLv2
licence FFmpeg-LGPL-2.1 https://raw.githubusercontent.com/FFmpeg/FFmpeg/n8.1.2/COPYING.LGPLv2.1
licence SDL-Zlib https://raw.githubusercontent.com/libsdl-org/SDL/release-3.4.22/LICENSE.txt
licence libvpl-MIT https://raw.githubusercontent.com/intel/libvpl/v2.14.0/LICENSE
licence aom-BSD-2 https://aomedia.googlesource.com/aom/+/refs/tags/v3.13.1/LICENSE?format=TEXT
base64 -d "$stage/licenses/aom-BSD-2.txt" > "$out/download/aom" && mv "$out/download/aom" "$stage/licenses/aom-BSD-2.txt"
cp /usr/share/doc/libspeexdsp1/copyright "$stage/licenses/SpeexDSP-BSD-3.txt"
licence SVT-AV1-BSD-3 https://gitlab.com/AOMediaCodec/SVT-AV1/-/raw/v2.3.0/LICENSE.md

# Built on this system, so this is the oldest C library the result runs on: said out loud, because it decides who can use it.
objdump -T "$stage"/bin/* "$stage"/lib/*.so* 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1

tar -C "$out" --sort=name --owner=0 --group=0 -caf "$out/$name.tar.zst" "$name"

install -m755 "$root/tools/linux/AppRun" "$stage/AppRun"
ln -s app.buffrx.BuffrX.png "$stage/.DirIcon"
start="$out/download/runtime"
curl -fL --retry 3 --silent --show-error https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64 -o "$start"
echo "2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d  $start" | sha256sum -c -
mksquashfs "$stage" "$out/download/files" -root-owned -noappend -comp zstd -quiet -no-progress
cat "$start" "$out/download/files" > "$out/$name.AppImage"
chmod +x "$out/$name.AppImage"
rm -rf "$out/download" "$stage"
(cd "$out" && sha256sum "$name".* > SHA256SUMS && ls -l && cat SHA256SUMS)
