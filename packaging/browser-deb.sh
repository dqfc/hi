#!/bin/bash
# Put a finished Linux build of Hi Browser into a Debian package in dist/.
#   packaging/browser-deb.sh dist/hi-browser-VERSION.linux-x86_64.tar.xz
set -euo pipefail
tar=$(realpath "$1")
cd "$(dirname "$0")/.."
V=$(cat VERSION)
mkdir -p dist
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
d=$W/deb
mkdir -p "$d/DEBIAN" "$d/usr/lib" "$d/usr/bin"
chmod 755 "$d"
tar -C "$d/usr/lib" --no-same-owner -xf "$tar"
b=$d/usr/lib/hi-browser
ln -s ../lib/hi-browser/hi-browser "$d/usr/bin/hi-browser"
install -D -m 644 packaging/hi-browser.desktop "$d/usr/share/applications/hi-browser.desktop"
for s in 16 32 48; do
  install -D -m 644 "$b/browser/chrome/icons/default/default$s.png" "$d/usr/share/icons/hicolor/${s}x$s/apps/hi-browser.png"
done
install -D -m 644 "$b/browser/icons/mozicon128.png" "$d/usr/share/icons/hicolor/128x128/apps/hi-browser.png"
install -D -m 644 "$b/license.txt" "$d/usr/share/doc/hi-browser/copyright"
chmod -R u=rwX,go=rX "$d"
cat > "$d/DEBIAN/control" <<C
Package: hi-browser
Version: $V
Architecture: amd64
Maintainer: hi network <root@localhost>
Installed-Size: $(du -sk "$d/usr" | cut -f1)
Depends: libc6 (>= 2.35), libstdc++6 (>= 12), libgtk-3-0, libdbus-1-3, libasound2, libfontconfig1, libfreetype6, libx11-6, libx11-xcb1, libxcb-shm0, libxext6, libxrender1
Provides: www-browser
Section: web
Priority: optional
Description: Web browser for hi:// sites
 Hi Browser is a rebranded fork of Pale Moon that also opens hi:// addresses,
 the sites of the hi network.
C
dpkg-deb --root-owner-group -Zxz --build "$d" "dist/hi-browser_${V}_amd64.deb"
