# Installing BuffrX on Linux

## The recommended way, on every distribution

```bash
curl -fsSL https://github.com/bulhaa1/BuffrX/releases/latest/download/install.sh | bash
```

No `curl`? `wget -qO- https://github.com/bulhaa1/BuffrX/releases/latest/download/install.sh | bash` does the same.

The command:

1. checks that your system can run BuffrX (64-bit x86, glibc 2.39 or newer);
2. adds the libraries it does not have yet, and the video driver your Intel or AMD card needs, with your system's own package tool.
   This is the only step that asks for your password, and it is skipped when nothing is missing;
3. downloads the AppImage of the newest release, checks it, and puts it in `~/.local/bin/BuffrX.AppImage`;
4. starts BuffrX, which adds itself to your app menu.

BuffrX then looks for a new version once a day and installs it when it restarts.

- **Repair or update by hand:** run the same command again. Your clips and settings stay.
- **Remove:** `curl -fsSL https://github.com/bulhaa1/BuffrX/releases/latest/download/install.sh | bash -s -- --uninstall`. Your clips and settings stay.
- **SteamOS, Bazzite, Silverblue and other image-based systems:** the same command works without a password. It uses the libraries the
  system has. Where WebKitGTK 4.1 is missing (stock SteamOS), the editor and the Timeline do not open; recording, saving and playing
  clips work.

The rest of this page is for people who prefer a package. Packages do not update themselves: get each new one from the
[release page](https://github.com/bulhaa1/BuffrX/releases/latest). Verify a download with `sha256sum -c --ignore-missing SHA256SUMS`.

## Ubuntu, Debian, and Linux Mint (`.deb`)

Supports Ubuntu 24.04+, Zorin OS 18+, Linux Mint 22+, and Debian 13+.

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
  - **GNOME 47 and older** (Ubuntu 24.04, Zorin OS 18) has no shortcuts portal. While BuffrX runs, its keys are in the desktop's
    own keyboard settings under Custom Shortcuts, and they are taken out when it quits. Your own shortcuts are not changed, and a key
    that is already in use is left alone.
  - **Other wlroots desktops and COSMIC** give apps no hotkeys. Add shortcuts in the desktop's keyboard settings. Settings > Hotkeys has
    a button beside each key that copies the command for it.
  - The commands are `--save`, `--quick`, `--screenshot`, `--record`, `--timeline`, `--marker`, `--notification` and
    `--panel` (`--quit` exits). `buffrx --help` lists them.
- **GNOME tray icon:** Stock GNOME requires the AppIndicator extension to show tray icons. You can
  always open BuffrX with its panel hotkey (`Alt+X`) or from your app launcher.
- **GNOME's microphone icon:** GNOME shows it while any app records sound, and a clip's game sound counts. BuffrX opens your microphone
  only when you turn the microphone on.
- **Game capture layer (opt-in):** Enable **Game layer** in Settings to record a Vulkan or OpenGL
  game directly (64-bit and 32-bit supported), then set the game's Steam launch option to
  `buffrx-game %command%`. Do not use the game layer with games whose anti-cheat forbids injected
  layers. The layer works with Steam, Wine, Lutris and Heroic installed on the system itself. A game
  launcher installed as a Flatpak runs in a sandbox the layer does not reach: record it with Screen or
  Window capture.
- **Game Mode (SteamOS, Bazzite):** BuffrX records the game directly from gamescope and files the clip under the game. Start BuffrX
  in Desktop Mode first and turn on **Start when you sign in**. In Game Mode its hotkeys and controller shortcuts work in the background.
  Game Mode shows only the windows Steam started: to see BuffrX there, add it to Steam as a non-Steam game. This was tested with
  gamescope in a Bazzite container, not yet on a real Steam Deck. If PipeWire restarts and gamescope stops publishing its picture,
  restart the session.
- **HDR recording:** Not yet supported on Linux (HDR playback and export work).
- **Hardware testing status:** Capture runs on Intel in Hyprland and in KDE Plasma, GNOME,
  Cinnamon, XFCE, Sway, and gamescope lab sessions. NVIDIA, AMD, and the physical Steam Deck
  still need testing.

## Logs and uninstalling user data

- Config and logs: `~/.local/share/buffrx/`
- Game layer files (removed automatically when you turn Game layer off):
  `~/.local/share/buffrx/game/`, `~/.local/share/vulkan/implicit_layer.d/buffrx_game_capture*.json`,
  `~/.local/bin/buffrx-game`
