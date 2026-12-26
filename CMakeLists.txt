
cmake_minimum_required(VERSION 3.22)

project(koala-lang LANGUAGES C ASM)

# verion
set(KOALA_VERSION_MAJOR 0)
set(KOALA_VERSION_MINOR 545)
set(KOALA_VERSION_PATCH 0)
set(KOALA_VERSION_MAIN "${KOALA_VERSION_MAJOR}.${KOALA_VERSION_MINOR}")
set(KOALA_VERSION "${KOALA_VERSION_MAIN}.${KOALA_VERSION_PATCH}")

configure_file(
    ${PROJECT_SOURCE_DIR}/include/version.h.in
    ${PROJECT_BINARY_DIR}/include/version.h)

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Express the build-tree RPATH relative to each binary ($ORIGIN) instead of
# as an absolute build path: bin/koala then finds ../lib/libkoala.so in the
# build tree, in the install prefix and in an unpacked release tarball alike.
set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)

set(CMAKE_INSTALL_PREFIX $ENV{HOME}/.local/lib)
set(CMAKE_INSTALL_MESSAGE LAZY)
# add_definitions(-DMAX_GC_MEM_SIZE=330)
add_definitions(-DMAX_GC_MEM_SIZE=1024*1024)
add_definitions(-DLOG_COLOR)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED true)
set(CMAKE_C_EXTENSIONS on)

set(CMAKE_EXPORT_COMPILE_COMMANDS on)

set(KOALA_LD_LIBRARY_PATH "${PROJECT_SOURCE_DIR}/test/test_pkg:$ENV{LD_LIBRARY_PATH}")
set(KOALA_PATH_FOR_LIT "${PROJECT_SOURCE_DIR}/libs/std/dist/:${PROJECT_SOURCE_DIR}/libs/koala/dist/:${PROJECT_SOURCE_DIR}/test/:${CMAKE_INSTALL_PREFIX}/koala-${KOALA_VERSION_MAIN}/lib/third-packages/:./")

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE debug)
endif()

execute_process(
    COMMAND git rev-list --count HEAD
    OUTPUT_VARIABLE KOALA_BUILD_NUMBER
    OUTPUT_STRIP_TRAILING_WHITESPACE
)

add_definitions(-DKOALA_BUILD_NUMBER=${KOALA_BUILD_NUMBER})

# -fvar-tracking is GCC-specific; only add it when using GCC
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    # set(GCC_VAR_TRACKING "-fvar-tracking")
    set(GCC_VAR_TRACKING "")
else()
    set(GCC_VAR_TRACKING "")
endif()

if(CMAKE_BUILD_TYPE STREQUAL debug)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O0 -g -std=gnu17 ${GCC_VAR_TRACKING}")
    add_definitions(-DDEBUG_TEST)
    add_definitions(-DNOLOG)
elseif(CMAKE_BUILD_TYPE STREQUAL debug_log)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O0 -g -std=gnu17 ${GCC_VAR_TRACKING}")
elseif(CMAKE_BUILD_TYPE STREQUAL DebugASAN)
    # same options as debug, plus ASan
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O0 -g -std=gnu17 ${GCC_VAR_TRACKING} -fsanitize=address -fno-omit-frame-pointer")
    add_definitions(-DDEBUG_TEST)
    add_definitions(-DNOLOG)
elseif(CMAKE_BUILD_TYPE STREQUAL Debug)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O0 -g -std=gnu17 ${GCC_VAR_TRACKING}")
elseif(CMAKE_BUILD_TYPE STREQUAL release)
    add_definitions(-DNOLOG)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu17 -O3 -DNDEBUG -march=native -falign-labels=64 -fno-crossjumping -fno-gcse -Wextra -Wno-unused-result -Wsign-compare -Wno-unused-result -Wno-unused-parameter -Wno-missing-field-initializers -Werror=implicit-function-declaration")
elseif(CMAKE_BUILD_TYPE STREQUAL pgo1)
    add_definitions(-DNOLOG)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu17 -fprofile-generate=./profile -flto -O3 -DNDEBUG -Wextra -Wno-unused-result -Wsign-compare -Wno-unused-result -Wno-unused-parameter -Wno-missing-field-initializers -Werror=implicit-function-declaration -fvisibility=hidden")
elseif(CMAKE_BUILD_TYPE STREQUAL pgo2)
    add_definitions(-DNOLOG)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu17 -fprofile-use=${CMAKE_BINARY_DIR}/test/profile -flto -O3 -DNDEBUG -Wextra -Wno-unused-result -Wsign-compare -Wno-unused-result -Wno-unused-parameter -Wno-missing-field-initializers -Werror=implicit-function-declaration -fvisibility=hidden")
elseif(CMAKE_BUILD_TYPE STREQUAL coverage)
    # lcov --rc branch_coverage.=1 -c -d ./ -o app.info
    # genhtml --rc branch_coverage.=1 app.info -o cc_result
    set(CMAKE_C_FLAGS "-g -O0 -std=gnu17 ${CMAKE_C_FLAGS} -fprofile-arcs -ftest-coverage")
else()
    message("please specify CMAKE_BUILD_TYPE")
endif()

include_directories(${PROJECT_SOURCE_DIR}/include)
include_directories(${PROJECT_BINARY_DIR}/include)
include_directories(${PROJECT_SOURCE_DIR}/include/common)
include_directories(${PROJECT_BINARY_DIR}/include/common)
include_directories(${PROJECT_SOURCE_DIR}/include/parser)
include_directories(${PROJECT_BINARY_DIR}/include/parser)
include_directories(${PROJECT_SOURCE_DIR}/include/klr)
include_directories(${PROJECT_SOURCE_DIR}/include/klr/opt)
include_directories(${PROJECT_SOURCE_DIR}/include/klr/ssa)
include_directories(${PROJECT_SOURCE_DIR}/include/runtime)
include_directories(${PROJECT_BINARY_DIR}/include/runtime)

add_subdirectory(src)
add_subdirectory(libs)

option(SKIP_TESTS "running test" OFF)

if(NOT SKIP_TESTS)
    enable_testing()
    add_subdirectory(test)
endif()
