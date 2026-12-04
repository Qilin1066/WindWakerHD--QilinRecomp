cmake_minimum_required(VERSION 3.25)
# macOS: what players run (the runtime) is built for macOS 10.15, the oldest
# macOS a Vulkan 1.3 MoltenVK runs on; so runtime code avoids std::format,
# which Apple's libc++ only has from 13.3. The developer tools (qilin, the
# tests) need 13.3 and are built for it.
# iPadOS and iOS (-DCMAKE_SYSTEM_NAME=iOS, tools/player-kit/ios.cmake): iOS
# 16, the oldest the iOS kit is built for (docs/platforms.md).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 16.0 CACHE STRING "oldest iOS the runtime runs on")
endif()
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 10.15 CACHE STRING "oldest macOS the runtime runs on")
endif()
# The single source of the version number (see CHANGELOG.md for the scheme).
project(WindWakerHDQilinRecomp VERSION 0.18.0 LANGUAGES C CXX)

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
# iPadOS and iOS: the game's runtime only (the iOS kit, target
# windwakerhd_ios_kit), for a device or the Simulator, as the other Qilin
# recomps'. QILIN_IOS is defined for every compile: the host layer's iOS side
# (host/src/ios.cpp), the game from the app's Documents (windwaker/src/main.cpp).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(QILIN_IOS ON)
    add_compile_definitions(QILIN_IOS=1)
else()
    set(QILIN_IOS OFF)
endif()
option(QILIN_EXACT_FP "The game's lifted code with Broadway's exact floating point (slower) instead of the host's" OFF)
option(QILIN_FP_NAN_TRAP "Call qilin::rt::fp::new_nan() wherever lifted code makes a NaN from operands that aren't (for a debugger)" OFF)
if(QILIN_FP_NAN_TRAP)
    add_compile_definitions(QILIN_FP_NAN_TRAP)
endif()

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
    if(APPLE AND NOT QILIN_IOS)  # (an iOS build makes the iOS kit only: no tools)
        target_compile_options(${target} PRIVATE -mmacosx-version-min=13.3)
        target_link_options(${target} PRIVATE -mmacosx-version-min=13.3)
    endif()
endfunction()

# ---- Zstandard (BSD): a .wua's blocks, and the shaders' blob ----
# Fetched at configure time and pinned, never committed, as the other Qilin
# recomps fetch what they depend on. The game gets only the decoder's C files
# (no assembly, no old formats), built without zstd's own CMake project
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
# The compressor too, for the tools only: the build compresses the translated
# shaders (qilin shaders); the game itself only decompresses.
file(GLOB qilin_zstd_compress_sources ${zstd_SOURCE_DIR}/lib/compress/*.c)
add_library(qilin_zstd_compress STATIC ${qilin_zstd_compress_sources})
target_link_libraries(qilin_zstd_compress PUBLIC qilin_zstd)
target_compile_definitions(qilin_zstd_compress PRIVATE ZSTD_DISABLE_ASM ZSTD_MULTITHREAD=0)

# ---- The host platform: window, input and audio (SDL3), Vulkan ----
# Fetched at configure time, pinned, built statically: SDL3, the Vulkan headers
# and volk (which loads Vulkan at run time, so no SDK is needed to build or run).
option(QILIN_HOST "Build the host platform layer (window, Vulkan, input, audio)" ON)
if(QILIN_HOST)
    include(FetchContent)
    set(FETCHCONTENT_QUIET ON)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)  # synthetic input: not needed
    if(QILIN_IOS)
        # Not used on iPadOS: OpenGL ES (no OpenGL anywhere), the camera, and
        # HIDAPI, whose Bluetooth controllers would need a Bluetooth
        # permission; controllers come through Apple's GameController.
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
        set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
        set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
    endif()
    FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL GIT_TAG release-3.4.20 GIT_SHALLOW ON)
    FetchContent_Declare(VulkanHeaders GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers
                         GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON)
    # volk is one C file: fetched without its own CMake project (SOURCE_SUBDIR points nowhere).
    FetchContent_Declare(volk GIT_REPOSITORY https://github.com/zeux/volk GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON
                         SOURCE_SUBDIR no-cmake)
    FetchContent_MakeAvailable(SDL3 VulkanHeaders volk)
    add_library(qilin_volk STATIC ${volk_SOURCE_DIR}/volk.c)
    target_include_directories(qilin_volk PUBLIC ${volk_SOURCE_DIR})
    target_link_libraries(qilin_volk PUBLIC Vulkan::Headers ${CMAKE_DL_LIBS})
    target_compile_definitions(qilin_volk PUBLIC VK_NO_PROTOTYPES)
    if(QILIN_IOS)
        # MoltenVK is linked in statically (iOS has no dlopen for it), and
        # its library defines every Vulkan function under its own name: volk's
        # pointers of the same names go into namespace volk (VOLK_NAMESPACE,
        # which compiles volk.c as C++), and volk is given MoltenVK's
        # vkGetInstanceProcAddr (host/src/moltenvk.cpp). The window's
        # surface is a Metal layer's (VK_EXT_metal_surface).
        set_source_files_properties(${volk_SOURCE_DIR}/volk.c PROPERTIES LANGUAGE CXX)
        target_compile_definitions(qilin_volk PUBLIC VOLK_NAMESPACE VK_USE_PLATFORM_METAL_EXT)
    endif()

    # Dear ImGui (MIT) for the settings menu, as the other Qilin recomps draw
    # theirs: the same commit (v1.93.0), its core and its SDL3 and Vulkan
    # backends, fetched and pinned. Its Vulkan backend loads its functions
    # through volk (no prototypes).
    FetchContent_Declare(imgui
        URL https://github.com/ocornut/imgui/archive/c1aaac65e896a45f81f47a4d68f9959e0f86c859.tar.gz
        URL_HASH SHA256=b3d8f99838bb3ff05e14185562345f85e00c032da4d8fc277608d7898d847114)
    FetchContent_MakeAvailable(imgui)
    add_library(qilin_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
    target_include_directories(qilin_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
    target_compile_definitions(qilin_imgui PUBLIC IMGUI_IMPL_VULKAN_NO_PROTOTYPES VK_NO_PROTOTYPES IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
    target_link_libraries(qilin_imgui PUBLIC SDL3::SDL3-static Vulkan::Headers)
    if(MSVC)
        target_compile_options(qilin_imgui PRIVATE /W0)  # third-party code: its warnings aren't ours
    else()
        target_compile_options(qilin_imgui PRIVATE -w)
    endif()

    add_library(qilin_host STATIC host/src/vulkan.cpp host/src/display.cpp host/src/audio.cpp host/src/paths.cpp host/src/capture.cpp)
    target_include_directories(qilin_host PUBLIC host/include PRIVATE runtime/include)  # (qilin/path.hpp)
    target_link_libraries(qilin_host PUBLIC qilin_volk PRIVATE SDL3::SDL3-static qilin_warnings)
    if(QILIN_IOS)  # iPadOS and iOS: start-up, messages, the big stack, MoltenVK linked in (ios.hpp)
        target_sources(qilin_host PRIVATE host/src/ios.cpp host/src/moltenvk.cpp)
    endif()
    # Vulkan structures are written {sType} with the rest zeroed: that's the idiom, not a mistake.
    # (On the sources, so it comes after -Wextra on the command line.)
    if(NOT MSVC)
        set_source_files_properties(host/src/vulkan.cpp host/src/display.cpp host/src/audio.cpp host/src/paths.cpp host/src/ios.cpp
                                    host/tests/vktest.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()

    # The Vulkan layer's own test: a device, an offscreen frame, read back. Skips
    # (exit 77) where there's no Vulkan 1.3 device; CI's Linux jobs have Mesa's and
    # set QILIN_REQUIRE_GRAPHICS, which makes a skip a failure.
    add_executable(qilin_vktest host/tests/vktest.cpp)
    target_link_libraries(qilin_vktest PRIVATE qilin_host qilin_warnings)
    add_test(NAME qilin_vktest COMMAND qilin_vktest)
    set_tests_properties(qilin_vktest PROPERTIES SKIP_RETURN_CODE 77)

    # A controller reaches the game (SDL's virtual gamepad). Needs a window:
    # skips where there's no display (CI's Linux jobs run it under Xvfb, required).
    add_executable(qilin_padtest host/tests/padtest.cpp)
    target_link_libraries(qilin_padtest PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_padtest COMMAND qilin_padtest)
    set_tests_properties(qilin_padtest PROPERTIES SKIP_RETURN_CODE 77)

    # The sound output with no sound system, then one: none of it stops the
    # program. SDL's "dummy" driver stands for the card: no sound card
    # needed, nothing heard.
    add_executable(qilin_audio_out_test host/tests/audio_out_test.cpp)
    target_link_libraries(qilin_audio_out_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_audio_out_test COMMAND qilin_audio_out_test)
    set_tests_properties(qilin_audio_out_test PROPERTIES TIMEOUT 60)

    # The data folder from WINDWAKERHD_SAVE_DIR named in Japanese and with accents: created where it says, a file
    # written and read back there (Mario Kart Double Dash's test).
    add_executable(qilin_paths_test host/tests/paths_test.cpp)
    target_include_directories(qilin_paths_test PRIVATE runtime/include)  # (qilin/path.hpp)
    target_link_libraries(qilin_paths_test PRIVATE qilin_host qilin_warnings)
    add_test(NAME qilin_paths_test COMMAND qilin_paths_test)
endif()

# ---- The game's files: runtime code too (no std::format) ----
# The .wua reader, the RPX loader and what they stand on.
add_library(qilin_game STATIC
    recomp/src/inflate.cpp
    recomp/src/rpx.cpp
    recomp/src/sha256.cpp
    recomp/src/title.cpp
    recomp/src/wua.cpp
    recomp/src/shader_blob.cpp
)
target_include_directories(qilin_game PUBLIC recomp/src)
target_link_libraries(qilin_game PRIVATE qilin_warnings qilin_zstd)

# ---- Recompiler core ----
add_library(qilin_core STATIC
    recomp/src/assets.cpp
    recomp/src/cfg.cpp
    recomp/src/decoder.cpp
    recomp/src/idle.cpp
    recomp/src/image.cpp
    recomp/src/patches.cpp
    recomp/src/latte.cpp
    recomp/src/latte_spirv.cpp
    recomp/src/lift.cpp
    recomp/src/rpx_json.cpp
    recomp/src/spirv.cpp
)
target_include_directories(qilin_core PUBLIC recomp/src)
target_link_libraries(qilin_core PUBLIC qilin_game PRIVATE qilin_warnings)
qilin_tool(qilin_core)

add_executable(qilin recomp/src/main.cpp)
target_link_libraries(qilin PRIVATE qilin_core qilin_zstd_compress qilin_warnings)
if(WIN32)
    target_link_libraries(qilin PRIVATE shell32)
endif()
qilin_tool(qilin)
target_compile_definitions(qilin PRIVATE QILIN_VERSION="${PROJECT_VERSION}")

# ---- Runtime (what players run: no std::format) ----
add_library(qilin_rt STATIC runtime/src/memory.cpp runtime/src/report.cpp runtime/src/system.cpp)
target_include_directories(qilin_rt PUBLIC runtime/include)
target_link_libraries(qilin_rt PRIVATE qilin_warnings)

enable_testing()
if(WIN32 AND QILIN_HOST)
    # The same launcher UI as the other projects, using this checkout's
    # source build and fast-forward update because there is no player kit.
    # The Zig source build does not supply a Windows resource compiler.
    if(CMAKE_CXX_COMPILER_ARG1 STREQUAL "c++")
        set(QILIN_WINDOWS_RESOURCES OFF)
    endif()
    include(tools/player-kit/launcher/launcher.cmake)
    qilin_launcher_program(IMGUI_DIR ${imgui_SOURCE_DIR}
        LIBRARIES qilin_imgui qilin_volk SDL3::SDL3-static)
    target_sources(qilin_launcher PRIVATE tools/player-kit/source-launcher.cpp)
    target_compile_definitions(qilin_launcher PRIVATE
        WINDWAKER_LAUNCHER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        WINDWAKER_LAUNCHER_QILIN="$<TARGET_FILE:qilin>")
    add_dependencies(qilin_launcher qilin)
    set_target_properties(qilin_launcher PROPERTIES
        OUTPUT_NAME "Play The Wind Waker HD"
        RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_CURRENT_BINARY_DIR}/launcher>")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/launcher/kit")
    configure_file(tools/player-kit/game.txt "${CMAKE_CURRENT_BINARY_DIR}/launcher/kit/game.txt" COPYONLY)
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/launcher/kit/VERSION" CONTENT "${PROJECT_VERSION}\n")
endif()
add_executable(qilin_tests recomp/tests/tests.cpp)
target_link_libraries(qilin_tests PRIVATE qilin_core qilin_rt qilin_warnings)
qilin_tool(qilin_tests)
add_test(NAME qilin_tests COMMAND qilin_tests)
# The macOS download's launcher (tools/player-kit/launcher, the same files in
# every Qilin recomp), built with the player kit (package-macos.sh): "Play
# The Wind Waker HD" builds the game from the player's copy with the kit, and
# "Play on iPad" builds it for an iPad with the iOS kit the app carries.
if(APPLE AND NOT QILIN_IOS AND QILIN_PLAYER_KIT AND QILIN_HOST)
    include(tools/player-kit/launcher/launcher.cmake)
    qilin_launcher_program(IMGUI_DIR ${imgui_SOURCE_DIR}
        LIBRARIES qilin_imgui qilin_volk SDL3::SDL3-static)
endif()
# With spirv-val about, the module the unit test translates is validated too.
find_program(QILIN_SPIRV_VAL spirv-val)
if(QILIN_SPIRV_VAL)
    add_test(NAME qilin_spirv_module COMMAND ${CMAKE_COMMAND} -E env QILIN_SPIRV_TEST_OUT=${CMAKE_CURRENT_BINARY_DIR}/test.spv
             $<TARGET_FILE:qilin_tests>)
    add_test(NAME qilin_spirv_valid COMMAND ${QILIN_SPIRV_VAL} --target-env vulkan1.3 ${CMAKE_CURRENT_BINARY_DIR}/test.spv)
    set_tests_properties(qilin_spirv_valid PROPERTIES DEPENDS qilin_spirv_module)
endif()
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
# Built once, as libraries, and linked into every program (the game and the
# test programs): only main.cpp and the lifted code are built per program.
set(windwaker_warnings "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4;/permissive-;/utf-8;$<$<BOOL:${QILIN_WERROR}>:/WX>,-Wall;-Wextra;-Wpedantic;-Wshadow;$<$<BOOL:${QILIN_WERROR}>:-Werror>>")
# The console's standard system font (OSGetSharedData) is Nintendo's, in the
# console's own files: the game asks for it at start and decodes it as
# TrueType. Noto Sans (SIL Open Font Licence 1.1) stands in for it, fetched
# here, pinned, and embedded in the runtime. QILIN_SYSTEM_FONT=<file.ttf>
# uses another (or a copy, building offline).
set(QILIN_SYSTEM_FONT "" CACHE FILEPATH "The TrueType font given as the console's standard system font (default: Noto Sans, fetched)")
if(QILIN_SYSTEM_FONT)
    set(qilin_font ${QILIN_SYSTEM_FONT})
else()
    set(qilin_font ${CMAKE_CURRENT_BINARY_DIR}/_deps/NotoSans-Regular.ttf)
    if(NOT EXISTS ${qilin_font})
        file(DOWNLOAD
            https://raw.githubusercontent.com/notofonts/notofonts.github.io/ab2c1e2157930e8c211d6e26f52f68e6d52f02ad/fonts/NotoSans/hinted/ttf/NotoSans-Regular.ttf
            ${qilin_font}
            EXPECTED_HASH SHA256=478c558ea716033cd60c03438f628dfa75694dcf6b5f6d505a2f05fd2b4f3823
            STATUS qilin_font_status)
        list(GET qilin_font_status 0 qilin_font_code)
        if(NOT qilin_font_code EQUAL 0)
            file(REMOVE ${qilin_font})
            message(FATAL_ERROR "Couldn't download Noto Sans (${qilin_font_status}); set QILIN_SYSTEM_FONT to a TrueType font")
        endif()
    endif()
endif()
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/system_font.cpp
    COMMAND ${CMAKE_COMMAND} -DINPUT=${qilin_font} -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/system_font.cpp -DNAME=kSystemFont
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
    DEPENDS ${qilin_font} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
    COMMENT "Embedding the system font")

add_library(windwaker_cafe STATIC ${CMAKE_CURRENT_BINARY_DIR}/system_font.cpp windwaker/src/boot.cpp windwaker/src/coreinit.cpp
    windwaker/src/guest_format.cpp windwaker/src/kernel.cpp windwaker/src/keyboard.cpp windwaker/src/sync.cpp windwaker/src/alarm.cpp
    windwaker/src/memory.cpp windwaker/src/input.cpp windwaker/src/vpad.cpp windwaker/src/fs.cpp windwaker/src/dynload.cpp windwaker/src/procui.cpp
    windwaker/src/crt.cpp windwaker/src/offline.cpp windwaker/src/gx2.cpp windwaker/src/ax.cpp
    windwaker/src/vecmath.cpp windwaker/src/widescreen.cpp windwaker/src/yaz0.cpp)
target_include_directories(windwaker_cafe PUBLIC windwaker/src host/include)
target_link_libraries(windwaker_cafe PUBLIC qilin_rt qilin_game)
target_compile_options(windwaker_cafe PRIVATE ${windwaker_warnings})
if(WIN32)
    target_link_libraries(windwaker_cafe PUBLIC winmm)
endif()
if(MSVC)
    target_compile_definitions(windwaker_cafe PUBLIC _CRT_SECURE_NO_WARNINGS)
endif()

# An executable from a Wii U program: `qilin lift` turns its RPX into C++ at
# build time (into the build tree, never the source tree), and the runtime is
# built around that. `game` is the .rpx, a dump's folder or a .wua; `files` is
# how many source files the lifted code is spread over. WINDOW: with the
# window and the settings menu (windwaker_window, made below when the host
# layer is built).
function(qilin_add_program target game files)
    cmake_parse_arguments(PARSE_ARGV 3 arg "WINDOW" "" "")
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
        DEPENDS qilin ${game} ${arg_UNPARSED_ARGUMENTS}
        COMMENT "Lifting ${target}'s executable to C++")
    add_executable(${target} windwaker/src/main.cpp ${gen_sources})
    target_include_directories(${target} PRIVATE ${gen})
    target_link_libraries(${target} PRIVATE windwaker_cafe)
    target_compile_definitions(${target} PRIVATE QILIN_GAME_NAME="${target}" WINDWAKERHD_VERSION="${PROJECT_VERSION}")
    if(arg_WINDOW)
        target_link_libraries(${target} PRIVATE windwaker_window)
        target_compile_definitions(${target} PRIVATE QILIN_WINDOW=1)
    endif()
    # main.cpp gets the warning set; the lifter's output doesn't (unused labels and locals).
    set_source_files_properties(windwaker/src/main.cpp TARGET_DIRECTORY ${target} PROPERTIES COMPILE_OPTIONS "${windwaker_warnings}")
    if(MSVC)
        set_source_files_properties(${gen_sources} PROPERTIES COMPILE_OPTIONS "/w;/bigobj")
        # Visual Studio compiles a project's files one at a time unless told
        # otherwise: /MP compiles the lifted files side by side, as many at
        # once as QILIN_MSVC_JOBS (the build script sets it from the cores and
        # the memory: each file takes a gigabyte or more), else every core.
        # The build script leaves this 0 and gives MSBuild the count
        # (/p:CL_MPCount), which doesn't change the compiler's options.
        if(QILIN_MSVC_JOBS GREATER 0)
            target_compile_options(${target} PRIVATE /MP${QILIN_MSVC_JOBS})
        else()
            target_compile_options(${target} PRIVATE /MP)
        endif()
        # Lifted code calls nest as deeply as the guest's: a large host stack.
        target_link_options(${target} PRIVATE /STACK:16777216)
        # A map of the executable (where each function's code is), for
        # QILIN_PROFILE's host addresses: the test script keeps it with the logs.
        target_link_options(${target} PRIVATE /MAP)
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
foreach(name threads heaps preinit vpad dynload procui ax)
    qilin_add_program(qilin_cprog_${name} ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/${name}.rpx 1)
    add_test(NAME qilin_cprog_${name} COMMAND qilin_cprog_${name} ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/${name}.rpx)
    set_tests_properties(qilin_cprog_${name} PROPERTIES TIMEOUT 60
        PASS_REGULAR_EXPRESSION "${name}: all passed" FAIL_REGULAR_EXPRESSION "FAIL|crashed|internal error")
endforeach()
set_tests_properties(qilin_cprog_procui PROPERTIES ENVIRONMENT "QILIN_EXIT_AFTER_MS=200")
# GX2: the swaps' pictures as the log has them (red and blue, then grey and blue).
qilin_add_program(qilin_cprog_gx2 ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/gx2.rpx 1)
add_test(NAME qilin_cprog_gx2 COMMAND qilin_cprog_gx2 ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/gx2.rpx)
set_tests_properties(qilin_cprog_gx2 PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "swap 1: television FF0000FF, GamePad 0000FFFF(.|\n)*swap 2: television 808080FF, GamePad 0000FFFF(.|\n)*gx2: all passed"
    FAIL_REGULAR_EXPRESSION "FAIL|crashed|internal error")
# The file system, over a test title's files as a dump's folder and as a .wua
# (packed here, from windwaker/tests/fs-title and the program).
add_executable(pack_wua windwaker/tests/pack_wua.cpp)
target_link_libraries(pack_wua PRIVATE qilin_warnings)
set(fs_title ${CMAKE_CURRENT_BINARY_DIR}/fs-title)
set(fs_title_name 0005000010FFFF00_v0)
file(GLOB_RECURSE fs_title_files CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/fs-title/*)
add_custom_command(OUTPUT ${fs_title}/code/fs.rpx ${CMAKE_CURRENT_BINARY_DIR}/fs-title.wua
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${fs_title}
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/fs-title ${fs_title}
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/fs.rpx ${fs_title}/code/fs.rpx
    COMMAND pack_wua ${fs_title} ${fs_title_name} ${CMAKE_CURRENT_BINARY_DIR}/fs-title.wua
    DEPENDS pack_wua ${fs_title_files} ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/fs.rpx
    COMMENT "the file system test's title")
add_custom_target(fs_title ALL DEPENDS ${fs_title}/code/fs.rpx ${CMAKE_CURRENT_BINARY_DIR}/fs-title.wua)
qilin_add_program(qilin_cprog_fs ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/fs.rpx 1)
foreach(form folder wua)
    if(form STREQUAL folder)
        set(game ${fs_title})
    else()
        set(game ${CMAKE_CURRENT_BINARY_DIR}/fs-title.wua)
    endif()
    add_test(NAME qilin_cprog_fs_${form} COMMAND qilin_cprog_fs ${game})
    set_tests_properties(qilin_cprog_fs_${form} PROPERTIES TIMEOUT 60
        ENVIRONMENT "WINDWAKERHD_SAVE_DIR=${CMAKE_CURRENT_BINARY_DIR}/fs-saves-${form}"
        PASS_REGULAR_EXPRESSION "fs: all passed" FAIL_REGULAR_EXPRESSION "FAIL|crashed|internal error")
endforeach()
# A function found by name that the runtime has no code for stops the program when called.
qilin_add_program(qilin_cprog_dynmissing ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/dynmissing.rpx 1)
add_test(NAME qilin_cprog_dynmissing COMMAND qilin_cprog_dynmissing ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/dynmissing.rpx)
set_tests_properties(qilin_cprog_dynmissing PROPERTIES TIMEOUT 30
    PASS_REGULAR_EXPRESSION "no native code yet for AXNotARealFunction \\(sndcore2\\), found with OSDynLoad_FindExport, called from"
    FAIL_REGULAR_EXPRESSION "FAIL")
# A program that would hang on the console must be stopped, naming the waits.
qilin_add_program(qilin_cprog_hang ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/hang.rpx 1)
add_test(NAME qilin_cprog_hang COMMAND qilin_cprog_hang ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/hang.rpx)
set_tests_properties(qilin_cprog_hang PROPERTIES TIMEOUT 30
    PASS_REGULAR_EXPRESSION "every guest thread is waiting(.|\n)*for OSLockMutex(.|\n)*for OSWaitEvent")

# Frame interpolation's matching and blending (no GPU: the values alone).
add_executable(windwaker_interpolate_test windwaker/tests/interpolate_test.cpp windwaker/src/interpolate.cpp)
target_include_directories(windwaker_interpolate_test PRIVATE windwaker/src)
target_link_libraries(windwaker_interpolate_test PRIVATE qilin_warnings)
add_test(NAME windwaker_interpolate_test COMMAND windwaker_interpolate_test)

# The settings file: the defaults written, read back the same, and bad lines refused by number.
add_executable(windwaker_settings_test windwaker/tests/settings_test.cpp windwaker/src/settings.cpp windwaker/src/input.cpp)
target_include_directories(windwaker_settings_test PRIVATE windwaker/src host/include)
target_link_libraries(windwaker_settings_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME windwaker_settings_test COMMAND windwaker_settings_test)

# The game's runtime with its window, from the hand-assembled test program:
# built (not run: CI has no display), so the window's code is compiled on
# every platform.
if(QILIN_HOST)
    # The window's part of the runtime: the settings file and menu (with the
    # host layer, SDL3, Dear ImGui).
    add_library(windwaker_window STATIC windwaker/src/settings.cpp windwaker/src/menu.cpp windwaker/src/renderer.cpp windwaker/src/texture.cpp
        windwaker/src/interpolate.cpp windwaker/src/pipelines.cpp)
    target_link_libraries(windwaker_window PUBLIC windwaker_cafe qilin_host qilin_imgui SDL3::SDL3-static)
    target_compile_options(windwaker_window PRIVATE ${windwaker_warnings})
    # The menu's About line and F9's info.txt say the version (it was "?": the define was only the program's).
    target_compile_definitions(windwaker_window PRIVATE WINDWAKERHD_VERSION="${PROJECT_VERSION}")
    # Vulkan structures written {sType} with the rest zeroed, as in the host layer.
    if(NOT MSVC)
        target_compile_options(windwaker_window PRIVATE -Wno-missing-field-initializers)
    endif()
    qilin_add_program(qilin_program_windowed ${CMAKE_CURRENT_BINARY_DIR}/test_hello.rpx 1 WINDOW)
    # A program that runs until it's closed, for trying the window and the menu by hand:
    # qilin_program_idle windwaker/tests/programs/idle.rpx
    qilin_add_program(qilin_program_idle ${CMAKE_CURRENT_SOURCE_DIR}/windwaker/tests/programs/idle.rpx 1 WINDOW)
endif()

# The PowerShell scripts parse (no game files): on every machine that has PowerShell.
find_program(QILIN_POWERSHELL NAMES pwsh powershell)
if(QILIN_POWERSHELL)
    add_test(NAME windwaker_powershell_syntax_test COMMAND ${QILIN_POWERSHELL} -NoProfile -ExecutionPolicy Bypass
             -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/powershell_syntax_test.ps1)
endif()

# The guest printf formatter.
add_executable(windwaker_format_test windwaker/tests/format_test.cpp windwaker/src/guest_format.cpp)
target_include_directories(windwaker_format_test PRIVATE windwaker/src)
target_link_libraries(windwaker_format_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME windwaker_format_test COMMAND windwaker_format_test)
add_executable(windwaker_ax_dsp_test windwaker/tests/ax_dsp_test.cpp)
target_include_directories(windwaker_ax_dsp_test PRIVATE windwaker/src)
target_link_libraries(windwaker_ax_dsp_test PRIVATE qilin_warnings)
add_test(NAME windwaker_ax_dsp_test COMMAND windwaker_ax_dsp_test)
if(TARGET qilin_volk)
    add_executable(windwaker_texture_test windwaker/tests/texture_test.cpp windwaker/src/texture.cpp)
    target_include_directories(windwaker_texture_test PRIVATE windwaker/src)
    target_link_libraries(windwaker_texture_test PRIVATE qilin_volk qilin_warnings)
    add_test(NAME windwaker_texture_test COMMAND windwaker_texture_test)
    # The renderer's pipelines kept between runs (pipelines.hpp): what one run
    # made, the next makes ahead, from its files checked against the device
    # (no GPU: pipelines stood in for by numbers).
    add_executable(windwaker_pipelines_test windwaker/tests/pipelines_test.cpp windwaker/src/pipelines.cpp)
    target_include_directories(windwaker_pipelines_test PRIVATE windwaker/src)
    target_link_libraries(windwaker_pipelines_test PRIVATE qilin_rt qilin_volk qilin_warnings)
    add_test(NAME windwaker_pipelines_test COMMAND windwaker_pipelines_test ${CMAKE_CURRENT_BINARY_DIR}/pipelines-test)
    set_tests_properties(windwaker_pipelines_test PROPERTIES TIMEOUT 60)
endif()

# The game: built only from the player's own copy.
# cmake -DQILIN_GAME=<the .wua or a dump's folder> (an .rpx alone lifts, but the
# shaders are in the content, so the build stops there without it)
set(QILIN_GAME "" CACHE PATH "Your copy of The Wind Waker HD (Europe/Australia): builds the windwakerhd executable")
set(QILIN_LIFT_FILES 64 CACHE STRING "How many source files the game's lifted code is spread over")
set(QILIN_MSVC_JOBS 0 CACHE STRING "Visual Studio: how many of the game's files to compile at once (0: one per core)")
if(QILIN_GAME)
    if(NOT QILIN_HOST)
        message(FATAL_ERROR "the game needs the host platform layer: configure with QILIN_HOST=ON")
    endif()
    if(QILIN_IOS)
        message(FATAL_ERROR "iOS builds make the iOS kit only: the game is linked by its Xcode project (tools/player-kit/ios)")
    endif()
    qilin_add_program(windwakerhd "${QILIN_GAME}" ${QILIN_LIFT_FILES} WINDOW)
    # The host's own floating point in the game's code (QILIN_FAST_FP: the
    # efficiency first); the tests and the test programs keep Broadway's exact.
    if(NOT QILIN_EXACT_FP)
        target_compile_definitions(windwakerhd PRIVATE QILIN_FAST_FP=1)
    endif()
    # The game's shaders, translated from its content (docs/graphics.md) and
    # put beside the executable, where the renderer reads them.
    set(qilin_shaders ${CMAKE_CURRENT_BINARY_DIR}/windwakerhd.shaders)
    add_custom_command(OUTPUT ${qilin_shaders}
        COMMAND qilin shaders ${QILIN_GAME} -o ${qilin_shaders}
        DEPENDS qilin ${QILIN_GAME}
        COMMENT "Translating the game's shaders to SPIR-V")
    add_custom_target(windwakerhd_shaders DEPENDS ${qilin_shaders})
    add_dependencies(windwakerhd windwakerhd_shaders)
    add_custom_command(TARGET windwakerhd POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${qilin_shaders} $<TARGET_FILE_DIR:windwakerhd>)
endif()

# ---- The player kit: everything the game needs but the code lifted and translated from the player's copy ----
# For the macOS download (tools/player-kit), as the other Qilin recomps' (Ridge Racer 7's, Toy Commander's):
#   kit/lib/libwindwakerhd_kit.a   the game's program (windwaker_kit_main: main.cpp), linked whole
#   kit/lib/libwindwakerhd_libs.a  what it links: the Cafe OS runtime, the renderer and the settings menu, the host
#                                  layer, the guest machine, the game's files' readers, Zstandard's decoder, volk,
#                                  Dear ImGui and SDL3
#   kit/include/                   the runtime's headers, which the lifted code includes
#   kit/qilin                      the recompiler (identify, lift, shaders)
#   kit/build-flags.txt            how the launcher (tools/player-kit/launcher, build.cpp) compiles and links the code
#                                  `qilin lift` and `qilin shaders --cpp` make from the player's own copy
# macOS: universal, with Apple's clang (package-macos.sh, tools/player-kit/macos.cmake). The iOS kit (iPadOS and iOS,
# a device or the Simulator), which the macOS download's app carries for "Play on iPad", is built the same way for iOS
# (package-ios-kit.sh, tools/player-kit/ios.cmake). The game's program there takes the translated shaders built into
# it (QILIN_BUILT_IN_SHADERS: an iPad app is sealed as it is built, and the player's Mac builds both from the same
# work folder), not from a file beside it.
option(QILIN_PLAYER_KIT "Build the player kit (tools/player-kit): the game's runtime as archives, for the macOS download" OFF)
if(QILIN_IOS)
    include(tools/player-kit/ios.cmake)
elseif(APPLE)
    include(tools/player-kit/macos.cmake)
endif()
if(QILIN_PLAYER_KIT)
    if(NOT APPLE)
        message(FATAL_ERROR "the player kit is the macOS download's (and its iOS kit's): build it on a Mac (tools/player-kit/package-macos.sh)")
    endif()
    if(NOT QILIN_HOST OR NOT TARGET SDL3-static)
        message(FATAL_ERROR "the player kit needs the host platform layer, with SDL3 built statically (QILIN_HOST=ON)")
    endif()
    if(QILIN_GAME)
        message(FATAL_ERROR "the player kit is built without the game: leave QILIN_GAME empty")
    endif()
    add_library(windwaker_kit_main STATIC windwaker/src/main.cpp)
    target_link_libraries(windwaker_kit_main PRIVATE windwaker_window)
    target_compile_definitions(windwaker_kit_main PRIVATE QILIN_GAME_NAME="windwakerhd" WINDWAKERHD_VERSION="${PROJECT_VERSION}"
                               QILIN_WINDOW=1 QILIN_BUILT_IN_SHADERS=1 $<$<NOT:$<BOOL:${QILIN_EXACT_FP}>>:QILIN_FAST_FP=1>)
    target_compile_options(windwaker_kit_main PRIVATE ${windwaker_warnings} -Wno-missing-field-initializers)
    set(kit_whole windwaker_kit_main)
    set(kit_libraries windwaker_window windwaker_cafe qilin_host qilin_rt qilin_game qilin_zstd qilin_volk qilin_imgui SDL3-static)
    set(kit_runtime "${CMAKE_BINARY_DIR}/kit/libwindwakerhd_kit.a")
    set(kit_archive "${CMAKE_BINARY_DIR}/kit/libwindwakerhd_libs.a")
    # What the lifted code is compiled with, in build-flags.txt: as the game's own build compiles it (no contraction:
    # the guest's fused multiply-adds are written as std::fma, nothing else is fused; the host's floating point unless
    # QILIN_EXACT_FP), with no warnings. The launcher adds -Igen and this computer's processor.
    set(lifted_text "-ffp-contract=off")
    if(NOT QILIN_EXACT_FP)
        string(APPEND lifted_text " -DQILIN_FAST_FP=1")
    endif()
    if(QILIN_IOS)
        qilin_player_kit_ios()  # tools/player-kit/ios.cmake: one archive with MoltenVK, linked by the kit's Xcode project
    else()
        qilin_player_kit_macos()  # tools/player-kit/macos.cmake
    endif()
    # What the lifted code includes.
    install(DIRECTORY runtime/include/qilin DESTINATION kit/include COMPONENT windwakerhd)
endif()

# The frame-time statistics (host/include/qilin/host/frame_times.hpp): no window needed.
add_executable(qilin_layout_test host/tests/layout_test.cpp)
target_include_directories(qilin_layout_test PRIVATE host/include)
target_link_libraries(qilin_layout_test PRIVATE qilin_warnings)
qilin_tool(qilin_layout_test)
add_test(NAME qilin_layout_test COMMAND qilin_layout_test)
# A capture's files, the PNG and tar writers (capture.cpp), read back by an
# independent reading of each format (from Ridge Racer 7's and Mario Kart: Double Dash!!'s).
add_executable(qilin_capture_test host/tests/capture_test.cpp host/src/capture.cpp)
target_include_directories(qilin_capture_test PRIVATE host/include)
target_link_libraries(qilin_capture_test PRIVATE qilin_warnings)
qilin_tool(qilin_capture_test)
add_test(NAME qilin_capture_test COMMAND qilin_capture_test)
add_executable(qilin_frame_times_test host/tests/frame_times_test.cpp)
target_include_directories(qilin_frame_times_test PRIVATE host/include)
target_link_libraries(qilin_frame_times_test PRIVATE qilin_warnings)
qilin_tool(qilin_frame_times_test)
add_test(NAME qilin_frame_times_test COMMAND qilin_frame_times_test)
