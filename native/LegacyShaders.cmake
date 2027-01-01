if(NOT PIRATES_BUILD_LEGACY_SHADERS)
    return()
endif()

function(pirates_shader_dependencies)
    include(FetchContent)
    set(BUILD_SHARED_LIBS OFF)
    set(SPIRV_SKIP_EXECUTABLES ON)
    set(SPIRV_SKIP_TESTS ON)
    set(SPIRV_WERROR OFF)
    set(SPIRV_TOOLS_BUILD_STATIC ON)
    set(ENABLE_GLSLANG_BINARIES OFF)
    set(ENABLE_HLSL OFF)
    set(ENABLE_OPT OFF)
    set(GLSLANG_TESTS OFF)
    set(GLSLANG_ENABLE_INSTALL OFF)

    # These SPIRV-Tools and Headers revisions are glslang 15.1.0's known-good pair.
    FetchContent_Declare(pirates_spirv_headers
        SYSTEM
        URL https://codeload.github.com/KhronosGroup/SPIRV-Headers/tar.gz/3f17b2af6784bfa2c5aa5dbb8e0e74a607dd8b3b
        URL_HASH SHA256=2301e11e5c77213258d6863bf4e6c607a8c6431fa8336e98ac6a2131bd6284f8
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_Declare(pirates_spirv_tools
        SYSTEM
        URL https://codeload.github.com/KhronosGroup/SPIRV-Tools/tar.gz/4d2f0b40bfe290dea6c6904dafdf7fd8328ba346
        URL_HASH SHA256=41481a45441d92b2404aa06bdecbb0302f22636335be4e19023632c83fa89aa1
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_Declare(pirates_glslang
        SYSTEM
        URL https://codeload.github.com/KhronosGroup/glslang/tar.gz/refs/tags/15.1.0
        URL_HASH SHA256=4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(pirates_spirv_headers)
    set(SPIRV-Headers_SOURCE_DIR "${pirates_spirv_headers_SOURCE_DIR}")
    FetchContent_MakeAvailable(pirates_spirv_tools pirates_glslang)
    set_property(DIRECTORY "${pirates_spirv_tools_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
    set_property(DIRECTORY "${pirates_glslang_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
endfunction()
pirates_shader_dependencies()

add_library(PiratesLegacyShaders STATIC legacy_shader.cpp legacy_d3d_shader.cpp fixed_function_shader.cpp)
target_compile_features(PiratesLegacyShaders PUBLIC cxx_std_23)
set_target_properties(PiratesLegacyShaders PROPERTIES CXX_EXTENSIONS OFF)
target_include_directories(PiratesLegacyShaders PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(PiratesLegacyShaders PUBLIC nlohmann_json::nlohmann_json
    PRIVATE glslang::SPIRV glslang::glslang glslang::glslang-default-resource-limits SPIRV-Tools-static)

add_executable(PiratesShaderTranslate shader_translate_main.cpp)
target_link_libraries(PiratesShaderTranslate PRIVATE PiratesLegacyShaders nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(PiratesShaderTranslate PRIVATE -municode)
endif()

# The GLSL reference for the program tests. The programs themselves are recomp/runtime/gfx/d3d9/d3d9.cmake.
add_library(PiratesD3d9GlslPrograms STATIC d3d9_program_source.cpp)
target_link_libraries(PiratesD3d9GlslPrograms PUBLIC PiratesD3d9Programs PiratesLegacyShaders)
set_target_properties(PiratesD3d9GlslPrograms PROPERTIES CXX_EXTENSIONS OFF)
pirates_strict_warnings(PiratesD3d9GlslPrograms)

add_library(PiratesVulkanLegacyShaders STATIC vulkan_legacy_shader.cpp)
target_link_libraries(PiratesVulkanLegacyShaders PUBLIC PiratesVulkanHost PiratesLegacyShaders)

set_target_properties(PiratesShaderTranslate PiratesVulkanLegacyShaders PROPERTIES CXX_EXTENSIONS OFF)
pirates_strict_warnings(PiratesLegacyShaders PiratesShaderTranslate PiratesVulkanLegacyShaders)

if(BUILD_TESTING)
    add_executable(PiratesFixedFunctionStateTests ../tests/fixed_function_state_tests.cpp)
    target_link_libraries(PiratesFixedFunctionStateTests PRIVATE PiratesLegacyShaders)
    set_target_properties(PiratesFixedFunctionStateTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesFixedFunctionStateTests)
    add_test(NAME pirates-fixed-function-state COMMAND PiratesFixedFunctionStateTests)
    set_tests_properties(pirates-fixed-function-state PROPERTIES TIMEOUT 30)

    add_executable(PiratesD3d9ProgramTests ../tests/d3d9_program_tests.cpp)
    target_link_libraries(PiratesD3d9ProgramTests PRIVATE PiratesD3d9GlslPrograms PiratesD3d9State)
    set_target_properties(PiratesD3d9ProgramTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesD3d9ProgramTests)
    add_test(NAME pirates-d3d9-programs COMMAND PiratesD3d9ProgramTests)
    set_tests_properties(pirates-d3d9-programs PROPERTIES TIMEOUT 60)
    if(PIRATES_ENABLE_GPU_TEST)
        target_link_libraries(PiratesD3d9ProgramTests PRIVATE PiratesVulkanHost)
        target_compile_definitions(PiratesD3d9ProgramTests PRIVATE PIRATES_TEST_GPU)
        add_test(NAME pirates-d3d9-programs-gpu COMMAND PiratesD3d9ProgramTests --gpu)
        set_tests_properties(pirates-d3d9-programs-gpu PROPERTIES LABELS gpu TIMEOUT 60)
    endif()

    set(legacy_shader_test "${CMAKE_CURRENT_SOURCE_DIR}/../tests/legacy_shader_test.py")
    add_test(NAME pirates-legacy-shaders COMMAND Python3::Interpreter -B
        "${legacy_shader_test}" $<TARGET_FILE:PiratesShaderTranslate> --suite basic)
    foreach(suite IN ITEMS sampling math)
        add_test(NAME pirates-legacy-shaders-${suite} COMMAND Python3::Interpreter -B
            "${legacy_shader_test}" $<TARGET_FILE:PiratesShaderTranslate> --suite ${suite})
    endforeach()
    set_tests_properties(pirates-legacy-shaders pirates-legacy-shaders-sampling
        pirates-legacy-shaders-math PROPERTIES TIMEOUT 120)
    if(PIRATES_ENABLE_GPU_TEST)
        add_executable(PiratesD3d9VulkanRendererTests ../tests/d3d9_vulkan_renderer_tests.cpp)
        target_link_libraries(PiratesD3d9VulkanRendererTests PRIVATE PiratesVulkanHost PiratesLegacyShaders)
        set_target_properties(PiratesD3d9VulkanRendererTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesD3d9VulkanRendererTests)
        add_test(NAME pirates-d3d9-vulkan-renderer COMMAND PiratesD3d9VulkanRendererTests)
        set_tests_properties(pirates-d3d9-vulkan-renderer PROPERTIES LABELS gpu TIMEOUT 60)
        add_executable(PiratesLegacyShaderGpu ../tests/legacy_shader_gpu.cpp)
        target_link_libraries(PiratesLegacyShaderGpu PRIVATE PiratesVulkanLegacyShaders)
        set_target_properties(PiratesLegacyShaderGpu PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesLegacyShaderGpu)
        add_test(NAME pirates-legacy-shader-gpu COMMAND PiratesLegacyShaderGpu)
        # The validated pipeline and readback matrix can take over a minute under concurrent compilation.
        set_tests_properties(pirates-legacy-shader-gpu PROPERTIES LABELS gpu RUN_SERIAL TRUE TIMEOUT 120)
    endif()
endif()
