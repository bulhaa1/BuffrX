#!/usr/bin/env bash
# Builds the game layer: the Vulkan layer and OpenGL preload that sit inside a game and hand its pictures to libobs through
# libobs's own game capture source, plus that source module. The source is obs-vkcapture (nowrep, GPL-2.0-or-later) at a
# pinned revision, renamed and patched so it never shares a file, layer, socket or environment switch with OBS's own copy.
# build-runtime.sh runs it after libobs is installed.
#
#   tools/linux/build-game-layer.sh <work folder> <prefix>
source "$(dirname "$0")/build-common.sh"

vkcapture_commit=4e3cc672e54aebf5e6c23af00bb58c3b5aa7a0b6

[ -f "$prefix/include/obs/obs.h" ] || { echo "libobs headers are missing from $prefix; build libobs first" >&2; exit 1; }

fetch obs-vkcapture https://github.com/nowrep/obs-vkcapture "$vkcapture_commit"
source_dir="$work/obs-vkcapture"
build_dir="$work/obs-vkcapture-build"
git -C "$source_dir" checkout -qf . && git -C "$source_dir" clean -fdq
git -C "$source_dir" apply "$root/tools/linux/game-layer.patch"
rm -rf "$build_dir"

cmake -S "$source_dir" -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
  -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DBUFFRX_LIBOBS_INCLUDE_DIR="$prefix/include/obs" -DBUFFRX_LIBOBS_LIBRARY_DIR="$prefix/lib"
cmake --build "$build_dir" -j "$jobs"

mkdir -p "$prefix/lib/obs-modules/core" "$prefix/share/obs/obs-modules/core/linux-game-capture/locale" "$prefix/lib/game"
install -m755 "$build_dir/linux-game-capture.so" "$prefix/lib/obs-modules/core/linux-game-capture.so"
install -m644 "$source_dir/data/locale/en-US.ini" "$prefix/share/obs/obs-modules/core/linux-game-capture/locale/en-US.ini"
install -m755 "$build_dir/libbuffrx_game_vk.so" "$prefix/lib/game/libbuffrx_game_vk.so"
install -m755 "$build_dir/libbuffrx_game_gl.so" "$prefix/lib/game/libbuffrx_game_gl.so"

# 32-bit in-game capture libraries (L33): loaded by 32-bit native and Wine/Proton games alongside the 64-bit host.
if echo 'int main(void){return 0;}' | gcc -m32 -x c - -o /dev/null 2>/dev/null; then
  build_dir32="$work/obs-vkcapture-build-32"
  rm -rf "$build_dir32"
  cmake -S "$source_dir" -B "$build_dir32" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DBUILD_PLUGIN=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_C_FLAGS="-m32" -DCMAKE_SHARED_LINKER_FLAGS="-m32" -DCMAKE_MODULE_LINKER_FLAGS="-m32"
  cmake --build "$build_dir32" -j "$jobs" --target VkLayer_obs_vkcapture obs_glcapture
  mkdir -p "$prefix/lib/game/32"
  install -m755 "$build_dir32/libbuffrx_game_vk.so" "$prefix/lib/game/32/libbuffrx_game_vk.so"
  install -m755 "$build_dir32/libbuffrx_game_gl.so" "$prefix/lib/game/32/libbuffrx_game_gl.so"
  file "$prefix/lib/game/32/libbuffrx_game_vk.so" "$prefix/lib/game/32/libbuffrx_game_gl.so" || true
else
  echo "WARNING: 32-bit compiler (gcc -m32 / gcc-multilib) unavailable; skipping 32-bit game layer" >&2
fi
