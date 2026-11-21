cmake_minimum_required(VERSION 3.25)
# macOS: what players run (the runtime) is built for macOS 10.15, the oldest
# macOS a Vulkan 1.3 MoltenVK runs on; so runtime code avoids std::format,
# which Apple's libc++ only has from 13.3. The developer tools (qilin, the
# tests) need 13.3 and are built for it.
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 10.15 CACHE STRING "oldest macOS the runtime runs on")
endif()
# The single source of the version number (see CHANGELOG.md for the scheme).
project(WindWakerHDQilinRecomp VERSION 0.3.0 LANGUAGES C CXX)

# ---- Language: C++23 everywhere (recompiler, runtime, generated code) ----
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Minimum compilers for the C++23 language and library features we use:
# GCC 14, Clang 19, Xcode 16 (AppleClang 16), Visual Studio 2022 17.10
# (std::expected, std::print, std::ranges, std::string::contains).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
    message(FATAL_ERROR "GCC ${CMAKE_CXX_COMPILER_VERSION} is too old: C++23 <print> needs GCC 14 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
    # Clang 18 lacks the C++20 concepts level libstdc++ requires for std::expected.
    message(FATAL_ERROR "Clang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Clang 19 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "AppleClang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Xcode 16 or newer")
elseif(MSVC AND MSVC_VERSION LESS 1940)
    message(FATAL_ERROR "MSVC ${MSVC_VERSION} is too old: needs Visual Studio 2022 17.10 or newer")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "64-bit hosts only (see docs/roadmap-and-design-targets.md)")
endif()

option(QILIN_WERROR "Treat warnings in our own code as errors" OFF)

# Floating point is bit-exact with the guest: the host compiler must not fuse
# a multiply and an add on its own (Espresso's fmadd family is fused, and is
# written as std::fma; nothing else is).
if(NOT MSVC)
    add_compile_options(-ffp-contract=off)
endif()

# ---- Warnings for our own targets ----
add_library(qilin_warnings INTERFACE)
if(MSVC)
    target_compile_options(qilin_warnings INTERFACE /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor)
    # fopen/strerror etc. are standard C++; MSVC's "use the _s variants" advice is not.
    target_compile_definitions(qilin_warnings INTERFACE _CRT_SECURE_NO_WARNINGS)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(qilin_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE -Werror)
    endif()
endif()

# Developer tools on macOS: macOS 13.3 or later (std::format).
function(qilin_tool target)
    if(APPLE)
        target_compile_options(${target} PRIVATE -mmacosx-version-min=13.3)
        target_link_options(${target} PRIVATE -mmacosx-version-min=13.3)
    endif()
endfunction()

# ---- Zstandard (BSD), decompression only: a .wua's blocks ----
# Fetched at configure time and pinned, never committed, as the other Qilin
# recomps fetch what they depend on. Only the decoder's C files are built (no
# compressor, no assembly, no old formats), without zstd's own CMake project
# (SOURCE_SUBDIR points nowhere).
include(FetchContent)
set(FETCHCONTENT_QUIET ON)
FetchContent_Declare(zstd GIT_REPOSITORY https://github.com/facebook/zstd GIT_TAG v1.5.7 GIT_SHALLOW ON
                     SOURCE_SUBDIR no-cmake)
FetchContent_MakeAvailable(zstd)
file(GLOB qilin_zstd_sources ${zstd_SOURCE_DIR}/lib/common/*.c ${zstd_SOURCE_DIR}/lib/decompress/*.c)
if(NOT qilin_zstd_sources)
    message(FATAL_ERROR "zstd's sources were not fetched (${zstd_SOURCE_DIR})")
endif()
add_library(qilin_zstd STATIC ${qilin_zstd_sources})
target_include_directories(qilin_zstd SYSTEM PUBLIC ${zstd_SOURCE_DIR}/lib)
target_compile_definitions(qilin_zstd PRIVATE ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0)

# ---- The game's files: runtime code too (no std::format) ----
# The .wua reader, the RPX loader and what they stand on.
add_library(qilin_game STATIC
    recomp/src/inflate.cpp
    recomp/src/rpx.cpp
    recomp/src/sha256.cpp
    recomp/src/title.cpp
    recomp/src/wua.cpp
)
target_include_directories(qilin_game PUBLIC recomp/src)
target_link_libraries(qilin_game PRIVATE qilin_warnings qilin_zstd)

# ---- Recompiler core ----
add_library(qilin_core STATIC
    recomp/src/cfg.cpp
    recomp/src/decoder.cpp
    recomp/src/idle.cpp
    recomp/src/image.cpp
    recomp/src/lift.cpp
    recomp/src/rpx_json.cpp
)
target_include_directories(qilin_core PUBLIC recomp/src)
target_link_libraries(qilin_core PUBLIC qilin_game PRIVATE qilin_warnings)
qilin_tool(qilin_core)

add_executable(qilin recomp/src/main.cpp)
target_link_libraries(qilin PRIVATE qilin_core qilin_warnings)
qilin_tool(qilin)
target_compile_definitions(qilin PRIVATE QILIN_VERSION="${PROJECT_VERSION}")

# ---- Runtime (what players run: no std::format) ----
add_library(qilin_rt STATIC runtime/src/memory.cpp runtime/src/report.cpp runtime/src/system.cpp)
target_include_directories(qilin_rt PUBLIC runtime/include)
target_link_libraries(qilin_rt PRIVATE qilin_warnings)

enable_testing()
add_executable(qilin_tests recomp/tests/tests.cpp)
target_link_libraries(qilin_tests PRIVATE qilin_core qilin_rt qilin_warnings)
qilin_tool(qilin_tests)
add_test(NAME qilin_tests COMMAND qilin_tests)
# qilin's exit codes: a usage error is 2, a missing file 1, the version 0.
add_test(NAME qilin_version COMMAND qilin --version)
add_test(NAME qilin_missing_file COMMAND qilin info no-such-file.rpx)
set_tests_properties(qilin_missing_file PROPERTIES WILL_FAIL ON)

# The lifter's differential test: random encodings of every instruction in the
# slice, lifted at build time, run against an independent reference interpreter.
add_executable(qilin_difftest_gen recomp/tests/difftest/gen.cpp)
target_link_libraries(qilin_difftest_gen PRIVATE qilin_core qilin_warnings)
qilin_tool(qilin_difftest_gen)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp
    COMMAND qilin_difftest_gen ${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp
    DEPENDS qilin_difftest_gen
    COMMENT "Generating the lifter's differential test cases")
add_executable(qilin_difftest
    recomp/tests/difftest/run.cpp
    recomp/tests/difftest/ref.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp)
target_include_directories(qilin_difftest PRIVATE recomp/tests/difftest)
target_link_libraries(qilin_difftest PRIVATE qilin_core qilin_rt qilin_warnings)
qilin_tool(qilin_difftest)
# Generated code: the lifter's output isn't held to our warning set (unused labels, locals).
if(MSVC)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp PROPERTIES COMPILE_OPTIONS "/w")
else()
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp PROPERTIES COMPILE_OPTIONS "-w")
endif()
add_test(NAME qilin_difftest COMMAND qilin_difftest)

# The runtime's floating-point helpers against exact rational arithmetic
# (recomp/tests/fp/fp_check.py): rounding, the NI flush, round25, the single
# multiply-add's one rounding, conversions, quantisation, and fres/frsqrte
# (with hardware results for frsqrte). Built with this compiler and run on this
# CPU, so each CI platform checks its own FPU's part in the results.
add_executable(qilin_fp_eval recomp/tests/fp/fp_eval.cpp)
target_link_libraries(qilin_fp_eval PRIVATE qilin_rt qilin_warnings)
qilin_tool(qilin_fp_eval)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME qilin_fp_check COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/recomp/tests/fp/fp_check.py
             $<TARGET_FILE:qilin_fp_eval> --cases 40000)
endif()

# ---- The game's runtime: everything in windwakerhd but the code lifted from the RPX ----
set(windwaker_runtime_sources windwaker/src/main.cpp windwaker/src/boot.cpp windwaker/src/coreinit.cpp
    windwaker/src/guest_format.cpp windwaker/src/kernel.cpp windwaker/src/sync.cpp windwaker/src/alarm.cpp
    windwaker/src/memory.cpp)

# An executable from a Wii U program: `qilin lift` turns its RPX into C++ at
# build time (into the build tree, never the source tree), and the runtime is
# built around that. `game` is the .rpx, a dump's folder or a .wua; `files` is
# how many source files the lifted code is spread over.
function(qilin_add_program target game files)
    set(gen ${CMAKE_CURRENT_BINARY_DIR}/${target}-generated)
    set(gen_sources ${gen}/table.cpp)
    math(EXPR last "${files} - 1")
    foreach(i RANGE ${last})
        string(LENGTH "${i}" len)
        if(len EQUAL 1)
            set(i "00${i}")
        elseif(len EQUAL 2)
            set(i "0${i}")
        endif()
        list(APPEND gen_sources ${gen}/lifted_${i}.cpp)
    endforeach()
    add_custom_command(
        OUTPUT ${gen}/functions.hpp ${gen_sources}
        COMMAND qilin lift ${game} -o ${gen} --files ${files}
        DEPENDS qilin ${game} ${ARGN}
        COMMENT "Lifting ${target}'s executable to C++")
    add_executable(${target} ${windwaker_runtime_sources} ${gen_sources})
    target_include_directories(${target} PRIVATE windwaker/src ${gen})
    target_link_libraries(${target} PRIVATE qilin_rt qilin_game)
    target_compile_definitions(${target} PRIVATE QILIN_GAME_NAME="${target}")
    # Our own sources get the warning set; the lifter's output doesn't (unused labels and locals).
    set_source_files_properties(${windwaker_runtime_sources}
        PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4;/permissive-;/utf-8;$<$<BOOL:${QILIN_WERROR}>:/WX>,-Wall;-Wextra;-Wpedantic;-Wshadow;$<$<BOOL:${QILIN_WERROR}>:-Werror>>")
    if(WIN32)
        target_link_libraries(${target} PRIVATE winmm)
    endif()
    if(MSVC)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        set_source_files_properties(${gen_sources} PROPERTIES COMPILE_OPTIONS "/w;/bigobj")
        # Lifted code calls nest as deeply as the guest's: a large host stack.
        target_link_options(${target} PRIVATE /STACK:16777216)
    else()
        set_source_files_properties(${gen_sources} PROPERTIES COMPILE_OPTIONS "-w")
    endif()
endfunction()

# The runtime end to end, without the game: a small program written as an RPX
# by the tests, lifted, built and run exactly as the game is.
add_executable(qilin_make_test_rpx windwaker/tests/make_test_rpx.cpp)
target_include_directories(qilin_make_test_rpx PRIVATE recomp/tests)
target_link_libraries(qilin_make_test_rpx PRIVATE qilin_game qilin_warnings)
foreach(kind hello missing)
    set(rpx ${CMAKE_CURRENT_BINARY_DIR}/test_${kind}.rpx)
    add_custom_command(OUTPUT ${rpx}
        COMMAND qilin_make_test_rpx ${rpx} ${kind}
        DEPENDS qilin_make_test_rpx
        COMMENT "Writing the test program (${kind})")
    qilin_add_program(qilin_program_${kind} ${rpx} 1)
    add_test(NAME qilin_program_${kind} COMMAND qilin_program_${kind} ${rpx})
endforeach()
set_tests_properties(qilin_program_hello PROPERTIES TIMEOUT 30
    PASS_REGULAR_EXPRESSION "answer 42, hello, 2\\.50(.|\n)*sum 55(.|\n)*the program returned 7")
set_tests_properties(qilin_program_missing PROPERTIES TIMEOUT 30
    PASS_REGULAR_EXPRESSION "no native code yet for OSNotThereYet \\(coreinit\\), called from 02000030")

# C programs compiled for the Wii U's CPU (tools/testprog: sources, and how
# the RPX files were made), each checking a part of Cafe OS as the runtime
# provides it. Each prints "<name>: all passed", or a FAIL line per check.
foreach(name threads heaps preinit)
    qilin_add_program(qilin_cprog_${name} ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/${name}.rpx 1)
    add_test(NAME qilin_cprog_${name} COMMAND qilin_cprog_${name} ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/${name}.rpx)
    set_tests_properties(qilin_cprog_${name} PROPERTIES TIMEOUT 60
        PASS_REGULAR_EXPRESSION "${name}: all passed" FAIL_REGULAR_EXPRESSION "FAIL|crashed|internal error")
endforeach()
# A program that would hang on the console must be stopped, naming the waits.
qilin_add_program(qilin_cprog_hang ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/hang.rpx 1)
add_test(NAME qilin_cprog_hang COMMAND qilin_cprog_hang ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/hang.rpx)
set_tests_properties(qilin_cprog_hang PROPERTIES TIMEOUT 30
    PASS_REGULAR_EXPRESSION "every guest thread is waiting(.|\n)*for OSLockMutex(.|\n)*for OSWaitEvent")

# The guest printf formatter.
add_executable(windwaker_format_test windwaker/tests/format_test.cpp windwaker/src/guest_format.cpp)
target_include_directories(windwaker_format_test PRIVATE windwaker/src)
target_link_libraries(windwaker_format_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME windwaker_format_test COMMAND windwaker_format_test)

# The game: built only from the player's own copy.
# cmake -DQILIN_GAME=<the .wua, a dump's folder, or the .rpx>
set(QILIN_GAME "" CACHE PATH "Your copy of The Wind Waker HD (Europe/Australia): builds the windwakerhd executable")
set(QILIN_LIFT_FILES 64 CACHE STRING "How many source files the game's lifted code is spread over")
if(QILIN_GAME)
    qilin_add_program(windwakerhd "${QILIN_GAME}" ${QILIN_LIFT_FILES})
endif()
