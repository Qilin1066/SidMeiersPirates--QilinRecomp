#include "d3d9_bridge.hpp"
#include "d3d9_methods.hpp"
#include "d3d9_state.hpp"
#include "x86_abi.hpp"
#ifdef PIRATES_TEST_GPU
#include "vulkan_d3d9_full.hpp"
#include "vulkan_smoke.hpp"
#endif

#define CINTERFACE
#include <d3d9.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <map>
#include <source_location>
#include <stdexcept>
#include <string>

#define SLOT(interface_type, name) static_cast<std::uint32_t>(offsetof(interface_type##Vtbl, name) / sizeof(void*))
#define DEVICE(name) SLOT(IDirect3DDevice9, name)

namespace {

using namespace pirates;
using d3d9::ImageView;

constexpr std::uint32_t ok = 0;
constexpr auto invalid_call = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
constexpr auto device_lost = static_cast<std::uint32_t>(D3DERR_DEVICELOST);
constexpr std::uint32_t window = 0x1234;

void check(bool condition, const std::source_location& where = std::source_location::current()) {
    if (!condition) {
        throw std::runtime_error("Check failed at line " + std::to_string(where.line()));
    }
}

struct FakeImage final : d3d9::Image {
    const d3d9::ImageDesc& description() const noexcept override { return desc; }
    d3d9::ImageDesc desc;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::byte>> levels; // Tight rows by level and face.
};

struct RecordedDraw {
    d3d9::DrawCall call;
    std::vector<d3d9::VertexElement> elements;
    std::vector<std::byte> vertices;
    std::vector<std::byte> indices;
    std::vector<std::byte> constants;
};

struct FakeRenderer final : d3d9::Renderer {
    // A count of seven, known once the test says so.
    std::uint64_t mark() override { return 5; }
    bool reached(std::uint64_t mark) override { return mark <= done; }
    std::uint64_t begin_occlusion() override { return 3; }
    std::optional<std::uint64_t> occlusion(std::uint64_t query) override {
        check(query == 3);
        return 7;
    }
    std::uint64_t done = 4;

    bool supports_image(const d3d9::ImageDesc& desc) const override {
        return d3d9::format_info(desc.format).has_value() && desc.width <= 4096;
    }
    std::shared_ptr<d3d9::Image> create_image(const d3d9::ImageDesc& desc) override {
        if (fail_images) {
            return {};
        }
        auto image = std::make_shared<FakeImage>();
        image->desc = desc;
        ++images;
        return image;
    }
    struct Shape {
        std::size_t row;
        std::uint32_t rows;
        std::uint32_t depth;
        d3d9::FormatInfo format;
    };
    static Shape shape(const ImageView& view) {
        const auto& desc = view.image->description();
        const auto format = *d3d9::format_info(desc.format);
        const auto layout = *d3d9::level_layout(desc, view.level);
        const auto blocks = [&](std::uint32_t size) { return (size + format.block_extent - 1) / format.block_extent; };
        return {std::size_t{blocks(layout.width)} * format.block_bytes, blocks(layout.height), layout.depth, format};
    }
    static std::vector<std::byte>& pixels(const ImageView& view) {
        auto& level = static_cast<FakeImage&>(*view.image).levels[{view.level, view.face}];
        const auto extent = shape(view);
        level.resize(extent.row * extent.rows * extent.depth);
        return level;
    }
    std::uint32_t write_image(const ImageView& view, const d3d9::ImageRegion& region, std::span<const std::byte> bytes,
                              std::uint32_t row_pitch, std::uint32_t slice_pitch) override {
        ++writes;
        last_region = region;
        auto& target = pixels(view);
        const auto extent = shape(view);
        const auto unit = extent.format.block_extent;
        const auto row = std::size_t{region.width / unit} * extent.format.block_bytes;
        for (std::uint32_t z = 0; z < region.depth; ++z) {
            for (std::uint32_t y = 0; y < region.height / unit; ++y) {
                const auto to = (std::size_t{region.front + z} * extent.rows + region.top / unit + y) * extent.row +
                                std::size_t{region.left / unit} * extent.format.block_bytes;
                const auto from = std::size_t{z} * slice_pitch + std::size_t{y} * row_pitch;
                check(to + row <= target.size() && from + row <= bytes.size());
                std::memcpy(target.data() + to, bytes.data() + from, row);
            }
        }
        return ok;
    }
    std::uint32_t read_image(const ImageView& view, std::span<std::byte> bytes) override {
        ++reads;
        const auto& source = pixels(view);
        check(source.size() == bytes.size());
        std::ranges::copy(source, bytes.begin());
        return ok;
    }
    std::uint32_t copy_image(const ImageView& source, const d3d9::Rect& from, const ImageView& destination,
                             const d3d9::Rect& to, d3d9::CopyFilter) override {
        last_copy = {from, to};
        if (from == to && source.image->description().format == destination.image->description().format) {
            pixels(destination) = pixels(source);
        }
        return ok;
    }
    std::uint32_t clear(const d3d9::Targets& targets, std::span<const d3d9::Rect> rects, std::uint32_t flags,
                        std::uint32_t argb, float, std::uint32_t) override {
        cleared.assign(rects.begin(), rects.end());
        if (flags & D3DCLEAR_TARGET) {
            auto& target = pixels(targets.color[0]);
            const auto row = shape(targets.color[0]).row;
            for (const auto& rect : rects) {
                for (auto y = rect.top; y < rect.bottom; ++y) {
                    for (auto x = rect.left; x < rect.right; ++x) {
                        std::memcpy(target.data() + static_cast<std::size_t>(y) * row + static_cast<std::size_t>(x) * 4,
                                    &argb, 4);
                    }
                }
            }
        }
        return ok;
    }
    std::uint32_t draw(const d3d9::DrawCall& call) override {
        const auto bytes = [](std::span<const std::byte> span) { return std::vector(span.begin(), span.end()); };
        check(call.vertex_constants.size() == call.vertex_program->constant_bytes &&
              call.pixel_constants.size() == call.pixel_program->constant_bytes);
        draws.push_back({call, {call.elements.begin(), call.elements.end()}, bytes(call.streams[0].bytes),
                         bytes(call.indices), bytes(call.vertex_constants)});
        return draw_result;
    }
    void forget_buffer(std::uint64_t identity) noexcept override { forgotten.push_back(identity); }
    void flush() override { ++flushes; }

    bool fail_images{};
    std::uint32_t draw_result{};
    int images{}, writes{}, reads{}, flushes{};
    d3d9::ImageRegion last_region{};
    std::pair<d3d9::Rect, d3d9::Rect> last_copy{};
    std::vector<d3d9::Rect> cleared;
    std::vector<RecordedDraw> draws;
    std::vector<std::uint64_t> forgotten;
};

struct FakeScheduler final : Win32D3d9RefreshScheduler {
    std::chrono::nanoseconds elapsed() const noexcept override { return now; }
    bool wait_until(std::chrono::nanoseconds deadline) override {
        now = deadline;
        ++waits;
        return true;
    }
    std::chrono::nanoseconds now{};
    int waits{};
};

class Guest {
public:
    static constexpr std::uint32_t stack = 0x100400;
    static constexpr std::uint32_t out = 0x100800;
    static constexpr std::uint32_t data = 0x101000;
    static constexpr std::uint32_t arena = 0x200000;
    static constexpr std::uint32_t arena_size = 32 * 1024 * 1024;

    Guest() {
        constexpr Win32D3d9DisplayMode mode{64, 32, 60, D3DFMT_X8R8G8B8};
        d3d9::GuestConfig config{
            .adapter = {"Recorded adapter", 1, 2}, .display_modes = {mode}, .current_mode = mode,
            .frame_sink = [this](Win32D3d9Frame frame) {
                frames.push_back(std::move(frame));
                return accept_frames;
            },
            .scheduler = scheduler, .window_is_live = [this](std::uint32_t handle) { return live && handle == window; },
            .report = [this](std::string_view text) { reports.emplace_back(text); }};
#ifdef PIRATES_TEST_GPU
        validation = std::make_shared<smoke::VulkanValidationLog>();
        bridge = smoke::make_vulkan_d3d9_full(
            arena, arena_size, validation,
            {.mode = mode, .scheduler = scheduler, .guest_window_is_live = config.window_is_live},
            std::move(config.frame_sink), std::move(config.report));
#else
        engine = d3d9::make_guest_engine(arena, arena_size, renderer, std::move(config));
        bridge = std::make_shared<Win32D3d9>(engine);
#endif
    }

    void put(std::uint32_t address, std::uint32_t value) { x86_abi::write32(memory.write(address, 4), 0, value); }
    std::uint32_t get(std::uint32_t address) const { return x86_abi::read32(memory.read(address, 4)); }
    template<class T>
    std::uint32_t place(std::uint32_t address, const T& value) {
        std::memcpy(memory.write(address, sizeof(T)).data(), &value, sizeof(T));
        return address;
    }
    template<class T>
    T fetch(std::uint32_t address) const {
        T value{};
        std::memcpy(&value, memory.read(address, sizeof(T)).data(), sizeof(T));
        return value;
    }

    std::uint32_t invoke(std::uint32_t token, std::span<const std::uint32_t> args, std::uint32_t eax = 0) {
        constexpr std::uint32_t return_address = 0x401234;
        put(stack, return_address);
        for (std::size_t index = 0; index < args.size(); ++index) {
            put(stack + 4 + static_cast<std::uint32_t>(index) * 4, args[index]);
        }
        X86ThreadState state{eax, stack, token, 0x4321};
        check(bridge->invoke(state, memory));
        check(state.eip == return_address && state.last_error == 0x4321 &&
              state.esp == stack + 4 + static_cast<std::uint32_t>(args.size()) * 4);
        return state.eax;
    }
    std::uint32_t call(std::uint32_t object, std::uint32_t slot, std::initializer_list<std::uint32_t> tail = {},
                       std::uint32_t eax = 0) {
        std::vector<std::uint32_t> args{object};
        args.insert(args.end(), tail);
        return invoke(get(get(object) + slot * 4), args, eax);
    }
    // Calls a method whose result goes through the pointer in Guest::out.
    std::uint32_t make(std::uint32_t object, std::uint32_t slot, std::initializer_list<std::uint32_t> tail,
                       const std::source_location& where = std::source_location::current()) {
        check(call(object, slot, tail) == ok, where);
        check(get(out) != 0, where);
        return get(out);
    }
    std::uint32_t add_ref(std::uint32_t object) { return call(object, 1); }
    std::uint32_t release(std::uint32_t object) { return call(object, 2); }

    std::array<std::uint32_t, 14> parameters(std::uint32_t backbuffers = 1, std::uint32_t flags = 0) const {
        return {64, 32, D3DFMT_X8R8G8B8, backbuffers, 0, 0, D3DSWAPEFFECT_DISCARD, window, 0, 1, D3DFMT_D24S8, flags,
            60,
                D3DPRESENT_INTERVAL_ONE};
    }
    std::uint32_t factory() {
        const auto object = invoke(Win32D3d9::imports().front().guest_address, std::array{32u});
        check(object != 0);
        return object;
    }
    std::uint32_t device(std::uint32_t factory, std::uint32_t backbuffers = 1, std::uint32_t flags = 0) {
        place(data, parameters(backbuffers, flags));
        return make(factory, SLOT(IDirect3D9, CreateDevice),
                    {0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, data, out});
    }
    bool reported(std::string_view text) const {
        return std::ranges::any_of(reports, [&](const std::string& line) { return line.find(text) != line.npos; });
    }

    std::shared_ptr<FakeRenderer> renderer = std::make_shared<FakeRenderer>();
    std::shared_ptr<FakeScheduler> scheduler = std::make_shared<FakeScheduler>();
    std::vector<Win32D3d9Frame> frames;
    std::vector<std::string> reports;
    bool accept_frames = true;
    bool live = true;
    std::vector<std::byte> low = std::vector<std::byte>(0x10000);
    std::vector<std::byte> high = std::vector<std::byte>(arena_size);
    std::array<X86MemoryRegion, 2> regions{X86MemoryRegion{0x100000, low, true}, X86MemoryRegion{arena, high, true}};
    X86Memory memory{regions};
#ifdef PIRATES_TEST_GPU
    std::shared_ptr<smoke::VulkanValidationLog> validation;
#endif
    std::shared_ptr<d3d9::Engine> engine;
    std::shared_ptr<Win32D3d9> bridge;
};

#ifndef PIRATES_TEST_GPU
void method_tables() {
    const auto name = [](const std::optional<Win32ThunkDescription>& thunk) {
        check(thunk.has_value());
        return std::get<std::string_view>(thunk->symbol);
    };
    const auto token = [](d3d9::GuestInterface type, std::uint32_t slot) { return d3d9::guest_token(type, slot); };
    using enum d3d9::GuestInterface;
    check(name(Win32D3d9::describe_full(token(device, 82))) == "DrawIndexedPrimitive");
    check(name(Win32D3d9::describe_full(token(volume, 9))) == "LockBox");
    // The strict bridge still reports an unnamed slot as its ordinal and knows none of the added interfaces.
    const auto strict = Win32D3d9::describe(token(device, 82));
    check(strict && strict->symbol == Pe32ImportSymbol{std::uint16_t{82}});
    check(!Win32D3d9::describe(token(index_buffer, 0)) && Win32D3d9::thunk_pages().size() == 7);
    check(Win32D3d9::full_thunk_pages().size() == 16);
    const auto args = [](d3d9::GuestInterface type, std::uint32_t slot) { return d3d9::guest_method({type,
        slot}).args; };
    check(args(device, DEVICE(CreateVolumeTexture)) == 10 && args(device, DEVICE(Clear)) == 7 &&
          args(device, DEVICE(DrawIndexedPrimitiveUP)) == 9 && args(swap_chain, 3) == 6);
    Guest guest;
    X86ThreadState state{0, Guest::stack, token(device, DEVICE(GetNPatchMode)), 0};
    check(!guest.bridge->invoke(state, guest.memory)); // Returns a float in ST(0).
}

void lifetime() {
    Guest guest;
    const auto factory = guest.factory();
    const auto device = guest.device(factory, 2, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER);
    check(guest.get(Guest::data + 12) == 2);
    check(guest.add_ref(factory) == 3 && guest.release(factory) == 2);

    // Resources hold the device. Surfaces share the count of their texture.
    const auto texture = guest.make(device, DEVICE(CreateTexture), {8, 8, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                                                    Guest::out, 0});
    check(guest.call(texture, SLOT(IDirect3DTexture9, GetLevelCount)) == 4);
    check(guest.add_ref(device) == 3 && guest.release(device) == 2);
    const auto level = guest.make(texture, SLOT(IDirect3DTexture9, GetSurfaceLevel), {1, Guest::out});
    check(guest.make(texture, SLOT(IDirect3DTexture9, GetSurfaceLevel), {1, Guest::out}) == level);
    check(guest.add_ref(level) == 4 && guest.release(texture) == 3);
    guest.place(Guest::data, IID_IDirect3DTexture9);
    check(guest.make(level, SLOT(IDirect3DSurface9, GetContainer), {Guest::data, Guest::out}) == texture);
    guest.place(Guest::data, IID_IDirect3DCubeTexture9);
    check(guest.call(texture, 0, {Guest::data, Guest::out}) == static_cast<std::uint32_t>(E_NOINTERFACE) &&
          !guest.get(Guest::out));
    for (const auto expected : {3u, 2u, 1u}) {
        check(guest.release(level) == expected);
    }

    // A binding keeps a released texture alive without a guest reference.
    check(guest.call(device, DEVICE(SetTexture), {0, texture}) == ok);
    check(guest.release(texture) == 0);
    check(guest.make(device, DEVICE(GetTexture), {0, Guest::out}) == texture && guest.add_ref(texture) == 2);
    check(guest.release(texture) == 1 && guest.release(texture) == 0);
    check(guest.call(device, DEVICE(SetTexture), {0, 0}) == ok);
    check(guest.release(texture) == 0 && guest.reported("not a live object"));

    // Implicit surfaces hold the device only while the guest does.
    const auto back = guest.make(device, DEVICE(GetBackBuffer), {0, 1, 0, Guest::out});
    check(guest.add_ref(device) == 3 && guest.release(device) == 2);
    guest.place(Guest::data, IID_IDirect3DSwapChain9);
    const auto chain = guest.make(back, SLOT(IDirect3DSurface9, GetContainer), {Guest::data, Guest::out});
    check(guest.release(chain) == 0 && guest.release(back) == 0);
    check(guest.call(device, DEVICE(GetBackBuffer), {0, 2, 0, Guest::out}) == invalid_call);

    // Private data reports its size.
    const auto buffer = guest.make(device, DEVICE(CreateVertexBuffer), {64, 0, 0, D3DPOOL_MANAGED, Guest::out, 0});
    constexpr auto key = Guest::data;
    guest.place(key, IID_IUnknown);
    guest.put(Guest::data + 32, 0x55aa);
    check(guest.call(buffer, 4, {key, Guest::data + 32, 4, 0}) == ok);
    guest.put(Guest::data + 64, 2);
    check(guest.call(buffer, 5, {key, Guest::data + 68, Guest::data + 64}) ==
              static_cast<std::uint32_t>(D3DERR_MOREDATA) && guest.get(Guest::data + 64) == 4);
    check(guest.call(buffer, 5, {key, Guest::data + 68, Guest::data + 64}) == ok &&
        guest.get(Guest::data + 68) == 0x55aa);
    check(guest.call(buffer, 6, {key}) == ok && guest.call(buffer, 6,
        {key}) == static_cast<std::uint32_t>(D3DERR_NOTFOUND));

    // The device outlives its last explicit reference while a child remains.
    check(guest.release(device) == 1);
    check(guest.release(buffer) == 0 && guest.renderer->forgotten.size() == 1);
    check(guest.release(device) == 0 && guest.release(factory) == 0);
}

void textures() {
    Guest guest;
    const auto device = guest.device(guest.factory());
    constexpr auto lock = SLOT(IDirect3DTexture9, LockRect);
    constexpr auto unlock = SLOT(IDirect3DTexture9, UnlockRect);

    // Many large locks are open at once and keep separate bits.
    std::array<std::uint32_t, 5> large{};
    std::array<std::uint32_t, 5> bits{};
    for (std::size_t index = 0; index < large.size(); ++index) {
        large[index] = guest.make(device, DEVICE(CreateTexture),
                                  {1024, 1024, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, Guest::out, 0});
        check(guest.call(large[index], lock, {0, Guest::data, 0, 0}) == ok && guest.get(Guest::data) == 4096);
        bits[index] = guest.get(Guest::data + 4);
        guest.put(bits[index], static_cast<std::uint32_t>(index) + 1);
        guest.put(bits[index] + 1024 * 1024 * 4 - 4, 77);
    }
    check(guest.call(large[0], lock, {0, Guest::data, 0, 0}) == invalid_call);
    for (std::size_t index = 0; index < large.size(); ++index) {
        check(guest.get(bits[index]) == index + 1 && guest.call(large[index], unlock, {0}) == ok);
    }
    check(guest.call(large[0], unlock, {0}) == invalid_call);
    check(guest.call(large[3], lock, {0, Guest::data, 0, D3DLOCK_READONLY}) == ok);
    check(guest.get(guest.get(Guest::data + 4)) == 4 && guest.call(large[3], unlock, {0}) == ok);
    // Managed textures upload on first use only.
    check(guest.renderer->writes == 0);
    check(guest.call(large[3], SLOT(IDirect3DTexture9, PreLoad)) == ok && guest.renderer->writes == 1);
    check(guest.call(large[3], SLOT(IDirect3DTexture9, PreLoad)) == ok && guest.renderer->writes == 1);
    const std::array rect{16u, 32u, 24u, 36u};
    guest.place(Guest::data + 16, rect);
    check(guest.call(large[3], lock, {0, Guest::data, Guest::data + 16, 0}) == ok);
    guest.put(guest.get(Guest::data + 4) + 4096, 0xabcdef);
    check(guest.call(large[3], unlock, {0}) == ok);
    check(guest.call(large[3], SLOT(IDirect3DTexture9, PreLoad)) == ok && guest.renderer->writes == 2);
    check(guest.renderer->last_region.left == 16 && guest.renderer->last_region.top == 32 &&
          guest.renderer->last_region.width == 8 && guest.renderer->last_region.height == 4);
    check(guest.call(large[3], lock, {0, Guest::data, 0, 0}) == ok &&
          guest.get(guest.get(Guest::data + 4) + 33 * 4096 + 64) == 0xabcdef);
    for (const auto texture : large) {
        check(guest.release(texture) == 0); // Also releases the open lock.
    }

    // Block formats need aligned rectangles and round small levels up to a block.
    const auto compressed = guest.make(device, DEVICE(CreateTexture),
                                       {16, 16, 0, 0, D3DFMT_DXT1, D3DPOOL_SYSTEMMEM, Guest::out, 0});
    check(guest.call(compressed, lock, {0, Guest::data, Guest::data + 16, 0}) == invalid_call);
    guest.place(Guest::data + 16, std::array{4u, 4u, 8u, 8u});
    check(guest.call(compressed, lock, {0, Guest::data, Guest::data + 16, 0}) == ok);
    guest.put(guest.get(Guest::data + 4), 0x11223344);
    check(guest.get(Guest::data) == 32 && guest.call(compressed, unlock, {0}) == ok);
    const auto target = guest.make(device, DEVICE(CreateTexture),
                                   {16, 16, 0, 0, D3DFMT_DXT1, D3DPOOL_DEFAULT, Guest::out, 0});
    check(guest.call(target, lock, {0, Guest::data, 0, 0}) == invalid_call);
    const auto before = guest.renderer->writes;
    check(guest.call(device, DEVICE(UpdateTexture), {compressed, target}) == ok);
    check(guest.renderer->writes == before + 5 && guest.renderer->last_region.width == 4);
    check(guest.call(device, DEVICE(UpdateTexture), {compressed, target}) == ok &&
        guest.renderer->writes == before + 5);
    check(guest.call(compressed, SLOT(IDirect3DTexture9, AddDirtyRect), {0}) == ok);
    check(guest.call(device, DEVICE(UpdateTexture), {compressed, target}) == ok &&
        guest.renderer->writes == before + 10);

    // Cube faces and volume slices.
    const auto cube = guest.make(device, DEVICE(CreateCubeTexture),
                                 {8, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, Guest::out, 0});
    const auto face = guest.make(cube, SLOT(IDirect3DCubeTexture9, GetCubeMapSurface), {5, 0, Guest::out});
    check(guest.call(cube, SLOT(IDirect3DCubeTexture9, LockRect), {5, 0, Guest::data, 0, D3DLOCK_DISCARD}) == ok);
    guest.put(guest.get(Guest::data + 4), 99);
    check(guest.call(face, SLOT(IDirect3DSurface9, UnlockRect)) == ok);
    check(guest.call(cube, SLOT(IDirect3DCubeTexture9, LockRect), {4, 0, Guest::data, 0, 0}) == ok &&
          guest.get(guest.get(Guest::data + 4)) == 0);
    check(guest.call(cube, SLOT(IDirect3DCubeTexture9, LockRect), {6, 0, Guest::data, 0, 0}) == invalid_call);
    const auto volume = guest.make(device, DEVICE(CreateVolumeTexture),
                                   {8, 8, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, Guest::out, 0});
    guest.place(Guest::data + 32, std::array{2u, 2u, 4u, 4u, 1u, 3u});
    check(guest.call(volume, SLOT(IDirect3DVolumeTexture9, LockBox), {0, Guest::data, Guest::data + 32, 0}) == ok);
    check(guest.get(Guest::data) == 32 && guest.get(Guest::data + 4) == 256);
    guest.put(guest.get(Guest::data + 8) + 256, 5);
    check(guest.call(volume, SLOT(IDirect3DVolumeTexture9, UnlockBox), {0}) == ok);
    const auto slice = guest.make(volume, SLOT(IDirect3DVolumeTexture9, GetVolumeLevel), {0, Guest::out});
    check(guest.call(slice, SLOT(IDirect3DVolume9, LockBox), {Guest::data, 0, D3DLOCK_READONLY}) == ok &&
          guest.get(guest.get(Guest::data + 8) + 2 * 256 + 2 * 32 + 8) == 5);
    check(guest.call(slice, SLOT(IDirect3DVolume9, GetDesc), {Guest::data}) == ok && guest.get(Guest::data + 24) == 4);
    check(guest.call(device, DEVICE(CreateTexture), {8, 8, 9, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, Guest::out, 0}) ==
          invalid_call);
}

void surfaces() {
    Guest guest;
    const auto device = guest.device(guest.factory(), 1, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER);
    const auto plain = [&](std::uint32_t format, std::uint32_t pool, std::uint32_t width = 64,
        std::uint32_t height = 32) {
        return guest.make(device, DEVICE(CreateOffscreenPlainSurface), {width, height, format, pool, Guest::out, 0});
    };
    constexpr auto lock = SLOT(IDirect3DSurface9, LockRect);
    constexpr auto unlock = SLOT(IDirect3DSurface9, UnlockRect);
    const auto source = plain(D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM);
    const auto copy = plain(D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT);
    const auto back = guest.make(device, DEVICE(GetBackBuffer), {0, 0, 0, Guest::out});
    check(guest.call(source, lock, {Guest::data, 0, 0}) == ok);
    guest.put(guest.get(Guest::data + 4) + 256 * 3 + 8, 0xff010203);
    check(guest.call(source, unlock) == ok);
    guest.place(Guest::data, std::array{0u, 2u, 8u, 6u});
    guest.place(Guest::data + 16, std::array{4u, 10u});
    check(guest.call(device, DEVICE(UpdateSurface), {source, Guest::data, copy, Guest::data + 16}) == ok);
    check(guest.call(device, DEVICE(StretchRect), {copy, 0, back, 0, D3DTEXF_NONE}) == ok);
    // A locked backbuffer shows the renderer's pixels.
    check(guest.call(back, lock, {Guest::data, 0, 0}) == ok &&
          guest.get(guest.get(Guest::data + 4) + 256 * 11 + 24) == 0xff010203);
    guest.put(guest.get(Guest::data + 4), 0xff000099);
    check(guest.call(back, unlock) == ok);
    check(guest.call(device, DEVICE(GetRenderTargetData), {back, source}) == ok);
    check(guest.call(source, lock, {Guest::data, 0, D3DLOCK_READONLY}) == ok &&
          guest.get(guest.get(Guest::data + 4)) == 0xff000099 && guest.call(source, unlock) == ok);
    // Fills reach render targets through Clear and offscreen surfaces through an upload.
    guest.place(Guest::data + 32, std::array{1u, 1u, 3u, 2u});
    check(guest.call(device, DEVICE(ColorFill), {back, Guest::data + 32, 0xff112233}) == ok &&
          guest.renderer->cleared.size() == 1 && guest.renderer->cleared[0] == d3d9::Rect{1, 1, 3, 2});
    check(guest.call(device, DEVICE(ColorFill), {copy, 0, 0x00445566}) == ok);
    check(guest.call(copy, lock, {Guest::data, 0, D3DLOCK_READONLY}) == ok &&
          guest.get(guest.get(Guest::data + 4) + 2000) == 0xff445566 && guest.call(copy, unlock) == ok);
    guest.place(Guest::data, std::array{0u, 0u, 8u, 8u});
    check(guest.call(device, DEVICE(StretchRect), {back, Guest::data, copy, 0, D3DTEXF_LINEAR}) == invalid_call);
    check(guest.reported("StretchRect"));

    // Clear respects the viewport, the scissor and the rectangles.
    guest.place(Guest::data, D3DVIEWPORT9{8, 4, 20, 10, 0, 1});
    check(guest.call(device, DEVICE(SetViewport), {Guest::data}) == ok);
    check(guest.call(device, DEVICE(Clear), {0, 0, D3DCLEAR_TARGET, 0xff000000, 0, 0}) == ok &&
          guest.renderer->cleared[0] == d3d9::Rect{8, 4, 28, 14});
    guest.place(Guest::data, std::array{0, 0, 10, 10, 40, 20, 50, 30});
    check(guest.call(device, DEVICE(Clear), {2, Guest::data, D3DCLEAR_ZBUFFER, 0, std::bit_cast<std::uint32_t>(1.0f),
        0}) ==
              ok && guest.renderer->cleared.size() == 1 && guest.renderer->cleared[0] == d3d9::Rect{8, 4, 10, 10});
    check(guest.call(device, DEVICE(SetDepthStencilSurface), {0}) == ok);
    check(guest.call(device, DEVICE(Clear), {0, 0, D3DCLEAR_ZBUFFER, 0, 0, 0}) == invalid_call);
    const auto target = guest.make(device, DEVICE(CreateRenderTarget),
                                   {128, 16, D3DFMT_A8R8G8B8, 0, 0, 0, Guest::out, 0});
    check(guest.call(device, DEVICE(SetRenderTarget), {0, target}) == ok && guest.release(target) == 0);
    check(guest.call(device, DEVICE(GetViewport), {Guest::data}) == ok && guest.get(Guest::data + 8) == 128 &&
          guest.get(Guest::data + 12) == 16);
    check(guest.call(device, DEVICE(GetRenderTarget), {1, Guest::out}) == static_cast<std::uint32_t>(D3DERR_NOTFOUND));
}

// The graphics device lost while a film plays: its frames go on being copied without a question, into images that went
// with the device.
void lost_in_a_film() {
    Guest guest;
    const auto device = guest.device(guest.factory());
    const auto plain = [&](std::uint32_t pool) {
        return guest.make(device, DEVICE(CreateOffscreenPlainSurface), {64, 32, D3DFMT_X8R8G8B8, pool, Guest::out, 0});
    };
    const auto frame = plain(D3DPOOL_SYSTEMMEM), shown = plain(D3DPOOL_DEFAULT);
    const auto back = guest.make(device, DEVICE(GetBackBuffer), {0, 0, 0, Guest::out});
    const auto film = [&] {
        check(guest.call(device, DEVICE(UpdateSurface), {frame, 0, shown, 0}) == ok);
        check(guest.call(device, DEVICE(StretchRect), {shown, 0, back, 0, D3DTEXF_NONE}) == ok);
    };
    film();
    const auto lose = [&] {
        guest.renderer = std::make_shared<FakeRenderer>();
        guest.engine->replace_renderer(guest.renderer);
    };
    lose();
    film();
    check(guest.renderer->images >= 2);
    lose();
    check(guest.call(device, DEVICE(StretchRect), {shown, 0, back, 0, D3DTEXF_NONE}) == ok);
    lose();
    check(guest.call(device, DEVICE(ColorFill), {shown, 0, 0x00445566}) == ok);
    lose();
    check(guest.call(device, DEVICE(ColorFill), {back, 0, 0xff112233}) == ok);
    // No picture was shown by this device yet.
    lose();
    const auto whole = guest.make(device, DEVICE(CreateOffscreenPlainSurface),
                                  {64, 32, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, Guest::out, 0});
    check(guest.call(device, DEVICE(GetFrontBufferData), {0, whole}) == device_lost);
}

struct Scene {
    Guest guest;
    std::uint32_t device = guest.device(guest.factory());
    std::uint32_t vertices = guest.make(device, DEVICE(CreateVertexBuffer), {24 * 20,
        D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
        D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1, D3DPOOL_DEFAULT, Guest::out, 0});
    std::uint32_t indices = guest.make(device, DEVICE(CreateIndexBuffer),
                                       {120, 0, D3DFMT_INDEX16, D3DPOOL_MANAGED, Guest::out, 0});

    Scene() {
        check(guest.call(device, DEVICE(SetFVF), {D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1}) == ok);
        check(guest.call(device, DEVICE(SetStreamSource), {0, vertices, 0, 24}) == ok);
        check(guest.call(device, DEVICE(SetIndices), {indices}) == ok);
        check(guest.call(device, DEVICE(BeginScene)) == ok);
    }
    std::uint32_t draw(std::uint32_t first = 0, std::uint32_t triangles = 2) {
        return guest.call(device, DEVICE(DrawPrimitive), {D3DPT_TRIANGLELIST, first, triangles});
    }
    RecordedDraw& last() { return guest.renderer->draws.back(); }
};

void draws() {
    Scene scene;
    auto& [guest, device, vertices, indices] = scene;
    constexpr auto lock = SLOT(IDirect3DVertexBuffer9, Lock);
    constexpr auto unlock = SLOT(IDirect3DVertexBuffer9, Unlock);
    check(guest.call(vertices, lock, {48, 24, Guest::data, D3DLOCK_NOOVERWRITE}) == ok);
    guest.put(guest.get(Guest::data), 0x3f800000);
    check(guest.call(vertices, unlock) == ok && guest.call(vertices, unlock) == invalid_call);
    check(scene.draw(1) == ok);
    const auto first = scene.last();
    check(first.call.vertex_count == 6 && first.call.first == 1 && first.elements.size() == 3 &&
          first.call.streams[0].stride == 24 && first.call.streams[0].identity && first.vertices.size() == 480 &&
          x86_abi::read32(first.vertices, 48) == 0x3f800000 && first.call.targets.depth &&
          first.call.viewport.width == 64);
    check(scene.draw() == ok && scene.last().call.streams[0].revision == first.call.streams[0].revision);
    // A read lock keeps the revision. A write lock changes it at Unlock, and until then the data is transient.
    check(guest.call(vertices, lock, {0, 0, Guest::data, D3DLOCK_READONLY}) == ok && guest.call(vertices,
        unlock) == ok);
    check(scene.draw() == ok && scene.last().call.streams[0].revision == first.call.streams[0].revision);
    check(guest.call(vertices, lock, {0, 0, Guest::data, D3DLOCK_DISCARD}) == ok && scene.draw() == ok &&
          !scene.last().call.streams[0].identity);
    check(guest.call(vertices, unlock) == ok && scene.draw() == ok &&
          scene.last().call.streams[0].revision != first.call.streams[0].revision);
    check(scene.draw(15, 2) == invalid_call && guest.reported("exceed stream 0"));
    check(scene.draw(0, 0) == ok);

    check(guest.call(device, DEVICE(DrawIndexedPrimitive), {D3DPT_TRIANGLESTRIP, 0xffffffff, 1, 8, 6, 4}) == ok);
    const auto indexed = scene.last();
    check(indexed.call.vertex_count == 6 && indexed.call.first == 6 && indexed.call.base_vertex == -1 &&
          indexed.indices.size() == 120 && !indexed.call.indices_32 && indexed.call.index_identity &&
          indexed.call.index_identity != indexed.call.streams[0].identity);
    check(guest.call(device, DEVICE(DrawIndexedPrimitive), {D3DPT_TRIANGLELIST, 0, 0, 8, 57, 2}) == invalid_call);

    // State changes reach the next draw. Repeating a value changes nothing.
    d3d9::Matrix world{2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1};
    guest.place(Guest::data, world);
    check(guest.call(device, DEVICE(SetTransform), {D3DTS_WORLD, Guest::data}) == ok && scene.draw() == ok);
    check(scene.last().constants != first.constants);
    check(guest.call(device, DEVICE(MultiplyTransform), {D3DTS_WORLD, Guest::data}) == ok &&
          guest.call(device, DEVICE(GetTransform), {D3DTS_WORLD, Guest::data + 64}) == ok);
    check(guest.fetch<d3d9::Matrix>(Guest::data + 64)[0] == 4);
    check(guest.call(device, DEVICE(SetRenderState), {D3DRS_ALPHABLENDENABLE, 1}) == ok &&
          guest.call(device, DEVICE(SetRenderState), {D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA}) == ok &&
          scene.draw() == ok);
    check(scene.last().call.output.blend && scene.last().call.output.destination_blend == D3DBLEND_INVSRCALPHA);
    guest.place(Guest::data, std::array{4, 4, 500, 20});
    check(guest.call(device, DEVICE(SetScissorRect), {Guest::data}) == ok &&
          guest.call(device, DEVICE(SetRenderState), {D3DRS_SCISSORTESTENABLE, 1}) == ok && scene.draw() == ok);
    check(scene.last().call.scissor == d3d9::Rect{4, 4, 64, 20});

    // A managed texture uploads with its first draw, and SetLOD limits its sampler.
    const auto texture = guest.make(device, DEVICE(CreateTexture),
                                    {4, 4, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, Guest::out, 0});
    const auto fill = [&](std::uint32_t value) {
        check(guest.call(texture, SLOT(IDirect3DTexture9, LockRect), {0, Guest::data, 0, 0}) == ok);
        guest.put(guest.get(Guest::data + 4), value);
        check(guest.call(texture, SLOT(IDirect3DTexture9, UnlockRect), {0}) == ok);
    };
    fill(7);
    check(guest.call(device, DEVICE(SetTexture), {0, texture}) == ok && scene.draw() == ok);
    const auto image = scene.last().call.textures[0];
    check(image && x86_abi::read32(FakeRenderer::pixels({image})) == 7);
    fill(8); // The binding has not changed, but the contents have.
    check(scene.draw() == ok && scene.last().call.textures[0] == image &&
          x86_abi::read32(FakeRenderer::pixels({image})) == 8);
    check(guest.call(texture, SLOT(IDirect3DTexture9, SetLOD), {1}) == 0 && scene.draw() == ok &&
          scene.last().call.samplers[0].max_mip_level == 1);
    const auto system = guest.make(device, DEVICE(CreateTexture),
                                   {4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, Guest::out, 0});
    check(guest.call(device, DEVICE(SetTexture), {1, system}) == ok && scene.draw() == invalid_call &&
          guest.reported("system memory texture"));
    check(guest.call(device, DEVICE(SetTexture), {1, 0}) == ok);

    // User pointer draws read guest memory and clear the bindings they bypass.
    for (std::uint32_t index = 0; index < 24; ++index) {
        guest.put(Guest::data + 0x400 + index * 4, index);
    }
    guest.place(Guest::data + 0x300, std::array<std::uint16_t, 3>{2, 1, 0});
    check(guest.call(device, DEVICE(DrawIndexedPrimitiveUP), {D3DPT_TRIANGLELIST, 0, 3, 1, Guest::data + 0x300,
                                                              D3DFMT_INDEX16, Guest::data + 0x400, 24}) == ok);
    check(!scene.last().call.streams[0].identity && scene.last().vertices.size() == 72 &&
          scene.last().indices.size() == 6 && x86_abi::read32(scene.last().vertices, 68) == 17);
    check(guest.call(device, DEVICE(GetStreamSource), {0, Guest::out, Guest::data, Guest::data + 4}) == ok &&
          !guest.get(Guest::out) && !guest.get(Guest::data + 4));
    check(guest.call(device, DEVICE(GetIndices), {Guest::out}) == ok && !guest.get(Guest::out));
    check(guest.call(device, DEVICE(DrawPrimitiveUP), {D3DPT_TRIANGLELIST, 1, Guest::data + 0x400, 24}) == ok);
    check(scene.draw() == invalid_call && guest.reported("no buffer"));
    check(guest.call(device, DEVICE(EndScene)) == ok &&
          guest.call(device, DEVICE(DrawPrimitiveUP), {D3DPT_TRIANGLELIST, 1, Guest::data + 0x400,
          24}) == invalid_call);
}

void registers() {
    Scene scene;
    auto& [guest, device, vertices, indices] = scene;
    // Lights, material, clip planes and constants return what was set.
    d3d9::Light light{.type = D3DLIGHT_POINT, .range = 12};
    guest.place(Guest::data, light);
    check(guest.call(device, DEVICE(SetLight), {20, Guest::data}) == ok &&
          guest.call(device, DEVICE(LightEnable), {20, 1}) == ok &&
          guest.call(device, DEVICE(GetLight), {20, Guest::data + 128}) == ok &&
          guest.fetch<d3d9::Light>(Guest::data + 128).range == 12);
    check(guest.call(device, DEVICE(GetLightEnable), {20, Guest::out}) == ok && guest.get(Guest::out) == 128);
    check(guest.call(device, DEVICE(GetLight), {21, Guest::data}) == invalid_call);
    guest.place(Guest::data, std::array{1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f});
    check(guest.call(device, DEVICE(SetVertexShaderConstantF), {254, Guest::data, 2}) == ok &&
          guest.call(device, DEVICE(SetVertexShaderConstantF), {255, Guest::data, 2}) == invalid_call &&
          guest.call(device, DEVICE(GetVertexShaderConstantF), {255, Guest::data + 64, 1}) == ok &&
          guest.fetch<float>(Guest::data + 64) == 5);
    guest.place(Guest::data, std::array{1u, 0u, 7u});
    check(guest.call(device, DEVICE(SetPixelShaderConstantB), {2, Guest::data, 3}) == ok &&
          guest.call(device, DEVICE(GetPixelShaderConstantB), {3, Guest::data + 16, 2}) == ok &&
          guest.get(Guest::data + 16) == 0 && guest.get(Guest::data + 20) == 1);
    check(guest.call(device, DEVICE(SetSamplerState), {257, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}) == ok &&
          guest.call(device, DEVICE(GetSamplerState), {257, D3DSAMP_ADDRESSU, Guest::out}) == ok &&
          guest.get(Guest::out) == D3DTADDRESS_CLAMP);
    check(guest.call(device, DEVICE(SetSamplerState), {16, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP}) == invalid_call);

    // An FVF and its declaration describe each other.
    const auto implied = guest.make(device, DEVICE(GetVertexDeclaration), {Guest::out});
    check(guest.call(implied, SLOT(IDirect3DVertexDeclaration9, GetDeclaration), {Guest::data, Guest::out}) == ok &&
          guest.get(Guest::out) == 4);
    const auto declaration = guest.make(device, DEVICE(CreateVertexDeclaration), {Guest::data, Guest::out});
    check(guest.release(implied) == 0);
    check(guest.call(device, DEVICE(SetVertexDeclaration), {declaration}) == ok &&
          guest.call(device, DEVICE(GetFVF), {Guest::out}) == ok &&
          guest.get(Guest::out) == (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1));
    check(guest.call(device, DEVICE(SetFVF), {0}) == ok && guest.make(device, DEVICE(GetVertexDeclaration),
        {Guest::out}) ==
          declaration && guest.release(declaration) == 1);

    // Shaders keep their code, including comments.
    guest.place(Guest::data, std::array<std::uint32_t, 5>{0xfffe0101, 0x0002fffe, 0xffff, 0x1234, 0x0000ffff});
    const auto shader = guest.make(device, DEVICE(CreateVertexShader), {Guest::data, Guest::out});
    check(guest.call(shader, SLOT(IDirect3DVertexShader9, GetFunction), {0, Guest::out}) == ok &&
        guest.get(Guest::out) == 20);
    check(guest.call(device, DEVICE(CreatePixelShader), {Guest::data, Guest::out}) == invalid_call);
    check(guest.call(device, DEVICE(SetPixelShader), {shader}) == invalid_call);

    // Recording leaves the device unchanged and the block holds its resources.
    const auto texture = guest.make(device, DEVICE(CreateTexture),
                                    {4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, Guest::out, 0});
    const auto state = [&](std::uint32_t selector) {
        check(guest.call(device, DEVICE(GetRenderState), {selector, Guest::out}) == ok);
        return guest.get(Guest::out);
    };
    check(guest.call(device, DEVICE(BeginStateBlock)) == ok && guest.call(device,
        DEVICE(BeginStateBlock)) == invalid_call);
    check(guest.call(device, DEVICE(SetRenderState), {D3DRS_CULLMODE, D3DCULL_NONE}) == ok &&
          guest.call(device, DEVICE(SetTexture), {2, texture}) == ok &&
          guest.call(device, DEVICE(SetVertexShader), {shader}) == ok && state(D3DRS_CULLMODE) == D3DCULL_CCW);
    const auto block = guest.make(device, DEVICE(EndStateBlock), {Guest::out});
    check(guest.release(texture) == 0 && guest.release(shader) == 0);
    check(guest.call(block, SLOT(IDirect3DStateBlock9, Apply)) == ok && state(D3DRS_CULLMODE) == D3DCULL_NONE);
    check(guest.make(device, DEVICE(GetTexture), {2, Guest::out}) == texture && guest.release(texture) == 0);
    check(guest.call(device, DEVICE(SetTexture), {2, 0}) == ok &&
          guest.call(block, SLOT(IDirect3DStateBlock9, Capture)) == ok);
    check(guest.release(texture) == 0 && guest.reported("not a live object")); // Capture dropped the last holder.
    const auto all = guest.make(device, DEVICE(CreateStateBlock), {D3DSBT_ALL, Guest::out});
    check(guest.call(device, DEVICE(SetRenderState), {D3DRS_CULLMODE, D3DCULL_CW}) == ok &&
          guest.call(device, DEVICE(SetVertexShader), {0}) == ok &&
          guest.call(all, SLOT(IDirect3DStateBlock9, Apply)) == ok && state(D3DRS_CULLMODE) == D3DCULL_NONE);
    check(guest.make(device, DEVICE(GetVertexShader), {Guest::out}) == shader && guest.release(shader) == 0);
    check(guest.release(all) == 0 && guest.release(block) == 0);
    check(guest.call(device, DEVICE(SetVertexShader), {0}) == ok && guest.call(device, DEVICE(SetFVF),
        {D3DFVF_XYZ}) == ok);

    // Queries finish when the renderer has.
    check(guest.call(device, DEVICE(CreateQuery), {D3DQUERYTYPE_TIMESTAMP, 0}) ==
          static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE));
    const auto query = guest.make(device, DEVICE(CreateQuery), {D3DQUERYTYPE_OCCLUSION, Guest::out});
    constexpr auto issue = SLOT(IDirect3DQuery9, Issue);
    constexpr auto get_data = SLOT(IDirect3DQuery9, GetData);
    check(guest.call(query, issue, {D3DISSUE_BEGIN}) == ok &&
          guest.call(query, get_data, {Guest::out, 4, 0}) == invalid_call && guest.call(query, issue,
          {D3DISSUE_END}) == ok &&
          guest.call(query, get_data, {Guest::out, 4, D3DGETDATA_FLUSH}) == 1);
    guest.renderer->done = 5;
    check(guest.call(query, get_data, {Guest::out, 4, 0}) == ok && guest.get(Guest::out) == 7);
    // Void methods preserve EAX.
    check(guest.call(device, DEVICE(SetCursorPosition), {1, 2, 0}, 0xfeed) == 0xfeed);
    check(guest.release(query) == 0 && guest.release(declaration) == 0 && guest.release(vertices) == 0 &&
          guest.release(indices) == 0);
}

void presentation() {
    Guest guest;
    const auto factory = guest.factory();
    check(guest.call(factory, SLOT(IDirect3D9, CheckDeviceFormat), {0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0,
        D3DRTYPE_TEXTURE,
                                                                    D3DFMT_DXT5}) == ok);
    check(guest.call(factory, SLOT(IDirect3D9, GetDeviceCaps), {0, D3DDEVTYPE_HAL, Guest::data}) == ok &&
          guest.get(Guest::data) == D3DDEVTYPE_HAL);
    auto wrong = guest.parameters();
    wrong[0] = 100;
    guest.place(Guest::data, wrong);
    check(guest.call(factory, SLOT(IDirect3D9, CreateDevice), {0, D3DDEVTYPE_HAL, window,
        D3DCREATE_HARDWARE_VERTEXPROCESSING,
                                                               Guest::data, Guest::out}) == invalid_call &&
          guest.reported("display mode 100x32"));
    guest.renderer->fail_images = true;
    guest.place(Guest::data, guest.parameters());
    check(guest.call(factory, SLOT(IDirect3D9, CreateDevice), {0, D3DDEVTYPE_HAL, window,
        D3DCREATE_HARDWARE_VERTEXPROCESSING,
                                                               Guest::data, Guest::out}) != ok &&
                                                               !guest.get(Guest::out));
    guest.renderer->fail_images = false;
    check(guest.add_ref(factory) == 2 && guest.release(factory) == 1);

    const auto device = guest.device(factory);
    const auto present = [&] { return guest.call(device, DEVICE(Present), {0, 0, 0, 0}); };
    const auto clear = [&](std::uint32_t color) {
        check(guest.call(device, DEVICE(Clear), {0, 0, D3DCLEAR_TARGET, color, 0, 0}) == ok);
    };
    clear(0xff102030);
    check(present() == ok && guest.frames.size() == 1 && guest.frames[0].width == 64 &&
          guest.frames[0].guest_format == D3DFMT_X8R8G8B8 && x86_abi::read32(guest.frames[0].bgra) == 0xff102030);
    const auto period = std::chrono::nanoseconds(16'666'667);
    check(guest.scheduler->waits == 1 && guest.scheduler->now == period);
    clear(0xff405060);
    check(present() == ok && guest.scheduler->now == 2 * period);
    const auto front = guest.make(device, DEVICE(CreateOffscreenPlainSurface),
                                  {64, 32, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, Guest::out, 0});
    check(guest.call(device, DEVICE(GetFrontBufferData), {0, front}) == ok &&
          guest.call(front, SLOT(IDirect3DSurface9, LockRect), {Guest::data, 0, D3DLOCK_READONLY}) == ok &&
          guest.get(guest.get(Guest::data + 4)) == 0xff405060);

    // The ramp applies to the delivered frame only.
    std::array<std::uint16_t, 768> ramp{};
    ramp.fill(0x8000);
    guest.place(Guest::data, ramp);
    guest.call(device, DEVICE(SetGammaRamp), {0, 0, Guest::data});
    clear(0xff000000);
    check(present() == ok && x86_abi::read32(guest.frames.back().bgra) == 0xff808080);

    // A refused frame loses the device call, and a dead window loses the device.
    guest.accept_frames = false;
    check(present() == device_lost);
    guest.accept_frames = true;
    guest.live = false;
    check(guest.call(device, DEVICE(TestCooperativeLevel)) == device_lost && present() == device_lost);
    guest.live = true;
    check(guest.call(device, DEVICE(BeginScene)) == ok && present() == invalid_call &&
          guest.call(device, DEVICE(EndScene)) == ok);

    // Reset needs every default-pool object gone, then restores the default state.
    const auto buffer = guest.make(device, DEVICE(CreateVertexBuffer), {64, 0, 0, D3DPOOL_DEFAULT, Guest::out, 0});
    check(guest.call(device, DEVICE(SetStreamSource), {0, buffer, 0, 16}) == ok &&
          guest.call(device, DEVICE(SetRenderState), {D3DRS_LIGHTING, 0}) == ok);
    guest.place(Guest::data, guest.parameters(2));
    check(guest.call(device, DEVICE(Reset), {Guest::data}) == invalid_call &&
          guest.call(device, DEVICE(TestCooperativeLevel)) == static_cast<std::uint32_t>(D3DERR_DEVICENOTRESET));
    check(guest.release(buffer) == 0);
    // Without the memory for its images it fails, and the device waits for another one.
    guest.renderer->fail_images = true;
    check(guest.call(device, DEVICE(Reset), {Guest::data}) != ok &&
          guest.call(device, DEVICE(TestCooperativeLevel)) == static_cast<std::uint32_t>(D3DERR_DEVICENOTRESET) &&
          guest.call(device, DEVICE(Clear), {0, 0, D3DCLEAR_TARGET, 0, 0, 0}) == device_lost &&
          present() == device_lost);
    guest.renderer->fail_images = false;
    check(guest.call(device, DEVICE(Reset), {Guest::data}) == ok);
    check(guest.call(device, DEVICE(TestCooperativeLevel)) == ok && !guest.renderer->forgotten.empty() &&
          guest.call(device, DEVICE(GetRenderState), {D3DRS_LIGHTING, Guest::out}) == ok && guest.get(Guest::out) == 1);
    clear(0xff010101);
    check(present() == ok && guest.release(front) == 0 && guest.release(device) == 0 && guest.release(factory) == 0);
    // Invalid guest pointers fail and name the method.
    const auto again = guest.factory();
    check(guest.call(again, SLOT(IDirect3D9, GetDeviceCaps), {0, D3DDEVTYPE_HAL, 0}) == invalid_call &&
          guest.reported("IDirect3D9::GetDeviceCaps"));
}

#else
// The real renderer and programs: a textured and then a diffuse rectangle over a cleared background.
void vulkan_frame() {
    Guest guest;
    const auto device = guest.device(guest.factory());
    check(guest.call(device, DEVICE(Clear), {0, 0, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff203040,
                                             std::bit_cast<std::uint32_t>(1.0f), 0}) == ok);
    const auto buffer = guest.make(device, DEVICE(CreateVertexBuffer), {28 * 8, 0, 0, D3DPOOL_MANAGED, Guest::out, 0});
    check(guest.call(buffer, SLOT(IDirect3DVertexBuffer9, Lock), {0, 0, Guest::data, 0}) == ok);
    auto vertex = guest.get(Guest::data);
    for (const auto [left, color] : {std::pair{0.0f, 0xffffffffu}, std::pair{32.0f, 0xff00ff00u}}) {
        for (const auto [x, y] : {std::pair{0.0f, 0.0f}, std::pair{16.0f, 0.0f}, std::pair{0.0f, 16.0f},
                                  std::pair{16.0f, 16.0f}}) {
            guest.place(vertex, std::array{left + x - 0.5f, y - 0.5f, 0.5f, 1.0f});
            guest.put(vertex + 16, color);
            guest.place(vertex + 20, std::array{x / 16, y / 16});
            vertex += 28;
        }
    }
    check(guest.call(buffer, SLOT(IDirect3DVertexBuffer9, Unlock)) == ok);
    const auto texture = guest.make(device, DEVICE(CreateTexture),
                                    {2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, Guest::out, 0});
    check(guest.call(texture, SLOT(IDirect3DTexture9, LockRect), {0, Guest::data, 0, 0}) == ok);
    const auto bits = guest.get(Guest::data + 4);
    guest.place(bits, std::array{0xffff0000u, 0xff0000ffu});
    guest.place(bits + guest.get(Guest::data), std::array{0xffffff00u, 0xffffffffu});
    check(guest.call(texture, SLOT(IDirect3DTexture9, UnlockRect), {0}) == ok);
    check(guest.call(device, DEVICE(SetFVF), {D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1}) == ok &&
          guest.call(device, DEVICE(SetStreamSource), {0, buffer, 0, 28}) == ok &&
          guest.call(device, DEVICE(SetRenderState), {D3DRS_CULLMODE, D3DCULL_NONE}) == ok &&
          guest.call(device, DEVICE(SetTexture), {0, texture}) == ok && guest.call(device, DEVICE(BeginScene)) == ok);
    check(guest.call(device, DEVICE(DrawPrimitive), {D3DPT_TRIANGLESTRIP, 0, 2}) == ok);
    check(guest.call(device, DEVICE(SetTexture), {0, 0}) == ok &&
          guest.call(device, DEVICE(DrawPrimitive), {D3DPT_TRIANGLESTRIP, 4, 2}) == ok);
    check(guest.call(device, DEVICE(EndScene)) == ok && guest.call(device, DEVICE(Present), {0, 0, 0, 0}) == ok);
    const auto pixel = [&](std::size_t x, std::size_t y) {
        return x86_abi::read32(guest.frames.at(0).bgra, (y * 64 + x) * 4) & 0xffffff;
    };
    check(pixel(3, 3) == 0xff0000);
    check(pixel(12, 3) == 0x0000ff);
    check(pixel(3, 12) == 0xffff00);
    check(pixel(40, 8) == 0x00ff00);
    check(pixel(40, 24) == 0x203040);
    for (const auto& line : guest.reports) {
        std::printf("report: %s\n", line.c_str());
    }
    check(guest.reports.empty());
    guest.bridge.reset();
    guest.validation->require_clean();
}
#endif

} // namespace

int main() {
    struct Test {
        const char* name;
        void (*run)();
    };
    int failures = 0;
#ifdef PIRATES_TEST_GPU
    constexpr std::array tests{Test{"vulkan frame", vulkan_frame}};
#else
    constexpr std::array tests{Test{"method tables", method_tables}, Test{"lifetime", lifetime},
                               Test{"textures", textures}, Test{"surfaces", surfaces},
                               Test{"lost in a film", lost_in_a_film}, Test{"draws", draws},
                               Test{"registers", registers}, Test{"presentation", presentation}};
#endif
    for (const auto& test : tests) {
        try {
            test.run();
            std::printf("ok   %s\n", test.name);
        } catch (const std::exception& error) {
            std::printf("FAIL %s: %s\n", test.name, error.what());
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
