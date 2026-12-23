#!/bin/sh
# Build the macOS host (arm64) with CMake + Ninja: build-mac/DungeonSiege.
# Needs the Xcode command line tools, cmake, ninja, pkg-config and SDL2 +
# SDL2_ttf (Homebrew: brew install cmake ninja pkg-config sdl2 sdl2_ttf).
# The lift (src/recomp/gen) is the same as the Windows build's.
#   ./build_mac.sh                 # RelWithDebInfo
#   BUILD_TYPE=Debug ./build_mac.sh
set -e
cd "$(dirname "$0")"
BUILD_DIR=${BUILD_DIR:-build-mac}
BUILD_TYPE=${BUILD_TYPE:-RelWithDebInfo}
if [ ! -f "$BUILD_DIR/build.ninja" ]; then
  cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" ${CMAKE_ARGS:-}
fi
cmake --build "$BUILD_DIR" "$@"
