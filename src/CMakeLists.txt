#
# This file is part of the koala project with MIT License.
# Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
#

include(${PROJECT_SOURCE_DIR}/cmake/bison.cmake)

run_flex(
    ${PROJECT_SOURCE_DIR}/src/parser/koala.l
    ${PROJECT_BINARY_DIR}/src/parser/koala_lex.c
    ${PROJECT_BINARY_DIR}/include/parser/koala_lex.h)

run_bison(
    ${PROJECT_SOURCE_DIR}/src/parser/koala.y
    ${PROJECT_BINARY_DIR}/src/parser/koala_yacc.c
    ${PROJECT_BINARY_DIR}/include/parser/koala_yacc.h)

set(KLR_SOURCES
    klr/opcode.c
    klr/ir.c
    klr/specialize.c
    klr/insn.c
    klr/printer.c
    klr/domtree.c
    klr/looptree.c
    klr/verify.c
    # traditional (-O1) passes and the passes shared by both pipelines
    klr/opt/const_copy_prop.c
    klr/opt/dce.c
    klr/opt/cfg_bb_opt.c
    klr/opt/normalize.c
    klr/opt/lvn.c
    klr/opt/unroll.c
    klr/opt/inline.c
    klr/opt/inline_cost.c
    klr/opt/opt.c
    klr/opt/pass.c
    # SSA (-O2) only
    klr/ssa/ssa.c
    klr/ssa/sccp.c
    klr/ssa/sccp_fold.c
    klr/ssa/gvn.c
    klr/ssa/licm.c
    klr/ssa/unroll_ssa.c
    klr/ssa/phi_coalescing.c
    klr/ssa/ssa_copy_prop.c
    )

add_library(klir SHARED ${KLR_SOURCES})
target_link_libraries(klir koala_common m)

set(PARSER_SRC
    ${PROJECT_BINARY_DIR}/src/parser/koala_yacc.c
    ${PROJECT_BINARY_DIR}/src/parser/koala_lex.c
    parser/ast.c
    parser/parser.c
    parser/parser_expr.c
    parser/parser_generic.c
    parser/symbol.c
    parser/typespec.c
    parser/write_klc.c
    parser/read_klc.c
    parser/irgen.c
    parser/backend/isel.c
    parser/backend/liveness.c
    parser/backend/lsra.c
    parser/backend/simple_reg_alloc.c
    parser/backend/lower_operands.c
    parser/backend/cgen.c
    )

add_library(parser STATIC ${PARSER_SRC})
target_link_libraries(parser klir koala_common m)

add_executable(koalac_out parser/koalac.c)
target_link_libraries(koalac_out parser)
set_target_properties(koalac_out PROPERTIES
    OUTPUT_NAME koalac)
# koalac now links libklir.so; make the installed binary find it next to
# libkoala.so without LD_LIBRARY_PATH, same as koala_out below.
set_target_properties(koalac_out PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")

set(COMMON_SOURCES
    common/atom.c
    common/log.c
    common/mm.c
    common/str.c
    common/lldq.c
    common/wsdeque.c
    common/vector.c
    common/ring.c
    common/heap.c
    common/hashmap.c
    common/buffer.c
    common/bitset.c
    common/dominance.c
    common/gvn_dvnt.c
    common/gvn_rpo.c
    common/utf8.c
    common/klc.c
    common/koalapath.c)

add_library(koala_common STATIC ${COMMON_SOURCES})
set_target_properties(koala_common PROPERTIES POSITION_INDEPENDENT_CODE ON)

# G context switch: one C file (initial frame) + one asm file (switch)
# per CPU architecture, runtime/co/co_ctx_<arch>.{c,S}
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(KOALA_CO_ARCH x86_64)
else()
    message(FATAL_ERROR "co: unsupported CPU architecture '${CMAKE_SYSTEM_PROCESSOR}'")
endif()

set(KOALA_SHARED_SOURCES
    # native packages resolve the utf8_* rune API from libkoala.so
    common/utf8.c
    # native packages (koala/collections) resolve the ring_* API from libkoala.so
    common/ring.c
    objects/boolobj.c
    objects/floatobj.c
    objects/funcobj.c
    objects/fieldobj.c
    objects/intobj.c
    objects/modobj.c
    objects/nilobj.c
    objects/strobj.c
    objects/typeobj.c
    objects/tupleobj.c
    objects/rangeobj.c
    objects/sliceobj.c
    objects/listobj.c
    objects/dictobj.c
    objects/dictmap.c
    objects/hashset.c
    objects/bytesobj.c
    objects/bytebuf.c
    objects/excobj.c
    runtime/format.c
    runtime/slice_adjust.c
    runtime/symtbl.c
    runtime/gc_cms.c
    runtime/gcspan.c
    runtime/gcwb.c
    runtime/co/co_stack.c
    runtime/co/co_ctx_${KOALA_CO_ARCH}.c
    runtime/co/co_ctx_${KOALA_CO_ARCH}.S
    runtime/co/co_m.c
    runtime/co/co_p.c
    runtime/co/co_g.c
    runtime/native_libs.c
    runtime/args.c
    runtime/do_cast.c
    modules/builtin.c
    modules/fs.c
    modules/os.c
    modules/sys.c
    modules/gc.c
    modules/co/co.c
    modules/co/mutex.c
    )

add_library(koala SHARED ${KOALA_SHARED_SOURCES})
target_link_libraries(koala koala_common pthread m dl ffi)

set(KOALA_SOURCES
    runtime/vm.c
    runtime/eval.c
    runtime/run_test.c
    runtime/load_module.c
    runtime/debug.c
    jit/jit.c
    jit/emit.c
    jit/printer.c
    jit/disasm.c
    koala.c
    )
add_executable(koala_out ${KOALA_SOURCES})

# Export the executable's symbols so dlopen'd native packages can call back
# into the runtime (e.g. kl_call_code to run a component's __init__).
target_link_options(koala_out PRIVATE -rdynamic)
target_link_libraries(koala_out koala)
set_target_properties(koala_out PROPERTIES
    OUTPUT_NAME koala)

# `cmake --install` drops the build-tree RPATH of an executable. Set the
# install one explicitly, so <prefix>/bin/koala finds <prefix>/lib/libkoala.so
# without LD_LIBRARY_PATH, exactly as the binary copied by release.sh does.
set_target_properties(koala_out PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")

# add_executable(koala_dump ${PROJECT_SOURCE_DIR}/tools/klc-dump.c)
# target_link_libraries(koala_dump parser)
# set_target_properties(koala_dump PROPERTIES
#     OUTPUT_NAME klc-dump)

install(TARGETS koala DESTINATION koala-${KOALA_VERSION_MAIN}/lib)
install(TARGETS klir DESTINATION koala-${KOALA_VERSION_MAIN}/lib)
install(TARGETS koalac_out DESTINATION koala-${KOALA_VERSION_MAIN}/bin)
install(TARGETS koala_out DESTINATION koala-${KOALA_VERSION_MAIN}/bin)

# Static common library (utf8 etc.) for standalone native C tests, so they
# link the installation instead of compiling sources from this checkout.
install(TARGETS koala_common DESTINATION koala-${KOALA_VERSION_MAIN}/lib)

# Generated version header, installed alongside the other public headers so
# native packages can read KOALA_VERSION from the toolchain.
install(FILES ${PROJECT_BINARY_DIR}/include/version.h
    DESTINATION koala-${KOALA_VERSION_MAIN}/include/koala)

# Public headers for native package development (koala-libs). Installed
# under include/koala/ so external packages depend on the toolchain, not
# on this source tree. Compiler-only headers are excluded.
install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/common
    DESTINATION koala-${KOALA_VERSION_MAIN}/include/koala
    FILES_MATCHING
    PATTERN "*.h"
    PATTERN "codebuffer.h" EXCLUDE
    PATTERN "dominance.h" EXCLUDE
    PATTERN "gvn.h" EXCLUDE
    PATTERN "koalapath.h" EXCLUDE
    PATTERN "queue.h" EXCLUDE)

install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/runtime
    DESTINATION koala-${KOALA_VERSION_MAIN}/include/koala
    FILES_MATCHING PATTERN "*.h")

# install(TARGETS koala_dump DESTINATION koala-${KOALA_VERSION_MAIN}/bin)

# `wombat` build tool script, installed alongside koala/koalac
install(PROGRAMS ${PROJECT_SOURCE_DIR}/tools/wombat
    DESTINATION koala-${KOALA_VERSION_MAIN}/bin)

install(FILES ../tools/completions/wombat.bash
    DESTINATION $ENV{HOME}/.local/share/bash-completion/completions
    RENAME wombat)

include(${PROJECT_SOURCE_DIR}/cmake/symlink.cmake)

install_symlink(
    ./koala-${KOALA_VERSION_MAIN}
    ${CMAKE_INSTALL_PREFIX}/koala)

install_symlink(
    ../lib/koala/bin/koalac
    ${CMAKE_INSTALL_PREFIX}/../bin/koalac)

install_symlink(
    ../lib/koala/bin/koala
    ${CMAKE_INSTALL_PREFIX}/../bin/koala)

install_symlink(
    ../lib/koala/include
    ${CMAKE_INSTALL_PREFIX}/../include/koala)

install_symlink(
    ../lib/koala/bin/klc-dump
    ${CMAKE_INSTALL_PREFIX}/../bin/klc-dump)

install_symlink(
    ../lib/koala/bin/wombat
    ${CMAKE_INSTALL_PREFIX}/../bin/wombat)

install_symlink(
    ./koala/lib/libkoala.so
    ${CMAKE_INSTALL_PREFIX}/../lib/libkoala.so)
