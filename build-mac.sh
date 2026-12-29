#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 tvjay
# Builds WebKeyer as a macOS (Apple silicon) app bundle: build/mac/WebKeyer.app
#   DECKLINK_SDK_DIR  Blackmagic DeckLink SDK folder (contains Mac/include), default third_party/decklink
#   CEF_DIR           CEF binary distribution "macosarm64 minimal" (default ~/cef/current)
#   VERSION           version string (default dev)
#   FFMPEG_BIN        an ffmpeg to put in the app (tools/ci/build_ffmpeg_mac.sh makes one); without it the app looks
#                     for Homebrew's, which the browser source's video needs
# Needs: Xcode command line tools, cmake, nlohmann-json (brew install cmake nlohmann-json).
set -euo pipefail
export PATH="/opt/homebrew/bin:$PATH"
cd "$(dirname "$0")"
SDK="${DECKLINK_SDK_DIR:-third_party/decklink}/Mac/include"
CEF="${CEF_DIR:-$HOME/cef/current}"
BREW="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
VERSION="${VERSION:-dev}"
OUT=build/mac
APP="$OUT/WebKeyer.app"
FW="Chromium Embedded Framework.framework"
[ -f "$SDK/DeckLinkAPI.h" ] || { echo "DeckLink SDK not found at $SDK (set DECKLINK_SDK_DIR)"; exit 1; }
[ -d "$CEF/Release/$FW" ] || { echo "CEF not found in $CEF (set CEF_DIR to a macosarm64 distribution)"; exit 1; }

WRAPPER="$CEF/build/libcef_dll_wrapper/libcef_dll_wrapper.a"
if [ ! -f "$WRAPPER" ]; then
  echo "building the CEF wrapper library ..."
  mkdir -p "$CEF/build"
  (cd "$CEF/build" && cmake -G "Unix Makefiles" -DPROJECT_ARCH=arm64 -DCMAKE_BUILD_TYPE=Release .. >/dev/null && make -j"$(sysctl -n hw.ncpu)" libcef_dll_wrapper >/dev/null)
fi

mkdir -p "$OUT/obj"
FLAGS=(-std=c++20 -O2 -Wall -Wno-unused-parameter -DNDEBUG -DWEBKEYER_VERSION="\"$VERSION\"" -arch arm64 -mmacosx-version-min=13.0
       -Isrc -Isrc/mac -Ithird_party/libomt -I"$CEF" -I"$BREW/include" -I"$SDK")
OBJS=(); PIDS=()
for f in src/*.cpp "$SDK/DeckLinkAPIDispatch.cpp" src/mac/mac_app.mm src/mac/display_output.mm; do
  o="$OUT/obj/$(basename "$f" | tr . _).o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ build-mac.sh -nt "$o" ] || [ -n "$(find src -name '*.h' -newer "$o")" ]; then
    echo "  c++ $f"
    case "$f" in *.mm) clang++ "${FLAGS[@]}" -fobjc-arc -c "$f" -o "$o" & ;; *) clang++ "${FLAGS[@]}" -c "$f" -o "$o" & ;; esac
    PIDS+=($!)
  fi
  OBJS+=("$o")
done
for p in ${PIDS[@]+"${PIDS[@]}"}; do wait "$p" || { echo "compile failed"; exit 1; }; done

mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$APP/Contents/Frameworks"
clang++ -arch arm64 "${OBJS[@]}" "$WRAPPER" -framework Cocoa -framework QuartzCore -framework CoreFoundation -lz -lpthread -o "$APP/Contents/MacOS/webkeyer"

rm -f "$APP/Contents/MacOS/ffmpeg"
if [ -n "${FFMPEG_BIN:-}" ]; then
  cp "$FFMPEG_BIN" "$APP/Contents/MacOS/ffmpeg"
  [ ! -f "$(dirname "$FFMPEG_BIN")/COPYING.LGPLv2.1" ] || cp "$(dirname "$FFMPEG_BIN")/COPYING.LGPLv2.1" "$APP/Contents/Resources/ffmpeg-LICENSE.txt"
  codesign --force --sign - "$APP/Contents/MacOS/ffmpeg"
fi

# Chromium helper processes: the same small program in five bundles, as CEF expects.
if [ ! -f "$OUT/helper" ] || [ src/mac/mac_helper.cpp -nt "$OUT/helper" ] || [ build-mac.sh -nt "$OUT/helper" ]; then
  clang++ "${FLAGS[@]}" src/mac/mac_helper.cpp "$WRAPPER" -o "$OUT/helper"
fi
for kind in "" " (GPU)" " (Renderer)" " (Plugin)" " (Alerts)"; do
  name="WebKeyer Helper$kind"
  id="net.imaketv.webkeyer.helper"
  [ -n "$kind" ] && id="$id.$(echo "$kind" | tr -d ' ()' | tr 'A-Z' 'a-z')"
  H="$APP/Contents/Frameworks/$name.app/Contents"
  mkdir -p "$H/MacOS"
  cmp -s "$OUT/helper" "$H/MacOS/$name" || cp "$OUT/helper" "$H/MacOS/$name"
  cat > "$H/Info.plist" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>$name</string>
<key>CFBundleIdentifier</key><string>$id</string>
<key>CFBundleName</key><string>$name</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleVersion</key><string>1</string>
<key>LSUIElement</key><true/>
<key>LSFileQuarantineEnabled</key><true/>
</dict></plist>
PL
done

rsync -a --delete "$CEF/Release/$FW/" "$APP/Contents/Frameworks/$FW/"
cp packaging/macos/WebKeyer.icns "$APP/Contents/Resources/WebKeyer.icns"
rsync -a --delete --exclude graphics-inventory.html www/ "$APP/Contents/Resources/www/"
cat > "$APP/Contents/Info.plist" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>webkeyer</string>
<key>CFBundleIconFile</key><string>WebKeyer</string>
<key>CFBundleIdentifier</key><string>net.imaketv.webkeyer</string>
<key>CFBundleName</key><string>WebKeyer</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>$VERSION</string>
<key>CFBundleVersion</key><string>$VERSION</string>
<key>LSMinimumSystemVersion</key><string>13.0</string>
<key>NSHighResolutionCapable</key><true/>
<key>NSSupportsAutomaticGraphicsSwitching</key><true/>
<key>NSCameraUsageDescription</key><string>Pages shown as graphics may ask for the camera.</string>
<key>NSMicrophoneUsageDescription</key><string>Pages shown as graphics may ask for the microphone.</string>
</dict></plist>
PL
# Ad-hoc signature so the bundle runs on this Mac (use a Developer ID for anything you hand out).
codesign --force --deep --sign - "$APP" 2>&1 | tail -2
echo "built: $APP   run: $APP/Contents/MacOS/webkeyer --port 8400"
