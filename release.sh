#!/bin/bash
# Build the compiler, runtime and all packages, assemble the toolchain
# tree under build/release/package and pack it into
# build/koala-<version>-<os>-<arch>.tar.gz. Nothing is installed; no
# directory outside the repository is touched.
#
# Tarball layout (same as the install tree):
#   koala-<ver>/bin/{koala,koalac,wombat}
#   koala-<ver>/lib/{libkoala.so,libkoala_common.a,std/,koala/,libkoala_*.so}
#   koala-<ver>/include/koala/{version.h,common/,runtime/}

set -e

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="$ROOT/build/release"
PKG="$BUILD/package"

ver() { sed -n "s/^set(KOALA_VERSION_$1 \([0-9]*\))/\1/p" "$ROOT/CMakeLists.txt"; }
VERSION="$(ver MAJOR).$(ver MINOR).$(ver PATCH)"
DIRNAME="koala-$(ver MAJOR).$(ver MINOR)"
PREFIX="$PKG/$DIRNAME"

rm -rf "$PKG"
mkdir -p "$PREFIX/bin" "$PREFIX/lib" "$PREFIX/include/koala"

# 1. Compiler + runtime.
cmake -G Ninja -S "$ROOT" -B "$BUILD" \
    -DCMAKE_BUILD_TYPE=release \
    -DSKIP_TESTS=ON
cmake --build "$BUILD"

# 2. Bootstrap std and the packages wombat needs, with the fresh compiler.
PATH="$BUILD/bin:$PATH" bash "$ROOT/bootstrap.sh"

# 3. Assemble the toolchain tree (mirrors the install layout).
cp "$BUILD/bin/koala" "$BUILD/bin/koalac" "$PREFIX/bin/"
cp "$ROOT/tools/wombat" "$PREFIX/bin/"
cp "$BUILD/lib/libkoala.so" "$BUILD/lib/libkoala_common.a" "$PREFIX/lib/"
cp "$BUILD/include/version.h" "$PREFIX/include/koala/"
cp -r "$ROOT/include/common" "$ROOT/include/runtime" "$PREFIX/include/koala/"
rm -f "$PREFIX/include/koala/common/codebuffer.h" \
      "$PREFIX/include/koala/common/dominance.h" \
      "$PREFIX/include/koala/common/gvn.h" \
      "$PREFIX/include/koala/common/queue.h"

# 4. Build every package with the assembled toolchain.
export PATH="$PREFIX/bin:$PATH"
export LD_LIBRARY_PATH="$PREFIX/lib"
export KOALA_PATH="$ROOT/libs/std/dist:$ROOT/libs/koala/dist"
(cd "$ROOT/libs" && wombat build std && wombat build koala)

# 5. Ship the package artifacts.
cp -r "$ROOT/libs/std/dist/." "$ROOT/libs/koala/dist/." "$PREFIX/lib/"

# 6. Validate the assembled tree.
export KOALA_PATH="$PREFIX/lib"
wombat --version
(cd "$ROOT/libs" && wombat test std && wombat test koala)

# 7. Pack.
OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
TARBALL="$ROOT/build/koala-$VERSION-$OS-$(uname -m).tar.gz"
tar czf "$TARBALL" -C "$PKG" "$DIRNAME"

echo ""
echo "✅ $TARBALL"