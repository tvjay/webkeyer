#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 tvjay
# Builds WebKeyer on Debian 13 with g++ (no cmake for the app itself).
#   DECKLINK_SDK_DIR  Blackmagic DeckLink SDK (default ~/LinuxSDK)
#   CEF_DIR           CEF binary distribution with build/libcef_dll_wrapper built (default ~/cef/current)
#   NDI_SDK_DIR       NDI SDK for Linux (optional): adds NDI output. Only its headers are used; the NDI runtime
#                     (libndi.so.6) is loaded when an NDI output starts, so it is not needed to build or to run without NDI.
#   VERSION           version string (default dev)
# Result: build/dist/ holds webkeyer, its Chromium runtime files and www/; run it from there.
set -euo pipefail
cd "$(dirname "$0")"
SDK="${DECKLINK_SDK_DIR:-$HOME/LinuxSDK}/include"
CEF="${CEF_DIR:-$HOME/cef/current}"
WRAPPER="$CEF/build/libcef_dll_wrapper/libcef_dll_wrapper.a"
if [ ! -f "$WRAPPER" ]; then
  echo "building the CEF wrapper library in $CEF/build ..."
  mkdir -p "$CEF/build"
  (cd "$CEF/build" && cmake -DCMAKE_BUILD_TYPE=Release .. >/dev/null && make -j"$(nproc)" libcef_dll_wrapper >/dev/null)
fi
mkdir -p build/obj build/dist
FLAGS=(-std=c++20 -O3 -Wall -Wno-unused-parameter -DNDEBUG -D_FILE_OFFSET_BITS=64 -DWEBKEYER_VERSION="\"${VERSION:-dev}\""
       -Isrc -Ithird_party/libomt -I"$CEF" -I"$SDK")
if [ -n "${NDI_SDK_DIR:-}" ]; then
  FLAGS+=(-DWEBKEYER_NDI -I"$NDI_SDK_DIR/include")
  echo "NDI output: on (headers from $NDI_SDK_DIR)"
else
  echo "NDI output: off (set NDI_SDK_DIR to the NDI SDK for Linux to enable)"
fi
OBJS=()
PIDS=()
for f in src/*.cpp "$SDK/DeckLinkAPIDispatch.cpp"; do
  o="build/obj/$(basename "${f%.cpp}").o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ build.sh -nt "$o" ] || [ -n "$(find src -name '*.h' -newer "$o" 2>/dev/null)" ]; then
    echo "  c++ $f"
    g++ "${FLAGS[@]}" -c "$f" -o "$o" &
    PIDS+=($!)
  fi
  OBJS+=("$o")
done
for p in "${PIDS[@]}"; do wait "$p" || { echo "compile failed"; exit 1; }; done
g++ "${OBJS[@]}" "$WRAPPER" -L"$CEF/Release" -lcef -lz -lpthread -ldl -Wl,-rpath,'$ORIGIN' -o build/dist/webkeyer
# Chromium runtime next to the binary (CEF looks for it there).
cp -u "$CEF"/Release/*.so* "$CEF"/Release/*.bin "$CEF"/Release/*.json build/dist/ 2>/dev/null || true
cp -u "$CEF"/Resources/*.pak "$CEF"/Resources/icudtl.dat build/dist/
mkdir -p build/dist/locales && cp -u "$CEF"/Resources/locales/en-US.pak build/dist/locales/
rm -rf build/dist/www && cp -r www build/dist/www
rm -f build/dist/www/graphics-inventory.html   # internal, gitignored page: never ship it in a package
strip build/dist/webkeyer
echo "built: build/dist/webkeyer"
