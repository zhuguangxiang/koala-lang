#!/bin/bash
# Build `libs/std` and the `libs/koala` packages that `wombat` needs,
# using the `koala`/`koalac` in PATH.
#
# `std/builtin` is the language core: it is compiled by `koalac` with
# `--build-stdlib`, because it must not import `std/builtin` itself. Every
# other package is a plain `koala -c`. The order below follows `dependencies`
# in each `__pkg__.toml` (`koala/wombat` comes after `koala/argparse` and
# `koala/toml`).
#
# Imports resolve against the dist dirs being built, so the bootstrap is
# self-consistent and does not depend on any installed library generation.
#
# Afterwards `wombat` works: build the remaining packages with
# `wombat build koala` and run tests with `wombat test std` / `wombat test koala`.

set -e

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT/libs"

export KOALA_PATH="$ROOT/libs/std/dist:$ROOT/libs/koala/dist"

mkdir -p std/dist/std koala/dist/koala

koalac --build-stdlib --cgen --write-klc --fusion -o std/dist/std/builtin.klc --package-name=std/builtin std/builtin
koala -c -o std/dist/std/io.klc --package-name=std/io std/io
koala -c -o std/dist/std/os.klc --package-name=std/os std/os
koala -c -o std/dist/std/fs.klc --package-name=std/fs std/fs
koala -c -o std/dist/std/sys.klc --package-name=std/sys std/sys
koala -c -o std/dist/std/gc.klc --package-name=std/gc std/gc
koala -c -o std/dist/std/ut.klc --package-name=std/ut std/ut
koala -c -o std/dist/std/co.klc --package-name=std/co std/co
koala -c -o std/dist/std/prelude.klc --package-name=std/prelude std/prelude

koala -c -o koala/dist/koala/toml.klc --package-name=koala/toml koala/toml
koala -c -o koala/dist/koala/argparse.klc --package-name=koala/argparse koala/argparse
koala -c -o koala/dist/koala/wombat.klc --package-name=koala/wombat koala/wombat