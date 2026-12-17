#!/bin/bash
# Build Hi Browser for Windows x64. This must run on Windows, inside the
# MozillaBuild 3.4 shell (C:\mozilla-build\start-shell.bat), with:
#   - Visual Studio 2022: "Desktop development with C++" and Windows 11 SDK
#   - git, with the source in src/ as described in fork.py
#   - Pillow: python3 -m pip install pillow
# No part of the path may contain a space.
# Result: obj-windows/dist/*.7z or *.zip, and *.installer.exe
set -eo pipefail
cd "$(dirname "$0")"
python3 fork.py src
cp mozconfig.windows src/.mozconfig
vs=$("/c/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe" -latest -property installationPath | tr -d '\r' | tr '\\' '/')
vsu=/$(echo "${vs:0:1}" | tr A-Z a-z)${vs:2}
crt=$(ls -d "$vsu"/VC/Redist/MSVC/14.*/x64/Microsoft.VC143.CRT | sort | tail -1)
ucrt=$(ls -d "/c/Program Files (x86)/Windows Kits/10/Redist"/10.*/ucrt/DLLs/x64 | sort | tail -1)
[ -n "$crt" ] && [ -n "$ucrt" ] || { echo "Visual C++ redistributables not found" >&2; exit 1; }
{
  echo "mk_add_options MOZ_MAKE_FLAGS=-j${JOBS:-$(nproc 2>/dev/null || echo 4)}"
  echo "WIN32_REDIST_DIR=\"C:${crt#/c}\""
  echo "WIN_UCRT_REDIST_DIR=\"C:${ucrt#/c}\""
} >> src/.mozconfig
cd src
./mach build
./mach package
# The 7z from the step above is usable even if the installer cannot be made.
./mach installer || echo "WARNING: the installer could not be built" >&2
