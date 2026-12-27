#!/usr/bin/env bash
# Builds what BuffrX links against on Linux: libobs 33.0.1 with only the modules the product loads, and FFmpeg.
#
#   tools/linux/build-runtime.sh <work folder> <prefix>
#
# The Linux half of tools/prepare-runtime.ps1. OBS publishes no Linux library to link, so this one compiles. Every library is
# the revision OBS itself pins for the Windows release of the same version (obs-deps 2026-10-23), so both systems record with
# the same code. A git revision names its own content; the OBS archive is checked against its SHA-256.
#
# Ubuntu 24.04 is the base: the C library it is built against is the oldest one the result runs on.
source "$(dirname "$0")/build-common.sh"

obs_version=33.0.1
obs_url="https://github.com/obsproject/obs-studio/releases/download/$obs_version/OBS-Studio-$obs_version-Sources.tar.gz"
obs_sha256=c8d3a8f69a0f17970ac0a8f2a2462f1bc4dacd324f6da0c4b408d442d4798913

[ -f "$prefix/lib/pkgconfig/libavcodec.pc" ] || bash "$root/tools/linux/build-libraries.sh" "$work" "$prefix"

[ -d "$prefix/imgui" ] || bash "$root/tools/linux/build-interface.sh" "$work" "$prefix"

echo "== libobs"
archive="$work/obs-$obs_version.tar.gz"
[ -f "$archive" ] || curl -fL --retry 3 --silent --show-error "$obs_url" -o "$archive"
echo "$obs_sha256  $archive" | sha256sum -c -
rm -rf "$work/obs"
mkdir "$work/obs"
tar -xzf "$archive" -C "$work/obs" --strip-components=1
# The module list, instead of a switch for each of the forty that are not wanted.
cp "$root/tools/linux/obs-modules.cmake" "$work/obs/plugins/CMakeLists.txt"
apply_patch() {
  local dir=$1 p=$2
  if command -v patch >/dev/null 2>&1; then
    patch -p1 --batch -d "$dir" < "$p"
  else
    git -C "$dir" apply "$p"
  fi
}
# BuffrX's changes to OBS's screen capture: all screens behind one portal question, a node by its name, a session that ended.
apply_patch "$work/obs" "$root/tools/linux/linux-pipewire.patch"
# Without hotkeys of its own to watch, libobs asks nobody for the keys: on X11 that was four questions, 40 times a second.
apply_patch "$work/obs" "$root/tools/linux/libobs-hotkeys.patch"
# The helper that writes a recording outlives a log-out long enough to finish the file.
apply_patch "$work/obs" "$root/tools/linux/obs-ffmpeg-mux.patch"
# A failing GPU texture encoder must not self-deadlock gpu_encode_thread or race with end_data_capture_thread.
apply_patch "$work/obs" "$root/tools/linux/libobs-gpu-encode-stop.patch"
# Sixteen audio tracks instead of six. Everything that includes the libobs headers is built against the new size.
apply_patch "$work/obs" "$root/tools/linux/libobs-16-tracks.patch"
# Two GL buffer unbinds from OBS 33.0.3.
apply_patch "$work/obs" "$root/tools/linux/libobs-gl-state.patch"
# A VAAPI surface is imported into OpenGL once, not once a frame.
apply_patch "$work/obs" "$root/tools/linux/obs-vaapi-surface-cache.patch"
# A sound server that goes away must not leave its callers waiting for ever.
apply_patch "$work/obs" "$root/tools/linux/linux-pulseaudio-reconnect.patch"
with_cmake obs -DOBS_VERSION_OVERRIDE="$obs_version" -DENABLE_FRONTEND=OFF -DENABLE_SCRIPTING=OFF -DENABLE_WAYLAND=ON \
  -DENABLE_PULSEAUDIO=ON -DENABLE_NEW_MPEGTS_OUTPUT=OFF -DENABLE_RELOCATABLE=ON
cmake --install "$work/obs-build" --component Development

echo "== game layer"
bash "$root/tools/linux/build-game-layer.sh" "$work" "$prefix"

echo "== web decoder"
bash "$root/tools/linux/build-web-decoder.sh" "$work" "$prefix"

echo "== check"
# Every file looks for its libraries where the package keeps them, wherever it is unpacked.
find "$prefix/lib" -maxdepth 1 -type f -name '*.so*' -exec patchelf --set-rpath '$ORIGIN' {} +
patchelf --set-rpath '$ORIGIN/..' "$prefix/lib/gstreamer-1.0/libgstlibav.so"
find "$prefix/lib/obs-modules/core" -type f -name '*.so*' -exec patchelf --set-rpath '$ORIGIN/../..' {} +
patchelf --set-rpath '$ORIGIN/../lib' "$prefix/bin/obs-ffmpeg-mux" "$prefix/bin/ffmpeg" "$prefix/bin/ffprobe"
missing=$(for file in "$prefix"/lib/*.so "$prefix"/lib/obs-modules/core/*.so "$prefix"/lib/gstreamer-1.0/*.so "$prefix"/bin/obs-ffmpeg-mux; do ldd "$file" | sed -n "s|\(.*\) => not found|$(basename "$file") needs\1|p"; done)
[ -z "$missing" ] || { echo "$missing" >&2; exit 1; }
for module in linux-capture linux-pipewire linux-pulseaudio obs-ffmpeg obs-nvenc obs-qsv11 obs-x264 image-source obs-filters linux-game-capture; do
  [ -f "$prefix/lib/obs-modules/core/$module.so" ] || { echo "$module was not built" >&2; exit 1; }
done
for library in libbuffrx_game_vk.so libbuffrx_game_gl.so; do
  [ -f "$prefix/lib/game/$library" ] || { echo "game layer $library was not built" >&2; exit 1; }
done
printf 'obs %s\nffmpeg 8.1.2\nx264 r3106\nsvt-av1 2.3.0\naom 3.13.1\nlibvpl 2.14.0\nnv-codec-headers 13.0.19.0\nsdl 3.4.22\ngst-libav 1.26.11\nimgui 1.92.9b\njetbrains-mono 2.304\ngame-layer %s\n' "$obs_version" "$(sed -n 's/^vkcapture_commit=//p' "$root/tools/linux/build-game-layer.sh")" > "$prefix/runtime-pin.txt"
du -sh "$prefix"
