cmake_minimum_required(VERSION 3.25)
project(PiratesCompatibility VERSION 0.1.0 LANGUAGES CXX)

option(PIRATES_REQUIRE_LINUX_X64 "Require the Linux preset to target x86-64" OFF)
if(PIRATES_REQUIRE_LINUX_X64 AND
    (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR
     NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$"))
    message(FATAL_ERROR "The linux-x64 preset requires a Linux x86-64 toolchain.")
endif()

if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(PIRATES_NATIVE_BUILD OFF)
elseif(CMAKE_SIZEOF_VOID_P EQUAL 8 AND (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    set(PIRATES_NATIVE_BUILD ON)
else()
    message(FATAL_ERROR "Use Windows x86 for the launcher or 64-bit Windows or Linux for the native build.")
endif()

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

if(PIRATES_NATIVE_BUILD)
    include(CTest)
    add_subdirectory(native)
    return()
endif()

add_executable(PiratesLauncher WIN32
    src/main.cpp src/platform.cpp src/vulkan.cpp src/display.cpp
    src/dxvk.cpp src/fsr.cpp src/steam.cpp src/graphics.cpp src/graphics.rc
)
target_compile_features(PiratesLauncher PRIVATE cxx_std_23)
set_property(TARGET PiratesLauncher PROPERTY COMPILE_WARNING_AS_ERROR ON)
target_compile_definitions(PiratesLauncher PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(PiratesLauncher PRIVATE Vulkan::Headers user32 gdi32 shell32 ole32 uuid advapi32)
if(MSVC)
    set_property(TARGET PiratesLauncher PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(PiratesLauncher PRIVATE /W4 /permissive- /utf-8)
endif()

install(TARGETS PiratesLauncher RUNTIME DESTINATION . COMPONENT Launcher)
install(FILES README.md DESTINATION . COMPONENT Launcher)
install(FILES native/README.md DESTINATION native COMPONENT Launcher)
install(PROGRAMS linux/run-pirates.sh DESTINATION linux COMPONENT Launcher)
