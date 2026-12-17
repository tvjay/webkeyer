#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 tvjay
# Builds build/webkeyer_<version>_<arch>.deb on Debian 13 (trixie).
#   VERSION=0.1.0 DECKLINK_SDK_DIR=~/LinuxSDK CEF_DIR=~/cef/current ./packaging/build-deb.sh
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${VERSION:-0.1.0}"
ARCH="$(dpkg --print-architecture)"
CEF="${CEF_DIR:-$HOME/cef/current}"
VERSION="$VERSION" ./build.sh

PKG="build/deb/webkeyer_${VERSION}_${ARCH}"
rm -rf build/deb
mkdir -p "$PKG/DEBIAN" "$PKG/opt/webkeyer" "$PKG/usr/lib/systemd/system" "$PKG/etc/webkeyer" \
         "$PKG/usr/share/doc/webkeyer"
cp -a build/dist/. "$PKG/opt/webkeyer/"
# CEF ships libcef.so with symbols (1.5 GB); the package doesn't need them.
strip --strip-unneeded "$PKG/opt/webkeyer/libcef.so" "$PKG/opt/webkeyer/libvk_swiftshader.so" "$PKG/opt/webkeyer/webkeyer"
# OMT output (optional): libomt.so and libvmx.so (both MIT) must sit next to the program, where .NET looks.
if [ -n "${OMT_LIB_DIR:-}" ] && [ -f "$OMT_LIB_DIR/libomt.so" ] && [ -f "$OMT_LIB_DIR/libvmx.so" ]; then
  install -m755 "$OMT_LIB_DIR/libomt.so" "$OMT_LIB_DIR/libvmx.so" "$PKG/opt/webkeyer/"
  install -m644 third_party/libomt/LICENSE.txt "$PKG/usr/share/doc/webkeyer/libomt-LICENSE.txt"
  echo "OMT output: libraries bundled from $OMT_LIB_DIR"
fi
install -m644 packaging/webkeyer.service "$PKG/usr/lib/systemd/system/webkeyer.service"
install -m644 packaging/config.json "$PKG/etc/webkeyer/config.json"
install -m644 README.md "$PKG/usr/share/doc/webkeyer/README.md"
[ -f "$CEF/CREDITS.html" ] && install -m644 "$CEF/CREDITS.html" "$PKG/usr/share/doc/webkeyer/chromium-CREDITS.html"
[ -f "$CEF/LICENSE.txt" ] && install -m644 "$CEF/LICENSE.txt" "$PKG/usr/share/doc/webkeyer/CEF-LICENSE.txt"
cat > "$PKG/usr/share/doc/webkeyer/copyright" <<'COPYRIGHT'
WebKeyer
Copyright (c) 2026 tvjay

This program is free software: you can redistribute it and/or modify it under the
terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU General Public License for more details.

On Debian systems, the complete text of the GNU General Public License version 3
is in /usr/share/common-licenses/GPL-3

/opt/webkeyer/libcef.so and the files next to it are the Chromium Embedded
Framework (BSD licence, CEF-LICENSE.txt) and Chromium (chromium-CREDITS.html).
The DeckLink API dispatch code is (c) Blackmagic Design, under its SDK licence.
COPYRIGHT

# Library dependencies, as Debian 13 package names (dpkg-shlibdeps needs a debian/control).
SHL="$(mktemp -d)"
mkdir -p "$SHL/debian"
printf 'Source: webkeyer\n\nPackage: webkeyer\nArchitecture: any\n' > "$SHL/debian/control"
LIBDEPS="$(cd "$SHL" && dpkg-shlibdeps -O -l"$OLDPWD/$PKG/opt/webkeyer" \
  "$OLDPWD/$PKG/opt/webkeyer/webkeyer" "$OLDPWD/$PKG/opt/webkeyer/libcef.so" "$OLDPWD/$PKG/opt/webkeyer/libvk_swiftshader.so" 2>/dev/null \
  | sed -n 's/^shlibs:Depends=//p')"
rm -rf "$SHL"
DEPENDS="adduser, systemd${LIBDEPS:+, $LIBDEPS}"

SIZE="$(du -sk --exclude=DEBIAN "$PKG" | cut -f1)"
sed "s/@VERSION@/${VERSION}/; s/@ARCH@/${ARCH}/; s/@SIZE@/${SIZE}/; s|@DEPENDS@|${DEPENDS}|" packaging/control.in > "$PKG/DEBIAN/control"
echo /etc/webkeyer/config.json > "$PKG/DEBIAN/conffiles"
install -m755 packaging/postinst packaging/prerm packaging/postrm "$PKG/DEBIAN/"
find "$PKG" -type d -exec chmod 755 {} +

dpkg-deb -Zxz --root-owner-group --build "$PKG" "build/webkeyer_${VERSION}_${ARCH}.deb" >/dev/null
echo "built: build/webkeyer_${VERSION}_${ARCH}.deb"
dpkg-deb --info "build/webkeyer_${VERSION}_${ARCH}.deb" | grep -E "Package|Version|Depends|Installed-Size"
ls -la "build/webkeyer_${VERSION}_${ARCH}.deb"
