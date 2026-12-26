#
# This file is part of the koala project with MIT License.
# Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
#
# C unit tests, registered in ctest as `c_<module>`.
#
# Each test lives in its own file, `test_<module>.c`, next to this CMakeLists,
# and includes the module header from include/common. The module itself already
# lives in `koala_common`, and an archive member is only pulled in when a symbol
# is still missing, so linking it here gives the test its dependencies (mm,
# log, ...) without duplicating the source under test.

# runtime sources compiled into the tests below
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(KOALA_CO_ARCH x86_64)
else()
    message(FATAL_ERROR "co: unsupported CPU architecture '${CMAKE_SYSTEM_PROCESSOR}'")
endif()
set(KOALA_CO_STACK_SOURCES
    ${PROJECT_SOURCE_DIR}/src/runtime/co/co_stack.c
    ${PROJECT_SOURCE_DIR}/src/runtime/co/co_ctx_${KOALA_CO_ARCH}.c
    ${PROJECT_SOURCE_DIR}/src/runtime/co/co_ctx_${KOALA_CO_ARCH}.S)
set(KOALA_CO_SOURCES
    ${KOALA_CO_STACK_SOURCES}
    ${PROJECT_SOURCE_DIR}/src/runtime/co/co_m.c
    ${PROJECT_SOURCE_DIR}/src/runtime/co/co_p.c
    ${PROJECT_SOURCE_DIR}/src/runtime/co/co_g.c)

function(common_utest name)
    add_executable(test_${name} test_${name}.c)
    target_link_libraries(test_${name} koala_common m)

    add_test(NAME c_${name} COMMAND test_${name})

    set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_${name})
endfunction()

common_utest(ring)
common_utest(heap)
common_utest(utf8)
common_utest(dominance)
common_utest(gvn)
common_utest(koalapath)

add_executable(test_wsdeque test_wsdeque.c)
target_link_libraries(test_wsdeque koala_common pthread m)
add_test(NAME c_wsdeque COMMAND test_wsdeque)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_wsdeque)

# wsdeque under ThreadSanitizer: the sources are compiled into the test so
# they are instrumented too. TSan cannot be combined with ASan.
if(NOT CMAKE_BUILD_TYPE STREQUAL DebugASAN)
    add_executable(test_wsdeque_tsan test_wsdeque.c
        ${PROJECT_SOURCE_DIR}/src/common/wsdeque.c
        ${PROJECT_SOURCE_DIR}/src/common/mm.c
        ${PROJECT_SOURCE_DIR}/src/common/log.c)
    target_compile_options(test_wsdeque_tsan PRIVATE
        -fsanitize=thread -fno-omit-frame-pointer -O1)
    target_link_options(test_wsdeque_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(test_wsdeque_tsan pthread m)
    add_test(NAME c_wsdeque_tsan COMMAND test_wsdeque_tsan)
    set_tests_properties(c_wsdeque_tsan PROPERTIES
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1")
    set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_wsdeque_tsan)
endif()

# gc_cms.c is compiled into the test (stw mode pinned below): libkoala needs
# symbols of the koala binary. gcwb.c provides the barrier buffer exchange.
add_executable(test_gc test_gc.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gc_cms.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c)
target_link_libraries(test_gc koala_common pthread m)
add_test(NAME c_gc COMMAND test_gc)
# stw-semantics assertions (single-P caller collection, frozen world in
# on_collect): pin the mode so an exported KOALA_GC_MODE=cms cannot skew them
set_tests_properties(c_gc PROPERTIES ENVIRONMENT "KOALA_GC_MODE=stw")
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc)

# shadow stack: native temporary roots, gc_cms.c compiled into the test.
add_executable(test_gc_shadowstack test_gc_shadowstack.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gc_cms.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c)
target_link_libraries(test_gc_shadowstack koala_common pthread m)
add_test(NAME c_gc_shadowstack COMMAND test_gc_shadowstack)
set_tests_properties(c_gc_shadowstack PROPERTIES ENVIRONMENT "KOALA_GC_MODE=stw")
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_shadowstack)

# span allocator of small GC blocks, compiled into the test.
add_executable(test_gc_span test_gc_span.c ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_link_libraries(test_gc_span koala_common pthread m)
add_test(NAME c_gc_span COMMAND test_gc_span)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_span)

# write-barrier buffer exchange (WBCache, issue gh-146 step 1), compiled into
# the test; gcwb.c only needs pthread and libc.
add_executable(test_gcwb test_gcwb.c ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c)
target_link_libraries(test_gcwb koala_common pthread m)
add_test(NAME c_gcwb COMMAND test_gcwb)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gcwb)

# write-barrier primitives (issue gh-146 step 2.1). gc_cms.c is included
# white-box by the test (to drive its phase/colors), so it is not compiled
# separately here; gcspan.c and gcwb.c provide the allocator and buffer exchange.
add_executable(test_gc_cms test_gc_cms.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c)
target_link_libraries(test_gc_cms koala_common pthread m)
add_test(NAME c_gc_cms COMMAND test_gc_cms)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_cms)

# G stack and context primitives: compiled into the test with the
# arch-specific sources.
add_executable(test_fiber test_fiber.c ${KOALA_CO_STACK_SOURCES})
target_link_libraries(test_fiber koala_common m)
add_test(NAME c_fiber COMMAND test_fiber)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_fiber)

# deep C recursion needs a 2M task stack (ASan frames); kl_g_config caches
# the environment per process, so it lives in its own executable
add_executable(test_fiber_deep test_fiber_deep.c ${KOALA_CO_STACK_SOURCES})
target_link_libraries(test_fiber_deep koala_common m)
add_test(NAME c_fiber_deep COMMAND test_fiber_deep)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_fiber_deep)

# scheduler: the co sources and gc_cms.c are compiled into the test,
# which provides its own M (kl_m_current) instead of linking the VM.
add_executable(test_proc test_proc.c ${KOALA_CO_SOURCES}
    ${PROJECT_SOURCE_DIR}/src/runtime/gc_cms.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c)
target_link_libraries(test_proc koala_common pthread m)
add_test(NAME c_proc COMMAND test_proc)
set_tests_properties(c_proc PROPERTIES ENVIRONMENT "KOALA_GC_MODE=stw")
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_proc)

# scheduler under AddressSanitizer: the same sources as test_proc, instrumented
# so heap/stack/global overflows in the co code and gc_cms.c are caught.
# ASan cannot be combined with TSan, so this is separate from test_wsdeque_tsan.
# -O0 (as in DebugASAN): at -O1 GCC infers schedule() noreturn and emits
# __asan_handle_no_return on the mmap'd scheduler stack, which ASan misreads as a
# stack-buffer-overflow (sanitizers issue #189). -O0 avoids that inference.
add_executable(test_proc_asan test_proc.c ${KOALA_CO_SOURCES}
    ${PROJECT_SOURCE_DIR}/src/runtime/gc_cms.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c)
target_compile_options(test_proc_asan PRIVATE
    -fsanitize=address -fno-omit-frame-pointer -O0)
target_link_options(test_proc_asan PRIVATE -fsanitize=address)
target_link_libraries(test_proc_asan koala_common pthread m)
add_test(NAME c_proc_asan COMMAND test_proc_asan)
set_tests_properties(c_proc_asan PROPERTIES
    ENVIRONMENT "ASAN_OPTIONS=halt_on_error=1;KOALA_GC_MODE=stw")
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_proc_asan)

add_executable(test_inline_cost test_inline_cost.c)
# inline_cost is compiled into the parser archive together with the rest
# of the KLR passes, so the parser-side symbols (typespec/symbol) resolve
# from the same archive; cmd_opt is defined by the test itself, just as
# koalac.c defines it for the compiler.
target_link_libraries(test_inline_cost parser)
target_link_options(test_inline_cost PRIVATE "-Wl,--allow-shlib-undefined")
add_test(NAME c_inline_cost COMMAND test_inline_cost)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_inline_cost)
