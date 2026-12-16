#!/bin/bash
# Start the hi central server in the background. Extra options are passed on.
cd "$(dirname "$0")" || exit 1
umask 077 # the database must not be readable by other users
mkdir -p data
chmod 700 data
if [ -f data/hi.pid ] && [ "$(readlink "/proc/$(cat data/hi.pid)/exe")" = "$(pwd -P)/hi-server" ]; then
  echo "Already running."
  exit 0
fi
setsid ./hi-server "$@" </dev/null >/dev/null 2>data/start-error.txt &
echo $! > data/hi.pid
for _ in $(seq 20); do
  sleep 0.5
  kill -0 "$(cat data/hi.pid)" 2>/dev/null || break
  (: </dev/tcp/127.0.0.1/8477) 2>/dev/null && break
done
if kill -0 "$(cat data/hi.pid)" 2>/dev/null; then
  # From here on the program writes its own, size-limited log.
  echo "Running on port 8477. Log: data/hi.log"
else
  cat data/start-error.txt
  rm -f data/hi.pid
  exit 1
fi
