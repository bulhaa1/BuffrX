#!/usr/bin/env bash
# Builds the corresponding-source archive required by GPL-2.0-or-later / LGPL-2.1 for the Linux packages:
# pinned and patched OBS Studio, FFmpeg, x264, obs-vkcapture (game layer) and gst-libav, plus our build scripts.
#
#   tools/linux/make-source-archive.sh <work folder> <output folder>
#
# Pins are read directly from tools/linux/build-*.sh so the source archive never drifts from the binaries.
set -euo pipefail

work=$(realpath -m "${1:?work folder}")
out=$(realpath -m "${2:?output folder}")
root=$(realpath "$(dirname "$0")/../..")

version="${BUFFRX_PACKAGE_VERSION:-$(sed -n 's/^#define BUFFRX_VERSION "\([^"]*\)".*/\1/p' "$root/src/version.h")}"
[ -n "$version" ] || { echo "no version in src/version.h" >&2; exit 1; }

stage_name="BuffrX-$version-linux-third-party-sources"
stage="$work/$stage_name"
rm -rf "$stage"
mkdir -p "$stage/build-scripts" "$out"

extract_pin() {
  local file=$1 name=$2
  awk -v n="$name" '$1=="fetch" && $2==n { print $3, $4, $5; exit }' "$file"
}

fetch_clean() {
  local name=$1 url=$2 commit=$3 tag=${4:-}
  local cache="$work/cache/$name"
  if [ "$(git -C "$cache" rev-parse HEAD 2>/dev/null || true)" != "$commit" ]; then
    rm -rf "$cache"
    mkdir -p "$work/cache"
    git init -q "$cache"
    git -C "$cache" fetch -q --depth 1 "$url" "$commit" || git -C "$cache" fetch -q --depth 1 "$url" "refs/tags/${tag:?no tag for $name}"
    git -C "$cache" -c advice.detachedHead=false checkout -q FETCH_HEAD
    [ "$(git -C "$cache" rev-parse HEAD)" = "$commit" ] || { echo "$name commit mismatch" >&2; exit 1; }
  fi
  mkdir -p "$stage/$name"
  git -C "$cache" archive --format=tar HEAD | tar -x -C "$stage/$name"
}

echo "== fetching pinned GPL/LGPL sources for BuffrX $version"

# 1. OBS Studio 33.0.1 (GPL-2.0-or-later) + BuffrX patches applied
obs_version=$(sed -n 's/^obs_version=//p' "$root/tools/linux/build-runtime.sh")
obs_sha256=$(sed -n 's/^obs_sha256=//p' "$root/tools/linux/build-runtime.sh")
obs_url="https://github.com/obsproject/obs-studio/releases/download/$obs_version/OBS-Studio-$obs_version-Sources.tar.gz"
obs_tar="$work/cache/obs-$obs_version.tar.gz"
mkdir -p "$work/cache"
[ -f "$obs_tar" ] || curl -fL --retry 3 --silent --show-error "$obs_url" -o "$obs_tar"
echo "$obs_sha256  $obs_tar" | sha256sum -c -
mkdir -p "$stage/obs-studio-$obs_version"
tar -xzf "$obs_tar" -C "$stage/obs-studio-$obs_version" --strip-components=1
cp "$root/tools/linux/obs-modules.cmake" "$stage/obs-studio-$obs_version/plugins/CMakeLists.txt"
apply_patch() {
  local dir=$1 p=$2
  if command -v patch >/dev/null 2>&1; then
    patch -p1 --batch -d "$dir" < "$p"
  else
    git -C "$dir" apply "$p"
  fi
}

apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/linux-pipewire.patch"
apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/libobs-hotkeys.patch"
apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/obs-ffmpeg-mux.patch"
apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/libobs-gpu-encode-stop.patch"
apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/libobs-16-tracks.patch"
apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/libobs-gl-state.patch"
apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/obs-vaapi-surface-cache.patch"
apply_patch "$stage/obs-studio-$obs_version" "$root/tools/linux/linux-pulseaudio-reconnect.patch"

# 2. FFmpeg (GPL-2.0-or-later)
read -r ff_url ff_commit ff_tag <<< "$(extract_pin "$root/tools/linux/build-libraries.sh" ffmpeg)"
fetch_clean ffmpeg "$ff_url" "$ff_commit" "${ff_tag:-}"

# 3. x264 (GPL-2.0-or-later)
read -r x264_url x264_commit x264_tag <<< "$(extract_pin "$root/tools/linux/build-libraries.sh" x264)"
fetch_clean x264 "$x264_url" "$x264_commit" "${x264_tag:-}"

# 4. obs-vkcapture / BuffrX game layer (GPL-2.0-or-later) + BuffrX patch applied
vk_commit=$(sed -n 's/^vkcapture_commit=//p' "$root/tools/linux/build-game-layer.sh")
fetch_clean obs-vkcapture https://github.com/nowrep/obs-vkcapture "$vk_commit"
apply_patch "$stage/obs-vkcapture" "$root/tools/linux/game-layer.patch"

# 5. gst-libav (LGPL-2.1-or-later) + BuffrX 1-line compat edit applied
gst_version=$(sed -n 's/^version=\([0-9.]*\).*/\1/p' "$root/tools/linux/build-web-decoder.sh")
gst_sha256=$(sed -n 's/^sha256=//p' "$root/tools/linux/build-web-decoder.sh")
gst_tar="$work/cache/gst-libav-$gst_version.tar.xz"
[ -f "$gst_tar" ] || curl -fL --retry 3 --silent --show-error "https://gstreamer.freedesktop.org/src/gst-libav/gst-libav-$gst_version.tar.xz" -o "$gst_tar"
echo "$gst_sha256  $gst_tar" | sha256sum -c -
mkdir -p "$stage/gst-libav-$gst_version"
tar -xJf "$gst_tar" -C "$stage/gst-libav-$gst_version" --strip-components=1
sed -i '/GRAY10_LE16/d' "$stage/gst-libav-$gst_version/ext/libav/gstavcodecmap.c"

# Copy our build scripts, patches and licence text alongside the patched sources.
cp "$root/LICENSE" "$stage/BuffrX-GPL-2.0.txt"
cp "$root/tools/linux"/build-*.sh "$root/tools/linux/obs-modules.cmake" "$root/tools/linux"/*.patch "$stage/build-scripts/"

cat > "$stage/README-SOURCES.txt" <<EOF
Corresponding third-party GPL/LGPL source code for BuffrX $version (Linux x86_64)

Included (already pinned and patched exactly as compiled into the release binaries):
- obs-studio-$obs_version/   GPL-2.0-or-later (sha256: $obs_sha256)
    Patched with build-scripts/{obs-modules.cmake,linux-pipewire.patch,libobs-hotkeys.patch,obs-ffmpeg-mux.patch,libobs-gpu-encode-stop.patch,libobs-16-tracks.patch,libobs-gl-state.patch,obs-vaapi-surface-cache.patch,linux-pulseaudio-reconnect.patch}
- ffmpeg/                    GPL-2.0-or-later (commit $ff_commit, built with --enable-gpl, no --enable-version3)
- x264/                      GPL-2.0-or-later (commit $x264_commit)
- obs-vkcapture/             GPL-2.0-or-later (commit $vk_commit)
    Patched with build-scripts/game-layer.patch
- gst-libav-$gst_version/    LGPL-2.1-or-later (sha256: $gst_sha256)
    Edited for GStreamer 1.24 header compatibility (GRAY10_LE16 line removed)

BuffrX's own source code is published at https://github.com/bulhaa1/BuffrX (tag v$version).
Build instructions and scripts are in build-scripts/.
EOF

archive="$out/$stage_name.tar.zst"
echo "== archiving $archive"
tar -C "$work" --sort=name --owner=0 --group=0 -caf "$archive" "$stage_name"
(cd "$out" && sha256sum "$(basename "$archive")" > "$(basename "$archive").sha256" && ls -lh "$(basename "$archive")")
rm -rf "$stage"
