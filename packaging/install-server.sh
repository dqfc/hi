#!/bin/bash
# Install or update the hi central server on Ubuntu 20.04 or later.
# Run from the unpacked folder: sudo ./install.sh
set -euo pipefail
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] || { echo "Run this with sudo." >&2; exit 1; }
id hi >/dev/null 2>&1 || useradd --system --home-dir /var/lib/hi --shell /usr/sbin/nologin hi
install -d -m 750 -o root -g hi /etc/hi
install -m 644 server.pem /etc/hi/server.pem
install -m 640 -o root -g hi server-key.pem /etc/hi/server-key.pem
install -m 755 hi-server /usr/local/bin/hi-server.new
mv /usr/local/bin/hi-server.new /usr/local/bin/hi-server
install -m 644 hi-server.service /etc/systemd/system/hi-server.service
systemctl daemon-reload
systemctl enable hi-server
systemctl restart hi-server
if command -v ufw >/dev/null && ufw status | grep -q "Status: active"; then
  ufw allow 8477/tcp
fi
sleep 1
systemctl --no-pager --lines=5 status hi-server
echo
echo "Running on port 8477. Register at hi://accounts.hi/register now:"
echo "the first account becomes the administrator."
