#!/bin/bash
# Build the server, proxy app and add-on packages into dist/.
set -euo pipefail
cd "$(dirname "$0")/.."
V=$(cat VERSION)
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p dist
build() { (cd hi && CGO_ENABLED=0 GOOS=$1 GOARCH=amd64 go build -trimpath -ldflags "-s -w" -o "$3" "./cmd/$2"); }

# Central server. The archive holds the server's private key: keep it private.
s=$W/hi-server; mkdir -p "$s"
build linux hi-server "$s/hi-server"
cp secrets/server.pem secrets/server-key.pem packaging/start.sh packaging/stop.sh "$s/"
cp packaging/hi-server.txt "$s/README.txt"
(umask 077; tar -C "$W" --owner=0 --group=0 -czf dist/hi-server-$V-linux-amd64-PRIVATE.tar.gz hi-server)

# Proxy app for Linux
p=$W/hi-proxy-$V; mkdir -p "$p"
build linux hi-proxy "$p/hi-proxy"
cp packaging/hi-proxy.txt "$p/README.txt"
tar -C "$W" --owner=0 --group=0 -czf dist/hi-proxy-$V-linux-amd64.tar.gz "hi-proxy-$V"
d=$W/deb; mkdir -p "$d/DEBIAN"
install -D -m 755 "$p/hi-proxy" "$d/usr/bin/hi-proxy"
install -D -m 644 packaging/hi-proxy.service "$d/usr/lib/systemd/user/hi-proxy.service"
install -D -m 644 packaging/hi-proxy.desktop "$d/usr/share/applications/hi-proxy.desktop"
install -D -m 644 packaging/hi-proxy.txt "$d/usr/share/doc/hi-proxy/README.txt"
cat > "$d/DEBIAN/control" <<C
Package: hi-proxy
Version: $V
Architecture: amd64
Maintainer: hi network <root@localhost>
Section: net
Priority: optional
Description: Publish local ports as hi:// domains
 Links to a hi account, claims domains and forwards each to a local port.
C
dpkg-deb --root-owner-group -Zxz --build "$d" dist/hi-proxy_${V}_amd64.deb >/dev/null

# Proxy app for Windows
w=$W/win/hi-proxy; mkdir -p "$w"
build windows hi-proxy "$w/hi-proxy.exe"
sed 's/$/\r/' packaging/hi-proxy.txt > "$w/README.txt"

# The hi:// add-on, for an unmodified Pale Moon
x=$W/xpi; mkdir -p "$x/components"
ca=$(grep -v -- ----- hi/internal/proto/ca.pem | tr -d '\n')
real=$(grep -v "^#" hi/internal/proto/iana-tlds.txt | tr "\n" " " | sed "s/ $//")
sed "s|@CA_BASE64@|$ca|; s|@REAL_TLDS@|$real|" browser/hi-protocol/hiProtocol.js > "$x/components/hiProtocol.js"
sed 's|^\(component .*\) hiProtocol.js|\1 components/hiProtocol.js|' browser/hi-protocol/hiProtocol.manifest > "$x/chrome.manifest"
sed "s|@VERSION@|$V|" browser/hi-protocol/install.rdf > "$x/install.rdf"
python3 - "$W/win" dist/hi-proxy-$V-windows-amd64.zip "$x" dist/hi-protocol-$V.xpi <<'P'
import os, sys, zipfile
for src, out in zip(sys.argv[1::2], sys.argv[2::2]):
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for top, _, files in os.walk(src):
            for f in sorted(files):
                z.write(os.path.join(top, f), os.path.relpath(os.path.join(top, f), src))
P
ls -l dist
