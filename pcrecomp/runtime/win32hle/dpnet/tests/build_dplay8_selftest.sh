#!/bin/sh
# Build and run dplay8_selftest: DirectPlay 8 (dplay8.cpp on DPNet) through its COM methods, a
# server and a client in one process over UDP on this machine. Linked with the whole win32hle
# layer, 64-bit with the guest's 4 GB as one block, as build_selftests.sh builds the layer's own
# tests on a Mac. Needs a C++23 compiler and what build_selftests.sh needs (SDL2, SDL2_ttf).
# It binds UDP 6073 and 23456: run it while no DirectPlay game runs on this machine.
set -eu
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/hle-based/dplay8
mkdir -p "$OUT"
CORE=$(ls *.c | grep -v _selftest.c)
ARCH=${HLE_MEM_BASE:+-DRECOMP_MEM_BASE=$HLE_MEM_BASE}
LIBS=$(pkg-config --cflags --libs sdl2 SDL2_ttf)
for f in dpnet_wire dpnet_link dpnet_session dplay8; do
  # shellcheck disable=SC2086  # ARCH is a list
  ${CXX:-c++} -std=c++23 -O1 -Wall -Wextra -Wno-unused-parameter $ARCH -I../recomp32 -I. -c "dpnet/$f.cpp" -o "$OUT/$f.o"
done
# shellcheck disable=SC2086  # CORE, ARCH and LIBS are lists
${CC:-cc} $ARCH -O1 -Wall -Wno-unused-function -Wno-unused-but-set-variable -I../recomp32 -I. $CORE \
  dpnet/tests/dplay8_selftest.c "$OUT"/*.o $LIBS -lpthread -lm -lc++ -o "$OUT/dplay8_selftest"
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy "$OUT/dplay8_selftest"
