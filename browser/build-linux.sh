#!/bin/bash
# Build and package Hi Browser for Linux x86_64. Result: obj-linux/dist/*.tar.*
#
# Debian/Ubuntu packages: build-essential python3 python3-pil yasm m4 zip unzip
# pkg-config libgtk-3-dev libdbus-1-dev libxt-dev libasound2-dev libpulse-dev
# libx11-xcb-dev libgl-dev
#
# Packages missing from the system may be unpacked into deps/root instead.
set -eo pipefail
cd "$(dirname "$0")"
root=$PWD/deps/root
lib=usr/lib/x86_64-linux-gnu
if [ -d "$root" ]; then
  mkdir -p deps/pc
  for f in "$root/$lib"/pkgconfig/*.pc; do
    sed "s|^prefix=.*|prefix=$root/usr|; s|=/usr/|=$root/usr/|" "$f" > "deps/pc/$(basename "$f")"
  done
  # Development links whose library is installed system-wide would dangle here.
  find "$root/$lib" -maxdepth 1 -xtype l -name '*.so*' | while read -r l; do
    t=/$lib/$(basename "$(readlink "$l")")
    if [ -e "$t" ]; then ln -sf "$t" "$l"; fi
  done
  export PATH=$PATH:$root/usr/bin
  export LD_LIBRARY_PATH=$root/$lib
  export PKG_CONFIG_PATH=$PWD/deps/pc
  export CPPFLAGS="-idirafter $root/usr/include" CFLAGS="-idirafter $root/usr/include" CXXFLAGS="-idirafter $root/usr/include"
  export LDFLAGS="-L$root/$lib -Wl,-rpath-link,$root/$lib"
fi
python3 fork.py src
cp mozconfig.linux src/.mozconfig
echo "mk_add_options MOZ_MAKE_FLAGS=-j${JOBS:-$(nproc)}" >> src/.mozconfig
export SHELL=/bin/bash MACH_USE_SYSTEM_PYTHON=1
cd src
./mach build
./mach package
