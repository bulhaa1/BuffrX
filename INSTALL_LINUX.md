# Installing BuffrX on Linux

Use the artifacts from a completed Linux branch build and verify the checksums with `sha256sum -c SHA256SUMS`.

## AppImage

Use the AppImage on x86-64 Linux with glibc 2.39 or newer and the system libraries BuffrX needs.

```bash
chmod +x BuffrX-*-linux-x86_64.AppImage
./BuffrX-*-linux-x86_64.AppImage --show
```

On first run, BuffrX installs its desktop entry and icon so Wayland screen capture,
`buffrx://` links, and start-at-login work. The AppImage checks for updates daily and installs
them on restart.

- **Editor and Timeline** require system `webkit2gtk-4.1` and GStreamer (`gst-plugins-base`,
  `gst-plugins-good`, `gst-plugins-bad`, `gst-libav`). If a system lacks WebKitGTK (such as stock
  SteamOS), recording and the built-in panel clip player still work, and BuffrX tells you when
  opening the editor.

## Ubuntu, Debian, and Linux Mint (`.deb`)

Supports Ubuntu 24.04+, Debian 13+, and Linux Mint 22+.

```bash
sudo apt install ./buffrx_*_amd64.deb
```

Intel GPUs need `intel-media-va-driver` (or `intel-media-va-driver-non-free`) for hardware
encoding; without it BuffrX falls back to software encoding and tells you.

To uninstall:

```bash
sudo apt remove buffrx
```

## Fedora, Nobara, and openSUSE (`.rpm`)

Supports Fedora 44+, Nobara 44+, and openSUSE Tumbleweed.

```bash
# Fedora / Nobara
sudo dnf install ./buffrx-*-1.x86_64.rpm

# openSUSE Tumbleweed
sudo zypper --no-gpg-checks install ./buffrx-*-1.x86_64.rpm
```

The RPM is unsigned. Check its checksum before installing.
On Fedora, hardware H.264/HEVC encoding on AMD and Intel requires the freeworld / intel-media
VA-API driver packages from RPM Fusion; otherwise BuffrX uses AV1 (when supported) or software
encoding.

## Arch Linux, CachyOS, and EndeavourOS

Install the prebuilt package directly:

```bash
sudo pacman -U ./buffrx-bin-*-1-x86_64.pkg.tar.zst
```

Intel GPUs should install `intel-media-driver` (`sudo pacman -S intel-media-driver`) for hardware
encoding.

## Portable archive (`.tar.zst`)

```bash
tar -xf BuffrX-*-linux-x86_64.tar.zst
./BuffrX-*-linux-x86_64/buffrx --show
```

## Desktop notes and known limits

- **Wayland screen picker:** Wayland desktops ask you once what to record and remember your choice.
- **Hotkeys:** KDE Plasma, Hyprland, GNOME 48 or newer (through the shortcuts portal) and X11
  desktops bind them automatically.
  - **Sway** binds them automatically through Sway's IPC socket, into the running session only; your
    config file is not changed. A key your main config file already uses is left alone. Keys bound in
    files it `include`s are not seen: pick another key in BuffrX if one of those stops working.
  - **GNOME 46** (Ubuntu 24.04, Linux Mint 22) has no GlobalShortcuts portal. Add shortcuts in the
    desktop's keyboard settings to `<path> --save`, where `<path>` is `buffrx` for a system package,
    or the full path of the AppImage or the unpacked archive's `buffrx`. BuffrX shows the exact command
    beside each hotkey.
  - **Other wlroots desktops and COSMIC** work the same way as GNOME 46.
  - The commands are `--save`, `--quick`, `--screenshot`, `--record`, `--timeline`, `--marker` and
    `--panel` (`--quit` exits).
- **GNOME tray icon:** Stock GNOME requires the AppIndicator extension to show tray icons. You can
  always open BuffrX with its panel hotkey (`Alt+X`) or from your app launcher.
- **Game capture layer (opt-in):** Enable **Game layer** in Settings to record a Vulkan or OpenGL
  game directly (64-bit and 32-bit supported), then set the game's Steam launch option to
  `buffrx-game %command%`. Do not use the game layer with games whose anti-cheat forbids injected
  layers. The layer works with Steam, Wine, Lutris and Heroic installed on the system itself. A game
  launcher installed as a Flatpak runs in a sandbox the layer does not reach: record it with Screen or
  Window capture.
- **Game Mode:** Direct gamescope capture was tested in a container. If PipeWire restarts and
  gamescope stops publishing its capture stream, restart the gamescope session.
- **HDR recording:** Not yet supported on Linux (HDR playback and export work).
- **Hardware testing status:** Capture runs on Intel in Hyprland and in KDE Plasma, GNOME,
  Cinnamon, XFCE, Sway, and gamescope lab sessions. NVIDIA, AMD, and the physical Steam Deck
  still need testing.

## Logs and uninstalling user data

- Config and logs: `~/.local/share/buffrx/`
- Game layer files (removed automatically when you turn Game layer off):
  `~/.local/share/buffrx/game/`, `~/.local/share/vulkan/implicit_layer.d/buffrx_game_capture*.json`,
  `~/.local/bin/buffrx-game`
