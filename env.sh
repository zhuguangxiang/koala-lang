#!/bin/bash

# export PATH=$PATH:$(pwd)/
# Installed third-party packages (koala-libs) live under the stable `koala`
# symlink; add them to KOALA_PATH (imports). The runtime locates native
# libkoala_*.so next to the .klc / along KOALA_PATH on its own; the
# LD_LIBRARY_PATH entries below remain as a fallback for older toolchains.
export KOALA_PATH="$(pwd)/libs/std/dist/:$(pwd)/libs/koala/dist/:$(pwd)/test/:$HOME/.local/lib/koala/lib/third-packages/:$(pwd)/"
export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:$HOME/.local/lib:$HOME/.local/lib/koala/lib/third-packages/koala:$(pwd)/test/test_pkg

# Tab completion for wombat
if [ -f "$(pwd)/tools/completions/wombat.bash" ]; then
    source "$(pwd)/tools/completions/wombat.bash"
fi
