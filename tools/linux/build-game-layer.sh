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
