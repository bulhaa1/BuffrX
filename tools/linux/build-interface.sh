#!/usr/bin/env bash
# What the interface is drawn with: SDL3 (Zlib), Dear ImGui (MIT, the revision tools/bootstrap-toolchain.ps1 pins for Windows) and
# JetBrains Mono (SIL OFL). build-runtime.sh runs it.
#
#   tools/linux/build-interface.sh <work folder> <prefix>
source "$(dirname "$0")/build-common.sh"

fetch sdl https://github.com/libsdl-org/SDL.git 4efb4a0d95e8187a77f2574d197e6843e483c5bf release-3.4.22
# Windows, the keyboard and the pointer; sound and controllers are the engine's own. X11 and Wayland are loaded when they are used.
with_cmake sdl -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_AUDIO=OFF -DSDL_CAMERA=OFF \
  -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF -DSDL_SENSOR=OFF -DSDL_HIDAPI=OFF -DSDL_DIALOG=OFF -DSDL_GPU=OFF -DSDL_X11=ON -DSDL_WAYLAND=ON \
  -DSDL_WAYLAND_LIBDECOR=OFF -DSDL_KMSDRM=OFF -DSDL_X11_XTEST=OFF

fetch imgui https://github.com/ocornut/imgui.git f1cc2ae15e53a861a874c3034aae6798fde194ab v1.92.9b
rm -rf "$prefix/imgui"
mkdir -p "$prefix/imgui/backends" "$prefix/imgui/misc/cpp"
cp "$work"/imgui/*.cpp "$work"/imgui/*.h "$work"/imgui/LICENSE.txt "$prefix/imgui/"
cp "$work"/imgui/backends/imgui_impl_sdl3.* "$work"/imgui/backends/imgui_impl_sdlrenderer3.* "$prefix/imgui/backends/"
cp "$work"/imgui/misc/cpp/imgui_stdlib.* "$prefix/imgui/misc/cpp/"

archive="$work/JetBrainsMono-2.304.zip"
[ -f "$archive" ] || curl -fL --retry 3 --silent --show-error https://github.com/JetBrains/JetBrainsMono/releases/download/v2.304/JetBrainsMono-2.304.zip -o "$archive"
echo "6f6376c6ed2960ea8a963cd7387ec9d76e3f629125bc33d1fdcd7eb7012f7bbf  $archive" | sha256sum -c -
mkdir -p "$prefix/data/buffrx/fonts"
for face in Regular Medium Bold ExtraBold; do unzip -ojq "$archive" "fonts/ttf/JetBrainsMonoNL-$face.ttf" -d "$prefix/data/buffrx/fonts"; done
unzip -ojq "$archive" OFL.txt -d "$prefix/data/buffrx/fonts"
