# The shell around the game: the files, the window, input and sound output
# (SDL3), the present layer (Vulkan 1.3), the settings menu (Dear ImGui), the
# downloads' launcher, and their tests. The targets, names and options are
# SimsponsRoadRage--QilinRecomp's CMakeLists.txt's, taken over where they say
# the same. The root CMakeLists.txt includes this after project() and
# enable_testing(); what it has made already (qilin_warnings, qilin_volk, the
# thread library) is left as it is.
#
#   include(recomp/runtime/shell.cmake)
#
# For the game: link qilin_platform, qilin_gfx and qilin_ui, and, where the
# root has the native/ renderer's target, qilin_d3d9_device.
include_guard(GLOBAL)
get_filename_component(PIRATES_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(NOT PIRATES_SHELL_VERSION)
    set(PIRATES_SHELL_VERSION ${PROJECT_VERSION})  # the menu's About page and the downloads
endif()
option(QILIN_WERROR "Treat warnings as errors in our own code" ON)
find_package(Threads REQUIRED)
find_package(Python3 COMPONENTS Interpreter)

if(NOT TARGET qilin_warnings)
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
endif()

# ---- The downloads' launcher ----
# tools/player-kit/launcher: the same files in every Qilin project, copied
# from Toy Commander's, which is the master; ADOPTING.md there says what a
# project provides. Its core and tests here, its program further down.
if(QILIN_REQUIRE_LAUNCHER_TESTS AND CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "the launcher's build test needs a native build")
endif()
include(${PIRATES_ROOT}/tools/player-kit/launcher/launcher.cmake)

# ---- Vulkan 1.3, loaded at run time through volk (no SDK or link-time Vulkan needed) ----
if(TARGET qilin_volk)
elseif(NOT QILIN_IOS)
    add_library(qilin_volk STATIC ${PIRATES_ROOT}/third_party/volk/volk.c)
    target_include_directories(qilin_volk PUBLIC ${PIRATES_ROOT}/third_party/volk ${PIRATES_ROOT}/third_party/vulkan-headers/include)
else()
    # iPadOS and iOS: MoltenVK is linked in statically (an app can't load a
    # library of its own), and its library defines every Vulkan function
    # under its own name, which volk's pointers share. So volk is compiled as
    # C++ with its pointers in namespace volk (VOLK_NAMESPACE, which the
    # vendored volk predates: the release Toy Commander's iOS kit uses is
    # fetched), and given MoltenVK's vkGetInstanceProcAddr
    # (platform/window.cpp). The Vulkan headers are the vendored ones, of the
    # version the game's renderer is built with (pirates_vulkan_headers): the
    # two meet in gfx/d3d9_device.cpp.
    include(FetchContent)
    include(${PIRATES_ROOT}/cmake/fetch_file.cmake)
    qilin_declare_archive(qilin_ios_volk https://github.com/zeux/volk/archive/refs/tags/vulkan-sdk-1.4.363.0.tar.gz
        1547d8d74395d4048fb3f4a6313da56db626e89b55db238d0d7e8944c8a645f3
        DOWNLOAD_EXTRACT_TIMESTAMP ON SOURCE_SUBDIR no-cmake)
    FetchContent_MakeAvailable(qilin_ios_volk)
    add_library(qilin_volk STATIC ${qilin_ios_volk_SOURCE_DIR}/volk.c)
    set_source_files_properties(${qilin_ios_volk_SOURCE_DIR}/volk.c PROPERTIES LANGUAGE CXX)
    target_include_directories(qilin_volk PUBLIC ${qilin_ios_volk_SOURCE_DIR} ${PIRATES_ROOT}/third_party/vulkan-headers/include)
    target_compile_definitions(qilin_volk PUBLIC VOLK_NAMESPACE VK_NO_PROTOTYPES)
endif()
target_link_libraries(qilin_volk PUBLIC ${CMAKE_DL_LIBS})
# The player's files (settings, pipeline cache, save history), replaced whole
# through a checked, synced temporary (recomp/runtime/platform/file_store.hpp).
add_library(qilin_file_store STATIC ${PIRATES_ROOT}/recomp/runtime/platform/file_store.cpp)
target_include_directories(qilin_file_store PUBLIC ${PIRATES_ROOT}/host/include ${PIRATES_ROOT}/recomp/runtime/platform)
target_link_libraries(qilin_file_store PUBLIC qilin_thread_priority PRIVATE qilin_warnings)
add_library(qilin_gfx STATIC ${PIRATES_ROOT}/recomp/runtime/gfx/presenter.cpp ${PIRATES_ROOT}/recomp/runtime/gfx/fsr/fsr_constants.cpp ${PIRATES_ROOT}/recomp/runtime/gfx/fsr3/fsr3_inputs.cpp
    ${PIRATES_ROOT}/recomp/runtime/gfx/fsr3/fsr3_upscale.cpp ${PIRATES_ROOT}/recomp/runtime/gfx/fsr3/fsr3_fg.cpp ${PIRATES_ROOT}/recomp/runtime/gfx/png.cpp ${PIRATES_ROOT}/recomp/runtime/gfx/jpeg.cpp)
target_include_directories(qilin_gfx PUBLIC ${PIRATES_ROOT}/recomp/runtime/gfx PRIVATE ${PIRATES_ROOT}/recomp/runtime)
target_link_libraries(qilin_gfx PUBLIC qilin_volk qilin_file_store qilin_spirv PRIVATE qilin_warnings)
if(ANDROID)
    target_link_libraries(qilin_gfx PRIVATE SDL3::SDL3)  # (platform/phone.hpp, which talks to the app's Java)
endif()
# A test card in place of the game's renderer (the menu's preview and the tests).
add_library(qilin_test_card STATIC ${PIRATES_ROOT}/recomp/runtime/gfx/test_card.cpp)
target_link_libraries(qilin_test_card PUBLIC qilin_gfx PRIVATE qilin_warnings)
add_executable(qilin_present_tests ${PIRATES_ROOT}/recomp/runtime/gfx/present_tests.cpp ${PIRATES_ROOT}/recomp/runtime/host/film.cpp)
target_include_directories(qilin_present_tests PRIVATE ${PIRATES_ROOT}/recomp/runtime ${PIRATES_ROOT}/recomp/runtime/gfx)
target_link_libraries(qilin_present_tests PRIVATE qilin_test_card qilin_warnings)
add_test(NAME qilin_present_tests COMMAND qilin_present_tests)
set_tests_properties(qilin_present_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 ENVIRONMENT "QILIN_VK_VALIDATION=1;VK_LAYER_VALIDATE_SYNC=1")

# The game's Direct3D 9 renderer on the presenter's device (gfx/d3d9_device.hpp),
# where gfx/d3d9/d3d9.cmake is included (before this file). Built with the
# Vulkan-Hpp headers; no Vulkan header is in its interface or qilin_gfx's.
if(TARGET PiratesD3d9Vulkan)
    add_library(qilin_d3d9_device STATIC ${PIRATES_ROOT}/recomp/runtime/gfx/d3d9_device.cpp)
    target_include_directories(qilin_d3d9_device PUBLIC ${PIRATES_ROOT}/recomp/runtime/gfx ${PIRATES_ROOT}/recomp/runtime/gfx/d3d9 PRIVATE ${PIRATES_ROOT}/recomp/runtime)
    target_link_libraries(qilin_d3d9_device PUBLIC qilin_gfx PRIVATE PiratesD3d9Vulkan qilin_volk qilin_warnings)
    # Vulkan is loaded once, by volk.
    target_compile_definitions(qilin_d3d9_device PRIVATE VULKAN_HPP_ENABLE_DYNAMIC_LOADER_TOOL=0 VK_NO_PROTOTYPES)
    if(TARGET PiratesLegacyShaders)
        add_executable(qilin_d3d9_device_tests ${PIRATES_ROOT}/recomp/runtime/gfx/d3d9_device_tests.cpp)
        target_include_directories(qilin_d3d9_device_tests PRIVATE ${PIRATES_ROOT}/recomp/runtime)
        target_link_libraries(qilin_d3d9_device_tests PRIVATE qilin_d3d9_device PiratesD3d9Programs PiratesLegacyShaders qilin_warnings)
        add_test(NAME qilin_d3d9_device_tests COMMAND qilin_d3d9_device_tests)
        set_tests_properties(qilin_d3d9_device_tests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120
                             ENVIRONMENT "QILIN_VK_VALIDATION=1;VK_LAYER_VALIDATE_SYNC=1")
    endif()
endif()
include(${PIRATES_ROOT}/tools/d3d9_replay/d3d9_replay.cmake)

# ---- Platform: the window, input and audio output, through SDL3 ----
# A system SDL3 (3.4 or later) is used if CMake finds one; otherwise a pinned
# release is fetched and built static, with only what the runtime uses.
# 3.4, not 3.2, as in the sisters: an older system SDL is passed over for the
# pinned release.
option(QILIN_SYSTEM_SDL "Use an installed SDL3 if there is one" ON)
if(QILIN_SYSTEM_SDL)
    find_package(SDL3 3.4 CONFIG QUIET COMPONENTS SDL3)
endif()
if(NOT TARGET SDL3::SDL3)
    include(FetchContent)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    # The runtime draws with its own Vulkan renderer; SDL's renderer (its
    # Vulkan, Direct3D, Metal or software driver) and file dialogs are the
    # downloads' launcher's.
    set(SDL_GPU OFF CACHE BOOL "" FORCE)
    set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
    set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)  # synthetic input: not needed
    if(QILIN_IOS)
        # Not used on iPadOS: OpenGL ES (no OpenGL anywhere), and HIDAPI,
        # whose Bluetooth controllers would need a Bluetooth permission;
        # controllers come through Apple's GameController.
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
        set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
    elseif(ANDROID)
        # The game draws with Vulkan. SDL's OpenGL ES renderer would need
        # libGLESv2 and libEGL in the link the phone makes of the game
        # (DeviceBuild.java), which the APK's kit doesn't carry.
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
    endif()
    FetchContent_Declare(SDL3
        URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.20/SDL3-3.4.20.tar.gz
        URL_HASH SHA256=f3bb06f55bed9557227a700af2ea62e49497ebdf58037732a731a5fb3ef8581f
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(SDL3)
    # SDL's Wayland protocol headers, made from its own XML, before the
    # system's: SDL adds them as a system folder, and zig's compiler (the
    # Linux download's) searches the system's /usr/include first, whose
    # older wayland-client-protocol.h lacks what SDL uses
    # (WL_KEYBOARD_KEY_STATE_REPEATED). SDL includes them in quotes, and
    # -iquote folders come before every -I and -isystem one (as Toy
    # Commander's CMakeLists.txt does).
    if(TARGET SDL3-static AND EXISTS "${sdl3_BINARY_DIR}/wayland-generated-protocols" AND NOT MSVC)
        target_compile_options(SDL3-static BEFORE PRIVATE "-iquote${sdl3_BINARY_DIR}/wayland-generated-protocols")
    endif()
endif()
add_library(qilin_platform STATIC ${PIRATES_ROOT}/host/src/thread_priority_desktop.cpp ${PIRATES_ROOT}/recomp/runtime/platform/window.cpp ${PIRATES_ROOT}/recomp/runtime/platform/input.cpp ${PIRATES_ROOT}/recomp/runtime/platform/settings.cpp
    ${PIRATES_ROOT}/recomp/runtime/platform/audio_out.cpp ${PIRATES_ROOT}/recomp/runtime/platform/earlier_saves.cpp ${PIRATES_ROOT}/recomp/runtime/platform/saves.cpp ${PIRATES_ROOT}/recomp/runtime/platform/text_size.cpp ${PIRATES_ROOT}/recomp/runtime/platform/mods.cpp ${PIRATES_ROOT}/recomp/runtime/platform/save_shelf.cpp ${PIRATES_ROOT}/recomp/runtime/platform/text_table.cpp ${PIRATES_ROOT}/recomp/runtime/platform/speech.cpp
    ${PIRATES_ROOT}/recomp/runtime/platform/game_input.cpp)
target_include_directories(qilin_platform PUBLIC ${PIRATES_ROOT}/recomp/runtime/platform PRIVATE ${PIRATES_ROOT}/recomp/runtime)
if (APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")  # window.cpp makes its Vulkan surface itself there
    target_include_directories(qilin_platform PRIVATE ${PIRATES_ROOT}/third_party/vulkan-headers/include)
endif()
target_link_libraries(qilin_platform PUBLIC SDL3::SDL3 qilin_file_store PRIVATE qilin_warnings)
if(ANDROID)
    target_link_libraries(qilin_platform PRIVATE android)  # power_saving.hpp's word on the heat
endif()
if(QILIN_IOS)
    # The iPad's side (ios.hpp): the data folder in Documents, the log, the
    # messages, the game's stack; the window's surface needs Vulkan's types.
    target_sources(qilin_platform PRIVATE ${PIRATES_ROOT}/recomp/runtime/platform/ios.cpp)
    target_link_libraries(qilin_platform PRIVATE qilin_volk)
endif()

# The game's sound goes out through audio_out.hpp (recomp/runtime/host/miles_output.cpp).
if(TARGET qilin_windows)
    target_link_libraries(qilin_windows PUBLIC qilin_platform)
endif()

# ---- The settings menu: Dear ImGui (MIT, vendored as ApbArcade--QilinRecomp has it) over the window ----
add_library(qilin_imgui STATIC
    ${PIRATES_ROOT}/third_party/imgui/imgui.cpp ${PIRATES_ROOT}/third_party/imgui/imgui_draw.cpp ${PIRATES_ROOT}/third_party/imgui/imgui_tables.cpp
    ${PIRATES_ROOT}/third_party/imgui/imgui_widgets.cpp ${PIRATES_ROOT}/third_party/imgui/backends/imgui_impl_sdl3.cpp
    ${PIRATES_ROOT}/third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(qilin_imgui PUBLIC ${PIRATES_ROOT}/third_party/imgui ${PIRATES_ROOT}/third_party/imgui/backends)
target_compile_definitions(qilin_imgui PUBLIC IMGUI_IMPL_VULKAN_USE_VOLK IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
target_link_libraries(qilin_imgui PUBLIC qilin_volk SDL3::SDL3)
if(MSVC)
    target_compile_options(qilin_imgui PRIVATE /W0)
else()
    target_compile_options(qilin_imgui PRIVATE -w)
endif()
add_library(qilin_ui STATIC ${PIRATES_ROOT}/recomp/runtime/ui/menu.cpp)
target_include_directories(qilin_ui PUBLIC ${PIRATES_ROOT}/recomp/runtime/ui PRIVATE ${PIRATES_ROOT}/recomp/runtime)
target_link_libraries(qilin_ui PUBLIC qilin_gfx qilin_platform qilin_imgui PRIVATE qilin_warnings)
# The game's window, input, sound output, saves and menu joined to the runtime (host/shell.hpp), for qilin_run and the kit.
if(TARGET qilin_windows)
    set(shell_host ${PIRATES_ROOT}/recomp/runtime/host)
    add_library(qilin_shell STATIC ${shell_host}/shell.cpp ${shell_host}/start_up.cpp ${shell_host}/data_folder.cpp
        ${shell_host}/input_script.cpp ${shell_host}/sound_output.cpp ${shell_host}/scripted_player.cpp
        ${shell_host}/questions.cpp ${shell_host}/text_field.cpp)
    target_include_directories(qilin_shell PUBLIC ${PIRATES_ROOT}/recomp/runtime)
    target_link_libraries(qilin_shell PUBLIC qilin_windows qilin_ui qilin_platform qilin_gfx qilin_host PRIVATE qilin_warnings)
    add_executable(qilin_shell_tests ${shell_host}/shell_tests.cpp)
    target_link_libraries(qilin_shell_tests PRIVATE qilin_shell qilin_warnings)
    add_test(NAME qilin_shell_tests COMMAND qilin_shell_tests)
    set_tests_properties(qilin_shell_tests PROPERTIES TIMEOUT 60)
endif()
target_compile_definitions(qilin_ui PRIVATE QILIN_VERSION="${PIRATES_SHELL_VERSION}")
# The menu on a test card, without the game: for trying the menu and the picture settings.
add_executable(qilin_menu_preview ${PIRATES_ROOT}/recomp/runtime/ui/menu_preview.cpp)
target_include_directories(qilin_menu_preview PRIVATE ${PIRATES_ROOT}/recomp/runtime)
target_link_libraries(qilin_menu_preview PRIVATE qilin_ui qilin_test_card qilin_warnings)
# Run for a few frames with the menu open, where there is a display and Vulkan (else skipped):
# in a hidden window, drawn and presented as a shown one, so a test run never
# puts a window on the desktop or takes the focus.
add_test(NAME qilin_menu_preview COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-data --frames 30 --open-menu --hidden)
# The window's surface replaced, and the new one lost again at once, twice: the next is asked for, and the run goes on.
add_test(NAME qilin_menu_preview_surfaces COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-surfaces --frames 30 --open-menu --hidden)
set_tests_properties(qilin_menu_preview_surfaces PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT QILIN_LOSE_SURFACES=2)
# Full screen there and back at every third frame, with the menu open and shut;
# the validation layer listens where it is installed.
add_test(NAME qilin_menu_preview_switch COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-switch --frames 240 --open-menu --hidden
         --press Escape,F1,Escape,F1)
set_tests_properties(qilin_menu_preview_switch PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 ENVIRONMENT "QILIN_SWITCH_WINDOW=3;QILIN_VK_VALIDATION=1;VK_LAYER_VALIDATE_SYNC=1")
# The window gone to a screen another graphics card drives: all is made again, as after a lost device.
add_test(NAME qilin_menu_preview_elsewhere COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-elsewhere --frames 40 --open-menu --hidden)
set_tests_properties(qilin_menu_preview_elsewhere PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 ENVIRONMENT QILIN_SURFACE_ELSEWHERE=1)
# A list opened with the keyboard: the menu's drawing grows while frames are on
# their way, which once lost the device.
add_test(NAME qilin_menu_preview_list COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-list --frames 60 --open-menu --hidden
         --size 800x600 --page 1 --press Down,Down,Down,Down,Return,Down,Down,Return)
# Fingers, as SDL's own events, on a phone's screen (2.625 pixels to a 160th of
# an inch): the first touch brings the controls up, then one steers and one
# holds A, a third the right trigger; the app left lets go of them all.
add_test(NAME qilin_touch_controls COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-touch --frames 40 --hidden --phone
         --size 2400x1080 --screen-scale 2.625
         --touch 5:1:0.5:0.5,8:1:up,10:1:0.12:0.75,12:1:0.2:0.75,14:2:0.89:0.905,16:3:0.94:0.45,24:0:leave)
set_tests_properties(qilin_touch_controls PROPERTIES PASS_REGULAR_EXPRESSION
                     "analog 255 0 0 0 0 0 0 255 sticks 32767 0 0 0.*pad at frame 25: connected 0 buttons 00 analog 0 0 0 0 0 0 0 0 sticks 0 0 0 0")
# The menu worked by one alone: opened by the cog, a list opened and an entry chosen, closed; and saved.
add_test(NAME qilin_touch_menu COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-touch-menu --frames 90 --hidden --phone
         --size 2400x1080 --screen-scale 2.625
         --touch 5:1:0.5:0.5,8:1:up,12:1:0.408:0.058,14:1:up,24:1:0.225:0.563,26:1:up,40:1:0.05:0.737,42:1:up,60:1:0.8367:0.0593,62:1:up)
set_tests_properties(qilin_touch_menu PROPERTIES PASS_REGULAR_EXPRESSION "controls on the screen: always.*the menu is shut")
# The picture itself, without controls on it (a desktop's touch screen): a tap on the bar beside it is nothing, one on it is a click there, a
# finger drawn along holds the button, and two at once are the right one.
add_test(NAME qilin_touch_picture COMMAND qilin_menu_preview --data-dir ${CMAKE_BINARY_DIR}/preview-touch-picture --frames 60 --hidden
         --size 2400x1080 --screen-scale 2.625
         --touch 5:1:0.02:0.5,6:1:up,10:1:0.5:0.5,11:1:up,30:1:0.5:0.5,31:1:0.6:0.5,33:1:up,50:1:0.5:0.5,50:2:0.6:0.5,51:1:up,51:2:up)
set_tests_properties(qilin_touch_picture PROPERTIES PASS_REGULAR_EXPRESSION
                     "button 512 down at 0.500 0.500.*button 512 up at 0.500 0.500.*button 512 down at 0.500 0.500.*button 512 up at 0.667 0.500.*button 513 down at 0.500 0.500.*button 513 up"
                     FAIL_REGULAR_EXPRESSION "game at frame [5-9]:")
set_tests_properties(qilin_menu_preview qilin_menu_preview_list qilin_touch_controls qilin_touch_menu qilin_touch_picture PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
# The menu's logic without a window: the controller shortcut and the frame-time figures (header-only).
# The settings menu in its languages: every text has its phrase (menu_text.hpp), and every page fits a
# computer's window and, drawn as a phone or tablet has it, theirs. No window and no graphics card.
if(NOT QILIN_IOS AND NOT ANDROID)
    add_executable(qilin_menu_text_test ${PIRATES_ROOT}/recomp/runtime/ui/menu_text_test.cpp)
    target_include_directories(qilin_menu_text_test PRIVATE ${PIRATES_ROOT}/recomp/runtime/ui)
    target_link_libraries(qilin_menu_text_test PRIVATE qilin_imgui qilin_warnings)
    add_test(NAME qilin_menu_text_test COMMAND qilin_menu_text_test ${PIRATES_ROOT}/recomp/runtime/ui ${PIRATES_ROOT}/recomp/runtime)
    foreach(test qilin_menu_layout_test qilin_menu_layout_phone_test)
        add_executable(${test} ${PIRATES_ROOT}/recomp/runtime/ui/menu_layout_test.cpp)
        target_include_directories(${test} PRIVATE ${PIRATES_ROOT}/recomp/runtime)
        target_compile_definitions(${test} PRIVATE QILIN_VERSION="${PIRATES_SHELL_VERSION}")
        target_link_libraries(${test} PRIVATE qilin_gfx qilin_platform qilin_imgui qilin_warnings)
        add_test(NAME ${test} COMMAND ${test})
    endforeach()
    target_compile_definitions(qilin_menu_layout_phone_test PRIVATE QILIN_MENU_HANDHELD=1)
    set_tests_properties(qilin_menu_text_test qilin_menu_layout_test qilin_menu_layout_phone_test PROPERTIES TIMEOUT 60)
endif()
add_executable(qilin_ui_logic_tests ${PIRATES_ROOT}/recomp/runtime/ui/ui_logic_tests.cpp)
target_include_directories(qilin_ui_logic_tests PRIVATE ${PIRATES_ROOT}/recomp/runtime/ui ${PIRATES_ROOT}/recomp/runtime/platform)
target_link_libraries(qilin_ui_logic_tests PRIVATE $<$<BOOL:${ANDROID}>:SDL3::SDL3> qilin_warnings)
add_test(NAME qilin_ui_logic_tests COMMAND qilin_ui_logic_tests)
add_executable(qilin_settings_tests ${PIRATES_ROOT}/recomp/runtime/platform/settings_tests.cpp)
target_include_directories(qilin_settings_tests PRIVATE ${PIRATES_ROOT}/recomp/runtime)
target_link_libraries(qilin_settings_tests PRIVATE qilin_platform qilin_warnings)
add_test(NAME qilin_settings_tests COMMAND qilin_settings_tests)
# What the game reads of the keys, the mouse, a controller and a finger: events made by hand.
add_executable(qilin_game_input_tests ${PIRATES_ROOT}/recomp/runtime/platform/game_input_tests.cpp)
target_link_libraries(qilin_game_input_tests PRIVATE qilin_platform qilin_warnings)
add_test(NAME qilin_game_input_tests COMMAND qilin_game_input_tests)
# The scripts a player double-clicks through the .bat files, parsed on every
# machine with PowerShell: a syntax error there is found here, not by a player.
find_program(QILIN_POWERSHELL NAMES pwsh powershell)
if(QILIN_POWERSHELL)
    add_test(NAME qilin_powershell_syntax_test COMMAND ${QILIN_POWERSHELL} -NoProfile -ExecutionPolicy Bypass
             -File ${PIRATES_ROOT}/tools/tests/powershell_syntax_test.ps1)
endif()
# The shell scripts (build-pirates.sh, the packaging) parsed by sh and bash.
if(Python3_Interpreter_FOUND)
    # The Android app without Gradle: its texts in every language, and, where a JDK and an SDK are, its Java and resources.
    add_test(NAME qilin_android_check COMMAND ${Python3_EXECUTABLE} ${PIRATES_ROOT}/tools/tests/android_check.py --sdl ${sdl3_SOURCE_DIR})
    set_tests_properties(qilin_android_check PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    add_test(NAME qilin_shell_syntax_test COMMAND ${Python3_EXECUTABLE} ${PIRATES_ROOT}/tools/tests/shell_syntax_test.py)
    set_tests_properties(qilin_shell_syntax_test PROPERTIES SKIP_RETURN_CODE 77)
    # The pinned files' downloads, against a server of the test's own: refused, wrong, gone.
    add_test(NAME qilin_fetch_file_test COMMAND ${Python3_EXECUTABLE} ${PIRATES_ROOT}/tools/tests/fetch_file_test.py --cmake ${CMAKE_COMMAND})
    set_tests_properties(qilin_fetch_file_test PROPERTIES TIMEOUT 300)
    # What RecompLauncher reads: the game with its files, its known build and its saves.
    add_test(NAME qilin_recomplauncher_json_test COMMAND ${Python3_EXECUTABLE} ${PIRATES_ROOT}/tools/tests/recomplauncher_json_test.py)
endif()
# The player's files replaced whole, rumble stopped, a fifth controller taking a
# freed port, the sound output through an outage (SDL's virtual controllers and
# dummy audio: no window, device or game files).
add_executable(qilin_platform_tests ${PIRATES_ROOT}/recomp/runtime/platform/platform_tests.cpp)
target_include_directories(qilin_platform_tests PRIVATE ${PIRATES_ROOT}/recomp/runtime)
target_link_libraries(qilin_platform_tests PRIVATE qilin_platform qilin_warnings)
add_test(NAME qilin_platform_tests COMMAND qilin_platform_tests)

# The downloads' launcher, `Play Pirates` (Windows: .exe; macOS: the
# app's program): Dear ImGui over SDL_Renderer, with the vendored Dear ImGui's
# SDL_Renderer backend (tools/player-kit/launcher/launcher.cmake).
qilin_launcher_program(IMGUI_DIR ${PIRATES_ROOT}/third_party/imgui LIBRARIES qilin_imgui qilin_volk SDL3::SDL3 Threads::Threads)
if(WIN32)
    # The launcher's icon for the game too, which the player's PC links
    # (the player kit's icon.o; QILIN_WINDOWS_RESOURCES is launcher.cmake's).
    if(QILIN_WINDOWS_RESOURCES)
        add_library(qilin_game_icon OBJECT ${PIRATES_ROOT}/tools/player-kit/game_icon.rc)
    elseif(QILIN_PLAYER_KIT)
        message(FATAL_ERROR "the player kit needs QILIN_WINDOWS_RESOURCES=ON (the game's icon)")
    endif()
endif()
# The downloads' archive and its parts (QILIN_PLAYER_KIT), once every library it merges is there.
option(QILIN_PLAYER_KIT "Build the player kit (tools/player-kit)" OFF)
if(QILIN_PLAYER_KIT)
    include(${PIRATES_ROOT}/tools/player-kit/kit.cmake)
endif()
