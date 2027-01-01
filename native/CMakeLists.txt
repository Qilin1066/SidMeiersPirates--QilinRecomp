function(pirates_strict_warnings)
    foreach(target IN LISTS ARGN)
        set_target_properties(${target} PROPERTIES COMPILE_WARNING_AS_ERROR ON)
        if(MSVC)
            target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
        elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        endif()
    endforeach()
endfunction()

add_executable(PiratesVulkanSmoke vulkan_smoke.cpp)
target_compile_features(PiratesVulkanSmoke PRIVATE cxx_std_23)
set_target_properties(PiratesVulkanSmoke PROPERTIES CXX_EXTENSIONS OFF)
add_library(PiratesVulkanHost STATIC vulkan_device.cpp vulkan_wsi.cpp vulkan_replay_capture.cpp vulkan_histogram.cpp
    vulkan_geometry_staging.cpp vulkan_graphics_pipeline_cache.cpp vulkan_sampler_cache.cpp vulkan_display_overlay.cpp
    vulkan_surface_store.cpp d3d9_headless.cpp)
target_compile_features(PiratesVulkanHost PUBLIC cxx_std_23)
set_target_properties(PiratesVulkanHost PROPERTIES CXX_EXTENSIONS OFF)
target_include_directories(PiratesVulkanHost PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(PiratesVulkanHost PUBLIC VULKAN_HPP_NO_CONSTRUCTORS)
target_link_libraries(PiratesVulkanHost PUBLIC Vulkan::Headers PiratesD3d9Vulkan PRIVATE ${CMAKE_DL_LIBS})
target_link_libraries(PiratesVulkanSmoke PRIVATE PiratesVulkanHost)
if(MINGW)
    target_link_options(PiratesVulkanSmoke PRIVATE -municode)
endif()

pirates_strict_warnings(PiratesVulkanSmoke PiratesVulkanHost)

add_library(PiratesX86LiftRuntime STATIC x86_lift_runtime.cpp x86_call_abi.cpp x86_x87.cpp)
target_compile_features(PiratesX86LiftRuntime PUBLIC cxx_std_23)
target_include_directories(PiratesX86LiftRuntime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(PiratesX86LiftRuntime PROPERTIES CXX_EXTENSIONS OFF)
pirates_strict_warnings(PiratesX86LiftRuntime)

add_library(PiratesGuestHeap OBJECT guest_heap.cpp)
target_compile_features(PiratesGuestHeap PUBLIC cxx_std_23)
target_include_directories(PiratesGuestHeap PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
set_target_properties(PiratesGuestHeap PROPERTIES CXX_EXTENSIONS OFF)
pirates_strict_warnings(PiratesGuestHeap)

add_library(PiratesPcm OBJECT pcm_ring.cpp)
target_compile_features(PiratesPcm PUBLIC cxx_std_23)
target_include_directories(PiratesPcm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(PiratesPcm PROPERTIES CXX_EXTENSIONS OFF)
pirates_strict_warnings(PiratesPcm)


option(PIRATES_ENABLE_GPU_TEST "Run the Vulkan smoke test through CTest" OFF)
option(PIRATES_ENABLE_VALIDATION_TEST "Run GPU tests with Khronos Vulkan and synchronization validation" OFF)
set(PIRATES_FSR_SDK_ROOT "" CACHE PATH "Optional AMD FSR SDK v2.4.0 Kits/FidelityFX directory")
set(PIRATES_FSR_LOADER_DLL "" CACHE FILEPATH "AMD Vulkan loader DLL for the optional FSR GPU test")
if(PIRATES_FSR_SDK_ROOT)
    if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "The optional AMD FSR Vulkan adapter requires Windows x64")
    endif()
    if(NOT EXISTS "${PIRATES_FSR_SDK_ROOT}/api/include/vk/ffx_api_vk.h" OR
       NOT EXISTS "${PIRATES_FSR_SDK_ROOT}/upscalers/include/ffx_upscale.h")
        message(FATAL_ERROR "PIRATES_FSR_SDK_ROOT must point to the AMD FSR SDK v2.4.0 Kits/FidelityFX directory")
    endif()
    add_library(PiratesVulkanFsr3 STATIC vulkan_fsr3.cpp)
    target_compile_features(PiratesVulkanFsr3 PUBLIC cxx_std_23)
    target_include_directories(PiratesVulkanFsr3 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(PiratesVulkanFsr3 SYSTEM PRIVATE "${PIRATES_FSR_SDK_ROOT}")
    target_link_libraries(PiratesVulkanFsr3 PUBLIC Vulkan::Headers)
    set_target_properties(PiratesVulkanFsr3 PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesVulkanFsr3)
    if(BUILD_TESTING AND PIRATES_ENABLE_GPU_TEST AND PIRATES_FSR_LOADER_DLL)
        if(NOT IS_ABSOLUTE "${PIRATES_FSR_LOADER_DLL}" OR NOT EXISTS "${PIRATES_FSR_LOADER_DLL}")
            message(FATAL_ERROR "PIRATES_FSR_LOADER_DLL must name an existing absolute path")
        endif()
        add_executable(PiratesVulkanFsr3Tests ../tests/vulkan_fsr3_tests.cpp)
        target_link_libraries(PiratesVulkanFsr3Tests PRIVATE PiratesVulkanFsr3 PiratesVulkanHost)
        set_target_properties(PiratesVulkanFsr3Tests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanFsr3Tests)
        add_test(NAME pirates-vulkan-fsr3 COMMAND PiratesVulkanFsr3Tests "${PIRATES_FSR_LOADER_DLL}")
        set_tests_properties(pirates-vulkan-fsr3 PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        add_test(NAME pirates-vulkan-fsr3-feature-gate COMMAND PiratesVulkanFsr3Tests --check-feature-gate)
        set_tests_properties(pirates-vulkan-fsr3-feature-gate PROPERTIES LABELS gpu TIMEOUT 30)
    endif()
endif()

include(Fsr3Source.cmake)
if(TARGET PiratesFsr3Stock)
    add_library(PiratesVulkanFsr3Source STATIC vulkan_fsr3_source.cpp)
    target_link_libraries(PiratesVulkanFsr3Source PUBLIC PiratesVulkanHost PRIVATE PiratesFsr3Stock)
    set_target_properties(PiratesVulkanFsr3Source PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesVulkanFsr3Source)
    if(BUILD_TESTING AND PIRATES_ENABLE_GPU_TEST)
        add_executable(PiratesVulkanFsr3SourceUpscaleTests ../tests/vulkan_fsr3_tests.cpp)
        target_link_libraries(PiratesVulkanFsr3SourceUpscaleTests PRIVATE PiratesVulkanFsr3Source)
        target_compile_definitions(PiratesVulkanFsr3SourceUpscaleTests PRIVATE PIRATES_TEST_SOURCE_FSR3)
        set_target_properties(PiratesVulkanFsr3SourceUpscaleTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanFsr3SourceUpscaleTests)
        add_test(NAME pirates-vulkan-fsr3-source-upscale COMMAND PiratesVulkanFsr3SourceUpscaleTests)
        set_tests_properties(pirates-vulkan-fsr3-source-upscale PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
    endif()
endif()

set(recomp_launcher "${CMAKE_CURRENT_SOURCE_DIR}/../tools/recomp_launcher.py")
install(PROGRAMS "${recomp_launcher}" DESTINATION . COMPONENT RecompLauncher)
if(BUILD_TESTING)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    add_test(NAME pirates-fsr3-embed COMMAND Python3::Interpreter -B
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/fsr3_embed_test.py")
    set_tests_properties(pirates-fsr3-embed PROPERTIES TIMEOUT 30)
    add_test(NAME pirates-fsr3-spirv-tools COMMAND Python3::Interpreter -B
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/fsr3_spirv_test.py")
    set_tests_properties(pirates-fsr3-spirv-tools PROPERTIES TIMEOUT 30)

    add_test(NAME pirates-recomp-launcher COMMAND Python3::Interpreter -B
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/recomp_launcher_test.py" "${recomp_launcher}")
    # The launcher fixture exercises the CLI in many independent Python processes.
    set_tests_properties(pirates-recomp-launcher PROPERTIES TIMEOUT 120)

    add_executable(PiratesGuestHeapTests ../tests/guest_heap_tests.cpp)
    target_link_libraries(PiratesGuestHeapTests PRIVATE PiratesGuestHeap)
    set_target_properties(PiratesGuestHeapTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesGuestHeapTests)
    add_test(NAME pirates-guest-heap COMMAND PiratesGuestHeapTests)
    set_tests_properties(pirates-guest-heap PROPERTIES TIMEOUT 30)

    add_executable(PiratesFsr3TemporalInputsTests ../tests/fsr3_temporal_inputs_tests.cpp)
    target_compile_features(PiratesFsr3TemporalInputsTests PRIVATE cxx_std_23)
    target_include_directories(PiratesFsr3TemporalInputsTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    set_target_properties(PiratesFsr3TemporalInputsTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesFsr3TemporalInputsTests)
    add_test(NAME pirates-fsr3-temporal-inputs COMMAND PiratesFsr3TemporalInputsTests)
    set_tests_properties(pirates-fsr3-temporal-inputs PROPERTIES TIMEOUT 30)

    set(vulkan_capture_cli_test "${CMAKE_CURRENT_SOURCE_DIR}/../tests/vulkan_capture_cli_test.py")
    add_test(NAME pirates-vulkan-capture-cli COMMAND Python3::Interpreter -B
        "${vulkan_capture_cli_test}" $<TARGET_FILE:PiratesVulkanSmoke>)
    set_tests_properties(pirates-vulkan-capture-cli PROPERTIES TIMEOUT 30)

    add_executable(PiratesVulkanWsiTests ../tests/vulkan_wsi_tests.cpp)
    target_link_libraries(PiratesVulkanWsiTests PRIVATE PiratesVulkanHost)
    set_target_properties(PiratesVulkanWsiTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesVulkanWsiTests)
    add_test(NAME pirates-vulkan-wsi COMMAND PiratesVulkanWsiTests)
    set_tests_properties(pirates-vulkan-wsi PROPERTIES TIMEOUT 30)

    add_executable(PiratesX86LiftRuntimeTests ../tests/x86_lift_runtime_tests.cpp)
    target_link_libraries(PiratesX86LiftRuntimeTests PRIVATE PiratesX86LiftRuntime)
    pirates_strict_warnings(PiratesX86LiftRuntimeTests)
    add_test(NAME pirates-x86-lift-runtime COMMAND PiratesX86LiftRuntimeTests)

    add_executable(PiratesPcmTests ../tests/pcm_ring_tests.cpp)
    target_link_libraries(PiratesPcmTests PRIVATE PiratesPcm)
    set_target_properties(PiratesPcmTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesPcmTests)
    add_test(NAME pirates-pcm-resampling COMMAND PiratesPcmTests)
    set_tests_properties(pirates-pcm-resampling PROPERTIES TIMEOUT 30)

    foreach(suite IN ITEMS State Caps)
        if(suite STREQUAL "State" OR WIN32)
            string(TOLOWER ${suite} name)
            add_executable(PiratesD3d9${suite}Tests ../tests/d3d9_${name}_tests.cpp)
            target_compile_definitions(PiratesD3d9${suite}Tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
            target_link_libraries(PiratesD3d9${suite}Tests PRIVATE PiratesD3d9State)
            set_target_properties(PiratesD3d9${suite}Tests PROPERTIES CXX_EXTENSIONS OFF)
            pirates_strict_warnings(PiratesD3d9${suite}Tests)
            add_test(NAME pirates-d3d9-${name} COMMAND PiratesD3d9${suite}Tests)
            set_tests_properties(pirates-d3d9-${name} PROPERTIES TIMEOUT 30)
        endif()
    endforeach()

    add_executable(PiratesWasapiStreamRecoveryTests ../tests/wasapi_stream_recovery_tests.cpp)
    target_compile_features(PiratesWasapiStreamRecoveryTests PRIVATE cxx_std_23)
    target_include_directories(PiratesWasapiStreamRecoveryTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(PiratesWasapiStreamRecoveryTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesWasapiStreamRecoveryTests)
    add_test(NAME pirates-wasapi-recovery COMMAND PiratesWasapiStreamRecoveryTests)
    set_tests_properties(pirates-wasapi-recovery PROPERTIES TIMEOUT 30)

    if(WIN32)
        add_test(NAME pirates-cursor-confinement-witness COMMAND Python3::Interpreter -B -OO
            "${CMAKE_CURRENT_SOURCE_DIR}/../tools/watch_cursor_confinement.py" --self-test)
        set_tests_properties(pirates-cursor-confinement-witness PROPERTIES TIMEOUT 15)

        option(PIRATES_ENABLE_WASAPI_HARDWARE_TEST "Run the silent WASAPI default endpoint probe through CTest" OFF)
        if(PIRATES_ENABLE_WASAPI_HARDWARE_TEST)
            add_executable(PiratesWasapiHardwareProbe ../tests/wasapi_hardware_probe.cpp
                ../tests/wasapi_handoff_watch.cpp wasapi_output.cpp)
            target_compile_features(PiratesWasapiHardwareProbe PRIVATE cxx_std_23)
            target_compile_definitions(PiratesWasapiHardwareProbe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
            target_link_libraries(PiratesWasapiHardwareProbe PRIVATE PiratesPcm ole32 uuid)
            set_target_properties(PiratesWasapiHardwareProbe PROPERTIES CXX_EXTENSIONS OFF)
            pirates_strict_warnings(PiratesWasapiHardwareProbe)
            add_test(NAME pirates-wasapi-hardware COMMAND PiratesWasapiHardwareProbe)
            set_tests_properties(pirates-wasapi-hardware PROPERTIES
                LABELS "audio;hardware" RUN_SERIAL TRUE TIMEOUT 30 SKIP_RETURN_CODE 77)
            add_test(NAME pirates-wasapi-handoff-control COMMAND PiratesWasapiHardwareProbe --handoff-self-test)
            set_tests_properties(pirates-wasapi-handoff-control PROPERTIES LABELS "audio;diagnostic" TIMEOUT 30)
        endif()
    endif()

    add_executable(PiratesVulkanReplayCaptureTests ../tests/vulkan_replay_capture_tests.cpp)
    target_link_libraries(PiratesVulkanReplayCaptureTests PRIVATE PiratesVulkanHost)
    set_target_properties(PiratesVulkanReplayCaptureTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesVulkanReplayCaptureTests)
    set(PIRATES_FSR_REACTIVE_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 autogen_reactive SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_LUMA_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 optical-flow luma SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_PYRAMID_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 optical-flow pyramid SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_HISTOGRAM_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 scene-change histogram SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_DIVERGENCE_SPIRV "" CACHE FILEPATH "Validated FSR 3.1.6 portable scene-change divergence SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_FLOW_V5_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 optical-flow V5 SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_FILTER_V5_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 optical-flow V5 filter SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_SCALE_V5_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 optical-flow V5 scale SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_SETUP_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 frame-interpolation setup SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_RECONSTRUCT_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 frame-interpolation reconstruction SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_PREVIOUS_DEPTH_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 half-motion depth reprojection SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_VECTORS_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 game-motion-vector field SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_PYRAMID_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 game-vector inpainting pyramid SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_FLOW_VECTORS_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 optical-flow vector field SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_DISOCCLUSION_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 frame-interpolation disocclusion mask SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 main frame-interpolation SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 output color inpainting pyramid SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV "" CACHE FILEPATH "Validated source-built FSR 3.1.6 final frame-interpolation inpainting and HUD composition SPIR-V")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_PORTABLE_SPIRV "" CACHE FILEPATH "Validated FSR 3.1.6 final inpainting SPIR-V with rectangular mip bounds and zero-weight handling")
    set(PIRATES_FSR_FRAMEGEN_INTERPOLATION_COARSE_SPIRV "" CACHE FILEPATH "Validated project-authored portable FSR coarse color reduction SPIR-V")
    if(PIRATES_ENABLE_GPU_TEST AND (PIRATES_FSR_REACTIVE_SPIRV OR PIRATES_FSR_FRAMEGEN_LUMA_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_PYRAMID_SPIRV OR PIRATES_FSR_FRAMEGEN_HISTOGRAM_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_DIVERGENCE_SPIRV OR PIRATES_FSR_FRAMEGEN_FLOW_V5_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_FILTER_V5_SPIRV OR PIRATES_FSR_FRAMEGEN_SCALE_V5_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_SETUP_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_RECONSTRUCT_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_PREVIOUS_DEPTH_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_VECTORS_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_PYRAMID_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_FLOW_VECTORS_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_DISOCCLUSION_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV OR
                                    PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_PORTABLE_SPIRV))
        foreach(shader_path IN ITEMS PIRATES_FSR_REACTIVE_SPIRV PIRATES_FSR_FRAMEGEN_LUMA_SPIRV
                                     PIRATES_FSR_FRAMEGEN_PYRAMID_SPIRV PIRATES_FSR_FRAMEGEN_HISTOGRAM_SPIRV
                                     PIRATES_FSR_FRAMEGEN_DIVERGENCE_SPIRV PIRATES_FSR_FRAMEGEN_FLOW_V5_SPIRV
                                     PIRATES_FSR_FRAMEGEN_FILTER_V5_SPIRV PIRATES_FSR_FRAMEGEN_SCALE_V5_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_SETUP_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_RECONSTRUCT_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_PREVIOUS_DEPTH_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_VECTORS_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_PYRAMID_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_FLOW_VECTORS_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_DISOCCLUSION_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_PORTABLE_SPIRV
                                     PIRATES_FSR_FRAMEGEN_INTERPOLATION_COARSE_SPIRV)
            if(${shader_path} AND (NOT IS_ABSOLUTE "${${shader_path}}" OR NOT EXISTS "${${shader_path}}"))
                message(FATAL_ERROR "${shader_path} must name an existing absolute path")
            endif()
        endforeach()
        add_executable(PiratesVulkanFsr3SourceTests ../tests/vulkan_fsr3_source_tests.cpp)
        target_link_libraries(PiratesVulkanFsr3SourceTests PRIVATE PiratesVulkanHost)
        set_target_properties(PiratesVulkanFsr3SourceTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanFsr3SourceTests)
        if(PIRATES_FSR_REACTIVE_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-reactive
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_REACTIVE_SPIRV}")
            set_tests_properties(pirates-vulkan-fsr3-source-reactive PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_LUMA_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-luma
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_LUMA_SPIRV}" --framegen-luma)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-luma PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_PYRAMID_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-pyramid
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_PYRAMID_SPIRV}" --framegen-pyramid)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-pyramid PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_HISTOGRAM_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-histogram
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_HISTOGRAM_SPIRV}" --framegen-histogram)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-histogram PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_DIVERGENCE_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-divergence
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_DIVERGENCE_SPIRV}" --framegen-divergence)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-divergence PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_FLOW_V5_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-flow-v5
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_FLOW_V5_SPIRV}" --framegen-flow-v5)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-flow-v5 PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_FILTER_V5_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-filter-v5
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_FILTER_V5_SPIRV}" --framegen-filter-v5)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-filter-v5 PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_SCALE_V5_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-scale-v5
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_SCALE_V5_SPIRV}" --framegen-scale-v5)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-scale-v5 PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_SETUP_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-setup
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_SETUP_SPIRV}" --framegen-interpolation-setup)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-setup
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_RECONSTRUCT_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-reconstruct
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_RECONSTRUCT_SPIRV}" --framegen-interpolation-reconstruct)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-reconstruct
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_PREVIOUS_DEPTH_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-previous-depth
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_PREVIOUS_DEPTH_SPIRV}" --framegen-interpolation-previous-depth)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-previous-depth
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_VECTORS_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-game-vectors
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_VECTORS_SPIRV}" --framegen-interpolation-game-vectors)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-game-vectors
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_PYRAMID_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-game-pyramid
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_GAME_PYRAMID_SPIRV}" --framegen-interpolation-game-pyramid)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-game-pyramid
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_FLOW_VECTORS_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-flow-vectors
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_FLOW_VECTORS_SPIRV}" --framegen-interpolation-flow-vectors)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-flow-vectors
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_DISOCCLUSION_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-disocclusion
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_DISOCCLUSION_SPIRV}" --framegen-interpolation-disocclusion)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-disocclusion
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-main
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV}" --framegen-interpolation-main)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-main
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-output-pyramid
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV}" --framegen-interpolation-output-pyramid)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-output-pyramid
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-final
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV}" --framegen-interpolation-final)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-final
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_PORTABLE_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-final-portable
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_PORTABLE_SPIRV}" --framegen-interpolation-final)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-final-portable-aspect
                COMMAND PiratesVulkanFsr3SourceTests "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_PORTABLE_SPIRV}" --framegen-interpolation-aspect-final)
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-final-portable
                                 pirates-vulkan-fsr3-source-framegen-interpolation-final-portable-aspect
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
        if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV AND
           PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV AND
           PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV)
            add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-chain
                COMMAND PiratesVulkanFsr3SourceTests --framegen-interpolation-chain
                    "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV}"
                    "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV}"
                    "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV}")
            set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-chain
                PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
            if(PIRATES_FSR_FRAMEGEN_INTERPOLATION_COARSE_SPIRV)
                foreach(chain_mode IN ITEMS portable-chain odd-chain)
                    add_test(NAME pirates-vulkan-fsr3-source-framegen-interpolation-${chain_mode}
                        COMMAND PiratesVulkanFsr3SourceTests --framegen-interpolation-${chain_mode}
                            "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_MAIN_SPIRV}"
                            "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_OUTPUT_PYRAMID_SPIRV}"
                            "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_FINAL_SPIRV}"
                            "${PIRATES_FSR_FRAMEGEN_INTERPOLATION_COARSE_SPIRV}")
                    set_tests_properties(pirates-vulkan-fsr3-source-framegen-interpolation-${chain_mode}
                        PROPERTIES LABELS gpu TIMEOUT 60 SKIP_RETURN_CODE 77)
                endforeach()
            endif()
        endif()
    endif()

    if(PIRATES_ENABLE_GPU_TEST)
        add_executable(PiratesVulkanSurfaceStoreTests ../tests/vulkan_surface_store_tests.cpp)
        target_link_libraries(PiratesVulkanSurfaceStoreTests PRIVATE PiratesVulkanHost)
        set_target_properties(PiratesVulkanSurfaceStoreTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanSurfaceStoreTests)
        add_test(NAME pirates-vulkan-surface-store COMMAND PiratesVulkanSurfaceStoreTests)
        set_tests_properties(pirates-vulkan-surface-store PROPERTIES LABELS gpu TIMEOUT 30)
        add_executable(PiratesVulkanDisplayOverlayTests ../tests/vulkan_display_overlay_tests.cpp)
        target_link_libraries(PiratesVulkanDisplayOverlayTests PRIVATE PiratesVulkanHost)
        set_target_properties(PiratesVulkanDisplayOverlayTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanDisplayOverlayTests)
        add_test(NAME pirates-vulkan-display-overlay COMMAND PiratesVulkanDisplayOverlayTests)
        set_tests_properties(pirates-vulkan-display-overlay PROPERTIES LABELS gpu TIMEOUT 30)
        add_executable(PiratesVulkanHistogramTests ../tests/vulkan_histogram_tests.cpp)
        target_link_libraries(PiratesVulkanHistogramTests PRIVATE PiratesVulkanHost)
        set_target_properties(PiratesVulkanHistogramTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanHistogramTests)
        add_executable(PiratesVulkanGeometryStagingTests ../tests/vulkan_geometry_staging_tests.cpp)
        target_link_libraries(PiratesVulkanGeometryStagingTests PRIVATE PiratesVulkanHost)
        set_target_properties(PiratesVulkanGeometryStagingTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanGeometryStagingTests)
        add_executable(PiratesVulkanSamplerCacheTests ../tests/vulkan_sampler_cache_tests.cpp)
        target_link_libraries(PiratesVulkanSamplerCacheTests PRIVATE PiratesVulkanHost)
        set_target_properties(PiratesVulkanSamplerCacheTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanSamplerCacheTests)
        add_executable(PiratesVulkanStretchRectTests ../tests/vulkan_stretch_rect_tests.cpp)
        target_link_libraries(PiratesVulkanStretchRectTests PRIVATE PiratesVulkanHost)
        set_target_properties(PiratesVulkanStretchRectTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanStretchRectTests)
        add_test(NAME pirates-vulkan-smoke COMMAND PiratesVulkanSmoke)
        add_test(NAME pirates-vulkan-replay-frame COMMAND PiratesVulkanReplayCaptureTests)
        add_test(NAME pirates-vulkan-histogram COMMAND PiratesVulkanHistogramTests)
        add_test(NAME pirates-vulkan-geometry-staging COMMAND PiratesVulkanGeometryStagingTests)
        add_test(NAME pirates-vulkan-sampler-cache COMMAND PiratesVulkanSamplerCacheTests)
        add_test(NAME pirates-vulkan-stretch-rect COMMAND PiratesVulkanStretchRectTests)
        add_test(NAME pirates-vulkan-capture-pixels COMMAND Python3::Interpreter -B
            "${vulkan_capture_cli_test}" $<TARGET_FILE:PiratesVulkanSmoke> --gpu)
        set_tests_properties(pirates-vulkan-smoke pirates-vulkan-replay-frame pirates-vulkan-histogram
            pirates-vulkan-capture-pixels pirates-vulkan-geometry-staging pirates-vulkan-sampler-cache
            pirates-vulkan-stretch-rect
            PROPERTIES LABELS gpu TIMEOUT 30)
    endif()
endif()

option(PIRATES_BUILD_LEGACY_SHADERS "Build the D3D9 shader translator and Vulkan shader bridge" ON)
if(WIN32 OR PIRATES_BUILD_LEGACY_SHADERS)
    find_package(nlohmann_json 3.11 CONFIG QUIET)
    if(NOT TARGET nlohmann_json::nlohmann_json)
        include(FetchContent)
        set(JSON_BuildTests OFF CACHE INTERNAL "")
        FetchContent_Declare(nlohmann_json
            SYSTEM
            URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
            URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(nlohmann_json)
    endif()
endif()

if(WIN32)
    target_sources(PiratesVulkanHost PRIVATE vulkan_d3d9_surfaces.cpp vulkan_d3d9_full.cpp)
    add_library(PiratesPe32 STATIC
        pe32_image.cpp win32_thunks.cpp win32_process_heap.cpp win32_d3d9.cpp win32_media.cpp wasapi_output.cpp
        guest_harness.cpp virtual_registry.cpp win32_timing.cpp win32_resources.cpp
        d3d9_bridge.cpp)
    target_link_libraries(PiratesPe32 PUBLIC PiratesD3d9Guest PRIVATE PiratesGuestHeap PiratesPcm ole32 uuid dxguid winmm user32 nlohmann_json::nlohmann_json)
    target_compile_features(PiratesPe32 PUBLIC cxx_std_23)
    set_target_properties(PiratesPe32 PROPERTIES CXX_EXTENSIONS OFF)
    target_compile_definitions(PiratesPe32 PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN DIRECTINPUT_VERSION=0x0800)
    target_include_directories(PiratesPe32 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    pirates_strict_warnings(PiratesPe32)

    if(BUILD_TESTING AND PIRATES_ENABLE_GPU_TEST)
        add_executable(PiratesVulkanD3d9SurfacesTests ../tests/vulkan_d3d9_surfaces_tests.cpp)
        target_link_libraries(PiratesVulkanD3d9SurfacesTests PRIVATE PiratesVulkanHost PiratesPe32)
        target_compile_definitions(PiratesVulkanD3d9SurfacesTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        set_target_properties(PiratesVulkanD3d9SurfacesTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesVulkanD3d9SurfacesTests)
        add_test(NAME pirates-vulkan-d3d9-surfaces COMMAND PiratesVulkanD3d9SurfacesTests)
        set_tests_properties(pirates-vulkan-d3d9-surfaces PROPERTIES LABELS gpu TIMEOUT 30)
    endif()

    if(TARGET PiratesVulkanStretchRectTests)
        target_link_libraries(PiratesVulkanStretchRectTests PRIVATE PiratesPe32)
        target_compile_definitions(PiratesVulkanStretchRectTests PRIVATE PIRATES_TEST_D3D9_GUEST)
    endif()

    if(BUILD_TESTING)
        add_executable(PiratesPe32Tests ../tests/pe32_image_tests.cpp)
        target_compile_definitions(PiratesPe32Tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesPe32Tests PRIVATE PiratesPe32)
        pirates_strict_warnings(PiratesPe32Tests)
        add_test(NAME pirates-pe32-loader COMMAND PiratesPe32Tests)

        add_executable(PiratesWin32ThunkTests ../tests/win32_thunk_tests.cpp)
        target_compile_definitions(PiratesWin32ThunkTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesWin32ThunkTests PRIVATE PiratesPe32)
        pirates_strict_warnings(PiratesWin32ThunkTests)
        add_test(NAME pirates-win32-thunks COMMAND PiratesWin32ThunkTests)
        set_tests_properties(pirates-win32-thunks PROPERTIES TIMEOUT 30)

        add_executable(PiratesWin32ProcessHeapTests ../tests/win32_process_heap_tests.cpp)
        target_compile_definitions(PiratesWin32ProcessHeapTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesWin32ProcessHeapTests PRIVATE PiratesPe32)
        set_target_properties(PiratesWin32ProcessHeapTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesWin32ProcessHeapTests)
        add_test(NAME pirates-win32-process-heap COMMAND PiratesWin32ProcessHeapTests)
        set_tests_properties(pirates-win32-process-heap PROPERTIES TIMEOUT 30)

        add_executable(PiratesWin32D3d9Tests ../tests/win32_d3d9_tests.cpp)
        target_compile_definitions(PiratesWin32D3d9Tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesWin32D3d9Tests PRIVATE PiratesPe32)
        pirates_strict_warnings(PiratesWin32D3d9Tests)
        add_test(NAME pirates-win32-d3d9 COMMAND PiratesWin32D3d9Tests)
        set_tests_properties(pirates-win32-d3d9 PROPERTIES TIMEOUT 30)

        # Records what the front end asks of the renderer, with a minimal ProgramBuilder.
        add_executable(PiratesD3d9GuestTests ../tests/d3d9_guest_tests.cpp ../tests/d3d9_programs_standin.cpp)
        target_compile_definitions(PiratesD3d9GuestTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesD3d9GuestTests PRIVATE PiratesPe32 PiratesD3d9State)
        pirates_strict_warnings(PiratesD3d9GuestTests)
        add_test(NAME pirates-d3d9-guest COMMAND PiratesD3d9GuestTests)
        set_tests_properties(pirates-d3d9-guest PROPERTIES TIMEOUT 30)
        if(PIRATES_ENABLE_GPU_TEST AND PIRATES_BUILD_LEGACY_SHADERS)
            add_executable(PiratesD3d9FullTests ../tests/d3d9_guest_tests.cpp)
            target_compile_definitions(PiratesD3d9FullTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN PIRATES_TEST_GPU)
            target_link_libraries(PiratesD3d9FullTests PRIVATE PiratesVulkanHost PiratesPe32 PiratesD3d9Programs PiratesD3d9State)
            pirates_strict_warnings(PiratesD3d9FullTests)
            add_test(NAME pirates-d3d9-full COMMAND PiratesD3d9FullTests)
            set_tests_properties(pirates-d3d9-full PROPERTIES LABELS gpu TIMEOUT 30)
        endif()

        add_executable(PiratesX86RecompCoverageTests ../tests/x86_recomp_coverage_tests.cpp x86_recomp_coverage.cpp)
        target_compile_definitions(PiratesX86RecompCoverageTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesX86RecompCoverageTests PRIVATE PiratesX86LiftRuntime nlohmann_json::nlohmann_json)
        set_target_properties(PiratesX86RecompCoverageTests PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesX86RecompCoverageTests)
        add_test(NAME pirates-x86recomp-coverage-report COMMAND PiratesX86RecompCoverageTests
            "${CMAKE_CURRENT_BINARY_DIR}/coverage-report-$<CONFIG>.json")
        set_tests_properties(pirates-x86recomp-coverage-report PROPERTIES TIMEOUT 30)

        add_executable(PiratesWin32MediaTests ../tests/win32_media_tests.cpp)
        target_compile_definitions(PiratesWin32MediaTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN DIRECTINPUT_VERSION=0x0800)
        target_link_libraries(PiratesWin32MediaTests PRIVATE PiratesPe32)
        pirates_strict_warnings(PiratesWin32MediaTests)
        add_test(NAME pirates-win32-media COMMAND PiratesWin32MediaTests)
        set_tests_properties(pirates-win32-media PROPERTIES TIMEOUT 30)

        add_executable(PiratesGuestTraceTests ../tests/guest_trace_tests.cpp)
        target_compile_definitions(PiratesGuestTraceTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesGuestTraceTests PRIVATE PiratesPe32)
        pirates_strict_warnings(PiratesGuestTraceTests)
        add_test(NAME pirates-guest-trace COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXE=$<TARGET_FILE:PiratesGuestTraceTests>" -P
            "${CMAKE_CURRENT_SOURCE_DIR}/../tests/check_guest_trace.cmake")
        set_tests_properties(pirates-guest-trace PROPERTIES TIMEOUT 30)
    endif()

    option(PIRATES_BUILD_PE32_DIAGNOSTIC "Build the headless x86 PE32 trace tool" OFF)
    if(PIRATES_BUILD_PE32_DIAGNOSTIC)
        include(FetchContent)
        set(UNICORN_ARCH x86 CACHE STRING "Unicorn architecture for the PE32 diagnostic" FORCE)
        set(UNICORN_BUILD_TESTS OFF)
        set(UNICORN_INSTALL OFF)
        set(UNICORN_LEGACY_STATIC_ARCHIVE OFF)
        FetchContent_Declare(unicorn
            URL https://codeload.github.com/unicorn-engine/unicorn/tar.gz/refs/tags/2.1.4
            URL_HASH SHA256=ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            SYSTEM
        )
        FetchContent_MakeAvailable(unicorn)
        add_executable(PiratesPe32Diagnostic pe32_diagnostic.cpp pe32_diagnostic_cpu.cpp
            pe32_diagnostic_crt.cpp pe32_diagnostic_modules.cpp pe32_diagnostic_input.cpp
            pe32_diagnostic_capture.cpp)
        set_target_properties(PiratesPe32Diagnostic PROPERTIES CXX_EXTENSIONS OFF)
        target_compile_definitions(PiratesPe32Diagnostic PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesPe32Diagnostic PRIVATE PiratesPe32 PiratesVulkanHost unicorn nlohmann_json::nlohmann_json)
        if(NOT PIRATES_BUILD_LEGACY_SHADERS)
            message(FATAL_ERROR "PiratesPe32Diagnostic needs PIRATES_BUILD_LEGACY_SHADERS for the D3D9 programs")
        endif()
        target_link_libraries(PiratesPe32Diagnostic PRIVATE PiratesD3d9Programs)
        target_link_libraries(PiratesPe32Diagnostic PRIVATE bcrypt)
        pirates_strict_warnings(PiratesPe32Diagnostic)
        if(BUILD_TESTING)
            set(pe32_diagnostic_test "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_diagnostic_test.py")
            add_test(NAME pirates-pe32-diagnostic COMMAND Python3::Interpreter -u
                "${pe32_diagnostic_test}" $<TARGET_FILE:PiratesPe32Diagnostic> --suite startup)
            foreach(suite IN ITEMS crt win32)
                add_test(NAME pirates-pe32-diagnostic-${suite} COMMAND Python3::Interpreter -u
                    "${pe32_diagnostic_test}" $<TARGET_FILE:PiratesPe32Diagnostic> --suite ${suite})
            endforeach()
            add_test(NAME pirates-pe32-diagnostic-cooperative-threads COMMAND Python3::Interpreter -B -u
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_diagnostic_cooperative_threads_test.py"
                $<TARGET_FILE:PiratesPe32Diagnostic>)
            # Set to a legal copy of msvcr71.dll to check the same fixture against the original x86 CRT.
            set(PIRATES_LEGACY_CRT_DLL "" CACHE FILEPATH "Optional msvcr71.dll for native CRT parity")
            add_test(NAME pirates-pe32-diagnostic-crt-calls COMMAND Python3::Interpreter -B -u
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_diagnostic_crt_calls_test.py"
                $<TARGET_FILE:PiratesPe32Diagnostic> "$<$<BOOL:${PIRATES_LEGACY_CRT_DLL}>:--native-crt=${PIRATES_LEGACY_CRT_DLL}>")
            add_test(NAME pirates-pe32-diagnostic-window-messages COMMAND Python3::Interpreter -B -u
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_diagnostic_window_messages_test.py"
                $<TARGET_FILE:PiratesPe32Diagnostic>)
            add_executable(PiratesPe32DiagnosticPngTest ../tests/pe32_diagnostic_png_test.cpp
                pe32_diagnostic_capture.cpp)
            target_link_libraries(PiratesPe32DiagnosticPngTest PRIVATE PiratesPe32)
            pirates_strict_warnings(PiratesPe32DiagnosticPngTest)
            add_test(NAME pirates-pe32-diagnostic-input COMMAND Python3::Interpreter -B -u
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_diagnostic_input_test.py"
                $<TARGET_FILE:PiratesPe32Diagnostic> $<TARGET_FILE:PiratesPe32DiagnosticPngTest>)
            set_tests_properties(pirates-pe32-diagnostic-cooperative-threads pirates-pe32-diagnostic-crt-calls
                pirates-pe32-diagnostic-window-messages pirates-pe32-diagnostic-input
                PROPERTIES TIMEOUT 120)
            # Set to an installed game directory to also decode its videos with its own binkw32.dll.
            set(PIRATES_BINK_GAME_DIR "" CACHE PATH "Optional game directory for the guest video check")
            add_test(NAME pirates-pe32-diagnostic-guest-modules COMMAND Python3::Interpreter -B -u
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_diagnostic_guest_modules_test.py"
                $<TARGET_FILE:PiratesPe32Diagnostic>)
            add_test(NAME pirates-pe32-diagnostic-guest-bink COMMAND Python3::Interpreter -B -u
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_diagnostic_bink_test.py"
                $<TARGET_FILE:PiratesPe32Diagnostic> "--game-dir=${PIRATES_BINK_GAME_DIR}")
            set_tests_properties(pirates-pe32-diagnostic-guest-modules pirates-pe32-diagnostic-guest-bink
                PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
            # Each diagnostic subprocess still has its own timeout.
            set_tests_properties(pirates-pe32-diagnostic pirates-pe32-diagnostic-crt
                pirates-pe32-diagnostic-win32 PROPERTIES TIMEOUT 120)
            if(PIRATES_ENABLE_GPU_TEST)
                foreach(suite IN ITEMS vulkan-d3d9-base vulkan-d3d9-state vulkan-d3d9-headless-fullscreen)
                    string(REGEX REPLACE "-base$" "" test_suffix "${suite}")
                    add_test(NAME pirates-pe32-diagnostic-${test_suffix}
                        COMMAND Python3::Interpreter -u "${pe32_diagnostic_test}"
                            $<TARGET_FILE:PiratesPe32Diagnostic> --${suite})
                    # These suites start several diagnostic processes, each with its own timeout.
                    set_tests_properties(pirates-pe32-diagnostic-${test_suffix}
                        PROPERTIES LABELS gpu TIMEOUT 120 SKIP_RETURN_CODE 77)
                endforeach()
            endif()
        endif()
    endif()

    option(PIRATES_BUILD_PE32_ANALYZER "Build the static x86 PE32 analyzer, lifter and recompiler" OFF)
    if(PIRATES_BUILD_PE32_ANALYZER)
        function(fetch_x86_capstone)
            include(FetchContent)
            set(BUILD_SHARED_LIBS OFF)
            set(BUILD_STATIC_LIBS ON)
            set(CAPSTONE_ARCHITECTURE_DEFAULT OFF)
            set(CAPSTONE_X86_SUPPORT ON)
            set(CAPSTONE_BUILD_TESTS OFF)
            set(CAPSTONE_BUILD_CSTOOL OFF)
            set(CAPSTONE_INSTALL OFF)
            FetchContent_Declare(capstone
                SYSTEM
                URL https://codeload.github.com/capstone-engine/capstone/tar.gz/refs/tags/5.0.6
                URL_HASH SHA256=240ebc834c51aae41ca9215d3190cc372fd132b9c5c8aa2d5f19ca0c325e28f9
                DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            )
            FetchContent_MakeAvailable(capstone)
        endfunction()
        fetch_x86_capstone()

        add_library(PiratesPe32Analysis STATIC pe32_analysis_image.cpp pe32_cfg.cpp)
        target_compile_features(PiratesPe32Analysis PUBLIC cxx_std_23)
        set_target_properties(PiratesPe32Analysis PROPERTIES CXX_EXTENSIONS OFF)
        target_compile_definitions(PiratesPe32Analysis PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(PiratesPe32Analysis PUBLIC nlohmann_json::nlohmann_json PRIVATE capstone_static)

        add_executable(PiratesPe32Analyze pe32_analyze.cpp)
        add_library(PiratesX86Lifter STATIC x86_lifter.cpp)
        target_link_libraries(PiratesX86Lifter PUBLIC PiratesPe32Analysis PRIVATE capstone_static)
        add_executable(PiratesPe32Lift pe32_lift_main.cpp)
        target_link_libraries(PiratesPe32Analyze PRIVATE PiratesPe32Analysis)
        target_link_libraries(PiratesPe32Lift PRIVATE PiratesX86Lifter)
        set_target_properties(PiratesPe32Analyze PiratesPe32Lift PiratesX86Lifter PROPERTIES CXX_EXTENSIONS OFF)
        pirates_strict_warnings(PiratesPe32Analysis PiratesPe32Analyze PiratesPe32Lift PiratesX86Lifter)

        target_link_libraries(PiratesX86Lifter PRIVATE PiratesX86LiftRuntime)
        if(MSVC)

            add_library(PiratesRecompiledHost STATIC x86_recomp_runtime.cpp x86_recomp_coverage.cpp
                x86_code_watch.cpp x86_code_fallback.cpp x86_recomp_replay.cpp x86_recomp_seh.cpp)
            target_link_libraries(PiratesRecompiledHost PRIVATE
                PiratesX86LiftRuntime PiratesPe32 PiratesVulkanHost nlohmann_json::nlohmann_json)
            pirates_strict_warnings(PiratesRecompiledHost)

            find_package(tomlplusplus 3.4 CONFIG QUIET)
            if(NOT TARGET tomlplusplus::tomlplusplus)
                include(FetchContent)
                FetchContent_Declare(tomlplusplus
                    SYSTEM
                    URL https://codeload.github.com/marzer/tomlplusplus/tar.gz/refs/tags/v3.4.0
                    URL_HASH SHA256=8517f65938a4faae9ccf8ebb36631a38c1cadfb5efa85d9a72e15b9e97d25155
                    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
                )
                FetchContent_MakeAvailable(tomlplusplus)
            endif()
            add_executable(x86recomp x86recomp.cpp x86_recomp_manifest.cpp)
            target_link_libraries(x86recomp PRIVATE PiratesX86Lifter tomlplusplus::tomlplusplus)
            target_compile_definitions(x86recomp PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
            pirates_strict_warnings(x86recomp)
            set_target_properties(x86recomp PiratesRecompiledHost PROPERTIES CXX_EXTENSIONS OFF)

            set(recomp_sdk "$<TARGET_FILE_DIR:x86recomp>/x86recomp-sdk")
            set(recomp_config "${CMAKE_CURRENT_BINARY_DIR}/x86recomp-config-$<CONFIG>.txt")
            set(recomp_origin "${CMAKE_CURRENT_BINARY_DIR}/x86recomp-origin-$<CONFIG>.cmake")
            file(GENERATE OUTPUT "${recomp_config}" CONTENT "$<CONFIG>\n")
            file(GENERATE OUTPUT "${recomp_origin}" CONTENT
                "set(X86RECOMP_ORIGIN_BUILD [==[${CMAKE_BINARY_DIR}]==])\nset(X86RECOMP_ORIGIN_SOURCE [==[${CMAKE_CURRENT_SOURCE_DIR}]==])\nset(X86RECOMP_ORIGIN_SDK [==[${recomp_sdk}]==])\n")
            add_custom_target(PiratesX86RecompSdk
                COMMAND ${CMAKE_COMMAND} -E make_directory "${recomp_sdk}/include"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${CMAKE_CURRENT_SOURCE_DIR}/x86_recomp_runtime.hpp"
                    "${CMAKE_CURRENT_SOURCE_DIR}/x86_call_abi.hpp"
                    "${CMAKE_CURRENT_SOURCE_DIR}/x86_x87.hpp"
                    "${CMAKE_CURRENT_SOURCE_DIR}/x86_lift_runtime.hpp" "${recomp_sdk}/include"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:PiratesRecompiledHost>" "${recomp_sdk}/runtime.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:PiratesX86LiftRuntime>" "${recomp_sdk}/lift-runtime.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:PiratesPe32>" "${recomp_sdk}/pe32.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:PiratesVulkanHost>" "${recomp_sdk}/vulkan-host.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:PiratesD3d9Guest>" "${recomp_sdk}/d3d9-guest.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:PiratesD3d9Programs>" "${recomp_sdk}/d3d9-programs.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:PiratesD3d9State>" "${recomp_sdk}/d3d9-state.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "$<TARGET_FILE:qilin_spirv>" "${recomp_sdk}/spirv.lib"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${recomp_config}" "${recomp_sdk}/config.txt"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${recomp_origin}" "${recomp_sdk}/origin.cmake"
                DEPENDS PiratesRecompiledHost PiratesX86LiftRuntime PiratesPe32 PiratesVulkanHost PiratesD3d9Guest
                    PiratesD3d9Programs PiratesD3d9State qilin_spirv
                VERBATIM)
            add_dependencies(x86recomp PiratesX86RecompSdk)
        endif()
        if(BUILD_TESTING)
            add_test(NAME pirates-pe32-cfg
                COMMAND Python3::Interpreter
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/pe32_cfg_test.py" $<TARGET_FILE:PiratesPe32Analyze>)
            set_tests_properties(pirates-pe32-cfg PROPERTIES TIMEOUT 45)
        endif()
    endif()

    target_sources(PiratesVulkanHost PRIVATE win32_present.cpp win32_presenter.cpp)
    target_sources(PiratesVulkanSmoke PRIVATE presentation_diagnostic.cpp)
    target_compile_definitions(PiratesVulkanHost
        PUBLIC VK_USE_PLATFORM_WIN32_KHR NOMINMAX WIN32_LEAN_AND_MEAN
        PRIVATE WINVER=0x0A00 _WIN32_WINNT=0x0A00)
    target_link_libraries(PiratesVulkanHost PRIVATE user32)

    option(PIRATES_ENABLE_PRESENT_TEST "Run the Win32 swapchain smoke test through CTest" OFF)
    if(BUILD_TESTING AND PIRATES_ENABLE_PRESENT_TEST)
        add_test(NAME pirates-vulkan-present COMMAND PiratesVulkanSmoke --present)
        add_test(NAME pirates-vulkan-bgra-present COMMAND PiratesVulkanSmoke --exercise-bgra-present)
        add_test(NAME pirates-vulkan-native-size-cap COMMAND PiratesVulkanSmoke --present
            --width 709 --height 363 --fps 24 --frames 4)
        add_test(NAME pirates-vulkan-resize COMMAND PiratesVulkanSmoke --present --frames 12
            --frames-in-flight 2 --fps 120 --histogram --exercise-resize)
        add_test(NAME pirates-vulkan-resize-three-slots COMMAND PiratesVulkanSmoke --present --frames 12
            --frames-in-flight 3 --fps 120 --histogram --exercise-resize)
        add_test(NAME pirates-vulkan-recovery-present-fences COMMAND PiratesVulkanSmoke
            --exercise-wsi-recovery --present-fences)
        add_test(NAME pirates-vulkan-recovery-core-wsi COMMAND PiratesVulkanSmoke
            --exercise-wsi-recovery --core-wsi)
        target_compile_definitions(PiratesWin32ThunkTests PRIVATE PIRATES_TEST_PRESENT_INPUT)
        target_link_libraries(PiratesWin32ThunkTests PRIVATE PiratesVulkanHost)
        add_test(NAME pirates-vulkan-guest-input COMMAND PiratesWin32ThunkTests --present-input)
        set_tests_properties(pirates-vulkan-present pirates-vulkan-resize pirates-vulkan-resize-three-slots
            pirates-vulkan-recovery-present-fences pirates-vulkan-recovery-core-wsi
            pirates-vulkan-guest-input pirates-vulkan-native-size-cap pirates-vulkan-bgra-present
            PROPERTIES LABELS "gpu;desktop" RUN_SERIAL TRUE TIMEOUT 30)
        # Each recovery matrix exercises six swapchain failures across both slot counts.
        # Each draw and retirement operation retains its own recovery deadline.
        set_tests_properties(pirates-vulkan-recovery-present-fences pirates-vulkan-recovery-core-wsi
            PROPERTIES TIMEOUT 120)
    endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(PiratesVulkanHost PUBLIC VK_USE_PLATFORM_WAYLAND_KHR)
endif()

include(LegacyShaders.cmake)

if(BUILD_TESTING AND PIRATES_ENABLE_VALIDATION_TEST)
    add_executable(PiratesVulkanValidationTests ../tests/vulkan_validation_test.cpp)
    target_link_libraries(PiratesVulkanValidationTests PRIVATE PiratesVulkanHost)
    set_target_properties(PiratesVulkanValidationTests PROPERTIES CXX_EXTENSIONS OFF)
    pirates_strict_warnings(PiratesVulkanValidationTests)
    add_test(NAME pirates-vulkan-validation COMMAND PiratesVulkanValidationTests)
    set_tests_properties(pirates-vulkan-validation PROPERTIES LABELS gpu TIMEOUT 30)

    get_property(native_tests DIRECTORY PROPERTY TESTS)
    foreach(test_name IN LISTS native_tests)
        get_property(test_labels TEST "${test_name}" PROPERTY LABELS)
        if("gpu" IN_LIST test_labels)
            set_property(TEST "${test_name}" APPEND PROPERTY ENVIRONMENT
                "PIRATES_VULKAN_VALIDATION=1" "VK_VALIDATION_VALIDATE_SYNC=1")
        endif()
    endforeach()
endif()
