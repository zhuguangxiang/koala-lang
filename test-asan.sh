#!/bin/bash
# Build and run tests in the AddressSanitizer configuration (DebugASAN).
# Mirrors test-debug.sh; output goes to build/asan.
#
# Known pre-existing ASan findings (in the compiler / VM, unrelated to the GC
# rooting audit), so a fully clean run is NOT expected until they are fixed
# separately:
#   - heap-use-after-free in src/parser/opt/sccp.c (remove_unreachable_blocks
#     writes a block already freed by klr_erase_block).
#   - stack-use-after-scope in src/koala.c (run_cmd / compile).
#   - "stack overflow" in multi-threaded co tests: ASan-inflated C stack frames
#     trip the VM stack guard (fiber-stack limitation; ASan single-thread is clean).

mkdir -p build/asan && cd build/asan

# Force the ASan-instrumented library ahead of any installed copy so lit actually
# exercises sanitizer coverage: LD_LIBRARY_PATH outranks the binary's RUNPATH,
# and the lit site config bakes it in at configure time.
export LD_LIBRARY_PATH="$PWD/lib:$PWD/../../test/test_pkg${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
# Keep full memory-error detection; disable the leak check (benign teardown
# leaks). Override by exporting ASAN_OPTIONS before running this script.
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}"

cmake -G Ninja ../.. \
    -DCMAKE_BUILD_TYPE=DebugASAN \
    -DSKIP_TESTS=OFF

cmake --build . --target clean
cmake --build . --target all
cmake --build . --target lit-tests
# C unit tests (ctest `c_` prefix, e.g. c_ring), lives in test/test-c
cmake --build . --target koala-c-tests

echo "Done."
