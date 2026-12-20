cmake_minimum_required(VERSION 3.25)
project(PiratesCompatibility VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "Build for Windows x86 (with Visual Studio, pass -A Win32).")
endif()

find_package(VulkanHeaders CONFIG QUIET)
if(NOT TARGET Vulkan::Headers)
    include(FetchContent)
    set(VULKAN_HEADERS_ENABLE_MODULE OFF)
    FetchContent_Declare(vulkan_headers
        GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
        GIT_TAG 1d9bcc9af77d93ba355b15994b9f82a130e9df3a
    )
    FetchContent_MakeAvailable(vulkan_headers)
endif()

add_executable(PiratesLauncher WIN32
    src/main.cpp src/platform.cpp src/vulkan.cpp src/display.cpp
    src/dxvk.cpp src/fsr.cpp src/steam.cpp src/graphics.cpp src/graphics.rc
)
target_compile_features(PiratesLauncher PRIVATE cxx_std_23)
target_compile_definitions(PiratesLauncher PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(PiratesLauncher PRIVATE Vulkan::Headers user32 gdi32 shell32 ole32 uuid advapi32)
if(MSVC)
    set_property(TARGET PiratesLauncher PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(PiratesLauncher PRIVATE /W4 /permissive- /utf-8)
endif()

install(TARGETS PiratesLauncher RUNTIME DESTINATION . COMPONENT Launcher)
install(FILES README.md DESTINATION . COMPONENT Launcher)
install(PROGRAMS linux/run-pirates.sh DESTINATION linux COMPONENT Launcher)
