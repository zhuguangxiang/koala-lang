#!/bin/bash
# Build and run tests in the AddressSanitizer configuration (DebugASAN).
# Mirrors test-debug.sh; output goes to build/asan.
#
# Both memory-error detection and the leak check are regression gates: the
# compiler releases every malloc-backed container before free_alloc_mem()
# (klr_destroy_module / kl_fini_codegen / fini_parser), and the VM is clean.

# Fail fast on any build-step error (configure/clean/all); the two test
# targets below aggregate their exit codes instead, so a lit failure does
# not skip the C unit tests and still propagates via `exit $rc`.
set -euo pipefail

mkdir -p build/asan && cd build/asan

# Force the ASan-instrumented library ahead of any installed copy so lit actually
# exercises sanitizer coverage: LD_LIBRARY_PATH outranks the binary's RUNPATH,
# and the lit site config bakes it in at configure time.
export LD_LIBRARY_PATH="$PWD/lib:$PWD/../../test/test_pkg${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
# Full memory-error detection plus the leak check. Override by exporting
# ASAN_OPTIONS before running this script.
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}"

cmake -G Ninja ../.. \
    -DCMAKE_BUILD_TYPE=DebugASAN \
    -DSKIP_TESTS=OFF

cmake --build . --target clean
cmake --build . --target all

# Run both test suites even if one fails, then exit non-zero if either failed.
rc=0
cmake --build . --target lit-tests || rc=1
# C unit tests (ctest `c_` prefix, e.g. c_ring), lives in test/test-c
cmake --build . --target koala-c-tests || rc=1

echo "Done."
exit $rc
