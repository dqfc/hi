#!/bin/bash
# Stop the hi central server started by start.sh.
cd "$(dirname "$0")" || exit 1
p=$(cat data/hi.pid 2>/dev/null)
if [ -z "$p" ] || [ "$(readlink "/proc/$p/exe" | sed 's/ (deleted)$//')" != "$(pwd -P)/hi-server" ]; then
  echo "Not running."
  exit 0
fi
kill "$p"
for _ in $(seq 100); do kill -0 "$p" 2>/dev/null || break; sleep 0.1; done
if kill -0 "$p" 2>/dev/null; then echo "Still shutting down."; exit 1; fi
rm -f data/hi.pid
echo "Stopped."
