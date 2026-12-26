#!/usr/bin/env bash
# Turns an Arch-based machine (Omarchy) into the place where the Linux version is built and tried. Run as root; safe to repeat.
#
# BuffrX itself is built in an Ubuntu 24.04 container, the same base as the packages, so what is tried here is what ships.
set -euo pipefail
packages=(
  podman distrobox squashfs-tools patchelf                       # containers, packages
  webkit2gtk-4.1 gst-plugins-good gst-libav                      # the editor and its video
  libva-utils vulkan-tools mesa-utils                            # what the graphics card can do
  grim wl-clipboard wtype ydotool python-gobject                 # looking at the desktop and pressing keys in tests
  xorg-server-xvfb xorg-xwininfo xdotool
)
pacman -S --needed --noconfirm "${packages[@]}"
