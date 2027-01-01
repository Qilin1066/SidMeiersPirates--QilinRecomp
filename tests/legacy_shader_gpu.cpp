#include "vulkan_depth_stencil_copy.hpp"
#include "vulkan_geometry_staging.hpp"
#include "vulkan_graphics_pipeline_cache.hpp"
#include "vulkan_legacy_shader.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

using namespace pirates::smoke;

constexpr vk::Format target_format = vk::Format::eR8G8B8A8Unorm;
constexpr vk::Extent2D target_size{8, 8};
constexpr std::uint32_t target_pixels = target_size.width * target_size.height;
constexpr vk::DeviceSize depth_offset = target_pixels * 4;
constexpr vk::DeviceSize stencil_offset = depth_offset + target_pixels * 4;
constexpr vk::DeviceSize readback_size = stencil_offset + target_pixels;
constexpr vk::ImageSubresourceRange color_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1,
};
constexpr vk::ImageSubresourceRange depth_stencil_range{
    .aspectMask = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil, .levelCount = 1, .layerCount = 1,
};
constexpr GuestDrawLabel guest{.eip = 0x00401000u, .draw_id = 17u, .state_key = 0xD3900001u};

struct Vertex {
    std::array<float, 4> position;
    std::array<float, 4> color;
};

constexpr auto make_triangle(float depth, std::array<float, 4> color) {
    const Vertex degenerate{{0, 0, depth, 1}, {}};
    return std::array{degenerate, degenerate, degenerate, Vertex{{-1, -1, depth, 1}, color},
                      Vertex{{3, -1, depth, 1}, color}, Vertex{{-1, 3, depth, 1}, color}};
}

constexpr auto seed_vertices = make_triangle(0.5f, {0.25f, 0.5f, 0.75f, 1.0f});
constexpr auto far_vertices = make_triangle(0.75f, {0.0f, 1.0f, 0.0f, 1.0f});
constexpr auto near_vertices = make_triangle(0.25f, {1.0f, 0.25f, 0.5f, 1.0f});
constexpr std::array<std::uint16_t, 3> indices{5, 3, 4};

constexpr auto derivative_triangle(float depth) {
    auto vertices = make_triangle(depth, {});
    vertices[4].color = {2.0f, 0.0f, -1.0f, 0.0f}; // Along the screen X axis.
    vertices[5].color = {0.0f, 4.0f, -2.0f, 0.0f}; // Along the screen Y axis.
    return vertices;
}

std::uint32_t memory_type(const vk::raii::PhysicalDevice& physical, vk::MemoryRequirements requirements,
                          vk::MemoryPropertyFlags flags) {
    const auto properties = physical.getMemoryProperties();
    for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
        if ((requirements.memoryTypeBits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    throw std::runtime_error("No suitable Vulkan memory type for translated draw");
}

struct BoundBuffer {
    vk::raii::DeviceMemory memory;
    vk::raii::Buffer buffer;
};

BoundBuffer host_buffer(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                        vk::DeviceSize size, vk::BufferUsageFlags usage) {
    constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    auto buffer = device.createBuffer(vk::BufferCreateInfo{.size = size, .usage = usage});
    const auto requirements = buffer.getMemoryRequirements();
    auto memory = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size, .memoryTypeIndex = memory_type(physical, requirements, host),
    });
    buffer.bindMemory(*memory, 0);
    return {std::move(memory), std::move(buffer)};
}

vk::raii::RenderPass create_pass(const vk::raii::Device& device, vk::Format depth_stencil_format) {
    const std::array attachments{
        vk::AttachmentDescription{
            .format = target_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eDontCare, .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
            .initialLayout = vk::ImageLayout::eUndefined, .finalLayout = vk::ImageLayout::eTransferSrcOptimal,
        },
        vk::AttachmentDescription{
            .format = depth_stencil_format, .samples = vk::SampleCountFlagBits::e1,
            .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eClear, .stencilStoreOp = vk::AttachmentStoreOp::eStore,
            .initialLayout = vk::ImageLayout::eUndefined, .finalLayout = vk::ImageLayout::eTransferSrcOptimal,
        },
    };
    const vk::AttachmentReference color{.attachment = 0, .layout = vk::ImageLayout::eColorAttachmentOptimal};
    const vk::AttachmentReference depth_stencil{
        .attachment = 1, .layout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
    };
    const vk::SubpassDescription subpass{
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
        .pDepthStencilAttachment = &depth_stencil,
    };
    const vk::SubpassDependency readback{
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput |
                        vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests,
        .dstStageMask = vk::PipelineStageFlagBits::eTransfer,
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eDepthStencilAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
    };
    return device.createRenderPass(vk::RenderPassCreateInfo{
        .attachmentCount = static_cast<std::uint32_t>(attachments.size()), .pAttachments = attachments.data(),
        .subpassCount = 1, .pSubpasses = &subpass,
        .dependencyCount = 1, .pDependencies = &readback,
    });
}

GraphicsPipelineCache create_cache(const vk::raii::Device& device, vk::RenderPass pass, vk::PipelineLayout layout,
                                   LegacyShaderModule vertex, LegacyShaderModule pixel, bool color_input = true) {
    if (vertex.stage != pirates::shader::Stage::vertex || pixel.stage != pirates::shader::Stage::fragment) {
        throw std::runtime_error("The translated shaders have unexpected stages");
    }
    const std::array bindings{vk::VertexInputBindingDescription{.stride = sizeof(Vertex)}};
    const std::array attributes{
        vk::VertexInputAttributeDescription{.location = 0, .format = vk::Format::eR32G32B32A32Sfloat,
                                            .offset = offsetof(Vertex, position)},
        vk::VertexInputAttributeDescription{.location = 1, .format = vk::Format::eR32G32B32A32Sfloat,
                                            .offset = offsetof(Vertex, color)},
    };
    return GraphicsPipelineCache(device, std::move(vertex.module), std::move(pixel.module), GraphicsPipelineFamily{
        .layout = layout, .render_pass = pass, .bindings = bindings,
        .attributes = std::span(attributes).first(color_input ? attributes.size() : 1),
    }, 2);
}

enum class DrawShader {
    fixed_function, vector_math, exp_log, distance_lighting, derivatives, power_trigonometry, partial_exp_log, sm2_sincos,
    legacy_texkill, texkill, masked_texkill, depth_output, sign, texture_dot, texture_dot_bx2, texture_matrix_depth,
    texture_matrix_3x3, pixel_position,
};

struct DrawTest {
    DrawShader shader;
    const char* label;
    std::array<int, 4> seed_color;
    std::array<int, 4> near_color;
    bool discard_near{};
};

GraphicsPipelineCache create_indexed_cache(const vk::raii::Device& device, const DebugUtils& debug,
                                           vk::RenderPass pass, vk::PipelineLayout layout, DrawShader shader) {
    // Original synthetic VS 3.0: DCL POSITION0/COLOR0 for each interface, then MOV each input.
    constexpr std::uint32_t dcl = 0x0200001F;
    constexpr std::uint32_t mov = 0x02000001;
    constexpr std::uint32_t position = 0x80000000;
    constexpr std::uint32_t color = 0x8000000A;
    constexpr std::array vertex_code{
        0xFFFE0300u,
        dcl, position, 0x900F0000u,
        dcl, color, 0x900F0001u,
        dcl, position, 0xE00F0000u,
        dcl, color, 0xE00F0001u,
        mov, 0xE00F0000u, 0x90E40000u,
        mov, 0xE00F0001u, 0x90E40001u,
        0x0000FFFFu,
    };
    using namespace pirates::shader;
    constexpr std::uint32_t def = 0x05000051u;
    if (shader == DrawShader::pixel_position) {
        constexpr std::array position_vertex{
            0xFFFE0300u, dcl, position, 0x900F0000u, dcl, position, 0xE00F0000u,
            mov, 0xE00F0000u, 0x90E40000u, 0x0000FFFFu,
        };
        // Original shader equivalent to float4(VPOS.xy / 8, 0, 1).
        constexpr std::array pixel_code{
            0xFFFF0300u, def, 0xA00F0000u, 0x3E000000u, 0u, 0x3F800000u, 0u,
            dcl, 0x80000000u, 0x90031000u,
            0x04000004u, 0x800F0800u, 0x90041000u, 0xA0500000u, 0xA0950000u, 0x0000FFFFu,
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, position_vertex, debug, "Synthetic D3D9 position-only VS"),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 VPOS PS"), false);
    }
    if (shader == DrawShader::texture_matrix_3x3) {
        constexpr std::array coordinate_vertex{
            0xFFFE0200u, dcl, position, 0x900F0000u, dcl, color, 0x900F0001u,
            def, 0xA00F0000u, 0u, 0u, 0x3F800000u, 0u,
            def, 0xA00F0001u, 0u, 0x3F800000u, 0u, 0u,
            def, 0xA00F0002u, 0x3F800000u, 0u, 0u, 0u,
            mov, 0xC00F0000u, 0x90E40000u, // MOV oPos, v0.
            mov, 0xE00F0000u, 0x90E40001u, // MOV oT0, v1.
            mov, 0xE00F0001u, 0xA0E40000u, // Row 1 selects source Z.
            mov, 0xE00F0002u, 0xA0E40001u, // Row 2 selects source Y.
            mov, 0xE00F0003u, 0xA0E40002u, // Row 3 selects source X.
            0x0000FFFFu,
        };
        constexpr std::array pixel_code{
            0xFFFF0103u, 64u, 0xB00F0000u,
            73u, 0xB00F0001u, 0xB0E40000u, // TEXM3X3PAD t1, t0.
            73u, 0xB00F0002u, 0xB0E40000u, // TEXM3X3PAD t2, t0.
            86u, 0xB00F0003u, 0xB4E40000u, // TEXM3X3 t3, t0_bx2.
            1u, 0x800F0000u, 0xB0E40003u, 0x0000FFFFu, // MOV r0, t3.
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, coordinate_vertex, debug, "Synthetic D3D9 3x3 matrix VS"),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 TEXM3X3"));
    }
    if (shader == DrawShader::texture_matrix_depth) {
        constexpr std::uint32_t mul = 0x03000005;
        constexpr std::array coordinate_vertex{
            0xFFFE0200u, dcl, position, 0x900F0000u, dcl, color, 0x900F0001u,
            def, 0xA00F0000u, 0x3F400000u, 0x3FC00000u, 0u, 0u, // c0.xy = (.75, 1.5).
            mov, 0xC00F0000u, 0x90E40000u, // MOV oPos, v0.
            mov, 0xD00F0000u, 0x90E40001u, // MOV oD0, v1.
            mov, 0xE00F0000u, 0xA0000000u, // oT0 = .75, so t0_bx2 is .5.
            mul, 0xE00F0001u, 0x90000001u, 0x90550001u, // oT1 = v1.x * v1.y.
            mul, 0xE00F0002u, 0x90000001u, 0xA0550000u, // oT2 = v1.x * 1.5.
            0x0000FFFFu,
        };
        constexpr std::array pixel_code{
            0xFFFF0103u, 64u, 0xB00F0000u,
            71u, 0xB00F0001u, 0xB0E40000u, // TEXM3X2PAD t1, t0.
            84u, 0xB00F0002u, 0xB4E40000u, // TEXM3X2DEPTH t2, t0_bx2.
            1u, 0x800F0000u, 0x90E40000u, 0x0000FFFFu, // MOV r0, v0.
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, coordinate_vertex, debug, "Synthetic D3D9 matrix depth VS"),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 TEXM3X2DEPTH"));
    }
    if (shader == DrawShader::texture_dot || shader == DrawShader::texture_dot_bx2) {
        constexpr std::array coordinate_vertex{
            0xFFFE0200u, dcl, position, 0x900F0000u, dcl, color, 0x900F0001u,
            def, 0xA00F0000u, 0x3E800000u, 0x3E000000u, 0x3F000000u, 0x3F400000u, // c0 = (.25,.125,.5,.75).
            mov, 0xC00F0000u, 0x90E40000u, // MOV oPos, v0.
            mov, 0xE00F0000u, 0x90E40001u, // MOV oT0, v1.
            mov, 0xE00F0001u, 0xA0E40000u, // MOV oT1, c0.
            0x0000FFFFu,
        };
        const bool bx2 = shader == DrawShader::texture_dot_bx2;
        const std::array pixel_code{
            bx2 ? 0xFFFF0103u : 0xFFFF0102u,
            64u, 0xB00F0000u,                                     // TEXCOORD t0.
            85u, 0xB00F0001u, bx2 ? 0xB4E40000u : 0xB0E40000u,    // TEXDP3 t1, t0[_bx2].
            1u, 0x800F0000u, 0xB0E40001u, 0x0000FFFFu,             // MOV r0, t1.
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, coordinate_vertex, debug, "Synthetic D3D9 dot coordinate VS"),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 TEXDP3"));
    }
    if (shader == DrawShader::legacy_texkill) {
        constexpr std::array clip_vertex{
            0xFFFE0200u, dcl, position, 0x900F0000u, dcl, color, 0x900F0001u,
            def, 0xA00F0000u, 0u, 0u, 0u, 0x3F000000u, // c0 = (0,0,0,0.5).
            mov, 0xC00F0000u, 0x90E40000u, mov, 0xD00F0000u, 0x90E40001u,
            mov, 0x800F0000u, 0xA0E40000u,
            0x03000002u, 0x80080000u, 0xA0E40000u, 0x91000001u, // r0.w = .5 - v1.x.
            mov, 0xE00F0000u, 0x80E40000u, // MOV oT0, r0.
            0x0000FFFFu,
        };
        constexpr std::array pixel_code{
            0xFFFF0101u, 65u, 0xB00F0000u, 1u, 0x800F0000u, 0x90E40000u, 0x0000FFFFu,
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, clip_vertex, debug, "Synthetic D3D9 clip coordinate VS"),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 PS1 TEXKILL"));
    }
    if (shader == DrawShader::sm2_sincos) {
        constexpr std::uint32_t sincos = 0x04000025u;
        constexpr std::uint32_t mul = 0x03000005u;
        constexpr std::uint32_t add = 0x03000002u;
        constexpr std::uint32_t mad = 0x04000004u;
        constexpr std::array legacy_vertex{
            0xFFFE0200u, dcl, position, 0x900F0000u, dcl, color, 0x900F0001u,
            mov, 0xC00F0000u, 0x90E40000u, mov, 0xD00F0000u, 0x90E40001u, 0x0000FFFFu,
        };
        constexpr std::array pixel_code{
            0xFFFF0200u, dcl, 0x80000000u, 0x900F0000u,
            def, 0xA00F0000u, 0xB5D00D01u, 0xB7B60B61u, 0x3B2AAAABu, 0x39888889u, // D3DSINCOSCONST1.
            def, 0xA00F0001u, 0xBCAAAAABu, 0xBE000000u, 0x3F800000u, 0x3F000000u, // D3DSINCOSCONST2.
            def, 0xA00F0002u, 0x40800000u, 0x3F000000u, 0x3E000000u, 0x3E800000u, // 4, .5, .125, .25.
            mul, 0x800F0001u, 0x90AA0000u, 0xA0000002u, // r1.x = 4 * v0.z (3 or 2 radians).
            mov, 0x800F0000u, 0xA0E40002u,
            mov, 0x800F0002u, 0xA0E40002u,
            mov, 0x800F0003u, 0xA0E40002u,
            sincos, 0x80030000u, 0x80000001u, 0xA0E40000u, 0xA0E40001u, // SINCOS r0.xy, r1.x, c0, c1.
            sincos, 0x80010002u, 0x80000001u, 0xA0E40000u, 0xA0E40001u, // SINCOS r2.x, r1.x, c0, c1.
            sincos, 0x80020003u, 0x81000001u, 0xA0E40000u, 0xA0E40001u, // SINCOS r3.y, -r1.x, c0, c1.
            add, 0x80010000u, 0x80E40000u, 0x80E40002u,
            mad, 0x80010000u, 0x80000000u, 0xA0AA0002u, 0xA0550002u, // Red = .5 + .25 * cos(angle).
            mul, 0x80040000u, 0x81550003u, 0xA0550002u, // Blue = -.5 * sin(-angle).
            add, 0x80080000u, 0x80E40000u, 0x80E40002u,
            add, 0x80080000u, 0x80E40000u, 0x80E40003u, // Alpha = the sum of the three untouched w lanes.
            mov, 0x800F0800u, 0x80E40000u,
            0x0000FFFFu,
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, legacy_vertex, debug, "Synthetic D3D9 SM2 position/color VS"),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 SM2 SINCOS PS"));
    }
    if (shader == DrawShader::partial_exp_log) {
        constexpr std::array partial_vertex{
            0xFFFE0101u,
            31u, position, 0x900F0000u, 31u, color, 0x900F0001u,
            81u, 0xA00F0000u, 0x3F000000u, 0x3E000000u, 0x80000000u, 0u, // 0.5, 0.125, -0, 0.
            81u, 0xA00F0001u, 0xFF7FFFFFu, 0u, 0xFF7FFFFFu, 0u, // Lower bound for LOGP(-0).xz.
            81u, 0xA00F0002u, 0xFF7FFFFEu, 0u, 0xFF7FFFFEu, 0u, // Next greater float.
            1u, 0xC00F0000u, 0x90E40000u, // MOV oPos, v0.
            78u, 0x800F0000u, 0x91000001u, // EXPP r0, -v1.x.
            79u, 0x800F0001u, 0x91AA0001u, // LOGP r1, -v1.z.
            79u, 0x800F0002u, 0xA0AA0000u, // LOGP r2, c0.z.
            5u, 0x80010000u, 0x80E40000u, 0x81000001u, // MUL r0.x, r0, -r1.x.
            4u, 0x80020000u, 0x81AA0001u, 0xA0550000u, 0x80E40000u, // MAD r0.y, -r1.z, c0.y, r0.
            5u, 0x80080000u, 0x80E40000u, 0x80550001u, // MUL r0.w, r0, r1.y.
            5u, 0x80080000u, 0x80E40000u, 0x80FF0001u, // MUL r0.w, r0, r1.w.
            5u, 0x80080000u, 0x80E40000u, 0xA0000000u, // MUL r0.w, r0, c0.x.
            13u, 0x80050003u, 0x80E40002u, 0xA0E40001u, // SGE r3.xz, r2, c1.
            12u, 0x80050004u, 0x80E40002u, 0xA0E40002u, // SLT r4.xz, r2, c2.
            5u, 0x80050003u, 0x80E40003u, 0x80E40004u, // MUL r3.xz, r3, r4.
            5u, 0x80080000u, 0x80E40000u, 0x80000003u, // MUL r0.w, r0, r3.x.
            5u, 0x80080000u, 0x80E40000u, 0x80AA0003u, // MUL r0.w, r0, r3.z.
            1u, 0xE00F0000u, 0x80E40000u, // MOV oT0, r0.
            0x0000FFFFu,
        };
        constexpr std::array passthrough_pixel{
            0xFFFF0200u, dcl, 0x80000000u, 0xB00F0000u, mov, 0x800F0800u, 0xB0E40000u, 0x0000FFFFu,
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, partial_vertex, debug, "Synthetic D3D9 VS1 EXPP and LOGP VS"),
            create_d3d_shader(device, passthrough_pixel, debug, "Synthetic D3D9 texture coordinate passthrough PS"));
    }
    if (shader == DrawShader::distance_lighting) {
        constexpr std::uint32_t lit = 0x02000010u;
        constexpr std::uint32_t dst = 0x03000011u;
        constexpr std::uint32_t mul = 0x03000005u;
        constexpr std::uint32_t add = 0x03000002u;
        constexpr std::array lighting_vertex{
            0xFFFE0300u, dcl, position, 0x900F0000u, dcl, color, 0x900F0001u,
            dcl, position, 0xE00F0000u, dcl, color, 0xE00F0001u,
            def, 0xA00F0000u, 0u, 0x3F000000u, 0x3F600000u, 0x3E800000u, // DST second input.
            def, 0xA00F0001u, 0x3F800000u, 0x3F7E8000u, 0u, 0x44000000u, // Positive exponent clamp.
            def, 0xA00F0002u, 0x3F800000u, 0x3F7E8000u, 0u, 0xC4000000u, // Negative exponent clamp.
            def, 0xA00F0003u, 0xBF000000u, 0x3F000000u, 0u, 0u, // Negative diffuse masks both terms.
            def, 0xA00F0004u, 0x3F000000u, 0u, 0u, 0u, // Zero specular base masks pow(0, 0).
            mov, 0xE00F0000u, 0x90E40000u, // MOV o0, v0.
            dst, 0x800F0000u, 0x90E40001u, 0xA0E40000u, // DST r0, v1, c0.
            lit, 0x800F0001u, 0x90E40001u, // LIT r1, v1.
            lit, 0x800F0002u, 0xA0E40001u, // LIT r2, c1.
            lit, 0x800F0003u, 0xA0E40002u, // LIT r3, c2.
            lit, 0x800F0004u, 0xA0E40003u, // LIT r4, c3.
            lit, 0x800F0005u, 0xA0E40004u, // LIT r5, c4.
            mul, 0x800F0000u, 0x80E40000u, 0x80E40001u, // MUL r0, r0, r1.
            mul, 0x80010000u, 0x80E40000u, 0x80AA0002u, // MUL r0.x, r0, r2.z.
            mul, 0x80080000u, 0x80E40000u, 0x80AA0003u, // MUL r0.w, r0, r3.z.
            add, 0x80060000u, 0x80E40000u, 0x80E40004u, // ADD r0.yz, r0, r4.
            add, 0x80040000u, 0x80E40000u, 0x80E40005u, // ADD r0.z, r0, r5.
            mov, 0xE00F0001u, 0x80E40000u, // MOV o1, r0.
            0x0000FFFFu,
        };
        constexpr std::array passthrough_pixel{
            0xFFFF0300u, dcl, color, 0x900F0000u, mov, 0x800F0800u, 0x90E40000u, 0x0000FFFFu,
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, lighting_vertex, debug, "Synthetic D3D9 DST and LIT VS"),
            create_d3d_shader(device, passthrough_pixel, debug, "Synthetic D3D9 color passthrough PS"));
    }
    if (shader == DrawShader::sign) {
        constexpr std::array sign_vertex{
            0xFFFE0300u, dcl, position, 0x900F0000u, dcl, color, 0x900F0001u,
            dcl, position, 0xE00F0000u, dcl, color, 0xE00F0001u,
            def, 0xA00F0000u, 0x3F000000u, 0x3E800000u, 0u, 0u, // c0 = (.5, .25, 0, 0).
            def, 0xA00F0001u, 0x3E800000u, 0x3F000000u, 0u, 0u, // c1 = (.25, .5, 0, 0).
            mov, 0xE00F0000u, 0x90E40000u,
            mov, 0x800F0000u, 0xA0E40000u,
            0x03000003u, 0x800F0003u, 0x90E40001u, 0xA0E40000u, // SUB r3, v1, c0.
            0x04000022u, 0x800B0000u, 0x81B10003u, 0x80E40001u, 0x80E40002u, // SGN r0.xyw, -r3.yxwz, r1, r2.
            0x04000004u, 0xE00F0001u, 0x80E40000u, 0xA0000001u, 0xA0550001u, // MAD o1, r0, c1.x, c1.y.
            0x0000FFFFu,
        };
        constexpr std::array pass_color{
            0xFFFF0300u, dcl, color, 0x900F0000u, mov, 0x800F0800u, 0x90E40000u, 0x0000FFFFu,
        };
        return create_cache(device, pass, layout,
            create_d3d_shader(device, sign_vertex, debug, "Synthetic D3D9 VS3 SGN"),
            create_d3d_shader(device, pass_color, debug, "Synthetic D3D9 color passthrough PS"));
    }
    auto vertex = create_d3d_shader(device, vertex_code, debug, "Synthetic D3D9 position/color VS");
    if (shader == DrawShader::depth_output) {
        constexpr std::array pixel_code{
            0xFFFF0200u, dcl, color, 0x900F0000u,
            mov, 0x900F0800u, 0x90550000u, // MOV oDepth, v0.y.
            mov, 0x800F0800u, 0x90E40000u, 0x0000FFFFu,
        };
        return create_cache(device, pass, layout, std::move(vertex),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 PS2 oDepth"));
    }
    if (shader == DrawShader::texkill || shader == DrawShader::masked_texkill) {
        const std::array pixel_code{
            0xFFFF0300u, dcl, color, 0x900F0000u,
            def, 0xA00F0000u, 0u, 0u, 0u, 0x3F000000u,
            mov, 0x800F0000u, 0xA0E40000u,
            0x03000002u, 0x80080000u, 0xA0E40000u, 0x91000000u, // r0.w = .5 - v0.x.
            0x01000041u, shader == DrawShader::texkill ? 0x800F0000u : 0x80070000u, // TEXKILL r0 or r0.xyz.
            mov, 0x800F0800u, 0x90E40000u, 0x0000FFFFu,
        };
        return create_cache(device, pass, layout, std::move(vertex),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 PS3 TEXKILL"));
    }
    if (shader == DrawShader::power_trigonometry) {
        constexpr std::uint32_t sincos = 0x02000025u;
        constexpr std::array pixel_code{
            0xFFFF0300u, dcl, color, 0x900F0000u,
            def, 0xA00F0000u, 0x40000000u, 0u, 0u, 0u, // c0.x = 2.
            0x03000020u, 0x800F0000u, 0x91AA0000u, 0xA0000000u, // POW r0, -v0.z, c0.x.
            sincos, 0x80010000u, 0x90550000u, // SINCOS r0.x, v0.y.
            sincos, 0x80020000u, 0x91AA0000u, // SINCOS r0.y, -v0.z.
            mov, 0x80020000u, 0x81550000u, // Convert the negative sine into a visible color.
            mov, 0x800F0800u, 0x80E40000u, // MOV oC0, r0.
            0x0000FFFFu,
        };
        return create_cache(device, pass, layout, std::move(vertex),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 POW and SINCOS PS"));
    }
    if (shader == DrawShader::derivatives) {
        constexpr std::uint32_t dsx = 0x0200005Bu;
        constexpr std::uint32_t dsy = 0x0200005Cu;
        constexpr std::array pixel_code{
            0xFFFF0300u, dcl, color, 0x900F0000u,
            dsx, 0x80010000u, 0x90E40000u, // DSX r0.x, v0.
            dsy, 0x80020000u, 0x90E40000u, // DSY r0.y, v0.
            dsx, 0x80040001u, 0x91E40000u, // DSX r1.z, -v0.
            dsy, 0x80080001u, 0x91AA0000u, // DSY r1.w, -v0.z.
            mov, 0x800C0000u, 0x80E40001u, // MOV r0.zw, r1.
            mov, 0x800F0800u, 0x80E40000u, // MOV oC0, r0.
            0x0000FFFFu,
        };
        return create_cache(device, pass, layout, std::move(vertex),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 DSX and DSY PS"));
    }
    if (shader == DrawShader::vector_math) {
        constexpr std::array pixel_code{
            0xFFFF0300u, dcl, color, 0x900F0000u,
            def, 0xA00F0000u, 0u, 0u, 0x3F800000u, 0u, // c0 = (0, 0, 1, 0).
            def, 0xA00F0001u, 0u, 0u, 0u, 0x00800000u, // c1.w = FLT_MIN.
            def, 0xA00F0002u, 0u, 0u, 0u, 0x41000000u, // c2.w = 8.
            def, 0xA00F0003u, 0u, 0u, 0u, 0x40000000u, // c3.w = 2.
            0x03000021u, 0x80070001u, 0xA0E40000u, 0x90E40000u, // CRS r1.xyz, c0, v0.
            0x02000024u, 0x800F0002u, 0x90E40000u, // NRM r2, v0.
            0x02000024u, 0x800F0003u, 0xA0E40001u, // NRM r3, c1.
            // With a zero xyz length, FLT_MAX * FLT_MIN must land in [2, 8).
            0x0300000Cu, 0x80080004u, 0x80E40003u, 0xA0E40002u, // SLT r4.w, r3, c2.
            0x0300000Du, 0x80080003u, 0x80E40003u, 0xA0E40003u, // SGE r3.w, r3, c3.
            0x03000005u, 0x80080002u, 0x80E40002u, 0x80E40004u, // MUL r2.w, r2, r4.
            0x03000005u, 0x80080002u, 0x80E40002u, 0x80E40003u, // MUL r2.w, r2, r3.
            mov, 0x80010002u, 0x81000001u, // MOV r2.x, -r1.x.
            mov, 0x80020002u, 0x80550001u, // MOV r2.y, r1.y.
            mov, 0x800F0800u, 0x80E40002u, // MOV oC0, r2.
            0x0000FFFFu,
        };
        return create_cache(device, pass, layout, std::move(vertex),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 CRS and NRM PS"));
    }
    if (shader == DrawShader::exp_log) {
        constexpr std::array pixel_code{
            0xFFFF0300u, dcl, color, 0x900F0000u,
            def, 0xA00F0000u, 0x80000000u, 0u, 0u, 0u, // c0.x = -0.
            def, 0xA00F0001u, 0u, 0u, 0u, 0xFF7FFFFFu, // c1.w = -FLT_MAX.
            def, 0xA00F0002u, 0u, 0u, 0u, 0xFF7FFFFEu, // c2.w is the next greater float.
            0x0200000Eu, 0x800F0000u, 0x91000000u, // EXP r0, -v0.x.
            0x0200000Fu, 0x800F0001u, 0x91AA0000u, // LOG r1, -v0.z.
            0x0200000Fu, 0x800F0002u, 0xA0000000u, // LOG r2, c0.x.
            // Alpha can be one only if LOG(-0) returns exactly -FLT_MAX.
            0x0300000Du, 0x80080003u, 0x80E40002u, 0xA0E40001u, // SGE r3.w, r2, c1.
            0x0300000Cu, 0x80080000u, 0x80E40002u, 0xA0E40002u, // SLT r0.w, r2, c2.
            0x03000005u, 0x80080000u, 0x80E40000u, 0x80E40003u, // MUL r0.w, r0, r3.
            mov, 0x80020000u, 0x81550001u, // MOV r0.y, -r1.y.
            mov, 0x800F0800u, 0x80E40000u, // MOV oC0, r0.
            0x0000FFFFu,
        };
        return create_cache(device, pass, layout, std::move(vertex),
            create_d3d_shader(device, pixel_code, debug, "Synthetic D3D9 EXP and LOG PS"));
    }
    FixedFunctionState pixel_state;
    pixel_state.texture_factor = {0.5f, 1.0f, 1.0f, 1.0f};
    TextureStage stage;
    stage.color = {TextureOp::modulate, {TextureArgument{TextureSource::diffuse}, TextureArgument{TextureSource::factor}}};
    stage.alpha = {TextureOp::select1, {TextureArgument{TextureSource::diffuse}}};
    stage.texture_bound = false;
    pixel_state.stages.push_back(stage);
    return create_cache(device, pass, layout, std::move(vertex),
        create_fixed_function_shader(device, pixel_state, debug, "Synthetic D3D9 diffuse combiner PS"));
}

constexpr vk::StencilOpState increment_stencil{
    .failOp = vk::StencilOp::eKeep, .passOp = vk::StencilOp::eIncrementAndClamp,
    .depthFailOp = vk::StencilOp::eKeep, .compareOp = vk::CompareOp::eEqual,
    .compareMask = 0xff, .writeMask = 0xff,
};
constexpr GraphicsPipelineState draw_state{
    .depth_test = true, .depth_write = true, .depth_compare = vk::CompareOp::eLess,
    .stencil_test = true, .front = increment_stencil, .back = increment_stencil,
};

GraphicsPipelineCache::Lease check_cache(GraphicsPipelineCache& cache) {
    const auto require = [](bool condition, const char* message) {
        if (!condition) {
            throw std::runtime_error(message);
        }
    };

    const auto pipeline = cache.acquire(draw_state);
    auto equivalent = draw_state;
    equivalent.blend.srcColorBlendFactor = vk::BlendFactor::eSrcAlpha;
    equivalent.blend.alphaBlendOp = vk::BlendOp::eReverseSubtract;
    equivalent.front.reference = 9;
    equivalent.back.reference = 10;
    equivalent.depth_bias_slope = 7;
    require(cache.acquire(equivalent) == pipeline, "Disabled blend/bias or dynamic stencil reference split a pipeline");

    auto inactive = draw_state;
    inactive.depth_test = false;
    inactive.stencil_test = false;
    const auto disabled = cache.acquire(inactive);
    require(**disabled != **pipeline, "Independent active depth/stencil state shared a pipeline");
    inactive.depth_write = false;
    inactive.depth_compare = vk::CompareOp::eNever;
    inactive.front.passOp = vk::StencilOp::eReplace;
    inactive.back.writeMask = 0x34;
    require(cache.acquire(inactive) == disabled, "Disabled depth/stencil parameters split a pipeline");
    require(cache.acquire(draw_state) == pipeline, "Recently used draw pipeline was lost");

    auto enabled_blend = draw_state;
    enabled_blend.blend.blendEnable = VK_TRUE;
    enabled_blend.blend.colorBlendOp = vk::BlendOp::eMin;
    const auto blend_pipeline = cache.acquire(enabled_blend);
    require(**blend_pipeline != **pipeline, "Active blend state shared a pipeline");
    enabled_blend.blend.srcColorBlendFactor = vk::BlendFactor::eSrcAlpha;
    enabled_blend.blend.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
    require(cache.acquire(enabled_blend) == blend_pipeline, "Ignored min-blend factors split a pipeline");
    require(cache.acquire(draw_state) == pipeline, "LRU evicted the recently used draw pipeline");
    require(**cache.acquire(inactive) != **disabled, "Evicted pipeline was returned instead of recreated");
    require(**cache.acquire(enabled_blend) != **blend_pipeline, "LRU did not evict the least recently used pipeline");

    const auto require_variant = [&](const GraphicsPipelineState& state, const char* message) {
        const auto base = cache.acquire(draw_state);
        require(**cache.acquire(state) != **base, message);
    };
    auto variant = draw_state;
    variant.depth_compare = vk::CompareOp::eGreater;
    require_variant(variant, "Active depth comparison split was lost");
    variant = draw_state;
    variant.back.writeMask = 0;
    require_variant(variant, "Active back stencil mask split was lost");
    variant = draw_state;
    variant.cull = vk::CullModeFlagBits::eBack;
    require_variant(variant, "Cull mode split was lost");
    variant = draw_state;
    variant.front_face = vk::FrontFace::eClockwise;
    require_variant(variant, "Front winding split was lost");
    variant = draw_state;
    variant.depth_bias = true;
    variant.depth_bias_constant = 1;
    const auto bias = cache.acquire(variant);
    const auto unbiased = cache.acquire(draw_state);
    require(**bias != **unbiased, "Enabled depth bias shared a pipeline with disabled bias");
    variant.depth_bias_constant = 2;
    require(**cache.acquire(variant) != **bias, "Active depth bias parameters split was lost");
    require(**unbiased != **pipeline, "Original draw pipeline was never evicted");
    variant.depth_bias_constant = std::numeric_limits<float>::quiet_NaN();
    bool rejected = false;
    try {
        static_cast<void>(cache.acquire(variant));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected && cache.acquire(draw_state) == unbiased, "Invalid depth bias disrupted the pipeline cache");
    return pipeline;
}

struct Attachment {
    vk::raii::DeviceMemory memory;
    vk::raii::Image image;
    vk::raii::ImageView view;
};

Attachment create_attachment(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                             vk::Format format, vk::ImageUsageFlags usage, vk::ImageSubresourceRange range,
                             vk::Extent2D extent = target_size) {
    vk::raii::DeviceMemory memory{nullptr};
    auto image = device.createImage(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D, .format = format,
        .extent = {extent.width, extent.height, 1}, .mipLevels = range.levelCount, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal,
        .usage = usage | vk::ImageUsageFlagBits::eTransferSrc,
    });
    const auto requirements = image.getMemoryRequirements();
    memory = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(physical, requirements, vk::MemoryPropertyFlagBits::eDeviceLocal),
    });
    image.bindMemory(*memory, 0);
    auto view = device.createImageView(vk::ImageViewCreateInfo{
        .image = *image, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = range,
    });
    return {std::move(memory), std::move(image), std::move(view)};
}

void check_pixels(const BoundBuffer& readback, vk::Format depth_stencil_format, const DrawTest& test) {
    std::array<std::uint8_t, readback_size> pixels{};
    std::memcpy(pixels.data(), readback.memory.mapMemory(0, readback_size), pixels.size());
    readback.memory.unmapMemory();

    constexpr std::array<int, 4> clear_color{};
    for (std::uint32_t y = 0; y < target_size.height; ++y) {
        for (std::uint32_t x = 0; x < target_size.width; ++x) {
            const auto index = y * target_size.width + x;
            const bool left = x < target_size.width / 2;
            const bool bottom = y >= target_size.height / 2;
            const bool near_visible = bottom && !test.discard_near;
            auto expected_color = left ? (near_visible ? test.near_color : test.seed_color) : clear_color;
            if (left && test.shader == DrawShader::pixel_position) {
                expected_color = {static_cast<int>((x * 255u + 4) / 8),
                                  static_cast<int>((y * 255u + 4) / 8), 0, 255};
            }
            for (std::size_t channel = 0; channel < expected_color.size(); ++channel) {
                const auto color = pixels[index * 4 + channel];
                if (std::abs(static_cast<int>(color) - expected_color[channel]) > 1) {
                    throw std::runtime_error(std::format("{} color at ({}, {}) channel {} was {}, expected {}",
                                                         test.label, x, y, channel, color, expected_color[channel]));
                }
            }
            std::uint32_t raw_depth{};
            std::memcpy(&raw_depth, pixels.data() + depth_offset + index * 4, sizeof(raw_depth));
            // Aspect copies use D32_SFLOAT or X8_D24_UNORM_PACK32 for depth, and S8_UINT for stencil.
            const float depth = depth_stencil_format == vk::Format::eD32SfloatS8Uint
                ? std::bit_cast<float>(raw_depth) : static_cast<float>(raw_depth & 0x00ffffffu) / 16777215.0f;
            const float expected_depth = left ? (near_visible ? 0.25f : 0.5f) : 1.0f;
            const int expected_stencil = left ? (near_visible ? 2 : 1) : 0;
            const auto stencil = pixels[stencil_offset + index];
            if (!(std::abs(depth - expected_depth) <= 0.000001f) || stencil != expected_stencil) {
                throw std::runtime_error(std::format(
                    "Depth/stencil at ({}, {}) was {}/{}, expected {}/{}", x, y, depth, stencil,
                    expected_depth, expected_stencil));
            }
        }
    }
}

using Texel = std::array<std::uint8_t, 4>;
constexpr Texel projected_texel{41, 73, 149, 255};
constexpr Texel other_base_texel{211, 57, 19, 255};
constexpr Texel mip_one_texel{23, 195, 62, 255};
constexpr Texel dependent_source{159, 13, 219, 95};
constexpr Texel dependent_texel{237, 117, 43, 187};
constexpr Texel reversed_texel{97, 47, 233, 211};
constexpr Texel coordinate_texel{181, 217, 67, 101};
constexpr Texel green_blue_texel{231, 105, 127, 191};
constexpr Texel green_blue_coordinate_texel{53, 241, 163, 131};
constexpr Texel dot_texel{35, 161, 243, 145};
constexpr Texel signed_dot_texel{213, 89, 169, 75};
constexpr Texel matrix_texel{119, 57, 177, 249};
constexpr Texel matrix_coordinate_texel{61, 173, 203, 83};
constexpr Texel signed_matrix_texel{249, 89, 71, 123};
using TexturePixels = std::array<Texel, 20>;
constexpr vk::ImageSubresourceRange texture_range{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 2, .layerCount = 1,
};

enum class SampleOpcode : std::uint32_t {
    projected = 0x03010042u, biased = 0x03020042u, gradient = 0x0500005Du, lod = 0x0300005Fu,
    dependent_ar = 0x45u, dependent_gb = 0x46u, dependent_matrix = 0x48u, dependent_dot = 0x53u,
};

constexpr bool is_dependent(SampleOpcode opcode) {
    return opcode == SampleOpcode::dependent_ar || opcode == SampleOpcode::dependent_gb ||
           opcode == SampleOpcode::dependent_dot || opcode == SampleOpcode::dependent_matrix;
}

struct TextureSample {
    SampleOpcode opcode;
    bool sm3;
    const char* label;
    std::uint32_t legacy_minor{};
    bool from_coordinate{};
    bool bx2{};

    const Texel& expected_texel() const {
        switch (opcode) {
        case SampleOpcode::projected: return projected_texel;
        case SampleOpcode::dependent_ar: return from_coordinate ? coordinate_texel : dependent_texel;
        case SampleOpcode::dependent_gb: return from_coordinate ? green_blue_coordinate_texel : green_blue_texel;
        case SampleOpcode::dependent_dot: return bx2 ? signed_dot_texel : dot_texel;
        case SampleOpcode::dependent_matrix:
            if (bx2) return from_coordinate ? signed_dot_texel : signed_matrix_texel;
            return from_coordinate ? matrix_coordinate_texel : matrix_texel;
        default: return mip_one_texel;
        }
    }
};

void upload_texture(const vk::raii::CommandBuffer& command, vk::Image image, const BoundBuffer& upload,
                    const TexturePixels& texels) {
    std::memcpy(upload.memory.mapMemory(0, sizeof(texels)), texels.data(), sizeof(texels));
    upload.memory.unmapMemory();

    vk::ImageMemoryBarrier2 barrier{
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = texture_range,
    };
    const vk::DependencyInfo dependency{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
    command.pipelineBarrier2(dependency);
    const std::array regions{
        vk::BufferImageCopy{.imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
                            .imageExtent = {4, 4, 1}},
        vk::BufferImageCopy{.bufferOffset = sizeof(Texel) * 16,
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = 1, .layerCount = 1},
            .imageExtent = {2, 2, 1}},
    };
    command.copyBufferToImage(*upload.buffer, image, vk::ImageLayout::eTransferDstOptimal, regions);
    barrier.srcStageMask = barrier.dstStageMask;
    barrier.srcAccessMask = barrier.dstAccessMask;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader;
    barrier.dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead;
    barrier.oldLayout = barrier.newLayout;
    barrier.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    command.pipelineBarrier2(dependency);
}

GraphicsPipelineCache texture_cache(const vk::raii::Device& device, const DebugUtils& debug,
                                    vk::RenderPass pass, vk::PipelineLayout layout, TextureSample sample) {
    constexpr std::uint32_t dcl = 0x0200001Fu;
    constexpr std::uint32_t mov = 0x02000001u;
    constexpr std::array vs2{
        0xFFFE0200u, dcl, 0x80000000u, 0x900F0000u, dcl, 0x80000005u, 0x900F0001u,
        mov, 0xC00F0000u, 0x90E40000u, mov, 0xE00F0000u, 0x90E40001u, 0x0000FFFFu,
    };
    constexpr std::array vs3{
        0xFFFE0300u, dcl, 0x80000000u, 0x900F0000u, dcl, 0x80000005u, 0x900F0001u,
        dcl, 0x80000000u, 0xE00F0000u, dcl, 0x80000005u, 0xE00F0001u,
        mov, 0xE00F0000u, 0x90E40000u, mov, 0xE00F0001u, 0x90E40001u, 0x0000FFFFu,
    };
    if (is_dependent(sample.opcode)) {
        constexpr std::array matrix_vertex{
            0xFFFE0200u, dcl, 0x80000000u, 0x900F0000u, dcl, 0x80000005u, 0x900F0001u,
            0x05000051u, 0xA00F0000u, 0x3E800000u, 0x3EC00000u, 0x3F000000u, 0x3F400000u, // Row U
            0x05000051u, 0xA00F0001u, 0x00000000u, 0x00000000u, 0x3F600000u, 0x3F800000u, // Row V
            mov, 0xC00F0000u, 0x90E40000u, mov, 0xE00F0000u, 0x90E40001u,
            mov, 0xE00F0001u, 0xA0E40000u, mov, 0xE00F0002u, 0xA0E40001u, 0x0000FFFFu,
        };
        if (sample.opcode == SampleOpcode::dependent_matrix) {
            const auto source = sample.bx2 ? 0xB4E40000u : 0xB0E40000u;
            const std::array pixel{
                0xFFFF0100u | sample.legacy_minor,
                sample.from_coordinate ? 0x40u : 0x42u, 0xB00F0000u,
                0x47u, 0xB00F0001u, source, 0x48u, 0xB00F0002u, source,
                0x01u, 0x800F0000u, 0xB0E40002u, 0x0000FFFFu,
            };
            return create_cache(device, pass, layout,
                                create_d3d_shader(device, matrix_vertex, debug, "Matrix texture vertex shader"),
                                create_d3d_shader(device, pixel, debug, sample.label));
        }
        constexpr std::array dot_vertex{
            0xFFFE0200u, dcl, 0x80000000u, 0x900F0000u, dcl, 0x80000005u, 0x900F0001u,
            0x05000051u, 0xA00F0000u, 0x3E800000u, 0x3EC00000u, 0x3F000000u, 0x3F400000u, // c0 = (.25,.375,.5,.75).
            mov, 0xC00F0000u, 0x90E40000u, mov, 0xE00F0000u, 0x90E40001u,
            mov, 0xE00F0001u, 0xA0E40000u, 0x0000FFFFu,
        };
        const std::array pixel{
            0xFFFF0100u | sample.legacy_minor,
            sample.from_coordinate ? 0x40u : 0x42u, 0xB00F0000u, // TEXCOORD/TEX t0.
            static_cast<std::uint32_t>(sample.opcode), 0xB00F0001u, sample.bx2 ? 0xB4E40000u : 0xB0E40000u,
            0x01u, 0x800F0000u, 0xB0E40001u, 0x0000FFFFu,     // MOV r0, t1.
        };
        const auto vertex = sample.opcode == SampleOpcode::dependent_dot ? std::span<const std::uint32_t>(dot_vertex)
                                                                         : std::span<const std::uint32_t>(vs2);
        return create_cache(device, pass, layout, create_d3d_shader(device, vertex, debug, "Texture test vertex shader"),
                            create_d3d_shader(device, pixel, debug, sample.label));
    }
    const auto sm3 = sample.sm3;
    std::vector<std::uint32_t> pixel{
        sm3 ? 0xFFFF0300u : 0xFFFF0200u, dcl, sm3 ? 0x80000005u : 0x80000000u,
        sm3 ? 0x900F0000u : 0xB00F0000u, dcl, 0x90000000u, 0xA00F0800u,
    };
    const bool gradient = sample.opcode == SampleOpcode::gradient;
    if (gradient) {
        // A gradient of 0.5 spans two base-level texels, selecting mip 1.
        constexpr std::uint32_t def = 0x05000051u;
        constexpr auto half = std::bit_cast<std::uint32_t>(0.5f);
        pixel.insert(pixel.end(), {def, 0xA00F0000u, half, 0, 0, 0, def, 0xA00F0001u, 0, half, 0, 0});
    }
    pixel.insert(pixel.end(), {static_cast<std::uint32_t>(sample.opcode), 0x800F0000u,
                               sm3 ? 0x90E40000u : 0xB0E40000u, 0xA0E40800u});
    if (gradient) {
        pixel.insert(pixel.end(), {0xA0E40000u, 0xA0E40001u}); // c0 is dPdx and c1 is dPdy.
    }
    pixel.insert(pixel.end(), {mov, 0x800F0800u, 0x80E40000u, 0x0000FFFFu});
    const auto vertex = sm3 ? std::span<const std::uint32_t>(vs3) : std::span<const std::uint32_t>(vs2);
    return create_cache(device, pass, layout, create_d3d_shader(device, vertex, debug, "Texture test vertex shader"),
                        create_d3d_shader(device, pixel, debug, sample.label));
}

void verify_texture_controls(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                             const DebugUtils& debug, DynamicGeometryStaging& staging, vk::RenderPass pass,
                             vk::Framebuffer framebuffer, vk::Image color, const BoundBuffer& readback,
                             std::span<const TextureSample> samples) {
    const auto texture = create_attachment(physical, device, target_format,
        vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst, texture_range, {4, 4});
    const auto lookup = create_attachment(physical, device, target_format,
        vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst, texture_range, {4, 4});
    const auto upload = host_buffer(physical, device, sizeof(TexturePixels), vk::BufferUsageFlagBits::eTransferSrc);
    const auto lookup_upload = host_buffer(physical, device, sizeof(TexturePixels), vk::BufferUsageFlagBits::eTransferSrc);
    const auto sampler = device.createSampler(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eNearest, .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest, .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge, .maxLod = 1.0f,
    });
    constexpr auto combined = vk::DescriptorType::eCombinedImageSampler;
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{.binding = 0, .descriptorType = combined, .descriptorCount = 1,
                                       .stageFlags = vk::ShaderStageFlagBits::eFragment},
        vk::DescriptorSetLayoutBinding{.binding = 1, .descriptorType = combined, .descriptorCount = 1,
                                       .stageFlags = vk::ShaderStageFlagBits::eFragment},
        vk::DescriptorSetLayoutBinding{.binding = 2, .descriptorType = combined, .descriptorCount = 1,
                                       .stageFlags = vk::ShaderStageFlagBits::eFragment},
    };
    const auto set_layout = device.createDescriptorSetLayout({.bindingCount = 3, .pBindings = bindings.data()});
    const auto set_layouts = std::array{*set_layout};
    const auto layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = set_layouts.data()});
    const vk::DescriptorPoolSize pool_size{.type = combined, .descriptorCount = 3};
    const auto pool = device.createDescriptorPool({.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size});
    const auto sets = device.allocateDescriptorSets({.descriptorPool = *pool, .descriptorSetCount = 1,
                                                     .pSetLayouts = set_layouts.data()});
    const auto descriptor = *sets.front();
    const std::array image_infos{
        vk::DescriptorImageInfo{.sampler = *sampler, .imageView = *texture.view,
                                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        vk::DescriptorImageInfo{.sampler = *sampler,
                                .imageView = samples.front().opcode == SampleOpcode::dependent_matrix
                                    ? *texture.view : *lookup.view,
                                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        vk::DescriptorImageInfo{.sampler = *sampler, .imageView = *lookup.view,
                                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
    };
    device.updateDescriptorSets(vk::WriteDescriptorSet{
        .dstSet = descriptor, .descriptorCount = 3, .descriptorType = combined, .pImageInfo = image_infos.data(),
    }, {});

    const auto slot = staging.begin_frame();
    if (!slot) throw std::runtime_error("Texture test frame slot was busy");
    const auto& command = staging.command();
    TexturePixels source_pixels;
    source_pixels.fill(mip_one_texel);
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        source_pixels[pixel] = pixel % 4 < 2 ? projected_texel : other_base_texel;
    }
    if (is_dependent(samples.front().opcode)) {
        source_pixels[3 * 4] = dependent_source;
    }
    TexturePixels lookup_pixels;
    lookup_pixels.fill(other_base_texel);
    lookup_pixels[2 * 4 + 1] = dependent_texel;  // .ar selects (1,2).
    lookup_pixels[1 * 4 + 2] = reversed_texel;   // .ra would select (2,1).
    lookup_pixels[3] = coordinate_texel;        // TEXCOORD gives A = 1, R = .125.
    lookup_pixels[3 * 4] = green_blue_texel;                  // .gb selects (0,3).
    lookup_pixels[2 * 4 + 3] = green_blue_coordinate_texel;   // TEXCOORD gives G = .875, B = .625.
    lookup_pixels[2] = dot_texel;                            // Unsigned dot selects (2,0).
    lookup_pixels[0] = signed_dot_texel;                     // _bx2 dot selects (0,0).
    lookup_pixels[3 * 4 + 2] = matrix_texel;                 // Matrix on a sample selects (2,3).
    lookup_pixels[2 * 4 + 2] = matrix_coordinate_texel;      // Matrix on initial coordinates selects (2,2).
    lookup_pixels[2 * 4] = signed_matrix_texel;              // _bx2 matrix on a sample selects (0,2).
    upload_texture(command, *texture.image, upload, source_pixels);
    upload_texture(command, *lookup.image, lookup_upload, lookup_pixels);
    const auto projected_vertices = make_triangle(0.5f, {0.75f, 0.25f, 1.0f, 2.0f});
    auto varying_vertices = make_triangle(0.5f, {0.0f, 0.0f, 0.0f, 1.0f});
    // Ordinary sampling selects mip 0. The coordinate's w requests bias or an explicit LOD of 1.
    varying_vertices[4].color[0] = 2.0f;
    varying_vertices[5].color[1] = 2.0f;
    const auto dependent_vertices = make_triangle(0.5f, {0.125f, 0.875f, 0.625f, 1.0f});
    const auto index_bytes = std::as_bytes(std::span(indices));
    const std::array geometry{staging.upload(std::as_bytes(std::span(projected_vertices)), index_bytes),
                              staging.upload(std::as_bytes(std::span(varying_vertices)), index_bytes),
                              staging.upload(std::as_bytes(std::span(dependent_vertices)), index_bytes)};
    const std::array clears{
        vk::ClearValue{.color = vk::ClearColorValue{.float32 = std::array{0.0f, 0.0f, 0.0f, 0.0f}}},
        vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = 1.0f}},
    };
    command.beginRenderPass({.renderPass = pass, .framebuffer = framebuffer, .renderArea = {.extent = target_size},
                             .clearValueCount = static_cast<std::uint32_t>(clears.size()), .pClearValues = clears.data()},
                            vk::SubpassContents::eInline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout, 0, descriptor, {});
    std::vector<GraphicsPipelineCache::Lease> pipelines(samples.size());
    constexpr auto width = target_size.width / 2;
    const auto height = target_size.height / static_cast<std::uint32_t>(samples.size() / 2);
    for (unsigned index = 0; index < samples.size(); ++index) {
        const auto row = index / 2;
        const auto column = index % 2;
        const auto& sample = samples[index];
        auto cache = texture_cache(device, debug, pass, *layout, sample);
        auto& pipeline = pipelines[index];
        pipeline = cache.acquire({});
        command.bindPipeline(vk::PipelineBindPoint::eGraphics, **pipeline);
        command.setViewport(0, vk::Viewport{.x = static_cast<float>(column * width), .y = static_cast<float>(row * height),
            .width = static_cast<float>(width), .height = static_cast<float>(height), .maxDepth = 1.0f});
        command.setScissor(0, vk::Rect2D{.offset = {static_cast<int>(column * width), static_cast<int>(row * height)},
                                        .extent = {width, height}});
        const auto& mesh = geometry[sample.opcode == SampleOpcode::projected ? 0 : is_dependent(sample.opcode) ? 2 : 1];
        command.bindVertexBuffers(0, mesh.buffer, mesh.vertex_offset);
        command.bindIndexBuffer(mesh.buffer, mesh.index_offset, vk::IndexType::eUint16);
        command.drawIndexed(3, 1, 0, 0, 0);
    }
    command.endRenderPass();
    command.copyImageToBuffer(color, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer,
        vk::BufferImageCopy{.imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
                            .imageExtent = {target_size.width, target_size.height, 1}});
    const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead};
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    staging.submit();
    if (!staging.wait_for_frame(*slot, 5'000'000'000)) throw std::runtime_error("Texture controls draw timed out");

    std::array<Texel, target_pixels> pixels;
    std::memcpy(pixels.data(), readback.memory.mapMemory(0, sizeof(pixels)), sizeof(pixels));
    readback.memory.unmapMemory();
    for (std::uint32_t y = 0; y < target_size.height; ++y) {
        for (std::uint32_t x = 0; x < target_size.width; ++x) {
            const auto& sample = samples[(y / height) * 2 + x / width];
            if (pixels[y * target_size.width + x] != sample.expected_texel()) {
                throw std::runtime_error(std::format("{} produced the wrong texel at ({}, {})", sample.label, x, y));
            }
        }
    }
    for (const auto& sample : samples) {
        std::printf("PASS: %u RGBA pixels for %s\n", width * height, sample.label);
    }
}

void check_depth_stencil_copy_contract(const DepthStencilCopySurface& source, const DepthStencilCopySurface& destination) {
    const vk::raii::CommandBuffer no_command{nullptr};
    const auto rejected = [&](const DepthStencilCopySurface& from, const DepthStencilCopySurface& to) {
        try {
            record_depth_stencil_copy(no_command, from, to);
        } catch (const std::invalid_argument&) {
            return;
        }
        throw std::runtime_error("An incompatible depth/stencil copy reached Vulkan recording");
    };
    auto incompatible = destination;
    incompatible.format = source.format == vk::Format::eD24UnormS8Uint ? vk::Format::eD32SfloatS8Uint
                                                                        : vk::Format::eD24UnormS8Uint;
    rejected(source, incompatible);
    incompatible = destination;
    --incompatible.extent.width;
    rejected(source, incompatible);
    incompatible = destination;
    incompatible.samples = vk::SampleCountFlagBits::e2;
    rejected(source, incompatible);
    rejected(source, source);
    auto color_source = source;
    auto color_destination = destination;
    color_source.format = color_destination.format = target_format;
    rejected(color_source, color_destination);
}

void copy_depth_stencil_for_readback(const vk::raii::CommandBuffer& command, const DepthStencilCopySurface& source,
                                     const DepthStencilCopySurface& destination) {
    using Stage = vk::PipelineStageFlagBits2;
    vk::ImageMemoryBarrier2 barrier{
        .dstStageMask = Stage::eClear, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = destination.image, .subresourceRange = depth_stencil_range,
    };
    const vk::DependencyInfo dependency{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
    command.pipelineBarrier2(dependency);
    command.clearDepthStencilImage(destination.image, vk::ImageLayout::eTransferDstOptimal,
                                    vk::ClearDepthStencilValue{.depth = 0.875f, .stencil = 0xa5}, depth_stencil_range);
    barrier.srcStageMask = Stage::eClear;
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = Stage::eCopy;
    barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
    command.pipelineBarrier2(dependency);
    record_depth_stencil_copy(command, source, destination);
    barrier.srcStageMask = Stage::eCopy;
    barrier.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
    barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
    command.pipelineBarrier2(dependency);
}

void verify_draw(const vk::raii::PhysicalDevice& physical, std::uint32_t family, const DebugUtils& debug,
                 vk::Format depth_stencil_format, const DrawTest& test) {
    const auto device = create_device(physical, family);
    const auto queue = device.getQueue(family, 0);
    const auto color = create_attachment(physical, device, target_format, vk::ImageUsageFlagBits::eColorAttachment,
                                         color_range);
    const auto depth_stencil = create_attachment(physical, device, depth_stencil_format,
                                                 vk::ImageUsageFlagBits::eDepthStencilAttachment, depth_stencil_range);
    const auto copy_target = create_attachment(physical, device, depth_stencil_format,
                                               vk::ImageUsageFlagBits::eDepthStencilAttachment |
                                                   vk::ImageUsageFlagBits::eTransferDst,
                                               depth_stencil_range);
    debug.name(device, *color.image, "D3D9 triangle color target", guest);
    debug.name(device, *depth_stencil.image, "D3D9 triangle depth and stencil target", guest);
    debug.name(device, *copy_target.image, "D3D9 depth and stencil copy target", guest);
    const DepthStencilCopySurface source{*depth_stencil.image, depth_stencil_format, target_size};
    const DepthStencilCopySurface destination{*copy_target.image, depth_stencil_format, target_size};
    if (test.shader == DrawShader::fixed_function) {
        check_depth_stencil_copy_contract(source, destination);
    }
    const auto pass = create_pass(device, depth_stencil_format);
    const std::array views{*color.view, *depth_stencil.view};
    const auto framebuffer = device.createFramebuffer(vk::FramebufferCreateInfo{
        .renderPass = *pass, .attachmentCount = static_cast<std::uint32_t>(views.size()), .pAttachments = views.data(),
        .width = target_size.width, .height = target_size.height, .layers = 1,
    });
    const auto layout = device.createPipelineLayout({});
    const bool fixed_function = test.shader == DrawShader::fixed_function;
    auto pipeline_cache = create_indexed_cache(device, debug, *pass, *layout, test.shader);
    const auto pipeline = fixed_function ? check_cache(pipeline_cache) : pipeline_cache.acquire(draw_state);
    debug.name(device, **pipeline, "D3D9 triangle pipeline", guest);
    const auto readback = host_buffer(physical, device, readback_size, vk::BufferUsageFlagBits::eTransferDst);
    debug.name(device, *readback.buffer, "D3D9 triangle color, depth and stencil readback", guest);

    constexpr auto triangle_bytes = sizeof(seed_vertices) + 8; // Three uint16 indices round up to four-byte alignment.
    DynamicGeometryStaging staging(physical, device, queue, family, 2, triangle_bytes * 3);
    const auto frame_slot = staging.begin_frame();
    if (!frame_slot) {
        throw std::runtime_error("Initial geometry frame slot was busy");
    }
    const auto& command = staging.command();
    debug.name(device, *command, "Translated D3D9 triangle commands", guest);
    const auto index_bytes = std::as_bytes(std::span(indices));
    constexpr auto derivative_seed = derivative_triangle(0.5f);
    constexpr auto derivative_near = derivative_triangle(0.25f);
    constexpr auto depth_seed = make_triangle(0.875f, seed_vertices.back().color);
    constexpr auto depth_far = make_triangle(0.875f, far_vertices.back().color);
    constexpr auto depth_near = make_triangle(0.875f, near_vertices.back().color);
    const bool derivatives = test.shader == DrawShader::derivatives;
    const bool depth_output = test.shader == DrawShader::depth_output || test.shader == DrawShader::texture_matrix_depth;
    const auto& seed_input = derivatives ? derivative_seed : depth_output ? depth_seed : seed_vertices;
    const auto& near_input = derivatives ? derivative_near : depth_output ? depth_near : near_vertices;
    const auto& far_input = depth_output ? depth_far : far_vertices;
    const auto seed = staging.upload(std::as_bytes(std::span(seed_input)), index_bytes);
    const auto far_geometry = staging.upload(std::as_bytes(std::span(far_input)), index_bytes);
    const auto near_geometry = staging.upload(std::as_bytes(std::span(near_input)), index_bytes);
    debug.name(device, seed.buffer, "D3D9 triangle vertices and indices", guest);
    {
        const DebugUtils::ScopedLabel frame(debug, command, "D3D9 offscreen pass", guest);
        const std::array clears{
            vk::ClearValue{.color = vk::ClearColorValue{.float32 = std::array{0.0f, 0.0f, 0.0f, 0.0f}}},
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = 1.0f, .stencil = 0}},
        };
        command.beginRenderPass(vk::RenderPassBeginInfo{
            .renderPass = *pass, .framebuffer = *framebuffer, .renderArea = {.extent = target_size},
            .clearValueCount = static_cast<std::uint32_t>(clears.size()), .pClearValues = clears.data(),
        }, vk::SubpassContents::eInline);
        command.bindPipeline(vk::PipelineBindPoint::eGraphics, **pipeline);
        constexpr vk::Viewport viewport{
            .width = static_cast<float>(target_size.width), .height = static_cast<float>(target_size.height),
            .maxDepth = 1,
        };
        command.setViewport(0, viewport);
        const auto draw = [&](UploadedGeometry geometry, vk::Rect2D scissor, std::uint32_t reference, const char* label) {
            const DebugUtils::ScopedLabel draw_label(debug, command, label, guest);
            command.setScissor(0, scissor);
            command.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, reference);
            const std::array offsets{geometry.vertex_offset};
            command.bindVertexBuffers(0, geometry.buffer, offsets);
            command.bindIndexBuffer(geometry.buffer, geometry.index_offset, vk::IndexType::eUint16);
            command.drawIndexed(3, 1, 0, 0, 0);
        };
        constexpr auto half_width = target_size.width / 2;
        constexpr auto half_height = target_size.height / 2;
        draw(seed, {.extent = {half_width, target_size.height}}, 0, "Write depth and stencil");
        draw(far_geometry, {.extent = {half_width, half_height}}, 1, "Reject farther triangle by depth");
        command.setViewport(0, vk::Viewport{
            .y = static_cast<float>(half_height), .width = static_cast<float>(half_width),
            .height = static_cast<float>(half_height), .maxDepth = 1,
        });
        draw(near_geometry, {.offset = {0, half_height}, .extent = {half_width, half_height}}, 1,
             "Accept nearer triangle");
        command.setViewport(0, viewport);
        draw(near_geometry, {.offset = {half_width, 0}, .extent = {half_width, target_size.height}}, 1,
             "Reject by stencil");
        command.endRenderPass();
    }
    const auto region = [](vk::ImageAspectFlagBits aspect, vk::DeviceSize offset) {
        return vk::BufferImageCopy{
            .bufferOffset = offset, .imageSubresource = {.aspectMask = aspect, .layerCount = 1},
            .imageExtent = {target_size.width, target_size.height, 1},
        };
    };
    command.copyImageToBuffer(*color.image, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer,
                              region(vk::ImageAspectFlagBits::eColor, 0));
    const std::array aspects{region(vk::ImageAspectFlagBits::eDepth, depth_offset),
                             region(vk::ImageAspectFlagBits::eStencil, stencil_offset)};
    {
        const DebugUtils::ScopedLabel copy(debug, command, "D3D9 full depth/stencil surface copy", guest);
        copy_depth_stencil_for_readback(command, source, destination);
    }
    command.copyImageToBuffer(*copy_target.image, vk::ImageLayout::eTransferSrcOptimal, *readback.buffer, aspects);
    const vk::MemoryBarrier2 transfer_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &transfer_barrier});
    staging.submit();
    if (!staging.wait_for_frame(*frame_slot, 5'000'000'000)) {
        throw std::runtime_error("Translated draw timed out");
    }

    check_pixels(readback, depth_stencil_format, test);
    if (!fixed_function) return;
    std::printf("PASS: all 64 depth/stencil destination texels matched after a full Vulkan copy on %s\n",
                vk::to_string(depth_stencil_format).c_str());
    constexpr std::array implicit_samples{
        TextureSample{SampleOpcode::projected, false, "PS 2 TEXLDP"}, TextureSample{SampleOpcode::biased, false, "PS 2 TEXLDB"},
        TextureSample{SampleOpcode::projected, true, "PS 3 TEXLDP"}, TextureSample{SampleOpcode::biased, true, "PS 3 TEXLDB"},
    };
    constexpr std::array explicit_samples{
        TextureSample{SampleOpcode::gradient, true, "PS 3 TEXLDD"}, TextureSample{SampleOpcode::lod, true, "PS 3 TEXLDL"},
    };
    constexpr std::array dependent_ar_samples{
        TextureSample{SampleOpcode::dependent_ar, false, "PS 1.1 TEXREG2AR", 1},
        TextureSample{SampleOpcode::dependent_ar, false, "PS 1.2 TEXREG2AR", 2},
        TextureSample{SampleOpcode::dependent_ar, false, "PS 1.3 TEXREG2AR", 3},
        TextureSample{SampleOpcode::dependent_ar, false, "PS 1.3 TEXCOORD/TEXREG2AR", 3, true},
    };
    constexpr std::array dependent_gb_samples{
        TextureSample{SampleOpcode::dependent_gb, false, "PS 1.2 TEXREG2GB", 2},
        TextureSample{SampleOpcode::dependent_gb, false, "PS 1.3 TEXREG2GB", 3},
        TextureSample{SampleOpcode::dependent_gb, false, "PS 1.2 TEXCOORD/TEXREG2GB", 2, true},
        TextureSample{SampleOpcode::dependent_gb, false, "PS 1.3 TEXCOORD/TEXREG2GB", 3, true},
    };
    constexpr std::array dependent_dot_samples{
        TextureSample{SampleOpcode::dependent_dot, false, "PS 1.2 TEXDP3TEX", 2},
        TextureSample{SampleOpcode::dependent_dot, false, "PS 1.3 TEXDP3TEX _bx2", 3, false, true},
        TextureSample{SampleOpcode::dependent_dot, false, "PS 1.2 TEXCOORD/TEXDP3TEX", 2, true},
        TextureSample{SampleOpcode::dependent_dot, false, "PS 1.3 TEXCOORD/TEXDP3TEX _bx2", 3, true, true},
    };
    constexpr std::array dependent_matrix_samples{
        TextureSample{SampleOpcode::dependent_matrix, false, "PS 1.1 TEXM3X2TEX", 1},
        TextureSample{SampleOpcode::dependent_matrix, false, "PS 1.3 TEXM3X2TEX _bx2", 3, false, true},
        TextureSample{SampleOpcode::dependent_matrix, false, "PS 1.2 TEXCOORD/TEXM3X2TEX", 2, true},
        TextureSample{SampleOpcode::dependent_matrix, false, "PS 1.3 TEXCOORD/TEXM3X2TEX _bx2", 3, true, true},
    };
    verify_texture_controls(physical, device, debug, staging, *pass, *framebuffer, *color.image, readback,
                            implicit_samples);
    verify_texture_controls(physical, device, debug, staging, *pass, *framebuffer, *color.image, readback,
                            explicit_samples);
    verify_texture_controls(physical, device, debug, staging, *pass, *framebuffer, *color.image, readback,
                            dependent_ar_samples);
    verify_texture_controls(physical, device, debug, staging, *pass, *framebuffer, *color.image, readback,
                            dependent_gb_samples);
    verify_texture_controls(physical, device, debug, staging, *pass, *framebuffer, *color.image, readback,
                            dependent_dot_samples);
    verify_texture_controls(physical, device, debug, staging, *pass, *framebuffer, *color.image, readback,
                            dependent_matrix_samples);
}

std::string verify_adapter(VulkanValidationLog& validation) {
    constexpr std::array draw_tests{
        DrawTest{DrawShader::fixed_function, "fixed-function", {32, 128, 191, 255}, {128, 64, 128, 255}},
        // CRS gives (-y, x, 0). NRM scales z and w by 1 / length(xyz).
        DrawTest{DrawShader::vector_math, "CRS/NRM", {128, 64, 204, 255}, {64, 255, 111, 223}},
        // Red and blue are 2^-x. Green is -log2(z). Alpha verifies the negative-zero sentinel.
        DrawTest{DrawShader::exp_log, "EXP/LOG", {214, 106, 214, 255}, {128, 255, 128, 255}},
        // Red and alpha include the clamped exponent results; green and blue combine DST and lit lanes.
        DrawTest{DrawShader::distance_lighting, "DST/LIT", {120, 16, 96, 135}, {120, 32, 32, 135}},
        // The near viewport is half the seed's size, so slopes double in all four output channels.
        DrawTest{DrawShader::derivatives, "DSX/DSY", {32, 64, 16, 32}, {64, 128, 32, 64}},
        // Separately masked cosine and sine writes leave the replicated power in blue and alpha.
        DrawTest{DrawShader::power_trigonometry, "POW/SINCOS", {224, 174, 143, 143}, {247, 122, 64, 64}},
        DrawTest{DrawShader::partial_exp_log, "VS1 EXPP/LOGP", {128, 204, 214, 191}, {128, 32, 128, 128}},
        DrawTest{DrawShader::sm2_sincos, "SM2 SINCOS", {64, 36, 18, 191}, {101, 232, 116, 191}},
        DrawTest{DrawShader::legacy_texkill, "PS1 TEXKILL", {64, 128, 191, 255}, {255, 64, 128, 255}},
        DrawTest{DrawShader::texkill, "PS3 TEXKILL", {64, 128, 191, 255}, {255, 64, 128, 255}, true},
        DrawTest{DrawShader::masked_texkill, "PS3 TEXKILL.xyz", {64, 128, 191, 255}, {255, 64, 128, 255}},
        DrawTest{DrawShader::depth_output, "PS2 oDepth", {64, 128, 191, 255}, {255, 64, 128, 255}},
        // The far draw has v1.x = 0, so its zero denominator selects depth 1.
        DrawTest{DrawShader::texture_matrix_depth, "PS1.3 TEXM3X2DEPTH", {64, 128, 191, 255}, {255, 64, 128, 255}},
        DrawTest{DrawShader::texture_matrix_3x3, "PS1.3 TEXM3X3", {191, 128, 0, 255}, {128, 64, 255, 255}},
        DrawTest{DrawShader::sign, "VS3 SGN", {64, 191, 128, 64}, {128, 64, 128, 64}},
        DrawTest{DrawShader::texture_dot, "PS 1.2 TEXDP3", {128, 128, 128, 128}, {135, 135, 135, 135}},
        DrawTest{DrawShader::texture_dot_bx2, "PS 1.3 TEXDP3 _bx2", {32, 32, 32, 32}, {48, 48, 48, 48}},
        DrawTest{DrawShader::pixel_position, "PS3 VPOS", {}, {}},
    };
    const VulkanLoader loader;
    bool debug_enabled = false;
    const auto instance = loader.create_instance({}, &debug_enabled, &validation);
    const auto messenger = validation.watch(instance);
    const DebugUtils debug(debug_enabled);
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        if (const auto adapter = find_graphics_queue(physical)) {
            constexpr std::array formats{vk::Format::eD32SfloatS8Uint, vk::Format::eD24UnormS8Uint};
            constexpr auto required =
                vk::FormatFeatureFlagBits::eDepthStencilAttachment | vk::FormatFeatureFlagBits::eTransferSrc |
                vk::FormatFeatureFlagBits::eTransferDst;
            bool verified = false;
            for (const auto format : formats) {
                if ((physical.getFormatProperties(format).optimalTilingFeatures & required) == required) {
                    for (const auto& test : draw_tests) {
                        verify_draw(physical, adapter->queue_family, debug, format, test);
                        std::printf("PASS: all 64 color, depth and stencil pixels matched for %s on %s\n",
                                    test.label, vk::to_string(format).c_str());
                    }
                    verified = true;
                }
            }
            if (!verified) {
                continue;
            }
            return adapter->properties.deviceName.data();
        }
    }
    throw std::runtime_error("No Vulkan 1.3 graphics queue for translated draw");
}

} // namespace

int main() {
    try {
        VulkanValidationLog validation;
        const auto adapter = verify_adapter(validation);
        validation.require_clean();
        std::printf("PASS: translated D3D9 pipeline reuse, variants, LRU eviction and retained draws on %s\n",
                    adapter.c_str());
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Translated draw failed: %s\n", error.what());
        return 1;
    }
}
