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
set -euo pipefail

work=$(realpath -m "${1:?work folder}")
prefix=$(realpath -m "${2:?prefix}")
root=$(realpath "$(dirname "$0")/../..")
jobs=$(nproc)
mkdir -p "$work" "$prefix"

obs_version=33.0.1
obs_url="https://github.com/obsproject/obs-studio/releases/download/$obs_version/OBS-Studio-$obs_version-Sources.tar.gz"
obs_sha256=c8d3a8f69a0f17970ac0a8f2a2462f1bc4dacd324f6da0c4b408d442d4798913

export PKG_CONFIG_PATH="$prefix/lib/pkgconfig"
export CFLAGS="-O2 -fPIC" CXXFLAGS="-O2 -fPIC"

# fetch <name> <url> <commit> [tag]: the tag is for a server that will not hand out a bare commit; the commit decides either way.
fetch() {
  local folder="$work/$1"
  [ "$(git -C "$folder" rev-parse HEAD 2>/dev/null)" = "$3" ] && return
  rm -rf "$folder"
  git init -q "$folder"
  git -C "$folder" fetch -q --depth 1 "$2" "$3" || git -C "$folder" fetch -q --depth 1 "$2" "refs/tags/${4:?no tag to try for $1}"
  git -C "$folder" -c advice.detachedHead=false checkout -q FETCH_HEAD
  [ "$(git -C "$folder" rev-parse HEAD)" = "$3" ] || { echo "$1 is not the pinned revision" >&2; exit 1; }
}

with_cmake() {
  local name=$1
  shift
  cmake -S "$work/$name" -B "$work/$name-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@"
  cmake --build "$work/$name-build" -j "$jobs"
  cmake --install "$work/$name-build"
}

echo "== encoders and decoders"
fetch nv-codec-headers https://github.com/FFmpeg/nv-codec-headers.git e844e5b26f46bb77479f063029595293aa8f812d
make -C "$work/nv-codec-headers" PREFIX="$prefix" install

fetch x264 https://github.com/mirror/x264.git eaa68fad9e5d201d42fde51665f2d137ae96baf0
(cd "$work/x264" && ./configure --prefix="$prefix" --enable-static --enable-pic --disable-cli --disable-lsmash --disable-avs \
  --disable-gpac --disable-ffms --disable-lavf --disable-interlaced && make -j "$jobs" && make install)

fetch svt-av1 https://gitlab.com/AOMediaCodec/SVT-AV1.git 6e69def4ec283fe0b71195671245c3b768bebdef
with_cmake svt-av1 -DBUILD_SHARED_LIBS=OFF -DBUILD_APPS=OFF -DBUILD_DEC=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5

fetch aom https://aomedia.googlesource.com/aom.git d772e334cc724105040382a977ebb10dfd393293 v3.13.1
with_cmake aom -DBUILD_SHARED_LIBS=OFF -DENABLE_DOCS=OFF -DENABLE_EXAMPLES=OFF -DENABLE_TESTDATA=OFF -DENABLE_TESTS=OFF \
  -DENABLE_TOOLS=OFF -DENABLE_NASM=ON

fetch libvpl https://github.com/intel/libvpl.git 025d43d086a3e663184cb49febe86152bf05409f
with_cmake libvpl -DBUILD_SHARED_LIBS=ON -DBUILD_EXAMPLES=OFF -DBUILD_TESTS=OFF -DINSTALL_EXAMPLES=OFF

echo "== FFmpeg"
fetch ffmpeg https://github.com/FFmpeg/FFmpeg.git 38b88335f99e76ed89ff3c93f877fdefce736c13
# No network: nothing here streams, and a media library that cannot open a connection cannot be talked into one.
(cd "$work/ffmpeg" && ./configure --prefix="$prefix" --pkg-config-flags=--static --enable-shared --disable-static --disable-doc --disable-debug --disable-autodetect \
  --disable-network --disable-ffplay --enable-gpl --enable-version3 --enable-zlib --enable-pthreads --enable-libx264 \
  --enable-libsvtav1 --enable-libaom --enable-ffnvcodec --enable-nvenc --enable-nvdec --enable-cuvid --enable-libdrm \
  --enable-vaapi || { tail -40 ffbuild/config.log; exit 1; }
  # It names itself after the nearest tag, and libobs refuses one that is named after a commit.
  git tag -f n8.1.2 > /dev/null
  make -j "$jobs" && make install)

echo "== libobs"
archive="$work/obs-$obs_version.tar.gz"
[ -f "$archive" ] || curl -fL --retry 3 --silent --show-error "$obs_url" -o "$archive"
echo "$obs_sha256  $archive" | sha256sum -c -
rm -rf "$work/obs"
mkdir "$work/obs"
tar -xzf "$archive" -C "$work/obs" --strip-components=1
# The module list, instead of a switch for each of the forty that are not wanted.
cp "$root/tools/linux/obs-modules.cmake" "$work/obs/plugins/CMakeLists.txt"
with_cmake obs -DOBS_VERSION_OVERRIDE="$obs_version" -DENABLE_FRONTEND=OFF -DENABLE_SCRIPTING=OFF -DENABLE_WAYLAND=ON \
  -DENABLE_PULSEAUDIO=ON -DENABLE_NEW_MPEGTS_OUTPUT=OFF -DENABLE_RELOCATABLE=ON
cmake --install "$work/obs-build" --component Development

echo "== check"
# Every file looks for its libraries where the package keeps them, wherever it is unpacked.
find "$prefix/lib" -maxdepth 1 -type f -name '*.so*' -exec patchelf --set-rpath '$ORIGIN' {} +
find "$prefix/lib/obs-modules/core" -type f -name '*.so*' -exec patchelf --set-rpath '$ORIGIN/../..' {} +
patchelf --set-rpath '$ORIGIN/../lib' "$prefix/bin/obs-ffmpeg-mux" "$prefix/bin/ffmpeg" "$prefix/bin/ffprobe"
missing=$(for file in "$prefix"/lib/*.so "$prefix"/lib/obs-modules/core/*.so "$prefix"/bin/obs-ffmpeg-mux; do ldd "$file" | sed -n "s|\(.*\) => not found|$(basename "$file") needs\1|p"; done)
[ -z "$missing" ] || { echo "$missing" >&2; exit 1; }
for module in linux-capture linux-pipewire linux-pulseaudio obs-ffmpeg obs-nvenc obs-qsv11 obs-x264 image-source obs-filters; do
  [ -f "$prefix/lib/obs-modules/core/$module.so" ] || { echo "$module was not built" >&2; exit 1; }
done
printf 'obs %s\nffmpeg 8.1.2\nx264 r3106\nsvt-av1 2.3.0\naom 3.13.1\nlibvpl 2.14.0\nnv-codec-headers 13.0.19.0\n' "$obs_version" > "$prefix/runtime-pin.txt"
du -sh "$prefix"
