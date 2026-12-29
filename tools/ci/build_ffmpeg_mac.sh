#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 tvjay
# Builds the small ffmpeg that goes into the Mac app: raw picture and sound in, H.264 (Apple VideoToolbox) and AAC
# in MP4 out, nothing else. Only FFmpeg's own LGPL 2.1 code and Apple's libraries.
#   build_ffmpeg_mac.sh <folder>   makes <folder>/ffmpeg
set -euo pipefail
TAG=n7.1.6
COMMIT=bfc1195a2bc9b3d88cd4d1fddfb23193a6ef08ee
mkdir -p "$1"; OUT="$(cd "$1" && pwd)"
SRC="$(mktemp -d)"
git -c advice.detachedHead=false clone -q --depth 1 -b "$TAG" https://github.com/FFmpeg/FFmpeg.git "$SRC"
cd "$SRC"
[ "$(git rev-parse HEAD)" = "$COMMIT" ] || { echo "FFmpeg $TAG is not the expected commit"; exit 1; }
./configure --arch=arm64 --cc=clang --extra-cflags=-mmacosx-version-min=13.0 --extra-ldflags=-mmacosx-version-min=13.0 \
  --disable-everything --disable-autodetect --disable-doc --disable-debug --disable-network --disable-ffplay --disable-ffprobe \
  --enable-videotoolbox --enable-encoder=h264_videotoolbox,aac --enable-decoder=rawvideo,pcm_s16le \
  --enable-demuxer=rawvideo,pcm_s16le --enable-muxer=mp4 --enable-protocol=pipe \
  --enable-filter=null,anull,format,aformat,scale,aresample > configure.log || { tail -20 configure.log; exit 1; }
make -j"$(sysctl -n hw.ncpu)" ffmpeg > make.log 2>&1 || { tail -30 make.log; exit 1; }
strip ffmpeg && cp ffmpeg COPYING.LGPLv2.1 "$OUT/"
"$OUT/ffmpeg" -hide_banner -version | head -1
ls -l "$OUT/ffmpeg"
otool -L "$OUT/ffmpeg" | grep -vE "/usr/lib/|/System/|:$" && { echo "ffmpeg needs a library that is not part of macOS"; exit 1; } || true
