# The source backend is optional. AMD's signed provider uses separate headers and targets.
set(PIRATES_FSR_SOURCE_SDK_ROOT "" CACHE PATH "AMD FidelityFX SDK v2.4.0 Kits/FidelityFX source directory")
set(PIRATES_FSR_SOURCE_SHADER_MANIFEST "" CACHE FILEPATH "Portable FSR 3.1.6 shader bundle manifest")
set(PIRATES_FSR_SOURCE_MINIZ_ROOT "" CACHE PATH "Pinned amalgamated miniz 3.1.1 directory")
if(NOT PIRATES_FSR_SOURCE_SDK_ROOT AND NOT PIRATES_FSR_SOURCE_SHADER_MANIFEST AND NOT PIRATES_FSR_SOURCE_MINIZ_ROOT)
    return()
endif()
if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    message(FATAL_ERROR "The FSR 3.1.6 source backend requires MSVC-compatible Windows x64")
endif()

# The SDK release does not ship a standalone Vulkan host build. Validate its
# source/header closure before compiling the stock files as a static library.
set(fsr_source_pin
    "c9afbc3c4c673723e9e5369a666f0ff54560543b5a93537f8ff453bf1c3bf530:api/include/dx12/ffx_api_dx12.h"
    "4d9dcf243ef5efbf03340a02f16b51a22053243a22e8a9a0b3ce91c26982b4bf:api/include/ffx_api.h"
    "af441486342abfeb189c5672f3216a28446b582ad314ec4e754b81e20bb8a840:api/include/ffx_api.hpp"
    "53f07c113a9ba493f297656e4481b6539aed0afc9f3cc8da682aa477d270c46c:api/include/ffx_api_types.h"
    "09ac1855bc4c2f711243d6982909385072ca3f8d30db44d1a82ee5bd637832ad:api/include/vk/ffx_api_vk.h"
    "0c33dbeb579cdd45ff843fe54b9591a0b4b7938d4702ebaf2c106cb86989014f:api/internal/ffx_api_helper.h"
    "7f5555001f5c83446b83ecb2002bab93a7490ac909f72bf7023b660234854d26:api/internal/ffx_assert.cpp"
    "6da2b0dce28ef6c9433d7cf74d12ba60ba70d20d2424f796f0074089e24f72ed:api/internal/ffx_assert.h"
    "fc2c6d7a545c2cade6195e3c0da1facd3d2c8104372cbc71c1f790130f19c4b8:api/internal/ffx_backends.h"
    "02b1f8044d324a3cb721c75c410bc75c005d155cce32bce4d036be91db791e48:api/internal/ffx_blob_compression.h"
    "261ad81115fe5afeaee80b302c303a21fdbab55c9cb66d4f02c0adfabc7faf16:api/internal/ffx_blob_decompress.h"
    "2afbd90bf097c2438bb7cf7ccf87eee8f9a85d8479b3c6fa6cdfd2ba67089aaa:api/internal/ffx_error.h"
    "e82360ae6983e8a834adf2f89e7c76889955f26ac04e44e714b5c12eea96374c:api/internal/ffx_interface.h"
    "1920d919da2aa62114dffee3e2010e31503cd0219917d7a1f29b502543dfb55a:api/internal/ffx_internal_types.h"
    "01a529ace5c1f4b399aafeda75ec604413d541588649a4e7ceef09447d992854:api/internal/ffx_message.cpp"
    "1febaa648b19e41a580b7cf767ea5da40e0c86ac60b7c6ed8b1f70a8bc238b4b:api/internal/ffx_message.h"
    "8185e6d15daecadf2d50e179acdfdbc1e4322d036d2ed82e5f7602fc19940e18:api/internal/ffx_object_management.cpp"
    "62424c85f937b290a0a434d57d22f50783cd5fe399bb96f46b20e987efcc4567:api/internal/ffx_object_management.h"
    "6e5b48c432540b8a388b0060bc4c0cc74895284b417ffbfd5e815ac15f04668e:api/internal/ffx_provider.h"
    "8670a8cb1ccbcaa9b006e4bff3297b18fb9c05a323438b40b871eadb1994f898:api/internal/ffx_util.h"
    "30b4f299e48eddaa64d9ad56c259fc13688fa5bc5735475c84d9ae10fd94907c:api/internal/gpu/ffx_common_types.h"
    "db3268fc71b7663ca4b51504998602dde9e91262385efbf81acdc9a790133a4d:api/internal/gpu/ffx_core.h"
    "f22644d3942e7ae05c9986d93e8c1527effb9741e4f6e4766d15a6be40cee96f:api/internal/gpu/ffx_core_cpu.h"
    "2df061c94b04bb4dedb6931a9e8241c1aa94eae826c506a75851a7f72ea4f4e8:api/internal/gpu/ffx_core_gpu_common.h"
    "1f7368a8cd327c87c6b8031cf8c2aa32a6c46bb39d8fadf151212dcfd5d61900:api/internal/gpu/ffx_core_gpu_common_half.h"
    "c14a6bcb12f40284412b54c584bc86d424e5231fc579211008bcda547c3d5d05:api/internal/gpu/ffx_core_hlsl.h"
    "217281792d09b88ad122055a6361a9303ccbce22238172fa6b30df7978d38968:api/internal/gpu/ffx_core_portability.h"
    "13f5fc6f826ef9fa9ecfaa711e8e85d061c598314b6cb956fbd904ae466f1764:backend/vk/ffx_backends_vk.cpp"
    "d38f595d5a4ed97bb2dbdba7c280d0c22856696abae98c72e38c3d0b1af32897:backend/vk/ffx_vk.cpp"
    "4cf129d999ba80845e11091d6b3f3f909554d3cc3c1279e4b37c39ed384143f4:backend/vk/ffx_vk.h"
    "64deddd5482a302903b06d1a319b83e66d1792f493447204a2356de2d48f3ca5:denoisers/include/ffx_denoiser.h"
    "8ddb1cb78f83caf3598509df4968e84c851504cd6c00d9923261a5fc2c7ef0ed:framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"
    "bc78a18aa95f5157b4699b0602700592b624788c5bc55d1762cb46a1b6557ca1:framegeneration/include/ffx_framegeneration.h"
    "396596af3df63310674e8036abd2ad0fcd061e61334e7a2c76653a2be3c686b4:framegeneration/include/ffx_framegeneration_api_types.h"
    "321d3138005757759d9ee05281d3dcd4cc2c3608bc1d524f9b1d0a6dadd49f61:framegeneration/include/vk/ffx_api_framegeneration_vk.h"
    "a7ee45a9e64a2de665b871b096ba13dfcb4ebe8bf3c56f500a945d395ac6cf83:radiancecache/include/ffx_radiancecache.h"
    "8976d4741471790561d2d7ce73906ccff58076b92c2a4b93ae7ec6859b08334b:upscalers/fsr3/include/ffx_fsr3upscaler.h"
    "328ee880b26f400f7d8e59ffcdf55b83ae71d6de759e72f106a3c8cfc0d4cc8e:upscalers/fsr3/include/gpu/fsr1/ffx_fsr1.h"
    "61bf134d78b72ab81a7e39ce9481d73027f91941137bb6d69e4354830b476901:upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_hlsl.h"
    "b4ee5b5dbf10df0e81d704cfff92507231fb3e3b93f06b9bfa8490f316e7bb66:upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_common.h"
    "4190a25578ed28f56a83b1ed3c1cbd239cf73b622ff4819b8e8fc89e3eade433:upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h"
    "4d3b02d58b215f7d0d3fcdc4cabfa8f2cd03a8efdde12f770c2142b1ccc81033:upscalers/fsr3/include/gpu/spd/ffx_spd.h"
    "f41aaf692b54a3e7e3c88affac628d31c7ce73c498601b7c29415ffc074b4e82:upscalers/fsr3/internal/ffx_fsr3upscaler.cpp"
    "95c82afcba485afc56753b5bb8630b60662707190ac8c952979acac9a280fefa:upscalers/fsr3/internal/ffx_fsr3upscaler_private.h"
    "403a2d855ada4df51f1890235731971a457032010054df3b081a932143736788:upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.h"
    "13091e7fe5fd9c82b1fb7c044b9f08f664d9653f599d2ea500738709236fca4d:upscalers/include/ffx_upscale.h"
)
function(pirates_fsr_source_check_files root)
    if(NOT IS_DIRECTORY "${root}")
        message(FATAL_ERROR "Missing FSR source backend dependency directory '${root}'")
    endif()
    foreach(pin IN LISTS ARGN)
        string(SUBSTRING "${pin}" 0 64 expected)
        string(SUBSTRING "${pin}" 65 -1 relative)
        set(source "${root}/${relative}")
        if(NOT EXISTS "${source}")
            message(FATAL_ERROR "Missing pinned FSR source backend file '${source}'")
        endif()
        file(SHA256 "${source}" actual)
        if(NOT actual STREQUAL expected)
            message(FATAL_ERROR "Unexpected source contents in '${source}'")
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    endforeach()
endfunction()
pirates_fsr_source_check_files("${PIRATES_FSR_SOURCE_SDK_ROOT}" ${fsr_source_pin})
pirates_fsr_source_check_files("${PIRATES_FSR_SOURCE_MINIZ_ROOT}"
    "7487d4c8cd761b951a99d182672bb3badfa72a5ad5760b70b392fafa95223657:miniz.c"
    "a33e04eb7975ab0c7a391ca48bec5336a7bf3a4b2857cfcff3ee02a44766061f:miniz.h"
)
if(NOT IS_ABSOLUTE "${PIRATES_FSR_SOURCE_SHADER_MANIFEST}" OR NOT EXISTS "${PIRATES_FSR_SOURCE_SHADER_MANIFEST}")
    message(FATAL_ERROR "PIRATES_FSR_SOURCE_SHADER_MANIFEST must point to an existing absolute manifest.json path")
endif()

find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
enable_language(C)
set(fsr_stock_dir "${CMAKE_CURRENT_BINARY_DIR}/fsr3-stock")
file(MAKE_DIRECTORY "${fsr_stock_dir}")
# The source tarball omits this generated header. The stock FSR 3 upscaler
# includes it but uses no definitions from it.
file(GENERATE OUTPUT "${fsr_stock_dir}/git_hash_branch.h" CONTENT "#pragma once\n")

# The public SDK omits the driver-provider implementation used by these
# internal helpers. The stock low-level Vulkan backend only needs the API
# helper declarations here; preserve the SDK files and narrow this include
# in a private copy of the verified source closure.
set(fsr_stock_sdk "${fsr_stock_dir}/sdk")
foreach(pin IN LISTS fsr_source_pin)
    string(SUBSTRING "${pin}" 65 -1 relative)
    set(input "${PIRATES_FSR_SOURCE_SDK_ROOT}/${relative}")
    set(output "${fsr_stock_sdk}/${relative}")
    get_filename_component(directory "${output}" DIRECTORY)
    file(MAKE_DIRECTORY "${directory}")
    if(relative STREQUAL "api/internal/ffx_backends.h")
        file(READ "${input}" backends_header)
        string(REPLACE [=[#include "ffx_provider.h"]=] [=[#include "ffx_api_helper.h"]=]
            backends_header "${backends_header}")
        file(CONFIGURE OUTPUT "${output}" CONTENT "${backends_header}" @ONLY)
    elseif(relative STREQUAL "backend/vk/ffx_vk.cpp")
        # EffectContext is over-aligned. Reserve padding and align its address
        # before constructing the array inside the backend's scratch buffer.
        file(READ "${input}" backend_source)
        string(REPLACE
            [=[pipelineArraySize + resourceArraySize + contextArraySize,]=]
            [=[pipelineArraySize + resourceArraySize + contextArraySize +
                            (alignof(BackendContext_VK::EffectContext) - 1),]=]
            backend_source "${backend_source}")
        string(REPLACE
            [=[backendContext->pEffectContexts = (BackendContext_VK::EffectContext*)pMem;]=]
            [=[pMem = reinterpret_cast<uint8_t*>(FFX_ALIGN_UP(reinterpret_cast<uintptr_t>(pMem),
                                                          alignof(BackendContext_VK::EffectContext)));
        backendContext->pEffectContexts = reinterpret_cast<BackendContext_VK::EffectContext*>(pMem);]=]
            backend_source "${backend_source}")
        file(CONFIGURE OUTPUT "${output}" CONTENT "${backend_source}" @ONLY)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND relative STREQUAL "upscalers/fsr3/internal/ffx_fsr3upscaler.cpp")
        # The copied SDK source names a compiler flag where a diagnostic group is expected.
        file(READ "${input}" upscaler_source)
        string(REPLACE [=[#pragma clang diagnostic ignored "-Wno-narrowing"]=] ""
            upscaler_source "${upscaler_source}")
        file(CONFIGURE OUTPUT "${output}" CONTENT "${upscaler_source}" @ONLY)
    else()
        configure_file("${input}" "${output}" COPYONLY)
    endif()
endforeach()

# The stock backend uses its dispatcher for most functions and calls these
# Vulkan core exports directly. Generate their x64 import library with MSVC.
set(fsr_stock_loader_def "${fsr_stock_dir}/vulkan-loader.def")
set(fsr_stock_loader "${fsr_stock_dir}/vulkan-loader.lib")
file(GENERATE OUTPUT "${fsr_stock_loader_def}" CONTENT [=[LIBRARY vulkan-1.dll
EXPORTS
vkAllocateMemory
vkCreateBuffer
vkCreateImage
vkDestroyBuffer
vkDestroyImage
vkEnumerateDeviceExtensionProperties
vkGetBufferMemoryRequirements
vkGetDeviceProcAddr
vkGetImageMemoryRequirements
vkGetPhysicalDeviceFeatures2
vkGetPhysicalDeviceMemoryProperties
vkGetPhysicalDeviceProperties
vkGetPhysicalDeviceProperties2
]=])
add_custom_command(OUTPUT "${fsr_stock_loader}"
    COMMAND "${CMAKE_AR}" /NOLOGO /MACHINE:X64 "/DEF:${fsr_stock_loader_def}" "/OUT:${fsr_stock_loader}"
    DEPENDS "${fsr_stock_loader_def}"
    BYPRODUCTS "${fsr_stock_dir}/vulkan-loader.exp"
    VERBATIM
)
add_custom_target(PiratesFsr3VulkanImport DEPENDS "${fsr_stock_loader}")

# Retain the original AMD decompressor implementation for raw or compressed
# compute blobs. The repository's generated shader bundle uses raw SPIR-V.
add_library(PiratesFsr3Miniz STATIC "${PIRATES_FSR_SOURCE_MINIZ_ROOT}/miniz.c")
target_include_directories(PiratesFsr3Miniz SYSTEM PUBLIC "${PIRATES_FSR_SOURCE_MINIZ_ROOT}")
target_compile_definitions(PiratesFsr3Miniz PUBLIC MINIZ_NO_ARCHIVE_APIS MINIZ_NO_DEFLATE_APIS
    MINIZ_NO_STDIO MINIZ_NO_TIME)

# The manifest identifies each module by content hash. Track every manifest
# member so the generator reruns and rechecks hashes if a file changes.
file(READ "${PIRATES_FSR_SOURCE_SHADER_MANIFEST}" fsr_stock_manifest)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PIRATES_FSR_SOURCE_SHADER_MANIFEST}")
get_filename_component(fsr_stock_bundle_dir "${PIRATES_FSR_SOURCE_SHADER_MANIFEST}" DIRECTORY)
string(JSON fsr_stock_count LENGTH "${fsr_stock_manifest}" shaders)
if(NOT fsr_stock_count EQUAL 13)
    message(FATAL_ERROR "Expected 13 entries in the FSR 3.1.6 portable shader manifest")
endif()
math(EXPR fsr_stock_last "${fsr_stock_count} - 1")
set(fsr_stock_shader_deps)
foreach(index RANGE 0 "${fsr_stock_last}")
    string(JSON filename GET "${fsr_stock_manifest}" shaders "${index}" file)
    if(NOT filename MATCHES "^[a-z0-9_]+-[a-f0-9]+[.]spv$")
        message(FATAL_ERROR "Unexpected FSR shader bundle filename '${filename}'")
    endif()
    list(APPEND fsr_stock_shader_deps "${fsr_stock_bundle_dir}/${filename}")
endforeach()

set(fsr_stock_blob_tool "${CMAKE_CURRENT_LIST_DIR}/../tools/fsr3_embed.py")
set(fsr_stock_blobs "${fsr_stock_dir}/fsr3_shaderblobs.cpp")
add_custom_command(OUTPUT "${fsr_stock_blobs}"
    COMMAND Python3::Interpreter -B "${fsr_stock_blob_tool}"
        --manifest "${PIRATES_FSR_SOURCE_SHADER_MANIFEST}" --output "${fsr_stock_blobs}"
    DEPENDS "${fsr_stock_blob_tool}" "${CMAKE_CURRENT_LIST_DIR}/../tools/fsr3_spirv.py"
        "${CMAKE_CURRENT_LIST_DIR}/../tools/fsr3_compile.py" "${PIRATES_FSR_SOURCE_SHADER_MANIFEST}"
        ${fsr_stock_shader_deps}
    VERBATIM
)

add_library(PiratesFsr3Stock STATIC
    "${fsr_stock_sdk}/upscalers/fsr3/internal/ffx_fsr3upscaler.cpp"
    "${fsr_stock_sdk}/backend/vk/ffx_vk.cpp"
    "${fsr_stock_sdk}/backend/vk/ffx_backends_vk.cpp"
    "${fsr_stock_sdk}/api/internal/ffx_assert.cpp"
    "${fsr_stock_sdk}/api/internal/ffx_message.cpp"
    "${fsr_stock_sdk}/api/internal/ffx_object_management.cpp"
    "${fsr_stock_blobs}"
)
add_dependencies(PiratesFsr3Stock PiratesFsr3VulkanImport)
target_compile_features(PiratesFsr3Stock PUBLIC cxx_std_23)
target_compile_definitions(PiratesFsr3Stock PRIVATE _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN FFX_BUILD_AS_STATIC)
target_include_directories(PiratesFsr3Stock SYSTEM PUBLIC "${fsr_stock_sdk}")
target_include_directories(PiratesFsr3Stock PRIVATE "${fsr_stock_dir}")
target_link_libraries(PiratesFsr3Stock PUBLIC Vulkan::Headers PRIVATE PiratesFsr3Miniz "${fsr_stock_loader}")
set_target_properties(PiratesFsr3Stock PROPERTIES CXX_EXTENSIONS OFF)
