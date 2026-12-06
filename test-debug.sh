#!/bin/bash
# Script to build and run tests in debug configuration

mkdir -p build/debug && cd build/debug

# Load the freshly-built libkoala.so from build/debug/lib, not an installed copy
# (e.g. ~/.local/lib). LD_LIBRARY_PATH outranks the binary's RUNPATH, and the lit
# site config bakes in $ENV{LD_LIBRARY_PATH} at configure time, so set it here
# before configuring.
export LD_LIBRARY_PATH="$PWD/lib:$PWD/../../test/test_pkg${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

cmake -G Ninja ../.. \
    -DCMAKE_BUILD_TYPE=debug \
    -DSKIP_TESTS=OFF

cmake --build . --target clean
cmake --build . --target all
# cmake --build . --target koala-tests
cmake --build . --target lit-tests
# C unit tests (ctest `c_` prefix, e.g. c_ring), lives in test/test-c
cmake --build . --target koala-c-tests

# ctest -R "max" --output-on-failure

echo "Done."
