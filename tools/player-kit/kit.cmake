# ---- The player kit: everything qilin_run needs but the code lifted from Pirates!.exe ----
# For the downloads (tools/player-kit; the launcher builds the game from it,
# tools/player-kit/launcher): the runtime's start-up and dispatch and every
# library they link (the host layer, renderer, audio, platform, settings
# menu, the Windows, Direct3D 9 and Miles natives, SDL3, volk), merged into one archive, libpirates_kit.a,
# with the headers the lifted code includes, qilin, and build-flags.txt: how
# the player's computer compiles the code it lifts from its own Pirates!.exe
# and links it with the rest. Windows: cross-compiled on Linux with
# llvm-mingw (tools/player-kit/package.sh). Linux: built with the zig the
# download bundles, so the archive's libc++ is the one the player's link uses
# (package-linux.sh). macOS: universal, merged by Apple's libtool
# (tools/player-kit/macos.cmake, package-macos.sh). SDL3 must be the fetched
# one, built statically (-DQILIN_SYSTEM_SDL=OFF).
option(QILIN_PLAYER_KIT "Build the player kit (tools/player-kit)" OFF)
# What the lifted code is compiled with, here and on the player's computer:
# the same floating-point rules as qilin_runtime (bit-exact SSE), and guest
# memory accessed as qilin_run accesses it (QILIN_CHECKED_MEMORY). -g0:
# `zig c++`, the Linux download's compiler, writes debug information unless
# told not to, which was a quarter to a third of the compile time and nine
# tenths of each object; the code is the same without. Without the SLP
# vectorizer (pairs of guest registers and stack slots moved as vectors) the
# lifted code compiles in a tenth less time and runs as fast.
set(QILIN_KIT_CXXFLAGS "-O2 -g0 -DNDEBUG -std=c++23 -ffp-contract=off -fno-fast-math -fno-slp-vectorize -w")
if(NOT APPLE)  # (zig and the NDK's Clang keep one unless told not to: a register, and its saves in every function)
    string(APPEND QILIN_KIT_CXXFLAGS " -fomit-frame-pointer")
endif()
if(QILIN_CHECKED_MEMORY)
    string(APPEND QILIN_KIT_CXXFLAGS " -DQILIN_CHECKED_MEMORY")
endif()
# The iOS kit (iPadOS and iOS, a device or the Simulator) is the macOS
# download's too, but built for iOS: tools/player-kit/ios.cmake.
if(QILIN_IOS)
    include(${PIRATES_ROOT}/tools/player-kit/ios.cmake)
elseif(APPLE)
    include(${PIRATES_ROOT}/tools/player-kit/macos.cmake)
endif()
if(QILIN_PLAYER_KIT)
    if(NOT TARGET SDL3-static)
        message(FATAL_ERROR "the player kit needs SDL3 built statically (-DQILIN_SYSTEM_SDL=OFF)")
    endif()
    # The start-up (run.cpp, with main) and the dispatch, as a library of
    # their own: the player's link takes them from the archive.
    add_library(pirates_kit_main STATIC ${PIRATES_ROOT}/recomp/runtime/host/run.cpp
        ${PIRATES_ROOT}/recomp/runtime/dispatch.cpp ${PIRATES_ROOT}/recomp/runtime/cpuid.cpp)
    target_compile_definitions(pirates_kit_main PRIVATE ${qilin_checked_memory})
    target_link_libraries(pirates_kit_main PRIVATE qilin_shell qilin_host qilin_image qilin_windows qilin_warnings)
    set(kit_ios_libraries "")
    if(QILIN_IOS)
        # iPadOS's main (SDL's UIKit start, the game's folder found in
        # Documents, the self test), which calls run.cpp's.
        target_sources(pirates_kit_main PRIVATE ${PIRATES_ROOT}/recomp/runtime/host/ios_main.cpp)
        target_link_libraries(pirates_kit_main PRIVATE qilin_test_card)
        set(kit_ios_libraries qilin_test_card)  # (the self test's picture)
    endif()
    foreach(library qilin_windows qilin_game_picture qilin_d3d9_device PiratesD3d9Vulkan PiratesD3d9Guest PiratesD3d9Programs qilin_spirv)
        if(NOT TARGET ${library})
            message(FATAL_ERROR "the player kit needs ${library}, which this configuration doesn't build")
        endif()
    endforeach()
    target_compile_definitions(pirates_kit_main PRIVATE QILIN_VERSION="${PROJECT_VERSION}")
    # The game's Direct3D 9 (host/d3d9_*.cpp), which recomp.cmake makes only beside lifted code.
    file(GLOB kit_d3d9_sources CONFIGURE_DEPENDS ${PIRATES_ROOT}/recomp/runtime/host/d3d9_*.cpp)
    list(FILTER kit_d3d9_sources EXCLUDE REGEX "_tests\\.cpp$")
    set(kit_d3d9 "")
    if(kit_d3d9_sources)
        set(kit_d3d9 pirates_kit_d3d9)
        add_library(pirates_kit_d3d9 STATIC ${kit_d3d9_sources} ${PIRATES_ROOT}/recomp/runtime/host/comfort.cpp ${PIRATES_ROOT}/recomp/runtime/host/scenes.cpp ${PIRATES_ROOT}/recomp/runtime/host/fight_help.cpp ${PIRATES_ROOT}/recomp/runtime/host/port_desk.cpp ${PIRATES_ROOT}/recomp/runtime/host/aloud.cpp
            ${PIRATES_ROOT}/recomp/runtime/host/captains_book.cpp ${PIRATES_ROOT}/recomp/runtime/host/chronicle.cpp
            ${PIRATES_ROOT}/recomp/runtime/host/film.cpp ${PIRATES_ROOT}/recomp/runtime/host/pictures.cpp ${PIRATES_ROOT}/recomp/runtime/host/game_texts.cpp)
        target_link_libraries(pirates_kit_d3d9 PUBLIC qilin_windows qilin_gfx qilin_game_picture
            PRIVATE qilin_d3d9_device PiratesD3d9Guest PiratesD3d9Programs qilin_warnings)
        target_compile_definitions(pirates_kit_main PRIVATE QILIN_D3D9=1)
        target_link_libraries(pirates_kit_main PRIVATE pirates_kit_d3d9)
    endif()
    set(kit_libraries pirates_kit_main ${kit_d3d9} qilin_game_picture qilin_shell ${kit_ios_libraries} qilin_windows qilin_host qilin_image qilin_ui qilin_imgui qilin_gfx qilin_d3d9_device
        PiratesD3d9Guest PiratesD3d9Vulkan PiratesD3d9Programs PiratesD3d9State qilin_spirv
        qilin_platform qilin_file_store qilin_thread_priority qilin_volk SDL3-static)
    set(kit_dir "${CMAKE_BINARY_DIR}/kit")
    set(kit_archive "${kit_dir}/libpirates_kit.a")
    if(QILIN_IOS)
        qilin_player_kit_ios()  # tools/player-kit/ios.cmake: the iOS kit, with nothing installed
    elseif(APPLE)
        qilin_player_kit_macos()  # tools/player-kit/macos.cmake
    else()
        set(mri "CREATE ${kit_archive}\n")
        foreach(library IN LISTS kit_libraries)
            string(APPEND mri "ADDLIB $<TARGET_FILE:${library}>\n")
        endforeach()
        string(APPEND mri "SAVE\nEND\n")
        file(GENERATE OUTPUT "${kit_dir}/pirates_kit.mri" CONTENT "${mri}")
        add_custom_command(OUTPUT "${kit_archive}"
            COMMAND "${CMAKE_COMMAND}" "-DAR=${CMAKE_AR}" "-DMRI=${kit_dir}/pirates_kit.mri" "-DOUT=${kit_archive}"
                    -P "${PIRATES_ROOT}/tools/player-kit/merge.cmake"
            DEPENDS ${kit_libraries} "${kit_dir}/pirates_kit.mri"
            COMMENT "Merging the player kit's libraries" VERBATIM)
        add_custom_target(pirates_kit ALL DEPENDS "${kit_archive}")
        set(kit_target "")
        if(WIN32)
            # The system libraries SDL3 and the runtime need (MinGW names).
            # Lifted calls nest as deeply as the guest's: a 16 MB main stack.
            set(kit_system_libraries -lm -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid -ladvapi32
                -lsetupapi -lshell32 -ldinput8 -lwinspool -lcomdlg32 -lbcrypt -ldbghelp)  # (dbghelp: QILIN_PROFILE's names)
            set(kit_ldflags "-static -O2 -Wl,--stack,16777216")
            set(kit_link_options -static -Wl,--stack,16777216)
            set(kit_icon " $kit/lib/icon.o")
            set(kit_native "")  # the launcher's default, -march=native
        elseif(ANDROID)
            set(kit_system_libraries android log OpenSLES dl m)
            set(kit_ldflags "")
            set(kit_link_options -Wl,-Bsymbolic -Wl,--no-undefined -Wl,-z,max-page-size=16384)
            set(kit_icon "")
            set(kit_native "")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            # SDL3 loads X11, Wayland, the sound servers and Vulkan at run
            # time: the game links only glibc's own libraries (and zig's libc++).
            set(kit_system_libraries -lm -ldl -lpthread -lrt)
            set(kit_ldflags "-O2")
            set(kit_link_options)
            set(kit_icon "")
            # x86-64: for the player's processor. ARM64: for any.
            # Portable, as the packaged runtime is: -mcpu=native can turn on SVE on ARM cores (Snapdragon's) whose
            # firmware or kernel doesn't provide it. zig builds its C++ libraries at link time, so the link gets the
            # same target (MetropolisStreetRacer--QilinRecomp#4).
            if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
                set(kit_native "native = -mcpu=generic\n")
                string(APPEND kit_ldflags " -mcpu=generic")
            else()
                set(kit_native "native = -march=native\n")
            endif()
            # The system the game is compiled for, named: the C library this kit was built on, not the player's. Left
            # out, zig looks at the player's system (/usr/bin/env, its libc, /usr/include) at each call, and the game
            # asks for that C library's newest parts: it then stops starting where another one is in place (a Flatpak's
            # or Steam's container, Bazzite and Silverblue gone back to an earlier image).
            if(CMAKE_CXX_COMPILER MATCHES "zig")
                execute_process(COMMAND getconf GNU_LIBC_VERSION OUTPUT_VARIABLE kit_glibc ERROR_QUIET)
                if(NOT kit_glibc MATCHES "^glibc ([0-9]+\\.[0-9]+)")
                    message(FATAL_ERROR "getconf names no glibc version (${kit_glibc}): the player kit's compiler needs it")
                endif()
                string(REPLACE arm64 aarch64 kit_target "-target ${CMAKE_SYSTEM_PROCESSOR}-linux-gnu.${CMAKE_MATCH_1}")
                string(PREPEND kit_ldflags "${kit_target} ")
            endif()
        else()
            message(FATAL_ERROR "no player kit for ${CMAKE_SYSTEM_NAME}")
        endif()
        string(JOIN " " kit_system_text ${kit_system_libraries})
        # Read by the launcher (tools/player-kit/launcher/build.cpp): `name =
        # value` lines, $kit the kit's folder. The launcher adds -Igen and
        # the native line.
        # The player compiles with the kit's own compiler family (llvm-mingw
        # or zig's Clang for Windows, zig's for Linux): on x86-64, Clang's
        # byte-load pass off, as here (QILIN_CLANG_X86_64_FLAGS).
        set(kit_cxxflags "${QILIN_KIT_CXXFLAGS}")
        if(kit_target)  # (Linux: the system it is compiled for, above)
            string(PREPEND kit_cxxflags "${kit_target} ")
        endif()
        if(QILIN_CLANG_X86_64_FLAGS)
            string(APPEND kit_cxxflags " ${QILIN_CLANG_X86_64_FLAGS}")
        endif()
        file(WRITE "${kit_dir}/build-flags.txt"
            "# Written by CMake for the player kit (QILIN_PLAYER_KIT).\n"
            "cxxflags = ${kit_cxxflags} -I$kit/include\n"
            "${kit_native}"
            "ldflags = ${kit_ldflags}\n"
            "libs = $kit/lib/libpirates_kit.a${kit_icon} ${kit_system_text}\n")
        # Linked with stand-ins for the lifted code: the kit is complete.
        if(ANDROID)
            add_library(pirates_kit_link_check SHARED ${PIRATES_ROOT}/tools/player-kit/link_check.cpp)
            target_link_libraries(pirates_kit_link_check PRIVATE "-Wl,--whole-archive" "${kit_archive}"
                                  "-Wl,--no-whole-archive" ${kit_system_libraries})
        else()
            add_executable(pirates_kit_link_check ${PIRATES_ROOT}/tools/player-kit/link_check.cpp)
            target_link_libraries(pirates_kit_link_check PRIVATE "${kit_archive}" ${kit_system_libraries})
        endif()
        target_include_directories(pirates_kit_link_check PRIVATE ${PIRATES_ROOT}/recomp/runtime)
        target_link_options(pirates_kit_link_check PRIVATE ${kit_link_options})
        add_dependencies(pirates_kit_link_check pirates_kit)
        if(WIN32)
            # The game's icon (the launcher's), linked into it on the player's PC.
            add_dependencies(pirates_kit qilin_game_icon)
            install(FILES $<TARGET_OBJECTS:qilin_game_icon> DESTINATION kit/lib RENAME icon.o COMPONENT player)
        endif()
    endif()
    if(NOT QILIN_IOS)  # the iOS kit is laid out by tools/player-kit/package-ios-kit.sh
        install(TARGETS qilin RUNTIME DESTINATION kit COMPONENT player)
        install(FILES "${kit_archive}" DESTINATION kit/lib COMPONENT player)
        install(FILES "${kit_dir}/build-flags.txt" DESTINATION kit COMPONENT player)
        install(FILES ${PIRATES_ROOT}/recomp/runtime/guest.hpp ${PIRATES_ROOT}/recomp/runtime/guest_unwind.hpp
                      ${PIRATES_ROOT}/recomp/runtime/x87_math.hpp DESTINATION kit/include COMPONENT player)
    endif()
endif()
