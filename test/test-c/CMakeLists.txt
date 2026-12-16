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

# GC sources compiled into the tests that exercise gc.c directly (gc.c depends
# on gcwb.c and gcspan.c); keep them together so a new GC module is added once.
set(KOALA_GC_SOURCES
    ${PROJECT_SOURCE_DIR}/src/runtime/gc.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)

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

# gc.c is compiled into the test: libkoala needs symbols of the koala binary.
add_executable(test_gc test_gc.c ${KOALA_GC_SOURCES})
target_link_libraries(test_gc koala_common pthread m)
add_test(NAME c_gc COMMAND test_gc)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc)

# shadow stack: native temporary roots, gc.c compiled into the test.
add_executable(test_gc_shadowstack test_gc_shadowstack.c ${KOALA_GC_SOURCES})
target_link_libraries(test_gc_shadowstack koala_common pthread m)
add_test(NAME c_gc_shadowstack COMMAND test_gc_shadowstack)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_shadowstack)

# P-local write barrier buffer (CMS v1 step 3): the private module is compiled
# straight into the test; malloc is wrapped at link time to inject allocation
# failure without any test-only hook in the production code.
add_executable(test_gc_wb test_gc_wb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c)
target_include_directories(test_gc_wb PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
target_link_options(test_gc_wb PRIVATE -Wl,--wrap=malloc)
target_link_libraries(test_gc_wb pthread m)
add_test(NAME c_gc_wb COMMAND test_gc_wb)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_wb)

# P-local new-black buffer (CMS v1 step 9.2): the private module is compiled
# straight into the test; malloc is wrapped at link time to inject chunk
# allocation failure without any test-only hook in the production code.
add_executable(test_gc_newblack test_gc_newblack.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c)
target_include_directories(test_gc_newblack PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
target_link_options(test_gc_newblack PRIVATE -Wl,--wrap=malloc)
target_link_libraries(test_gc_newblack pthread m)
add_test(NAME c_gc_newblack COMMAND test_gc_newblack)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_newblack)

# Class instance field write barrier (CMS v1 step 5): the test white-box
# includes gc.c to drive gc_switch and inspect the WBBuffer/queue directly;
# production carries no phase hook. Real interpreter/JIT field-store semantics
# (GC_FULL, barrier off) run in test/test-run/test_jit_set_field.kl.
add_executable(test_gc_field_wb test_gc_field_wb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_include_directories(test_gc_field_wb PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
target_link_libraries(test_gc_field_wb koala_common pthread m)
add_test(NAME c_gc_field_wb COMMAND test_gc_field_wb)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_field_wb)

# Real-path field write barrier integration (CMS v1 step 5): a mini koala.
# eval.c + jit/*.c live in the koala binary, so they are compiled into the
# test; gc.c is white-box included (gc_switch + WBQueue inspection, the
# test_gc_field_wb.c precedent). libkoala.so supplies the object runtime;
# --export-dynamic lets the test's gc/scheduler symbols PREEMPT libkoala's
# copies (ELF global scope, the koala binary's -rdynamic mechanism), so every
# allocation and barrier record lands in the single white-box heap.
add_executable(test_gc_field_vm test_gc_field_vm.c
    ${PROJECT_SOURCE_DIR}/src/runtime/eval.c
    ${PROJECT_SOURCE_DIR}/src/jit/jit.c
    ${PROJECT_SOURCE_DIR}/src/jit/emit.c
    ${PROJECT_SOURCE_DIR}/src/jit/printer.c
    ${PROJECT_SOURCE_DIR}/src/jit/disasm.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_include_directories(test_gc_field_vm PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
target_link_options(test_gc_field_vm PRIVATE -Wl,--export-dynamic)
target_link_libraries(test_gc_field_vm koala koala_common pthread m)
add_test(NAME c_gc_field_vm COMMAND test_gc_field_vm)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_field_vm)

# VM call frame initialization (issue 164): the test_gc_field_vm mini koala
add_executable(test_vm_frame_init test_vm_frame_init.c
    ${PROJECT_SOURCE_DIR}/src/runtime/eval.c
    ${PROJECT_SOURCE_DIR}/src/jit/jit.c
    ${PROJECT_SOURCE_DIR}/src/jit/emit.c
    ${PROJECT_SOURCE_DIR}/src/jit/printer.c
    ${PROJECT_SOURCE_DIR}/src/jit/disasm.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_include_directories(test_vm_frame_init PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
target_link_options(test_vm_frame_init PRIVATE -Wl,--export-dynamic)
target_link_libraries(test_vm_frame_init koala koala_common pthread m)
add_test(NAME c_vm_frame_init COMMAND test_vm_frame_init)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_vm_frame_init)

# Independent STW VERIFY (CMS v1 step 4): VERIFY is a test-only feature. The
# local gcverify.c white-box includes gc.c (so gc.c is NOT compiled separately
# here) and interposes the MARK/VERIFY split; production carries no VERIFY
# code. The test builds graphs and color states by hand and calls gc_verify.
add_executable(test_gc_verify test_gc_verify.c gcverify.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_include_directories(test_gc_verify PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
target_link_options(test_gc_verify PRIVATE -Wl,--wrap=malloc -Wl,--wrap=realloc)
target_link_libraries(test_gc_verify koala_common pthread m)
add_test(NAME c_gc_verify COMMAND test_gc_verify)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_verify)

# CMS mark closure + VERIFY (steps 8.2-8.8): the test white-box includes
# gcverify.c (which includes gc.c with the MARK/VERIFY split), so it drives the
# production marking internals AND reuses the independent STW VERIFY on each
# completed closure; production carries no test hook (test_gc_field_wb.c precedent).
add_executable(test_gc_mark test_gc_mark.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_include_directories(test_gc_mark PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
target_link_libraries(test_gc_mark koala_common pthread m)
add_test(NAME c_gc_mark COMMAND test_gc_mark)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_mark)

# CMS L4 simulated cycle (step 9): black allocation and NewBlackBuffer
# registration (9.3), later Remark force-scan / full cycle / fallback. The test
# white-box includes gc.c to drive gc_switch and inspect headers and P-local
# buffers; illegal calls are checked in forked children (SIGABRT).
add_executable(test_gc_cycle test_gc_cycle.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcwb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcnb.c
    ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_include_directories(test_gc_cycle PRIVATE ${PROJECT_SOURCE_DIR}/src/runtime)
# 10B/10C: gcwb.c / gcnb.c allocation fault injection, this target only
target_compile_definitions(test_gc_cycle PRIVATE GC_WB_TEST_FAIL GC_NB_TEST_FAIL)
target_link_libraries(test_gc_cycle koala_common pthread m)
add_test(NAME c_gc_cycle COMMAND test_gc_cycle)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_cycle)

# issue 160: compiler barrier around the C-side safepoint poll (asm check)
add_test(NAME c_poll_order
    COMMAND ${CMAKE_COMMAND}
        -DCC=${CMAKE_C_COMPILER}
        -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/poll_order.c
        -DINC=${PROJECT_SOURCE_DIR}/include
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/poll_order.s
        -P ${CMAKE_CURRENT_SOURCE_DIR}/check_poll_order.cmake)

# span allocator of small GC blocks, compiled into the test.
add_executable(test_gc_span test_gc_span.c ${PROJECT_SOURCE_DIR}/src/runtime/gcspan.c)
target_link_libraries(test_gc_span koala_common pthread m)
add_test(NAME c_gc_span COMMAND test_gc_span)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_gc_span)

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

# scheduler: the co sources and gc.c are compiled into the test,
# which provides its own M (kl_m_current) instead of linking the VM.
add_executable(test_proc test_proc.c ${KOALA_CO_SOURCES} ${KOALA_GC_SOURCES})
target_link_libraries(test_proc koala_common pthread m)
add_test(NAME c_proc COMMAND test_proc)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_proc)

# scheduler under AddressSanitizer: the same sources as test_proc, instrumented
# so heap/stack/global overflows in the co code and gc.c are caught.
# ASan cannot be combined with TSan, so this is separate from test_wsdeque_tsan.
# -O0 (as in DebugASAN): at -O1 GCC infers schedule() noreturn and emits
# __asan_handle_no_return on the mmap'd scheduler stack, which ASan misreads as a
# stack-buffer-overflow (sanitizers issue #189). -O0 avoids that inference.
add_executable(test_proc_asan test_proc.c ${KOALA_CO_SOURCES} ${KOALA_GC_SOURCES})
target_compile_options(test_proc_asan PRIVATE
    -fsanitize=address -fno-omit-frame-pointer -O0)
target_link_options(test_proc_asan PRIVATE -fsanitize=address)
target_link_libraries(test_proc_asan koala_common pthread m)
add_test(NAME c_proc_asan COMMAND test_proc_asan)
set_tests_properties(c_proc_asan PROPERTIES
    ENVIRONMENT "ASAN_OPTIONS=halt_on_error=1")
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_proc_asan)

add_executable(test_inline_cost test_inline_cost.c)
target_link_libraries(test_inline_cost parser)
add_test(NAME c_inline_cost COMMAND test_inline_cost)
set_property(GLOBAL APPEND PROPERTY KOALA_C_TEST_TARGETS test_inline_cost)
