#include "vulkan_d3d9_surfaces.hpp"
#include "vulkan_smoke.hpp"
#include "x86_abi.hpp"

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace {

using namespace pirates;
using namespace pirates::smoke;
using Access = vk::AccessFlagBits2;
using Stage = vk::PipelineStageFlagBits2;
using Layout = vk::ImageLayout;

constexpr vk::Extent2D output_size{4, 4};
using Pixels = std::array<std::uint32_t, output_size.width * output_size.height>;
struct PackedPair {
    std::uint32_t color;
    std::uint32_t depth;
};
constexpr std::array<PackedPair, 6> packed_pairs{{
    {D3DFMT_R5G6B5, D3DFMT_D16}, {D3DFMT_R5G6B5, D3DFMT_D24S8}, {D3DFMT_R5G6B5, D3DFMT_D24X8},
    {D3DFMT_X1R5G5B5, D3DFMT_D16}, {D3DFMT_X1R5G5B5, D3DFMT_D24S8}, {D3DFMT_X1R5G5B5, D3DFMT_D24X8},
}};

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct VulkanRefreshProbe final : Win32D3d9RefreshScheduler {
    std::chrono::nanoseconds elapsed() const noexcept override { return now; }

    bool wait_until(std::chrono::nanoseconds deadline) override {
        waits.push_back(deadline);
        now = deadline;
        return true;
    }

    std::chrono::nanoseconds now{};
    std::vector<std::chrono::nanoseconds> waits;
};

std::optional<VulkanD3d9Blit> guest_blits(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                        const std::shared_ptr<VulkanValidationLog>& owning_bridge_validation = {},
                                        std::optional<std::uint32_t> fullscreen_queue = {}, bool refresh_paced = false) {
    constexpr std::uint32_t base = 0x00700000;
    constexpr std::uint32_t parameters = base + 0x100;
    constexpr std::uint32_t device_out = base + 0x180;
    constexpr std::uint32_t source_out = device_out + 4;
    constexpr std::uint32_t destination_out = device_out + 8;
    constexpr std::uint32_t rectangle = base + 0x190;
    constexpr std::uint32_t alias_source = rectangle + 16;
    constexpr std::uint32_t description_out = base + 0x200;
    constexpr std::uint32_t return_address = 0x00401234;
    constexpr std::uint32_t arena_offset = 0x1000;
    constexpr std::uint32_t arena_size = 0x7000;
    std::array<std::byte, arena_offset + arena_size> bytes{};
    const std::array<X86MemoryRegion, 1> regions{{{base, bytes}}};
    const X86Memory memory(regions);

    std::optional<VulkanD3d9Blit> queued;
    std::vector<Win32D3d9Frame> frames;
    unsigned scheduled{};
    const auto capture = [&](VulkanD3d9Blit blit) -> std::uint32_t {
        require(blit.source->description().format == vk::Format::eB8G8R8A8Unorm &&
                    blit.source->description().extent == vk::Extent2D{1, 1} &&
                    blit.destination->description().extent == output_size &&
                    blit.source_layout == Layout::eTransferSrcOptimal &&
                    blit.destination_layout == Layout::eTransferDstOptimal,
                "D3D9 backend lost scheduled surface metadata or layouts");
        if (++scheduled == 1) {
            return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
        }
        require(!queued, "Received an unexpected guest StretchRect");
        queued.emplace(std::move(blit));
        return S_OK;
    };
    const Win32D3d9FrameSink sink = [&](Win32D3d9Frame frame) { frames.push_back(std::move(frame)); return true; };
    constexpr Win32D3d9DisplayMode desktop{640, 480, 75, D3DFMT_X8R8G8B8};
    const auto scheduler = refresh_paced ? std::make_shared<VulkanRefreshProbe>() : nullptr;
    const Win32D3d9HeadlessFullscreen fullscreen{{4, 4, 60, D3DFMT_X8R8G8B8}, 0x3468, scheduler};
    std::shared_ptr<Win32D3d9> bridge;
    if (refresh_paced) {
        auto virtual_mode = fullscreen;
        virtual_mode.guest_window = 0;
        virtual_mode.guest_window_is_live = [token = fullscreen.guest_window](std::uint32_t window) { return window == token; };
        bridge = make_vulkan_d3d9_headless_fullscreen(base + arena_offset, arena_size, owning_bridge_validation,
                                                      std::move(virtual_mode), sink);
    } else if (fullscreen_queue) {
        bridge = std::make_shared<Win32D3d9>(base + arena_offset, arena_size,
            std::make_shared<VulkanD3d9Surfaces>(physical, device, *fullscreen_queue), Win32D3d9AdapterIdentity{},
            std::vector{desktop, fullscreen.mode}, desktop, sink, fullscreen);
    } else if (owning_bridge_validation) {
        bridge = make_vulkan_d3d9_bridge(base + arena_offset, arena_size, owning_bridge_validation, sink);
    } else {
        bridge = std::make_shared<Win32D3d9>(base + arena_offset, arena_size,
                                           std::make_shared<VulkanD3d9Surfaces>(physical, device, capture));
    }
    Win32Thunks thunks(std::filesystem::current_path(), {}, {}, {.d3d9 = std::move(bridge)});

    const auto put = [&](std::uint32_t address, std::uint32_t value) {
        x86_abi::write32(memory.write(address, 4), 0, value);
    };
    const auto get = [&](std::uint32_t address) { return x86_abi::read32(memory.read(address, 4)); };
    const auto call = [&](std::uint32_t entry, std::initializer_list<std::uint32_t> args) {
        put(base, return_address);
        auto stack_end = base + 4;
        for (const auto value : args) {
            put(stack_end, value);
            stack_end += 4;
        }
        X86ThreadState cpu{.esp = base, .eip = entry};
        require(thunks.invoke(cpu, memory) && cpu.eip == return_address && cpu.esp == stack_end,
                "D3D9 guest stdcall did not finish");
        return cpu.eax;
    };
    const auto method = [&](std::uint32_t object, std::uint32_t slot) { return get(get(object) + slot * 4); };
    const auto factory = call(Win32D3d9::imports().front().guest_address, {32});
    require(factory != 0, "Guest Direct3DCreate9 failed");
    const auto matches_mode = [&](const Win32D3d9DisplayMode& mode) {
        return get(description_out) == mode.width && get(description_out + 4) == mode.height &&
               get(description_out + 8) == mode.refresh_rate && get(description_out + 12) == mode.format;
    };
    if (refresh_paced) {
        require(call(method(factory, 6), {factory, 0, fullscreen.mode.format}) == 1 &&
                    call(method(factory, 7), {factory, 0, fullscreen.mode.format, 0, description_out}) == S_OK &&
                    matches_mode(fullscreen.mode) &&
                    call(method(factory, 7), {factory, 0, fullscreen.mode.format, 1, description_out}) ==
                        static_cast<std::uint32_t>(D3DERR_INVALIDCALL) &&
                    call(method(factory, 8), {factory, 0, description_out}) == S_OK && matches_mode(fullscreen.mode),
                "The Vulkan headless factory did not expose exactly the chosen virtual mode");
    }
    if (fullscreen_queue) {
        require(call(method(factory, 9), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_X8R8G8B8, 0}) == S_OK &&
                    call(method(factory, 11), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, 0, description_out}) == S_OK &&
                    get(description_out) == 1,
                "Actual Vulkan backend could not expose its virtual fullscreen caps");
    }
    if (owning_bridge_validation) {
        const auto supports = [&](std::uint32_t usage, std::uint32_t format) {
            return call(method(factory, 10), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, usage, D3DRTYPE_SURFACE,
                                             format}) == S_OK;
        };
        for (const auto [color_format, depth_format] : packed_pairs) {
            if (fullscreen_queue || !supports(D3DUSAGE_RENDERTARGET, color_format) ||
                !supports(D3DUSAGE_DEPTHSTENCIL, depth_format)) {
                continue;
            }
            const std::array<std::uint32_t, 14> packed_params{
                4, 4, color_format, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, depth_format, 0, 0, 0,
            };
            for (std::uint32_t index = 0; index < packed_params.size(); ++index) {
                put(parameters + 4 * index, packed_params[index]);
            }
            require(call(method(factory, 9), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, color_format, 1}) == S_OK &&
                        call(method(factory, 12), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, color_format,
                                                   depth_format}) == S_OK &&
                        call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                                   parameters, device_out}) == S_OK,
                    "Windowed packed guest device could not create its advertised color/depth pair");
            const auto packed_device = get(device_out);
            require(call(method(packed_device, 38), {packed_device, 0, source_out}) == S_OK &&
                        call(method(packed_device, 40), {packed_device, destination_out}) == S_OK,
                    "Windowed packed guest device lost an implicit attachment");
            const auto packed_color = get(source_out);
            const auto packed_depth = get(destination_out);
            const auto before = frames.size();
            require(call(method(packed_color, 12), {packed_color, description_out}) == S_OK &&
                        get(description_out) == color_format &&
                        call(method(packed_depth, 12), {packed_depth, description_out}) == S_OK &&
                        get(description_out) == depth_format &&
                        call(method(packed_device, 17), {packed_device, 0, 0, 0, 0}) == S_OK && frames.size() == before + 1 &&
                        frames.back().guest_format == color_format && frames.back().bgra.size() == sizeof(Pixels),
                    "Windowed packed guest device lost its exact descriptors or owned frame");
            for (std::size_t index = 0; index < sizeof(Pixels); index += 4) {
                require(x86_abi::read32(frames.back().bgra, index) == 0xff000000u,
                        "Guest packed color clear did not present as opaque BGRA black");
            }
            require(call(method(packed_color, 2), {packed_color}) == 0 && call(method(packed_depth, 2), {packed_depth}) == 0 &&
                        call(method(packed_device, 2), {packed_device}) == 0,
                    "Windowed packed guest device retained implicit attachments");
            std::printf("PASS: guest packed windowed Vulkan device color %u depth %u presented 16 opaque clear pixels\n",
                        color_format, depth_format);
            for (std::uint32_t index = 0; index < packed_params.size(); ++index) {
                put(parameters + 4 * index, 0);
            }
        }
        for (const auto depth_format : std::array<std::uint32_t, 2>{D3DFMT_D16, D3DFMT_D24X8}) {
            if (fullscreen_queue || !supports(D3DUSAGE_DEPTHSTENCIL, depth_format)) {
                continue;
            }
            constexpr std::array<std::uint32_t, 2> color_formats{D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8};
            for (const auto format : color_formats) {
                if (!supports(D3DUSAGE_RENDERTARGET, format)) {
                    continue;
                }
                const std::array<std::uint32_t, 14> depth_only{
                    4, 4, format, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, depth_format,
                    D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, 0,
                };
                for (std::uint32_t index = 0; index < depth_only.size(); ++index) {
                    put(parameters + 4 * index, depth_only[index]);
                }
                require(call(method(factory, 12), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, format, depth_format}) ==
                            S_OK &&
                            call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                                       parameters, device_out}) == S_OK,
                        "Owned Vulkan did not create its advertised windowed depth-only pair");
                const auto depth_device = get(device_out);
                require(call(method(depth_device, 40), {depth_device, destination_out}) == S_OK &&
                            call(method(depth_device, 38), {depth_device, 0, source_out}) == S_OK,
                        "Guest could not obtain its depth and color attachments");
                const auto depth = get(destination_out);
                const auto color = get(source_out);
                require(call(method(depth, 12), {depth, description_out}) == S_OK &&
                            get(description_out) == depth_format && get(description_out + 8) == D3DUSAGE_DEPTHSTENCIL &&
                            call(method(color, 12), {color, description_out}) == S_OK && get(description_out) == format &&
                            call(method(color, 13), {color, description_out, 0, 0}) == S_OK &&
                            get(description_out) == 16,
                        "Windowed guest depth-only pair lost its exact descriptors or lock pitch");
                const auto bits = get(description_out + 4);
                const auto opacity = format == D3DFMT_X8R8G8B8 ? 0xff000000u : 0u;
                const auto pixel = [](std::uint32_t index) { return 0x1376a912u + index * 0x01010101u; };
                for (std::uint32_t index = 0; index < 16; ++index) {
                    require(get(bits + 4 * index) == opacity, "Depth-only companion color clear had the wrong alpha");
                    put(bits + 4 * index, pixel(index));
                }
                const auto before = frames.size();
                require(call(method(color, 14), {color}) == S_OK &&
                            call(method(depth_device, 17), {depth_device, 0, 0, 0, 0}) == S_OK && frames.size() == before + 1 &&
                            frames.back().guest_format == format && frames.back().bgra.size() == sizeof(Pixels),
                        "Windowed guest depth-only pair lost its uploaded frame");
                for (std::uint32_t index = 0; index < 16; ++index) {
                    require(x86_abi::read32(frames.back().bgra, 4 * index) == (pixel(index) | opacity),
                            "Windowed guest depth-only pair presented a wrong color pixel");
                }
                if (depth_format == D3DFMT_D24X8) {
                    require(call(method(depth_device, 29), {depth_device, 4, 4, depth_format, 0, 0, 0, destination_out, 0}) ==
                                S_OK,
                            "Windowed guest could not allocate a D24X8 depth copy destination");
                    const auto standalone = get(destination_out);
                    require(call(method(depth_device, 34), {depth_device, depth, 0, standalone, 0, D3DTEXF_NONE}) == S_OK &&
                                call(method(standalone, 2), {standalone}) == 0,
                            "Windowed guest could not copy its initialized D24X8 depth");
                }
                require(call(method(color, 2), {color}) == 0 && call(method(depth, 2), {depth}) == 0 &&
                            call(method(depth_device, 2), {depth_device}) == 0,
                        "Windowed guest depth-only device retained attachments");
                std::printf("PASS: guest %s/%s Vulkan pair presented 16 exact %s pixels\n",
                            format == D3DFMT_X8R8G8B8 ? "X8" : "A8", depth_format == D3DFMT_D16 ? "D16" : "D24X8",
                            format == D3DFMT_X8R8G8B8 ? "opaque" : "alpha-preserving");
                for (std::uint32_t index = 0; index < depth_only.size(); ++index) {
                    put(parameters + 4 * index, 0);
                }
            }
        }
        if (supports(D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8) && supports(D3DUSAGE_DEPTHSTENCIL, D3DFMT_D24S8)) {
            constexpr std::array<std::uint32_t, 2> color_formats{D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8};
            for (const auto format : color_formats) {
                if (fullscreen_queue && format != D3DFMT_X8R8G8B8) {
                    continue;
                }
                require(call(method(factory, 12), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, format,
                                                 D3DFMT_D24S8}) == S_OK, "Owned bridge did not expose the tested pair");
                const std::array<std::uint32_t, 14> paired{
                    4, 4, format, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8,
                    D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, 0,
                };
                for (std::size_t index = 0; index < paired.size(); ++index) {
                    put(parameters + 4 * static_cast<std::uint32_t>(index), paired[index]);
                }
                constexpr std::uint32_t multithreaded = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED;
                static_assert(multithreaded == 0x24);
                const std::uint32_t behavior = format == D3DFMT_X8R8G8B8 ? multithreaded : D3DCREATE_SOFTWARE_VERTEXPROCESSING;
                require(call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, 0, behavior,
                                                 parameters, device_out}) == S_OK, "Owned Vulkan auto-depth CreateDevice failed");
                const auto paired_device = get(device_out);
                require(call(method(paired_device, 38), {paired_device, 0, source_out}) == S_OK &&
                            call(method(paired_device, 40), {paired_device, destination_out}) == S_OK,
                        "Owned windowed device did not expose its cleared pair");
                const auto paired_color = get(source_out);
                const auto paired_depth = get(destination_out);
                require(paired_color != 0 && call(method(paired_color, 12), {paired_color, description_out}) == S_OK &&
                            get(description_out) == format, "Owned Vulkan surface lost its guest color format");
                const auto before = frames.size();
                require(call(method(paired_device, 17), {paired_device, 0, 0, 0, 0}) == S_OK &&
                            call(method(paired_device, 17), {paired_device, 0, 0, 0, 0}) == S_OK && frames.size() == before + 2,
                        "Implicit surface did not deliver both guest Presents");
                const auto lock = [&](std::uint32_t flags) {
                    require(call(method(paired_color, 13), {paired_color, description_out, 0, flags}) == S_OK &&
                                get(description_out) == 16, "Vulkan backbuffer LockRect returned an invalid pitch");
                    const auto bits = get(description_out + 4);
                    require(bits == base + arena_offset + arena_size - sizeof(Pixels), "Guest lock escaped its checked arena");
                    return bits;
                };
                const auto unlock = [&] {
                    require(call(method(paired_color, 14), {paired_color}) == S_OK, "Vulkan backbuffer UnlockRect failed");
                };
                const auto pixel = [](std::uint32_t index) { return 0x10705030u + index * 0x01010101u; };
                const auto expected = [&](std::uint32_t index) {
                    return format == D3DFMT_X8R8G8B8 ? pixel(index) | 0xff000000u : pixel(index);
                };
                std::uint32_t standalone{};
                const auto stretch = [&](std::uint32_t from, std::uint32_t to) {
                    return call(method(paired_device, 34), {paired_device, from, 0, to, 0, D3DTEXF_NONE});
                };
                if (format == D3DFMT_X8R8G8B8) {
                    require(supports(D3DUSAGE_RENDERTARGET, format) &&
                                call(method(paired_device, 28), {paired_device, 4, 4, format, 0, 0, 0, source_out, 0}) == S_OK,
                            "Owned Vulkan did not support the standalone X8 render-target query and allocation");
                    standalone = get(source_out);
                    require(call(method(standalone, 12), {standalone, description_out}) == S_OK &&
                                get(description_out) == format && stretch(standalone, paired_color) == S_OK,
                            "Standalone X8 did not retain its format or copy opaque initialized pixels");
                }
                auto bits = lock(0);
                for (std::uint32_t index = 0; index < 16; ++index) {
                    require(get(bits + 4 * index) == (format == D3DFMT_X8R8G8B8 ? 0xff000000u : 0u),
                            "Vulkan-to-guest LockRect lost the initialized color contents");
                    put(bits + 4 * index, pixel(index));
                }
                require(call(method(paired_device, 17), {paired_device, 0, 0, 0, 0}) ==
                            static_cast<std::uint32_t>(D3DERR_INVALIDCALL), "Present read a locked backbuffer");
                unlock();
                if (standalone) {
                    require(stretch(paired_color, standalone) == S_OK, "Could not write the standalone X8 target");
                    bits = lock(0);
                    for (std::uint32_t index = 0; index < 16; ++index) {
                        put(bits + 4 * index, 0x11552211u);
                    }
                    unlock();
                    require(stretch(standalone, paired_color) == S_OK && call(method(standalone, 2), {standalone}) == 0,
                            "Could not restore the authored pixels from the standalone X8 target");
                }
                bits = lock(D3DLOCK_READONLY);
                for (std::uint32_t index = 0; index < 16; ++index) {
                    require(get(bits + 4 * index) == expected(index), "Guest-to-Vulkan lock upload changed an exact pixel");
                }
                unlock();
                require(call(method(paired_device, 17), {paired_device, 0, 0, 0, 0}) == S_OK && frames.size() == before + 3,
                        "Guest Present could not deliver the uploaded backbuffer");
                for (const auto depth : std::array<std::uint32_t, 3>{D3DFMT_D16, D3DFMT_D24S8, D3DFMT_D24X8}) {
                    if (fullscreen_queue || format != D3DFMT_X8R8G8B8 ||
                        !supports(D3DUSAGE_RENDERTARGET, D3DFMT_A8) || !supports(D3DUSAGE_DEPTHSTENCIL, depth)) {
                        continue;
                    }
                    const auto before_clear_present = frames.size();
                    const auto unchanged = frames.back().bgra;
                    const bool has_stencil = depth == D3DFMT_D24S8;
                    constexpr std::uint32_t color_depth_flags = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER;
                    require(call(method(paired_device, 28), {paired_device, 4, 4, D3DFMT_A8, 0, 0, 0, source_out, 0}) == S_OK &&
                                call(method(paired_device, 29), {paired_device, 4, 4, depth, 0, 0, 0,
                                                                destination_out, 0}) == S_OK,
                            "Could not create the standalone A8/depth clear targets");
                    const auto explicit_color = get(source_out);
                    const auto explicit_depth = get(destination_out);
                    require(call(method(paired_device, 37), {paired_device, 0, explicit_color}) == S_OK &&
                                call(method(paired_device, 39), {paired_device, explicit_depth}) == S_OK &&
                                call(method(paired_device, 43), {paired_device, 0, 0,
                                    color_depth_flags | (has_stencil ? D3DCLEAR_STENCIL : 0u),
                                    0x11223344u, std::bit_cast<std::uint32_t>(1.0f), has_stencil ? 0x5au : 0u}) == S_OK &&
                                call(method(paired_device, 43), {paired_device, 0, 0, color_depth_flags,
                                                            0xcbee5017u, std::bit_cast<std::uint32_t>(0.25f), 0}) == S_OK,
                            "Could not bind and clear the explicit Vulkan A8/depth pair");
                    require(call(method(paired_device, 17), {paired_device, 0, 0, 0, 0}) == S_OK &&
                                frames.size() == before_clear_present + 1 && frames.back().bgra == unchanged,
                            "Clearing explicit attachments changed the implicit backbuffer");
                    require(call(method(paired_device, 37), {paired_device, 0, paired_color}) == S_OK &&
                                call(method(paired_device, 39), {paired_device, paired_depth}) == S_OK &&
                                call(method(explicit_color, 2), {explicit_color}) == 0 &&
                                call(method(explicit_depth, 2), {explicit_depth}) == 0,
                            "Restoring implicit bindings retained the explicit A8/depth objects");
                    std::printf("PASS: explicit guest A8/depth format %u clears left the implicit X8 backbuffer unchanged\n",
                                static_cast<unsigned>(depth));
                }
                require(paired_color != 0 && paired_depth != 0 && paired_color != paired_depth &&
                            call(method(paired_device, 2), {paired_device}) == 2 &&
                            call(method(paired_color, 2), {paired_color}) == 0 &&
                            call(method(paired_depth, 2), {paired_depth}) == 0,
                        "Owned implicit surfaces did not release their device pins");
                const auto alpha = format == D3DFMT_X8R8G8B8 ? std::byte{0xff} : std::byte{0};
                for (std::size_t index = before; index < before + 2; ++index) {
                    const auto& frame = frames[index];
                    require(frame.width == 4 && frame.height == 4 && frame.guest_format == format &&
                                frame.bgra.size() == sizeof(Pixels), "Presented frame lost format, shape or size after release");
                    for (std::size_t byte = 0; byte < frame.bgra.size(); ++byte) {
                        require(frame.bgra[byte] == (byte % 4 == 3 ? alpha : std::byte{0}),
                                "Guest Present returned incorrect raw Vulkan BGRA bytes");
                    }
                }
                const auto& upload = frames.back();
                require(upload.guest_format == format && upload.bgra.size() == sizeof(Pixels), "Uploaded frame lost its format");
                for (std::uint32_t index = 0; index < 16; ++index) {
                    require(x86_abi::read32(upload.bgra, 4 * index) == expected(index), "Presented upload lost the exact BGRA payload");
                }
                if (standalone) {
                    std::puts("PASS: standalone X8 Vulkan render target blits restored 16 exact opaque pixels");
                }

                put(parameters + 12, 2);
                auto focus = 0u;
                if (fullscreen_queue) {
                    focus = fullscreen.guest_window;
                    put(parameters + 28, focus);
                    put(parameters + 32, 0);
                    put(parameters + 52, refresh_paced ? D3DPRESENT_INTERVAL_TWO : D3DPRESENT_INTERVAL_ONE);
                    require(call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, focus, behavior, parameters, device_out}) ==
                                static_cast<std::uint32_t>(D3DERR_INVALIDCALL) && !get(device_out),
                            "Virtual fullscreen accepted an unsupported refresh interval");
                    put(parameters + 52, refresh_paced ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE);
                }
                require(call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, focus, behavior, parameters, device_out}) == S_OK,
                        "Owned Vulkan two-buffer lockable device creation failed");
                const auto dual = get(device_out);
                constexpr auto factory_caps = description_out + 0x200;
                require(call(method(factory, 14), {factory, 0, D3DDEVTYPE_HAL, factory_caps}) == S_OK &&
                            call(method(dual, 7), {dual, description_out}) == S_OK &&
                            std::memcmp(memory.read(factory_caps, sizeof(D3DCAPS9)).data(),
                                        memory.read(description_out, sizeof(D3DCAPS9)).data(), sizeof(D3DCAPS9)) == 0,
                        "Vulkan device did not return the same capabilities as its HAL factory");
                if (fullscreen_queue) {
                    const auto intervals = D3DPRESENT_INTERVAL_IMMEDIATE | (refresh_paced ? D3DPRESENT_INTERVAL_ONE : 0u);
                    require(get(description_out + offsetof(D3DCAPS9, PresentationIntervals)) == intervals,
                            "Vulkan fullscreen device reported the wrong proven presentation intervals");
                }
                const auto get_buffer = [&](std::uint32_t index) {
                    require(call(method(dual, 18), {dual, 0, index, D3DBACKBUFFER_TYPE_MONO, source_out}) == S_OK,
                            "GetBackBuffer rejected an index in the Vulkan pair");
                    return get(source_out);
                };
                const auto buffers = std::array{get_buffer(0), get_buffer(1)};
                put(description_out, 0xa5a5a5a5);
                require(call(method(dual, 104), {dual, 0}) == S_OK &&
                            call(method(dual, 104), {dual, buffers[0]}) == static_cast<std::uint32_t>(D3DERR_INVALIDCALL) &&
                            call(method(dual, 105), {dual, description_out}) == S_OK && get(description_out) == 0,
                        "Vulkan device did not retain an unbound index stream");
                std::array<std::uint32_t, 2> locked_bits{};
                for (std::uint32_t index = 0; index < buffers.size(); ++index) {
                    require(call(method(buffers[index], 13), {buffers[index], description_out, 0, 0}) == S_OK &&
                                get(description_out) == 16, "Could not lock both independent Vulkan backbuffers");
                    locked_bits[index] = get(description_out + 4);
                }
                require(locked_bits[0] == locked_bits[1] + sizeof(Pixels), "Vulkan guest lock spans overlapped");
                constexpr std::uint32_t second_offset = 0x150f0a05u;
                for (std::uint32_t index = 0; index < 16; ++index) {
                    put(locked_bits[0] + 4 * index, pixel(index));
                    put(locked_bits[1] + 4 * index, pixel(index) + second_offset);
                }
                require(call(method(buffers[0], 14), {buffers[0]}) == S_OK &&
                            call(method(dual, 17), {dual, 0, 0, 0, 0}) == static_cast<std::uint32_t>(D3DERR_INVALIDCALL) &&
                            call(method(buffers[1], 14), {buffers[1]}) == S_OK,
                        "The second outstanding lock did not block Vulkan Present");
                const auto before_cycle = frames.size();
                for (std::size_t turn = 0; turn < 3; ++turn) {
                    require(call(method(dual, 17), {dual, 0, 0, 0, 0}) == S_OK && get_buffer(0) == buffers[0] &&
                                get_buffer(1) == buffers[1] && call(method(buffers[0], 2), {buffers[0]}) == 1 &&
                                call(method(buffers[1], 2), {buffers[1]}) == 1 &&
                                frames.size() == before_cycle + turn + 1, "Vulkan discard rotation lost a stable COM identity");
                    const auto& frame = frames.back();
                    require(frame.guest_format == format && frame.bgra.size() == sizeof(Pixels),
                            "Vulkan discard rotation lost frame format or shape");
                    for (std::uint32_t index = 0; index < 16; ++index) {
                        const auto written = turn == 2 ? 0u : pixel(index) + (turn == 1 ? second_offset : 0u);
                        const auto value = format == D3DFMT_X8R8G8B8 ? written | 0xff000000u : written;
                        require(x86_abi::read32(frame.bgra, 4 * index) == value,
                                "Vulkan discard sequence did not present the correct backing image");
                    }
                }
                constexpr std::size_t draw_frames = 4;
                constexpr std::size_t gamma_frames = 4;
                if (fullscreen_queue) {
                    const auto depth_surface = [&] {
                        require(call(method(dual, 40), {dual, destination_out}) == S_OK,
                                "Virtual fullscreen lost its shared depth attachment");
                        return get(destination_out);
                    };
                    const auto shared_depth = depth_surface();
                    require(call(method(dual, 89), {dual, D3DFVF_XYZRHW | D3DFVF_DIFFUSE}) == S_OK,
                            "Could not configure virtual fullscreen UP geometry");
                    constexpr auto invalid = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
                    constexpr auto vertex_data = base + 0x600;
                    const auto draw_range = [&](float left, float right, float z, std::uint32_t color,
                                                std::uint32_t status = S_OK) {
                        constexpr float top = -0.5f;
                        constexpr float bottom = 3.5f;
                        const std::array points{std::pair{left, top}, std::pair{right, top}, std::pair{left, bottom},
                                                std::pair{left, bottom}, std::pair{right, top}, std::pair{right, bottom}};
                        auto offset = vertex_data;
                        for (const auto& [x, y] : points) {
                            put(offset, std::bit_cast<std::uint32_t>(x));
                            put(offset + 4, std::bit_cast<std::uint32_t>(y));
                            put(offset + 8, std::bit_cast<std::uint32_t>(z));
                            put(offset + 12, std::bit_cast<std::uint32_t>(1.0f));
                            put(offset + 16, color);
                            offset += 20;
                        }
                        require(call(method(dual, 41), {dual}) == S_OK &&
                                    call(method(dual, 83), {dual, D3DPT_TRIANGLELIST, 2, vertex_data, 20}) == status &&
                                    call(method(dual, 42), {dual}) == S_OK,
                                "Virtual fullscreen draw returned the wrong status");
                    };
                    constexpr auto red = 0x127e2311u;
                    constexpr auto blue = 0x25ac07b1u;
                    constexpr auto green = 0x1b3fa629u;
                    constexpr auto rejected = 0x10d025a6u;
                    require(call(method(buffers[0], 13), {buffers[0], description_out, 0, D3DLOCK_READONLY}) == S_OK,
                            "Could not lock the active virtual fullscreen backing");
                    draw_range(-0.5f, 1.5f, 0.125f, rejected, invalid);
                    require(call(method(buffers[0], 14), {buffers[0]}) == S_OK,
                            "Could not unlock the active virtual fullscreen backing");
                    const auto before_draws = frames.size();
                    for (std::size_t turn = 0; turn < draw_frames; ++turn) {
                        if (turn == 0) {
                            draw_range(-0.5f, 1.5f, 0.25f, red);
                        } else if (turn == 1) {
                            draw_range(-0.5f, 1.5f, 0.75f, rejected);
                            draw_range(1.5f, 3.5f, 0.375f, blue);
                        } else if (turn == 2) {
                            draw_range(-0.5f, 1.5f, 0.5f, rejected);
                            draw_range(1.5f, 3.5f, 0.125f, green);
                        } else {
                            draw_range(-0.5f, 3.5f, 0.5f, rejected);
                        }
                        require(call(method(dual, 17), {dual, 0, 0, 0, 0}) == S_OK &&
                                    get_buffer(0) == buffers[0] && get_buffer(1) == buffers[1] &&
                                    depth_surface() == shared_depth && call(method(shared_depth, 2), {shared_depth}) == 1 &&
                                    call(method(buffers[0], 2), {buffers[0]}) == 1 &&
                                    call(method(buffers[1], 2), {buffers[1]}) == 1 && frames.size() == before_draws + turn + 1,
                                "Virtual fullscreen draw and present changed an attachment identity");
                        const auto& frame = frames.back();
                        require(frame.guest_format == D3DFMT_X8R8G8B8 && frame.width == 4 && frame.height == 4 &&
                                    frame.bgra.size() == sizeof(Pixels), "Virtual fullscreen UP frame lost its shape or format");
                        for (std::uint32_t index = 0; index < 16; ++index) {
                            const bool left = index % 4 < 2;
                            auto expected_color = turn == 2 ? 0u : pixel(index) + (turn == 1 ? second_offset : 0u);
                            if ((turn == 0 || turn == 3) && left) {
                                expected_color = red;
                            } else if (turn == 1 && !left) {
                                expected_color = blue;
                            } else if (turn == 2 && !left) {
                                expected_color = green;
                            }
                            require(x86_abi::read32(frame.bgra, index * 4) == (expected_color | 0xff000000u),
                                    "Virtual fullscreen UP draw lost rotated color, opaque alpha or shared depth");
                        }
                    }
                    require(call(method(shared_depth, 2), {shared_depth}) == 0,
                            "Virtual fullscreen UP draw retained an extra depth reference");
                    std::puts("PASS: four virtual X8 DrawPrimitiveUP frames preserved rotating color, opaque alpha, locked rejection and shared depth");
                    if (refresh_paced) {
                        constexpr auto ramp_address = base + 0x700;
                        constexpr auto guard = 0x4921ad83u;
                        D3DGAMMARAMP identity{};
                        D3DGAMMARAMP ramp{};
                        for (std::uint32_t value = 0; value < 256; ++value) {
                            identity.red[value] = identity.green[value] = identity.blue[value] = static_cast<WORD>(value * 257);
                            ramp.red[value] = static_cast<WORD>(((255 - value) << 8) | 0xe9u);
                            ramp.green[value] = static_cast<WORD>(((value ^ 0x5au) << 8) | 0x37u);
                            ramp.blue[value] = static_cast<WORD>((((3 * value + 0x21u) & 0xffu) << 8) | 0xabu);
                        }
                        const auto load_ramp = [&](const D3DGAMMARAMP& input) {
                            std::memcpy(memory.write(ramp_address, sizeof(input)).data(), &input, sizeof(input));
                        };
                        const auto check_ramp = [&](const D3DGAMMARAMP& expected) {
                            std::ranges::fill(memory.write(ramp_address, sizeof(expected)), std::byte{0x7a});
                            static_cast<void>(call(method(dual, 22), {dual, 0, ramp_address}));
                            require(std::memcmp(memory.read(ramp_address, sizeof(expected)).data(), &expected, sizeof(expected)) == 0 &&
                                        get(ramp_address - 4) == guard && get(ramp_address + sizeof(expected)) == guard,
                                    "Virtual gamma Get lost a 16-bit ramp value or overwrote a guest guard");
                        };
                        put(ramp_address - 4, guard);
                        put(ramp_address + sizeof(ramp), guard);
                        check_ramp(identity);
                        load_ramp(ramp);
                        static_cast<void>(call(method(dual, 21), {dual, 0, D3DSGR_NO_CALIBRATION, ramp_address}));
                        check_ramp(ramp);

                        const auto raw = [&](std::uint32_t index, std::size_t turn) {
                            return (pixel(index) + static_cast<std::uint32_t>(turn) * second_offset) | 0xff000000u;
                        };
                        const auto corrected = [&](std::uint32_t value) {
                            const auto red_value = static_cast<std::uint32_t>(ramp.red[(value >> 16) & 0xffu] >> 8);
                            const auto green_value = static_cast<std::uint32_t>(ramp.green[(value >> 8) & 0xffu] >> 8);
                            const auto blue_value = static_cast<std::uint32_t>(ramp.blue[value & 0xffu] >> 8);
                            return (value & 0xff000000u) | (red_value << 16) | (green_value << 8) | blue_value;
                        };
                        const auto gamma_begin = frames.size();
                        for (std::size_t turn = 0; turn < gamma_frames; ++turn) {
                            const bool restored = turn + 1 == gamma_frames;
                            require(call(method(buffers[0], 13), {buffers[0], description_out, 0,
                                        restored ? D3DLOCK_READONLY : 0u}) == S_OK && get(description_out) == 16,
                                    "Could not lock the gamma fixture's Vulkan storage");
                            const auto address = get(description_out + 4);
                            for (std::uint32_t index = 0; index < 16; ++index) {
                                if (restored) {
                                    require(get(address + 4 * index) == raw(index, 0),
                                            "Gamma processing mutated the previously presented Vulkan image");
                                } else {
                                    put(address + 4 * index, raw(index, turn));
                                }
                            }
                            require(call(method(buffers[0], 14), {buffers[0]}) == S_OK, "Could not unlock gamma fixture storage");
                            if (restored) {
                                load_ramp(identity);
                                static_cast<void>(call(method(dual, 21), {dual, 0, D3DSGR_CALIBRATE, ramp_address}));
                                check_ramp(identity);
                            }
                            require(call(method(dual, 17), {dual, 0, 0, 0, 0}) == S_OK &&
                                        frames.size() == gamma_begin + turn + 1 && frames.back().width == 4 &&
                                        frames.back().height == 4 && frames.back().guest_format == D3DFMT_X8R8G8B8 &&
                                        frames.back().bgra.size() == sizeof(Pixels),
                                    "Virtual gamma Present lost a Vulkan frame");
                            for (std::uint32_t index = 0; index < 16; ++index) {
                                const auto value = restored ? raw(index, 0) : corrected(raw(index, turn));
                                require(x86_abi::read32(frames.back().bgra, index * 4) == value,
                                        "Virtual gamma Present changed channel order, quantization, alpha or identity restoration");
                            }
                        }
                        std::puts("PASS: virtual gamma mapped 48 exact Vulkan display pixels, preserved raw storage and restored 16 identity pixels");
                    }
                }
                for (const auto object : {buffers[0], buffers[1], dual}) {
                    require(call(method(object, 2), {object}) == 0, "Two-buffer Vulkan profile retained an object");
                }
                if (fullscreen_queue) {
                    const auto& expected_display = refresh_paced ? fullscreen.mode : desktop;
                    require(call(method(factory, 8), {factory, 0, description_out}) == S_OK && matches_mode(expected_display) &&
                                call(method(factory, 2), {factory}) == 0,
                            "Virtual fullscreen changed the adapter snapshot or retained its factory");
                    if (scheduler) {
                        using Nanoseconds = std::chrono::nanoseconds;
                        constexpr auto period = Nanoseconds{16'666'667};
                        std::vector<Nanoseconds> expected_waits;
                        for (std::int64_t frame = 1; frame <= 3 + static_cast<std::int64_t>(draw_frames + gamma_frames); ++frame) {
                            expected_waits.push_back(frame * period);
                        }
                        require(scheduler->waits == expected_waits && scheduler->now == expected_waits.back(),
                                "Physical Vulkan frames missed one virtual refresh per accepted output");
                        std::puts("PASS: owned single-mode virtual display delivered exact X8 Vulkan pixels at eleven refreshes");
                    } else {
                        std::puts("PASS: immediate-only headless fullscreen Vulkan delivered 48 exact X8 pixels in discard order");
                    }
                    return {};
                }
                for (std::size_t index = 0; index < paired.size(); ++index) {
                    put(parameters + 4 * static_cast<std::uint32_t>(index), 0);
                }
            }
            std::puts("PASS: owned Vulkan CreateDevice published and released windowed A8 (0x20) and X8 (0x24) attachments");
            std::puts("PASS: opt-in guest Present delivered four exact owned A8/X8 Vulkan BGRA frames");
            std::puts("PASS: guest LockRect/UnlockRect round-tripped 32 distinct A8/X8 pixels through Vulkan and Present");
            std::puts("PASS: two A8/X8 backbuffers delivered 96 exact Vulkan pixels through a three-image discard cycle");
        } else {
            std::puts("SKIP: owned D3D9 implicit attachment profile requires X8 desktop, BGRA8 and D24S8");
        }
    }
    put(parameters + 32, 1); // x86 D3DPRESENT_PARAMETERS.Windowed
    require(call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, 0, 0, parameters, device_out}) == S_OK,
            "Guest CreateDevice failed");
    const auto guest_device = get(device_out);
    if (owning_bridge_validation &&
        call(method(factory, 10), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL,
                                  D3DRTYPE_SURFACE, D3DFMT_D24X8}) == S_OK) {
        const auto create_depth = method(guest_device, 29);
        require(call(create_depth, {guest_device, 4, 4, D3DFMT_D24X8, 0, 0, 0, source_out, 0}) == S_OK &&
                    call(create_depth, {guest_device, 4, 4, D3DFMT_D24X8, 0, 0, 0, destination_out, 0}) == S_OK,
                "Vulkan advertised a standalone D24X8 depth surface it could not allocate");
        const auto depth_source = get(source_out);
        const auto depth_destination = get(destination_out);
        require(call(method(depth_source, 12), {depth_source, description_out}) == S_OK &&
                    get(description_out) == D3DFMT_D24X8 && get(description_out + 8) == D3DUSAGE_DEPTHSTENCIL &&
                    call(method(guest_device, 34),
                         {guest_device, depth_source, 0, depth_destination, 0, D3DTEXF_NONE}) == S_OK &&
                    call(method(depth_source, 2), {depth_source}) == 0 &&
                    call(method(depth_destination, 2), {depth_destination}) == 0,
                "Guest D24X8 descriptor, depth copy or retirement failed");
        std::puts("PASS: guest Vulkan D24X8 format query, standalone creation and depth copy");
    }
    const auto create = method(guest_device, 28); // IDirect3DDevice9::CreateRenderTarget
    for (const auto format : std::array<std::uint32_t, 3>{D3DFMT_R5G6B5, D3DFMT_X1R5G5B5, D3DFMT_A8}) {
        if (!owning_bridge_validation ||
            call(method(factory, 10), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET,
                                       D3DRTYPE_SURFACE, format}) != S_OK) {
            continue;
        }
        require(call(create, {guest_device, 4, 4, format, 0, 0, 0, source_out, 0}) == S_OK &&
                    call(create, {guest_device, 4, 4, format, 0, 0, 0, destination_out, 0}) == S_OK,
                "Vulkan advertised a standalone packed color target it could not allocate");
        const auto packed_source = get(source_out);
        const auto packed_destination = get(destination_out);
        require(call(method(packed_source, 12), {packed_source, description_out}) == S_OK &&
                    get(description_out) == format && get(description_out + 8) == D3DUSAGE_RENDERTARGET &&
                    call(method(guest_device, 34),
                         {guest_device, packed_source, 0, packed_destination, 0, D3DTEXF_NONE}) == S_OK &&
                    call(method(packed_source, 2), {packed_source}) == 0 &&
                    call(method(packed_destination, 2), {packed_destination}) == 0,
                "Guest packed color descriptor, same-format copy or retirement failed");
        std::printf("PASS: guest Vulkan %s format query, standalone creation and color copy\n",
                    format == D3DFMT_A8 ? "alpha-only A8" : (format == D3DFMT_X1R5G5B5 ? "X1R5G5B5" : "RGB565"));
    }
    if (!owning_bridge_validation) {
        require(call(create, {guest_device, 1, 1, D3DFMT_X8R8G8B8, 0, 0, 0, source_out, 0}) ==
                    static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE) && !get(source_out) &&
                    call(create, {guest_device, 1, 1, D3DFMT_R5G6B5, 0, 0, 0, source_out, 0}) ==
                        static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE) && !get(source_out) &&
                    call(create, {guest_device, 1, 1, D3DFMT_X1R5G5B5, 0, 0, 0, source_out, 0}) ==
                        static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE) && !get(source_out) &&
                    call(create, {guest_device, 1, 1, D3DFMT_A8, 0, 0, 0, source_out, 0}) ==
                        static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE) && !get(source_out),
                "Injected Vulkan scheduler advertised an owned-queue standalone format");
    }
    require(call(create, {guest_device, 1, 1, D3DFMT_A8R8G8B8, 0, 0, 0, source_out, 0}) == S_OK &&
                call(create, {guest_device, output_size.width, output_size.height, D3DFMT_A8R8G8B8,
                              0, 0, 0, destination_out, 0}) == S_OK,
            "Guest surface creation did not allocate persistent Vulkan images");
    const auto source = get(source_out);
    const auto destination = get(destination_out);

    put(rectangle, 1);
    put(rectangle + 4, 1);
    put(rectangle + 8, 3);
    put(rectangle + 12, 3);
    const auto stretch = method(guest_device, 34);
    const auto first = call(stretch, {guest_device, source, 0, destination, rectangle, D3DTEXF_POINT});
    const auto second = call(stretch, {guest_device, source, 0, destination, rectangle, D3DTEXF_POINT});
    if (owning_bridge_validation) {
        put(alias_source + 8, 2);
        put(alias_source + 12, 2);
        require(first == S_OK && second == S_OK &&
                    call(stretch, {guest_device, destination, alias_source, destination, rectangle, D3DTEXF_POINT}) == S_OK &&
                    call(stretch, {guest_device, destination, 0, source, 0, D3DTEXF_POINT}) == S_OK,
                "Guest StretchRect did not submit first-use, repeated, in-place, and reversed Vulkan transfers");
        for (const auto color_format : std::array<std::uint32_t, 2>{D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8}) {
            if (fullscreen_queue || refresh_paced ||
                call(method(factory, 12), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                           color_format, D3DFMT_D24S8}) != S_OK) {
                continue;
            }
            constexpr std::uint32_t side = 8;
            constexpr std::uint32_t vertex_data = base + 0x400;
            constexpr std::uint32_t background = 0x11223344;
            const auto alpha_mask = color_format == D3DFMT_X8R8G8B8 ? 0xff000000u : 0u;
            constexpr std::uint32_t seed_color = 0x5a1c8ee3;
            constexpr std::uint32_t near_color = 0xcbee5017;
            constexpr std::uint32_t rejected_color = 0x7f5dab26;
            struct Rect { std::uint32_t left, top, right, bottom; };
            struct UpDraw {
                Rect box;
                float z;
                std::uint32_t color;
                bool reverse;
                bool accepted;
                std::uint32_t depth_compare{};
                bool depth_write{true};
                std::optional<Rect> expected_box{};
                std::uint32_t cull{};
            };
            constexpr Rect seed{1, 1, 5, 7};
            constexpr Rect near_box{3, 2, 7, 6};
            constexpr Rect full{0, 0, side, side};
            constexpr Rect left{0, 0, side / 2, side};
            constexpr Rect clip{2, 1, 6, 6};
            constexpr Rect overhang{3, 0, 7, 5};
            constexpr std::size_t viewport_seed = 8;
            constexpr std::size_t viewport_clip = viewport_seed + 1;
            constexpr std::size_t viewport_restore = viewport_seed + 4;
            constexpr std::array draws{
                UpDraw{seed, 0.375f, seed_color, false, true},
                UpDraw{seed, 0.375f, near_color, false, true},
                UpDraw{seed, 0.25f, rejected_color, true, false},
                UpDraw{seed, 0.375f, seed_color, false, true},
                UpDraw{seed, 0.375f, rejected_color, false, false},
                UpDraw{seed, 0.75f, rejected_color, false, false},
                UpDraw{near_box, 0.125f, near_color, true, true},
                UpDraw{near_box, 0.25f, rejected_color, false, false},
                UpDraw{full, 0.2f, background, false, true},
                UpDraw{full, 0.1f, seed_color, false, true},
                UpDraw{full, 0.9f, rejected_color, false, false},
                UpDraw{overhang, 0.08f, near_color, false, true},
                UpDraw{full, 0.05f, near_color, false, true},
                // The full z=.05 draw supplies a known depth for both halves.
                UpDraw{left, 0.25f, seed_color, false, true, D3DCMP_ALWAYS, true},
                UpDraw{full, 0.75f, rejected_color, false, true, D3DCMP_ALWAYS, false},
                UpDraw{full, 0.1f, seed_color, false, true, D3DCMP_LESS, true, left},
                UpDraw{left, 0.02f, near_color, false, true, D3DCMP_LESS, false},
                UpDraw{left, 0.06f, seed_color, false, true, D3DCMP_LESS, true},
                // On a fresh target, each cull state keeps exactly one winding.
                UpDraw{.box = {1, 1, 4, 3}, .z = 0.25f, .color = rejected_color, .reverse = false, .accepted = false,
                       .cull = D3DCULL_CW},
                UpDraw{.box = {4, 1, 7, 3}, .z = 0.25f, .color = seed_color, .reverse = true, .accepted = true},
                UpDraw{.box = {1, 4, 4, 7}, .z = 0.25f, .color = near_color, .reverse = false, .accepted = true,
                       .cull = D3DCULL_CCW},
                UpDraw{.box = {4, 4, 7, 7}, .z = 0.25f, .color = rejected_color, .reverse = true, .accepted = false},
            };
            constexpr std::size_t winding_start = draws.size() - 4;
            const std::array<std::uint32_t, 14> up_parameters{
                side, side, color_format, 1, 0, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1,
                D3DFMT_D24S8, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, D3DPRESENT_INTERVAL_DEFAULT,
            };
            const auto create_up_device = [&](std::uint32_t background_color) {
                auto offset = parameters;
                for (const auto parameter : up_parameters) {
                    put(offset, parameter);
                    offset += 4;
                }
                require(call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                                   parameters, device_out}) == S_OK,
                        "Could not create UP drawing attachments");
                const auto up_device = get(device_out);
                require(call(method(up_device, 18), {up_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, source_out}) == S_OK,
                        "Could not fetch the UP drawing target");
                const auto target = get(source_out);
                require(call(method(target, 13), {target, description_out, 0, 0}) == S_OK &&
                            get(description_out) == side * 4, "Could not seed the UP background");
                const auto pixels = get(description_out + 4);
                for (std::uint32_t index = 0; index < side * side; ++index) {
                    put(pixels + 4 * index, background_color);
                }
                require(call(method(target, 14), {target}) == S_OK && call(method(target, 2), {target}) == 0 &&
                            call(method(up_device, 89), {up_device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE}) == S_OK,
                        "Could not unlock the UP target or set the guest FVF");
                return up_device;
            };
            auto up_device = create_up_device(background);
            const auto set_viewport = [&](Rect rect, float min_z, float max_z) {
                const std::array words{rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                                       std::bit_cast<std::uint32_t>(min_z), std::bit_cast<std::uint32_t>(max_z)};
                for (std::uint32_t index = 0; index < words.size(); ++index) {
                    put(description_out + index * 4, words[index]);
                }
                require(call(method(up_device, 47), {up_device, description_out}) == S_OK,
                        "Guest SetViewport rejected a valid XYZRHW clip rectangle");
                std::memset(memory.write(description_out, sizeof(words)).data(), 0xcd, sizeof(words));
                require(call(method(up_device, 48), {up_device, description_out}) == S_OK,
                        "Guest GetViewport could not read the configured clip rectangle");
                for (std::uint32_t index = 0; index < words.size(); ++index) {
                    require(get(description_out + index * 4) == words[index], "Guest viewport changed on round-trip");
                }
            };
            std::array<std::uint32_t, side * side> expected{};
            expected.fill(background | alpha_mask);
            const auto draw_up = [&](Rect box, float z, std::uint32_t color, bool reverse) {
                const auto next_frame = frames.size() + 1;
                const std::array points{
                    std::pair{box.left, box.top}, std::pair{box.right, box.top},
                    std::pair{box.left, box.bottom}, std::pair{box.right, box.bottom},
                };
                const auto order = reverse ? std::array{0, 2, 1, 2, 3, 1} : std::array{0, 1, 2, 2, 1, 3};
                auto offset = vertex_data;
                for (const auto vertex : order) {
                    const auto [x, y] = points[static_cast<std::size_t>(vertex)];
                    put(offset, std::bit_cast<std::uint32_t>(static_cast<float>(x) - 0.5f));
                    put(offset + 4, std::bit_cast<std::uint32_t>(static_cast<float>(y) - 0.5f));
                    put(offset + 8, std::bit_cast<std::uint32_t>(z));
                    put(offset + 12, std::bit_cast<std::uint32_t>(1.0f));
                    put(offset + 16, color);
                    offset += 20;
                }
                require(call(method(up_device, 41), {up_device}) == S_OK &&
                            call(method(up_device, 83), {up_device, D3DPT_TRIANGLELIST, 2, vertex_data, 20}) == S_OK &&
                            call(method(up_device, 42), {up_device}) == S_OK &&
                            call(method(up_device, 17), {up_device, 0, 0, 0, 0}) == S_OK &&
                            frames.size() == next_frame, "UP draw did not present one guest frame");
            };
            const auto verify_up_frame = [&] {
                const auto& frame = frames.back();
                require(frame.width == side && frame.height == side && frame.guest_format == color_format &&
                            frame.bgra.size() == sizeof(expected) &&
                            std::memcmp(frame.bgra.data(), expected.data(), sizeof(expected)) == 0,
                        "UP frame differed from native x86 BGRA pixels");
            };
            for (std::size_t index = 0; index < draws.size(); ++index) {
                if (index == 3) {
                    require(call(method(up_device, 2), {up_device}) == 0, "Could not retire the first UP device");
                    up_device = create_up_device(background);
                    expected.fill(background | alpha_mask);
                    constexpr std::array world{
                         2.0f,  0.0f,  0.0f, 0.0f,
                         0.0f,  3.0f,  0.0f, 0.0f,
                         0.0f,  0.0f,  4.0f, 0.0f,
                        64.0f, 32.0f, 16.0f, 1.0f,
                    };
                    constexpr std::array view{
                         0.0f,  1.0f, 0.0f, 0.0f,
                        -1.0f,  0.0f, 0.0f, 0.0f,
                         0.0f,  0.0f, 1.0f, 0.0f,
                         5.0f, -7.0f, 9.0f, 1.0f,
                    };
                    constexpr std::array projection{
                        2.0f, 0.0f,  0.0f, 0.0f,
                        0.0f, 3.0f,  0.0f, 0.0f,
                        0.0f, 0.0f,  2.0f, 1.0f,
                        0.0f, 0.0f, -1.0f, 0.0f,
                    };
                    for (const auto& [selector, matrix] : std::array{
                        std::pair{D3DTS_WORLD, world}, std::pair{D3DTS_VIEW, view}, std::pair{D3DTS_PROJECTION, projection},
                    }) {
                        for (std::uint32_t word = 0; word < matrix.size(); ++word) {
                            put(description_out + word * 4, std::bit_cast<std::uint32_t>(matrix[word]));
                        }
                        require(call(method(up_device, 44), {up_device, static_cast<std::uint32_t>(selector), description_out}) == S_OK,
                                "Could not set nonidentity transforms for the guest XYZRHW control");
                    }
                    require(call(method(up_device, 57), {up_device, D3DRS_CULLMODE, D3DCULL_NONE}) == S_OK &&
                                call(method(up_device, 57), {up_device, D3DRS_ZFUNC, D3DCMP_LESS}) == S_OK,
                            "Could not set explicit guest UP depth and cull state");
                }
                if (index == viewport_seed) {
                    require(call(method(up_device, 2), {up_device}) == 0, "Could not retire the second UP device");
                    up_device = create_up_device(background);
                    expected.fill(background | alpha_mask);
                } else if (index == viewport_clip) {
                    set_viewport(clip, 0.25f, 0.75f);
                } else if (index == viewport_restore) {
                    set_viewport(full, 0.0f, 1.0f);
                }
                if (index == winding_start) {
                    require(call(method(up_device, 2), {up_device}) == 0, "Could not retire the depth-state UP device");
                    up_device = create_up_device(background);
                    expected.fill(background | alpha_mask);
                }
                const auto& [box, z, color, reverse, accepted, depth_compare, depth_write, expected_box, cull] = draws[index];
                if (depth_compare) {
                    require(call(method(up_device, 57), {up_device, D3DRS_ZFUNC, depth_compare}) == S_OK &&
                                call(method(up_device, 57), {up_device, D3DRS_ZWRITEENABLE, depth_write ? 1u : 0u}) == S_OK,
                            "Guest depth comparison could not be combined with an independent write state");
                }
                if (cull) {
                    require(call(method(up_device, 57), {up_device, D3DRS_CULLMODE, cull}) == S_OK,
                            "Guest rejected a supported triangle winding");
                }
                draw_up(box, z, color, reverse);
                if (accepted) {
                    const auto clipped = index >= viewport_clip && index < viewport_restore
                        ? Rect{std::max(box.left, clip.left), std::max(box.top, clip.top),
                               std::min(box.right, clip.right), std::min(box.bottom, clip.bottom)}
                        : box;
                    const auto visible = expected_box.value_or(clipped);
                    for (auto y = visible.top; y < visible.bottom; ++y) {
                        for (auto x = visible.left; x < visible.right; ++x) {
                            expected[y * side + x] = color | alpha_mask;
                        }
                    }
                }
                verify_up_frame();
            }
            require(call(method(up_device, 2), {up_device}) == 0, "Could not retire the culling UP device");
            constexpr std::uint32_t blend_background = 0xac976630;
            constexpr std::uint32_t blend_source = 0x550a66cc;
            constexpr std::uint32_t blend_result = 0x8f686664;
            up_device = create_up_device(blend_background);
            expected.fill(blend_background | alpha_mask);
            const auto set_blend_state = [&](std::uint32_t state, std::uint32_t value) {
                require(call(method(up_device, 57), {up_device, state, value}) == S_OK,
                        "Guest rejected a supported blend state");
            };
            set_blend_state(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
            set_blend_state(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
            struct BlendDraw {
                Rect box;
                bool blended;
            };
            constexpr std::array blend_draws{
                BlendDraw{{1, 1, 4, 4}, false},
                BlendDraw{{4, 1, 7, 4}, true},
                BlendDraw{{1, 4, 4, 7}, false},
                BlendDraw{{4, 4, 7, 7}, true},
            };
            const auto draw_blend = [&](Rect box, std::uint32_t result) {
                draw_up(box, 0.375f, blend_source, false);
                for (auto y = box.top; y < box.bottom; ++y) {
                    for (auto x = box.left; x < box.right; ++x) {
                        expected[y * side + x] = result | alpha_mask;
                    }
                }
                verify_up_frame();
            };
            for (const auto& [box, blended] : blend_draws) {
                set_blend_state(D3DRS_ALPHABLENDENABLE, blended ? 1u : 0u);
                draw_blend(box, blended ? blend_result : blend_source);
            }
            set_blend_state(D3DRS_SRCBLEND, D3DBLEND_ONE);
            set_blend_state(D3DRS_DESTBLEND, D3DBLEND_ZERO);
            draw_blend({0, 0, 1, 1}, blend_source);
            require(call(method(up_device, 2), {up_device}) == 0, "Could not retire the blend-state UP device");
            std::printf("PASS: five guest XYZRHW %s frames matched staged source-alpha blending and exact BGRA\n",
                        alpha_mask ? "X8" : "A8");
            up_device = create_up_device(blend_background);
            expected.fill(blend_background | alpha_mask);
            constexpr Rect prelit_box{1, 1, 7, 6};
            const auto draw_prelit = [&](std::uint32_t color) {
                draw_up(prelit_box, 0.375f, color, false);
                for (auto y = prelit_box.top; y < prelit_box.bottom; ++y) {
                    for (auto x = prelit_box.left; x < prelit_box.right; ++x) {
                        expected[y * side + x] = color | alpha_mask;
                    }
                }
                verify_up_frame();
            };
            draw_prelit(blend_source);
            constexpr std::array pretransformed_states{
                std::pair<std::uint32_t, std::uint32_t>{D3DRS_FOGENABLE, FALSE},
                std::pair<std::uint32_t, std::uint32_t>{D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR},
                std::pair<std::uint32_t, std::uint32_t>{D3DRS_NORMALIZENORMALS, TRUE},
                std::pair<std::uint32_t, std::uint32_t>{D3DRS_LIGHTING, FALSE},
                std::pair<std::uint32_t, std::uint32_t>{D3DRS_DIFFUSEMATERIALSOURCE, D3DMCS_MATERIAL},
            };
            auto prelit_color = near_color;
            for (const auto& [state, value] : pretransformed_states) {
                require(call(method(up_device, 57), {up_device, state, value}) == S_OK,
                        "Guest rejected a supported pretransformed render state");
                put(description_out, ~value);
                require(call(method(up_device, 58), {up_device, state, description_out}) == S_OK &&
                            get(description_out) == value, "Guest could not read the pretransformed render state");
                draw_prelit(prelit_color);
                prelit_color = prelit_color == near_color ? blend_source : near_color;
            }
            require(call(method(up_device, 57), {up_device, D3DRS_FOGENABLE, TRUE}) ==
                        static_cast<std::uint32_t>(D3DERR_INVALIDCALL),
                    "Guest accepted fog blending in the pretransformed profile");
            require(call(method(up_device, 2), {up_device}) == 0, "Could not retire the pretransformed-state UP device");
            std::printf("PASS: guest XYZRHW %s render states retained the exact pretransformed diffuse and background\n",
                        alpha_mask ? "X8" : "A8");
            std::printf("PASS: eight guest DrawPrimitiveUP frames matched native RGB, %s alpha, half-pixel, cull and depth behavior\n",
                        alpha_mask ? "opaque X8" : "guest A8");
            std::printf("PASS: five guest XYZRHW %s frames ignored nonidentity world, view and projection matrices\n",
                        alpha_mask ? "X8" : "A8");
            std::printf("PASS: guest XYZRHW %s viewport clipped 20 and 12 pixels, preserved raw depth and restored full coverage\n",
                        alpha_mask ? "X8" : "A8");
            std::printf("PASS: guest XYZRHW %s matched independent depth writes under ALWAYS and LESS\n",
                        alpha_mask ? "X8" : "A8");
            std::printf("PASS: four guest XYZRHW %s frames matched exact CW and CCW culling\n", alpha_mask ? "X8" : "A8");
        }
        if (call(method(factory, 10), {factory, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, D3DRTYPE_TEXTURE,
                                       D3DFMT_A8R8G8B8}) == S_OK) {
            constexpr std::uint32_t side = 8;
            constexpr std::uint32_t vertex_data = base + 0x400;
            constexpr std::uint32_t guard = 0x13579bdfu;
            constexpr std::uint32_t diffuse = 0x7e2468acu;
            constexpr std::uint32_t stream_offset = 4;
            constexpr std::uint32_t stream_stride = 32;
            constexpr std::uint32_t start_vertex = 1;
            constexpr auto invalid_call = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
            constexpr std::array texture_pixels{0x24f1b307u, 0x689a28dcu, 0xa411cd62u, 0xe7b6295bu};
            constexpr std::array replacement_pixels{0x2f9d63e1u, 0x4d6e1f39u, 0x8b17c6a4u, 0xf8348d21u};
            constexpr std::array<std::uint32_t, 14> textured_parameters{
                side, side, D3DFMT_A8R8G8B8, 1, 0, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1,
                D3DFMT_D24S8, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, D3DPRESENT_INTERVAL_DEFAULT,
            };
            for (std::size_t parameter = 0; parameter < textured_parameters.size(); ++parameter) {
                put(parameters + static_cast<std::uint32_t>(parameter * 4), textured_parameters[parameter]);
            }
            require(call(method(factory, 16), {factory, 0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                               parameters, device_out}) == S_OK,
                    "Could not create the guest textured drawing device");
            const auto textured_device = get(device_out);
            const auto seed_background = [&] {
                require(call(method(textured_device, 18), {textured_device, 0, 0, D3DBACKBUFFER_TYPE_MONO, source_out}) == S_OK,
                        "Could not fetch the textured drawing target");
                const auto target = get(source_out);
                require(call(method(target, 13), {target, description_out, 0, 0}) == S_OK &&
                            get(description_out) == side * 4, "Could not lock the textured background");
                const auto target_pixels = get(description_out + 4);
                for (std::uint32_t pixel = 0; pixel < side * side; ++pixel) {
                    put(target_pixels + 4 * pixel, guard);
                }
                require(call(method(target, 14), {target}) == S_OK && call(method(target, 2), {target}) == 0,
                        "Could not seed the textured background");
            };
            seed_background();
            require(call(method(textured_device, 23), {textured_device, 2, 2, 1, 0, D3DFMT_A8R8G8B8,
                                                       D3DPOOL_MANAGED, source_out, 0}) == S_OK,
                    "Could not create the managed guest texture");
            const auto texture = get(source_out);
            const auto upload = [&](std::uint32_t resource, const std::array<std::uint32_t, 4>& texels) {
                require(call(method(resource, 19), {resource, 0, description_out, 0, 0}) == S_OK,
                        "Could not lock the managed guest texture");
                const auto pitch = get(description_out);
                const auto data = get(description_out + 4);
                require(pitch >= 8, "Guest texture lock returned a short pitch");
                for (std::uint32_t pixel = 0; pixel < texels.size(); ++pixel) {
                    put(data + (pixel / 2) * pitch + 4 * (pixel % 2), texels[pixel]);
                }
                require(call(method(resource, 20), {resource, 0}) == S_OK, "Could not upload the managed guest texture");
            };
            const auto stage = [&](std::uint32_t state, std::uint32_t value, std::uint32_t index = 0) {
                require(call(method(textured_device, 67), {textured_device, index, state, value}) == S_OK,
                        "Could not set the guest texture-stage combiner");
            };
            stage(D3DTSS_COLORARG1, D3DTA_TEXTURE);
            stage(D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            const auto point_clamp = [&](std::uint32_t index) {
                for (const auto [state, value] : std::array<std::pair<std::uint32_t, std::uint32_t>, 5>{
                    {{D3DSAMP_MINFILTER, D3DTEXF_POINT}, {D3DSAMP_MAGFILTER, D3DTEXF_POINT},
                     {D3DSAMP_MIPFILTER, D3DTEXF_NONE}, {D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP},
                     {D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP}}}) {
                    require(call(method(textured_device, 69), {textured_device, index, state, value}) == S_OK,
                            "Could not set the guest point/clamp sampler");
                }
            };
            point_clamp(0);
            require(call(method(textured_device, 65), {textured_device, 0, texture}) == S_OK &&
                        call(method(textured_device, 89), {textured_device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1}) == S_OK,
                    "Could not bind the managed texture and textured FVF");
            constexpr std::array vertex_order{0u, 1u, 2u, 2u, 1u, 3u};
            auto address = vertex_data;
            for (const auto corner : vertex_order) {
                const auto u = static_cast<float>(corner % 2);
                const auto v = static_cast<float>(corner / 2);
                const std::array vertex{
                    std::bit_cast<std::uint32_t>(0.5f + 6.0f * u), std::bit_cast<std::uint32_t>(0.5f + 6.0f * v),
                    std::bit_cast<std::uint32_t>(0.5f), std::bit_cast<std::uint32_t>(1.0f), diffuse,
                    std::bit_cast<std::uint32_t>(u), std::bit_cast<std::uint32_t>(v),
                };
                for (const auto word : vertex) {
                    put(address, word);
                    address += 4;
                }
            }
            std::uint32_t up_stride = 28;
            const auto draw_frame = [&](const std::array<std::uint32_t, 4>* sampled, bool streamed = false,
                                        std::optional<std::uint32_t> untextured_color = {}) {
                const auto count = frames.size();
                require(call(method(textured_device, 41), {textured_device}) == S_OK, "Could not begin the guest draw scene");
                const auto draw = streamed
                    ? call(method(textured_device, 81), {textured_device, D3DPT_TRIANGLELIST, start_vertex, 2})
                    : call(method(textured_device, 83), {textured_device, D3DPT_TRIANGLELIST, 2, vertex_data, up_stride});
                require(draw == S_OK && call(method(textured_device, 42), {textured_device}) == S_OK &&
                            call(method(textured_device, 17), {textured_device, 0, 0, 0, 0}) == S_OK &&
                            frames.size() == count + 1, "Guest draw did not deliver one frame");
                const auto& frame = frames.back();
                require(frame.width == side && frame.height == side && frame.guest_format == D3DFMT_A8R8G8B8 &&
                            frame.bgra.size() == side * side * 4, "Guest draw frame lost its shape");
                for (std::size_t y = 0; y < side; ++y) {
                    for (std::size_t x = 0; x < side; ++x) {
                        const bool inside = x >= 1 && x < 7 && y >= 1 && y < 7;
                        const std::size_t texel = (y >= 4 ? 2u : 0u) + (x >= 4 ? 1u : 0u);
                        const auto expected = inside ? (sampled ? (*sampled)[texel] : untextured_color.value_or(diffuse)) : guard;
                        const auto actual = x86_abi::read32(frame.bgra, 4 * (y * side + x));
                        if (actual != expected) {
                            std::fprintf(stderr, "%s pixel (%zu,%zu): expected %08x, got %08x\n",
                                         streamed ? "Streamed" : "UP", x, y, expected, actual);
                            throw std::runtime_error("Guest draw frame differed from exact authored BGRA");
                        }
                    }
                }
            };
            upload(texture, texture_pixels);
            stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            stage(D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            draw_frame(&texture_pixels);
            stage(D3DTSS_COLOROP, D3DTOP_DISABLE);
            stage(D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            draw_frame(nullptr);
            upload(texture, replacement_pixels);
            stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            stage(D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            // Stretch the UV range beyond both edges. Point clamp still yields the same four blocks.
            address = vertex_data;
            for (const auto corner : vertex_order) {
                put(address + 20, std::bit_cast<std::uint32_t>(2.0f * static_cast<float>(corner % 2) - 0.5f));
                put(address + 24, std::bit_cast<std::uint32_t>(2.0f * static_cast<float>(corner / 2) - 0.5f));
                address += 28;
            }
            draw_frame(&replacement_pixels);

            // Native x86 readings for the same texels and diffuse word, including exact alpha selection.
            constexpr std::array color_modulated{0x24224905u, 0x68161094u, 0xa4025442u, 0xe71a113du};
            constexpr std::array alpha_modulated{0x12f1b307u, 0x339a28dcu, 0x5111cd62u, 0x72b6295bu};
            constexpr std::array fully_modulated{0x12224905u, 0x33161094u, 0x51025442u, 0x721a113du};
            upload(texture, texture_pixels);
            address = vertex_data;
            for (const auto corner : vertex_order) {
                put(address + 20, std::bit_cast<std::uint32_t>(static_cast<float>(corner % 2)));
                put(address + 24, std::bit_cast<std::uint32_t>(static_cast<float>(corner / 2)));
                address += 28;
            }
            stage(D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            stage(D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
            stage(D3DTSS_COLOROP, D3DTOP_MODULATE);
            draw_frame(&color_modulated);
            stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            stage(D3DTSS_ALPHAOP, D3DTOP_MODULATE);
            draw_frame(&alpha_modulated);
            stage(D3DTSS_COLOROP, D3DTOP_MODULATE);
            draw_frame(&fully_modulated);
            const auto adapter = physical.getProperties();
            // The native threshold bytes were measured on a GTX 1080 Ti with NVIDIA 581.80.
            if (adapter.vendorID == 0x10deu && adapter.deviceID == 0x1b06u && adapter.driverVersion == 0x91540000u) {
                constexpr std::array modulated_half_edge{0x054d8e02u, 0x0f31204fu, 0x1805a323u, 0x223b2120u};
                constexpr std::array second_half_edge{0x1fa32404u, 0x5868088du, 0x8c0c2a3fu, 0xc57b083bu};
                const auto measure = [&](std::uint32_t shade, const std::array<std::uint32_t, 4>& expected) {
                    auto vertex_address = vertex_data;
                    for (std::size_t vertex = 0; vertex < vertex_order.size(); ++vertex) {
                        put(vertex_address + 16, shade);
                        vertex_address += 28;
                    }
                    draw_frame(&expected);
                };
                measure(0x2652cb5bu, modulated_half_edge);
                measure(0xd9ad34a4u, second_half_edge);
                std::puts("PASS: guest Vulkan MODULATE matched both native reference-driver rounding edges");
            }
            constexpr std::uint32_t stream_length = stream_offset + (start_vertex + 6) * stream_stride;
            constexpr auto textured_fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
            require(call(method(textured_device, 26), {textured_device, stream_length, 0, textured_fvf,
                                                       D3DPOOL_MANAGED, destination_out, 0}) == S_OK,
                    "Could not create the managed guest vertex buffer");
            const auto buffer = get(destination_out);
            const auto lock = method(buffer, 11);
            const auto unlock = method(buffer, 12);
            const auto release = method(buffer, 2);
            require(call(lock, {buffer, 0, 0, description_out, 0}) == S_OK,
                    "Could not lock the entire guest vertex buffer");
            const auto stream_data = get(description_out);
            for (std::uint32_t offset = 0; offset < stream_length; offset += 4) {
                put(stream_data + offset, 0x7fc00000u);
            }
            for (std::uint32_t index = 0; index < vertex_order.size(); ++index) {
                const auto source_vertex = vertex_data + index * 28;
                const auto stream_vertex = stream_data + stream_offset + (start_vertex + index) * stream_stride;
                // The native rounding probes replace diffuse in the UP vertices.
                put(source_vertex + 16, diffuse);
                for (std::uint32_t offset = 0; offset < 28; offset += 4) {
                    put(stream_vertex + offset, get(source_vertex + offset));
                }
            }
            require(call(unlock, {buffer}) == S_OK &&
                        call(method(textured_device, 100), {textured_device, 0, buffer, stream_offset, stream_stride}) == S_OK &&
                        call(release, {buffer}) == 0 &&
                        call(method(textured_device, 101), {textured_device, 0, destination_out,
                                                          description_out, description_out + 4}) == S_OK &&
                        get(destination_out) == buffer && get(description_out) == stream_offset &&
                        get(description_out + 4) == stream_stride,
                    "Stream 0 did not keep the vertex buffer and return its exact binding");
            upload(texture, replacement_pixels);
            stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            stage(D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            seed_background();
            draw_frame(&replacement_pixels, true);

            constexpr auto replacement_shade = 0xd348751bu;
            constexpr auto first_vertex_offset = stream_offset + start_vertex * stream_stride;
            require(call(lock, {buffer, first_vertex_offset, 0, description_out, 0}) == S_OK,
                    "Could not lock the guest vertex buffer starting at its first drawn vertex");
            const auto replacement_data = get(description_out);
            for (std::uint32_t index = 0; index < vertex_order.size(); ++index) {
                put(replacement_data + index * stream_stride + 16, replacement_shade);
            }
            require(call(method(textured_device, 41), {textured_device}) == S_OK &&
                        call(method(textured_device, 81), {textured_device, D3DPT_TRIANGLELIST, start_vertex, 2}) == invalid_call &&
                        call(unlock, {buffer}) == S_OK &&
                        call(method(textured_device, 81), {textured_device, D3DPT_TRIANGLELIST, start_vertex + 1, 2}) == invalid_call &&
                        call(method(textured_device, 42), {textured_device}) == S_OK &&
                        call(release, {buffer}) == 0,
                    "Locked or truncated vertex data could be drawn, or the stream leaked a caller reference");
            stage(D3DTSS_COLOROP, D3DTOP_DISABLE);
            stage(D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            seed_background();
            draw_frame(nullptr, true, replacement_shade);

            seed_background();
            draw_frame(nullptr);
            require(call(method(textured_device, 101), {textured_device, 0, destination_out,
                                                       description_out, description_out + 4}) == S_OK &&
                        get(destination_out) == 0 && get(description_out) == 0 && get(description_out + 4) == 0,
                    "DrawPrimitiveUP did not reset the prior stream 0 binding");
            std::puts("PASS: guest Vulkan stream 0 rendered exact textured and replaced diffuse BGRA, then UP unbound it");

            // Native x86 HAL readbacks for two point/clamp stages with TEX2 coordinates.
            constexpr std::array stage0_texels{0x11335577u, 0x99bbddffu, 0xffaa6633u, 0x442288ccu};
            constexpr std::array stage1_texels{0xf0a5693cu, 0x1e3c5a78u, 0xc3782dd2u, 0x0f2da5f0u};
            constexpr std::array independent_uv{0x020c1e38u, 0x90795b3cu, 0x0f1e4230u, 0x341018a8u};
            constexpr std::array shared_uv{0x1021231cu, 0x122c4e78u, 0xc350122au, 0x040658c0u};
            constexpr std::array aliased{stage0_texels[1], stage0_texels[0], stage0_texels[3], stage0_texels[2]};
            require(call(method(textured_device, 23), {textured_device, 2, 2, 1, 0, D3DFMT_A8R8G8B8,
                                                       D3DPOOL_MANAGED, source_out, 0}) == S_OK,
                    "Could not create the second guest texture");
            const auto second_texture = get(source_out);
            upload(texture, stage0_texels);
            upload(second_texture, stage1_texels);
            require(call(method(textured_device, 65), {textured_device, 1, second_texture}) == S_OK &&
                        call(method(textured_device, 89), {textured_device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX2}) == S_OK,
                    "Could not bind the second guest texture and TEX2 FVF");
            point_clamp(1);
            stage(D3DTSS_TEXCOORDINDEX, 0);
            stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            stage(D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            stage(D3DTSS_COLOROP, D3DTOP_MODULATE, 1);
            stage(D3DTSS_ALPHAOP, D3DTOP_MODULATE, 1);
            stage(D3DTSS_COLORARG1, D3DTA_TEXTURE, 1);
            stage(D3DTSS_ALPHAARG1, D3DTA_TEXTURE, 1);
            stage(D3DTSS_COLORARG2, D3DTA_CURRENT, 1);
            stage(D3DTSS_ALPHAARG2, D3DTA_CURRENT, 1);
            stage(D3DTSS_COLOROP, D3DTOP_DISABLE, 2);
            up_stride = 36;
            address = vertex_data;
            for (const auto corner : vertex_order) {
                const auto u = static_cast<float>(corner % 2);
                const auto v = static_cast<float>(corner / 2);
                const std::array vertex{
                    std::bit_cast<std::uint32_t>(0.5f + 6.0f * u), std::bit_cast<std::uint32_t>(0.5f + 6.0f * v),
                    std::bit_cast<std::uint32_t>(0.25f), std::bit_cast<std::uint32_t>(1.0f), 0xffffffffu,
                    std::bit_cast<std::uint32_t>(u), std::bit_cast<std::uint32_t>(v),
                    std::bit_cast<std::uint32_t>(1.0f - u), std::bit_cast<std::uint32_t>(v),
                };
                for (const auto word : vertex) {
                    put(address, word);
                    address += 4;
                }
            }
            stage(D3DTSS_TEXCOORDINDEX, 1, 1);
            seed_background();
            draw_frame(&independent_uv);
            constexpr std::pair<std::uint32_t, std::uint32_t> initialized_samplers[]{
                {D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP}, {D3DSAMP_BORDERCOLOR, 0}, {D3DSAMP_MIPMAPLODBIAS, 0},
                {D3DSAMP_MAXMIPLEVEL, 0}, {D3DSAMP_MAXANISOTROPY, 1}, {D3DSAMP_SRGBTEXTURE, 0},
                {D3DSAMP_ELEMENTINDEX, 0}, {D3DSAMP_DMAPOFFSET, 256},
            };
            constexpr std::pair<std::uint32_t, std::uint32_t> initialized_stages[]{
                {D3DTSS_BUMPENVMAT00, 0}, {D3DTSS_BUMPENVMAT01, 0}, {D3DTSS_BUMPENVMAT10, 0}, {D3DTSS_BUMPENVMAT11, 0},
                {D3DTSS_BUMPENVLSCALE, 0}, {D3DTSS_BUMPENVLOFFSET, 0}, {D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE},
                {D3DTSS_COLORARG0, D3DTA_CURRENT}, {D3DTSS_ALPHAARG0, D3DTA_CURRENT}, {D3DTSS_RESULTARG, D3DTA_CURRENT},
            };
            for (std::uint32_t index = 0; index < 2; ++index) {
                const auto apply_registers = [&](std::uint32_t setter, std::uint32_t getter, const auto& registers) {
                    for (const auto& [selector, value] : registers) {
                        require(call(method(textured_device, setter), {textured_device, index, selector, value}) == S_OK,
                                "Guest sampler or texture-stage initialization rejected a verified native value");
                        put(description_out, 0xdeadbeefu);
                        require(call(method(textured_device, getter), {textured_device, index, selector, description_out}) == S_OK &&
                                    get(description_out) == value,
                                "Guest sampler or texture-stage initialization did not round-trip its DWORD");
                    }
                };
                apply_registers(69, 68, initialized_samplers);
                apply_registers(67, 66, initialized_stages);
            }
            seed_background();
            draw_frame(&independent_uv);
            std::puts("PASS: 36 sampler and texture-stage writes round-tripped and preserved the exact native TEX2 frame");
            stage(D3DTSS_TEXCOORDINDEX, 0, 1);
            seed_background();
            draw_frame(&shared_uv);
            stage(D3DTSS_COLOROP, D3DTOP_DISABLE, 1);
            stage(D3DTSS_ALPHAOP, D3DTOP_DISABLE, 1);
            seed_background();
            draw_frame(&stage0_texels);

            require(call(method(textured_device, 65), {textured_device, 1, texture}) == S_OK &&
                        call(method(second_texture, 2), {second_texture}) == 0,
                    "Could not alias both stages to the same Vulkan texture and retire the prior stage 1 texture");
            stage(D3DTSS_TEXCOORDINDEX, 1, 1);
            stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1, 1);
            stage(D3DTSS_ALPHAOP, D3DTOP_SELECTARG1, 1);
            seed_background();
            draw_frame(&aliased);
            require(call(method(textured_device, 65), {textured_device, 1, 0}) == S_OK,
                    "Could not unbind the second guest texture stage");
            std::puts("PASS: guest Vulkan TEX2 matched native independent/shared UV and stage-0-only BGRA, plus aliased sampling");

            stage(D3DTSS_COLOROP, D3DTOP_DISABLE, 1);
            stage(D3DTSS_ALPHAOP, D3DTOP_DISABLE, 1);
            require(call(method(textured_device, 23), {textured_device, 2, 1, 1, 0, D3DFMT_A8R8G8B8,
                                                       D3DPOOL_MANAGED, source_out, 0}) == S_OK,
                    "Could not create the guest 2x1 level-surface texture");
            const auto level_texture = get(source_out);
            require(call(method(level_texture, 18), {level_texture, 0, destination_out}) == S_OK,
                    "Could not obtain the texture's level-0 surface");
            const auto level = get(destination_out);
            require(call(method(level_texture, 18), {level_texture, 0, source_out}) == S_OK && get(source_out) == level &&
                        call(method(level, 12), {level, description_out}) == S_OK &&
                        get(description_out) == D3DFMT_A8R8G8B8 && get(description_out + 4) == D3DRTYPE_SURFACE &&
                        get(description_out + 12) == D3DPOOL_MANAGED &&
                        get(description_out + 24) == 2 && get(description_out + 28) == 1,
                    "The level-0 surface lost its COM identity or texture description");
            require(call(method(level, 2), {level}) == 2,
                    "The level-0 surface did not share its texture's public reference count");
            std::memcpy(memory.write(rectangle, sizeof(IID_IDirect3DTexture9)).data(), &IID_IDirect3DTexture9,
                        sizeof(IID_IDirect3DTexture9));
            require(call(method(level, 11), {level, rectangle, source_out}) == S_OK && get(source_out) == level_texture &&
                        call(method(level_texture, 2), {level_texture}) == 2,
                    "The level-0 surface did not return its texture container");
            require(call(method(textured_device, 65), {textured_device, 0, level_texture}) == S_OK,
                    "Could not bind the guest 2x1 level-surface texture");

            const auto locked_pixels = [&] {
                require(get(description_out) >= 8, "The 2x1 level lock returned a short pitch");
                return get(description_out + 4);
            };
            constexpr std::array surface_texels{0x26bf51a3u, 0xd8429567u};
            constexpr std::array texture_texels{0x7a1d3fe8u, 0xf504a672u};
            constexpr std::array surface_frame{surface_texels[0], surface_texels[1], surface_texels[0], surface_texels[1]};
            constexpr std::array texture_frame{texture_texels[0], texture_texels[1], texture_texels[0], texture_texels[1]};
            require(call(method(level, 13), {level, description_out, 0, 0}) == S_OK,
                    "Could not lock the level surface for a Vulkan upload");
            const auto surface_data = locked_pixels();
            put(surface_data, surface_texels[0]);
            put(surface_data + 4, surface_texels[1]);
            require(call(method(level_texture, 19), {level_texture, 0, description_out, 0, D3DLOCK_READONLY}) == invalid_call &&
                        call(method(level_texture, 20), {level_texture, 0}) == S_OK &&
                        call(method(level_texture, 19), {level_texture, 0, description_out, 0, D3DLOCK_READONLY}) == S_OK,
                    "The texture did not share the surface's active lock and upload");
            const auto texture_read = locked_pixels();
            require(get(texture_read) == surface_texels[0] && get(texture_read + 4) == surface_texels[1] &&
                        call(method(level, 13), {level, description_out, 0, D3DLOCK_READONLY}) == invalid_call &&
                        call(method(level, 14), {level}) == S_OK,
                    "The surface did not share the texture's active lock and uploaded pixels");
            seed_background();
            draw_frame(&surface_frame);

            require(call(method(level_texture, 19), {level_texture, 0, description_out, 0, 0}) == S_OK,
                    "Could not lock the texture to replace its level pixels");
            const auto texture_write = locked_pixels();
            put(texture_write, texture_texels[0]);
            put(texture_write + 4, texture_texels[1]);
            require(call(method(level_texture, 20), {level_texture, 0}) == S_OK &&
                        call(method(level, 13), {level, description_out, 0, D3DLOCK_READONLY}) == S_OK,
                    "Could not upload the texture or lock the level surface to read the replacement pixels");
            const auto surface_read = locked_pixels();
            require(get(surface_read) == texture_texels[0] && get(surface_read + 4) == texture_texels[1] &&
                        call(method(level, 14), {level}) == S_OK,
                    "The level surface lock did not see the texture's replacement pixels");
            seed_background();
            draw_frame(&texture_frame);
            require(call(method(level_texture, 2), {level_texture}) == 1 && call(method(level, 2), {level}) == 0,
                    "Could not release the level surface and its texture container");
            std::puts("PASS: guest Vulkan 2x1 texture sampled exact surface-level uploads and shared replacement pixels");
            require(call(method(textured_device, 65), {textured_device, 0, 0}) == S_OK &&
                        call(method(texture, 2), {texture}) == 0 &&
                        call(method(textured_device, 2), {textured_device}) == 0,
                    "Could not retire the guest textured drawing objects");
            std::puts("PASS: guest Vulkan point texture, stage-disabled diffuse and repeated upload matched exact BGRA");
            std::puts("PASS: guest Vulkan independent RGB/alpha MODULATE matched exact BGRA");
        } else {
            std::puts("SKIP: guest textured UP requires Vulkan BGRA8 sampling and D24S8");
        }
        // The bridge must destroy the still-live guest surfaces before its device.
    } else {
        require(first == static_cast<std::uint32_t>(D3DERR_DEVICELOST) && second == S_OK &&
                    scheduled == 2 && queued.has_value(),
                "Guest StretchRect did not preserve the scheduler result");
        for (const auto object : {source, destination, guest_device, factory}) {
            require(call(method(object, 2), {object}) == 0, "Guest COM surface was not released");
        }
    }
    return queued;
}

void verify_virtual_texture(const std::shared_ptr<VulkanValidationLog>& validation) {
    constexpr std::uint32_t side = 8;
    constexpr std::uint32_t base = 0x00700000;
    constexpr std::uint32_t parameters = base + 0x100;
    constexpr std::uint32_t out = base + 0x180;
    constexpr std::uint32_t vertex_data = base + 0x400;
    constexpr std::uint32_t window = 0x3468;
    constexpr std::uint32_t return_address = 0x00401234;
    constexpr std::uint32_t arena_offset = 0x1000;
    constexpr std::uint32_t arena_size = 0x7000;
    constexpr auto invalid = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    constexpr std::array original{0x24f1b307u, 0x689a28dcu, 0xa411cd62u, 0xe7b6295bu};
    constexpr std::array replacement{0x2f9d63e1u, 0x4d6e1f39u, 0x8b17c6a4u, 0xf8348d21u};
    constexpr std::array backgrounds{0x13579bdfu, 0x169246c1u};

    std::array<std::byte, arena_offset + arena_size> bytes{};
    const std::array<X86MemoryRegion, 1> regions{{{base, bytes}}};
    const X86Memory memory(regions);
    const auto scheduler = std::make_shared<VulkanRefreshProbe>();
    std::vector<Win32D3d9Frame> frames;
    const auto bridge = make_vulkan_d3d9_headless_fullscreen(base + arena_offset, arena_size, validation,
        Win32D3d9HeadlessFullscreen{{side, side, 60, D3DFMT_X8R8G8B8}, window, scheduler},
        [&](Win32D3d9Frame frame) { frames.push_back(std::move(frame)); return true; });
    Win32Thunks thunks(std::filesystem::current_path(), {}, {}, {.d3d9 = bridge});
    const auto put = [&](std::uint32_t address, std::uint32_t value) {
        x86_abi::write32(memory.write(address, 4), 0, value);
    };
    const auto get = [&](std::uint32_t address) { return x86_abi::read32(memory.read(address, 4)); };
    const auto call = [&](std::uint32_t entry, std::span<const std::uint32_t> args) {
        put(base, return_address);
        auto next = base + 4;
        for (const auto value : args) {
            put(next, value);
            next += 4;
        }
        X86ThreadState cpu{.esp = base, .eip = entry};
        require(thunks.invoke(cpu, memory) && cpu.eip == return_address && cpu.esp == next,
                "Virtual texture guest stdcall did not finish");
        return cpu.eax;
    };
    const auto method = [&](std::uint32_t object, std::uint32_t slot, std::initializer_list<std::uint32_t> args) {
        std::array<std::uint32_t, 10> stack{object};
        require(args.size() < stack.size(), "Virtual texture fixture stack is too small");
        std::ranges::copy(args, stack.begin() + 1);
        return call(get(get(object) + slot * 4), std::span(stack).first(args.size() + 1));
    };
    const auto factory = call(Win32D3d9::imports().front().guest_address, std::array{32u});
    require(factory, "Virtual texture Direct3DCreate9 failed");
    if (method(factory, 10, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, D3DRTYPE_TEXTURE, D3DFMT_A8R8G8B8}) != S_OK) {
        require(method(factory, 2, {}) == 0, "Virtual texture capability probe retained its factory");
        std::puts("SKIP: virtual texture draw requires Vulkan BGRA8 sampling and D24S8");
        return;
    }
    constexpr std::array<std::uint32_t, 14> setup{
        side, side, D3DFMT_X8R8G8B8, 2, 0, 0, D3DSWAPEFFECT_DISCARD, window, 0, 1,
        D3DFMT_D24S8, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 60, D3DPRESENT_INTERVAL_ONE,
    };
    auto address = parameters;
    for (const auto value : setup) {
        put(address, value);
        address += 4;
    }
    require(method(factory, 16, {0, D3DDEVTYPE_HAL, window,
                                D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, parameters, out}) == S_OK,
            "Could not create the virtual textured two-buffer X8 device");
    const auto device = get(out);
    const auto get_buffer = [&](std::uint32_t index) {
        require(method(device, 18, {0, index, D3DBACKBUFFER_TYPE_MONO, out}) == S_OK,
                "Could not fetch a virtual texture backbuffer wrapper");
        return get(out);
    };
    const std::array buffers{get_buffer(0), get_buffer(1)};
    for (std::size_t index = 0; index < buffers.size(); ++index) {
        const auto buffer = buffers[index];
        require(method(buffer, 13, {out, 0, 0}) == S_OK && get(out) == side * 4,
                "Could not paint an independent virtual fullscreen backing");
        const auto pixels = get(out + 4);
        for (std::uint32_t pixel = 0; pixel < side * side; ++pixel) {
            put(pixels + 4 * pixel, backgrounds[index]);
        }
        require(method(buffer, 14, {}) == S_OK, "Could not upload a virtual fullscreen backing");
    }
    require(method(device, 23, {2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, out, 0}) == S_OK,
            "Could not create the virtual device's managed texture");
    const auto texture = get(out);
    const auto upload = [&](const std::array<std::uint32_t, 4>& texels) {
        require(method(texture, 19, {0, out, 0, 0}) == S_OK && get(out) >= 8,
                "Could not lock the virtual device's managed texture");
        const auto pitch = get(out);
        const auto pixels = get(out + 4);
        for (std::uint32_t texel = 0; texel < texels.size(); ++texel) {
            put(pixels + pitch * (texel / 2) + 4 * (texel % 2), texels[texel]);
        }
        require(method(texture, 20, {0}) == S_OK, "Could not upload the virtual device's managed texture");
    };
    upload(original);
    for (const auto [state, value] : std::array<std::pair<std::uint32_t, std::uint32_t>, 4>{
        {{D3DTSS_COLOROP, D3DTOP_SELECTARG1}, {D3DTSS_COLORARG1, D3DTA_TEXTURE},
         {D3DTSS_ALPHAOP, D3DTOP_SELECTARG1}, {D3DTSS_ALPHAARG1, D3DTA_TEXTURE}}}) {
        require(method(device, 67, {0, state, value}) == S_OK, "Could not set the virtual texture combiner");
    }
    for (const auto [state, value] : std::array<std::pair<std::uint32_t, std::uint32_t>, 5>{
        {{D3DSAMP_MINFILTER, D3DTEXF_POINT}, {D3DSAMP_MAGFILTER, D3DTEXF_POINT}, {D3DSAMP_MIPFILTER, D3DTEXF_NONE},
         {D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}, {D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP}}}) {
        require(method(device, 69, {0, state, value}) == S_OK, "Could not set the virtual point sampler");
    }
    require(method(device, 65, {0, texture}) == S_OK &&
                method(device, 89, {D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1}) == S_OK,
            "Could not bind the virtual texture and FVF");
    address = vertex_data;
    for (const auto corner : {0u, 1u, 2u, 2u, 1u, 3u}) {
        const auto u = static_cast<float>(corner % 2);
        const auto v = static_cast<float>(corner / 2);
        for (const auto word : std::array{
                std::bit_cast<std::uint32_t>(0.5f + 6.0f * u), std::bit_cast<std::uint32_t>(0.5f + 6.0f * v),
                std::bit_cast<std::uint32_t>(0.5f), std::bit_cast<std::uint32_t>(1.0f), 0xff000000u,
                std::bit_cast<std::uint32_t>(u), std::bit_cast<std::uint32_t>(v)}) {
            put(address, word);
            address += 4;
        }
    }
    const auto draw = [&](std::uint32_t expected) {
        require(method(device, 41, {}) == S_OK &&
                    method(device, 83, {D3DPT_TRIANGLELIST, 2, vertex_data, 28}) == expected &&
                    method(device, 42, {}) == S_OK, "Virtual textured draw returned the wrong HRESULT");
    };
    require(method(buffers[0], 13, {out, 0, D3DLOCK_READONLY}) == S_OK,
            "Could not hold the active virtual texture backbuffer lock");
    draw(invalid);
    require(method(buffers[0], 14, {}) == S_OK, "Could not release the active virtual texture backbuffer lock");
    require(method(texture, 19, {0, out, 0, D3DLOCK_READONLY}) == S_OK,
            "Could not hold the already-uploaded virtual texture lock");
    draw(invalid);
    require(method(texture, 20, {0}) == S_OK && frames.empty() && scheduler->waits.empty(),
            "Rejected virtual textured draw advanced frame delivery or pacing");

    const auto expected_pixel = [&](std::size_t turn, std::size_t index) {
        const auto x = index % side;
        const auto y = index / side;
        const bool inside = x >= 1 && x < 7 && y >= 1 && y < 7;
        const auto texel = (y >= 4 ? 2u : 0u) + (x >= 4 ? 1u : 0u);
        const auto sampled = turn == 0 ? original[texel] : replacement[texel];
        return (inside ? sampled : backgrounds[turn]) | 0xff000000u;
    };
    for (std::size_t turn = 0; turn < 2; ++turn) {
        if (turn == 1) {
            upload(replacement);
        }
        draw(S_OK);
        require(method(device, 17, {0, 0, 0, 0}) == S_OK && frames.size() == turn + 1 &&
                    get_buffer(0) == buffers[0] && get_buffer(1) == buffers[1] &&
                    method(buffers[0], 2, {}) == 1 && method(buffers[1], 2, {}) == 1,
                "Virtual texture Present changed a stable COM wrapper or frame total");
        const auto& frame = frames.back();
        require(frame.width == side && frame.height == side && frame.guest_format == D3DFMT_X8R8G8B8 &&
                    frame.bgra.size() == side * side * 4, "Virtual texture frame lost its shape");
        for (std::size_t pixel = 0; pixel < side * side; ++pixel) {
            require(x86_abi::read32(frame.bgra, 4 * pixel) == expected_pixel(turn, pixel),
                    "Virtual textured Present lost sampled color, guard pixels or opaque alpha");
        }
    }
    for (std::size_t index = 0; index < buffers.size(); ++index) {
        require(method(buffers[index], 13, {out, 0, D3DLOCK_READONLY}) == S_OK && get(out) == side * 4,
                "Could not inspect the third backing and retained first frame");
        const auto pixels = get(out + 4);
        for (std::uint32_t pixel = 0; pixel < side * side; ++pixel) {
            const auto expected = index == 0 ? 0xff000000u : expected_pixel(0, pixel);
            require(get(pixels + 4 * pixel) == expected,
                    "Virtual texture rotation did not expose the initialized third backing and retained first frame");
        }
        require(method(buffers[index], 14, {}) == S_OK, "Could not unlock an inspected virtual backing");
    }
    using Nanoseconds = std::chrono::nanoseconds;
    constexpr Nanoseconds period{16'666'667};
    require(scheduler->waits == std::vector<Nanoseconds>{period, period * 2} &&
                method(device, 65, {0, 0}) == S_OK && method(texture, 2, {}) == 0 &&
                method(buffers[0], 2, {}) == 0 && method(buffers[1], 2, {}) == 0 &&
                method(device, 2, {}) == 0 && method(factory, 2, {}) == 0,
            "Virtual texture pacing or final COM retirement failed");
    std::puts("PASS: two virtual textured X8 frames preserved opaque BGRA, guards and three backing images");
}

void image_barrier(const vk::raii::CommandBuffer& command, const VulkanSurface& surface, Layout before, Layout after,
                   vk::PipelineStageFlags2 source, vk::AccessFlags2 source_access,
                   vk::PipelineStageFlags2 destination, vk::AccessFlags2 destination_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = source, .srcAccessMask = source_access, .dstStageMask = destination,
        .dstAccessMask = destination_access, .oldLayout = before, .newLayout = after,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = surface.image(), .subresourceRange = surface.range(),
    };
    command.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

struct Readback {
    vk::raii::DeviceMemory storage{nullptr};
    vk::raii::Buffer buffer;

    Readback(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, vk::DeviceSize size,
             vk::BufferUsageFlags usage = vk::BufferUsageFlagBits::eTransferDst)
        : buffer(device.createBuffer({.size = size, .usage = usage})) {
        const auto required = buffer.getMemoryRequirements();
        const auto memory = physical.getMemoryProperties();
        constexpr auto host = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        for (std::uint32_t type = 0; type < memory.memoryTypeCount; ++type) {
            if ((required.memoryTypeBits & (1u << type)) && (memory.memoryTypes[type].propertyFlags & host) == host) {
                storage = device.allocateMemory({.allocationSize = required.size, .memoryTypeIndex = type});
                break;
            }
        }
        require(static_cast<bool>(*storage), "No host-coherent storage for D3D9 Vulkan readback");
        buffer.bindMemory(*storage, 0);
    }
};

void submit(const vk::raii::Device& device, std::uint32_t family, const vk::raii::CommandBuffer& command) {
    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo info{.commandBuffer = *command};
    device.getQueue(family, 0).submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &info}, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("Guest D3D9 fixture submission timed out");
    }
}

void verify_gpu(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device, std::uint32_t family,
                const std::shared_ptr<VulkanValidationLog>& validation) {
    static_cast<void>(guest_blits(physical, device, validation));
    static_cast<void>(guest_blits(physical, device, validation, family));
    static_cast<void>(guest_blits(physical, device, validation, family, true));
    verify_virtual_texture(validation);
    auto blit = *guest_blits(physical, device);
    // The bridge and backend have been destroyed; only scheduled work owns the images.
    const Readback readback(physical, device, sizeof(Pixels));

    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 2});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    for (const auto* surface : {blit.source.get(), blit.destination.get()}) {
        image_barrier(command, *surface, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                      Stage::eClear, Access::eTransferWrite);
    }
    command.clearColorImage(blit.source->image(), Layout::eTransferDstOptimal,
                            vk::ClearColorValue{.float32 = std::array{0.0f, 1.0f, 1.0f, 1.0f}}, blit.source->range());
    command.clearColorImage(blit.destination->image(), Layout::eTransferDstOptimal,
                            vk::ClearColorValue{.float32 = {}}, blit.destination->range());
    for (const auto* surface : {blit.source.get(), blit.destination.get()}) {
        image_barrier(command, *surface, Layout::eTransferDstOptimal, Layout::eGeneral,
                      Stage::eClear, Access::eTransferWrite, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
    }
    command.end();
    submit(device, family, command);

    const auto destination = blit.destination;
    VulkanD3d9TransferQueue transfer(device, family);
    require(transfer.submit(std::move(blit), true, true) == S_OK, "Guest StretchRect did not submit Vulkan work");
    const auto& copy = commands.back();
    copy.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(copy, *destination, Layout::eGeneral, Layout::eTransferSrcOptimal,
                  Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
    constexpr vk::BufferImageCopy region{
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .imageExtent = {output_size.width, output_size.height, 1},
    };
    copy.copyImageToBuffer(destination->image(), Layout::eTransferSrcOptimal, *readback.buffer, region);
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    copy.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    copy.end();
    submit(device, family, copy);

    Pixels pixels{};
    std::memcpy(pixels.data(), readback.storage.mapMemory(0, sizeof(pixels)), sizeof(pixels));
    readback.storage.unmapMemory();
    for (std::size_t y = 0; y < output_size.height; ++y) {
        for (std::size_t x = 0; x < output_size.width; ++x) {
            const auto expected = x > 0 && x < 3 && y > 0 && y < 3 ? 0xff00ffffu : 0u;
            require(pixels[y * output_size.width + x] == expected, "Scheduled guest blit changed the wrong Vulkan texel");
        }
    }
}

void verify_paired_clear(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                         std::uint32_t family, vk::Format depth_format) {
    using Usage = vk::ImageUsageFlagBits;
    using Aspect = vk::ImageAspectFlagBits;
    constexpr auto transfer = Usage::eTransferSrc | Usage::eTransferDst;
    constexpr VulkanSurfaceDesc color_desc{vk::Format::eB8G8R8A8Unorm, output_size, transfer | Usage::eColorAttachment};
    const VulkanSurfaceDesc depth_desc{depth_format, output_size, transfer | Usage::eDepthStencilAttachment};
    const bool has_stencil = depth_format == vk::Format::eD24UnormS8Uint;
    const bool depth16 = depth_format == vk::Format::eD16Unorm;
    VulkanSurfaceStore store(physical, device);
    if (!store.supports(color_desc) || !store.supports(depth_desc)) {
        std::printf("SKIP: exact paired attachment readback requires BGRA8 and %s\n",
                    has_stencil ? "D24S8" : (depth16 ? "D16" : "D24X8"));
        return;
    }
    const auto color_id = store.create(color_desc);
    const auto depth_id = store.create(depth_desc);
    auto small_desc = depth_desc;
    --small_desc.extent.width;
    const auto small_id = store.create(small_desc);
    const auto color = store.acquire(color_id);
    const auto depth = store.acquire(depth_id);
    const auto small_depth = store.acquire(small_id);
    require(store.release(color_id) && store.release(depth_id) && store.release(small_id),
            "Paired proof could not release store IDs while retaining leases");
    VulkanD3d9TransferQueue queue(device, family);
    constexpr auto invalid = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    require(queue.clear_attachments(color, small_depth, false, false) == invalid &&
                queue.clear_attachments(depth, color, false, false) == invalid &&
                queue.clear_attachments(color, depth, false, false, {}, {2.0f, 0}) == invalid,
            "Paired clear accepted a mismatched extent, reversed roles or out-of-range depth");
    if (!has_stencil) {
        require(depth->range().aspectMask == Aspect::eDepth &&
                    queue.clear_attachments(color, depth, false, false, {}, {1.0f, 1}) == invalid,
                "Paired depth-only clear accepted a stencil aspect or value");
    }

    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr auto stencil_bytes = output_size.width * output_size.height;
    constexpr auto stencil_offset = 2 * sizeof(Pixels);
    const auto depth_stride = depth16 ? sizeof(std::uint16_t) : sizeof(std::uint32_t);
    const auto total_bytes = sizeof(Pixels) + stencil_bytes * depth_stride + (has_stencil ? stencil_bytes : 0);
    for (const bool repeated : {false, true}) {
        const auto clear_color = repeated ? std::array{0.0f, 1.0f, 0.0f, 1.0f} : std::array{1.0f, 0.0f, 0.0f, 1.0f};
        const auto stencil = has_stencil ? (repeated ? 0xc3u : 0x5au) : 0u;
        require(queue.clear_attachments(color, depth, repeated, repeated, {.float32 = clear_color},
                                        {repeated ? 0.0f : 1.0f, stencil}) == S_OK,
                "Production paired attachment clear failed");
        const Readback readback(physical, device, total_bytes);
        const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (const auto* surface : {color.get(), depth.get()}) {
            image_barrier(command, *surface, Layout::eGeneral, Layout::eTransferSrcOptimal,
                          Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
        }
        const auto copy = [&](const VulkanSurface& surface, Aspect aspect, vk::DeviceSize offset) {
            const vk::BufferImageCopy region{.bufferOffset = offset,
                .imageSubresource = {.aspectMask = aspect, .layerCount = 1},
                .imageExtent = {output_size.width, output_size.height, 1}};
            command.copyImageToBuffer(surface.image(), Layout::eTransferSrcOptimal, *readback.buffer, region);
        };
        copy(*color, Aspect::eColor, 0);
        copy(*depth, Aspect::eDepth, sizeof(Pixels));
        if (has_stencil) {
            copy(*depth, Aspect::eStencil, stencil_offset);
        }
        for (const auto* surface : {color.get(), depth.get()}) {
            image_barrier(command, *surface, Layout::eTransferSrcOptimal, Layout::eGeneral,
                          Stage::eCopy, Access::eTransferRead, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
        }
        constexpr vk::MemoryBarrier2 host{
            .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
        };
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        submit(device, family, command);
        const auto* mapped = static_cast<const std::byte*>(readback.storage.mapMemory(0, total_bytes));
        std::array<std::byte, stencil_offset + stencil_bytes> pixels{};
        std::memcpy(pixels.data(), mapped, total_bytes);
        readback.storage.unmapMemory();
        const auto depth_mask = depth16 ? 0xffffu : 0x00ffffffu;
        for (std::size_t index = 0; index < stencil_bytes; ++index) {
            std::uint32_t depth_word{};
            std::memcpy(&depth_word, pixels.data() + sizeof(Pixels) + index * depth_stride, depth_stride);
            require(x86_abi::read32(pixels, index * 4) == (repeated ? 0xff00ff00u : 0xffff0000u) &&
                        (depth_word & depth_mask) == (repeated ? 0u : depth_mask) &&
                        (!has_stencil || std::to_integer<std::uint32_t>(pixels[stencil_offset + index]) == stencil),
                    "Paired clear color or depth/stencil readback did not match");
        }
    }
    if (has_stencil) {
        std::puts("PASS: exact 16 BGRA, D24 and S8 texels from first-use and repeated paired attachment clears");
    } else {
        std::printf("PASS: exact 16 BGRA and %s texels from first-use and repeated depth-only paired clears\n",
                    depth16 ? "D16" : "D24X8");
    }
}

void verify_standalone_color_copy(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                  std::uint32_t family, std::uint32_t guest_format, bool maintenance5_enabled = false) {
    constexpr auto aspect = vk::ImageAspectFlagBits::eColor;
    const bool opaque = guest_format == D3DFMT_X1R5G5B5;
    const bool alpha_only = guest_format == D3DFMT_A8;
    VulkanD3d9Surfaces backend(physical, device, family, maintenance5_enabled);
    if (!backend.supports_surface_format(guest_format, false)) {
        std::printf("SKIP: exact %s readback requires Vulkan color attachment transfers\n",
                    alpha_only ? "alpha-only A8" : (opaque ? "X1R5G5B5" : "RGB565"));
        return;
    }
    const Win32D3d9SurfaceDesc desc{output_size.width, output_size.height, guest_format};
    const auto from = backend.create_surface(desc);
    const auto to = backend.create_surface(desc);
    require(from && to, "Vulkan advertised a packed target that it could not allocate");
    const auto source = backend.acquire_surface(*from);
    const auto destination = backend.acquire_surface(*to);
    const auto format = alpha_only ? vk::Format::eA8UnormKHR
                                   : (opaque ? vk::Format::eA1R5G5B5UnormPack16 : vk::Format::eR5G6B5UnormPack16);
    require(source && destination && source->description().format == format && destination->description().format == format,
            "Packed guest target did not retain its Vulkan backing format");
    VulkanD3d9TransferQueue queue(device, family);
    require(queue.copy_standalone_color(*source, *source, opaque, opaque) == static_cast<std::uint32_t>(D3DERR_INVALIDCALL),
            "Packed color accepted an aliasing copy");
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    constexpr std::array colors{
        std::array{0.0f, 0.0f, 0.0f, 1.0f},
        std::array{1.0f, 0.0f, 0.0f, 1.0f}, std::array{0.0f, 1.0f, 0.0f, 1.0f},
        std::array{0.0f, 0.0f, 1.0f, 1.0f}, std::array{1.0f, 1.0f, 1.0f, 1.0f},
    };
    constexpr std::array<std::uint16_t, colors.size()> rgb565{0, 0xf800, 0x07e0, 0x001f, 0xffff};
    constexpr std::array<std::uint16_t, colors.size()> x1rgb555{0x8000, 0xfc00, 0x83e0, 0x801f, 0xffff};
    constexpr std::array<std::uint16_t, colors.size()> alpha{0, 0x12, 0x34, 0x56, 0x78};
    constexpr auto texels = output_size.width * output_size.height;
    const auto stride = alpha_only ? sizeof(std::uint8_t) : sizeof(std::uint16_t);
    const auto bytes = stride * texels;
    const std::size_t first = opaque ? 0 : 1;
    for (std::size_t turn = first; turn < colors.size(); ++turn) {
        const bool initialized = opaque || turn > first;
        const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 2});
        if (turn != 0) {
            const auto& clear = commands.front();
            clear.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
            image_barrier(clear, *source, initialized ? Layout::eGeneral : Layout::eUndefined, Layout::eTransferDstOptimal,
                          initialized ? Stage::eAllCommands : Stage::eNone,
                          initialized ? Access::eMemoryWrite : Access::eNone, Stage::eClear, Access::eTransferWrite);
            auto color = colors[turn];
            if (alpha_only) {
                color[3] = static_cast<float>(alpha[turn]) / 255.0f;
            }
            clear.clearColorImage(source->image(), Layout::eTransferDstOptimal, {.float32 = color}, source->range());
            image_barrier(clear, *source, Layout::eTransferDstOptimal, Layout::eGeneral,
                          Stage::eClear, Access::eTransferWrite, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
            clear.end();
            submit(device, family, clear);
        }
        require(queue.copy_standalone_color(*source, *destination, true, initialized) == S_OK,
                "Production standalone color copy failed");

        std::array<std::byte, texels * sizeof(std::uint16_t)> pixels{};
        const Readback readback(physical, device, bytes);
        const auto& copy = commands.back();
        copy.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        image_barrier(copy, *destination, Layout::eGeneral, Layout::eTransferSrcOptimal,
                      Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
        constexpr vk::BufferImageCopy region{
            .imageSubresource = {.aspectMask = aspect, .layerCount = 1},
            .imageExtent = {output_size.width, output_size.height, 1},
        };
        copy.copyImageToBuffer(destination->image(), Layout::eTransferSrcOptimal, *readback.buffer, region);
        image_barrier(copy, *destination, Layout::eTransferSrcOptimal, Layout::eGeneral,
                      Stage::eCopy, Access::eTransferRead, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
        constexpr vk::MemoryBarrier2 host{
            .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
        };
        copy.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        copy.end();
        submit(device, family, copy);
        std::memcpy(pixels.data(), readback.storage.mapMemory(0, bytes), bytes);
        readback.storage.unmapMemory();
        for (std::size_t index = 0; index < texels; ++index) {
            std::uint16_t word{};
            std::memcpy(&word, pixels.data() + index * stride, stride);
            require(word == (alpha_only ? alpha[turn] : (opaque ? x1rgb555[turn] : rgb565[turn])),
                    "Copy changed an exact standalone color value");
        }
    }
    if (alpha_only) {
        std::puts("PASS: standalone Vulkan A8 copies preserved 64 exact one-byte alpha texels");
    } else {
        std::puts(opaque ? "PASS: standalone Vulkan X1R5G5B5 copies preserved 80 exact opaque packed words"
                         : "PASS: standalone Vulkan RGB565 copies preserved 64 exact packed color words");
    }
}

void verify_implicit_packed_capture(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                   std::uint32_t family, std::uint32_t color_format, std::uint32_t depth_format) {
    VulkanD3d9Surfaces backend(physical, device, family);
    if (!backend.supports_attachment_pair(color_format, depth_format)) {
        std::printf("SKIP: exact implicit packed capture requires color %u and depth %u attachment transfers\n",
                    color_format, depth_format);
        return;
    }
    using Aspect = vk::ImageAspectFlagBits;
    constexpr auto width = output_size.width;
    constexpr auto height = output_size.height;
    constexpr auto texels = width * height;
    const bool rgb565 = color_format == D3DFMT_R5G6B5;
    const bool depth16 = depth_format == D3DFMT_D16;
    const bool has_stencil = depth_format == D3DFMT_D24S8;
    const auto storage = depth16 ? vk::Format::eD16Unorm
        : (has_stencil ? vk::Format::eD24UnormS8Uint : vk::Format::eX8D24UnormPack32);
    const auto aspects = has_stencil ? Aspect::eDepth | Aspect::eStencil : vk::ImageAspectFlags{Aspect::eDepth};
    const auto color = backend.create_surface({.width = width, .height = height, .format = color_format,
                                               .implicit_color = true});
    const auto depth = backend.create_surface({width, height, depth_format, true});
    require(color && depth && backend.clear_attachment_pair(*color, *depth) == S_OK,
            "Vulkan failed to initialize the implicit packed color/depth pair");
    const auto color_image = backend.acquire_surface(*color);
    const auto depth_image = backend.acquire_surface(*depth);
    require(color_image && depth_image &&
                color_image->description().format ==
                    (rgb565 ? vk::Format::eR5G6B5UnormPack16 : vk::Format::eA1R5G5B5UnormPack16) &&
                depth_image->description().format == storage && depth_image->range().aspectMask == aspects,
            "Implicit pair did not use the claimed packed color/depth formats and aspects");
    const vk::ClearColorValue mixed{.float32 = std::array{9.0f / 31, 19.0f / (rgb565 ? 63.0f : 31.0f), 21.0f / 31, 1.0f}};
    VulkanD3d9TransferQueue queue(device, family);
    if (!has_stencil) {
        require(queue.clear_attachments(color_image, depth_image, true, true, mixed, {1.0f, 1}) ==
                    static_cast<std::uint32_t>(D3DERR_INVALIDCALL),
                "Packed depth-only pair accepted a stencil clear");
    }
    const auto stencil = has_stencil ? 0xc3u : 0u;
    require(queue.clear_attachments(color_image, depth_image, true, true, mixed, {1.0f, stencil}) == S_OK,
            "Packed color/depth clear failed");
    const auto depth_stride = depth16 ? sizeof(std::uint16_t) : sizeof(std::uint32_t);
    const auto stencil_offset = texels * depth_stride;
    const auto color_offset = stencil_offset + (has_stencil ? texels : 0);
    const auto byte_count = color_offset + texels * sizeof(std::uint16_t);
    std::array<std::byte, texels * (sizeof(std::uint32_t) + 1 + sizeof(std::uint16_t))> packed_bytes{};
    const Readback depth_readback(physical, device, byte_count);
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(command, *depth_image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                  Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
    image_barrier(command, *color_image, Layout::eGeneral, Layout::eTransferSrcOptimal,
                  Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
    const auto copy = [&](const VulkanSurface& surface, Aspect aspect, vk::DeviceSize offset) {
        const vk::BufferImageCopy region{.bufferOffset = offset, .imageSubresource = {.aspectMask = aspect, .layerCount = 1},
                                         .imageExtent = {width, height, 1}};
        command.copyImageToBuffer(surface.image(), Layout::eTransferSrcOptimal, *depth_readback.buffer, region);
    };
    copy(*depth_image, Aspect::eDepth, 0);
    if (has_stencil) {
        copy(*depth_image, Aspect::eStencil, stencil_offset);
    }
    copy(*color_image, Aspect::eColor, color_offset);
    image_barrier(command, *color_image, Layout::eTransferSrcOptimal, Layout::eGeneral,
                  Stage::eCopy, Access::eTransferRead, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    submit(device, family, command);
    std::memcpy(packed_bytes.data(), depth_readback.storage.mapMemory(0, byte_count), byte_count);
    depth_readback.storage.unmapMemory();
    Win32D3d9Frame frame;
    require(backend.capture_frame(*color, frame) == S_OK && frame.width == width && frame.height == height &&
                frame.guest_format == color_format && frame.bgra.size() == sizeof(Pixels),
            "Vulkan packed capture lost canonical BGRA frame shape or format metadata");
    const auto depth_mask = depth16 ? 0xffffu : 0x00ffffffu;
    for (std::size_t index = 0; index < texels; ++index) {
        std::uint32_t value{};
        std::uint16_t packed_word{};
        std::memcpy(&value, packed_bytes.data() + index * depth_stride, depth_stride);
        std::memcpy(&packed_word, packed_bytes.data() + color_offset + index * sizeof(packed_word), sizeof(packed_word));
        require((value & depth_mask) == depth_mask && packed_word == (rgb565 ? 0x4a75u : 0xa675u) &&
                    x86_abi::read32(frame.bgra, index * 4) == (rgb565 ? 0xff4a4dadu : 0xff4a9cadu) &&
                    (!has_stencil || std::to_integer<std::uint32_t>(packed_bytes[stencil_offset + index]) == stencil),
                "Implicit packed color, converted pixels or depth/stencil changed");
    }
    std::printf("PASS: implicit color %u depth %u had 16 exact packed/opaque BGRA values and 16 depth words%s\n",
                color_format, depth_format, has_stencil ? " plus 16 stencil bytes" : "");
}

void verify_explicit_alpha_depth_clear(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                      std::uint32_t family, VulkanD3d9Surfaces& disabled, std::uint32_t format) {
    constexpr vk::Extent2D extent{8, 8};
    constexpr auto texels = extent.width * extent.height;
    constexpr std::size_t alpha_offset = 16;
    constexpr std::size_t depth_offset = alpha_offset + texels + 16;
    constexpr std::size_t stencil_offset = depth_offset + texels * 4 + 16;
    constexpr std::size_t bytes = stencil_offset + texels + 16;
    constexpr auto color_aspect = vk::ImageAspectFlagBits::eColor;
    constexpr auto depth_aspect = vk::ImageAspectFlagBits::eDepth;
    constexpr auto stencil_aspect = vk::ImageAspectFlagBits::eStencil;
    constexpr auto invalid = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
    const bool depth16 = format == D3DFMT_D16;
    const bool has_stencil = format == D3DFMT_D24S8;
    const auto depth_stride = depth16 ? 2u : 4u;
    VulkanD3d9Surfaces backend(physical, device, family, true);
    require(!backend.supports_explicit_alpha_depth_clear(D3DFMT_D32),
            "A8 clear capability claimed an unrelated depth format");
    if (!backend.supports_explicit_alpha_depth_clear(format)) {
        std::printf("SKIP: Vulkan A8/depth format %u requires both attachment formats\n", format);
        return;
    }

    const auto color = backend.create_surface({extent.width, extent.height, D3DFMT_A8});
    const auto depth = backend.create_surface({extent.width, extent.height, format, true});
    const auto mismatch = backend.create_surface({extent.width - 1, extent.height, format, true});
    const auto wrong_color = backend.create_surface({extent.width, extent.height, D3DFMT_A8R8G8B8});
    VulkanD3d9Surfaces other(physical, device, family, true);
    const auto foreign = other.create_surface({extent.width, extent.height, format, true});
    require(color && depth && mismatch && wrong_color && foreign, "Could not allocate the owned A8/depth clear fixtures");
    const auto alpha_image = backend.acquire_surface(*color);
    const auto depth_image = backend.acquire_surface(*depth);
    const auto depth_aspects = has_stencil ? depth_aspect | stencil_aspect : vk::ImageAspectFlags{depth_aspect};
    require(alpha_image && depth_image && alpha_image->range().aspectMask == color_aspect &&
                depth_image->range().aspectMask == depth_aspects, "Explicit clear did not preserve the native Vulkan aspects");
    require(!disabled.supports_explicit_alpha_depth_clear(format) &&
                disabled.clear_explicit_alpha_depth(*color, *depth, 0, 1.0f, std::nullopt) ==
                    static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE),
            "Explicit A8/depth clear was callable without logical maintenance5");

    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const Readback readback(physical, device, bytes);
    enum class Stencil { omit, uniform, split };
    const auto split_stencil = [](std::size_t pixel) {
        return pixel % extent.width < 4 ? std::byte{0x5a} : std::byte{0x35};
    };
    const auto region = [&](vk::ImageAspectFlagBits aspect, vk::DeviceSize offset) {
        return vk::BufferImageCopy{.bufferOffset = offset,
            .imageSubresource = {.aspectMask = aspect, .layerCount = 1}, .imageExtent = {extent.width, extent.height, 1}};
    };
    const auto read_exact = [&](std::byte alpha_byte, std::uint32_t expected_depth, Stencil stencil) {
        auto* mapped = readback.storage.mapMemory(0, bytes);
        std::memset(mapped, 0xa5, bytes);
        readback.storage.unmapMemory();
        const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        const auto copy = [&](const VulkanSurface& surface, vk::ImageAspectFlagBits aspect, vk::DeviceSize offset) {
            command.copyImageToBuffer(surface.image(), Layout::eTransferSrcOptimal, *readback.buffer, region(aspect, offset));
        };
        for (const auto* surface : {alpha_image.get(), depth_image.get()}) {
            image_barrier(command, *surface, Layout::eGeneral, Layout::eTransferSrcOptimal,
                          Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
        }
        copy(*alpha_image, color_aspect, alpha_offset);
        copy(*depth_image, depth_aspect, depth_offset);
        if (stencil != Stencil::omit) {
            copy(*depth_image, stencil_aspect, stencil_offset);
        }
        for (const auto* surface : {alpha_image.get(), depth_image.get()}) {
            image_barrier(command, *surface, Layout::eTransferSrcOptimal, Layout::eGeneral,
                          Stage::eCopy, Access::eTransferRead, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
        }
        constexpr vk::MemoryBarrier2 host{.srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
            .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead};
        command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        command.end();
        submit(device, family, command);

        std::array<std::byte, bytes> actual{};
        mapped = readback.storage.mapMemory(0, bytes);
        std::memcpy(actual.data(), mapped, bytes);
        readback.storage.unmapMemory();
        std::array<std::byte, bytes> expected{};
        expected.fill(std::byte{0xa5});
        for (std::size_t pixel = 0; pixel < texels; ++pixel) {
            expected[alpha_offset + pixel] = alpha_byte;
            const auto depth_byte = depth_offset + pixel * depth_stride;
            std::memcpy(expected.data() + depth_byte, &expected_depth, depth_stride);
            if (!depth16) {
                // Copying a 24-bit depth aspect does not define the high byte of its four-byte texel.
                actual[depth_byte + 3] = expected[depth_byte + 3];
            }
            if (stencil != Stencil::omit) {
                expected[stencil_offset + pixel] = stencil == Stencil::split ? split_stencil(pixel) : std::byte{0x35};
            }
        }
        require(actual == expected, "Explicit paired clear changed exact alpha, depth, stencil or canaries");
    };

    const auto full_depth = depth16 ? 0xffffu : 0xffffffu;
    const auto near_depth = depth16 ? 0x4000u : 0x400000u;
    require(backend.clear_explicit_alpha_depth(*color, *depth, 0x11223344u, 1.0f, std::nullopt) == S_OK,
            "Could not first-clear the standalone Vulkan A8/depth pair");
    require(backend.clear_explicit_alpha_depth(*color, *mismatch, 0, 1.0f, std::nullopt) == invalid &&
                backend.clear_explicit_alpha_depth(*wrong_color, *depth, 0, 1.0f, std::nullopt) == invalid &&
                backend.clear_explicit_alpha_depth(*color, *foreign, 0, 1.0f, std::nullopt) == invalid &&
                backend.clear_explicit_alpha_depth(*color, *depth, 0, std::numeric_limits<float>::quiet_NaN(),
                                                   std::nullopt) == invalid,
            "Explicit clear accepted invalid ownership, extent, format or depth");
    read_exact(std::byte{0x11}, full_depth, Stencil::omit);
    if (has_stencil) {
        require(backend.clear_explicit_alpha_depth(*color, *depth, 0x11223344u, 1.0f, std::uint8_t{0x35}) == S_OK,
                "Could not seed stencil with an explicit paired clear");
        read_exact(std::byte{0x11}, full_depth, Stencil::uniform);
        const Readback seed(physical, device, texels, vk::BufferUsageFlagBits::eTransferSrc);
        auto* mapped = static_cast<std::byte*>(seed.storage.mapMemory(0, texels));
        for (std::size_t pixel = 0; pixel < texels; ++pixel) {
            mapped[pixel] = split_stencil(pixel);
        }
        seed.storage.unmapMemory();
        const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        image_barrier(command, *depth_image, Layout::eGeneral, Layout::eTransferDstOptimal,
                      Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite, Stage::eCopy, Access::eTransferWrite);
        command.copyBufferToImage(*seed.buffer, depth_image->image(), Layout::eTransferDstOptimal, region(stencil_aspect, 0));
        image_barrier(command, *depth_image, Layout::eTransferDstOptimal, Layout::eGeneral,
                      Stage::eCopy, Access::eTransferWrite, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
        command.end();
        submit(device, family, command);
    } else {
        require(backend.clear_explicit_alpha_depth(*color, *depth, 0, 1.0f, std::uint8_t{0x35}) == invalid,
                "Depth-only Vulkan format accepted an explicit stencil clear");
    }
    require(backend.clear_explicit_alpha_depth(*color, *depth, 0xcbee5017u, 0.25f, std::nullopt) == S_OK,
            "Could not repeat the standalone Vulkan color/depth clear");
    read_exact(std::byte{0xcb}, near_depth, has_stencil ? Stencil::split : Stencil::omit);
    std::printf("PASS: A8/depth format %u exact alpha and depth clear/readback%s, guards intact\n", format,
                has_stencil ? ", explicit stencil and preserved nonuniform stencil" : "");
}

void verify_alpha_only_copy(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                            std::uint32_t family) {
    using Usage = vk::ImageUsageFlagBits;
    constexpr auto target = Usage::eColorAttachment | Usage::eTransferSrc | Usage::eTransferDst;
    const Win32D3d9SurfaceDesc guest{output_size.width, output_size.height, D3DFMT_A8};
    VulkanD3d9Surfaces disabled(physical, device, family);
    VulkanSurfaceStore default_store(physical, device);
    require(!disabled.supports_surface_format(D3DFMT_A8, false) && !disabled.supports_explicit_alpha_depth_clear(D3DFMT_D16) &&
                !disabled.create_surface(guest) &&
                !default_store.supports({vk::Format::eA8UnormKHR, output_size, target}),
            "A8 was advertised or allocated when logical maintenance5 was disabled");
    std::puts("PASS: standalone A8 stays unavailable on the default Vulkan logical device");
    auto selected = create_device_with_optional_maintenance5(physical, family);
    if (!selected.maintenance5_enabled) {
        std::puts("SKIP: standalone Vulkan A8 copy requires logical maintenance5");
        return;
    }
    verify_standalone_color_copy(physical, selected.device, family, D3DFMT_A8, selected.maintenance5_enabled);
    for (const auto format : std::array<std::uint32_t, 3>{D3DFMT_D16, D3DFMT_D24S8, D3DFMT_D24X8}) {
        verify_explicit_alpha_depth_clear(physical, selected.device, family, disabled, format);
    }
}

void verify_d24x8_copy(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                       std::uint32_t family) {
    constexpr auto aspect = vk::ImageAspectFlagBits::eDepth;
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 2});
    VulkanD3d9TransferQueue queue(device, family);
    VulkanD3d9Surfaces backend(physical, device, [&](VulkanD3d9Blit blit) {
        const auto& source = *blit.source;
        const auto& command = commands.front();
        command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        image_barrier(command, source, Layout::eUndefined, Layout::eTransferDstOptimal, {}, {},
                      Stage::eClear, Access::eTransferWrite);
        command.clearDepthStencilImage(source.image(), Layout::eTransferDstOptimal, {1.0f, 0}, source.range());
        image_barrier(command, source, Layout::eTransferDstOptimal, Layout::eGeneral,
                      Stage::eClear, Access::eTransferWrite, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
        command.end();
        submit(device, family, command);
        return queue.submit(std::move(blit), true, false);
    });
    if (!backend.supports_surface_format(D3DFMT_D24X8, true)) {
        std::puts("SKIP: exact D24X8 readback requires X8_D24_UNORM_PACK32 depth transfers");
        return;
    }
    const Win32D3d9SurfaceDesc desc{output_size.width, output_size.height, D3DFMT_D24X8, true};
    const auto from = backend.create_surface(desc);
    const auto to = backend.create_surface(desc);
    require(from && to, "Vulkan claimed D24X8 but did not allocate both depth images");
    const auto destination = backend.acquire_surface(*to);
    require(destination && destination->description().format == vk::Format::eX8D24UnormPack32 &&
                destination->range().aspectMask == aspect &&
                backend.stretch_rect(*from, *to, {}) == S_OK,
            "D24X8 copy used an incorrect Vulkan format, aspect or transfer path");
    const Readback readback(physical, device, sizeof(Pixels));
    const auto& copy = commands.back();
    copy.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(copy, *destination, Layout::eGeneral, Layout::eTransferSrcOptimal,
                  Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
    constexpr vk::BufferImageCopy region{
        .imageSubresource = {.aspectMask = aspect, .layerCount = 1},
        .imageExtent = {output_size.width, output_size.height, 1},
    };
    copy.copyImageToBuffer(destination->image(), Layout::eTransferSrcOptimal, *readback.buffer, region);
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    copy.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    copy.end();
    submit(device, family, copy);
    Pixels pixels{};
    std::memcpy(pixels.data(), readback.storage.mapMemory(0, sizeof(pixels)), sizeof(pixels));
    readback.storage.unmapMemory();
    for (const auto word : pixels) {
        require((word & 0x00ffffffu) == 0x00ffffffu, "D24X8 copy lost the exact 24-bit depth value");
    }
    std::puts("PASS: standalone D24X8 Vulkan copy preserved all 16 depth texels without stencil");
}

void verify_implicit_color_alpha(const vk::raii::PhysicalDevice& physical, const vk::raii::Device& device,
                                 std::uint32_t family) {
    VulkanD3d9Surfaces backend(physical, device, family);
    if (!backend.supports_attachment_pair(D3DFMT_A8R8G8B8, D3DFMT_D24S8)) {
        std::puts("SKIP: implicit color alpha readback requires BGRA8 and D24S8");
        return;
    }
    constexpr auto width = output_size.width;
    constexpr auto height = output_size.height;
    require(backend.supports_attachment_pair(D3DFMT_X8R8G8B8, D3DFMT_D24S8) &&
                backend.supports_surface_format(D3DFMT_X8R8G8B8, false),
            "Vulkan did not report its X8 attachment and standalone roles");
    const auto a8 = backend.create_surface({.width = width, .height = height, .format = D3DFMT_A8R8G8B8,
                                            .implicit_color = true});
    const auto x8 = backend.create_surface({.width = width, .height = height, .format = D3DFMT_X8R8G8B8,
                                            .implicit_color = true});
    const auto standalone = backend.create_surface({width, height, D3DFMT_X8R8G8B8});
    const auto depth = backend.create_surface({width, height, D3DFMT_D24S8, true});
    require(a8 && x8 && standalone && depth && backend.clear_attachment_pair(*a8, *depth) == S_OK &&
                backend.clear_attachment_pair(*x8, *depth) == S_OK,
            "Vulkan color initialization failed");
    constexpr auto unavailable = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    require(backend.stretch_rect(*a8, *x8, {}) == unavailable && backend.stretch_rect(*x8, *a8, {}) == unavailable &&
                backend.stretch_rect(*a8, *standalone, {}) == unavailable &&
                backend.stretch_rect(*standalone, *a8, {}) == unavailable,
            "Vulkan backend treated A8 and X8 as interchangeable");

    constexpr auto byte_count = 3 * sizeof(Pixels);
    const Readback readback(physical, device, byte_count);
    const auto pool = device.createCommandPool({.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& command = commands.front();
    const std::array surfaces{backend.acquire_surface(*a8), backend.acquire_surface(*x8), backend.acquire_surface(*standalone)};
    command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    for (std::size_t index = 0; index < surfaces.size(); ++index) {
        const auto& surface = surfaces[index];
        require(surface && surface->description().format == vk::Format::eB8G8R8A8Unorm,
                "Guest color did not use native BGRA8 storage");
        image_barrier(command, *surface, Layout::eGeneral, Layout::eTransferSrcOptimal,
                      Stage::eAllCommands, Access::eMemoryWrite, Stage::eCopy, Access::eTransferRead);
        const vk::BufferImageCopy region{.bufferOffset = index * sizeof(Pixels),
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
            .imageExtent = {width, height, 1}};
        command.copyImageToBuffer(surface->image(), Layout::eTransferSrcOptimal, *readback.buffer, region);
        image_barrier(command, *surface, Layout::eTransferSrcOptimal, Layout::eGeneral,
                      Stage::eCopy, Access::eTransferRead, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
    }
    constexpr vk::MemoryBarrier2 host{
        .srcStageMask = Stage::eCopy, .srcAccessMask = Access::eTransferWrite,
        .dstStageMask = Stage::eHost, .dstAccessMask = Access::eHostRead,
    };
    command.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    command.end();
    submit(device, family, command);
    std::array<Pixels, 3> pixels{};
    std::memcpy(pixels.data(), readback.storage.mapMemory(0, byte_count), byte_count);
    readback.storage.unmapMemory();
    for (std::size_t index = 0; index < pixels.front().size(); ++index) {
        require(pixels[0][index] == 0 && pixels[1][index] == 0xff000000u && pixels[2][index] == 0xff000000u,
                "A8 and X8 raw BGRA alpha did not match the bridge's transparent/opaque semantics");
    }
    std::puts("PASS: exact 16 transparent A8 and 32 opaque X8 raw Vulkan BGRA texels");

    const auto paint_commands = device.allocateCommandBuffers({.commandPool = *pool, .commandBufferCount = 1});
    const auto& paint = paint_commands.front();
    const auto& opaque = *surfaces[1];
    paint.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    image_barrier(paint, opaque, Layout::eGeneral, Layout::eTransferDstOptimal,
                  Stage::eAllCommands, Access::eMemoryWrite, Stage::eClear, Access::eTransferWrite);
    constexpr vk::ClearColorValue red{.float32 = std::array{1.0f, 0.0f, 0.0f, 1.0f}};
    paint.clearColorImage(opaque.image(), Layout::eTransferDstOptimal, red, opaque.range());
    image_barrier(paint, opaque, Layout::eTransferDstOptimal, Layout::eGeneral,
                  Stage::eClear, Access::eTransferWrite, Stage::eAllCommands, Access::eMemoryRead | Access::eMemoryWrite);
    paint.end();
    submit(device, family, paint);
    Win32D3d9Frame capture;
    require(backend.capture_frame(*x8, capture) == S_OK && capture.bgra.size() == sizeof(Pixels),
            "Production Vulkan frame capture failed for a known non-black surface");
    Pixels red_pixels{};
    std::memcpy(red_pixels.data(), capture.bgra.data(), capture.bgra.size());
    for (const auto pixel : red_pixels) {
        require(pixel == 0xffff0000u, "Production capture lost Vulkan BGRA channel order or source data");
    }
    std::puts("PASS: production frame capture read 16 authored opaque red Vulkan BGRA pixels");
}

void run(const std::shared_ptr<VulkanValidationLog>& validation) {
    const VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, validation.get());
    const auto messenger = validation->watch(instance);
    constexpr auto required = vk::FormatFeatureFlagBits::eColorAttachment | vk::FormatFeatureFlagBits::eTransferSrc |
                              vk::FormatFeatureFlagBits::eTransferDst | vk::FormatFeatureFlagBits::eBlitSrc |
                              vk::FormatFeatureFlagBits::eBlitDst;
    for (const auto& physical : instance.enumeratePhysicalDevices()) {
        const auto adapter = find_graphics_queue(physical);
        const auto features = physical.getFormatProperties(vk::Format::eB8G8R8A8Unorm).optimalTilingFeatures;
        if (adapter && (features & required) == required) {
            const auto device = create_device(physical, adapter->queue_family);
            verify_gpu(physical, device, adapter->queue_family, validation);
            verify_paired_clear(physical, device, adapter->queue_family, vk::Format::eD16Unorm);
            verify_paired_clear(physical, device, adapter->queue_family, vk::Format::eD24UnormS8Uint);
            verify_paired_clear(physical, device, adapter->queue_family, vk::Format::eX8D24UnormPack32);
            verify_d24x8_copy(physical, device, adapter->queue_family);
            verify_standalone_color_copy(physical, device, adapter->queue_family, D3DFMT_R5G6B5);
            verify_standalone_color_copy(physical, device, adapter->queue_family, D3DFMT_X1R5G5B5);
            for (const auto [color, depth] : packed_pairs) {
                verify_implicit_packed_capture(physical, device, adapter->queue_family, color, depth);
            }
            verify_alpha_only_copy(physical, device, adapter->queue_family);
            verify_implicit_color_alpha(physical, device, adapter->queue_family);
            return;
        }
    }
    throw std::runtime_error("No Vulkan 1.3 graphics adapter supports the guest D3D9 color blit");
}

} // namespace

int main() {
    try {
        const auto validation = std::make_shared<VulkanValidationLog>();
        run(validation);
        validation->require_clean();
        std::puts("PASS: owned D3D9 bridge submitted guest blits, cleaned up live surfaces, and matched Vulkan readback");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
