#!/bin/sh

# Stop at the first failure: otherwise a failed vcpkg install still removed cache/univ-osx
# and merged whatever had been built into it, leaving it without some libraries.
set -e

# Overlay ports (minimal ffmpeg, etc.) live in ./overlays — also declared in
# vcpkg-configuration.json; pass explicitly so CI/local runs stay consistent.
OVERLAY_PORTS="--overlay-ports=overlays"

# vcpkg arm64
./vcpkg/vcpkg install ${OVERLAY_PORTS} --triplet=arm64-osx --x-install-root vcpkg_installed

# vcpkg x64 
./vcpkg/vcpkg install ${OVERLAY_PORTS} --triplet=x64-osx --x-install-root vcpkg_x86

# remove old universal libs 
rm -rf cache/univ-osx

# lipo into univ-osx, this is what will be used for linking
python3 lipo_dir_merge.py vcpkg_installed/arm64-osx vcpkg_x86/x64-osx cache/univ-osx
