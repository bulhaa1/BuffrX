#!/usr/bin/env bash
# The first half of build-runtime.sh, which runs it: FFmpeg and the encoders and decoders inside it.
#
#   tools/linux/build-libraries.sh <work folder> <prefix>
source "$(dirname "$0")/build-common.sh"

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
