// This project's Direct3D 9: the front end in a guest memory of its own, over the Vulkan renderer.
#include "player.hpp"

#include "d3d9_abi.hpp"
#include "d3d9_device.hpp"
#include "d3d9_guest.hpp"
#include "d3d9_guest_engine.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace replay {
namespace {

using namespace pirates::d3d9; // Its own names win over those.
namespace d3d9 = pirates::d3d9;
namespace slots = d3d9::slots;
using d3d9::GuestInterface;

constexpr std::uint32_t memory_base = 0x10000000;
constexpr std::uint32_t scratch_size = 64u << 20; // A call's structures and results.
constexpr std::uint32_t arena_base = memory_base + scratch_size;
constexpr std::uint32_t arena_size = 1024u << 20;

class Memory final : public d3d9::GuestMemory {
public:
    // Calloc: pages nobody touches cost nothing.
    Memory() : bytes_(static_cast<std::byte*>(std::calloc(std::size_t{scratch_size} + arena_size, 1))) {
        if (!bytes_) {
            throw Failure("no memory for the front end");
        }
    }
    ~Memory() override { std::free(bytes_); }
    std::span<const std::byte> read(std::uint32_t address, std::size_t size) const override { return write(address, size); }
    std::span<std::byte> write(std::uint32_t address, std::size_t size) const override {
        if (size && (address < memory_base || std::uint64_t{address} + size > std::uint64_t{arena_base} + arena_size)) {
            throw d3d9::GuestFault("an address outside the recording's memory", {d3d9::GuestAccess::read, address, size});
        }
        return {bytes_ + (address - memory_base), size};
    }

private:
    std::byte* bytes_;
};

void report(std::string_view line) {
    std::printf("  ours: %.*s\n", static_cast<int>(line.size()), line.data());
}

// One for all recordings: the presenter leaves NVIDIA's devices to the end of the process, and the driver has no
// more than about seventy.
struct Graphics {
    Graphics() {
        qilin::gfx::Config config;
        vulkan.join(config);
        std::string why;
        presenter = qilin::gfx::Presenter::create(config, &why);
        if (!presenter || !vulkan.start(*presenter, report, &why)) {
            throw Failure("the renderer cannot start: " + why);
        }
    }
    ~Graphics() {
        vulkan.stop();
        presenter->finish();
    }
    std::unique_ptr<qilin::gfx::Presenter> presenter;
    qilin::gfx::D3D9Device vulkan;
};

Graphics& graphics() {
    static Graphics instance;
    return instance;
}

class OwnDevice final : public Device {
public:
    OwnDevice(std::uint32_t width, std::uint32_t height, std::uint32_t format, std::uint32_t behavior) {
        d3d9::GuestConfig guest;
        guest.display_modes = {{width, height, 60, format}};
        guest.current_mode = guest.display_modes.front();
        guest.image_sink = [](const d3d9::FinishedFrame&) { return true; };
        guest.report = report;
        engine_ = d3d9::make_guest_engine(arena_base, arena_size,
                                          {std::shared_ptr<void>(), &graphics().vulkan.renderer()}, guest);
        const std::array version{std::uint32_t{D3D_SDK_VERSION}};
        const auto factory = engine_->call(0, 0, version, memory_);
        d3d9::PresentParameters parameters{};
        parameters.width = width;
        parameters.height = height;
        parameters.format = format;
        parameters.count = 1;
        parameters.swap_effect = D3DSWAPEFFECT_DISCARD;
        parameters.window = 1;
        parameters.windowed = 1;
        const auto at = scratch(std::as_bytes(std::span(&parameters, 1)));
        const auto result_at = scratch(4);
        const std::array create{factory, 0u, std::uint32_t{D3DDEVTYPE_HAL}, 1u, behavior, at, result_at};
        const auto status = engine_->call(static_cast<std::uint32_t>(GuestInterface::factory),
                                          PIRATES_SLOT(IDirect3D9, CreateDevice), create, memory_);
        if (status) {
            throw Failure("this project's CreateDevice failed with " + hresult(status));
        }
        device_ = d3d9::read32(memory_.read(result_at, 4));
    }

    std::uint32_t call(std::uint32_t type, std::uint32_t slot, std::uint32_t object, std::span<const Arg> args) override {
        scratch_used_ = 0;
        std::array<std::uint32_t, 12> words{object ? find(object) : device_};
        std::uint32_t fresh{};
        std::uint32_t id{};
        const Arg* output{};
        std::uint32_t output_at{};
        for (std::size_t index = 0; index < args.size(); ++index) {
            const auto& arg = args[index];
            auto& word = words[index + 1];
            switch (arg.kind) {
            case Arg::Kind::value: word = arg.value; break;
            case Arg::Kind::object:
                word = find(arg.value);
                if (!word) {
                    return d3d9::invalid_call;
                }
                break;
            case Arg::Kind::bytes: word = scratch(arg.bytes); break;
            case Arg::Kind::output:
                word = output_at = scratch(arg.result.size());
                output = &arg;
                break;
            case Arg::Kind::created:
                word = fresh = scratch(4);
                id = arg.value;
                break;
            case Arg::Kind::null: break;
            }
        }
        const auto result = engine_->call(type, slot, std::span(words).first(args.size() + 1), memory_);
        if (output) {
            std::ranges::copy(memory_.read(output_at, output->result.size()), output->result.begin());
        }
        if (const auto address = fresh ? d3d9::read32(memory_.read(fresh, 4)) : 0u) {
            if (const auto old = std::exchange(objects_[id], address)) {
                release(old);
            }
            types_[address] = created_type(type, slot);
        }
        return result;
    }
    void forget(std::uint32_t object) override {
        if (const auto entry = objects_.find(object); entry != objects_.end()) {
            release(entry->second);
            objects_.erase(entry);
        }
    }
    Locked lock(std::uint32_t type, std::uint32_t object, std::uint32_t face, std::uint32_t level,
                const std::array<std::uint32_t, 6>* box, std::uint32_t flags) override {
        scratch_used_ = 0;
        const bool volume = type == static_cast<std::uint32_t>(GuestInterface::volume_texture);
        const auto locked = scratch(12);
        const auto area = box ? scratch(std::as_bytes(std::span(*box)).first(volume ? 24 : 16)) : 0u;
        auto args = place(type, object, face, level);
        for (const auto word : {locked, area, flags}) {
            args.push_back(word);
        }
        if (engine_->call(type, lock_slot(type), args, memory_) != d3d9::ok) {
            return {};
        }
        const auto words = memory_.read(locked, 12);
        const auto address = d3d9::read32(words, volume ? 8 : 4);
        return {memory_.write(address, 1).data(), d3d9::read32(words), volume ? d3d9::read32(words, 4) : 0};
    }
    void unlock(std::uint32_t type, std::uint32_t object, std::uint32_t face, std::uint32_t level) override {
        engine_->call(type, lock_slot(type) + 1, place(type, object, face, level), memory_);
    }
    std::byte* lock_buffer(std::uint32_t type, std::uint32_t object, std::uint32_t offset, std::uint32_t size,
                           std::uint32_t flags) override {
        scratch_used_ = 0;
        const auto result = scratch(4);
        const std::array args{find(object), offset, size, result, flags};
        if (engine_->call(type, PIRATES_SLOT(IDirect3DVertexBuffer9, Lock), args, memory_) != d3d9::ok) {
            return nullptr;
        }
        return memory_.write(d3d9::read32(memory_.read(result, 4)), 1).data();
    }
    void unlock_buffer(std::uint32_t type, std::uint32_t object) override {
        const std::array args{find(object)};
        engine_->call(type, PIRATES_SLOT(IDirect3DVertexBuffer9, Unlock), args, memory_);
    }
    std::string name() const override { return graphics().presenter->device_name() + ", Vulkan"; }

private:
    static std::uint32_t lock_slot(std::uint32_t type) {
        return type == static_cast<std::uint32_t>(GuestInterface::surface) ? PIRATES_SLOT(IDirect3DSurface9, LockRect)
                                                                           : PIRATES_SLOT(IDirect3DTexture9, LockRect);
    }
    // What a method that makes an object makes, by the interfaces' numbers.
    static std::uint32_t created_type(std::uint32_t type, std::uint32_t slot) {
        if (type != static_cast<std::uint32_t>(GuestInterface::device)) {
            return static_cast<std::uint32_t>(GuestInterface::surface);
        }
        const auto made = [&] {
            switch (slot) {
            case PIRATES_SLOT(IDirect3DDevice9, CreateTexture): return GuestInterface::texture;
            case PIRATES_SLOT(IDirect3DDevice9, CreateCubeTexture): return GuestInterface::cube_texture;
            case PIRATES_SLOT(IDirect3DDevice9, CreateVolumeTexture): return GuestInterface::volume_texture;
            case PIRATES_SLOT(IDirect3DDevice9, CreateVertexBuffer): return GuestInterface::vertex_buffer;
            case PIRATES_SLOT(IDirect3DDevice9, CreateIndexBuffer): return GuestInterface::index_buffer;
            case PIRATES_SLOT(IDirect3DDevice9, CreateVertexDeclaration): return GuestInterface::vertex_declaration;
            case PIRATES_SLOT(IDirect3DDevice9, CreateVertexShader): return GuestInterface::vertex_shader;
            case PIRATES_SLOT(IDirect3DDevice9, CreatePixelShader): return GuestInterface::pixel_shader;
            case PIRATES_SLOT(IDirect3DDevice9, CreateStateBlock):
            case PIRATES_SLOT(IDirect3DDevice9, EndStateBlock): return GuestInterface::state_block;
            default: return GuestInterface::surface;
            }
        };
        return static_cast<std::uint32_t>(made());
    }
    std::vector<std::uint32_t> place(std::uint32_t type, std::uint32_t object, std::uint32_t face, std::uint32_t level) const {
        std::vector<std::uint32_t> args{find(object)};
        if (type == static_cast<std::uint32_t>(GuestInterface::cube_texture)) {
            args.push_back(face);
        }
        if (type != static_cast<std::uint32_t>(GuestInterface::surface)) {
            args.push_back(level);
        }
        return args;
    }
    void release(std::uint32_t address) {
        const std::array args{address};
        engine_->call(types_.at(address), 2, args, memory_);
    }
    std::uint32_t find(std::uint32_t object) const {
        const auto entry = objects_.find(object);
        return entry == objects_.end() ? 0 : entry->second;
    }
    std::uint32_t scratch(std::size_t size) {
        const auto address = memory_base + static_cast<std::uint32_t>(scratch_used_);
        scratch_used_ += (size + 15) & ~std::size_t{15};
        if (scratch_used_ > scratch_size) {
            throw Failure("a call with more data than expected");
        }
        return address;
    }
    std::uint32_t scratch(std::span<const std::byte> bytes) {
        const auto address = scratch(bytes.size());
        std::ranges::copy(bytes, memory_.write(address, bytes.size()).begin());
        return address;
    }

    Memory memory_;
    std::size_t scratch_used_{};
    std::shared_ptr<d3d9::Engine> engine_;
    std::uint32_t device_{};
    std::map<std::uint32_t, std::uint32_t> objects_; // The recording's identities to this front end's.
    std::map<std::uint32_t, std::uint32_t> types_;
};

} // namespace

std::unique_ptr<Device> make_own_device(std::uint32_t width, std::uint32_t height, std::uint32_t format,
                                        std::uint32_t behavior) {
    return std::make_unique<OwnDevice>(width, height, format, behavior);
}

} // namespace replay
