#!/bin/bash

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Rebuild the std library with the installed compiler.
(cd "$ROOT/libs" && wombat build --force std) || {
    echo "wombat build failed."
    exit 1
}

# std library tests, run by the installed koala
(cd "$ROOT/libs" && wombat test std) || {
    echo "wombat test failed."
    exit 1
}

echo ""
echo "=============================================="
echo " workspace: test (JIT disabled)"
echo "=============================================="

(cd "$ROOT/libs" && KOALA_JIT=0 wombat test std) || {
    echo "wombat test with JIT disabled failed."
    exit 1
}

# Official koala packages (libs/koala), built and tested the same way.
(cd "$ROOT/libs" && wombat build --force koala) || {
    echo "wombat build failed."
    exit 1
}

(cd "$ROOT/libs" && wombat test koala) || {
    echo "wombat test failed."
    exit 1
}

echo ""
echo "=============================================="
echo " workspace: test (JIT disabled)"
echo "=============================================="

(cd "$ROOT/libs" && KOALA_JIT=0 wombat test koala) || {
    echo "wombat test with JIT disabled failed."
    exit 1
}

# The demo workspace lives in examples/demo.
(cd "$ROOT/examples/demo" && wombat build --force) || {
    echo "wombat build failed."
    exit 1
}

(cd "$ROOT/examples/demo" && wombat test) || {
    echo "wombat test failed."
    exit 1
}

# no-jit
(cd "$ROOT/examples/demo" && KOALA_JIT=0 wombat test) || {
    echo "wombat test with JIT disabled failed."
    exit 1
}

echo ""
echo "=============================================="
echo " SSA passes: build --force -O, test -O"
echo "=============================================="

# std: rebuild every artifact with SSA optimizations, then test again.
(cd "$ROOT/libs" && wombat build --force -O std) || {
    echo "wombat build failed."
    exit 1
}

(cd "$ROOT/libs" && wombat test -O std) || {
    echo "wombat test failed."
    exit 1
}

(cd "$ROOT/libs" && wombat test --no-jit -O std) || {
    echo "wombat test with JIT disabled failed."
    exit 1
}

# koala: the same SSA passes.
(cd "$ROOT/libs" && wombat build --force -O koala) || {
    echo "wombat build failed."
    exit 1
}

(cd "$ROOT/libs" && wombat test -O koala) || {
    echo "wombat test failed."
    exit 1
}

(cd "$ROOT/libs" && wombat test --no-jit -O koala) || {
    echo "wombat test with JIT disabled failed."
    exit 1
}

# demo: the same SSA passes.
(cd "$ROOT/examples/demo" && wombat build --force -O) || {
    echo "wombat build failed."
    exit 1
}

(cd "$ROOT/examples/demo" && wombat test -O) || {
    echo "wombat test failed."
    exit 1
}

(cd "$ROOT/examples/demo" && wombat test --no-jit -O) || {
    echo "wombat test with JIT disabled failed."
    exit 1
}

echo "Done."

# cd build/debug

# cmake --build . --target install
