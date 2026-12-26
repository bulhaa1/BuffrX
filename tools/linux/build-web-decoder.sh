#!/usr/bin/env bash
# Builds the one GStreamer plugin the editor and the Timeline bring along: GStreamer's own FFmpeg plugin (gst-libav, LGPL) on
# BuffrX's FFmpeg. Fedora and others leave H.264 and HEVC out of theirs, and without them every clip needs a converted copy
# before the page can show it. build-runtime.sh runs it after FFmpeg is installed.
#
#   tools/linux/build-web-decoder.sh <work folder> <prefix>
source "$(dirname "$0")/build-common.sh"

version=1.26.11  # the first line that knows FFmpeg 8; GStreamer plugins load into any later 1.x
sha256=9bb3d2681ef0de92d1b1a9d955186236ee22e64f372db9bfc0d22e2d0df19865
archive="$work/gst-libav-$version.tar.xz"
[ -f "$archive" ] || curl -fL --retry 3 --silent --show-error "https://gstreamer.freedesktop.org/src/gst-libav/gst-libav-$version.tar.xz" -o "$archive"
echo "$sha256  $archive" | sha256sum -c -
rm -rf "$work/gst-libav"
mkdir "$work/gst-libav"
tar -xJf "$archive" -C "$work/gst-libav" --strip-components=1
# Its build asks for GStreamer 1.26; the code needs two names newer than the 1.24 of the base system, so it is compiled directly.
sed -i '/GRAY10_LE16/d' "$work/gst-libav/ext/libav/gstavcodecmap.c"
mkdir -p "$prefix/lib/gstreamer-1.0"
gcc -shared $CFLAGS -w -DHAVE_UNISTD_H -Dgst_caps_features_new_static_str=gst_caps_features_new -DGST_API_VERSION='"1.0"' \
  -DPACKAGE='"gst-libav"' -DPACKAGE_VERSION="\"$version\"" -DVERSION="\"$version\"" -DGST_LICENSE='"LGPL"' \
  -DGST_PACKAGE_NAME='"BuffrX"' -DGST_PACKAGE_ORIGIN='"https://buffrx.app"' -DLIBAV_SOURCE='"BuffrX"' \
  -I"$prefix/include" "$work"/gst-libav/ext/libav/*.c -o "$prefix/lib/gstreamer-1.0/libgstlibav.so" -Wl,-z,defs -Wl,-rpath-link,"$prefix/lib" \
  -L"$prefix/lib" -lavcodec -lavfilter -lavformat -lavutil $(PKG_CONFIG_PATH= pkg-config --cflags --libs gstreamer-base-1.0 gstreamer-video-1.0 gstreamer-audio-1.0 gstreamer-pbutils-1.0)
