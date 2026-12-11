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
#   koala-<ver>/share/bash-completion/completions/wombat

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
# Shell completion for wombat (bash). bash-completion loads it from
# ~/.local/share/bash-completion/completions/, where the user copies it.
mkdir -p "$PREFIX/share/bash-completion/completions"
cp "$ROOT/tools/completions/wombat.bash" "$PREFIX/share/bash-completion/completions/wombat"
cp "$BUILD/lib/libkoala.so" "$BUILD/lib/libkoala_common.a" "$PREFIX/lib/"

# Headers are shipped too: wombat compiles a native package with
# -I <prefix>/include/koala/{common,runtime}, found from the koala binary.
cp "$BUILD/include/version.h" "$PREFIX/include/koala/"
cp -r "$ROOT/include/common" "$ROOT/include/runtime" "$PREFIX/include/koala/"
rm -f "$PREFIX/include/koala/common/codebuffer.h" \
      "$PREFIX/include/koala/common/dominance.h" \
      "$PREFIX/include/koala/common/gvn.h" \
      "$PREFIX/include/koala/common/koalapath.h" \
      "$PREFIX/include/koala/common/queue.h"

# 4. Build every package with the assembled toolchain.
# PATH points at the assembled bin, KOALA_PATH at the freshly built dists;
# bin/koala also locates ../lib relative to itself.
export PATH="$PREFIX/bin:$PATH"
export KOALA_PATH="$ROOT/libs/std/dist:$ROOT/libs/koala/dist"
(cd "$ROOT/libs" && wombat build std && wombat build koala)

# 5. Ship the package artifacts.
cp -r "$ROOT/libs/std/dist/." "$ROOT/libs/koala/dist/." "$PREFIX/lib/"

# 6. Validate the assembled tree.
export KOALA_PATH="$PREFIX/lib"

# The driver must not depend on an absolute build path or on
# LD_LIBRARY_PATH, neither of which exists on a user's machine.
if readelf -d "$PREFIX/bin/koala" | grep -E 'RPATH|RUNPATH' | grep -qE '(\[|:) /'; then
    echo "release.sh: bin/koala has an absolute RPATH" >&2
    exit 1
fi
(cd / && env -u LD_LIBRARY_PATH -u KOALA_PATH "$PREFIX/bin/koala" -e 'print("release check ok")')

# koalac is run on its own too: it must find the standard library without
# KOALA_PATH and outside the source tree, like koala does. The compiled
# .klc is then executed, so the check covers the whole pipeline.
CHECK="$(mktemp -d)"
trap 'rm -rf "$CHECK"' EXIT
printf 'import "koala/json"\nfunc main() {\n    print("koalac check ok")\n}\n' > "$CHECK/check.kl"
(cd "$CHECK" && env -u KOALA_PATH "$PREFIX/bin/koalac" --cgen --write-klc check.kl -o check.klc)
(cd "$CHECK" && env -u KOALA_PATH "$PREFIX/bin/koala" check.klc)

wombat --version
(cd "$ROOT/libs" && wombat test std && wombat test koala)

# 7. Pack.
OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
TARBALL="$ROOT/build/koala-$VERSION-$OS-$(uname -m).tar.gz"
tar czf "$TARBALL" -C "$PKG" "$DIRNAME"

echo ""
echo "✅ $TARBALL"