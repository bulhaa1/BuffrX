# Building and contributing on Linux

BuffrX runs natively on Linux (x86-64, Wayland and X11) using the same native libobs 33.0.1 engine,
Dear ImGui panel, WebKitGTK editor/Timeline shell, and Rust sharing helper as Windows.
The Linux port started from ideas explored in [PR #7](https://github.com/bulhaa1/BuffrX/pull/7)
(credit to `seblov`) and keeps platform code isolated under `src/platform/linux/`.

## Prerequisites

The reference build environment is **Ubuntu 24.04** (so the linked glibc version runs on Ubuntu 24.04+,
Debian 13+, Mint 22+, Fedora 44+, openSUSE Tumbleweed, Arch, CachyOS, Bazzite, and SteamOS).

Install the build packages listed in `tools/linux/build-packages.txt`:

```bash
sudo apt-get update
xargs -a tools/linux/build-packages.txt sudo apt-get install -y --no-install-recommends
```

You also need **Node.js 24** for `ui/` and a recent stable **Rust** toolchain. The Cargo lockfiles
pin the Rust dependencies.

## Quick check: unit tests only

For changes to shared engine logic, you do not need FFmpeg, libobs, or a GPU:

```bash
cmake -S . -B build -G Ninja -DBUFFRX_TESTS_ONLY=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

## Full native build

Run each step only after the previous one succeeds:

```bash
# 1. Build pinned FFmpeg 8 (GPL-2.0-or-later), libobs 33.0.1, SDL3, Dear ImGui,
#    the 64-bit/32-bit game layer, and the GStreamer web decoder into runtime-linux/
bash tools/linux/build-runtime.sh work/runtime-work runtime-linux

# 2. Build the native engine (buffrx-engine) and unit tests (buffrx-tests)
cmake -S . -B build -G Ninja -DBUFFRX_TESTS_ONLY=ON -DBUFFRX_LINUX_RUNTIME="$PWD/runtime-linux"
cmake --build build --target buffrx-engine buffrx-tests

# 3. Build the React editor/Timeline page, Tauri/WebKitGTK shell, and Rust link helper
npm ci --prefix ui && npm run build --prefix ui
(cd src-tauri && cargo build --release --locked && cp target/release/buffrx-ui ../runtime-linux/bin/)
(cd src-share && cargo build --release --locked && cp target/release/buffrx-share ../runtime-linux/bin/)

# 4. Stage packages (.tar.zst, .AppImage, .deb, .rpm, Arch .pkg.tar.zst, PKGBUILD, .SRCINFO, SHA256SUMS)
bash tools/linux/package.sh runtime-linux dist/linux-packages
```

To build the matching GPL/LGPL third-party source archive for a release:

```bash
bash tools/linux/make-source-archive.sh work/source-archive dist/linux-packages
```

Packages and source archives use the version in `src/version.h`. Debian and RPM map
`0.8.0-beta.1` to `0.8.0~beta.1`, and Arch maps it to `0.8.0beta1`, so each package manager can
upgrade to `0.8.0`. `BUFFRX_PACKAGE_VERSION` lets you exercise these package names locally without
rebuilding the engine. CI checks that a release tag matches the compiled version.

## Running and verifying

Run the Linux release gate with the packages and unit tests you just built. It checks package
contents, licenses, AppImage and package updates, and 11 fault and feature cases on a headless desktop.

```bash
python3 tools/linux/release-gate.py \
  --runtime runtime-linux \
  --packages dist/linux-packages \
  --build build \
  --out work/linux-gate
```

Add `--distros ubuntu:24.04,fedora:45,archlinux:latest` (requires Podman or Docker) to run install,
start, reinstall, and removal tests inside distribution containers.

For editor/page changes, also run:

```bash
npm --prefix ui run typecheck
npm --prefix ui test
(cd src-tauri && cargo test --locked)
(cd src-share && cargo test --locked)
```

## Architecture map

- `src/platform/linux/` — SDL3 window host, PipeWire/portal screen capture (`picked_screens`),
  X11/Wayland/Hyprland/portal hotkeys, StatusNotifier tray, desktop notifications, D-Bus power/lock
  integration, game detection, 64-bit/32-bit game layer installer, and AppImage/package updater.
- `src/engine/` — shared libobs host, replay ring, Timeline, encoder controller/ladder, audio
  routing, library, protocol, and Dear ImGui views (`src/engine/ui/`).
- `tools/linux/` — pinned library/runtime build recipes, OBS/game-layer patches, packaging,
  corresponding source archive script, headless desktop harness, and `release-gate.py`.

## Reporting Linux issues

Include your distribution, desktop and session (`Wayland` or `X11`), GPU and driver version,
package type (`AppImage`, `.deb`, `.rpm`, Arch, or portable archive), and reproduction steps.
Logs live in `~/.local/share/buffrx/logs/`; remove any personal paths or tokens before sharing.
