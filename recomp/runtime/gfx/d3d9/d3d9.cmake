# The game's Direct3D 9: the COM front end, its state, and the Vulkan 1.3
# renderer. One implementation for the runtime (host/d3d9_*.cpp) and for
# native/'s diagnostic. No Windows or DirectX headers, no std::format; Vulkan
# through Vulkan-Hpp's RAII classes, which are given volk's loader
# (gfx/d3d9_device.cpp). The programs are
# written as SPIR-V, without a shader compiler.
include_guard(GLOBAL)
pirates_vulkan_headers()
set(pirates_d3d9_dir ${CMAKE_CURRENT_LIST_DIR})
function(pirates_d3d9_library target)
    list(TRANSFORM ARGN PREPEND ${pirates_d3d9_dir}/)
    add_library(${target} STATIC ${ARGN})
    target_include_directories(${target} PUBLIC ${pirates_d3d9_dir} PRIVATE ${pirates_d3d9_dir}/../..)
    target_link_libraries(${target} PRIVATE qilin_warnings)
endfunction()
pirates_d3d9_library(PiratesD3d9State d3d9_state.cpp d3d9_formats.cpp d3d9_caps.cpp d3d9_picture_renderer.cpp)
pirates_d3d9_library(PiratesD3d9Guest d3d9_methods.cpp d3d9_guest.cpp d3d9_guest_objects.cpp d3d9_guest_resources.cpp
    d3d9_guest_device.cpp d3d9_record.cpp)
target_link_libraries(PiratesD3d9Guest PUBLIC PiratesD3d9State)
add_library(qilin_spirv STATIC ${pirates_d3d9_dir}/../spirv.cpp)
target_include_directories(qilin_spirv PUBLIC ${pirates_d3d9_dir}/..)
target_link_libraries(qilin_spirv PRIVATE qilin_warnings)
pirates_d3d9_library(PiratesD3d9Programs d3d9_programs.cpp d3d9_program_spirv.cpp d3d9_shader.cpp d3d9_code.cpp
    d3d9_scene_effects.cpp)
target_link_libraries(PiratesD3d9Programs PUBLIC PiratesD3d9State qilin_spirv)
target_link_libraries(PiratesD3d9Guest PUBLIC PiratesD3d9Programs)
pirates_d3d9_library(PiratesD3d9Vulkan d3d9_vulkan_renderer.cpp)
target_compile_definitions(PiratesD3d9Vulkan PUBLIC VULKAN_HPP_NO_CONSTRUCTORS)
if(APPLE)
    # Its names of values want std::format, which macOS has from 13.3: an error's message gives the number instead.
    target_compile_definitions(PiratesD3d9Vulkan PUBLIC VULKAN_HPP_NO_TO_STRING)
endif()
target_link_libraries(PiratesD3d9Vulkan PUBLIC Vulkan::Headers)
