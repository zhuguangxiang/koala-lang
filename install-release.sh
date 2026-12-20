#!/bin/bash

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

mkdir -p build/release && cd build/release

cmake -G Ninja ../.. \
    -DCMAKE_BUILD_TYPE=release \
    -DCMAKE_VERBOSE_MAKEFILE=OFF \
    -DSKIP_TESTS=OFF

cmake --build . --target install || exit 1

# Packages are installed by wombat itself, not by CMake. The freshly
# installed toolchain runs wombat; KOALA_PATH points at the source dists
# so wombat's own imports resolve even on a first install. `wombat build`
# first refreshes any dist built by an older toolchain version.
ver() { sed -n "s/^set(KOALA_VERSION_$1 \([0-9]*\))/\1/p" "$ROOT/CMakeLists.txt"; }
PREFIX="$HOME/.local/lib/koala-$(ver MAJOR).$(ver MINOR)"

export PATH="$PREFIX/bin:$PATH"
export KOALA_PATH="$ROOT/libs/std/dist:$ROOT/libs/koala/dist"

(cd "$ROOT/libs" && wombat build std && wombat install std &&
    wombat build koala && wombat install koala)
