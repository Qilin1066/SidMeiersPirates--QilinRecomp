# The recompiled game's runtime, and the game itself from `qilin lift`
# output. Included by the root CMakeLists.txt.
enable_testing()

option(QILIN_CHECKED_MEMORY "Check the bounds of each guest memory access (slower; an unmapped page is a named stop either way)" OFF)
set(qilin_checked_memory "")
if(QILIN_CHECKED_MEMORY)
    set(qilin_checked_memory QILIN_CHECKED_MEMORY)
endif()

# ---- The runtime under the game: guest memory, the natives' registry, threads, the loader ----
set(qilin_host_dir ${CMAKE_CURRENT_SOURCE_DIR}/recomp/runtime/host)
# In one archive only: Android's kit links all of every archive's objects.
add_library(qilin_thread_priority STATIC host/src/thread_priority.cpp)
target_include_directories(qilin_thread_priority PUBLIC host/include)
target_link_libraries(qilin_thread_priority PRIVATE qilin_warnings ${CMAKE_DL_LIBS})
add_library(qilin_host STATIC
    ${qilin_host_dir}/host.cpp
    ${qilin_host_dir}/call_guest.cpp
    ${qilin_host_dir}/clock.cpp
    ${qilin_host_dir}/crash.cpp
    ${qilin_host_dir}/fine_condition.cpp
    ${qilin_host_dir}/guest_ram.cpp
    ${qilin_host_dir}/kept_report.cpp
    ${qilin_host_dir}/load.cpp
    ${qilin_host_dir}/precise_wait.cpp
    ${qilin_host_dir}/profiler.cpp
    ${qilin_host_dir}/sched.cpp
    ${qilin_host_dir}/short_memory.cpp
    ${qilin_host_dir}/threads.cpp
    ${qilin_host_dir}/trouble.cpp
    ${qilin_host_dir}/tsc.cpp
)
target_include_directories(qilin_host PUBLIC ${qilin_host_dir} host/include)
target_compile_definitions(qilin_host PRIVATE QILIN_VERSION="${PROJECT_VERSION}" PUBLIC ${qilin_checked_memory})
target_link_libraries(qilin_host PUBLIC qilin_runtime qilin_image qilin_thread_priority Threads::Threads PRIVATE qilin_warnings)
if(WIN32)
    target_link_libraries(qilin_host PUBLIC winmm PRIVATE dbghelp)  # (QILIN_PROFILE's names)
endif()

# ---- Windows, the C runtime and Miles for the game (winhost.hpp) ----
file(GLOB qilin_windows_sources CONFIGURE_DEPENDS ${qilin_host_dir}/win*.cpp ${qilin_host_dir}/crt_*.cpp ${qilin_host_dir}/miles*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/recomp/runtime/audio/*.cpp)
list(FILTER qilin_windows_sources EXCLUDE REGEX "_tests\\.cpp$")
# The groups winhost.hpp names and nobody has written yet, as functions that
# register nothing: what they would bring stops the game by name.
set(qilin_pending "#include \"winhost.hpp\"\nnamespace qilin::host::win {\n")
foreach(group user com multimedia)
    if(NOT EXISTS ${qilin_host_dir}/win32_${group}.cpp)
        string(APPEND qilin_pending "void register_${group}() {}\n")
    endif()
endforeach()
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/winhost_pending.cpp CONTENT "${qilin_pending}}\n" @ONLY)
add_library(qilin_windows STATIC ${qilin_windows_sources} ${CMAKE_BINARY_DIR}/winhost_pending.cpp)
target_link_libraries(qilin_windows PUBLIC qilin_host PRIVATE qilin_warnings)
add_executable(winhost_tests ${qilin_host_dir}/winhost_tests.cpp recomp/runtime/dispatch.cpp)
target_link_libraries(winhost_tests PRIVATE qilin_windows qilin_warnings)
add_test(NAME winhost_tests COMMAND winhost_tests)
add_test(NAME winhost_naps_test COMMAND winhost_tests --naps)

# ---- Tests (no game files needed) ----
add_executable(qilin_tests recomp/tests/tests.cpp)
target_link_libraries(qilin_tests PRIVATE qilin_core qilin_warnings)
qilin_tool(qilin_tests)
target_compile_definitions(qilin_tests PRIVATE QILIN_EXE="$<TARGET_FILE:qilin>")
add_dependencies(qilin_tests qilin)
add_test(NAME qilin_tests COMMAND qilin_tests)
# The qilin tool itself, on the tests' synthetic program written out as a file.
set(QILIN_TEST_IMAGE ${CMAKE_BINARY_DIR}/synthetic.exe)
add_test(NAME qilin_tool_write_image COMMAND qilin_tests --write-image ${QILIN_TEST_IMAGE})
set_tests_properties(qilin_tool_write_image PROPERTIES FIXTURES_SETUP qilin_image_file)
function(qilin_tool_test name expect)
    add_test(NAME qilin_tool_${name} COMMAND qilin ${ARGN})
    set_tests_properties(qilin_tool_${name} PROPERTIES FIXTURES_REQUIRED qilin_image_file PASS_REGULAR_EXPRESSION "${expect}")
endfunction()
qilin_tool_test(info "sha256: [0-9a-f]+" info ${QILIN_TEST_IMAGE} --any-build)
qilin_tool_test(imports "KERNEL32" imports ${QILIN_TEST_IMAGE} --any-build)
qilin_tool_test(cfg "functions" cfg ${QILIN_TEST_IMAGE} --any-build)
qilin_tool_test(align "\\.text" align ${QILIN_TEST_IMAGE} --any-build)
qilin_tool_test(lift "lifted [0-9]+ of [0-9]+ functions" lift ${QILIN_TEST_IMAGE} --out ${CMAKE_BINARY_DIR}/synthetic-gen --any-build)
# Unknown bytes in a lifted region are an error: the synthetic program has seven.
qilin_tool_test(coverage "unknown bytes in lifted regions: [1-9]" coverage ${QILIN_TEST_IMAGE} --list --any-build)
# An executable that is not the supported build is refused unless --any-build is given.
qilin_tool_test(other_build "is not the supported build of Sid Meier" info ${QILIN_TEST_IMAGE})
qilin_tool_test(no_game "info needs the game" info)
qilin_tool_test(unknown_command "unknown command: infoo" infoo)
qilin_tool_test(game_first "the game comes right after the command" info --any-build ${QILIN_TEST_IMAGE})
qilin_tool_test(lift_out_file "is a file, not a folder" lift ${QILIN_TEST_IMAGE} --out ${QILIN_TEST_IMAGE} --any-build)
qilin_tool_test(lift_only_nowhere "no function starts there" lift ${QILIN_TEST_IMAGE} --out ${CMAKE_BINARY_DIR}/synthetic-only --only 11001 --any-build)
qilin_tool_test(identify_build_value "--build needs a build's title" identify ${QILIN_TEST_IMAGE} --json --build)

# Lifted code compiled and run by every compiler, without the game: the
# synthetic program lifted during the build, linked with the differential
# test's harness (recomp/tests/lifted_tests.cpp), and compiled once more as
# the game is, without the harness's checks. (Not when cross-compiling: the
# tools have to run here.)
# MSVC 19.44's SSA optimizer compiles some lifted functions wrongly: in 0x5E3D90 it reads [ecx+0x44] a second time
# where ecx's register already holds the next value. (The kits compile with Clang, which has no such fault.)
set(QILIN_LIFTED_MSVC "$<$<CXX_COMPILER_ID:MSVC>:/d2SSAOptimizer->")
if(NOT CMAKE_CROSSCOMPILING)
    set(QILIN_LIFTED_DIR ${CMAKE_BINARY_DIR}/lifted-check)
    set(QILIN_LIFTED_SOURCES ${QILIN_LIFTED_DIR}/gen/lifted_000.cpp ${QILIN_LIFTED_DIR}/gen/table.cpp
                             ${QILIN_LIFTED_DIR}/gen/stubs.cpp ${QILIN_LIFTED_DIR}/gen/build.cpp)
    add_custom_command(OUTPUT ${QILIN_LIFTED_SOURCES} ${QILIN_LIFTED_DIR}/gen/functions.hpp ${QILIN_LIFTED_DIR}/synthetic.exe
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${QILIN_LIFTED_DIR}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${QILIN_LIFTED_DIR}
        COMMAND qilin_tests --write-image ${QILIN_LIFTED_DIR}/synthetic.exe
        COMMAND qilin lift ${QILIN_LIFTED_DIR}/synthetic.exe --out ${QILIN_LIFTED_DIR}/gen --any-build
        DEPENDS qilin qilin_tests
        COMMENT "Lifting the tests' synthetic program" VERBATIM)
    add_custom_target(qilin_lifted_sources DEPENDS ${QILIN_LIFTED_SOURCES})
    add_executable(qilin_lifted_tests recomp/tests/lifted_tests.cpp tools/difftest/harness.cpp recomp/runtime/dispatch.cpp recomp/runtime/cpuid.cpp ${QILIN_LIFTED_SOURCES})
    target_compile_definitions(qilin_lifted_tests PRIVATE QILIN_CHECKED_MEMORY QILIN_TEST_HOOKS)
    target_link_libraries(qilin_lifted_tests PRIVATE qilin_image)
    add_library(qilin_lifted_release OBJECT recomp/runtime/dispatch.cpp recomp/runtime/cpuid.cpp ${QILIN_LIFTED_SOURCES})
    foreach(target qilin_lifted_tests qilin_lifted_release)
        add_dependencies(${target} qilin_lifted_sources)  # (one rule for both, where the generator is make)
        target_link_libraries(${target} PRIVATE qilin_runtime)
        if(MSVC)
            target_compile_options(${target} PRIVATE /bigobj /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor ${QILIN_LIFTED_MSVC})
            target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        endif()
        qilin_tool(${target})
    endforeach()
    if(NOT MSVC)  # (as difftest.py compiles it; the game itself, as here the second, without warnings)
        target_compile_options(qilin_lifted_tests PRIVATE -Wall -Wextra $<$<BOOL:${QILIN_WERROR}>:-Werror>)
        target_compile_options(qilin_lifted_release PRIVATE -w)
    endif()
    add_test(NAME qilin_lifted_tests COMMAND qilin_lifted_tests ${QILIN_LIFTED_DIR}/synthetic.exe)
    set_tests_properties(qilin_lifted_tests PROPERTIES TIMEOUT 60)
endif()

# x87 transcendentals: fast paths against slow paths on each platform's compiler and CPU.
add_executable(qilin_x87_consistency tools/check/x87/consistency.cpp)
target_link_libraries(qilin_x87_consistency PRIVATE qilin_runtime qilin_warnings)
add_test(NAME qilin_x87_consistency COMMAND qilin_x87_consistency 200000)

# The runtime's own: threads, waits, the clock, what a crash leaves behind.
add_executable(qilin_sched_test ${qilin_host_dir}/sched_test.cpp recomp/runtime/dispatch.cpp)
add_executable(qilin_tsc_test ${qilin_host_dir}/tsc_test.cpp)
add_executable(qilin_precise_wait_test ${qilin_host_dir}/precise_wait_test.cpp)
add_executable(qilin_fine_condition_test ${qilin_host_dir}/fine_condition_test.cpp ${qilin_host_dir}/fine_condition.cpp)
add_executable(qilin_thread_priority_test host/tests/thread_priority_test.cpp host/src/thread_priority.cpp)
target_include_directories(qilin_thread_priority_test PRIVATE host/include)
target_link_libraries(qilin_thread_priority_test PRIVATE ${CMAKE_DL_LIBS})
add_executable(qilin_kept_report_test ${qilin_host_dir}/kept_report_test.cpp ${qilin_host_dir}/crash.cpp ${qilin_host_dir}/kept_report.cpp)
target_include_directories(qilin_kept_report_test PRIVATE ${qilin_host_dir} recomp/runtime)
target_compile_definitions(qilin_kept_report_test PRIVATE QILIN_VERSION="${PROJECT_VERSION}")
foreach(test qilin_sched_test qilin_tsc_test qilin_precise_wait_test)
    target_link_libraries(${test} PRIVATE qilin_host)
endforeach()
foreach(test qilin_sched_test qilin_tsc_test qilin_precise_wait_test qilin_fine_condition_test qilin_thread_priority_test qilin_kept_report_test)
    target_link_libraries(${test} PRIVATE qilin_warnings Threads::Threads)
    add_test(NAME ${test} COMMAND ${test})
    set_tests_properties(${test} PROPERTIES TIMEOUT 60)
endforeach()
add_test(NAME qilin_sched_virtual_test COMMAND qilin_sched_test virtual)
add_test(NAME qilin_thread_priority_off_test COMMAND qilin_thread_priority_test off)
set_tests_properties(qilin_thread_priority_off_test PROPERTIES ENVIRONMENT "QILIN_PRIORITY=normal")

# ---- What the settings menu does to the game's picture (host/game_picture.hpp) ----
add_library(qilin_game_picture STATIC ${qilin_host_dir}/aspect.cpp ${qilin_host_dir}/wide_map.cpp ${qilin_host_dir}/game_picture.cpp ${qilin_host_dir}/game_textures.cpp ${qilin_host_dir}/between.cpp
    ${qilin_host_dir}/draw_copy.cpp ${qilin_host_dir}/object_motion.cpp
    ${qilin_host_dir}/state_log.cpp
    ${qilin_host_dir}/texture_levels.cpp ${qilin_host_dir}/texture_packs.cpp ${qilin_host_dir}/png_read.cpp)
target_include_directories(qilin_game_picture PUBLIC recomp/src)
target_link_libraries(qilin_game_picture PUBLIC qilin_host qilin_gfx qilin_ui qilin_d3d9_device PiratesD3d9State PRIVATE SDL3::SDL3 qilin_warnings)
add_executable(qilin_game_picture_tests ${qilin_host_dir}/game_picture_tests.cpp recomp/runtime/dispatch.cpp)
target_link_libraries(qilin_game_picture_tests PRIVATE qilin_game_picture qilin_warnings)
add_test(NAME qilin_game_picture_tests COMMAND qilin_game_picture_tests)
add_executable(qilin_between_tests ${qilin_host_dir}/between_tests.cpp recomp/runtime/dispatch.cpp)
target_link_libraries(qilin_between_tests PRIVATE qilin_game_picture qilin_warnings)
add_test(NAME qilin_between_tests COMMAND qilin_between_tests)
add_executable(qilin_object_motion_tests ${qilin_host_dir}/object_motion_tests.cpp recomp/runtime/dispatch.cpp)
target_link_libraries(qilin_object_motion_tests PRIVATE qilin_game_picture qilin_warnings)
add_test(NAME qilin_object_motion_tests COMMAND qilin_object_motion_tests)
add_executable(qilin_png_read_test ${qilin_host_dir}/png_read_test.cpp ${qilin_host_dir}/png_read.cpp)
target_link_libraries(qilin_png_read_test PRIVATE SDL3::SDL3 qilin_warnings)
add_test(NAME qilin_png_read_test COMMAND qilin_png_read_test)

# ---- qilin_run: the game, from `qilin lift` output (needs the player's own game) ----
#   qilin lift "<the game's folder>" --out gen && cmake -B build -DQILIN_GEN_DIR=$PWD/gen
set(QILIN_GEN_DIR "" CACHE PATH "qilin lift output directory to build qilin_run from")
if(QILIN_GEN_DIR)
    # (a [ in the folder's own name would start a set of characters to match)
    string(REPLACE "[" "[[]" qilin_gen_pattern "${QILIN_GEN_DIR}")
    file(GLOB QILIN_GEN_SOURCES CONFIGURE_DEPENDS "${qilin_gen_pattern}/*.cpp")
    # The lifted code as a library of its own: a change to the runtime's own
    # files links it again, and compiles none of it.
    # QILIN_LIFTED_LIBRARY is one built before, by another build directory from
    # the same generated code and the same runtime headers.
    set(QILIN_LIFTED_LIBRARY "" CACHE FILEPATH "A qilin_lifted library to link instead of compiling the generated code")
    if(QILIN_LIFTED_LIBRARY)
        set(QILIN_GEN_SOURCES "")
    endif()
    add_library(qilin_lifted STATIC recomp/runtime/dispatch.cpp recomp/runtime/cpuid.cpp ${QILIN_GEN_SOURCES})
    target_link_libraries(qilin_lifted INTERFACE ${QILIN_LIFTED_LIBRARY})
    target_include_directories(qilin_lifted PRIVATE "${QILIN_GEN_DIR}")
    target_compile_definitions(qilin_lifted PRIVATE ${qilin_checked_memory})
    target_link_libraries(qilin_lifted PUBLIC qilin_runtime)
    add_executable(qilin_run ${qilin_host_dir}/run.cpp)
    target_compile_definitions(qilin_run PRIVATE QILIN_VERSION="${PROJECT_VERSION}")
    # qilin_shell: shell.cmake's (linked once every directory is read).
    target_link_libraries(qilin_run PRIVATE qilin_shell qilin_windows qilin_lifted qilin_host qilin_warnings)
    # The game's Direct3D 9 (gfx/d3d9): host/d3d9_*.cpp, whose
    # host::win::register_d3d9() registers d3d9.dll's Direct3DCreate9.
    file(GLOB qilin_d3d9_sources CONFIGURE_DEPENDS ${qilin_host_dir}/d3d9_*.cpp)
    list(FILTER qilin_d3d9_sources EXCLUDE REGEX "_tests\\.cpp$")
    if(qilin_d3d9_sources)
        add_library(qilin_d3d9 STATIC ${qilin_d3d9_sources} ${qilin_host_dir}/comfort.cpp ${qilin_host_dir}/scenes.cpp ${qilin_host_dir}/fight_help.cpp ${qilin_host_dir}/port_desk.cpp ${qilin_host_dir}/aloud.cpp
            ${qilin_host_dir}/captains_book.cpp ${qilin_host_dir}/chronicle.cpp ${qilin_host_dir}/film.cpp ${qilin_host_dir}/pictures.cpp ${qilin_host_dir}/game_texts.cpp)
        target_link_libraries(qilin_d3d9 PUBLIC qilin_windows qilin_gfx qilin_game_picture
            PRIVATE qilin_d3d9_device PiratesD3d9Guest PiratesD3d9Programs qilin_warnings)
        target_compile_definitions(qilin_run PRIVATE QILIN_D3D9=1)
        target_link_libraries(qilin_run PRIVATE qilin_d3d9)
    endif()
    if(MSVC)
        # The generated files are large (2 MB): room for
        # their sections (/bigobj), and the conformance switches the rest of
        # the project builds with. Lifted calls nest as deeply as the guest's:
        # every thread's stack is 16 MB.
        target_compile_options(qilin_lifted PRIVATE /bigobj /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor ${QILIN_LIFTED_MSVC})
        target_compile_definitions(qilin_lifted PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_link_options(qilin_run PRIVATE /STACK:16777216)
    elseif(WIN32)
        target_link_options(qilin_run PRIVATE -Wl,--stack,16777216)
    endif()
    # The lifted video library against the original's pictures (developer's: it needs the game).
    add_executable(qilin_bink_check EXCLUDE_FROM_ALL recomp/tests/bink_check.cpp)
    target_link_libraries(qilin_bink_check PRIVATE qilin_windows qilin_lifted qilin_host qilin_warnings)
    if(MSVC)
        target_link_options(qilin_bink_check PRIVATE /STACK:16777216)
    endif()
    # The differential test's library (tools/difftest/difftest.py --lib):
    # the same lifted code, built by the game's compiler with the harness's
    # checks. Only when asked for by name: it is the whole game again.
    add_library(qilin_difftest SHARED EXCLUDE_FROM_ALL tools/difftest/harness.cpp tools/difftest/engine.cpp recomp/runtime/dispatch.cpp recomp/runtime/cpuid.cpp ${QILIN_GEN_SOURCES})
    target_include_directories(qilin_difftest PRIVATE "${QILIN_GEN_DIR}")
    target_compile_definitions(qilin_difftest PRIVATE QILIN_CHECKED_MEMORY QILIN_TEST_HOOKS)
    target_link_libraries(qilin_difftest PRIVATE qilin_runtime)
    if(MSVC)
        target_compile_options(qilin_difftest PRIVATE /bigobj /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor ${QILIN_LIFTED_MSVC})
        target_compile_definitions(qilin_difftest PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endif()
