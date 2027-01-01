#include "win32_d3d9.hpp"
#include "x86_abi.hpp"

#include <d3d9.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <future>
#include <latch>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace pirates;
constexpr auto invalid_call = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
constexpr auto invalid_device = static_cast<std::uint32_t>(D3DERR_INVALIDDEVICE);
constexpr auto not_available = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
constexpr auto bad_pointer = static_cast<std::uint32_t>(E_POINTER);
constexpr std::uint32_t adapter_identifier_size = 1100;
constexpr std::uint32_t multithreaded_software = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED;
static_assert(multithreaded_software == 0x24);
static_assert(Win32D3d9Frame::bgra_size(4, 3) == 48 && Win32D3d9Frame::bgra_size(8192, 4096) == 128u * 1024u * 1024u);
static_assert(!Win32D3d9Frame::bgra_size(0, 3) && !Win32D3d9Frame::bgra_size(8192, 4097) &&
              !Win32D3d9Frame::bgra_size(0xffffffffu, 0xffffffffu));

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct ProbeRefreshScheduler final : Win32D3d9RefreshScheduler {
    std::chrono::nanoseconds elapsed() const noexcept override { return time; }

    bool wait_until(std::chrono::nanoseconds deadline) override {
        waits.push_back(deadline);
        if (on_wait) {
            on_wait();
        }
        if (refuse) {
            return false;
        }
        time = deadline - (short_wait ? std::chrono::nanoseconds{1} : std::chrono::nanoseconds{});
        return true;
    }

    std::chrono::nanoseconds time{};
    std::vector<std::chrono::nanoseconds> waits;
    std::function<void()> on_wait;
    bool refuse{};
    bool short_wait{};
};

struct ProbeSurface final : Win32D3d9Surface {
    ProbeSurface(Win32D3d9SurfaceDesc info, std::size_t& live) : description(info), live_count(live) { ++live_count; }
    ~ProbeSurface() override { --live_count; }

    Win32D3d9SurfaceDesc description;
    std::array<std::uint32_t, 256> pixels{};
    std::size_t& live_count;
};

struct ProbeBackend : Win32D3d9Backend {
    bool supports_surface_format(std::uint32_t format, bool depth_stencil) const override {
        ++format_queries;
        return format == (depth_stencil ? depth_format : color_format);
    }

    bool supports_attachment_pair(std::uint32_t color, std::uint32_t depth) const override {
        return (packed_color && color == packed_color && depth == packed_depth) ||
               (offer_depth_only_pair && (color == D3DFMT_A8R8G8B8 || color == D3DFMT_X8R8G8B8) &&
                (depth == D3DFMT_D16 || depth == D3DFMT_D24X8)) ||
               (offer_pair && (color == D3DFMT_A8R8G8B8 || (offer_opaque_pair && color == D3DFMT_X8R8G8B8)) &&
                depth == D3DFMT_D24S8);
    }

    std::unique_ptr<Win32D3d9Surface> create_surface(const Win32D3d9SurfaceDesc& description) override {
        ++creations;
        if (description.width > 16 || description.height > 16 || (fail_depth && description.depth_stencil)) {
            return {};
        }
        auto surface = std::make_unique<ProbeSurface>(description, live);
        last_surface = surface.get();
        return surface;
    }

    std::optional<std::uint32_t> clear_attachment_pair(Win32D3d9Surface& color, Win32D3d9Surface& depth) override {
        ++pair_clears;
        const auto& a = static_cast<ProbeSurface&>(color).description;
        const auto& b = static_cast<ProbeSurface&>(depth).description;
        check(a.implicit_color && !a.depth_stencil && b.depth_stencil && supports_attachment_pair(a.format, b.format) &&
              a.width == b.width && a.height == b.height, "Clear did not receive the matching implicit surfaces");
        return pair_result;
    }

    std::optional<std::uint32_t> capture_frame(const Win32D3d9Surface& color, Win32D3d9Frame& frame) override {
        ++frame_captures;
        const auto& surface = static_cast<const ProbeSurface&>(color);
        const auto& desc = surface.description;
        check(desc.implicit_color && !desc.depth_stencil, "Capture received a non-backbuffer surface");
        if (capture_result == S_OK) {
            frame = {desc.width, desc.height, desc.format,
                     std::vector<std::byte>(malform_capture ? 1u : *Win32D3d9Frame::bgra_size(desc.width, desc.height),
                                            std::byte{0x2b})};
            if (desc.lockable && !malform_capture) {
                std::memcpy(frame.bgra.data(), surface.pixels.data(), frame.bgra.size());
            }
        }
        return capture_result;
    }

    bool supports_lockable_backbuffer(std::uint32_t format) const override {
        return offer_lock && (format == D3DFMT_A8R8G8B8 || format == D3DFMT_X8R8G8B8);
    }

    std::optional<std::uint32_t> upload_backbuffer(Win32D3d9Surface& color, std::span<const std::byte> bgra) override {
        ++frame_uploads;
        auto& surface = static_cast<ProbeSurface&>(color);
        check(surface.description.lockable && bgra.size() == Win32D3d9Frame::bgra_size(surface.description.width,
              surface.description.height), "Upload received a bad writable surface or extent");
        if (upload_result == S_OK) {
            std::memcpy(surface.pixels.data(), bgra.data(), bgra.size());
        }
        return upload_result;
    }

    std::uint32_t stretch_rect(Win32D3d9Surface& source, Win32D3d9Surface& destination,
                               const Win32D3d9StretchRect& request) override {
        ++calls;
        last_request = request;
        auto& from = static_cast<ProbeSurface&>(source);
        auto& to = static_cast<ProbeSurface&>(destination);
        const auto bounds = [](const ProbeSurface& surface) {
            return Win32D3d9Rect{0, 0, static_cast<std::int32_t>(surface.description.width),
                                 static_cast<std::int32_t>(surface.description.height)};
        };
        const auto src = request.source_rect.value_or(bounds(from));
        const auto dst = request.destination_rect.value_or(bounds(to));
        const auto before = from.pixels;
        if (result == 0) {
            for (auto y = dst.top; y < dst.bottom; ++y) {
                for (auto x = dst.left; x < dst.right; ++x) {
                    const auto sx = src.left + (x - dst.left) * (src.right - src.left) / (dst.right - dst.left);
                    const auto sy = src.top + (y - dst.top) * (src.bottom - src.top) / (dst.bottom - dst.top);
                    to.pixels[static_cast<std::uint32_t>(y) * to.description.width + static_cast<std::uint32_t>(x)] =
                        before[static_cast<std::uint32_t>(sy) * from.description.width + static_cast<std::uint32_t>(sx)];
                }
            }
        }
        return result;
    }

    std::size_t live{};
    std::size_t calls{};
    std::size_t creations{};
    std::size_t pair_clears{};
    std::size_t frame_captures{};
    std::size_t frame_uploads{};
    bool offer_pair{};
    std::uint32_t packed_color{};
    std::uint32_t packed_depth{};
    bool offer_depth_only_pair{};
    bool offer_opaque_pair{};
    bool offer_lock{};
    bool fail_depth{};
    bool malform_capture{};
    std::uint32_t pair_result{};
    std::uint32_t capture_result{};
    std::uint32_t upload_result{};
    mutable std::size_t format_queries{};
    std::uint32_t color_format = D3DFMT_A8R8G8B8;
    std::uint32_t depth_format = D3DFMT_D24S8;
    ProbeSurface* last_surface{};
    std::optional<Win32D3d9StretchRect> last_request{};
    std::uint32_t result{};
};

struct DrawProbeBackend : ProbeBackend, Win32D3d9DrawBackend {
    std::uint32_t draw_primitive_up(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        std::span<const Win32D3d9XyzrhwDiffuseVertex> vertices, const Win32D3d9DrawState& state) override {
        const auto& target = static_cast<const ProbeSurface&>(color).description;
        const auto& zbuffer = static_cast<const ProbeSurface&>(depth).description;
        check(target.implicit_color && target.format == expected_color &&
                  zbuffer.depth_stencil && zbuffer.format == D3DFMT_D24S8,
              "DrawPrimitiveUP selected the wrong implicit attachments");
        ++draws;
        last_vertices.assign(vertices.begin(), vertices.end());
        draw_state = state;
        return draw_result;
    }

    std::size_t draws{};
    std::uint32_t expected_color = D3DFMT_A8R8G8B8;
    std::uint32_t draw_result{};
    Win32D3d9DrawState draw_state{};
    std::vector<Win32D3d9XyzrhwDiffuseVertex> last_vertices;
};

struct TextureProbeBackend : DrawProbeBackend, Win32D3d9TextureBackend {
    [[nodiscard]] bool supports_stage0_texture() const override { return enabled; }

    std::unique_ptr<Win32D3d9Surface> create_texture(std::uint32_t width, std::uint32_t height) override {
        ++texture_creations;
        auto texture = std::make_unique<ProbeSurface>(Win32D3d9SurfaceDesc{width, height, D3DFMT_A8R8G8B8}, live);
        last_texture = texture.get();
        return texture;
    }

    std::uint32_t upload_texture(Win32D3d9Surface& texture, std::span<const std::byte> bgra) override {
        ++texture_uploads;
        auto& resource = static_cast<ProbeSurface&>(texture);
        check(&resource == last_texture && bgra.size() ==
                  Win32D3d9Frame::bgra_size(resource.description.width, resource.description.height),
              "Texture upload changed identity or tight BGRA byte size");
        if (texture_upload_result == S_OK) {
            std::memcpy(resource.pixels.data(), bgra.data(), bgra.size());
        }
        return texture_upload_result;
    }

    std::uint32_t draw_primitive_up_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        const Win32D3d9Surface* stage0, std::span<const Win32D3d9XyzrhwDiffuseTextureVertex> vertices,
        const Win32D3d9DrawState& state, const Win32D3d9TextureCombiner& combiner) override {
        check(static_cast<const ProbeSurface&>(color).description.implicit_color &&
                  static_cast<const ProbeSurface&>(depth).description.format == D3DFMT_D24S8 &&
                  (!stage0 || stage0 == last_texture) && vertices.size() == 3,
              "Textured UP selected the wrong implicit attachments, texture or primitive count");
        ++texture_draws;
        sampled = stage0 != nullptr;
        last_uv = {vertices[0].u, vertices[0].v, vertices[2].u, vertices[2].v};
        last_diffuse = vertices[1].diffuse;
        selected_combiner = combiner;
        draw_state = state;
        return draw_result;
    }

    bool enabled{true};
    bool sampled{};
    std::size_t texture_creations{};
    std::size_t texture_uploads{};
    std::size_t texture_draws{};
    std::uint32_t texture_upload_result{};
    std::uint32_t last_diffuse{};
    std::array<float, 4> last_uv{};
    Win32D3d9TextureCombiner selected_combiner{};
    ProbeSurface* last_texture{};
};

struct DualTextureProbeBackend final : TextureProbeBackend, Win32D3d9DualTextureBackend {
    [[nodiscard]] bool supports_dual_texture() const override { return dual_enabled; }

    std::uint32_t draw_primitive_up_dual_texture(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        const std::array<const Win32D3d9Surface*, 2>& textures,
        std::span<const Win32D3d9XyzrhwDiffuseDualTextureVertex> vertices, const Win32D3d9DrawState& state,
        const std::array<Win32D3d9TextureCombiner, 2>& combiners) override {
        check(static_cast<const ProbeSurface&>(color).description.implicit_color &&
                  static_cast<const ProbeSurface&>(depth).description.format == D3DFMT_D24S8 &&
                  textures[0] && textures[1] && vertices.size() == 3,
              "Dual draw selected the wrong implicit attachments, textures or primitive count");
        for (std::size_t slot = 0; slot < textures.size(); ++slot) {
            const auto& texture = static_cast<const ProbeSurface&>(*textures[slot]);
            std::memcpy(&sampled_pixels[slot], texture.pixels.data(), sizeof(std::uint32_t));
        }
        ++dual_draws;
        last_dual_vertices.assign(vertices.begin(), vertices.end());
        selected_combiners = combiners;
        draw_state = state;
        return draw_result;
    }

    bool dual_enabled{true};
    std::size_t dual_draws{};
    std::array<std::uint32_t, 2> sampled_pixels{};
    std::vector<Win32D3d9XyzrhwDiffuseDualTextureVertex> last_dual_vertices;
    std::array<Win32D3d9TextureCombiner, 2> selected_combiners{};
};

struct ExplicitClearProbeBackend final : ProbeBackend, Win32D3d9ExplicitClearBackend {
    [[nodiscard]] bool supports_explicit_alpha_depth_clear(std::uint32_t format) const override {
        return explicit_depth_format != 0 && format == explicit_depth_format;
    }

    std::uint32_t clear_explicit_alpha_depth(Win32D3d9Surface& color, Win32D3d9Surface& depth,
        std::uint32_t argb, float z, std::optional<std::uint8_t> stencil) override {
        const auto& target = static_cast<const ProbeSurface&>(color).description;
        const auto& zbuffer = static_cast<const ProbeSurface&>(depth).description;
        check(!target.implicit_color && target.format == D3DFMT_A8 &&
                  zbuffer.depth_stencil && zbuffer.format == explicit_depth_format,
              "Explicit clear did not select the standalone alpha/depth surfaces");
        ++clears;
        last_argb = argb;
        last_z = z;
        last_stencil = stencil;
        return clear_result;
    }

    std::uint32_t explicit_depth_format{};
    std::size_t clears{};
    std::uint32_t clear_result{};
    std::uint32_t last_argb{};
    float last_z{};
    std::optional<std::uint8_t> last_stencil;
};

class Fixture {
public:
    static constexpr std::uint32_t stack = 0x100020;
    static constexpr std::uint32_t out = 0x100200;
    static constexpr std::uint32_t parameters = 0x100300;
    static constexpr std::uint32_t scratch = 0x100400;
    static constexpr std::uint32_t arena = 0x200000;
    static constexpr std::uint32_t read_only = 0x300000;
    static constexpr std::uint32_t identifier = 0x400004;
    static constexpr std::uint32_t gamma = 0x500004;

    explicit Fixture(std::uint32_t arena_capacity = 4096)
        : graphics(std::make_shared<Win32D3d9>(arena, arena_capacity, backend)),
          thunks(std::filesystem::temp_directory_path(), {}, {}, {.d3d9 = graphics}) {
        put(parameters + 32, 1);
    }

    explicit Fixture(Win32D3d9AdapterIdentity identity)
        : graphics(std::make_shared<Win32D3d9>(arena, 4096, backend, std::move(identity))),
          thunks(std::filesystem::temp_directory_path(), {}, {}, {.d3d9 = graphics}) {
        put(parameters + 32, 1);
    }

    explicit Fixture(std::vector<Win32D3d9DisplayMode> modes)
        : graphics(std::make_shared<Win32D3d9>(arena, 4096, backend, Win32D3d9AdapterIdentity{}, std::move(modes))),
          thunks(std::filesystem::temp_directory_path(), {}, {}, {.d3d9 = graphics}) {
        put(parameters + 32, 1);
    }

    Fixture(Win32D3d9DisplayMode current, std::shared_ptr<ProbeBackend> custom_backend)
        : backend(std::move(custom_backend)),
          graphics(std::make_shared<Win32D3d9>(arena, 4096, backend, Win32D3d9AdapterIdentity{},
                                              std::vector{current}, current)),
          thunks(std::filesystem::temp_directory_path(), {}, {}, {.d3d9 = graphics}) {
        put(parameters + 32, 1);
    }

    Fixture(std::vector<Win32D3d9DisplayMode> modes, Win32D3d9DisplayMode current, std::uint32_t arena_capacity = 4096,
            Win32D3d9FrameSink frame_sink = {}, std::optional<Win32D3d9HeadlessFullscreen> headless_fullscreen = {},
            std::shared_ptr<ProbeBackend> custom_backend = std::make_shared<ProbeBackend>())
        : backend(std::move(custom_backend)),
          graphics(std::make_shared<Win32D3d9>(arena, arena_capacity, backend, Win32D3d9AdapterIdentity{},
                                              std::move(modes), current, std::move(frame_sink), headless_fullscreen)),
          thunks(std::filesystem::temp_directory_path(), {}, {}, {.d3d9 = graphics}) {
        put(parameters + 32, 1);
    }

    void put(std::uint32_t address, std::uint32_t value) { x86_abi::write32(memory.write(address, 4), 0, value); }
    std::uint32_t get(std::uint32_t address) const { return x86_abi::read32(memory.read(address, 4)); }
    void guid(std::uint32_t address, const GUID& value) { std::memcpy(memory.write(address, 16).data(), &value, 16); }

    std::uint32_t factory() {
        const auto object = invoke(Win32D3d9::imports().front().guest_address, {32});
        check(object >= arena && object < arena + backing.size(), "Factory did not return a guest pointer");
        return object;
    }

    std::uint32_t device(std::uint32_t factory) {
        check(method(factory, 16, {0, D3DDEVTYPE_HAL, 0, 0, parameters, out}) == 0, "CreateDevice failed");
        return get(out);
    }

    std::uint32_t make_surface(std::uint32_t device, std::uint32_t format, bool depth = false, bool discard = false) {
        check(method(device, depth ? 29u : 28u, {4, 4, format, 0, 0, discard, out, 0}) == 0, "CreateSurface failed");
        return get(out);
    }

    std::uint32_t method(std::uint32_t object, std::uint32_t slot, std::initializer_list<std::uint32_t> tail,
                         std::uint32_t guest_stack = stack, std::uint32_t initial_eax = 0) {
        std::vector<std::uint32_t> args{object};
        args.insert(args.end(), tail.begin(), tail.end());
        return invoke(entry(object, slot), args, guest_stack, initial_eax);
    }

    std::uint32_t entry(std::uint32_t object, std::uint32_t slot) const { return get(get(object) + slot * 4); }

    bool refuses(std::uint32_t thunk) {
        X86ThreadState state{0, stack, thunk, 0x4321};
        return !thunks.invoke(state, memory) && state.eip == thunk && state.esp == stack;
    }

    std::uint32_t invoke(std::uint32_t thunk, std::initializer_list<std::uint32_t> args) {
        return invoke(thunk, std::span(args.begin(), args.size()));
    }

    std::shared_ptr<ProbeBackend> backend = std::make_shared<ProbeBackend>();
    std::shared_ptr<Win32D3d9> graphics;
    Win32Thunks thunks;

private:
    std::uint32_t invoke(std::uint32_t thunk, std::span<const std::uint32_t> args, std::uint32_t guest_stack = stack,
                         std::uint32_t initial_eax = 0) {
        constexpr std::uint32_t continuation = 0x401000;
        constexpr std::uint32_t canary = 0x5a5aa5a5;
        put(guest_stack - 4, canary);
        put(guest_stack, continuation);
        auto cursor = guest_stack + 4;
        for (const auto argument : args) {
            put(cursor, argument);
            cursor += 4;
        }
        put(cursor, canary);
        X86ThreadState state{initial_eax, guest_stack, thunk, 0x4321};
        check(thunks.invoke(state, memory), "D3D9 thunk rejected a supported entry");
        check(state.eip == continuation && state.esp == cursor && state.last_error == 0x4321,
              "Incorrect x86 stdcall return, stack cleanup or LastError");
        check(get(guest_stack - 4) == canary && get(guest_stack) == continuation && get(cursor) == canary,
              "D3D9 thunk changed stack canaries or the return address");
        cursor = guest_stack + 4;
        for (const auto argument : args) {
            check(get(cursor) == argument, "D3D9 thunk overwrote a caller argument");
            cursor += 4;
        }
        return state.eax;
    }

    std::array<std::byte, 0x500> heap{};
    std::array<std::byte, 4096> backing{};
    std::array<std::byte, adapter_identifier_size> read_only_output{};
    std::array<std::byte, adapter_identifier_size + 8> adapter_output{};
    std::array<std::byte, sizeof(D3DGAMMARAMP) + 8> gamma_output{};
    const std::array<X86MemoryRegion, 5> regions{{{0x100000, heap}, {arena, backing},
                                                  {read_only, read_only_output, false},
                                                  {identifier - 4, adapter_output}, {gamma - 4, gamma_output}}};
    const X86Memory memory{regions};
};

void verify_adapter_identifier() {
    constexpr std::uint32_t slot = 5;
    constexpr auto output = Fixture::identifier;
    constexpr std::uint32_t canary = 0xa5a5a5a5;
    constexpr std::string_view authored_name{"Authored Vulkan surface adapter"};
    static_assert(offsetof(D3DADAPTER_IDENTIFIER9, Description) == 512 &&
                  offsetof(D3DADAPTER_IDENTIFIER9, VendorId) == 1064 &&
                  offsetof(D3DADAPTER_IDENTIFIER9, DeviceId) == 1068 &&
                  offsetof(D3DADAPTER_IDENTIFIER9, WHQLLevel) + sizeof(DWORD) == adapter_identifier_size);

    const auto fill = [&](Fixture& guest) {
        guest.put(output - 4, canary);
        for (std::uint32_t offset = 0; offset <= adapter_identifier_size; offset += 4) {
            guest.put(output + offset, canary);
        }
    };
    const auto verify_record = [&](const Fixture& guest, std::span<const std::byte> expected) {
        check(guest.get(output - 4) == canary && guest.get(output + adapter_identifier_size) == canary,
              "GetAdapterIdentifier wrote outside its 1100-byte guest record");
        for (std::uint32_t offset = 0; offset < adapter_identifier_size; offset += 4) {
            check(guest.get(output + offset) == x86_abi::read32(expected, offset),
                  "GetAdapterIdentifier returned unexpected identity or padding bytes");
        }
    };
    const auto expected_record = [](std::string_view name, std::uint32_t vendor, std::uint32_t device) {
        std::array<std::byte, adapter_identifier_size> expected{};
        std::memcpy(expected.data() + 512, name.data(), name.size());
        x86_abi::write32(expected, 1064, vendor);
        x86_abi::write32(expected, 1068, device);
        return expected;
    };

    Fixture guest(Win32D3d9AdapterIdentity{std::string(authored_name), 0x1234, 0xabcd});
    const auto factory = guest.factory();
    const auto description = guest.thunks.describe(guest.entry(factory, slot));
    check(description && description->interface_name == "IDirect3D9" &&
              description->symbol == Pe32ImportSymbol{std::string_view{"GetAdapterIdentifier"}},
          "GetAdapterIdentifier was not published in the guest IDirect3D9 vtable");
    const auto expected = expected_record(authored_name, 0x1234, 0xabcd);
    for (const auto flags : {0u, static_cast<std::uint32_t>(D3DENUM_WHQL_LEVEL)}) {
        fill(guest);
        check(guest.method(factory, slot, {0, flags, output}) == 0, "GetAdapterIdentifier rejected valid flags");
        verify_record(guest, expected);
    }

    fill(guest);
    check(guest.method(factory, slot, {1, 0, output}) == invalid_call &&
              guest.method(factory, slot, {UINT32_MAX, 0, 0}) == invalid_call,
          "GetAdapterIdentifier accepted an invalid adapter");
    for (const auto flags : {1u, 4u, UINT32_MAX}) {
        check(guest.method(factory, slot, {0, flags, output}) == invalid_call,
              "GetAdapterIdentifier accepted unsupported flags");
    }
    std::array<std::byte, adapter_identifier_size> unchanged;
    unchanged.fill(std::byte{0xa5});
    verify_record(guest, unchanged);

    guest.put(Fixture::scratch, canary);
    const auto vtable = guest.get(factory);
    for (const auto address : {0u, Fixture::scratch, Fixture::read_only, factory}) {
        check(guest.method(factory, slot, {0, 0, address}) == invalid_call,
              "GetAdapterIdentifier accepted an invalid, short, read-only or reserved output");
    }
    check(guest.get(Fixture::scratch) == canary && guest.get(Fixture::read_only) == 0 && guest.get(factory) == vtable,
          "GetAdapterIdentifier modified a rejected output");
    check(guest.method(factory, 2, {}) == 0, "GetAdapterIdentifier retained the factory");

    Fixture fallback;
    const auto default_factory = fallback.factory();
    fill(fallback);
    check(fallback.method(default_factory, slot, {0, 0, output}) == 0, "Default adapter identity lookup failed");
    verify_record(fallback, expected_record("Pirates Direct3D9 surface bridge", 0, 0));

    Fixture long_name(Win32D3d9AdapterIdentity{std::string(600, 'x'), 1, 2});
    const auto long_name_factory = long_name.factory();
    fill(long_name);
    check(long_name.method(long_name_factory, slot, {0, 0, output}) == 0, "Long adapter description lookup failed");
    verify_record(long_name, expected_record(std::string(511, 'x'), 1, 2));
}

void verify_adapter_modes() {
    constexpr std::uint32_t count_slot = 6;
    constexpr std::uint32_t enum_slot = 7;
    constexpr std::uint32_t output = Fixture::out;
    constexpr std::uint32_t size = 16;
    constexpr std::uint32_t canary = 0xa5a5a5a5;
    static_assert(sizeof(D3DDISPLAYMODE) == size && offsetof(D3DDISPLAYMODE, Width) == 0 &&
                  offsetof(D3DDISPLAYMODE, Height) == 4 && offsetof(D3DDISPLAYMODE, RefreshRate) == 8 &&
                  offsetof(D3DDISPLAYMODE, Format) == 12);

    constexpr std::array rgb32{
        Win32D3d9DisplayMode{1920, 1080, 144, D3DFMT_X8R8G8B8},
        Win32D3d9DisplayMode{800, 600, 75, D3DFMT_X8R8G8B8},
        Win32D3d9DisplayMode{800, 600, 60, D3DFMT_X8R8G8B8},
    };
    constexpr std::array rgb16{
        Win32D3d9DisplayMode{640, 480, 60, D3DFMT_R5G6B5},
        Win32D3d9DisplayMode{1024, 768, 60, D3DFMT_R5G6B5},
    };
    std::vector injected{rgb32[0], rgb16[0], rgb32[1], rgb16[1], rgb32[2]};
    Fixture guest(injected);
    injected[0] = {};
    injected.clear();
    const auto factory = guest.factory();
    const auto count = [&](std::uint32_t adapter, std::uint32_t format) {
        return guest.method(factory, count_slot, {adapter, format});
    };
    const auto enumerate = [&](std::uint32_t adapter, std::uint32_t format, std::uint32_t index, std::uint32_t address) {
        return guest.method(factory, enum_slot, {adapter, format, index, address});
    };
    const auto fill = [&] {
        guest.put(output - 4, canary);
        for (std::uint32_t offset = 0; offset <= size; offset += 4) {
            guest.put(output + offset, canary);
        }
    };
    const auto verify_order = [&](std::uint32_t format, std::span<const Win32D3d9DisplayMode> expected) {
        const auto mode_count = count(0, format);
        check(mode_count == expected.size(), "GetAdapterModeCount differs from the injected mode list");
        for (std::uint32_t index = 0; index < mode_count; ++index) {
            fill();
            check(enumerate(0, format, index, output) == 0, "EnumAdapterModes rejected an index included in the count");
            const auto& mode = expected[index];
            check(guest.get(output) == mode.width && guest.get(output + 4) == mode.height &&
                      guest.get(output + 8) == mode.refresh_rate && guest.get(output + 12) == mode.format,
                  "EnumAdapterModes changed mode fields or injected ordering");
            check(guest.get(output - 4) == canary && guest.get(output + size) == canary,
                  "EnumAdapterModes wrote outside a 16-byte guest mode");
        }
    };
    verify_order(D3DFMT_X8R8G8B8, rgb32);
    verify_order(D3DFMT_R5G6B5, rgb16);
    verify_order(D3DFMT_X8R8G8B8, rgb32);

    fill();
    const auto total = count(0, D3DFMT_X8R8G8B8);
    check(count(1, D3DFMT_X8R8G8B8) == 0 && count(UINT32_MAX, D3DFMT_X8R8G8B8) == 0 &&
              count(0, D3DFMT_UNKNOWN) == 0 && count(0, D3DFMT_A8R8G8B8) == 0,
          "GetAdapterModeCount advertised an invalid adapter or absent format");
    check(enumerate(1, D3DFMT_X8R8G8B8, 0, output) == invalid_call &&
              enumerate(0, D3DFMT_A8R8G8B8, 0, output) == invalid_call &&
              enumerate(0, D3DFMT_X8R8G8B8, total, output) == invalid_call &&
              enumerate(0, D3DFMT_X8R8G8B8, UINT32_MAX, output) == invalid_call,
          "EnumAdapterModes accepted an invalid adapter, format or index");
    check(guest.get(output - 4) == canary, "Invalid mode query touched the leading canary");
    for (std::uint32_t offset = 0; offset <= size; offset += 4) {
        check(guest.get(output + offset) == canary, "Invalid mode query modified guest output");
    }

    constexpr auto short_output = Fixture::scratch + 0xf4;
    guest.put(short_output, canary);
    guest.put(short_output + 8, canary);
    const auto vtable = guest.get(factory);
    for (const auto address : {0u, short_output, Fixture::read_only, factory}) {
        check(enumerate(0, D3DFMT_X8R8G8B8, 0, address) == invalid_call,
              "EnumAdapterModes accepted an invalid, short, read-only or reserved guest output");
    }
    check(guest.get(short_output) == canary && guest.get(short_output + 8) == canary &&
              guest.get(Fixture::read_only) == 0 && guest.get(factory) == vtable,
          "EnumAdapterModes modified a rejected output");
    check(guest.method(factory, 2, {}) == 0, "Mode enumeration retained the factory");

    Fixture headless_without_modes;
    const auto empty_factory = headless_without_modes.factory();
    check(headless_without_modes.method(empty_factory, count_slot, {0, D3DFMT_X8R8G8B8}) == 0 &&
              headless_without_modes.method(empty_factory, enum_slot, {0, D3DFMT_X8R8G8B8, 0, output}) == invalid_call,
          "Bridge without an injected mode list fabricated display modes");
}

void verify_current_adapter_mode() {
    constexpr std::uint32_t count_slot = 6;
    constexpr std::uint32_t enum_slot = 7;
    constexpr std::uint32_t current_slot = 8;
    constexpr std::uint32_t output = Fixture::out;
    constexpr std::uint32_t canary = 0xa5a5a5a5;
    constexpr Win32D3d9DisplayMode first{800, 600, 60, D3DFMT_X8R8G8B8};
    constexpr Win32D3d9DisplayMode second{1024, 768, 75, D3DFMT_X8R8G8B8};
    constexpr Win32D3d9DisplayMode expected_current{1366, 768, 59, D3DFMT_X8R8G8B8};

    const auto fill = [&](Fixture& guest) {
        guest.put(output - 4, canary);
        for (std::uint32_t offset = 0; offset <= 16; offset += 4) {
            guest.put(output + offset, canary);
        }
    };
    const auto verify_mode = [&](const Fixture& guest, const Win32D3d9DisplayMode& expected) {
        check(guest.get(output - 4) == canary && guest.get(output + 16) == canary,
              "Display mode query wrote outside a 16-byte guest mode");
        check(guest.get(output) == expected.width && guest.get(output + 4) == expected.height &&
                  guest.get(output + 8) == expected.refresh_rate && guest.get(output + 12) == expected.format,
              "Display mode query returned unexpected mode bytes");
    };
    constexpr Win32D3d9DisplayMode untouched{canary, canary, canary, canary};

    Fixture guest({first, second}, expected_current);
    const auto factory = guest.factory();
    const auto description = guest.thunks.describe(guest.entry(factory, current_slot));
    check(description && description->interface_name == "IDirect3D9" &&
              description->symbol == Pe32ImportSymbol{std::string_view{"GetAdapterDisplayMode"}},
          "GetAdapterDisplayMode was not published in the guest IDirect3D9 vtable");
    check(guest.method(factory, count_slot, {0, D3DFMT_X8R8G8B8}) == 2,
          "Current display mode changed the enumerated mode count");
    fill(guest);
    check(guest.method(factory, enum_slot, {0, D3DFMT_X8R8G8B8, 0, output}) == 0,
          "Current display mode changed availability of the first enumerated mode");
    verify_mode(guest, first);
    fill(guest);
    check(guest.method(factory, current_slot, {0, output}) == 0, "GetAdapterDisplayMode rejected an injected current mode");
    verify_mode(guest, expected_current);
    check(guest.method(factory, count_slot, {0, D3DFMT_X8R8G8B8}) == 2,
          "Querying the current mode modified the enumerated list");
    check(guest.method(factory, enum_slot, {0, D3DFMT_X8R8G8B8, 1, output}) == 0,
          "Current mode query changed availability of the second enumerated entry");
    verify_mode(guest, second);
    check(guest.method(factory, current_slot, {0, output}) == 0, "Current mode could not be queried a second time");
    verify_mode(guest, expected_current);

    fill(guest);
    check(guest.method(factory, current_slot, {1, output}) == invalid_call &&
              guest.method(factory, current_slot, {UINT32_MAX, 0}) == invalid_call,
          "GetAdapterDisplayMode accepted an invalid adapter");
    verify_mode(guest, untouched);
    constexpr auto short_output = Fixture::scratch + 0xf4;
    guest.put(short_output, canary);
    guest.put(short_output + 8, canary);
    const auto vtable = guest.get(factory);
    for (const auto address : {0u, short_output, Fixture::read_only, factory}) {
        check(guest.method(factory, current_slot, {0, address}) == invalid_call,
              "GetAdapterDisplayMode accepted an invalid guest output");
    }
    check(guest.get(short_output) == canary && guest.get(short_output + 8) == canary &&
              guest.get(Fixture::read_only) == 0 && guest.get(factory) == vtable,
          "GetAdapterDisplayMode modified a rejected output");
    check(guest.method(factory, 2, {}) == 0, "GetAdapterDisplayMode retained the factory");

    Fixture missing(std::vector{first, second});
    const auto missing_factory = missing.factory();
    fill(missing);
    check(missing.method(missing_factory, current_slot, {0, output}) == not_available &&
              missing.method(missing_factory, current_slot, {0, Fixture::read_only}) == invalid_call,
          "GetAdapterDisplayMode did not distinguish a missing current mode from an invalid output");
    verify_mode(missing, untouched);
    check(missing.method(missing_factory, count_slot, {0, D3DFMT_X8R8G8B8}) == 2,
          "A missing current mode changed the enumerated selection");
}

void verify_device_type() {
    constexpr std::uint32_t slot = 9;
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr std::uint32_t target = D3DFMT_A8R8G8B8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, display};
    Fixture guest({desktop}, desktop);
    const auto factory = guest.factory();
    const auto description = guest.thunks.describe(guest.entry(factory, slot));
    check(description && description->interface_name == "IDirect3D9" &&
              description->symbol == Pe32ImportSymbol{std::string_view{"CheckDeviceType"}},
          "CheckDeviceType was not published in the guest IDirect3D9 vtable");
    const auto query = [&](std::uint32_t adapter, std::uint32_t type, std::uint32_t screen,
                           std::uint32_t backbuffer, std::uint32_t windowed) {
        return guest.method(factory, slot, {adapter, type, screen, backbuffer, windowed});
    };
    for (const auto windowed : {1u, 2u, UINT32_MAX}) {
        check(query(0, D3DDEVTYPE_HAL, display, target, windowed) == 0,
              "CheckDeviceType rejected the supported windowed color target");
    }
    check(query(0, D3DDEVTYPE_HAL, display, target, 0) == not_available &&
              query(0, D3DDEVTYPE_HAL, display, display, 0) == not_available,
          "CheckDeviceType advertised unsupported fullscreen presentation");
    for (const auto format : {D3DFMT_X8R8G8B8, D3DFMT_UNKNOWN, D3DFMT_R5G6B5, D3DFMT_D24S8}) {
        check(query(0, D3DDEVTYPE_HAL, display, static_cast<std::uint32_t>(format), 1) == not_available,
              "CheckDeviceType advertised an unsupported backbuffer format");
    }
    check(query(0, D3DDEVTYPE_HAL, target, target, 1) == not_available &&
              query(0, D3DDEVTYPE_HAL, D3DFMT_UNKNOWN, target, 1) == invalid_call,
          "CheckDeviceType accepted a mismatched or unspecified display format");
    check(query(1, D3DDEVTYPE_HAL, display, target, 1) == invalid_call &&
              query(UINT32_MAX, D3DDEVTYPE_HAL, display, target, 0) == invalid_call,
          "CheckDeviceType accepted an invalid adapter");
    for (const auto type : {D3DDEVTYPE_REF, D3DDEVTYPE_SW, D3DDEVTYPE_NULLREF}) {
        check(query(0, static_cast<std::uint32_t>(type), display, target, 1) == not_available,
              "CheckDeviceType advertised an unsupported non-HAL device");
    }
    check(query(0, 0, display, target, 1) == invalid_call && query(0, 99, display, target, 1) == invalid_call,
          "CheckDeviceType accepted an unknown device type");
    check(guest.backend->live == 0 && guest.backend->calls == 0 && guest.method(factory, 2, {}) == 0,
          "CheckDeviceType allocated resources or retained the factory");

    Fixture missing(std::vector{desktop});
    const auto missing_factory = missing.factory();
    check(missing.method(missing_factory, slot, {0, D3DDEVTYPE_HAL, display, target, 1}) == not_available,
          "CheckDeviceType used an enumerated mode without a current desktop mode");

    constexpr Win32D3d9DisplayMode legacy_desktop{800, 600, 60, D3DFMT_R5G6B5};
    Fixture incompatible({desktop, legacy_desktop}, legacy_desktop);
    const auto incompatible_factory = incompatible.factory();
    check(incompatible.method(incompatible_factory, slot, {0, D3DDEVTYPE_HAL, display, target, 1}) == not_available,
          "CheckDeviceType used a matching enumerated format instead of the current desktop format");
}

void verify_device_format() {
    constexpr std::uint32_t slot = 10;
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr std::uint32_t color = D3DFMT_A8R8G8B8;
    constexpr std::uint32_t depth = D3DFMT_D24S8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, display};
    Fixture guest({desktop}, desktop);
    const auto factory = guest.factory();
    const auto description = guest.thunks.describe(guest.entry(factory, slot));
    check(description && description->interface_name == "IDirect3D9" &&
              description->symbol == Pe32ImportSymbol{std::string_view{"CheckDeviceFormat"}},
          "CheckDeviceFormat was not published in the guest IDirect3D9 vtable");
    const auto query = [&](std::uint32_t adapter, std::uint32_t type, std::uint32_t screen, std::uint32_t usage,
                           std::uint32_t resource, std::uint32_t format) {
        return guest.method(factory, slot, {adapter, type, screen, usage, resource, format});
    };
    const auto surface = [&](std::uint32_t usage, std::uint32_t format) {
        return query(0, D3DDEVTYPE_HAL, display, usage, D3DRTYPE_SURFACE, format);
    };

    check(surface(D3DUSAGE_RENDERTARGET, color) == 0 && surface(D3DUSAGE_DEPTHSTENCIL, depth) == 0,
          "CheckDeviceFormat rejected a backend-supported surface role");
    check(surface(D3DUSAGE_RENDERTARGET, D3DFMT_R8G8B8) == not_available &&
              surface(D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8) == not_available &&
              surface(D3DUSAGE_DEPTHSTENCIL, D3DFMT_D32) == not_available,
          "CheckDeviceFormat advertised a surface format absent from this backend");
    check(surface(D3DUSAGE_RENDERTARGET, depth) == not_available &&
              surface(D3DUSAGE_DEPTHSTENCIL, color) == invalid_call &&
              surface(D3DUSAGE_DEPTHSTENCIL, display) == invalid_call &&
              surface(D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL, color) == invalid_call,
          "CheckDeviceFormat accepted a mismatched or combined surface role");

    guest.backend->color_format = D3DFMT_X8R8G8B8;
    guest.backend->depth_format = D3DFMT_D32;
    check(surface(D3DUSAGE_RENDERTARGET, display) == 0 && surface(D3DUSAGE_DEPTHSTENCIL, D3DFMT_D32) == 0 &&
              surface(D3DUSAGE_RENDERTARGET, color) == not_available &&
              surface(D3DUSAGE_DEPTHSTENCIL, depth) == not_available,
          "CheckDeviceFormat ignored the backend's role-specific capabilities");
    guest.backend->depth_format = D3DFMT_D16;
    check(surface(D3DUSAGE_DEPTHSTENCIL, D3DFMT_D16) == 0 &&
              surface(D3DUSAGE_RENDERTARGET, D3DFMT_D16) == not_available,
          "CheckDeviceFormat did not distinguish the depth-only D16 role");
    guest.backend->color_format = D3DFMT_R8G8B8;
    check(surface(D3DUSAGE_RENDERTARGET, D3DFMT_R8G8B8) == not_available,
          "CheckDeviceFormat accepted a format outside the guest render-target contract");
    guest.backend->color_format = color;

    check(surface(0, color) == not_available &&
              surface(D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING, color) == not_available &&
              query(0, D3DDEVTYPE_HAL, display, D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, color) == not_available,
          "CheckDeviceFormat advertised an unsupported usage or resource role");
    check(surface(D3DUSAGE_RENDERTARGET, D3DFMT_UNKNOWN) == invalid_call &&
              query(0, D3DDEVTYPE_HAL, D3DFMT_UNKNOWN, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, color) == invalid_call &&
              query(0, D3DDEVTYPE_HAL, color, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, color) == not_available,
          "CheckDeviceFormat accepted an invalid or mismatched display or check format");
    check(query(0, D3DDEVTYPE_HAL, display, D3DUSAGE_RENDERTARGET, 0, color) == invalid_call &&
              query(0, D3DDEVTYPE_HAL, display, D3DUSAGE_RENDERTARGET, 99, color) == invalid_call &&
              query(1, D3DDEVTYPE_HAL, display, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, color) == invalid_call,
          "CheckDeviceFormat accepted an invalid resource type or adapter");
    check(query(0, 99, display, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, color) == invalid_call &&
              query(0, D3DDEVTYPE_REF, display, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, color) == not_available,
          "CheckDeviceFormat accepted an invalid or unimplemented device");
    check(guest.backend->creations == 0 && guest.backend->live == 0 && guest.backend->calls == 0 &&
              guest.method(factory, 2, {}) == 0,
          "CheckDeviceFormat allocated a surface, submitted work or retained the factory");

    Fixture missing(std::vector{desktop});
    const auto missing_factory = missing.factory();
    check(missing.method(missing_factory, slot, {0, D3DDEVTYPE_HAL, display, D3DUSAGE_RENDERTARGET,
                                                D3DRTYPE_SURFACE, color}) == not_available,
          "CheckDeviceFormat inferred support without a current desktop mode");
}

void verify_multisample_query() {
    constexpr std::uint32_t slot = 11;
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr std::uint32_t color = D3DFMT_A8R8G8B8;
    constexpr std::uint32_t depth = D3DFMT_D24S8;
    constexpr std::uint32_t none = D3DMULTISAMPLE_NONE;
    constexpr std::uint32_t output = Fixture::out;
    constexpr std::uint32_t canary = 0xa5a5a5a5;
    constexpr std::uint32_t unchanged = 0x5a5a5a5a;
    Fixture guest;
    const auto factory = guest.factory();
    const auto description = guest.thunks.describe(guest.entry(factory, slot));
    check(description && description->interface_name == "IDirect3D9" &&
              description->symbol == Pe32ImportSymbol{std::string_view{"CheckDeviceMultiSampleType"}},
          "CheckDeviceMultiSampleType was not published in the guest IDirect3D9 vtable");
    const auto query = [&](std::uint32_t adapter, std::uint32_t type, std::uint32_t format, std::uint32_t windowed,
                           std::uint32_t samples, std::uint32_t quality) {
        return guest.method(factory, slot, {adapter, type, format, windowed, samples, quality});
    };
    const auto verify_quality = [&](std::uint32_t expected) {
        check(guest.get(output - 4) == canary && guest.get(output) == expected && guest.get(output + 4) == canary,
              "CheckDeviceMultiSampleType returned an incorrect quality value or modified its canaries");
    };
    guest.put(output - 4, canary);
    guest.put(output + 4, canary);

    for (const auto format : {color, depth}) {
        guest.put(output, unchanged);
        check(query(0, D3DDEVTYPE_HAL, format, 2, none, output) == 0,
              "CheckDeviceMultiSampleType rejected single-sample support on an explicit windowed surface");
        verify_quality(1);
        check(query(0, D3DDEVTYPE_HAL, format, 1, none, 0) == 0,
              "CheckDeviceMultiSampleType rejected an omitted optional quality output");
    }

    guest.put(output, unchanged);
    const auto before_rejections = guest.backend->format_queries;
    check(query(0, D3DDEVTYPE_HAL, display, 0, none, 0) == not_available &&
              query(0, D3DDEVTYPE_HAL, color, 0, none, output) == not_available,
          "CheckDeviceMultiSampleType advertised unsupported fullscreen operation");
    for (const auto samples : {D3DMULTISAMPLE_NONMASKABLE, D3DMULTISAMPLE_2_SAMPLES, D3DMULTISAMPLE_16_SAMPLES}) {
        check(query(0, D3DDEVTYPE_HAL, color, 1, static_cast<std::uint32_t>(samples), output) == not_available,
              "CheckDeviceMultiSampleType advertised unsupported multisampling");
    }
    check(query(1, D3DDEVTYPE_HAL, color, 1, none, output) == invalid_call &&
              query(0, 99, color, 1, none, output) == invalid_call &&
              query(0, D3DDEVTYPE_HAL, D3DFMT_UNKNOWN, 1, none, output) == invalid_call &&
              query(0, D3DDEVTYPE_HAL, color, 1, 17, output) == invalid_call &&
              query(0, D3DDEVTYPE_HAL, color, 1, UINT32_MAX, output) == invalid_call,
          "CheckDeviceMultiSampleType accepted an invalid adapter, device, format or sample enumeration");
    for (const auto type : {D3DDEVTYPE_REF, D3DDEVTYPE_SW, D3DDEVTYPE_NULLREF}) {
        check(query(0, static_cast<std::uint32_t>(type), color, 1, none, output) == not_available,
              "CheckDeviceMultiSampleType advertised an unsupported device type");
    }
    verify_quality(unchanged);
    check(guest.backend->format_queries == before_rejections, "Rejected operation queried backend format support");

    check(query(0, D3DDEVTYPE_HAL, display, 1, none, output) == not_available &&
              query(0, D3DDEVTYPE_HAL, D3DFMT_R8G8B8, 1, none, output) == not_available &&
              query(0, D3DDEVTYPE_HAL, 99, 1, none, output) == not_available,
          "CheckDeviceMultiSampleType advertised an unsupported surface format");
    verify_quality(unchanged);
    guest.backend->color_format = display;
    guest.backend->depth_format = D3DFMT_D16;
    check(query(0, D3DDEVTYPE_HAL, display, 1, none, output) == 0 &&
              query(0, D3DDEVTYPE_HAL, D3DFMT_D16, 1, none, output) == 0,
          "CheckDeviceMultiSampleType did not honor the backend's role-specific formats");
    verify_quality(1);

    constexpr auto short_output = Fixture::scratch + 0xfe;
    guest.put(short_output - 2, canary);
    const auto vtable = guest.get(factory);
    for (const auto address : {short_output, Fixture::read_only, factory}) {
        check(query(0, D3DDEVTYPE_HAL, display, 1, none, address) == invalid_call,
              "CheckDeviceMultiSampleType accepted an invalid guest quality output");
    }
    check(guest.get(short_output - 2) == canary && guest.get(Fixture::read_only) == 0 && guest.get(factory) == vtable,
          "CheckDeviceMultiSampleType modified a rejected quality output");
    check(guest.backend->creations == 0 && guest.backend->live == 0 && guest.backend->calls == 0 &&
              guest.method(factory, 2, {}) == 0,
          "CheckDeviceMultiSampleType allocated resources, submitted work or retained the factory");
}

void verify_depth_stencil_match() {
    constexpr std::uint32_t format_slot = 10;
    constexpr std::uint32_t match_slot = 12;
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr std::uint32_t color = D3DFMT_A8R8G8B8;
    constexpr std::uint32_t depth = D3DFMT_D24S8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, display};
    Fixture guest({desktop}, desktop);
    const auto factory = guest.factory();
    const auto description = guest.thunks.describe(guest.entry(factory, match_slot));
    check(description && description->interface_name == "IDirect3D9" &&
              description->symbol == Pe32ImportSymbol{std::string_view{"CheckDepthStencilMatch"}},
          "CheckDepthStencilMatch was not published in the guest IDirect3D9 vtable");
    check(guest.method(factory, format_slot, {0, D3DDEVTYPE_HAL, display, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, color}) == 0 &&
              guest.method(factory, format_slot, {0, D3DDEVTYPE_HAL, display, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE, depth}) == 0,
          "The test backend does not support the two individual surface formats");
    const auto format_queries = guest.backend->format_queries;
    const auto match = [&](std::uint32_t adapter, std::uint32_t type, std::uint32_t screen,
                           std::uint32_t target, std::uint32_t depth_stencil) {
        return guest.method(factory, match_slot, {adapter, type, screen, target, depth_stencil});
    };

    for (const auto format : {D3DFMT_D16, D3DFMT_D24S8, D3DFMT_D32}) {
        check(match(0, D3DDEVTYPE_HAL, display, color, static_cast<std::uint32_t>(format)) == not_available,
              "CheckDepthStencilMatch claimed unsupported joint color/depth binding");
    }
    check(match(0, D3DDEVTYPE_HAL, display, display, depth) == not_available &&
              match(0, D3DDEVTYPE_HAL, 99, color, depth) == not_available,
          "CheckDepthStencilMatch accepted a valid-shaped query outside the supported desktop or target profile");
    for (const auto type : {D3DDEVTYPE_REF, D3DDEVTYPE_SW, D3DDEVTYPE_NULLREF}) {
        check(match(0, static_cast<std::uint32_t>(type), display, color, depth) == not_available,
              "CheckDepthStencilMatch advertised an unavailable device type");
    }
    check(match(1, D3DDEVTYPE_HAL, display, color, depth) == invalid_call &&
              match(UINT32_MAX, D3DDEVTYPE_HAL, display, color, depth) == invalid_call &&
              match(0, 99, display, color, depth) == invalid_call,
          "CheckDepthStencilMatch accepted an invalid adapter or device type");
    check(match(0, D3DDEVTYPE_HAL, D3DFMT_UNKNOWN, color, depth) == invalid_call &&
              match(0, D3DDEVTYPE_HAL, display, D3DFMT_UNKNOWN, depth) == invalid_call &&
              match(0, D3DDEVTYPE_HAL, display, color, D3DFMT_UNKNOWN) == invalid_call,
          "CheckDepthStencilMatch accepted an unspecified format");
    check(match(0, D3DDEVTYPE_HAL, display, depth, depth) == invalid_call &&
              match(0, D3DDEVTYPE_HAL, display, color, color) == invalid_call &&
              match(0, D3DDEVTYPE_HAL, display, D3DFMT_R8G8B8, depth) == invalid_call &&
              match(0, D3DDEVTYPE_HAL, display, color, 99) == invalid_call,
          "CheckDepthStencilMatch accepted an invalid target or depth format");
    check(guest.backend->format_queries == format_queries && guest.backend->creations == 0 &&
              guest.backend->live == 0 && guest.backend->calls == 0 && guest.method(factory, 2, {}) == 0,
          "CheckDepthStencilMatch queried or allocated backend resources, submitted work or retained the factory");
}

void verify_factory_caps() {
    constexpr std::uint32_t slot = 14;
    constexpr std::uint32_t device_slot = 7;
    constexpr std::uint32_t output = Fixture::out;
    constexpr std::uint32_t record_size = 304;
    constexpr std::uint32_t canary = 0xa5a5a5a5;
    static_assert(sizeof(D3DCAPS9) == record_size && offsetof(D3DCAPS9, DeviceType) == 0 &&
                  offsetof(D3DCAPS9, AdapterOrdinal) == 4);

    Fixture guest;
    const auto factory = guest.factory();
    const auto device = guest.device(factory);
    const auto description = guest.thunks.describe(guest.entry(factory, slot));
    check(description && description->interface_name == "IDirect3D9" &&
              description->symbol == Pe32ImportSymbol{std::string_view{"GetDeviceCaps"}},
          "GetDeviceCaps was not published in the guest IDirect3D9 vtable");
    const auto fill = [&] {
        for (std::uint32_t offset = 0; offset < record_size; offset += 4) {
            guest.put(output + offset, canary);
        }
    };
    const auto verify_bytes = [&](std::uint32_t first, std::uint32_t remaining) {
        check(guest.get(output - 4) == canary && guest.get(output + record_size) == canary,
              "GetDeviceCaps wrote outside the 304-byte guest record");
        check(guest.get(output) == first, "GetDeviceCaps returned an unexpected DeviceType");
        for (std::uint32_t offset = 4; offset < record_size; offset += 4) {
            check(guest.get(output + offset) == remaining, "GetDeviceCaps wrote unexpected guest capability fields");
        }
    };

    guest.put(output - 4, canary);
    guest.put(output + record_size, canary);
    fill();
    check(guest.method(factory, slot, {0, D3DDEVTYPE_HAL, output}) == 0, "HAL GetDeviceCaps failed");
    verify_bytes(D3DDEVTYPE_HAL, 0); // One adapter and a surface-only bridge advertise no draw capabilities.

    const auto get_device_caps = guest.entry(device, device_slot);
    const auto device_description = guest.thunks.describe(get_device_caps);
    check(device_description && device_description->interface_name == "IDirect3DDevice9" &&
              device_description->symbol == Pe32ImportSymbol{std::string_view{"GetDeviceCaps"}},
          "GetDeviceCaps was not published in the guest IDirect3DDevice9 vtable");
    fill();
    check(guest.method(device, device_slot, {output}) == S_OK, "Device GetDeviceCaps failed");
    verify_bytes(D3DDEVTYPE_HAL, 0);
    fill();
    check(guest.invoke(get_device_caps, {factory, output}) == invalid_call, "Device GetDeviceCaps accepted a factory");
    verify_bytes(canary, canary);

    fill();
    check(guest.method(factory, slot, {1, D3DDEVTYPE_HAL, output}) == invalid_call &&
              guest.method(factory, slot, {UINT32_MAX, D3DDEVTYPE_HAL, 0}) == invalid_call,
          "GetDeviceCaps failed to reject an invalid adapter before examining the output");
    verify_bytes(canary, canary);

    guest.put(Fixture::scratch, canary);
    const auto vtable = guest.get(factory);
    for (const auto address : {0u, Fixture::scratch, Fixture::read_only, factory}) {
        check(guest.method(factory, slot, {0, D3DDEVTYPE_HAL, address}) == bad_pointer &&
                  guest.method(device, device_slot, {address}) == bad_pointer,
              "GetDeviceCaps accepted an invalid, short or reserved guest output");
    }
    check(guest.get(Fixture::scratch) == canary && guest.get(Fixture::read_only) == 0 && guest.get(factory) == vtable,
          "GetDeviceCaps modified output bytes on a rejected write");

    for (const auto type : {D3DDEVTYPE_REF, D3DDEVTYPE_SW, D3DDEVTYPE_NULLREF}) {
        fill();
        check(guest.method(factory, slot, {0, static_cast<std::uint32_t>(type), output}) == not_available,
              "GetDeviceCaps did not reject an unimplemented device type");
        verify_bytes(0, 0);
    }
    for (const auto type : {0u, 99u}) {
        fill();
        check(guest.method(factory, slot, {0, type, output}) == invalid_device,
              "GetDeviceCaps did not reject an unrecognized device type");
        verify_bytes(0, 0);
    }
    check(guest.method(device, 2, {}) == 0 &&
              guest.invoke(get_device_caps, {device, output}) == invalid_call &&
              guest.method(factory, 2, {}) == 0 && !guest.backend->creations,
          "GetDeviceCaps created surfaces, retained an object or accepted a released device");
    std::puts("PASS: factory and device GetDeviceCaps write exactly 304 checked guest bytes with truthful caps");
}

void verify_texture_caps() {
    constexpr auto output = Fixture::out;
    constexpr std::uint32_t canary = 0xa5a5a5a5;
    constexpr std::size_t words = sizeof(D3DCAPS9) / sizeof(std::uint32_t);
    using Caps = std::array<std::uint32_t, words>;
    constexpr auto expected = [] {
        Caps caps{};
        caps[offsetof(D3DCAPS9, DeviceType) / 4] = D3DDEVTYPE_HAL;
        caps[offsetof(D3DCAPS9, MaxTextureWidth) / 4] = win32_d3d9_stage0_texture_max_extent;
        caps[offsetof(D3DCAPS9, MaxTextureHeight) / 4] = win32_d3d9_stage0_texture_max_extent;
        caps[offsetof(D3DCAPS9, MaxTextureBlendStages) / 4] = 1;
        caps[offsetof(D3DCAPS9, MaxSimultaneousTextures) / 4] = 1;
        caps[offsetof(D3DCAPS9, TextureCaps) / 4] = D3DPTEXTURECAPS_ALPHA;
        caps[offsetof(D3DCAPS9, TextureFilterCaps) / 4] = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT;
        caps[offsetof(D3DCAPS9, TextureAddressCaps) / 4] = D3DPTADDRESSCAPS_CLAMP;
        return caps;
    }();
    constexpr Caps surface_only{D3DDEVTYPE_HAL};
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, D3DFMT_X8R8G8B8};
    for (const auto& [textured, draws] : {std::pair{true, true}, std::pair{false, true}, std::pair{true, false}}) {
        auto backend = std::make_shared<TextureProbeBackend>();
        backend->enabled = textured;
        backend->offer_pair = draws;
        Fixture guest(desktop, backend);
        const auto factory = guest.factory();
        const auto device = guest.device(factory);
        const auto fill = [&] {
            for (std::uint32_t offset = 0; offset < sizeof(D3DCAPS9); offset += 4) {
                guest.put(output + offset, canary);
            }
        };
        const auto verify = [&](const Caps& caps) {
            check(guest.get(output - 4) == canary && guest.get(output + sizeof(D3DCAPS9)) == canary,
                  "Texture GetDeviceCaps overwrote guard bytes");
            for (std::uint32_t index = 0; index < caps.size(); ++index) {
                check(guest.get(output + 4 * index) == caps[index],
                      "Texture GetDeviceCaps published missing or unsupported capability bits");
            }
        };
        guest.put(output - 4, canary);
        guest.put(output + sizeof(D3DCAPS9), canary);
        const auto& hal = textured && draws ? expected : surface_only;
        fill();
        check(guest.method(factory, 14, {0, D3DDEVTYPE_HAL, output}) == S_OK, "Texture factory caps query failed");
        verify(hal);
        fill();
        check(guest.method(device, 7, {output}) == S_OK, "Texture device caps query failed");
        verify(hal);
        fill();
        check(guest.method(factory, 14, {0, D3DDEVTYPE_REF, output}) == not_available,
              "Texture companion changed the unsupported REF result");
        verify(Caps{});
        check(guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 &&
                  !backend->texture_creations && !backend->texture_draws && !backend->creations,
              "Texture caps query allocated resources, dispatched a draw or kept guest objects alive");
    }
    std::puts("PASS: factory and device advertise exactly one checked point-clamp A8 stage only with texture and draw support");
}

void verify_standalone_copy_targets(std::uint32_t color) {
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, display};
    Fixture guest({desktop}, desktop);
    const auto factory = guest.factory();
    const auto format = [&](std::uint32_t resource) {
        return guest.method(factory, 10, {0, D3DDEVTYPE_HAL, display, D3DUSAGE_RENDERTARGET, resource, color});
    };
    check(format(D3DRTYPE_SURFACE) == not_available, "Packed color format query ignored backend support");
    guest.backend->color_format = color;
    check(format(D3DRTYPE_SURFACE) == S_OK && format(D3DRTYPE_TEXTURE) == not_available &&
              guest.method(factory, 12, {0, D3DDEVTYPE_HAL, display, color, D3DFMT_D24S8}) == not_available &&
              !guest.backend->creations,
          "Packed color advertised unsupported resource roles or performed allocation during a query");
    const auto device = guest.device(factory);
    const auto source = guest.make_surface(device, color);
    const auto destination = guest.make_surface(device, color);
    const auto bgra = guest.make_surface(device, D3DFMT_A8R8G8B8);
    check(guest.method(source, 12, {guest.scratch}) == S_OK && guest.get(guest.scratch) == color &&
              guest.get(guest.scratch + 8) == D3DUSAGE_RENDERTARGET &&
              guest.get(guest.scratch + 24) == 4 && guest.get(guest.scratch + 28) == 4,
          "Packed color did not retain its standalone target descriptor");
    check(guest.method(device, 34, {source, 0, destination, 0, D3DTEXF_NONE}) == S_OK &&
              guest.method(device, 34, {source, 0, bgra, 0, D3DTEXF_NONE}) == not_available &&
              guest.method(device, 34, {source, 0, source, 0, D3DTEXF_NONE}) == invalid_call &&
              guest.method(device, 34, {source, guest.scratch, destination, 0, D3DTEXF_NONE}) == invalid_call &&
              guest.method(device, 34, {source, 0, destination, 0, D3DTEXF_LINEAR}) == invalid_call &&
              guest.method(source, 13, {guest.scratch, 0, 0}) == invalid_call && guest.backend->calls == 1,
          "Packed color advertised conversion, filtering, aliasing, cropping or locking");
    for (const auto object : {source, destination, bgra, device, factory}) {
        check(guest.method(object, 2, {}) == 0, "Packed color retained a guest object");
    }
    std::printf("PASS: standalone %s exact target and full-copy contract\n",
                color == D3DFMT_A8 ? "alpha-only A8" : (color == D3DFMT_X1R5G5B5 ? "X1R5G5B5" : "RGB565"));
}

void verify_standalone_d24x8_depth() {
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr std::uint32_t depth = D3DFMT_D24X8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, display};
    Fixture guest({desktop}, desktop);
    const auto factory = guest.factory();
    const auto format = [&](std::uint32_t usage, std::uint32_t resource) {
        return guest.method(factory, 10, {0, D3DDEVTYPE_HAL, display, usage, resource, depth});
    };
    check(format(D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE) == not_available,
          "D24X8 format query ignored backend support");
    guest.backend->depth_format = depth;
    check(format(D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_SURFACE) == S_OK &&
              format(D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE) == not_available &&
              format(D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE) == not_available &&
              guest.method(factory, 12, {0, D3DDEVTYPE_HAL, display, display, depth}) == not_available &&
              !guest.backend->creations,
          "D24X8 advertised an unsupported resource role, created resources or claimed a color/depth pair");
    const auto device = guest.device(factory);
    const auto source = guest.make_surface(device, depth, true);
    const auto destination = guest.make_surface(device, depth, true);
    const auto stencil = guest.make_surface(device, D3DFMT_D24S8, true);
    check(guest.method(source, 12, {guest.scratch}) == S_OK && guest.get(guest.scratch) == depth &&
              guest.get(guest.scratch + 8) == D3DUSAGE_DEPTHSTENCIL &&
              guest.get(guest.scratch + 24) == 4 && guest.get(guest.scratch + 28) == 4,
          "D24X8 did not retain its standalone depth surface descriptor");
    check(guest.method(device, 34, {source, 0, destination, 0, D3DTEXF_NONE}) == S_OK &&
              guest.method(device, 34, {source, 0, stencil, 0, D3DTEXF_NONE}) == invalid_call &&
              guest.backend->calls == 1,
          "D24X8 did not limit transfers to the supported depth-only path");
    for (const auto object : {source, destination, stencil, device, factory}) {
        check(guest.method(object, 2, {}) == 0, "D24X8 retained a guest object");
    }
    std::puts("PASS: standalone D24X8 reports exact depth-only format, descriptor and transfer roles");
}

void verify_explicit_alpha_depth_clear(std::uint32_t depth_format) {
    constexpr std::uint32_t alpha = D3DFMT_A8;
    constexpr std::uint32_t color_depth = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER;
    constexpr std::uint32_t color_depth_stencil = color_depth | D3DCLEAR_STENCIL;
    constexpr std::array<std::uint32_t, 3> explicit_depth_formats{D3DFMT_D16, D3DFMT_D24S8, D3DFMT_D24X8};
    constexpr auto missing = static_cast<std::uint32_t>(D3DERR_NOTFOUND);
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, D3DFMT_X8R8G8B8};
    const auto pair = [](Fixture& guest, std::uint32_t factory, std::uint32_t format) {
        return guest.method(factory, 12, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, alpha, format});
    };
    {
        Fixture unsupported(desktop, std::make_shared<ExplicitClearProbeBackend>());
        const auto factory = unsupported.factory();
        const auto device = unsupported.device(factory);
        check(pair(unsupported, factory, depth_format) == not_available, "Disabled explicit clear claimed the alpha/depth pair");
        for (const auto slot : {37u, 39u, 43u}) {
            check(unsupported.refuses(unsupported.entry(device, slot)), "Disabled backend resolved an explicit attachment slot");
        }
    }
    auto backend = std::make_shared<ExplicitClearProbeBackend>();
    backend->explicit_depth_format = depth_format;
    backend->offer_pair = true;
    backend->offer_opaque_pair = true;
    Fixture guest(desktop, backend);
    const auto factory = guest.factory();
    for (const auto format : explicit_depth_formats) {
        check(pair(guest, factory, format) == (format == depth_format ? S_OK : not_available),
              "Factory explicit alpha pair did not follow the independent backend depth capability");
    }
    check(guest.method(factory, 9, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, alpha, 1}) == not_available &&
              !backend->creations,
          "Explicit alpha/depth pair was advertised as an implicit or unverified format");
    constexpr std::array<std::uint32_t, 14> params{
        4, 4, D3DFMT_X8R8G8B8, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8, 0, 0, 0,
    };
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + 4 * index, params[index]);
    }
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Explicit clear fixture failed to create its ordinary X8 device");
    const auto device = guest.get(guest.out);
    const auto color_get = [&] { return guest.method(device, 38, {0, guest.out}); };
    const auto depth_get = [&] { return guest.method(device, 40, {guest.out}); };
    const auto color_set = [&](std::uint32_t color) { return guest.method(device, 37, {0, color}); };
    const auto depth_set = [&](std::uint32_t depth) { return guest.method(device, 39, {depth}); };
    const auto clear = [&](std::uint32_t flags = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, std::uint32_t z = 0x3f800000,
                           std::uint32_t count = 0, std::uint32_t rectangles = 0, std::uint32_t stencil = 0) {
        return guest.method(device, 43, {count, rectangles, flags, 0x11223344, z, stencil});
    };
    check(color_get() == S_OK, "Missing implicit RT0");
    const auto implicit_color = guest.get(guest.out);
    check(depth_get() == S_OK, "Missing implicit depth surface");
    const auto implicit_depth = guest.get(guest.out);
    for (const auto unsupported : explicit_depth_formats) {
        if (unsupported != depth_format) {
            const auto rejected = guest.make_surface(device, unsupported, true);
            check(depth_set(rejected) == invalid_call && depth_get() == S_OK && guest.get(guest.out) == implicit_depth &&
                      guest.method(implicit_depth, 2, {}) == 1 && guest.method(rejected, 2, {}) == 0,
                  "An unsupported explicit depth format changed or leaked the current binding");
        }
    }
    guest.put(guest.parameters + 36, 0);
    const auto foreign_device = guest.device(factory);
    const auto foreign = guest.make_surface(foreign_device, alpha);
    check(guest.method(device, 28, {8, 4, alpha, 0, 0, 0, guest.out, 0}) == S_OK,
          "Fixture could not create a mismatched surface");
    const auto large = guest.get(guest.out);
    check(color_set(foreign) == invalid_call && color_set(large) == invalid_call &&
              guest.method(device, 37, {1, implicit_color}) == invalid_call && color_get() == S_OK &&
              guest.get(guest.out) == implicit_color && guest.method(implicit_color, 2, {}) == 1 &&
              guest.method(large, 2, {}) == 0 && guest.method(foreign, 2, {}) == 0 &&
              guest.method(foreign_device, 2, {}) == 0,
          "Wrong parent, extent or RT index changed the binding");
    for (const bool depth_first : {false, true}) {
        const auto color = guest.make_surface(device, alpha);
        const auto depth = guest.make_surface(device, depth_format, true);
        check(color_set(depth) == invalid_call && depth_set(color) == invalid_call,
              "Explicit alpha clear accepted reversed attachment roles");
        check((depth_first ? depth_set(depth) : color_set(color)) == S_OK && clear() == invalid_call &&
                  (depth_first ? color_set(color) : depth_set(depth)) == S_OK,
              "Independent setters did not preserve a temporary unsupported pairing");
        constexpr std::array<std::uint32_t, 6> partial_view{1, 1, 2, 2, 0x3e800000, 0x3f400000};
        for (std::uint32_t index = 0; index < partial_view.size(); ++index) {
            guest.put(guest.scratch + index * 4, partial_view[index]);
        }
        check(guest.method(device, 47, {guest.scratch}) == S_OK && depth_set(depth) == S_OK &&
                  guest.method(device, 48, {guest.out}) == S_OK && guest.get(guest.out) == 1 &&
                  clear() == invalid_call && color_set(color) == S_OK && guest.method(device, 48, {guest.out}) == S_OK &&
                  guest.get(guest.out) == 0 && guest.get(guest.out + 8) == 4 && guest.get(guest.out + 20) == 0x3f800000,
              "Depth binding changed the viewport, or binding RT0 again did not restore full bounds and depth");
        check(guest.method(color, 2, {}) == 0 && guest.method(depth, 2, {}) == 0 && backend->live == 4 &&
                  color_get() == S_OK && guest.get(guest.out) == color &&
                  guest.method(color, 2, {}) == 0 && depth_get() == S_OK && guest.get(guest.out) == depth &&
                  guest.method(depth, 2, {}) == 0,
              "Native zero-public-ref behavior or stable attachment identities changed");
        const auto before = backend->clears;
        check(clear(D3DCLEAR_TARGET) == invalid_call && clear(D3DCLEAR_STENCIL) == invalid_call &&
                  clear(color_depth, 0x7fc00000) == invalid_call && clear(color_depth, 0x3f800000, 1, guest.scratch) == invalid_call &&
                  clear(color_depth, 0x3f800000, 0, 0, 1) == invalid_call &&
                  clear(color_depth_stencil, 0x3f800000, 0, 0, 256) == invalid_call &&
                  backend->clears == before && clear() == S_OK && backend->clears == before + 1 &&
                  backend->last_argb == 0x11223344 && backend->last_z == 1.0f && !backend->last_stencil,
              "Bound explicit clear did not forward exactly the supported flag/color/depth profile");
        backend->clear_result = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
        check(clear() == backend->clear_result && backend->clears == before + 2,
              "Explicit clear changed the backend HRESULT");
        backend->clear_result = S_OK;
        if (depth_format == D3DFMT_D24S8) {
            for (const auto stencil : {0u, 0x5au, 0xffu}) {
                check(clear(color_depth_stencil, 0x3e800000, 0, 0, stencil) == S_OK &&
                          backend->last_z == 0.25f && backend->last_stencil == static_cast<std::uint8_t>(stencil),
                      "D24S8 full clear did not forward the exact stencil value");
            }
            check(clear() == S_OK && !backend->last_stencil && backend->clears == before + 6,
                  "D24S8 color/depth-only clear tried to reset stencil");
        } else {
            check(clear(color_depth_stencil, 0x3f800000, 0, 0, 0x5a) == invalid_call && backend->clears == before + 2,
                  "A depth-only clear accepted an explicit stencil value");
        }
        check(guest.method(device, 18, {0, 0, 0, guest.out}) == S_OK && guest.get(guest.out) == implicit_color &&
                  guest.method(implicit_color, 2, {}) == 1,
              "Explicit RT0 replaced the implicit swapchain backbuffer");
        if (!depth_first) {
            check(depth_set(0) == S_OK && depth_get() == missing && !guest.get(guest.out) &&
                      color_set(0) == invalid_call && color_get() == S_OK && guest.get(guest.out) == color &&
                      guest.method(color, 2, {}) == 0 && color_set(implicit_color) == S_OK &&
                      depth_set(implicit_depth) == S_OK && backend->live == 2,
                  "Clearing, restoring or dropping standalone bindings leaked a surface");
        }
    }
    check(guest.method(implicit_color, 2, {}) == 0 && guest.method(implicit_depth, 2, {}) == 0 &&
              guest.method(device, 2, {}) == 0 && !backend->live && guest.method(factory, 2, {}) == 0,
          "Bound zero-public-ref surfaces kept their device or factory alive");
    std::printf("PASS: explicit A8/depth%u supports either binding order, checked full clear and native zero-ref ownership\n",
                depth_format);
}

void verify_stage0_texture() {
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, D3DFMT_X8R8G8B8};
    const auto query = [](Fixture& guest, std::uint32_t factory, std::uint32_t usage = 0,
                          std::uint32_t format = D3DFMT_A8R8G8B8) {
        return guest.method(factory, 10, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, usage, D3DRTYPE_TEXTURE, format});
    };
    {
        auto disabled_backend = std::make_shared<TextureProbeBackend>();
        disabled_backend->enabled = false;
        Fixture disabled(desktop, disabled_backend);
        const auto factory = disabled.factory();
        const auto device = disabled.device(factory);
        check(query(disabled, factory) == not_available && disabled.refuses(disabled.entry(device, 23)),
              "A disabled texture backend advertised the optional texture path");
        check(disabled.method(device, 2, {}) == 0 && disabled.method(factory, 2, {}) == 0,
              "Disabled texture fixture retained objects");
    }
    auto backend = std::make_shared<TextureProbeBackend>();
    backend->offer_pair = true;
    Fixture guest(desktop, backend);
    const auto factory = guest.factory();
    check(query(guest, factory) == S_OK && query(guest, factory, D3DUSAGE_RENDERTARGET) == not_available &&
              query(guest, factory, 0, D3DFMT_X8R8G8B8) == not_available && !backend->texture_creations,
          "CheckDeviceFormat broadened textured capability or allocated a resource");

    constexpr std::array<std::uint32_t, 14> params{
        4, 4, D3DFMT_A8R8G8B8, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8, 0, 0, 0,
    };
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + 4 * index, params[index]);
    }
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Texture fixture could not create its windowed device");
    const auto device = guest.get(guest.out);
    const auto create = [&](std::uint32_t width, std::uint32_t levels, std::uint32_t pool,
                            std::uint32_t result = Fixture::out) {
        return guest.method(device, 23, {width, 2, levels, 0, D3DFMT_A8R8G8B8, pool, result, 0});
    };
    check(create(0, 1, D3DPOOL_MANAGED) == invalid_call && !guest.get(guest.out) &&
              create(win32_d3d9_stage0_texture_max_extent + 1, 1, D3DPOOL_MANAGED) == invalid_call &&
              create(2, 2, D3DPOOL_MANAGED) == invalid_call && create(2, 1, D3DPOOL_DEFAULT) == invalid_call &&
              create(2, 1, D3DPOOL_MANAGED, Fixture::read_only) == bad_pointer && !backend->texture_creations,
          "Malformed texture creation had a side effect");
    check(create(2, 1, D3DPOOL_MANAGED) == S_OK && backend->texture_creations == 1,
          "Managed one-level A8 texture creation failed");
    const auto texture = guest.get(guest.out);
    check(guest.method(texture, 10, {}) == D3DRTYPE_TEXTURE && guest.method(texture, 13, {}) == 1 &&
              guest.method(texture, 17, {1, guest.out}) == invalid_call &&
              guest.method(texture, 17, {0, guest.out}) == S_OK && guest.get(guest.out) == D3DFMT_A8R8G8B8 &&
              guest.get(guest.out + 12) == D3DPOOL_MANAGED && guest.get(guest.out + 24) == 2 &&
              guest.get(guest.out + 28) == 2,
          "Texture level metadata was not marshaled as guest D3D9");

    check(guest.method(device, 28, {2, 2, D3DFMT_A8R8G8B8, 0, 0, 0, guest.out, 0}) == S_OK,
          "Texture/standalone-surface discrimination fixture could not create its render target");
    const auto standalone = guest.get(guest.out);
    check(guest.method(device, 34, {texture, 0, standalone, 0, D3DTEXF_NONE}) == invalid_call &&
              guest.method(device, 34, {standalone, 0, texture, 0, D3DTEXF_NONE}) == invalid_call &&
              !backend->calls && guest.method(standalone, 2, {}) == 0,
          "StretchRect confused a texture object with a surface interface");

    const auto lock = [&](std::uint32_t level, std::uint32_t flags, std::uint32_t result = Fixture::out) {
        return guest.method(texture, 19, {level, result, 0, flags});
    };
    const auto unlock = [&] { return guest.method(texture, 20, {0}); };
    check(lock(1, 0) == invalid_call && lock(0, D3DLOCK_DISCARD) == invalid_call &&
              guest.method(texture, 19, {0, guest.out, guest.scratch, 0}) == invalid_call &&
              lock(0, 0, Fixture::read_only) == bad_pointer && unlock() == invalid_call &&
              lock(0, 0) == S_OK && guest.get(guest.out) == 8 && lock(0, 0) == invalid_call,
          "Texture LockRect accepted invalid state or lost tight pitch");
    const auto bits = guest.get(guest.out + 4);
    constexpr std::array<std::uint32_t, 4> pixels{0x351f2d44u, 0x697f6639u, 0xab836263u, 0xe44c9382u};
    for (std::uint32_t index = 0; index < pixels.size(); ++index) {
        guest.put(bits + index * 4, pixels[index]);
    }
    backend->texture_upload_result = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    check(unlock() == backend->texture_upload_result && backend->texture_uploads == 1 && lock(0, 0) == invalid_call,
          "Failed upload lost the writable staging lock");
    backend->texture_upload_result = S_OK;
    check(unlock() == S_OK && backend->texture_uploads == 2 &&
              std::ranges::equal(std::span(backend->last_texture->pixels).first(pixels.size()), pixels) &&
              lock(0, D3DLOCK_READONLY) == S_OK && guest.get(guest.get(guest.out + 4)) == pixels.front(),
          "Managed texture unlock or read-only staging lost authored bytes");
    guest.put(guest.get(guest.out + 4), 0);
    check(unlock() == S_OK && backend->texture_uploads == 2 && backend->last_texture->pixels.front() == pixels.front(),
          "Read-only lock performed an upload");

    const auto set_texture = [&](std::uint32_t value) { return guest.method(device, 65, {0, value}); };
    const auto get_texture = [&] { return guest.method(device, 64, {0, guest.out}); };
    const auto stage = [&](std::uint32_t selector, std::uint32_t value) {
        return guest.method(device, 67, {0, selector, value});
    };
    const auto sampler = [&](std::uint32_t selector, std::uint32_t value) {
        return guest.method(device, 69, {0, selector, value});
    };
    check(guest.method(device, 65, {1, texture}) == invalid_call && set_texture(device) == invalid_call &&
              get_texture() == S_OK && !guest.get(guest.out) && set_texture(texture) == S_OK &&
              guest.method(texture, 2, {}) == 0 && get_texture() == S_OK && guest.get(guest.out) == texture &&
              guest.method(texture, 2, {}) == 0 && backend->live == 3,
          "Texture binding did not retain storage and COM identity independently of public references");
    constexpr auto fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
    constexpr auto data = Fixture::scratch + 1;
    constexpr std::uint32_t stride = 28;
    constexpr std::array<std::array<float, 4>, 3> coordinates{{
        {0.5f, 0.5f, 0.0f, 0.0f}, {3.5f, 0.5f, 1.0f, 0.0f}, {0.5f, 3.5f, 0.0f, 1.0f},
    }};
    constexpr std::uint32_t diffuse = 0x9426bb12u;
    for (std::uint32_t index = 0; index < coordinates.size(); ++index) {
        const auto address = data + index * stride;
        guest.put(address, std::bit_cast<std::uint32_t>(coordinates[index][0]));
        guest.put(address + 4, std::bit_cast<std::uint32_t>(coordinates[index][1]));
        guest.put(address + 8, std::bit_cast<std::uint32_t>(0.5f));
        guest.put(address + 12, std::bit_cast<std::uint32_t>(1.0f));
        guest.put(address + 16, diffuse);
        guest.put(address + 20, std::bit_cast<std::uint32_t>(coordinates[index][2]));
        guest.put(address + 24, std::bit_cast<std::uint32_t>(coordinates[index][3]));
    }
    const auto draw = [&] { return guest.method(device, 83, {D3DPT_TRIANGLELIST, 1, data, stride}); };
    check(guest.method(device, 89, {fvf}) == S_OK && draw() == invalid_call &&
              guest.method(device, 41, {}) == S_OK && draw() == invalid_call && !backend->texture_draws,
          "Textured UP accepted a missing scene or unsupported default stage");
    check(sampler(D3DSAMP_MINFILTER, D3DTEXF_POINT) == S_OK && sampler(D3DSAMP_MAGFILTER, D3DTEXF_POINT) == S_OK &&
              sampler(D3DSAMP_MIPFILTER, D3DTEXF_NONE) == S_OK && sampler(D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP) == S_OK &&
              sampler(D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP) == S_OK &&
              stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1) == S_OK && draw() == invalid_call &&
              stage(D3DTSS_ALPHAOP, D3DTOP_SELECTARG1) == S_OK && draw() == invalid_call && !backend->texture_draws,
          "Textured UP accepted implicit or missing stage selection");
    check(stage(D3DTSS_COLORARG1, D3DTA_TEXTURE) == S_OK && draw() == invalid_call &&
              stage(D3DTSS_ALPHAARG1, D3DTA_TEXTURE) == S_OK && draw() == S_OK && backend->sampled &&
              backend->texture_draws == 1 && backend->last_uv == std::array{0.0f, 0.0f, 0.0f, 1.0f} &&
              backend->last_diffuse == diffuse,
          "Point-clamp textured UP did not forward valid unaligned UV and diffuse values");
    guest.put(data + stride + 20, 0x7f800000u);
    check(draw() == invalid_call && backend->texture_draws == 1,
          "Textured UP submitted a nonfinite guest UV");
    guest.put(data + stride + 20, std::bit_cast<std::uint32_t>(1.0f));
    check(sampler(D3DSAMP_MINFILTER, D3DTEXF_LINEAR) == invalid_call &&
              stage(D3DTSS_COLORARG1, D3DTA_DIFFUSE) == invalid_call && draw() == S_OK && backend->sampled &&
              backend->texture_draws == 2,
          "Unsupported texture state changed validated point sampling");
    constexpr auto select = Win32D3d9TextureOp::select_texture;
    constexpr auto modulate = Win32D3d9TextureOp::modulate_texture_diffuse;
    const auto selected = [&](Win32D3d9TextureOp color, Win32D3d9TextureOp alpha, std::size_t draw_count) {
        return backend->sampled && backend->selected_combiner.color == color &&
               backend->selected_combiner.alpha == alpha && backend->texture_draws == draw_count;
    };
    check(selected(select, select, 2) && stage(D3DTSS_COLOROP, D3DTOP_MODULATE) == S_OK &&
              stage(D3DTSS_COLORARG2, D3DTA_TEXTURE) == invalid_call && draw() == invalid_call &&
              backend->texture_draws == 2 && stage(D3DTSS_COLORARG2, D3DTA_DIFFUSE) == S_OK &&
              draw() == S_OK && selected(modulate, select, 3),
          "Color MODULATE accepted an implicit or non-diffuse second argument");
    check(stage(D3DTSS_ALPHAOP, D3DTOP_MODULATE) == S_OK && draw() == invalid_call &&
              backend->texture_draws == 3 && stage(D3DTSS_ALPHAARG2, D3DTA_DIFFUSE) == S_OK &&
              draw() == S_OK && selected(modulate, modulate, 4) &&
              stage(D3DTSS_COLOROP, D3DTOP_SELECTARG1) == S_OK && draw() == S_OK && selected(select, modulate, 5),
          "Independent color and alpha MODULATE choices were not forwarded");
    check(stage(D3DTSS_ALPHAARG2, D3DTA_TEXTURE) == invalid_call &&
              stage(D3DTSS_ALPHAOP, D3DTOP_ADD) == invalid_call && draw() == S_OK && selected(select, modulate, 6),
          "Unsupported alpha state modified the prior MODULATE profile");
    check(stage(D3DTSS_COLOROP, D3DTOP_DISABLE) == S_OK && draw() == invalid_call &&
              stage(D3DTSS_ALPHAOP, D3DTOP_DISABLE) == S_OK && draw() == S_OK &&
              !backend->sampled && backend->texture_draws == 7 && guest.method(device, 42, {}) == S_OK,
          "Disabled stage did not use the diffuse-only path");
    check(set_texture(0) == S_OK && get_texture() == S_OK && guest.get(guest.out) == 0 &&
              backend->live == 2 && create(2, 1, D3DPOOL_MANAGED) == S_OK && guest.get(guest.out) == texture,
          "Unbinding a zero-public-ref texture did not retire its guest slot");
    check(set_texture(texture) == S_OK && guest.method(texture, 2, {}) == 0 &&
              guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && backend->live == 0,
          "Texture binding pinned the device after final release");
    std::puts("PASS: managed stage-0 A8 upload, independent color and alpha combiners, diffuse fallback and COM retention");
}

void verify_virtual_stage0_texture() {
    constexpr Win32D3d9DisplayMode mode{4, 4, 60, D3DFMT_X8R8G8B8};
    constexpr std::uint32_t window = 0x10256;
    constexpr std::uint32_t vertices = Fixture::scratch + 1;
    constexpr std::uint32_t stride = 28;
    constexpr auto sink_stack = Fixture::stack + 0x100;
    auto backend = std::make_shared<TextureProbeBackend>();
    backend->offer_pair = true;
    backend->offer_opaque_pair = true;
    backend->offer_lock = true;
    std::uint32_t live_window = window;
    Fixture* guest_context = nullptr;
    std::uint32_t device{};
    bool accept_frame{};
    std::vector<std::uint32_t> delivered;
    std::vector<std::uint32_t> pending_draw_status;
    Fixture guest({mode}, mode, 4096, [&](Win32D3d9Frame frame) {
        check(frame.width == mode.width && frame.height == mode.height && frame.guest_format == mode.format,
              "Virtual texture fixture received a malformed implicit frame");
        delivered.push_back(x86_abi::read32(frame.bgra));
        check(guest_context->method(device, 41, {}, sink_stack) == S_OK, "Present callback could not begin its scene");
        pending_draw_status.push_back(
            guest_context->method(device, 83, {D3DPT_TRIANGLELIST, 1, vertices, stride}, sink_stack));
        check(guest_context->method(device, 42, {}, sink_stack) == S_OK, "Present callback could not end its scene");
        return accept_frame;
    }, Win32D3d9HeadlessFullscreen{.mode = mode,
        .guest_window_is_live = [&](std::uint32_t token) { return token == live_window; }}, backend);
    guest_context = &guest;

    constexpr std::array<std::uint32_t, 14> params{
        mode.width, mode.height, mode.format, 2, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, window, 0, 1,
        D3DFMT_D24S8, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, D3DPRESENT_INTERVAL_IMMEDIATE,
    };
    for (std::uint32_t i = 0; i < params.size(); ++i) {
        guest.put(guest.parameters + 4 * i, params[i]);
    }
    const auto factory = guest.factory();
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, window, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Virtual texture fixture could not create the opt-in lockable pair");
    device = guest.get(guest.out);
    const auto buffer_at = [&](std::uint32_t slot) {
        check(guest.method(device, 18, {0, slot, D3DBACKBUFFER_TYPE_MONO, guest.out}) == S_OK,
              "Virtual texture fixture could not get a backbuffer");
        return guest.get(guest.out);
    };
    const std::array buffers{buffer_at(0), buffer_at(1)};
    constexpr std::array<std::uint32_t, 2> colors{0xff1197a6u, 0xffa62451u};
    for (std::size_t i = 0; i < buffers.size(); ++i) {
        check(guest.method(buffers[i], 13, {guest.out, 0, 0}) == S_OK,
              "Virtual texture fixture could not seed a distinct discard backing");
        guest.put(guest.get(guest.out + 4), colors[i]);
        check(guest.method(buffers[i], 14, {}) == S_OK, "Virtual texture fixture could not upload the seeded backing");
    }
    check(guest.method(device, 23, {2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, guest.out, 0}) == S_OK,
          "Virtual texture fixture could not create its managed texture");
    const auto texture = guest.get(guest.out);
    check(guest.method(texture, 19, {0, guest.out, 0, 0}) == S_OK, "Could not lock the authored virtual texture");
    guest.put(guest.get(guest.out + 4), 0xff418ad3u);
    check(guest.method(texture, 20, {0}) == S_OK && guest.method(device, 65, {0, texture}) == S_OK &&
              guest.method(texture, 2, {}) == 0,
          "Virtual texture fixture could not upload, bind and drop the last public texture reference");

    check(guest.method(device, 89, {D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1}) == S_OK &&
              guest.method(device, 67, {0, D3DTSS_COLOROP, D3DTOP_SELECTARG1}) == S_OK &&
              guest.method(device, 67, {0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1}) == S_OK &&
              guest.method(device, 67, {0, D3DTSS_COLORARG1, D3DTA_TEXTURE}) == S_OK &&
              guest.method(device, 67, {0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE}) == S_OK &&
              guest.method(device, 69, {0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}) == S_OK &&
              guest.method(device, 69, {0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP}) == S_OK,
          "Could not configure the proven virtual texture stage");
    constexpr std::array points{std::array{0.5f, 0.5f, 0.0f, 0.0f},
                                std::array{3.5f, 0.5f, 1.0f, 0.0f},
                                std::array{0.5f, 3.5f, 0.0f, 1.0f}};
    for (std::uint32_t i = 0; i < points.size(); ++i) {
        const auto vertex = vertices + i * stride;
        guest.put(vertex, std::bit_cast<std::uint32_t>(points[i][0]));
        guest.put(vertex + 4, std::bit_cast<std::uint32_t>(points[i][1]));
        guest.put(vertex + 8, std::bit_cast<std::uint32_t>(0.5f));
        guest.put(vertex + 12, std::bit_cast<std::uint32_t>(1.0f));
        guest.put(vertex + 16, 0xff765432u);
        guest.put(vertex + 20, std::bit_cast<std::uint32_t>(points[i][2]));
        guest.put(vertex + 24, std::bit_cast<std::uint32_t>(points[i][3]));
    }
    const auto draw = [&](std::uint32_t expected) {
        check(guest.method(device, 41, {}) == S_OK &&
                  guest.method(device, 83, {D3DPT_TRIANGLELIST, 1, vertices, stride}) == expected &&
                  guest.method(device, 42, {}) == S_OK,
              "Virtual textured draw returned the wrong HRESULT");
    };
    const auto verify_texture = [&] {
        check(guest.method(device, 64, {0, guest.out}) == S_OK && guest.get(guest.out) == texture,
              "Virtual fullscreen texture binding lost its original guest identity");
    };
    const auto present = [&] { return guest.method(device, 17, {0, 0, 0, 0}); };

    verify_texture();
    check(guest.method(texture, 19, {0, guest.out, 0, D3DLOCK_READONLY}) == S_OK,
          "Could not read-lock the selected virtual texture");
    draw(invalid_call);
    check(guest.method(texture, 20, {0}) == S_OK && guest.method(texture, 2, {}) == 0,
          "Could not unlock and release the temporary public texture ref");
    check(guest.method(buffers[0], 13, {guest.out, 0, D3DLOCK_READONLY}) == S_OK,
          "Could not lock the active virtual render target");
    draw(invalid_call);
    check(!backend->texture_draws && guest.method(buffers[0], 14, {}) == S_OK,
          "A locked texture or active color backing reached the texture backend");
    draw(S_OK);
    check(backend->texture_draws == 1 && backend->sampled, "Virtual fullscreen did not sample the held texture");

    check(present() == static_cast<std::uint32_t>(D3DERR_DEVICELOST) &&
              delivered == std::vector{colors[0]} && pending_draw_status == std::vector{invalid_call},
          "Rejected virtual Present rotated or allowed a concurrent textured draw");
    verify_texture();
    check(guest.method(texture, 2, {}) == 0 && guest.method(buffers[0], 13, {guest.out, 0, D3DLOCK_READONLY}) == S_OK &&
              guest.get(guest.get(guest.out + 4)) == colors[0] && guest.method(buffers[0], 14, {}) == S_OK,
          "Failed delivery did not preserve the active backing and zero-public texture state");
    accept_frame = true;
    check(present() == S_OK && present() == S_OK && delivered == std::vector{colors[0], colors[0], colors[1]} &&
              pending_draw_status == std::vector(3u, invalid_call) && backend->texture_draws == 1 &&
              buffer_at(0) == buffers[0] && buffer_at(1) == buffers[1] &&
              guest.method(buffers[0], 2, {}) == 1 && guest.method(buffers[1], 2, {}) == 1,
          "Accepted virtual Present lost backing order, pending-draw rejection or COM identities");
    verify_texture();
    check(guest.method(texture, 2, {}) == 0, "Texture public reference did not retire after its getter");
    draw(S_OK);
    live_window = 0;
    draw(invalid_call);
    check(backend->texture_draws == 2 && present() == invalid_call &&
              guest.method(buffers[0], 2, {}) == 0 && guest.method(buffers[1], 2, {}) == 0 &&
              guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && !backend->live,
          "Revoked virtual window reached texture dispatch or retained a bound resource");
    std::puts("PASS: virtual fullscreen stage-0 texture retention, lock guards, pending draw and Present rollback");
}

void verify_draw_primitive_up(std::uint32_t color_format) {
    Fixture without_draw;
    const auto basic_factory = without_draw.factory();
    const auto basic_device = without_draw.device(basic_factory);
    for (const auto slot : {57u, 58u, 83u, 89u}) {
        check(without_draw.refuses(without_draw.entry(basic_device, slot)),
              "Surface-only backend resolved an optional draw entry");
    }
    check(without_draw.method(basic_device, 2, {}) == 0 && without_draw.method(basic_factory, 2, {}) == 0,
          "Surface-only draw refusals retained guest objects");

    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, D3DFMT_X8R8G8B8};
    const std::array<std::uint32_t, 14> params{
        4, 4, color_format, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8, 0, 0, 0,
    };
    auto backend = std::make_shared<DrawProbeBackend>();
    backend->offer_pair = true;
    backend->offer_opaque_pair = true;
    backend->offer_lock = true;
    backend->expected_color = color_format;
    Fixture guest(desktop, backend);
    const auto write_parameters = [&](Fixture& fixture) {
        for (std::uint32_t index = 0; index < params.size(); ++index) {
            fixture.put(fixture.parameters + 4 * index, params[index]);
        }
    };
    write_parameters(guest);
    const auto factory = guest.factory();
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Draw fixture could not create a windowed implicit attachment pair");
    const auto device = guest.get(guest.out);
    for (std::uint32_t offset = 0; offset < sizeof(D3DMATRIX); offset += sizeof(std::uint32_t)) {
        guest.put(guest.out + offset, 0);
    }
    check(guest.method(device, 44, {D3DTS_VIEW, guest.out}) == S_OK &&
              guest.method(device, 44, {D3DTS_PROJECTION, guest.out}) == S_OK,
          "Draw fixture could not set transforms independent of pretransformed vertices");
    static constexpr auto viewport_input = Fixture::out + 1;
    static constexpr auto viewport_output = Fixture::out + 0x41;
    constexpr std::array<std::uint32_t, 6> full_view{0, 0, 4, 4, 0, 0x3f800000};
    constexpr std::array<std::uint32_t, 6> partial_view{1, 1, 2, 3, 0x3e800000, 0x3f400000};
    constexpr auto viewport_canary = 0x13579bdfu;
    guest.put(viewport_output - 4, viewport_canary);
    guest.put(viewport_output + sizeof(D3DVIEWPORT9), viewport_canary);
    const auto verify_viewport = [&](const std::array<std::uint32_t, 6>& view) {
        check(guest.method(device, 48, {viewport_output}) == S_OK &&
                  guest.get(viewport_output - 4) == viewport_canary &&
                  guest.get(viewport_output + sizeof(D3DVIEWPORT9)) == viewport_canary,
              "GetViewport failed or changed neighboring guest bytes");
        for (std::uint32_t index = 0; index < view.size(); ++index) {
            check(guest.get(viewport_output + index * 4) == view[index], "GetViewport changed the stored record");
        }
    };
    const auto configure_viewport = [&](const std::array<std::uint32_t, 6>& view) {
        for (std::uint32_t index = 0; index < view.size(); ++index) {
            guest.put(viewport_input + index * 4, view[index]);
        }
        return guest.method(device, 47, {viewport_input});
    };
    verify_viewport(full_view);
    check(configure_viewport(partial_view) == S_OK &&
              configure_viewport({UINT32_MAX, 0, 2, 1, 0, 0x3f800000}) == invalid_call &&
              configure_viewport({1, 1, 0, 1, 0, 0x3f800000}) == invalid_call &&
              configure_viewport({1, 1, 4, 1, 0, 0x3f800000}) == invalid_call &&
              configure_viewport({1, 1, 2, 3, 0x7fc00000, 0x3f800000}) == invalid_call &&
              configure_viewport({1, 1, 2, 3, 0x3f400000, 0x3e800000}) == invalid_call &&
              guest.method(device, 47, {Fixture::scratch + 0xfe}) == bad_pointer &&
              guest.method(device, 48, {guest.read_only}) == bad_pointer &&
              guest.method(device, 47, {0}) == invalid_call && guest.method(device, 48, {0}) == invalid_call,
          "Viewport accepted an invalid rectangle, depth range or guest buffer");
    verify_viewport(partial_view);
    static constexpr auto data = Fixture::scratch + 1;
    static constexpr std::uint32_t stride = 20;
    constexpr std::array<Win32D3d9XyzrhwDiffuseVertex, 3> expected{{
        {-0.5f, -0.5f, 0.25f, 1.0f, 0x5212aaffu},
        {3.5f, 0.5f, 0.25f, 1.0f, 0x98764321u},
        {0.5f, 3.5f, 0.25f, 1.0f, 0xffdccbfau},
    }};
    const auto write_vertices = [&](Fixture& fixture) {
        for (std::uint32_t index = 0; index < expected.size(); ++index) {
            const auto& vertex = expected[index];
            const auto address = data + index * stride;
            fixture.put(address, std::bit_cast<std::uint32_t>(vertex.x));
            fixture.put(address + 4, std::bit_cast<std::uint32_t>(vertex.y));
            fixture.put(address + 8, std::bit_cast<std::uint32_t>(vertex.z));
            fixture.put(address + 12, std::bit_cast<std::uint32_t>(vertex.rhw));
            fixture.put(address + 16, vertex.diffuse);
        }
    };
    write_vertices(guest);
    const auto draw = [&](std::uint32_t topology = D3DPT_TRIANGLELIST, std::uint32_t count = 1,
                          std::uint32_t source = data, std::uint32_t vertex_stride = stride) {
        return guest.method(device, 83, {topology, count, source, vertex_stride});
    };
    constexpr auto fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
    const auto state = [&](std::uint32_t selector, std::uint32_t value) {
        return guest.method(device, 57, {selector, value});
    };
    struct PretransformedRegister {
        std::uint32_t selector;
        std::uint32_t initial;
        std::uint32_t changed;
        std::uint32_t rejected;
    };
    constexpr std::array registers{
        PretransformedRegister{D3DRS_FOGVERTEXMODE, D3DFOG_NONE, D3DFOG_LINEAR, D3DFOG_EXP},
        PretransformedRegister{D3DRS_NORMALIZENORMALS, FALSE, TRUE, 2},
        PretransformedRegister{D3DRS_LIGHTING, TRUE, FALSE, 2},
        PretransformedRegister{D3DRS_DIFFUSEMATERIALSOURCE, D3DMCS_COLOR1, D3DMCS_MATERIAL, D3DMCS_COLOR2},
        PretransformedRegister{D3DRS_FOGENABLE, FALSE, FALSE, TRUE},
    };
    constexpr auto state_output = Fixture::scratch + 0x91;
    constexpr auto state_canary = 0xfeed1234u;
    const auto check_register = [&](std::uint32_t owner, std::uint32_t selector, std::uint32_t expected_value) {
        guest.put(state_output, state_canary);
        check(guest.method(owner, 58, {selector, state_output}) == S_OK &&
                  guest.get(state_output) == expected_value &&
                  guest.get(state_output - 4) == state_canary && guest.get(state_output + 4) == state_canary,
              "GetRenderState changed the pretransformed register or its surrounding bytes");
    };
    guest.put(state_output - 4, state_canary);
    guest.put(state_output + 4, state_canary);
    for (const auto& [selector, initial, changed, rejected] : registers) {
        check_register(device, selector, initial);
        check(state(selector, changed) == S_OK && state(selector, rejected) == invalid_call,
              "SetRenderState rejected a proven value or enabled a new drawing effect");
        check_register(device, selector, changed);
    }
    guest.put(state_output, state_canary);
    check(state(D3DRS_FOGCOLOR, 0) == invalid_call &&
              guest.method(device, 58, {D3DRS_FOGCOLOR, state_output}) == invalid_call &&
              guest.get(state_output) == state_canary &&
              guest.method(device, 58, {D3DRS_LIGHTING, 0}) == invalid_call &&
              guest.method(device, 58, {D3DRS_LIGHTING, Fixture::scratch + 0xfe}) == bad_pointer &&
              guest.method(device, 58, {D3DRS_LIGHTING, guest.read_only}) == bad_pointer,
          "GetRenderState accepted an unsupported selector or invalid guest output");
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Draw fixture could not create a second device");
    const auto second_device = guest.get(guest.out);
    for (const auto& entry : registers) {
        check_register(second_device, entry.selector, entry.initial);
        check_register(device, entry.selector, entry.changed);
    }
    check(guest.method(second_device, 2, {}) == 0, "Could not retire the second draw device");
    check(draw() == invalid_call && guest.method(device, 41, {}) == S_OK && draw() == invalid_call &&
              guest.method(device, 89, {D3DFVF_XYZ}) == invalid_call && guest.method(device, 89, {fvf}) == S_OK,
          "DrawPrimitiveUP accepted a missing FVF or scene");
    check(draw(D3DPT_TRIANGLESTRIP) == invalid_call && draw(D3DPT_TRIANGLELIST, 0) == invalid_call &&
              draw(D3DPT_TRIANGLELIST, 4097) == invalid_call &&
              draw(D3DPT_TRIANGLELIST, UINT32_MAX) == invalid_call &&
              draw(D3DPT_TRIANGLELIST, 1, 0) == invalid_call &&
              draw(D3DPT_TRIANGLELIST, 1, data, stride - 4) == invalid_call &&
              draw(D3DPT_TRIANGLELIST, 1, Fixture::scratch + 0xfe) == bad_pointer && !backend->draws,
          "DrawPrimitiveUP accepted malformed vertex stream parameters");
    guest.put(data + 2 * stride + 8, 0x7fc00000u);
    check(draw() == invalid_call && !backend->draws, "DrawPrimitiveUP submitted before checking every guest vertex");
    guest.put(data + 2 * stride + 8, std::bit_cast<std::uint32_t>(expected.back().z));
    check(state(D3DRS_ZENABLE, D3DZB_FALSE) == invalid_call && state(D3DRS_ZWRITEENABLE, 2) == invalid_call &&
              state(D3DRS_ZFUNC, D3DCMP_NEVER) == invalid_call && state(D3DRS_CULLMODE, 0) == invalid_call &&
              state(D3DRS_ALPHABLENDENABLE, 2) == invalid_call &&
              state(D3DRS_SRCBLEND, D3DBLEND_DESTALPHA) == invalid_call &&
              state(D3DRS_DESTBLEND, D3DBLEND_INVDESTALPHA) == invalid_call && draw() == S_OK && backend->draws == 1 &&
              backend->draw_state.depth_test && backend->draw_state.depth_write &&
              backend->draw_state.depth_compare == D3DCMP_LESSEQUAL && backend->draw_state.cull == D3DCULL_CCW &&
              !backend->draw_state.alpha_blend && backend->draw_state.source_blend == D3DBLEND_ONE &&
              backend->draw_state.destination_blend == D3DBLEND_ZERO &&
              backend->draw_state.viewport_clip == Win32D3d9Rect{1, 1, 3, 4},
          "Rejected render state mutated the default DrawPrimitiveUP state");
    check(backend->last_vertices.size() == expected.size(), "DrawPrimitiveUP changed the vertex count");
    for (std::size_t index = 0; index < expected.size(); ++index) {
        const auto& vertex = backend->last_vertices[index];
        const auto& original = expected[index];
        check(vertex.x == original.x && vertex.y == original.y && vertex.z == original.z &&
                  vertex.rhw == original.rhw && vertex.diffuse == original.diffuse,
              "DrawPrimitiveUP changed an unaligned guest vertex or ARGB color");
    }
    backend->draw_result = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    check(configure_viewport(full_view) == S_OK &&
              state(D3DRS_ZENABLE, D3DZB_TRUE) == S_OK && state(D3DRS_ZWRITEENABLE, 1) == S_OK &&
              state(D3DRS_ZFUNC, D3DCMP_LESS) == S_OK && state(D3DRS_CULLMODE, D3DCULL_NONE) == S_OK &&
              state(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA) == S_OK && state(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA) == S_OK &&
              draw() == backend->draw_result && backend->draws == 2 &&
              backend->draw_state.depth_compare == D3DCMP_LESS && backend->draw_state.cull == D3DCULL_NONE &&
              !backend->draw_state.alpha_blend && backend->draw_state.source_blend == D3DBLEND_SRCALPHA &&
              backend->draw_state.destination_blend == D3DBLEND_INVSRCALPHA &&
              !backend->draw_state.viewport_clip &&
              state(D3DRS_ZWRITEENABLE, 0) == S_OK && state(D3DRS_ZFUNC, D3DCMP_ALWAYS) == S_OK &&
              state(D3DRS_ALPHABLENDENABLE, 1) == S_OK &&
              draw() == backend->draw_result && backend->draws == 3 && backend->draw_state.depth_test &&
              !backend->draw_state.depth_write && backend->draw_state.depth_compare == D3DCMP_ALWAYS &&
              backend->draw_state.alpha_blend && backend->draw_state.source_blend == D3DBLEND_SRCALPHA &&
              backend->draw_state.destination_blend == D3DBLEND_INVSRCALPHA &&
              state(D3DRS_ZWRITEENABLE, 1) == S_OK && state(D3DRS_CULLMODE, D3DCULL_CW) == S_OK &&
              state(D3DRS_ALPHABLENDENABLE, 0) == S_OK &&
              draw() == backend->draw_result && backend->draws == 4 && backend->draw_state.depth_write &&
              backend->draw_state.depth_compare == D3DCMP_ALWAYS && backend->draw_state.cull == D3DCULL_CW &&
              !backend->draw_state.alpha_blend && backend->draw_state.source_blend == D3DBLEND_SRCALPHA &&
              backend->draw_state.destination_blend == D3DBLEND_INVSRCALPHA &&
              guest.method(device, 42, {}) == S_OK && draw() == invalid_call && backend->draws == 4,
          "DrawPrimitiveUP did not forward its exact render state or backend HRESULT");
    check(guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && !backend->live,
          "DrawPrimitiveUP retained the device or its attachments");
    if (color_format == D3DFMT_X8R8G8B8) {
        const auto draws_before_rotation = backend->draws;
        constexpr std::uint32_t window = 0x10073;
        constexpr Win32D3d9DisplayMode mode{4, 4, 60, D3DFMT_X8R8G8B8};
        bool window_live = true;
        const Win32D3d9HeadlessFullscreen fullscreen{mode, 0, {}, [&](std::uint32_t candidate) {
            return window_live && candidate == window;
        }};
        Fixture rotation({mode}, desktop, 4096, [](Win32D3d9Frame) { return true; }, fullscreen, backend);
        write_parameters(rotation);
        write_vertices(rotation);
        rotation.put(Fixture::parameters + 12, 2);
        const auto rotation_factory = rotation.factory();
        const auto create_rotating = [&](std::uint32_t focus) {
            check(rotation.method(rotation_factory, 16, {0, D3DDEVTYPE_HAL, focus, multithreaded_software,
                                                         Fixture::parameters, Fixture::out}) == S_OK,
                  "Could not create the rotating draw profile");
            const auto rotating_device = rotation.get(Fixture::out);
            check(rotation.method(rotating_device, 89, {fvf}) == S_OK, "Could not configure rotating UP vertices");
            return rotating_device;
        };
        const auto draw_rotating = [&](std::uint32_t rotating_device, std::uint32_t expected_status) {
            check(rotation.method(rotating_device, 41, {}) == S_OK &&
                      rotation.method(rotating_device, 83, {D3DPT_TRIANGLELIST, 1, data, stride}) == expected_status &&
                      rotation.method(rotating_device, 42, {}) == S_OK, "Rotating UP draw returned the wrong status");
        };
        const auto dual_windowed = create_rotating(0);
        draw_rotating(dual_windowed, invalid_call);
        check(backend->draws == draws_before_rotation && rotation.method(dual_windowed, 2, {}) == 0,
              "X8 UP support extended to an unverified windowed two-buffer profile");
        rotation.put(Fixture::parameters + 28, window);
        rotation.put(Fixture::parameters + 32, 0);
        rotation.put(Fixture::parameters + 44, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER);
        rotation.put(Fixture::parameters + 52, D3DPRESENT_INTERVAL_IMMEDIATE);
        const auto full = create_rotating(window);
        check(rotation.method(full, 18, {0, 0, D3DBACKBUFFER_TYPE_MONO, Fixture::out}) == S_OK,
              "Could not obtain the active virtual fullscreen buffer");
        const auto active = rotation.get(Fixture::out);
        check(rotation.method(active, 13, {Fixture::out, 0, D3DLOCK_READONLY}) == S_OK,
              "Could not lock the active virtual fullscreen buffer");
        draw_rotating(full, invalid_call);
        check(backend->draws == draws_before_rotation && rotation.method(active, 14, {}) == S_OK,
              "Virtual fullscreen submitted a draw while its active buffer was locked");
        backend->draw_result = S_OK;
        draw_rotating(full, S_OK);
        check(backend->draws == draws_before_rotation + 1, "Live virtual fullscreen did not dispatch the bounded draw");
        window_live = false;
        draw_rotating(full, invalid_call);
        check(backend->draws == draws_before_rotation + 1 && rotation.method(active, 2, {}) == 0 &&
                  rotation.method(full, 2, {}) == 0 &&
                  rotation.method(rotation_factory, 2, {}) == 0 && !backend->live,
              "Revoked virtual fullscreen dispatched a draw or retained surfaces");
    }
    std::printf("PASS: optional D3D9 UP draw format %u checks exact vertices and bounded state\n", color_format);
}

void verify_windowed_packed_pair(std::uint32_t color, std::uint32_t depth) {
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, display};
    const std::array<std::uint32_t, 14> params{
        4, 3, color, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, depth, 0, 0, 0,
    };
    std::size_t delivered{};
    Fixture guest({desktop}, desktop, 4096, [&](Win32D3d9Frame frame) {
        check(frame.guest_format == color && frame.width == 4 && frame.height == 3 && frame.bgra.size() == 48,
              "Windowed RGB565 Present lost the owned BGRA contract");
        ++delivered;
        return true;
    });
    const auto factory = guest.factory();
    const auto type = [&](bool windowed) { return guest.method(factory, 9, {0, D3DDEVTYPE_HAL, display, color, windowed}); };
    const auto pair = [&](std::uint32_t format) {
        return guest.method(factory, 12, {0, D3DDEVTYPE_HAL, display, color, format});
    };
    const auto create = [&] {
        return guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                         guest.parameters, guest.out});
    };
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + 4 * index, params[index]);
    }
    check(type(true) == not_available && pair(depth) == not_available && create() == not_available,
          "Packed color pairing ignored backend capability");
    guest.backend->packed_color = color;
    guest.backend->packed_depth = depth;
    check(type(true) == S_OK && type(false) == not_available && pair(depth) == S_OK &&
              pair(D3DFMT_D32) == not_available && !guest.backend->creations,
          "Packed color advertised an unsupported display or depth tuple, or allocated during a query");
    Fixture no_sink({desktop}, desktop);
    no_sink.backend->packed_color = color;
    no_sink.backend->packed_depth = depth;
    const auto no_sink_factory = no_sink.factory();
    check(no_sink.method(no_sink_factory, 9, {0, D3DDEVTYPE_HAL, display, color, 1}) == not_available &&
              no_sink.method(no_sink_factory, 12, {0, D3DDEVTYPE_HAL, display, color, depth}) == not_available &&
              no_sink.method(no_sink_factory, 2, {}) == 0,
          "Packed color pairing advertised without a frame sink");
    guest.put(guest.parameters + 12, 2);
    check(create() == not_available && !guest.get(guest.out), "Packed color pairing accepted two backbuffers");
    guest.put(guest.parameters + 12, 1);
    guest.put(guest.parameters + 44, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER);
    check(create() == not_available && !guest.get(guest.out), "Packed color pairing accepted a lockable backbuffer");
    guest.put(guest.parameters + 44, 0);
    check(create() == S_OK && guest.backend->pair_clears == 1 && guest.backend->creations == 2,
          "Packed color pair did not initialize an exact single backbuffer and depth surface");
    const auto device = guest.get(guest.out);
    check(guest.method(device, 38, {0, guest.out}) == S_OK, "Packed color device lost its render target");
    const auto target = guest.get(guest.out);
    check(guest.method(target, 12, {guest.scratch}) == S_OK && guest.get(guest.scratch) == color &&
              guest.method(target, 13, {guest.scratch, 0, 0}) == invalid_call &&
              guest.method(device, 17, {0, 0, 0, 0}) == S_OK && delivered == 1 &&
              guest.method(target, 2, {}) == 0 && guest.method(device, 2, {}) == 0 &&
              guest.method(factory, 2, {}) == 0 && !guest.backend->live,
          "Packed color device did not present and retire within its nonlockable windowed profile");
    std::printf("PASS: windowed packed color %u depth %u exact capability, owned Present and retirement\n", color, depth);
}

void verify_windowed_depth_only_pair(std::uint32_t depth) {
    constexpr std::uint32_t display = D3DFMT_X8R8G8B8;
    constexpr std::uint32_t color = D3DFMT_A8R8G8B8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, display};
    const std::array<std::uint32_t, 14> params{
        4, 3, color, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, depth, 0, 0, 0,
    };
    Fixture guest({desktop}, desktop);
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + 4 * index, params[index]);
    }
    const auto factory = guest.factory();
    const auto match = [&](std::uint32_t target, std::uint32_t depth_format) {
        return guest.method(factory, 12, {0, D3DDEVTYPE_HAL, display, target, depth_format});
    };
    const auto create = [&] {
        return guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                         guest.parameters, guest.out});
    };
    check(match(color, depth) == not_available && create() == not_available && !guest.backend->creations,
          "Depth-only pairing ignored backend support");
    guest.backend->offer_depth_only_pair = true;
    check(match(color, depth) == S_OK && match(display, depth) == S_OK &&
              match(color, D3DFMT_D24S8) == not_available && !guest.backend->creations,
          "Depth-only pair query crossed its color and depth profile or allocated resources");
    guest.put(guest.parameters + 12, 2);
    check(create() == not_available && !guest.get(guest.out) && !guest.backend->creations,
          "A8 depth-only pairing accepted a dual-buffer profile");
    guest.put(guest.parameters + 8, display);
    check(create() == not_available && !guest.get(guest.out) && !guest.backend->creations,
          "X8 depth-only pairing accepted a dual-buffer profile");
    guest.put(guest.parameters + 12, 1);
    guest.put(guest.parameters + 32, 0);
    check(create() == invalid_call && !guest.get(guest.out) && !guest.backend->creations,
          "Depth-only pairing accepted a fullscreen profile");
    guest.put(guest.parameters + 32, 1);
    guest.backend->pair_result = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    check(create() == guest.backend->pair_result && !guest.get(guest.out) && !guest.backend->live,
          "A failed depth-only clear published a device or leaked its attachments");
    guest.backend->pair_result = S_OK;
    for (const auto target : {color, display}) {
        guest.put(guest.parameters + 8, target);
        check(create() == S_OK && guest.backend->live == 2, "Windowed depth-only CreateDevice failed");
        const auto device = guest.get(guest.out);
        check(guest.method(device, 38, {0, guest.out}) == S_OK, "Depth-only device did not expose its color attachment");
        const auto color_surface = guest.get(guest.out);
        check(guest.method(color_surface, 12, {guest.scratch}) == S_OK && guest.get(guest.scratch) == target &&
                  guest.method(device, 40, {guest.out}) == S_OK,
              "Depth-only device did not preserve the color/depth format pair");
        const auto depth_surface = guest.get(guest.out);
        check(guest.method(depth_surface, 12, {guest.scratch}) == S_OK && guest.get(guest.scratch) == depth &&
                  guest.get(guest.scratch + 8) == D3DUSAGE_DEPTHSTENCIL &&
                  guest.get(guest.scratch + 24) == 4 && guest.get(guest.scratch + 28) == 3 &&
                  guest.method(color_surface, 2, {}) == 0 && guest.method(depth_surface, 2, {}) == 0 &&
                  guest.method(device, 2, {}) == 0 && !guest.backend->live,
              "Depth-only pairing lost its exact guest descriptor or lifetime");
    }
    check(guest.method(factory, 2, {}) == 0, "Depth-only pairing retained its factory");
    std::printf("PASS: windowed A8/X8 and %s preserve exact descriptors and roll back failed paired creation\n",
                depth == D3DFMT_D16 ? "D16" : "D24X8");
}

void verify_standalone_x8_targets() {
    constexpr auto format = D3DFMT_X8R8G8B8;
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, format};
    Fixture guest({desktop}, desktop);
    guest.backend->color_format = format;
    const auto factory = guest.factory();
    check(guest.method(factory, 10, {0, D3DDEVTYPE_HAL, format, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, format}) == S_OK &&
              guest.method(factory, 10, {0, D3DDEVTYPE_HAL, format, D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, format}) ==
                  not_available && !guest.backend->creations,
          "Standalone X8 query allocated resources or advertised a texture");
    const auto device = guest.device(factory);
    const auto a = guest.make_surface(device, format);
    check(guest.backend->last_surface && !guest.backend->last_surface->description.implicit_color &&
              guest.method(a, 12, {guest.scratch}) == S_OK && guest.get(guest.scratch) == format,
          "Standalone X8 lost its guest format or became an implicit backbuffer");
    const auto b = guest.make_surface(device, format);
    const auto alpha = guest.make_surface(device, D3DFMT_A8R8G8B8);
    check(guest.method(device, 34, {a, 0, b, 0, D3DTEXF_NONE}) == S_OK &&
              guest.method(device, 34, {a, 0, alpha, 0, D3DTEXF_NONE}) == not_available &&
              guest.method(device, 34, {alpha, 0, b, 0, D3DTEXF_NONE}) == not_available && guest.backend->calls == 1,
          "Standalone X8 transfers crossed an unadvertised format");
    check(guest.method(device, 28, {4, 4, format, 0, 0, 1, guest.out, 0}) == invalid_call && !guest.get(guest.out) &&
              guest.method(a, 13, {guest.scratch, 0, 0}) == invalid_call && guest.backend->creations == 3,
          "Standalone X8 advertised lockability");
    for (const auto object : {a, b, alpha, device, factory}) {
        check(guest.method(object, 2, {}) == 0, "Standalone X8 retained a guest object");
    }
    std::puts("PASS: standalone X8 uses the checked surface-only capability and same-format transfer contract");
}

void verify_unbound_indices() {
    constexpr std::uint32_t set_slot = 104;
    constexpr std::uint32_t get_slot = 105;
    constexpr std::uint32_t canary = 0xa5a5a5a5;
    constexpr auto result = Fixture::scratch;
    constexpr auto short_result = Fixture::scratch + 0xfe;
    Fixture guest;
    const auto factory = guest.factory();
    const auto device = guest.device(factory);
    const auto other_device = guest.device(factory);
    guest.put(result - 4, canary);
    guest.put(result + 4, canary);
    guest.put(short_result - 2, canary);
    const auto get_empty = [&](std::uint32_t object) {
        guest.put(result, canary);
        check(guest.method(object, get_slot, {result}) == S_OK && guest.get(result) == 0 &&
                  guest.get(result - 4) == canary && guest.get(result + 4) == canary,
              "GetIndices did not return exactly one null x86 pointer");
    };
    get_empty(device);
    check(guest.method(device, set_slot, {0}) == S_OK &&
              guest.method(device, set_slot, {0}) == S_OK &&
              guest.method(device, set_slot, {other_device}) == invalid_call &&
              guest.method(device, set_slot, {UINT32_MAX}) == invalid_call,
          "SetIndices did not limit binding to the idempotent null unbind");
    get_empty(device);
    get_empty(other_device);
    const auto vtable = guest.get(device);
    check(guest.method(device, get_slot, {0}) == invalid_call &&
              guest.method(device, get_slot, {short_result}) == bad_pointer &&
              guest.method(device, get_slot, {Fixture::read_only}) == bad_pointer &&
              guest.method(device, get_slot, {device}) == bad_pointer &&
              guest.get(short_result - 2) == canary && guest.get(Fixture::read_only) == 0 && guest.get(device) == vtable,
          "GetIndices wrote through a null, truncated, read-only or object-arena pointer");
    const auto set_indices = guest.entry(device, set_slot);
    const auto get_indices = guest.entry(device, get_slot);
    guest.put(result, canary);
    check(guest.invoke(set_indices, {factory, 0}) == invalid_call &&
              guest.method(device, 2, {}) == 0 &&
              guest.invoke(get_indices, {device, result}) == invalid_call && guest.get(result) == canary &&
              guest.method(other_device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && !guest.backend->creations,
          "Unbound index operations accepted a wrong or retired object, retained an object or allocated resources");
    std::puts("PASS: D3D9 index unbind and default-null readback preserve checked guest state");
}

void verify_color_and_ownership() {
    Fixture guest;
    const auto create = Win32D3d9::imports().front();
    const Win32Thunks default_thunks(std::filesystem::temp_directory_path());
    check(create.module == "d3d9.dll" && !default_thunks.describe(create.guest_address) &&
              std::ranges::none_of(Win32Thunks::imports(), [](const auto& entry) { return entry.module == "d3d9.dll"; }),
          "Unconfigured runtime registered guest D3D9");
    check(guest.invoke(create.guest_address, {31}) == 0, "Factory accepted an unsupported SDK version");
    const auto factory = guest.factory();
    check(guest.method(factory, 4, {}) == 1, "Factory adapter count differs");
    const auto device = guest.device(factory);
    const auto other_device = guest.device(factory);
    check(guest.refuses(guest.entry(device, 17)), "Unmodeled Present changed guest execution state");
    check(guest.method(other_device, 2, {}) == 0, "Independent device did not release");

    guest.guid(guest.scratch, IID_IDirect3DDevice9);
    check(guest.method(device, 0, {guest.scratch, guest.out}) == 0 && guest.get(guest.out) == device,
          "QueryInterface did not preserve device identity");
    check(guest.method(device, 2, {}) == 1, "QueryInterface failed to retain its result");
    guest.guid(guest.scratch, IID_IDirect3DSurface9);
    check(guest.method(device, 0, {guest.scratch, guest.out}) == static_cast<std::uint32_t>(E_NOINTERFACE) &&
              guest.get(guest.out) == 0, "Unsupported QueryInterface published an object");

    const auto source = guest.make_surface(device, D3DFMT_A8R8G8B8);
    auto* source_content = guest.backend->last_surface;
    for (std::size_t index = 0; index < 16; ++index) {
        source_content->pixels[index] = static_cast<std::uint32_t>(index + 1);
    }
    const auto destination = guest.make_surface(device, D3DFMT_A8R8G8B8);
    auto* destination_content = guest.backend->last_surface;
    check(guest.method(source, 12, {guest.scratch}) == 0 && guest.get(guest.scratch) == D3DFMT_A8R8G8B8 &&
              guest.get(guest.scratch + 24) == 4 && guest.get(guest.scratch + 28) == 4, "Surface descriptor mismatch");
    check(guest.method(source, 3, {guest.out}) == 0 && guest.get(guest.out) == device &&
              guest.method(device, 2, {}) == 3, "Surface GetDevice did not retain its owning device");
    check(guest.method(device, 6, {guest.out}) == 0 && guest.get(guest.out) == factory &&
              guest.method(factory, 2, {}) == 2, "GetDirect3D did not retain its factory");
    check(guest.method(device, 28, {4, 4, D3DFMT_A8R8G8B8, 0, 0, 1, guest.out, 0}) == invalid_call &&
              guest.get(guest.out) == 0, "Lockable render target reached the subset backend");

    const auto stretch = guest.thunks.describe(guest.entry(device, 34));
    check(stretch && stretch->interface_name == "IDirect3DDevice9" &&
              stretch->symbol == Pe32ImportSymbol{std::string_view{"StretchRect"}}, "Missing StretchRect trace identity");
    guest.put(guest.scratch, 1);
    guest.put(guest.scratch + 4, 1);
    guest.put(guest.scratch + 8, 3);
    guest.put(guest.scratch + 12, 3);
    check(guest.method(device, 34, {source, guest.scratch, source, 0, D3DTEXF_POINT}) == invalid_call &&
              guest.backend->calls == 0, "In-place scaling escaped guest validation");
    check(guest.method(device, 34, {source, guest.scratch, destination, 0, D3DTEXF_POINT}) == 0 &&
              guest.backend->calls == 1 && guest.backend->last_request->filter == Win32D3d9Filter::point &&
              guest.backend->last_request->source_rect == Win32D3d9Rect{1, 1, 3, 3}, "StretchRect arguments changed");
    constexpr std::array<std::uint32_t, 16> expected{6, 6, 7, 7, 6, 6, 7, 7, 10, 10, 11, 11, 10, 10, 11, 11};
    check(std::ranges::equal(expected, std::span(destination_content->pixels).first(16)), "Injected blit pixel mismatch");
    guest.backend->result = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
    check(guest.method(device, 34, {source, 0, destination, 0, D3DTEXF_NONE}) == guest.backend->result,
          "Backend HRESULT was not preserved");
    check(guest.method(device, 2, {}) == 2 && guest.method(factory, 2, {}) == 1,
          "Children did not keep the owning objects alive");
    check(guest.method(source, 2, {}) == 0 && guest.method(device, 34, {source, 0, destination, 0, 0}) == invalid_call,
          "Released surface remained accessible");
    check(guest.method(destination, 2, {}) == 0 && guest.method(device, 1, {}) == 0 &&
              guest.method(factory, 1, {}) == 0 && guest.backend->live == 0, "COM objects did not retire transitively");
}

void verify_depth_and_errors() {
    Fixture guest;
    const auto factory = guest.factory();
    const auto device = guest.device(factory);
    const auto other = guest.device(factory);
    const auto src = guest.make_surface(device, D3DFMT_D24S8, true);
    const auto dst = guest.make_surface(device, D3DFMT_D24S8, true);
    const auto discard = guest.make_surface(device, D3DFMT_D24S8, true, true);
    const auto color = guest.make_surface(other, D3DFMT_A8R8G8B8);
    check(guest.method(device, 41, {}) == 0 && guest.method(device, 41, {}) == invalid_call &&
              guest.method(device, 34, {src, 0, dst, 0, 0}) == invalid_call &&
              guest.method(device, 42, {}) == 0 && guest.method(device, 42, {}) == invalid_call,
          "Scene state failed to constrain depth/stencil copy");
    check(guest.method(device, 34, {src, 0, discard, 0, 0}) == invalid_call &&
              guest.method(device, 34, {src, 0, dst, 0, D3DTEXF_LINEAR}) == invalid_call &&
              guest.method(other, 34, {src, 0, color, 0, 0}) == invalid_call && guest.backend->calls == 0,
          "An invalid surface request reached the backend");
    check(guest.method(device, 34, {src, 0xdeadbeef, dst, 0, 0}) == static_cast<std::uint32_t>(E_POINTER) &&
              guest.method(device, 34, {src, 0, dst, 0, 0}) == 0 && guest.backend->calls == 1,
          "Depth copy did not distinguish invalid guest memory from valid whole-surface dispatch");
}

void verify_arena_exhaustion() {
    // Factory and device vtables fit, but the next surface cannot be published.
    Fixture guest(552);
    const auto factory = guest.factory();
    const auto device = guest.device(factory);
    guest.put(guest.out, 0xffffffffu);
    check(guest.method(device, 28, {4, 4, D3DFMT_A8R8G8B8, 0, 0, 0, guest.out, 0}) ==
              static_cast<std::uint32_t>(E_OUTOFMEMORY) && guest.get(guest.out) == 0 && guest.backend->live == 0,
          "Failed surface publication leaked a backend allocation or guest pointer");
    check(guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0,
          "Failed publication retained its parent");
}

void verify_implicit_attachment_pair() {
    constexpr auto invalid_output = 0xa5a55a5au;
    constexpr auto out_of_memory = static_cast<std::uint32_t>(E_OUTOFMEMORY);
    constexpr auto current = Win32D3d9DisplayMode{800, 600, 60, D3DFMT_X8R8G8B8};
    constexpr std::array<std::uint32_t, 14> params{
        4, 3, D3DFMT_A8R8G8B8, 1, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8, 0, 0, 0,
    };
    const auto configure = [&](Fixture& guest) {
        for (std::uint32_t index = 0; index < params.size(); ++index) {
            guest.put(guest.parameters + 4 * index, params[index]);
        }
        guest.put(guest.parameters - 4, invalid_output);
        guest.put(guest.parameters + 56, invalid_output);
    };
    const auto create = [&](Fixture& guest, std::uint32_t factory,
                            std::uint32_t behavior = D3DCREATE_SOFTWARE_VERTEXPROCESSING) {
        guest.put(guest.out, invalid_output);
        return guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, behavior, guest.parameters, guest.out});
    };
    Fixture guest({}, current);
    configure(guest);
    const auto factory = guest.factory();
    const auto match = [&] {
        return guest.method(factory, 12, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_A8R8G8B8, D3DFMT_D24S8});
    };
    check(match() == not_available && create(guest, factory) == not_available && !guest.get(guest.out) &&
          guest.backend->creations == 0, "Paired capability escaped backend opt-in");
    guest.backend->offer_pair = true;
    check(match() == S_OK && guest.backend->creations == 0, "Paired capability query allocated resources");
    guest.put(guest.parameters + 32, 0);
    check(create(guest, factory) == invalid_call && !guest.get(guest.out), "Implicit resources accepted fullscreen");
    guest.put(guest.parameters + 32, 1);
    guest.put(guest.parameters + 8, D3DFMT_X8R8G8B8);
    check(create(guest, factory) == not_available && !guest.get(guest.out) && guest.backend->creations == 0,
          "Implicit resources substituted an unsupported color format");
    guest.put(guest.parameters + 8, D3DFMT_A8R8G8B8);

    guest.backend->fail_depth = true;
    check(create(guest, factory) == not_available && !guest.get(guest.out) && guest.backend->live == 0 &&
          guest.backend->creations == 2 && guest.backend->pair_clears == 0,
          "Implicit depth allocation failure leaked the color surface or called clear");
    guest.backend->fail_depth = false;
    guest.backend->pair_result = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    check(create(guest, factory) == guest.backend->pair_result && !guest.get(guest.out) && guest.backend->live == 0,
          "Failed pair clear published a guest device or retained attachments");
    guest.backend->pair_result = S_OK;
    check(create(guest, factory) == S_OK && guest.backend->pair_clears == 2 && guest.backend->live == 2,
          "CreateDevice did not initialize both implicit attachments");
    const auto device = guest.get(guest.out);
    check(guest.method(device, 3, {}) == S_OK, "An operational windowed device reported lost");
    check(guest.refuses(guest.entry(device, 17)) && guest.backend->frame_captures == 0,
          "A bridge with no frame sink dispatched Present");
    check(guest.get(guest.parameters - 4) == invalid_output && guest.get(guest.parameters + 56) == invalid_output,
          "CreateDevice wrote past the explicit presentation parameters");
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        check(guest.get(guest.parameters + 4 * index) == params[index], "CreateDevice rewrote explicit parameters");
    }
    check(guest.method(device, 38, {0, guest.out}) == S_OK, "GetRenderTarget did not expose the implicit target");
    const auto color = guest.get(guest.out);
    check(guest.method(device, 18, {0, 0, D3DBACKBUFFER_TYPE_MONO, guest.out}) == S_OK && guest.get(guest.out) == color &&
          guest.method(device, 40, {guest.out}) == S_OK, "Implicit target identity differed from the backbuffer");
    const auto depth = guest.get(guest.out);
    check(depth != color && guest.method(depth, 12, {guest.scratch}) == S_OK &&
          guest.get(guest.scratch) == D3DFMT_D24S8 && guest.get(guest.scratch + 24) == 4 &&
          guest.get(guest.scratch + 28) == 3 && guest.method(color, 12, {guest.scratch}) == S_OK &&
          guest.get(guest.scratch) == D3DFMT_A8R8G8B8, "Implicit surface attributes were incorrect");
    check(guest.method(device, 38, {1, guest.out}) == invalid_call && guest.get(guest.out) == depth &&
          guest.method(device, 18, {0, 1, D3DBACKBUFFER_TYPE_MONO, guest.out}) == invalid_call &&
          guest.method(device, 40, {guest.read_only}) == bad_pointer, "Attachment getters accepted invalid arguments");
    check(guest.method(color, 2, {}) == 1 && guest.method(color, 2, {}) == 0 && guest.backend->live == 2 &&
          guest.method(color, 12, {guest.scratch}) == invalid_call &&
          guest.method(device, 38, {0, guest.out}) == S_OK && guest.get(guest.out) == color,
          "An implicit surface zero-ref transition did not preserve its cached identity");
    check(guest.method(device, 2, {}) == 2 && guest.method(depth, 3, {guest.out}) == S_OK && guest.get(guest.out) == device &&
          guest.method(device, 2, {}) == 2 && guest.method(depth, 2, {}) == 0 && guest.method(color, 2, {}) == 0 &&
          guest.backend->live == 0 && guest.method(factory, 2, {}) == 0,
          "Implicit external pins did not keep the device alive or created a reference cycle");

    Fixture low_arena({}, current, 624); // Factory, device and only the first attachment fit.
    configure(low_arena);
    const auto low_factory = low_arena.factory();
    low_arena.backend->offer_pair = true;
    check(create(low_arena, low_factory) == out_of_memory && !low_arena.get(low_arena.out) && low_arena.backend->live == 0,
          "Second attachment publication failure leaked partially published guest objects");
    low_arena.put(low_arena.parameters + 36, 0);
    const auto explicit_device = low_arena.device(low_factory);
    const auto explicit_color = low_arena.make_surface(explicit_device, D3DFMT_A8R8G8B8);
    check(low_arena.method(explicit_color, 2, {}) == 0 && low_arena.method(explicit_device, 2, {}) == 0 &&
          low_arena.method(low_factory, 2, {}) == 0, "Arena rollback did not restore explicit surface and device slots");
    std::puts("PASS: windowed implicit attachment publication, stable retrieval, release and rollback");

    Fixture* sink_guest = nullptr;
    std::uint32_t sink_device = 0;
    std::uint32_t sink_backbuffer = 0;
    bool sink_accepts = true;
    bool sink_reentered = false;
    std::vector<Win32D3d9Frame> received;
    Fixture opaque({}, current, 4096, [&](Win32D3d9Frame frame) {
        constexpr auto alternate_stack = Fixture::stack + 0x100;
        constexpr auto alternate_out = Fixture::out + 0x20;
        auto& callback_guest = *sink_guest;
        sink_reentered = callback_guest.method(sink_device, 18, {0, 0, D3DBACKBUFFER_TYPE_MONO, alternate_out},
                                               alternate_stack) == S_OK && callback_guest.get(alternate_out) == sink_backbuffer &&
                         callback_guest.method(sink_backbuffer, 2, {}, alternate_stack) == 1 &&
                         callback_guest.method(sink_device, 17, {0, 0, 0, 0}, alternate_stack) == invalid_call;
        received.push_back(std::move(frame));
        return sink_accepts;
    });
    sink_guest = &opaque;
    configure(opaque);
    opaque.put(opaque.parameters + 8, D3DFMT_X8R8G8B8);
    const auto opaque_factory = opaque.factory();
    opaque.backend->offer_pair = true;
    const auto check_type = [&](std::uint32_t windowed) {
        return opaque.method(opaque_factory, 9, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_X8R8G8B8, windowed});
    };
    check(check_type(1) == not_available && create(opaque, opaque_factory) == not_available &&
          !opaque.get(opaque.out) && opaque.backend->creations == 0,
          "The alpha-bearing pair alone advertised X8 support");
    opaque.backend->offer_opaque_pair = true;
    check(check_type(1) == S_OK && check_type(0) == not_available &&
          opaque.method(opaque_factory, 12, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_D24S8}) == S_OK &&
          opaque.method(opaque_factory, 11, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 1, D3DMULTISAMPLE_NONE, opaque.out}) == S_OK &&
          opaque.get(opaque.out) == 1 && opaque.method(opaque_factory, 10, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
          D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, D3DFMT_X8R8G8B8}) == not_available,
          "The opted-in X8 profile lost its windowed, single-sample or implicit scope");
    opaque.put(opaque.parameters + 32, 0);
    check(create(opaque, opaque_factory, multithreaded_software) == invalid_call && !opaque.get(opaque.out),
          "The X8 pair accepted a fullscreen device");
    opaque.put(opaque.parameters + 32, 1);
    constexpr std::array<std::uint32_t, 3> rejected_flags{
        D3DCREATE_MULTITHREADED, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED,
        multithreaded_software | D3DCREATE_FPU_PRESERVE,
    };
    for (const auto rejected : rejected_flags) {
        check(create(opaque, opaque_factory, rejected) == invalid_call && !opaque.get(opaque.out) &&
              opaque.backend->creations == 0, "The multithreaded profile admitted unsupported CreateDevice flags");
    }
    check(create(opaque, opaque_factory, multithreaded_software) == S_OK && opaque.backend->pair_clears == 1,
          "Windowed X8/D24S8 pair rejected multithreaded software vertex processing");
    const auto opaque_device = opaque.get(opaque.out);
    sink_device = opaque_device;
    check(opaque.method(opaque_device, 18, {0, 0, D3DBACKBUFFER_TYPE_MONO, opaque.out}) == S_OK,
          "Windowed X8 backbuffer could not be retrieved");
    const auto opaque_color = opaque.get(opaque.out);
    sink_backbuffer = opaque_color;
    check(opaque.method(opaque_color, 12, {opaque.scratch}) == S_OK && opaque.get(opaque.scratch) == D3DFMT_X8R8G8B8,
          "Opaque backbuffer exposed A8 or lost its D3D9 format");
    const auto a8 = opaque.make_surface(opaque_device, D3DFMT_A8R8G8B8);
    check(opaque.method(opaque_device, 34, {a8, 0, opaque_color, 0, D3DTEXF_POINT}) == not_available &&
          opaque.method(opaque_device, 34, {opaque_color, 0, a8, 0, D3DTEXF_POINT}) == not_available &&
          opaque.backend->calls == 0, "Cross-format color transfer escaped the guest boundary");

    constexpr std::uint32_t iterations = 128;
    constexpr std::uint32_t worker_count = 4;
    std::latch ready(worker_count);
    std::array<std::future<void>, worker_count> workers;
    std::promise<void> begin;
    const auto start = begin.get_future().share();
    for (std::uint32_t index = 0; index < workers.size(); ++index) {
        workers[index] = std::async(std::launch::async, [&, index, start] {
            const auto stack = opaque.stack + 0x40 * index;
            const auto output = opaque.out + 4 * index;
            ready.count_down();
            start.get();
            for (std::uint32_t iteration = 0; iteration < iterations; ++iteration) {
                check(opaque.method(opaque_device, 18, {0, 0, D3DBACKBUFFER_TYPE_MONO, output}, stack) == S_OK &&
                      opaque.get(output) == opaque_color, "Concurrent getter lost the shared implicit attachment");
                check(opaque.method(opaque_color, 2, {}, stack) > 0, "Concurrent release lost the retained attachment");
                check(opaque.method(opaque_device, 28, {4, 4, D3DFMT_A8R8G8B8, 0, 0, 0, output, 0}, stack) == S_OK,
                      "Concurrent allocation failed");
                check(opaque.method(opaque.get(output), 2, {}, stack) == 0, "Concurrent allocation could not retire");
            }
        });
    }
    ready.wait();
    begin.set_value();
    for (auto& worker : workers) {
        worker.get();
    }
    check(opaque.backend->creations == 3 + workers.size() * iterations && opaque.backend->live == 3,
          "Concurrent dispatch lost a backend allocation or leaked a surface");

    opaque.put(opaque.parameters + 36, 0);
    const auto attachmentless_device = opaque.device(opaque_factory);
    check(opaque.method(attachmentless_device, 17, {0, 0, 0, 0}) == invalid_call &&
          opaque.method(attachmentless_device, 2, {}) == 0, "Present accepted a device without an implicit backbuffer");
    opaque.put(opaque.parameters + 36, 1);
    for (std::uint32_t index = 0; index < 4; ++index) {
        check(opaque.method(opaque_device, 17, {index == 0, index == 1, index == 2, index == 3}) == invalid_call,
              "Present accepted a rectangle, override window or dirty region");
    }
    check(opaque.method(opaque_device, 41, {}) == S_OK &&
          opaque.method(opaque_device, 17, {0, 0, 0, 0}) == invalid_call && opaque.method(opaque_device, 42, {}) == S_OK &&
          opaque.backend->frame_captures == 0, "Present inside BeginScene performed a capture");
    const auto present = [&] { return opaque.method(opaque_device, 17, {0, 0, 0, 0}); };
    opaque.backend->capture_result = not_available;
    check(present() == not_available && received.empty(), "A failed capture delivered a frame to the sink");
    opaque.backend->capture_result = S_OK;
    opaque.backend->malform_capture = true;
    check(present() == invalid_call && received.empty(), "A malformed capture reached the sink");
    opaque.backend->malform_capture = false;
    check(present() == S_OK && sink_reentered && received.size() == 1 && opaque.backend->frame_captures == 3,
          "Present did not deliver exactly once or allow a separate-stack COM query");
    sink_accepts = false;
    check(present() == static_cast<std::uint32_t>(D3DERR_DEVICELOST) && received.size() == 2 && sink_reentered,
          "Present reported success after sink rejection");
    check(opaque.method(a8, 2, {}) == 0 && opaque.method(opaque_color, 2, {}) == 0 &&
          opaque.method(opaque_device, 2, {}) == 0 && opaque.method(opaque_factory, 2, {}) == 0 &&
          !opaque.backend->live, "The opaque implicit profile leaked its attachment pair");
    for (const auto& frame : received) {
        check(frame.width == 4 && frame.height == 3 && frame.guest_format == D3DFMT_X8R8G8B8 &&
              frame.bgra.size() == 4 * 4 * 3 && std::ranges::all_of(frame.bgra, [](auto b) { return b == std::byte{0x2b}; }),
              "The sink's owned bytes did not survive guest resource teardown");
    }
    std::puts("PASS: opt-in Present owns frames through release, rejects recursion and allows separate-stack COM queries");
    std::puts("PASS: windowed X8 attachment identity, scoped capability, transfer rejection and 512 concurrent iterations");
}

void verify_backbuffer_locks() {
    constexpr Win32D3d9DisplayMode current{800, 600, 60, D3DFMT_X8R8G8B8};
    constexpr auto out_of_memory = static_cast<std::uint32_t>(E_OUTOFMEMORY);
    constexpr std::array<std::uint32_t, 14> params{
        4, 3, D3DFMT_A8R8G8B8, 1, 0, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8,
        D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, 0,
    };
    const auto configure = [&](Fixture& guest) {
        for (std::uint32_t index = 0; index < params.size(); ++index) {
            guest.put(guest.parameters + 4 * index, params[index]);
        }
        guest.backend->offer_pair = true;
    };
    const auto create = [](Fixture& guest, std::uint32_t factory) {
        return guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING, guest.parameters, guest.out});
    };
    unsigned presented = 0;
    Fixture guest({}, current, 776, [&](Win32D3d9Frame) { ++presented; return true; });
    configure(guest);
    const auto factory = guest.factory();
    check(create(guest, factory) == not_available && !guest.get(guest.out) && !guest.backend->creations,
          "Lockable flag escaped the backend capability check");
    guest.backend->offer_lock = true;
    guest.put(guest.parameters + 36, 0);
    check(create(guest, factory) == not_available && !guest.get(guest.out), "Attachmentless device claimed a lockable backbuffer");
    guest.put(guest.parameters + 36, 1);
    check(create(guest, factory) == S_OK, "Windowed lockable backbuffer creation failed");
    const auto device = guest.get(guest.out);
    check(guest.method(device, 18, {0, 0, 0, guest.out}) == S_OK, "GetBackBuffer did not expose the lockable image");
    const auto color = guest.get(guest.out);
    const auto lock = [&](std::uint32_t output = Fixture::scratch, std::uint32_t rect = 0, std::uint32_t flags = 0) {
        return guest.method(color, 13, {output, rect, flags});
    };
    const auto unlock = [&] { return guest.method(color, 14, {}); };
    constexpr std::uint32_t canary = 0xa55ac33c;
    for (const auto offset : {0u, 4u, 8u}) {
        guest.put(guest.scratch + offset, canary);
    }
    check(unlock() == invalid_call && lock(0) == bad_pointer && lock(guest.read_only) == bad_pointer &&
              lock(guest.arena) == bad_pointer && lock(guest.scratch, guest.out) == invalid_call &&
              lock(guest.scratch, 0, D3DLOCK_DISCARD) == invalid_call && guest.get(guest.scratch) == canary &&
              guest.get(guest.scratch + 4) == canary && !guest.backend->frame_captures,
          "LockRect accepted an invalid request or wrote to a rejected output");
    guest.backend->capture_result = not_available;
    check(lock() == not_available && guest.get(guest.scratch) == canary && unlock() == invalid_call,
          "Failed lock capture reserved memory or touched the guest output");
    guest.backend->capture_result = S_OK;
    check(lock() == S_OK && guest.get(guest.scratch) == 16 && guest.get(guest.scratch + 8) == canary,
          "LockRect did not write the exact x86 output record");
    const auto bits = guest.get(guest.scratch + 4);
    check(bits == Fixture::arena + 776 - 48 && !guest.get(bits) && lock() == invalid_call &&
              guest.method(device, 17, {0, 0, 0, 0}) == invalid_call && !presented &&
              guest.method(device, 34, {color, 0, color, 0, D3DTEXF_NONE}) == invalid_call,
          "Locked bytes, duplicate lock or conflicting GPU access were not bounded");
    check(guest.method(device, 28, {4, 4, D3DFMT_A8R8G8B8, 0, 0, 0, guest.out, 0}) == out_of_memory && !guest.get(guest.out),
          "COM object allocation overlapped an active lock");

    constexpr std::uint32_t pixel = 0x77214365;
    guest.put(bits, pixel);
    guest.backend->upload_result = not_available;
    check(unlock() == not_available && lock() == invalid_call && guest.get(bits) == pixel,
          "Failed upload did not retain the exact retryable lock");
    guest.backend->upload_result = S_OK;
    check(unlock() == S_OK && unlock() == invalid_call && guest.backend->frame_uploads == 2,
          "UnlockRect did not retry or allowed a second unlock");
    check(lock(guest.scratch, 0, D3DLOCK_READONLY) == S_OK && guest.get(guest.get(guest.scratch + 4)) == pixel &&
              unlock() == S_OK && guest.backend->frame_uploads == 2,
          "Read-only LockRect did not return the uploaded bytes or performed an upload");
    check(lock() == S_OK && guest.method(color, 2, {}) == 0 && guest.backend->frame_uploads == 2 &&
              guest.method(device, 18, {0, 0, 0, guest.out}) == S_OK && guest.get(guest.out) == color &&
              lock() == S_OK && unlock() == S_OK, "Final Release did not discard and reclaim the active lock");
    const auto explicit_color = guest.make_surface(device, D3DFMT_A8R8G8B8);
    check(guest.method(explicit_color, 13, {guest.scratch, 0, 0}) == invalid_call &&
              guest.method(explicit_color, 2, {}) == 0 && guest.method(color, 2, {}) == 0 &&
              guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && !guest.backend->live,
          "Lockable backbuffer changed explicit-surface scope or cleanup");

    Fixture undersized({}, current, 700);
    configure(undersized);
    undersized.backend->offer_lock = true;
    const auto other_factory = undersized.factory();
    check(create(undersized, other_factory) == out_of_memory && !undersized.get(undersized.out) && !undersized.backend->live,
          "Undersized lock arena published a device or retained attachments");
    undersized.put(undersized.parameters + 44, 0);
    check(create(undersized, other_factory) == S_OK && undersized.method(undersized.get(undersized.out), 2, {}) == 0 &&
              undersized.method(other_factory, 2, {}) == 0 && !undersized.backend->live,
          "Failed lockable creation did not roll back the COM arena");
    std::puts("PASS: bounded guest lock block, retained failed upload, read-only lock, retirement and arena rollback");
}

void verify_two_backbuffers() {
    constexpr Win32D3d9DisplayMode current{800, 600, 60, D3DFMT_X8R8G8B8};
    constexpr std::array<std::uint32_t, 14> params{
        4, 3, D3DFMT_A8R8G8B8, 2, 0, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8,
        D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, 0,
    };
    std::vector<std::uint32_t> delivered;
    bool accept = false;
    bool callback_guard = false;
    Fixture* receiver = nullptr;
    std::uint32_t callback_device = 0;
    std::uint32_t callback_color = 0;
    Fixture guest({}, current, 4096, [&](Win32D3d9Frame frame) {
        constexpr auto alternate_stack = Fixture::stack + 0x100;
        constexpr auto alternate_out = Fixture::out + 0x20;
        callback_guard = receiver->method(callback_device, 38, {0, alternate_out}, alternate_stack) == S_OK &&
            receiver->get(alternate_out) == callback_color &&
            receiver->method(callback_color, 2, {}, alternate_stack) == 1 &&
            receiver->method(callback_color, 13, {alternate_out, 0, 0}, alternate_stack) == invalid_call;
        delivered.push_back(x86_abi::read32(frame.bgra));
        return accept;
    });
    receiver = &guest;
    guest.backend->offer_pair = true;
    guest.backend->offer_lock = true;
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + index * 4, params[index]);
    }
    const auto factory = guest.factory();
    const auto create = [&] {
        return guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, D3DCREATE_SOFTWARE_VERTEXPROCESSING, guest.parameters, guest.out});
    };
    guest.put(guest.parameters + 32, 0);
    check(create() == invalid_call && !guest.get(guest.out), "The two-buffer profile accepted fullscreen");
    guest.put(guest.parameters + 32, 1);
    check(create() == S_OK && guest.backend->creations == 4 && guest.backend->pair_clears == 3,
          "Two buffers did not reserve and initialize a third image and one depth surface");
    const auto device = guest.get(guest.out);
    callback_device = device;
    const auto backbuffer = [&](std::uint32_t index) {
        check(guest.method(device, 18, {0, index, D3DBACKBUFFER_TYPE_MONO, guest.out}) == S_OK,
              "GetBackBuffer rejected a valid two-buffer index");
        return guest.get(guest.out);
    };
    const auto first = backbuffer(0);
    const auto second = backbuffer(1);
    callback_color = first;
    guest.put(guest.out, 0xa5a5a5a5);
    check(first != second && guest.method(device, 18, {0, 2, D3DBACKBUFFER_TYPE_MONO, guest.out}) == invalid_call &&
              !guest.get(guest.out) && guest.method(device, 40, {guest.out}) == S_OK,
          "Two-buffer index or out-of-range write did not match native behavior");
    const auto depth = guest.get(guest.out);
    const auto lock = [&](std::uint32_t surface, std::uint32_t flags) {
        check(guest.method(surface, 13, {guest.scratch, 0, flags}) == S_OK && guest.get(guest.scratch) == 16,
              "Two-buffer LockRect produced invalid guest output");
        return guest.get(guest.scratch + 4);
    };
    const auto present = [&] { return guest.method(device, 17, {0, 0, 0, 0}); };
    constexpr std::uint32_t color_a = 0x11223456;
    constexpr std::uint32_t color_b = 0x66778899;
    const auto bits_a = lock(first, 0);
    const auto bits_b = lock(second, 0);
    check(bits_b == bits_a - 48 && present() == invalid_call && delivered.empty(),
          "Two simultaneous locks overlapped or allowed a Present");
    guest.put(bits_a, color_a);
    guest.put(bits_b, color_b);
    check(guest.method(first, 14, {}) == S_OK && present() == invalid_call && delivered.empty(),
          "Lock on second buffer failed to block Present");
    const auto upper = lock(first, D3DLOCK_READONLY);
    check(upper == bits_a && guest.get(upper) == color_a && guest.get(bits_b) == color_b &&
              guest.method(first, 14, {}) == S_OK && guest.method(second, 14, {}) == S_OK,
          "A freed upper lock span did not remain reusable without touching the lower span");
    const auto read = [&](std::uint32_t surface) {
        const auto value = guest.get(lock(surface, D3DLOCK_READONLY));
        check(guest.method(surface, 14, {}) == S_OK, "Read-only lock failed to release");
        return value;
    };
    guest.backend->capture_result = not_available;
    check(present() == not_available && delivered.empty(), "Failed dual capture reached the sink");
    guest.backend->capture_result = S_OK;
    constexpr auto device_lost = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    check(present() == device_lost && callback_guard && delivered == std::vector{color_a} &&
              read(first) == color_a && read(second) == color_b,
          "Rejected sink advanced the queue or permitted a lock while delivering");
    delivered.clear();
    accept = true;
    for (const auto& expected : std::array{std::array{color_b, 0u}, std::array{0u, color_a}, std::array{color_a, color_b}}) {
        check(present() == S_OK && callback_guard && read(first) == expected[0] && read(second) == expected[1] &&
                  backbuffer(0) == first && backbuffer(1) == second && guest.method(first, 2, {}) == 1 &&
                  guest.method(second, 2, {}) == 1 && guest.method(device, 40, {guest.out}) == S_OK &&
                  guest.get(guest.out) == depth && guest.method(depth, 2, {}) == 1,
              "Accepted Present lost native rotation, stable wrappers, or auto-depth identity");
    }
    check(delivered == std::vector{color_a, color_b, 0u}, "Two-buffer sink received an incorrect discard sequence");
    for (const auto object : {first, second, depth, device, factory}) {
        check(guest.method(object, 2, {}) == 0, "Two-buffer profile retained a guest COM reference");
    }
    check(!guest.backend->live, "Two-buffer device leaked its private spare or attachments");
    std::puts("PASS: stable two-buffer COM wrappers, exclusive lock spans, transactional three-image discard queue");
}

void verify_headless_fullscreen() {
    constexpr Win32D3d9DisplayMode mode{4, 3, 60, D3DFMT_X8R8G8B8};
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 75, D3DFMT_X8R8G8B8};
    constexpr std::uint32_t guest_window = 0x10073;
    const Win32D3d9HeadlessFullscreen profile{mode, guest_window};
    check(Win32D3d9::headless_fullscreen_mode_fits(mode, 864) &&
              !Win32D3d9::headless_fullscreen_mode_fits(mode, 863) &&
              !Win32D3d9::headless_fullscreen_mode_fits({4, 3, 0, mode.format}, 4096) &&
              !Win32D3d9::headless_fullscreen_mode_fits({4, 3, 60, D3DFMT_A8R8G8B8}, 4096) &&
              !Win32D3d9::headless_fullscreen_mode_fits({UINT32_MAX, UINT32_MAX, 60, mode.format}, UINT32_MAX),
          "Fullscreen mode preflight lost its exact dual-buffer, X8, refresh or image-size bound");
    const auto sink = [](Win32D3d9Frame) { return true; };
    const auto rejects_profile = [&](std::vector<Win32D3d9DisplayMode> modes, std::uint32_t capacity,
                                     Win32D3d9FrameSink frame_sink, Win32D3d9HeadlessFullscreen config) {
        try {
            Fixture unusable(std::move(modes), desktop, capacity, std::move(frame_sink), config);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    check(rejects_profile({desktop}, 4096, sink, profile) && rejects_profile({mode}, 4096, {}, profile) &&
              rejects_profile({mode}, 4096, sink, {mode, 0}) && rejects_profile({mode}, 860, sink, profile),
          "Headless fullscreen accepted an unadvertised mode, missing sink or window, or undersized arena");
    check(rejects_profile({mode}, 4096, sink,
                          {mode, guest_window, {}, [](std::uint32_t) { return true; }}),
          "Headless fullscreen allowed competing fixed and dynamic window policies");
    auto exhausted_scheduler = std::make_shared<ProbeRefreshScheduler>();
    exhausted_scheduler->time = std::chrono::nanoseconds::max();
    check(rejects_profile({mode}, 4096, sink, {mode, guest_window, exhausted_scheduler}),
          "Headless fullscreen scheduler accepted a deadline arithmetic overflow");
    std::vector<Win32D3d9Frame> received;
    Fixture guest({desktop, mode}, desktop, 4096, [&](Win32D3d9Frame frame) {
        received.push_back(std::move(frame));
        return true;
    }, profile);
    const auto factory = guest.factory();
    const auto check_type = [&](std::uint32_t color) {
        return guest.method(factory, 9, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, color, 0});
    };
    const auto caps = [&] {
        check(guest.method(factory, 14, {0, D3DDEVTYPE_HAL, guest.identifier}) == S_OK, "Fullscreen caps failed");
        return guest.get(guest.identifier + offsetof(D3DCAPS9, PresentationIntervals));
    };
    check(check_type(D3DFMT_X8R8G8B8) == not_available && caps() == 0,
          "Headless opt-in claimed unavailable backend capabilities");
    guest.backend->offer_pair = true;
    guest.backend->offer_opaque_pair = true;
    guest.backend->offer_lock = true;
    check(check_type(D3DFMT_X8R8G8B8) == S_OK && check_type(D3DFMT_A8R8G8B8) == not_available &&
              caps() == D3DPRESENT_INTERVAL_IMMEDIATE,
          "Headless capability query did not limit itself to the immediate X8 tuple");
    guest.put(guest.scratch, 0xcccccccc);
    check(guest.method(factory, 11, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, 2, guest.scratch}) == not_available &&
              guest.get(guest.scratch) == 0xcccccccc &&
              guest.method(factory, 11, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, 0, guest.scratch}) == S_OK &&
              guest.get(guest.scratch) == 1 &&
              guest.method(factory, 12, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_D24S8}) == S_OK &&
              guest.method(factory, 10, {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE,
                                         D3DFMT_X8R8G8B8}) == not_available,
          "Headless fullscreen claimed MSAA or a standalone X8 render target");

    const std::array<std::uint32_t, 14> params{
        mode.width, mode.height, mode.format, 2, 0, 0, D3DSWAPEFFECT_DISCARD, profile.guest_window, 0, 1, D3DFMT_D24S8,
        D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, D3DPRESENT_INTERVAL_IMMEDIATE,
    };
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + index * 4, params[index]);
    }
    const auto create = [&](std::uint32_t focus) {
        return guest.method(factory, 16, {0, D3DDEVTYPE_HAL, focus, multithreaded_software, guest.parameters, guest.out});
    };
    check(create(0) == invalid_call && !guest.get(guest.out), "Headless CreateDevice used an unapproved focus window");
    static constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 7> rejected{{
        {0, 5}, {12, 1}, {28, guest_window + 1}, {36, 0}, {44, 0}, {48, 61}, {52, D3DPRESENT_INTERVAL_ONE},
    }};
    for (const auto& [offset, value] : rejected) {
        guest.put(guest.parameters + offset, value);
        check(create(profile.guest_window) == invalid_call && !guest.get(guest.out) && !guest.backend->creations,
              "Headless CreateDevice accepted an unsupported mode, window, timing or resource parameter");
        guest.put(guest.parameters + offset, params[offset / 4]);
    }
    guest.backend->offer_depth_only_pair = true;
    for (const auto depth : {D3DFMT_D16, D3DFMT_D24X8}) {
        guest.put(guest.parameters + 40, depth);
        check(create(profile.guest_window) == not_available && !guest.get(guest.out) && !guest.backend->creations,
              "Headless fullscreen accepted a windowed depth-only profile");
    }
    guest.put(guest.parameters + 40, params[10]);
    const auto verify_device = [&] {
        check(create(profile.guest_window) == S_OK && guest.get(guest.out), "Valid headless fullscreen creation failed");
        const auto device = guest.get(guest.out);
        check(guest.method(device, 17, {0, 0, 0, 0}) == S_OK && guest.method(device, 2, {}) == 0 && !guest.backend->live,
              "Headless fullscreen did not deliver an owned frame and release its backing images");
    };
    verify_device();
    guest.put(guest.parameters + 48, mode.refresh_rate);
    verify_device();
    check(guest.method(factory, 8, {0, guest.scratch}) == S_OK && guest.get(guest.scratch) == desktop.width &&
              guest.get(guest.scratch + 4) == desktop.height && guest.get(guest.scratch + 8) == desktop.refresh_rate &&
              guest.get(guest.scratch + 12) == desktop.format && received.size() == 2 &&
              received.front().guest_format == mode.format && guest.method(factory, 2, {}) == 0,
          "Virtual fullscreen mode changed the host adapter snapshot or frame metadata");
    std::puts("PASS: exact opt-in headless fullscreen mode, immediate-only capabilities, checked requests and teardown");
}

void verify_virtual_gamma_ramp() {
    constexpr Win32D3d9DisplayMode mode{4, 3, 60, D3DFMT_X8R8G8B8};
    constexpr std::uint32_t window = 0x10173;
    constexpr std::uint32_t eax = 0x8badf00d;
    constexpr std::uint32_t canary = 0xcc66aa22;
    constexpr auto ramp_bytes = static_cast<std::uint32_t>(sizeof(D3DGAMMARAMP));
    constexpr auto address = Fixture::gamma;
    constexpr auto caps2 = Fixture::identifier + offsetof(D3DCAPS9, Caps2);
    std::vector<Win32D3d9Frame> frames;
    Fixture guest({mode}, mode, 4096, [&](Win32D3d9Frame frame) {
        frames.push_back(std::move(frame));
        return frames.size() > 1;
    }, Win32D3d9HeadlessFullscreen{mode, window});
    guest.backend->offer_pair = true;
    guest.backend->offer_opaque_pair = true;
    guest.backend->offer_lock = true;
    const auto factory = guest.factory();
    check(guest.method(factory, 14, {0, D3DDEVTYPE_HAL, guest.identifier}) == S_OK &&
              guest.get(caps2) == D3DCAPS2_FULLSCREENGAMMA,
          "Virtual-fullscreen gamma advertised the wrong capabilities");
    const std::array<std::uint32_t, 14> parameters{
        mode.width, mode.height, mode.format, 2, 0, 0, D3DSWAPEFFECT_DISCARD, window, 0, 1, D3DFMT_D24S8,
        D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, D3DPRESENT_INTERVAL_IMMEDIATE,
    };
    for (std::uint32_t index = 0; index < parameters.size(); ++index) {
        guest.put(guest.parameters + index * 4, parameters[index]);
    }
    const auto create = [&] {
        check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, window, multithreaded_software, guest.parameters,
                                        guest.out}) == S_OK, "Gamma fixture could not create its virtual device");
        return guest.get(guest.out);
    };
    auto device = create();
    const auto set = [&](std::uint32_t chain, std::uint32_t flags, std::uint32_t input) {
        check(guest.method(device, 21, {chain, flags, input}, guest.stack, eax) == eax,
              "SetGammaRamp changed the caller's EAX despite its void ABI");
    };
    const auto get = [&](std::uint32_t chain, std::uint32_t output) {
        check(guest.method(device, 22, {chain, output}, guest.stack, eax) == eax,
              "GetGammaRamp changed the caller's EAX despite its void ABI");
    };
    const auto store_ramp = [&](const D3DGAMMARAMP& ramp) {
        const auto bytes = std::as_bytes(std::span(&ramp, 1));
        for (std::uint32_t index = 0; index < ramp_bytes; index += 4) {
            guest.put(address + index, x86_abi::read32(bytes, index));
        }
    };
    const auto check_ramp = [&](const D3DGAMMARAMP& expected) {
        const auto bytes = std::as_bytes(std::span(&expected, 1));
        for (std::uint32_t index = 0; index < ramp_bytes; index += 4) {
            check(guest.get(address + index) == x86_abi::read32(bytes, index), "The guest gamma ramp bytes differ");
        }
        check(guest.get(address - 4) == canary && guest.get(address + ramp_bytes) == canary,
              "Gamma ramp wrote beyond its checked guest record");
    };
    D3DGAMMARAMP identity{}, authored{};
    for (std::uint32_t index = 0; index < 256; ++index) {
        identity.red[index] = identity.green[index] = identity.blue[index] = static_cast<WORD>(257 * index);
        authored.red[index] = static_cast<WORD>(((255 - index) << 8) | 0xf3);
        authored.green[index] = static_cast<WORD>((((index + 37) & 0xff) << 8) | 0xa5);
        authored.blue[index] = static_cast<WORD>(((index / 2) << 8) | 0xb6);
    }
    guest.put(address - 4, canary);
    guest.put(address + ramp_bytes, canary);
    get(0, address);
    check_ramp(identity);
    store_ramp(authored);
    set(0, D3DSGR_CALIBRATE, address);
    store_ramp(identity); // Overwrite the supplied memory to prove Set copied the complete raw ramp.
    set(1, D3DSGR_NO_CALIBRATION, address);
    set(0, 2, address);
    set(0, D3DSGR_NO_CALIBRATION, 0);
    set(0, D3DSGR_NO_CALIBRATION, address + ramp_bytes - 4);
    set(0, D3DSGR_NO_CALIBRATION, UINT32_MAX - 3);
    get(1, address);
    get(0, address + ramp_bytes - 4);
    get(0, Fixture::read_only);
    get(0, UINT32_MAX - 3);
    get(0, 0);
    check_ramp(identity);
    const auto vtable = guest.get(device);
    get(0, device);
    check(guest.get(device) == vtable, "GetGammaRamp wrote into the graphics object arena");
    get(0, address);
    check_ramp(authored);

    const auto raw_pixel = [](std::uint32_t index) {
        return (0x91u + index) << 24 | (17u + index) << 16 | (33u + 2 * index) << 8 | (51u + 3 * index);
    };
    const auto check_frame = [&](const Win32D3d9Frame& frame, bool corrected) {
        check(frame.width == mode.width && frame.height == mode.height && frame.guest_format == mode.format,
              "Gamma Present changed frame metadata");
        for (std::uint32_t index = 0; index < mode.width * mode.height; ++index) {
            const auto expected = corrected
                ? (0x91u + index) << 24 | (238u - index) << 16 | (70u + 2 * index) << 8 | ((51u + 3 * index) / 2)
                : raw_pixel(index);
            check(x86_abi::read32(frame.bgra, index * 4) == expected,
                  "Virtual Present changed the wrong channel, alpha, or gamma application count");
        }
    };
    check(guest.method(device, 18, {0, 0, 0, guest.out}) == S_OK, "Gamma fixture could not acquire its backbuffer");
    const auto backbuffer = guest.get(guest.out);
    const auto lock = [&](std::uint32_t flags) {
        check(guest.method(backbuffer, 13, {guest.scratch, 0, flags}) == S_OK, "Gamma fixture backbuffer lock failed");
        return guest.get(guest.scratch + 4);
    };
    const auto seed = [&] {
        const auto pixels = lock(0);
        for (std::uint32_t index = 0; index < mode.width * mode.height; ++index) {
            guest.put(pixels + index * 4, raw_pixel(index));
        }
        check(guest.method(backbuffer, 14, {}) == S_OK, "Gamma fixture could not upload its raw pixels");
    };
    const auto present = [&] { return guest.method(device, 17, {0, 0, 0, 0}); };
    seed();
    check(present() == static_cast<std::uint32_t>(D3DERR_DEVICELOST) && frames.size() == 1,
          "Rejected gamma frame did not use virtual Present rollback");
    check_frame(frames.front(), true);
    const auto pixels = lock(D3DLOCK_READONLY);
    for (std::uint32_t index = 0; index < mode.width * mode.height; ++index) {
        check(guest.get(pixels + index * 4) == raw_pixel(index), "Gamma Present modified the guest backbuffer");
    }
    check(guest.method(backbuffer, 14, {}) == S_OK && present() == S_OK && frames.size() == 2,
          "Repeated gamma Present did not capture the original backing again");
    check_frame(frames.back(), true);
    store_ramp(identity);
    set(0, D3DSGR_NO_CALIBRATION, address);
    seed();
    check(present() == S_OK && frames.size() == 3, "Restoring the identity gamma ramp failed");
    check_frame(frames.back(), false);
    store_ramp(authored);
    set(0, D3DSGR_NO_CALIBRATION, address);
    check(guest.method(backbuffer, 2, {}) == 0 && guest.method(device, 2, {}) == 0 && !guest.backend->live,
          "Gamma fixture leaked virtual presentation resources");
    device = create();
    get(0, address);
    check_ramp(identity);
    check(guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && !guest.backend->live,
          "Gamma state survived releasing the virtual device");

    Fixture windowed;
    const auto windowed_factory = windowed.factory();
    const auto windowed_device = windowed.device(windowed_factory);
    windowed.put(address, canary);
    check(windowed.method(windowed_device, 7, {Fixture::identifier}) == S_OK && windowed.get(caps2) == 0 &&
              windowed.method(windowed_device, 21, {0, D3DSGR_CALIBRATE, address}, windowed.stack, eax) == eax &&
              windowed.method(windowed_device, 22, {0, address}, windowed.stack, eax) == eax &&
              windowed.get(address) == canary,
          "Windowed presentation exposed virtual fullscreen gamma state");
    check(windowed.method(windowed_device, 2, {}) == 0 && windowed.method(windowed_factory, 2, {}) == 0,
          "Windowed gamma no-op leaked a guest object");
    std::puts("PASS: virtual fullscreen gamma raw words, void stdcall, checked memory, RGB mapping and raw backbuffer");
}

void verify_live_fullscreen_window() {
    constexpr Win32D3d9DisplayMode mode{4, 3, 60, D3DFMT_X8R8G8B8};
    constexpr std::uint32_t window = 0x10234;
    constexpr std::uint32_t replacement = 0x10345;
    constexpr auto period = std::chrono::nanoseconds{16'666'667};
    auto scheduler = std::make_shared<ProbeRefreshScheduler>();
    std::uint32_t live_window{};
    bool validator_failed{};
    std::vector<std::uint32_t> checked;
    std::vector<std::uint32_t> delivered;
    Fixture guest({mode}, mode, 4096, [&](Win32D3d9Frame frame) {
        delivered.push_back(x86_abi::read32(frame.bgra));
        return true;
    }, Win32D3d9HeadlessFullscreen{.mode = mode, .scheduler = scheduler,
        .guest_window_is_live = [&](std::uint32_t token) {
            checked.push_back(token);
            if (validator_failed) {
                throw std::runtime_error("Authored validator failure");
            }
            return token == live_window;
        }});
    guest.backend->offer_pair = true;
    guest.backend->offer_opaque_pair = true;
    guest.backend->offer_lock = true;
    const auto factory = guest.factory();
    constexpr std::array<std::uint32_t, 14> params{
        mode.width, mode.height, mode.format, 2, 0, 0, D3DSWAPEFFECT_DISCARD, window, 0, 1, D3DFMT_D24S8,
        D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, D3DPRESENT_INTERVAL_ONE,
    };
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + index * 4, params[index]);
    }
    const auto create = [&](std::uint32_t focus) {
        return guest.method(factory, 16, {0, D3DDEVTYPE_HAL, focus, multithreaded_software, guest.parameters, guest.out});
    };
    check(create(0) == invalid_call && create(replacement) == invalid_call && checked.empty(),
          "Zero or mismatched fullscreen HWNDs reached the validator");
    check(create(window) == invalid_call && !guest.get(guest.out) && !guest.backend->creations,
          "An arbitrary matching HWND allocated attachments");
    live_window = window;
    validator_failed = true;
    check(create(window) == invalid_call && !guest.get(guest.out) && !guest.backend->creations,
          "A throwing HWND validator allocated attachments");
    validator_failed = false;
    check(create(window) == S_OK && guest.get(guest.out), "A newly registered guest HWND was rejected");
    const auto device = guest.get(guest.out);
    const auto present = [&] { return guest.method(device, 17, {0, 0, 0, 0}); };
    const auto cooperative_level = [&] { return guest.method(device, 3, {}); };
    constexpr auto device_lost = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    check(cooperative_level() == S_OK, "A live virtual fullscreen device reported lost");
    check(guest.method(device, 18, {0, 0, 0, guest.out}) == S_OK, "Could not obtain a live-window backbuffer");
    const auto color = guest.get(guest.out);
    check(guest.method(color, 13, {guest.scratch, 0, 0}) == S_OK, "Could not lock the current backbuffer");
    constexpr std::uint32_t pixel = 0xff112233;
    guest.put(guest.get(guest.scratch + 4), pixel);
    check(guest.method(color, 14, {}) == S_OK && guest.method(color, 2, {}) == 0,
          "Could not upload the test window frame");
    const auto captures = guest.backend->frame_captures;
    live_window = replacement;
    check(cooperative_level() == device_lost && present() == invalid_call,
          "An unrelated live HWND authorized the device's revoked window");
    live_window = window;
    validator_failed = true;
    check(cooperative_level() == device_lost && present() == invalid_call &&
              guest.backend->frame_captures == captures && delivered.empty() &&
              scheduler->waits.empty(),
          "A revoked or throwing validator allowed capture, pacing or delivery");
    validator_failed = false;
    check(cooperative_level() == S_OK && present() == S_OK && delivered == std::vector{pixel} &&
              scheduler->waits == std::vector{period} && checked == std::vector(10u, window),
          "Retry after validator rejection lost the original HWND, backbuffer or refresh deadline");
    check(guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && !guest.backend->live,
          "Live fullscreen device teardown leaked attachments");
    std::puts("PASS: fullscreen HWND liveness controls cooperative status and preserves delivery and cadence");
}

void verify_virtual_refresh() {
    using Nanoseconds = std::chrono::nanoseconds;
    constexpr Win32D3d9DisplayMode mode{4, 3, 60, D3DFMT_X8R8G8B8};
    constexpr std::uint32_t guest_window = 0x10123;
    constexpr auto start = Nanoseconds{100};
    constexpr auto period = Nanoseconds{16'666'667};
    constexpr auto first_deadline = start + period;
    constexpr auto sink_work = Nanoseconds{11};
    auto scheduler = std::make_shared<ProbeRefreshScheduler>();
    scheduler->time = start;
    std::vector<std::uint32_t> offered;
    std::vector<Nanoseconds> accepted;
    bool accept = false;
    bool throw_from_sink = false;
    Fixture guest({mode}, mode, 4096, [&](Win32D3d9Frame frame) {
        offered.push_back(x86_abi::read32(frame.bgra));
        if (throw_from_sink) {
            throw std::runtime_error("Authored consumer failure");
        }
        if (accept) {
            scheduler->time += sink_work;
            accepted.push_back(scheduler->time);
        }
        return accept;
    }, Win32D3d9HeadlessFullscreen{mode, guest_window, scheduler});
    guest.backend->offer_pair = true;
    guest.backend->offer_opaque_pair = true;
    guest.backend->offer_lock = true;
    const auto factory = guest.factory();
    check(guest.method(factory, 14, {0, D3DDEVTYPE_HAL, guest.identifier}) == S_OK &&
              guest.get(guest.identifier + offsetof(D3DCAPS9, PresentationIntervals)) ==
                  (D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE),
          "The virtual scheduler did not enable exactly the proven intervals");
    constexpr std::array<std::uint32_t, 14> params{
        mode.width, mode.height, mode.format, 2, 0, 0, D3DSWAPEFFECT_DISCARD, guest_window, 0, 1, D3DFMT_D24S8,
        D3DPRESENTFLAG_LOCKABLE_BACKBUFFER, 0, D3DPRESENT_INTERVAL_ONE,
    };
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + index * 4, params[index]);
    }
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, guest_window, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Headless CreateDevice rejected interval ONE with a configured scheduler");
    const auto device = guest.get(guest.out);
    const auto get_buffer = [&](std::uint32_t index) {
        check(guest.method(device, 18, {0, index, 0, guest.out}) == S_OK, "Timed device lost a backbuffer");
        return guest.get(guest.out);
    };
    const auto first = get_buffer(0);
    const auto second = get_buffer(1);
    constexpr std::array<std::uint32_t, 2> colors{0x11223344, 0x55667788};
    for (const auto surface : {first, second}) {
        check(guest.method(surface, 13, {guest.scratch, 0, 0}) == S_OK, "Timed buffer could not lock for writing");
        guest.put(guest.get(guest.scratch + 4), colors[surface == first ? 0 : 1]);
        check(guest.method(surface, 14, {}) == S_OK, "Timed buffer could not upload its test pixel");
    }
    bool protected_wait = false;
    scheduler->on_wait = [&] {
        constexpr auto alternate_stack = Fixture::stack + 0x100;
        constexpr auto alternate_out = Fixture::out + 0x20;
        protected_wait = guest.method(device, 38, {0, alternate_out}, alternate_stack) == S_OK &&
            guest.get(alternate_out) == first && guest.method(first, 2, {}, alternate_stack) == 1 &&
            guest.method(second, 13, {alternate_out, 0, 0}, alternate_stack) == invalid_call &&
            guest.method(device, 17, {0, 0, 0, 0}, alternate_stack) == invalid_call;
    };
    constexpr auto device_lost = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    const auto present = [&] { return guest.method(device, 17, {0, 0, 0, 0}); };
    guest.backend->capture_result = not_available;
    check(present() == not_available && scheduler->waits.empty(), "Failed capture consumed a virtual refresh deadline");
    guest.backend->capture_result = S_OK;
    scheduler->short_wait = true;
    check(present() == device_lost && scheduler->waits == std::vector{first_deadline} && offered.empty() && protected_wait,
          "Short scheduler wait delivered a frame or lost in-flight ownership");
    scheduler->short_wait = false;
    scheduler->refuse = true;
    check(present() == device_lost && scheduler->waits == std::vector{first_deadline, first_deadline} && offered.empty(),
          "A rejected virtual refresh consumed the same frame's retry deadline");
    scheduler->refuse = false;
    check(present() == device_lost && offered == std::vector{colors[0]} && scheduler->waits.size() == 3 &&
              scheduler->waits.back() == first_deadline,
          "A sink rejection changed the captured image or first virtual deadline");
    throw_from_sink = true;
    check(present() == device_lost && offered == std::vector{colors[0], colors[0]} && scheduler->waits.size() == 3,
          "A throwing sink consumed an image or virtual refresh");
    throw_from_sink = false;
    accept = true;
    check(present() == S_OK && offered.size() == 3 && offered.back() == colors[0] && accepted.size() == 1 &&
              accepted.back() == first_deadline + sink_work,
          "Failed delivery moved the queued image or successful retry missed the same virtual refresh");
    scheduler->time += 10 * period;
    const auto resumed = scheduler->time + sink_work;
    check(present() == S_OK && offered.size() == 4 && offered.back() == colors[1] && accepted.size() == 2 &&
              accepted.back() == resumed && scheduler->waits.size() == 3,
          "Present after a long pause waited for or skipped the wrong image");
    check(present() == S_OK && offered.size() == 5 && offered.back() == 0 && accepted.size() == 3 &&
              accepted.back() == resumed + period + sink_work &&
              scheduler->waits.size() == 4 && scheduler->waits.back() == resumed + period && protected_wait,
          "Virtual refresh did not rebase on accepted output completion after a pause");
    for (const auto object : {first, second, device, factory}) {
        check(guest.method(object, 2, {}) == 0, "Timed virtual fullscreen leaked an object");
    }
    scheduler->on_wait = {};
    check(!guest.backend->live, "Timed virtual fullscreen leaked a surface");
    std::puts("PASS: interval ONE gates real frame delivery, rolls back short waits and sink failures, and rebases after pauses");
}

void verify_vertex_declaration() {
    constexpr auto input = Fixture::parameters + 64;
    constexpr auto result = Fixture::scratch;
    constexpr std::array<D3DVERTEXELEMENT9, 3> elements{{
        {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
        {0, 12, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
        D3DDECL_END(),
    }};
    Fixture guest;
    const auto factory = guest.factory();
    const auto device = guest.device(factory);
    const auto words = std::bit_cast<std::array<std::uint32_t, 6>>(elements);
    for (std::uint32_t index = 0; index < words.size(); ++index) {
        guest.put(input + 4 * index, words[index]);
    }
    const auto matches = [&] {
        for (std::uint32_t index = 0; index < words.size(); ++index) {
            if (guest.get(result + 4 * index) != words[index]) {
                return false;
            }
        }
        return true;
    };
    const auto bound = [&] {
        check(guest.method(device, 88, {guest.out}) == S_OK, "GetVertexDeclaration failed");
        return guest.get(guest.out);
    };
    check(bound() == 0 && guest.method(device, 86, {0, guest.out}) == invalid_call &&
              guest.method(device, 86, {input, guest.out}) == S_OK, "CreateVertexDeclaration rejected valid elements");
    const auto declaration = guest.get(guest.out);
    guest.put(result + sizeof(elements), 0xa5a5a5a5);
    check(guest.method(declaration, 4, {0, guest.out}) == S_OK && guest.get(guest.out) == elements.size() &&
              guest.method(declaration, 4, {result, guest.out}) == S_OK &&
              matches() &&
              guest.get(result + sizeof(elements)) == 0xa5a5a5a5, "GetDeclaration changed the elements or their count");
    check(guest.method(device, 87, {device}) == invalid_call && guest.method(device, 87, {declaration}) == S_OK &&
              guest.method(declaration, 2, {}) == 0 && bound() == declaration && guest.method(declaration, 2, {}) == 0 &&
              guest.method(device, 87, {0}) == S_OK && bound() == 0 &&
              guest.method(declaration, 4, {0, guest.out}) == invalid_call,
          "A bound declaration did not outlive its last guest reference, or survived the unbind");
    guest.put(input, 0x00020000); // A misaligned offset in the first element.
    check(guest.method(device, 86, {input, guest.out}) == invalid_call, "CreateVertexDeclaration accepted a bad offset");

    for (const auto create : {91u, 106u}) {
        guest.put(result, 0xffff0101);
        guest.put(guest.out, 1);
        check(guest.method(device, create, {result, guest.out}) == invalid_call && guest.get(guest.out) == 0 &&
                  guest.method(device, create + 1, {0}) == S_OK &&
                  guest.method(device, create + 1, {device}) == invalid_call &&
                  guest.method(device, create + 2, {guest.out}) == S_OK && guest.get(guest.out) == 0,
              "A shader-free device created a program or lost its null binding");
    }
    check(guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0, "Declaration calls leaked a device pin");
    std::puts("PASS: D3D9 vertex declaration storage, binding and shader refusal under shader-free caps");
}

void verify_vertex_stream() {
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, D3DFMT_X8R8G8B8};
    const std::array<std::uint32_t, 14> params{
        4, 4, D3DFMT_A8R8G8B8, 1, 0, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8, 0, 0, 0,
    };
    auto backend = std::make_shared<DrawProbeBackend>();
    backend->offer_pair = true;
    Fixture guest(desktop, backend);
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + 4 * index, params[index]);
    }
    const auto factory = guest.factory();
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Vertex stream fixture could not create a windowed attachment pair");
    const auto device = guest.get(guest.out);
    constexpr std::uint32_t fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
    constexpr std::uint32_t offset = 3;
    constexpr std::uint32_t stride = 25;
    constexpr std::uint32_t vertex_bytes = 20;
    constexpr auto size = offset + 3 * stride + vertex_bytes;
    const auto create = [&](std::uint32_t length, std::uint32_t usage = 0, std::uint32_t pool = D3DPOOL_MANAGED) {
        return guest.method(device, 26, {length, usage, fvf, pool, guest.out, 0});
    };
    const auto get_stream = [&] {
        check(guest.method(device, 101, {0, guest.out, guest.out + 4, guest.out + 8}) == S_OK,
              "GetStreamSource failed");
        return std::array{guest.get(guest.out), guest.get(guest.out + 4), guest.get(guest.out + 8)};
    };
    const auto draw = [&](std::uint32_t first = 1, std::uint32_t count = 1) {
        return guest.method(device, 81, {D3DPT_TRIANGLELIST, first, count});
    };
    check(get_stream() == std::array{0u, 0u, 0u} && create(0) == invalid_call && !guest.get(guest.out) &&
              create(size, D3DUSAGE_DYNAMIC, D3DPOOL_DEFAULT) == invalid_call &&
              create(size, 0, D3DPOOL_SYSTEMMEM) == invalid_call &&
              create(UINT32_MAX) == static_cast<std::uint32_t>(E_OUTOFMEMORY) && create(size) == S_OK,
          "CreateVertexBuffer accepted an unsupported allocation or changed initial state");
    const auto buffer = guest.get(guest.out);
    guest.guid(guest.scratch, IID_IDirect3DResource9);
    check(guest.method(buffer, 0, {guest.scratch, guest.out}) == S_OK && guest.get(guest.out) == buffer &&
              guest.method(buffer, 2, {}) == 1 && guest.method(buffer, 3, {guest.out}) == S_OK &&
              guest.get(guest.out) == device && guest.method(device, 2, {}) == 2 &&
              guest.method(buffer, 10, {}) == D3DRTYPE_VERTEXBUFFER && guest.method(buffer, 13, {guest.out}) == S_OK,
          "Vertex buffer identity, type, or device pin changed");
    const std::array<std::uint32_t, 6> description{D3DFMT_VERTEXDATA, D3DRTYPE_VERTEXBUFFER, 0, D3DPOOL_MANAGED, size, fvf};
    for (std::uint32_t index = 0; index < description.size(); ++index) {
        check(guest.get(guest.out + 4 * index) == description[index], "Vertex buffer guest descriptor changed");
    }
    const auto bind = [&](std::uint32_t address, std::uint32_t start, std::uint32_t pitch) {
        return guest.method(device, 100, {0, address, start, pitch});
    };
    check(guest.method(device, 100, {1, buffer, offset, stride}) == invalid_call &&
              bind(device, offset, stride) == invalid_call && bind(buffer, offset, stride) == S_OK &&
              get_stream() == std::array{buffer, offset, stride} && guest.method(buffer, 2, {}) == 1 &&
              guest.method(device, 101, {0, guest.out, guest.out + 4, guest.read_only}) == bad_pointer,
          "Stream binding accepted a different interface or lost its reference");
    check(draw() == invalid_call && guest.method(device, 41, {}) == S_OK &&
              guest.method(device, 89, {fvf}) == S_OK,
          "DrawPrimitive accepted a stream outside BeginScene");
    check(guest.method(buffer, 11, {offset, UINT32_MAX, guest.out, 0}) == invalid_call &&
              guest.method(buffer, 11, {offset, 0, guest.arena, 0}) == bad_pointer &&
              guest.method(buffer, 11, {offset, 0, guest.out, 0}) == S_OK,
          "Vertex buffer lock accepted a wrapping range or failed to stage the rest of the buffer");
    const auto lock = guest.get(guest.out);
    check(guest.method(buffer, 11, {0, 4, guest.out, 0}) == invalid_call && draw() == invalid_call && !backend->draws,
          "A locked stream drew or permitted a nested lock");
    constexpr std::array<std::uint32_t, 3> colors{0x11223344, 0x55667788, 0xaabbccdd};
    for (std::uint32_t index = 0; index < colors.size(); ++index) {
        const auto address = lock + (index + 1) * stride;
        const auto fill = [&](std::uint32_t destination) {
            guest.put(destination, std::bit_cast<std::uint32_t>(index == 1 ? 3.0f : 0.0f));
            guest.put(destination + 4, std::bit_cast<std::uint32_t>(index == 2 ? 3.0f : 0.0f));
            guest.put(destination + 8, std::bit_cast<std::uint32_t>(0.5f));
            guest.put(destination + 12, std::bit_cast<std::uint32_t>(1.0f));
            guest.put(destination + 16, colors[index]);
        };
        fill(address);
        fill(guest.scratch + index * vertex_bytes);
    }
    check(guest.method(buffer, 12, {}) == S_OK && guest.method(buffer, 12, {}) == invalid_call &&
              guest.method(buffer, 11, {offset + stride + 16, 4, guest.out, D3DLOCK_READONLY}) == S_OK,
          "Vertex buffer lock lifecycle or read-only subrange failed");
    const auto read_only_lock = guest.get(guest.out);
    check(guest.get(read_only_lock) == colors.front(), "Vertex buffer subrange returned the wrong bytes");
    guest.put(read_only_lock, 0);
    check(guest.method(buffer, 12, {}) == S_OK && draw(2) == invalid_call && draw(UINT32_MAX) == invalid_call &&
              draw(1, UINT32_MAX) == invalid_call && !backend->draws &&
              bind(buffer, offset, 0) == S_OK && draw() == invalid_call && bind(buffer, offset, stride) == S_OK &&
              guest.method(buffer, 2, {}) == 0 && get_stream() == std::array{buffer, offset, stride} &&
              guest.method(buffer, 2, {}) == 0 && draw() == S_OK && backend->draws == 1,
          "Buffered draw lost retained storage or accepted an out-of-range vertex");
    for (std::size_t index = 0; index < colors.size(); ++index) {
        const auto& vertex = backend->last_vertices.at(index);
        check(vertex.diffuse == colors[index] && vertex.x == (index == 1 ? 3.0f : 0.0f) &&
                  vertex.y == (index == 2 ? 3.0f : 0.0f) && vertex.z == 0.5f && vertex.rhw == 1.0f,
              "Stream decoding ignored offset, start vertex, stride padding or read-only lock semantics");
    }
    check(guest.method(device, 83, {D3DPT_TRIANGLELIST, 1, guest.scratch, vertex_bytes}) == S_OK &&
              backend->draws == 2 && get_stream() == std::array{0u, 0u, 0u} && draw() == invalid_call &&
              guest.method(buffer, 1, {}) == 0 && create(size, D3DUSAGE_WRITEONLY, D3DPOOL_DEFAULT) == S_OK &&
              guest.get(guest.out) == buffer,
          "DrawPrimitiveUP retained stream zero or retired storage could not be reused");
    check(guest.method(buffer, 11, {0, 4, guest.out, D3DLOCK_READONLY}) == invalid_call &&
              bind(buffer, offset, stride) == S_OK && bind(0, 0, 0) == S_OK &&
              get_stream() == std::array{0u, offset, stride} && bind(buffer, offset, stride) == S_OK &&
              guest.method(buffer, 2, {}) == 0 && guest.method(device, 42, {}) == S_OK &&
              guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0 && !backend->live,
          "Explicit unbind changed offset and stride or teardown leaked the retained buffer");
    std::puts("PASS: guest D3D9 managed and default vertex streams, byte ranges, stride, ownership and UP reset");
}

void verify_texture_level_view() {
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, D3DFMT_X8R8G8B8};
    auto backend = std::make_shared<TextureProbeBackend>();
    backend->offer_pair = true;
    Fixture guest(desktop, backend);
    const auto factory = guest.factory();
    const auto device = guest.device(factory);
    check(guest.method(device, 23, {2, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, guest.out, 0}) == S_OK,
          "Texture level fixture could not create its managed texture");
    const auto texture = guest.get(guest.out);
    guest.put(guest.out, UINT32_MAX);
    check(guest.method(texture, 18, {1, guest.out}) == invalid_call && !guest.get(guest.out) &&
              guest.method(texture, 18, {0, 0}) == invalid_call &&
              guest.method(texture, 18, {0, guest.read_only}) == bad_pointer &&
              guest.method(texture, 18, {0, guest.out}) == S_OK,
          "GetSurfaceLevel accepted an unsupported mip or inaccessible output");
    const auto level = guest.get(guest.out);
    check(level && level != texture && guest.method(texture, 18, {0, guest.out}) == S_OK &&
              guest.get(guest.out) == level && guest.method(level, 2, {}) == 2 &&
              guest.method(level, 3, {guest.out}) == S_OK && guest.get(guest.out) == device &&
              guest.method(device, 2, {}) == 2 && guest.method(level, 10, {}) == D3DRTYPE_SURFACE,
          "GetSurfaceLevel changed surface identity, shared reference count or owning device");
    guest.guid(guest.scratch, IID_IUnknown);
    check(guest.method(level, 0, {guest.scratch, guest.out}) == S_OK && guest.get(guest.out) == level &&
              guest.method(level, 2, {}) == 2,
          "Texture level QueryInterface lost distinct surface identity or the texture reference count");
    guest.guid(guest.scratch, IID_IDirect3DTexture9);
    check(guest.method(level, 11, {guest.scratch, guest.out}) == S_OK && guest.get(guest.out) == texture &&
              guest.method(texture, 2, {}) == 2,
          "GetContainer did not return and retain the original texture interface");
    guest.guid(guest.scratch, IID_IDirect3DDevice9);
    constexpr std::uint32_t desc_size = sizeof(D3DSURFACE_DESC);
    check(guest.method(level, 11, {guest.scratch, guest.out}) == static_cast<std::uint32_t>(E_NOINTERFACE) &&
              !guest.get(guest.out) && guest.method(level, 12, {guest.out}) == S_OK &&
              guest.method(texture, 17, {0, guest.out + desc_size}) == S_OK,
          "The mip level published the wrong container interface or failed to return its descriptor");
    constexpr std::array<std::uint32_t, 8> expected{D3DFMT_A8R8G8B8, D3DRTYPE_SURFACE, 0, D3DPOOL_MANAGED, 0, 0, 2, 1};
    for (std::uint32_t index = 0; index < expected.size(); ++index) {
        check(guest.get(guest.out + 4 * index) == expected[index] &&
                  guest.get(guest.out + desc_size + 4 * index) == expected[index],
              "Surface GetDesc and texture GetLevelDesc disagree");
    }

    check(guest.method(texture, 2, {}) == 1 && guest.method(level, 13, {guest.out, 0, 0}) == S_OK &&
              guest.get(guest.out) == 8 && guest.method(texture, 19, {0, guest.out, 0, 0}) == invalid_call,
          "Releasing the texture invalidated a live level or allowed overlapping locks");
    const auto bytes = guest.get(guest.out + 4);
    constexpr std::array pixels{0x71440899u, 0xe5abc423u};
    guest.put(bytes, pixels[0]);
    guest.put(bytes + 4, pixels[1]);
    backend->texture_upload_result = not_available;
    check(guest.method(level, 14, {}) == not_available && guest.method(level, 13, {guest.out, 0, 0}) == invalid_call,
          "A failed level upload lost the active texture lock");
    backend->texture_upload_result = S_OK;
    check(guest.method(texture, 20, {0}) == S_OK && guest.method(level, 14, {}) == S_OK &&
              guest.method(texture, 19, {0, guest.out, 0, D3DLOCK_READONLY}) == S_OK &&
              guest.method(level, 13, {guest.out, 0, 0}) == invalid_call &&
              guest.get(guest.get(guest.out + 4)) == pixels[0] && guest.get(guest.get(guest.out + 4) + 4) == pixels[1] &&
              guest.method(level, 14, {}) == S_OK && backend->texture_uploads == 2,
          "Cross-view unlock, coherent managed bytes or read-only lock semantics changed");
    check(guest.method(device, 65, {0, texture}) == S_OK && guest.method(level, 2, {}) == 0 &&
              guest.method(level, 1, {}) == 0 && backend->live == 1 &&
              guest.method(device, 64, {0, guest.out}) == S_OK && guest.get(guest.out) == texture &&
              guest.method(texture, 18, {0, guest.out}) == S_OK && guest.get(guest.out) == level &&
              guest.method(level, 2, {}) == 1 && guest.method(texture, 2, {}) == 0 &&
              guest.method(device, 65, {0, 0}) == S_OK && !backend->live &&
              guest.method(level, 12, {guest.out}) == invalid_call &&
              guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0,
          "Texture-only binding did not preserve the alias or retirement leaked it");
    std::puts("PASS: managed texture mip-zero surface shares native COM count, storage, lock and upload");
}

void verify_dual_texture_stage() {
    constexpr Win32D3d9DisplayMode desktop{1366, 768, 60, D3DFMT_X8R8G8B8};
    constexpr std::uint32_t fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX2;
    for (const auto& [opaque_pair, dual] : {std::pair{true, false}, std::pair{false, true}, std::pair{true, true}}) {
        auto backend = std::make_shared<DualTextureProbeBackend>();
        backend->offer_pair = true;
        backend->offer_opaque_pair = opaque_pair;
        backend->dual_enabled = dual;
        Fixture guest(desktop, backend);
        const auto factory = guest.factory();
        const auto device = guest.device(factory);
        const auto stages = opaque_pair && dual ? 2u : 1u;
        const auto caps_match = [&] {
            return guest.get(guest.identifier + offsetof(D3DCAPS9, MaxTextureBlendStages)) == stages &&
                   guest.get(guest.identifier + offsetof(D3DCAPS9, MaxSimultaneousTextures)) == stages;
        };
        if (stages == 1) {
            check(guest.refuses(guest.entry(device, 66)) && guest.refuses(guest.entry(device, 68)) &&
                      guest.method(device, 67, {0, D3DTSS_RESULTARG, D3DTA_CURRENT}) == invalid_call &&
                      guest.method(device, 69, {0, D3DSAMP_DMAPOFFSET, 256}) == invalid_call,
                  "Single-stage backend accepted registers from the two-stage profile");
        }
        check(guest.method(factory, 14, {0, D3DDEVTYPE_HAL, guest.identifier}) == S_OK && caps_match() &&
                  guest.method(device, 7, {guest.identifier}) == S_OK && caps_match() &&
                  guest.method(device, 89, {fvf}) == (stages == 2 ? S_OK : invalid_call) &&
                  guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0,
              "Two-stage feature gates or capability counts changed");
    }

    auto backend = std::make_shared<DualTextureProbeBackend>();
    backend->offer_pair = true;
    backend->offer_opaque_pair = true;
    Fixture guest(desktop, backend);
    constexpr std::array<std::uint32_t, 14> params{
        4, 4, D3DFMT_A8R8G8B8, 1, 0, 0, D3DSWAPEFFECT_DISCARD, 0, 1, 1, D3DFMT_D24S8, 0, 0, 0,
    };
    for (std::uint32_t index = 0; index < params.size(); ++index) {
        guest.put(guest.parameters + index * 4, params[index]);
    }
    const auto factory = guest.factory();
    check(guest.method(factory, 16, {0, D3DDEVTYPE_HAL, 0, multithreaded_software, guest.parameters, guest.out}) == S_OK,
          "Two-stage texture fixture could not create implicit attachments");
    const auto device = guest.get(guest.out);
    const auto make_texture = [&](std::uint32_t pixel) {
        check(guest.method(device, 23, {1, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, guest.out, 0}) == S_OK,
              "Two-stage managed texture creation failed");
        const auto texture = guest.get(guest.out);
        check(guest.method(texture, 19, {0, guest.out, 0, 0}) == S_OK, "Two-stage texture lock failed");
        guest.put(guest.get(guest.out + 4), pixel);
        check(guest.method(texture, 20, {0}) == S_OK, "Two-stage texture upload failed");
        return texture;
    };
    constexpr std::array texels{0x31579bdfu, 0xcdef1024u};
    const auto second = make_texture(texels[1]);
    const auto first = make_texture(texels[0]);
    const auto state = [&](std::uint32_t stage, std::uint32_t selector, std::uint32_t value) {
        return guest.method(device, 67, {stage, selector, value});
    };
    const std::pair<std::uint32_t, std::uint32_t> sampler_defaults[]{
        {D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP}, {D3DSAMP_BORDERCOLOR, 0}, {D3DSAMP_MIPMAPLODBIAS, 0},
        {D3DSAMP_MAXMIPLEVEL, 0}, {D3DSAMP_MAXANISOTROPY, 1}, {D3DSAMP_SRGBTEXTURE, 0}, {D3DSAMP_ELEMENTINDEX, 0},
    };
    const std::pair<std::uint32_t, std::uint32_t> stage_defaults[]{
        {D3DTSS_BUMPENVMAT00, 0}, {D3DTSS_BUMPENVMAT01, 0}, {D3DTSS_BUMPENVMAT10, 0}, {D3DTSS_BUMPENVMAT11, 0},
        {D3DTSS_BUMPENVLSCALE, 0}, {D3DTSS_BUMPENVLOFFSET, 0}, {D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE},
        {D3DTSS_COLORARG0, D3DTA_CURRENT}, {D3DTSS_ALPHAARG0, D3DTA_CURRENT}, {D3DTSS_RESULTARG, D3DTA_CURRENT},
    };
    const auto sampler_offset_is = [&](std::uint32_t index, std::uint32_t offset) {
        return guest.method(device, 68, {index, D3DSAMP_DMAPOFFSET, guest.out}) == S_OK && guest.get(guest.out) == offset;
    };
    check(sampler_offset_is(0, 0) && sampler_offset_is(1, 0) &&
              guest.method(device, 69, {0, D3DSAMP_DMAPOFFSET, 256}) == S_OK &&
              sampler_offset_is(0, 256) && sampler_offset_is(1, 0) &&
              guest.method(device, 69, {1, D3DSAMP_DMAPOFFSET, 256}) == S_OK &&
              guest.method(device, 69, {0, D3DSAMP_DMAPOFFSET, 0}) == S_OK &&
              guest.method(device, 69, {1, D3DSAMP_DMAPOFFSET, 257}) == invalid_call &&
              sampler_offset_is(0, 0) && sampler_offset_is(1, 256),
          "The displacement offset did not round-trip independently on both samplers");
    for (std::uint32_t index = 0; index < 2; ++index) {
        const auto verify_defaults = [&](std::uint32_t getter, std::uint32_t setter, const auto& defaults) {
            for (const auto& [selector, value] : defaults) {
                check(guest.method(device, getter, {index, selector, guest.out}) == S_OK && guest.get(guest.out) == value &&
                          guest.method(device, setter, {index, selector, value}) == S_OK &&
                          guest.method(device, setter, {index, selector, value ^ 1u}) == invalid_call &&
                          guest.method(device, getter, {index, selector, guest.out}) == S_OK && guest.get(guest.out) == value,
                      "Two-stage fixed-function register accepted an unsupported value or lost its default");
            }
        };
        verify_defaults(66, 67, stage_defaults);
        verify_defaults(68, 69, sampler_defaults);
        check(guest.method(device, 65, {index, index ? second : first}) == S_OK &&
                  guest.method(device, 69, {index, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}) == S_OK &&
                  guest.method(device, 69, {index, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP}) == S_OK &&
                  state(index, D3DTSS_COLORARG1, D3DTA_TEXTURE) == S_OK &&
                  state(index, D3DTSS_COLORARG2, D3DTA_CURRENT) == S_OK &&
                  state(index, D3DTSS_ALPHAARG1, D3DTA_TEXTURE) == S_OK &&
                  state(index, D3DTSS_ALPHAARG2, D3DTA_CURRENT) == S_OK &&
                  state(index, D3DTSS_COLOROP, index ? D3DTOP_MODULATE : D3DTOP_SELECTARG1) == S_OK &&
                  state(index, D3DTSS_ALPHAOP, index ? D3DTOP_SELECTARG1 : D3DTOP_MODULATE) == S_OK,
              "Two-stage sampler or combiner setup failed");
    }
    guest.put(guest.out, 0xdeadbeef);
    check(guest.method(device, 66, {2, D3DTSS_RESULTARG, guest.out}) == invalid_call &&
              guest.method(device, 68, {0, D3DSAMP_FORCE_DWORD, guest.out}) == invalid_call && guest.get(guest.out) == 0xdeadbeef,
          "An unsupported register query modified its output");
    check(state(2, D3DTSS_COLOROP, D3DTOP_DISABLE) == S_OK && state(2, D3DTSS_COLOROP, D3DTOP_MODULATE) == invalid_call &&
              state(1, D3DTSS_COLORARG2, D3DTA_DIFFUSE) == invalid_call &&
              state(1, D3DTSS_TEXCOORDINDEX, 2) == invalid_call &&
              guest.method(device, 89, {fvf}) == S_OK && guest.method(device, 41, {}) == S_OK,
          "Unsupported second-stage state or third stage was accepted");
    constexpr auto stride = 36u;
    for (std::uint32_t vertex = 0; vertex < 3; ++vertex) {
        const auto address = guest.scratch + stride * vertex;
        const std::array scalars{
            vertex == 1 ? 3.0f : 0.0f, vertex == 2 ? 3.0f : 0.0f, 0.5f, 1.0f,
            std::bit_cast<float>(0x7e2468acu), 0.25f, 0.5f, 0.75f, 1.0f,
        };
        for (std::uint32_t index = 0; index < scalars.size(); ++index) {
            guest.put(address + index * 4, std::bit_cast<std::uint32_t>(scalars[index]));
        }
    }
    const auto draw = [&] {
        return guest.method(device, 83, {D3DPT_TRIANGLELIST, 1, guest.scratch, stride});
    };
    check(guest.method(second, 19, {0, guest.out, 0, D3DLOCK_READONLY}) == S_OK && draw() == invalid_call &&
              backend->dual_draws == 0 && guest.method(second, 20, {0}) == S_OK && draw() == S_OK &&
              backend->sampled_pixels == texels && backend->last_dual_vertices[0].u0 == 0.25f &&
              backend->last_dual_vertices[0].v0 == 0.5f && backend->last_dual_vertices[0].u1 == 0.75f &&
              backend->last_dual_vertices[0].v1 == 1.0f &&
              backend->selected_combiners[0].color == Win32D3d9TextureOp::select_texture &&
              backend->selected_combiners[0].alpha == Win32D3d9TextureOp::modulate_texture_diffuse &&
              backend->selected_combiners[1].color == Win32D3d9TextureOp::modulate_texture_current &&
              backend->selected_combiners[1].alpha == Win32D3d9TextureOp::select_texture,
          "Dual draw ignored a lock, distinct coordinates, texture order, or independent color/alpha state");
    check(state(1, D3DTSS_TEXCOORDINDEX, 0) == S_OK && guest.method(device, 65, {1, first}) == S_OK &&
              guest.method(first, 2, {}) == 0 && guest.method(second, 2, {}) == 0 &&
              guest.method(device, 64, {1, guest.out}) == S_OK && guest.get(guest.out) == first &&
              guest.method(first, 2, {}) == 0 && draw() == S_OK &&
              backend->sampled_pixels == std::array{texels[0], texels[0]} &&
              backend->last_dual_vertices[0].u1 == backend->last_dual_vertices[0].u0 &&
              backend->last_dual_vertices[0].v1 == backend->last_dual_vertices[0].v0,
          "Stage aliasing or TEXCOORDINDEX zero changed resource ownership or sampled coordinates");
    check(guest.method(device, 65, {1, 0}) == S_OK && draw() == invalid_call &&
              guest.method(device, 64, {0, guest.out}) == S_OK && guest.get(guest.out) == first &&
              guest.method(first, 2, {}) == 0 && state(1, D3DTSS_COLOROP, D3DTOP_DISABLE) == S_OK &&
              draw() == S_OK && backend->dual_draws == 2 && backend->texture_draws == 1 && backend->sampled &&
              guest.method(device, 42, {}) == S_OK && guest.method(device, 2, {}) == 0 &&
              guest.method(factory, 2, {}) == 0 && !backend->live,
          "Disabling the second stage lost stage zero or leaked the shared texture");
    std::puts("PASS: guest D3D9 dual texture caps, independent color/alpha, TEXCOORDINDEX and alias-safe binding");
}

void verify_transform_state() {
    Fixture guest;
    const auto factory = guest.factory();
    const auto device = guest.device(factory);
    const auto other = guest.device(factory);
    constexpr std::uint32_t input = Fixture::scratch + 1;
    constexpr std::uint32_t result = Fixture::out + 1;
    constexpr std::uint32_t matrix_bytes = sizeof(D3DMATRIX);
    constexpr std::uint32_t canary = 0x13579bdf;
    constexpr std::array<std::uint32_t, 5> selectors{
        D3DTS_VIEW, D3DTS_PROJECTION, D3DTS_TEXTURE0, D3DTS_TEXTURE1, D3DTS_WORLD,
    };
    const auto verify = [&](std::uint32_t owner, std::uint32_t selector, bool identity) {
        check(guest.method(owner, 45, {selector, result}) == S_OK, "GetTransform failed");
        for (std::uint32_t index = 0; index < matrix_bytes / sizeof(std::uint32_t); ++index) {
            const auto expected = identity ? (index % 5 == 0 ? 0x3f800000u : 0u)
                                           : (index == 0 ? 0x80000000u : 0x7fc00000u | (selector << 4) | index);
            check(guest.get(result + 4 * index) == expected, "GetTransform changed a matrix word");
        }
        check(guest.get(result - 4) == canary && guest.get(result + matrix_bytes) == canary,
              "GetTransform wrote past 64 guest bytes");
    };
    guest.put(result - 4, canary);
    guest.put(result + matrix_bytes, canary);
    for (const auto selector : selectors) {
        verify(device, selector, true);
    }
    for (const auto selector : selectors) {
        for (std::uint32_t index = 0; index < matrix_bytes / sizeof(std::uint32_t); ++index) {
            guest.put(input + 4 * index, index == 0 ? 0x80000000u : 0x7fc00000u | (selector << 4) | index);
        }
        check(guest.method(device, 44, {selector, input}) == S_OK, "SetTransform failed on raw guest words");
    }
    check(guest.method(device, 44, {D3DTS_VIEW, 0}) == invalid_call &&
              guest.method(device, 44, {D3DTS_VIEW, Fixture::scratch + 0xfe}) == bad_pointer &&
              guest.method(device, 44, {D3DTS_VIEW, 0xfffffff0u}) == bad_pointer &&
              guest.method(device, 44, {D3DTS_TEXTURE2, input}) == invalid_call &&
              guest.method(device, 45, {D3DTS_VIEW, 0}) == invalid_call &&
              guest.method(device, 45, {D3DTS_VIEW, guest.read_only}) == bad_pointer &&
              guest.method(device, 45, {D3DTS_VIEW, guest.arena}) == bad_pointer,
          "Transform dispatch accepted an unsupported selector or unsafe 64-byte guest range");
    guest.put(result, canary);
    check(guest.method(device, 45, {D3DTS_TEXTURE2, result}) == invalid_call && guest.get(result) == canary,
          "Unsupported GetTransform modified the output");
    for (const auto selector : selectors) {
        verify(device, selector, false);
        verify(other, selector, true);
    }
    check(guest.method(device, 2, {}) == 0 && guest.method(other, 2, {}) == 0 && guest.method(factory, 2, {}) == 0,
          "Transform state retained a device or factory");
    std::puts("PASS: D3D9 transform identity, exact raw matrix words, distinct device state and checked guest ranges");
}

void verify_arena_reuse() {
    Fixture guest(624);
    auto factory = guest.factory();
    auto device = guest.device(factory);
    std::uint32_t first_surface = 0;
    for (unsigned iteration = 0; iteration < 64; ++iteration) {
        const auto surface = guest.make_surface(device, D3DFMT_A8R8G8B8);
        if (!first_surface) {
            first_surface = surface;
        }
        check(surface == first_surface && guest.method(surface, 2, {}) == 0 && guest.backend->live == 0 &&
                  guest.method(surface, 12, {guest.scratch}) == invalid_call,
              "Repeated surface allocation exhausted the arena or exposed stale identity");
    }
    check(guest.method(device, 2, {}) == 0 && guest.method(factory, 2, {}) == 0, "Fixture parents did not retire");
    const auto restarted_factory = guest.factory();
    const auto restarted_device = guest.device(restarted_factory);
    check(restarted_device == device && guest.method(restarted_factory, 4, {}) == 1,
          "Factory or device vtable storage was not reusable");
}

} // namespace

int main() {
    try {
        verify_adapter_identifier();
        verify_adapter_modes();
        verify_current_adapter_mode();
        verify_device_type();
        verify_device_format();
        verify_multisample_query();
        verify_depth_stencil_match();
        verify_factory_caps();
        verify_texture_caps();
        verify_explicit_alpha_depth_clear(D3DFMT_D16);
        verify_explicit_alpha_depth_clear(D3DFMT_D24S8);
        verify_explicit_alpha_depth_clear(D3DFMT_D24X8);
        verify_stage0_texture();
        verify_texture_level_view();
        verify_dual_texture_stage();
        verify_virtual_stage0_texture();
        verify_draw_primitive_up(D3DFMT_A8R8G8B8);
        verify_draw_primitive_up(D3DFMT_X8R8G8B8);
        verify_transform_state();
        verify_vertex_stream();
        verify_vertex_declaration();
        verify_standalone_copy_targets(D3DFMT_R5G6B5);
        verify_standalone_copy_targets(D3DFMT_X1R5G5B5);
        verify_standalone_copy_targets(D3DFMT_A8);
        verify_standalone_d24x8_depth();
        for (const auto color : {D3DFMT_R5G6B5, D3DFMT_X1R5G5B5}) {
            for (const auto depth : {D3DFMT_D16, D3DFMT_D24S8, D3DFMT_D24X8}) {
                verify_windowed_packed_pair(color, depth);
            }
        }
        verify_windowed_depth_only_pair(D3DFMT_D16);
        verify_windowed_depth_only_pair(D3DFMT_D24X8);
        verify_standalone_x8_targets();
        verify_unbound_indices();
        verify_color_and_ownership();
        verify_implicit_attachment_pair();
        verify_backbuffer_locks();
        verify_two_backbuffers();
        verify_headless_fullscreen();
        verify_virtual_gamma_ramp();
        verify_live_fullscreen_window();
        verify_virtual_refresh();
        verify_depth_and_errors();
        verify_arena_exhaustion();
        verify_arena_reuse();
        std::puts("PASS: guest D3D9 stdcall adapter modes, device, format, multisample and depth-match queries, and surfaces");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
