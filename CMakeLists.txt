cmake_minimum_required(VERSION 3.25)
# iPadOS and iOS (-DCMAKE_SYSTEM_NAME=iOS, tools/player-kit/ios.cmake): iOS
# 16, the oldest the iOS kit is built for (docs/platforms.md, the iPad).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 16.0 CACHE STRING "oldest iOS the runtime runs on")
endif()
# macOS: what players run (the runtime, qilin_run) is built for macOS 10.15,
# the oldest macOS a Vulkan 1.3 MoltenVK runs on; so it avoids std::format,
# which Apple's libc++ only has from 13.3 (recomp/runtime/strf.hpp). The
# developer tools (qilin, the tests) need 13.3 and are built for it.
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 10.15 CACHE STRING "oldest macOS the runtime runs on")
endif()
# The single source of the version number (see CHANGELOG.md for the scheme).
project(SidMeiersPirates--QilinRecomp VERSION 0.1.0 LANGUAGES C CXX)

# The 32-bit compatibility launcher (src/), which runs the original program:
# a 32-bit Windows build of its own, and nothing else is built with it.
option(PIRATES_COMPATIBILITY_LAUNCHER "Build only the 32-bit compatibility launcher (src/)" OFF)
# The x64 foundation the recompiled game's graphics, video and launcher code
# grew from, with its own tests (native/): Windows and Linux on x86-64.
option(PIRATES_NATIVE "Build native/ and its tests" ON)
option(PIRATES_REQUIRE_LINUX_X64 "Require the Linux preset to target x86-64" OFF)
if(PIRATES_REQUIRE_LINUX_X64 AND
    (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR
     NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$"))
    message(FATAL_ERROR "The linux-x64 preset requires a Linux x86-64 toolchain.")
endif()
macro(pirates_vulkan_headers)
    find_package(VulkanHeaders 1.3 CONFIG QUIET)
    if(NOT TARGET Vulkan::Headers)
        include(FetchContent)
        set(VULKAN_HEADERS_ENABLE_MODULE OFF)
        FetchContent_Declare(vulkan_headers
            SYSTEM
            GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
            GIT_TAG 1d9bcc9af77d93ba355b15994b9f82a130e9df3a
        )
        FetchContent_MakeAvailable(vulkan_headers)
    endif()
endmacro()
if(PIRATES_COMPATIBILITY_LAUNCHER)
    if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
        message(FATAL_ERROR "PIRATES_COMPATIBILITY_LAUNCHER is a 32-bit Windows program: configure with -A Win32")
    endif()
    pirates_vulkan_headers()
    add_subdirectory(src)
    return()
endif()

# iPadOS and iOS: the runtime only (the iOS kit), for a device or the Simulator. QILIN_IOS is defined for every compile:
# the platform layer's iOS side (platform/ios.cpp), the game from the app's Documents (host/ios_main.cpp).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(QILIN_IOS ON)
    add_compile_definitions(QILIN_IOS=1)
else()
    set(QILIN_IOS OFF)
endif()

# ---- Language: C++23 everywhere (recompiler, runtime, generated code) ----
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No C++ modules anywhere: without this, Ninja builds scan every C++ source
# for them with clang-scan-deps, which zig's Clang (the Linux download's
# compiler, and a Windows PC's without LLVM) doesn't have, and the build
# stops at the first one.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Minimum compilers for the C++23 language and library features we use:
# GCC 14, Clang 19, Xcode 16 (AppleClang 16), Visual Studio 2022 17.10
# (std::expected, std::print, std::ranges::to, std::string::contains).
set(qilin_other_compiler "Install one (Debian 13, Ubuntu 24.04, Raspberry Pi OS Trixie: sudo apt install g++-14) and name it in a new build folder: cmake -S . -B build-gcc14 -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14")
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
    message(FATAL_ERROR "GCC ${CMAKE_CXX_COMPILER_VERSION} is too old: C++23 <print> needs GCC 14 or newer. ${qilin_other_compiler}")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
    # Clang 18 lacks the C++20 concepts level libstdc++ requires for std::expected.
    message(FATAL_ERROR "Clang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Clang 19 or newer. ${qilin_other_compiler}")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "AppleClang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Xcode 16 or newer (xcode-select -p shows which one is used)")
elseif(MSVC AND MSVC_VERSION LESS 1940)
    message(FATAL_ERROR "MSVC ${MSVC_VERSION} is too old: needs Visual Studio 2022 17.10 or newer")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "64-bit hosts only (the 32-bit compatibility launcher: -DPIRATES_COMPATIBILITY_LAUNCHER=ON)")
endif()

# ---- Clang on x86-64: LLVM's X86FixupBWInsts pass off ----
# The pass turns a byte load that fills a register's low byte into movzx of
# the whole register when that register is also the address, losing its
# upper bits (`mov al, [eax+0x18]`, found in The Simpsons: Road Rage).
# guest.hpp's set_lo8/set_lo16 already keep it from that pattern; this is
# the second line of defence, for every file Clang compiles for x86-64
# here (QILIN_CLANG_X86_64_FLAGS) and on the player's computer (the kits'
# build-flags.txt). AArch64, GCC and MSVC have no such pass. A universal
# macOS build here (arm64 and x86_64 in one compile) can't give it to one
# architecture only, so goes without; the macOS kit gives it to an Intel
# Mac's compile (cxxflags.x86_64, tools/player-kit/macos.cmake).
set(QILIN_CLANG_X86_64_FLAGS "")
if(CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang)$")
    if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID)  # clang-cl: the target, by MSVC's name
        set(qilin_target_processor "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
    elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
        set(qilin_target_processor "${CMAKE_OSX_ARCHITECTURES}")  # a list when universal: no match below
    else()
        set(qilin_target_processor "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(qilin_target_processor MATCHES "^(x86_64|AMD64|amd64|x64)$")
        set(QILIN_CLANG_X86_64_FLAGS "-mllvm -fixup-byte-word-insts=false")
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:SHELL:${QILIN_CLANG_X86_64_FLAGS}>")
    endif()
endif()

if(MSVC)
    set(qilin_processor "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
else()
    set(qilin_processor "${CMAKE_SYSTEM_PROCESSOR}")
endif()
set(qilin_target_x86_64 OFF)
if(qilin_processor MATCHES "^(x86_64|AMD64|amd64|x64)$")
    set(qilin_target_x86_64 ON)
endif()

option(QILIN_WERROR "Treat warnings in our own code as errors" OFF)
# ---- Zydis (vendored, MIT) ----
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_MAN OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_ENCODER OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_AVX512 OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_KNC OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/zydis EXCLUDE_FROM_ALL)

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

# ---- Sanitizers for the hand-written runtime (developer option) ----
# -DQILIN_SANITIZE=address,undefined (or thread) builds the runtime's own
# libraries and tests with those sanitizers and links every program with
# them. The generated code in qilin_run is left as it is: it's far too
# large to instrument, and its memory is the guest's, which it checks itself.
set(QILIN_SANITIZE "" CACHE STRING "Sanitizers for the runtime's own code (GCC/Clang), e.g. address,undefined")
add_library(qilin_sanitize INTERFACE)
if(QILIN_SANITIZE AND NOT MSVC)
    # (GCC's instrumented builds raise false array-bounds and overflow warnings.)
    target_compile_options(qilin_sanitize INTERFACE -fsanitize=${QILIN_SANITIZE} -fno-omit-frame-pointer -g -Wno-error)
    add_link_options(-fsanitize=${QILIN_SANITIZE})
endif()
target_link_libraries(qilin_warnings INTERFACE qilin_sanitize)

# ---- Guest runtime (header-only) and the floating-point rules lifted code needs ----
# Lifted SSE code must be bit-exact IEEE single precision: no multiply-add
# contraction and no fast-math. guest.hpp also sets the pragmas Clang and MSVC
# honour; GCC only has the command-line switch, so link anything that compiles
# lifted code against this target.
add_library(qilin_runtime INTERFACE)
target_include_directories(qilin_runtime INTERFACE recomp/runtime)
if(MSVC)
    target_compile_options(qilin_runtime INTERFACE /fp:precise)
else()
    target_compile_options(qilin_runtime INTERFACE -ffp-contract=off -fno-fast-math)
endif()

if(WIN32)
    target_link_libraries(qilin_runtime INTERFACE shell32)
endif()

# Developer tools on macOS: macOS 13.3 or later (std::format).
function(qilin_tool target)
    if(APPLE AND NOT QILIN_IOS)
        target_compile_options(${target} PRIVATE -mmacosx-version-min=13.3)
        target_link_options(${target} PRIVATE -mmacosx-version-min=13.3)
    endif()
endfunction()

# ---- The PE32 loader: runtime code too ----
add_library(qilin_image STATIC recomp/src/image.cpp recomp/src/sha256.cpp recomp/src/game_file.cpp)
target_include_directories(qilin_image PUBLIC recomp/src recomp/runtime)
target_link_libraries(qilin_image PRIVATE qilin_warnings)

# ---- Recompiler core ----
add_library(qilin_core STATIC
    recomp/src/image_json.cpp
    recomp/src/decoder.cpp
    recomp/src/cfg.cpp
    recomp/src/vrange.cpp
    recomp/src/lifter.cpp
    recomp/src/identify.cpp
)
target_include_directories(qilin_core PUBLIC recomp/src)
target_link_libraries(qilin_core PUBLIC qilin_image Zydis qilin_runtime PRIVATE qilin_warnings)
qilin_tool(qilin_core)

add_executable(qilin recomp/src/main.cpp)
find_package(Threads REQUIRED)  # (the lift's; in the C library itself only from glibc 2.34)
target_link_libraries(qilin PRIVATE qilin_core qilin_warnings Threads::Threads)
qilin_tool(qilin)
target_compile_definitions(qilin PRIVATE QILIN_VERSION="${PROJECT_VERSION}")
include(recomp/runtime/gfx/d3d9/d3d9.cmake)
include(recomp/recomp.cmake)

# ---- native/ ----
if(PIRATES_NATIVE AND (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux") AND qilin_target_x86_64)
    include(CTest)
    add_subdirectory(native)
    # native/ and its tests alone: cmake --build <dir> --target pirates_native, ctest --test-dir <dir>/native
    get_property(pirates_native_targets DIRECTORY native PROPERTY BUILDSYSTEM_TARGETS)
    add_custom_target(pirates_native)
    foreach(target IN LISTS pirates_native_targets)
        get_target_property(type ${target} TYPE)
        if(type MATCHES "EXECUTABLE|LIBRARY" AND NOT type STREQUAL "INTERFACE_LIBRARY")
            add_dependencies(pirates_native ${target})
        endif()
    endforeach()
endif()

# ---- The shell: window, input, sound output, presenter, settings menu, launcher, player kit (after native/, whose renderer it takes) ----
include(recomp/runtime/shell.cmake)
