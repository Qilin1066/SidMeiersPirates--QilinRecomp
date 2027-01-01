#include "d3d9_record.hpp"

#include <bit>
#include <cstring>
#include <utility>

namespace pirates::d3d9 {
namespace {

constexpr std::uint32_t object_arena_limit = 4 * 1024 * 1024;
constexpr std::uint32_t adapter_identifier_size = offsetof(D3DADAPTER_IDENTIFIER9, WHQLLevel) + sizeof(std::uint32_t);
constexpr std::uint32_t max_backbuffers = 3;
constexpr std::uint64_t nanos_per_second = 1'000'000'000;

bool supports_iid(GuestInterface type, const Guid& iid) noexcept {
    if (iid == IID_IUnknown) {
        return true;
    }
    const auto resource = [&] { return iid == IID_IDirect3DResource9; };
    const auto base_texture = [&] { return resource() || iid == IID_IDirect3DBaseTexture9; };
    switch (type) {
    case GuestInterface::factory: return iid == IID_IDirect3D9;
    case GuestInterface::device: return iid == IID_IDirect3DDevice9;
    case GuestInterface::surface: return iid == IID_IDirect3DSurface9 || resource();
    case GuestInterface::texture: return iid == IID_IDirect3DTexture9 || base_texture();
    case GuestInterface::cube_texture: return iid == IID_IDirect3DCubeTexture9 || base_texture();
    case GuestInterface::volume_texture: return iid == IID_IDirect3DVolumeTexture9 || base_texture();
    case GuestInterface::vertex_buffer: return iid == IID_IDirect3DVertexBuffer9 || resource();
    case GuestInterface::index_buffer: return iid == IID_IDirect3DIndexBuffer9 || resource();
    case GuestInterface::vertex_declaration: return iid == IID_IDirect3DVertexDeclaration9;
    case GuestInterface::volume: return iid == IID_IDirect3DVolume9;
    case GuestInterface::query: return iid == IID_IDirect3DQuery9;
    case GuestInterface::state_block: return iid == IID_IDirect3DStateBlock9;
    case GuestInterface::vertex_shader: return iid == IID_IDirect3DVertexShader9;
    case GuestInterface::pixel_shader: return iid == IID_IDirect3DPixelShader9;
    case GuestInterface::swap_chain: return iid == IID_IDirect3DSwapChain9;
    case GuestInterface::exports: break;
    }
    return false;
}

Guid read_guid(const GuestMemory& memory, std::uint32_t address) {
    Guid value{};
    std::memcpy(&value, memory.read(address, sizeof(value)).data(), sizeof(value));
    return value;
}

void write_mode(std::span<std::byte> result, const DisplayMode& mode) {
    write32(result, 0, mode.width);
    write32(result, 4, mode.height);
    write32(result, 8, mode.refresh_rate);
    write32(result, 12, mode.format);
}

} // namespace

GuestEngine::GuestEngine(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Renderer> renderer,
                         GuestConfig config)
    : arena_begin_(arena_address), arena_end_(std::uint64_t{arena_address} + arena_size), arena_(0, 0),
      renderer_(std::move(renderer)), config_(std::move(config)) {
    std::uint32_t slots = 0;
    for (std::size_t index = 0; index < guest_interfaces; ++index) {
        vtables_[index] = arena_address + slots * 4;
        slots += guest_slot_count(static_cast<GuestInterface>(index));
    }
    next_object_ = (arena_address + slots * 4 + object_size - 1) & ~(object_size - 1);
    const auto objects_size = std::min(object_arena_limit, arena_size / 8);
    objects_end_ = arena_address + (objects_size & ~(object_size - 1));
    if (!arena_address || arena_address % 4096 || arena_end_ > 0xf1000000u || next_object_ >= objects_end_) {
        throw std::invalid_argument(
            "The full D3D9 bridge requires a page-aligned guest arena with room for its objects");
    }
    if (!renderer_ || (!config_.frame_sink && !config_.image_sink)) {
        throw std::invalid_argument("The full D3D9 bridge requires a renderer and a frame sink");
    }
    arena_ = GuestArena(objects_end_, static_cast<std::uint32_t>(arena_end_ - objects_end_));
    if (config_.record.wanted && config_.record.finished) {
        recorder_ = std::make_unique<Recorder>(*this, config_.record);
    }
}

GuestEngine::~GuestEngine() = default;

std::optional<std::uint32_t> GuestEngine::allocate(std::size_t size) {
    if (const auto address = arena_.allocate(size)) {
        return address;
    }
    constexpr std::uint32_t step = 16u << 20;
    constexpr std::uint32_t most = 512u << 20;
    if (!config_.more_memory || size > most) {
        return std::nullopt;
    }
    const auto more = config_.more_memory(std::max(step, static_cast<std::uint32_t>(size) + 4096));
    if (!more) {
        return std::nullopt;
    }
    arena_.add(more->address, more->size);
    return arena_.allocate(size);
}

std::uint32_t GuestEngine::call(std::uint32_t interface_index, std::uint32_t slot, Args args,
                                const GuestMemory& memory) {
    const GuestThunk thunk{static_cast<GuestInterface>(interface_index), slot};
    const auto name = [&] {
        return text("{}::{}", guest_interface_name(thunk.type), guest_method(thunk).name);
    };
    const bool creates = thunk.type == GuestInterface::exports;
    try {
        if ((thunk.type == GuestInterface::device && slot == PIRATES_SLOT(IDirect3DDevice9, Present)) ||
            (thunk.type == GuestInterface::swap_chain && slot == PIRATES_SLOT(IDirect3DSwapChain9, Present))) {
            return present(thunk.type, args, memory);
        }
        const std::lock_guard lock(dispatch_mutex_);
        return recorder_ ? recorder_->call(thunk, args, memory) : dispatch(thunk, args, memory);
    } catch (const GuestFault& fault) {
        const std::lock_guard lock(dispatch_mutex_);
        const auto& access = fault.access();
        report(text("{}: {} at {}", name(), fault.what(), hex(access ? access->address : 0u)));
        return creates ? 0 : invalid_call;
    } catch (const std::bad_alloc&) {
        const std::lock_guard lock(dispatch_mutex_);
        report(name() + ": out of memory");
        return creates ? 0 : out_of_memory;
    }
}

void GuestEngine::replace_renderer(std::shared_ptr<Renderer> renderer) {
    const std::lock_guard lock(dispatch_mutex_);
    const auto drop = [](Storage& storage) {
        storage.image.reset();
        for (auto& level : storage.contents) {
            if (!level.host_current) { // What was drawn is gone with the device.
                level.bytes.clear();
                level.host_current = true;
            } else if (!level.bytes.empty() && storage.pool == D3DPOOL_MANAGED) {
                level.dirty = full_box(level.layout);
            }
        }
    };
    for (const auto& [address, object] : objects_) {
        switch (object->type) {
        case GuestInterface::surface:
        case GuestInterface::volume: drop(static_cast<Surface&>(*object).own); break;
        case GuestInterface::texture:
        case GuestInterface::cube_texture:
        case GuestInterface::volume_texture: drop(static_cast<Texture&>(*object).storage); break;
        case GuestInterface::swap_chain: static_cast<SwapChain&>(*object).front.reset(); break;
        case GuestInterface::query: {
            auto& query = static_cast<Query&>(*object);
            query.occlusion = query.mark = 0;
            query.building = false;
            break;
        }
        case GuestInterface::device: {
            auto& device = static_cast<Device&>(*object);
            device.textures = {};
            device.call = {};
            device.lost = true;
            device.invalidate();
            break;
        }
        default: break;
        }
    }
    ++texture_epoch_;
    renderer_ = std::move(renderer);
}

// The length of the programs' part, the programs, and the renderer's part.
std::vector<std::byte> GuestEngine::save_programs() {
    const std::lock_guard lock(dispatch_mutex_);
    const auto programs = programs_.save();
    const auto pipelines = renderer_->save_pipelines();
    const auto size = static_cast<std::uint32_t>(programs.size());
    std::vector<std::byte> result(sizeof(size));
    std::memcpy(result.data(), &size, sizeof(size));
    result.insert(result.end(), programs.begin(), programs.end());
    result.insert(result.end(), pipelines.begin(), pipelines.end());
    return result;
}

void GuestEngine::load_programs(std::span<const std::byte> saved) {
    std::uint32_t size = 0;
    if (saved.size() >= sizeof(size)) {
        std::memcpy(&size, saved.data(), sizeof(size));
        saved = saved.subspan(sizeof(size));
    }
    if (size > saved.size()) {
        size = 0;
        saved = {};
    }
    const std::lock_guard lock(dispatch_mutex_);
    programs_.load(saved.first(size));
    programs_.load_known();
    // The player's own first, and then what the game is known to need.
    saved = saved.subspan(size);
    std::uint32_t mark = 0;
    if (saved.size() >= sizeof(mark)) {
        std::memcpy(&mark, saved.data(), sizeof(mark));
    }
    std::vector<std::byte> pipelines(sizeof(mark));
    std::memcpy(pipelines.data(), &saved_pipelines_mark, sizeof(mark));
    if (mark == saved_pipelines_mark) {
        pipelines.assign(saved.begin(), saved.end());
    }
    const auto known = std::as_bytes(known_pipeline_words());
    pipelines.insert(pipelines.end(), known.begin(), known.end());
    renderer_->prepare_pipelines(pipelines,
                                 [this](std::uint64_t identity) { return programs_.find(identity); });
}

void GuestEngine::report(std::string text) {
    constexpr std::size_t max_reports = 4096;
    if (!config_.report || reported_.size() == max_reports) {
        return;
    }
    const auto [entry, added] = reported_.insert(std::move(text));
    if (added) {
        config_.report(*entry);
    }
}

std::uint32_t GuestEngine::refuse(std::string text, std::uint32_t result) {
    report(std::move(text));
    return result;
}

std::span<std::byte> GuestEngine::output(const GuestMemory& memory, std::uint32_t address, std::size_t size) const {
    if (address < objects_end_ && std::uint64_t{address} + size > arena_begin_) {
        throw GuestFault("D3D9 output overlaps its objects", {GuestAccess::write, address, size});
    }
    return memory.write(address, size);
}

void GuestEngine::store(const GuestMemory& memory, std::uint32_t address, std::uint32_t value) const {
    write32(output(memory, address, 4), 0, value);
}

std::uint32_t GuestEngine::publish(std::unique_ptr<Object> object, const GuestMemory& memory) {
    if (!vtables_written_) {
        for (std::size_t index = 0; index < guest_interfaces; ++index) {
            const auto type = static_cast<GuestInterface>(index);
            const auto slots = guest_slot_count(type);
            const auto table = memory.write(vtables_[index], std::size_t{slots} * 4);
            for (std::uint32_t slot = 0; slot < slots; ++slot) {
                write32(table, std::size_t{slot} * 4,
                        config_.method_address ? config_.method_address(type, slot) : guest_token(type, slot));
            }
        }
        vtables_written_ = true;
    }
    const bool fresh = next_object_ != objects_end_;
    if (!fresh && free_objects_.empty()) {
        throw std::bad_alloc();
    }
    // Retired addresses are reused as late as possible, so that stale guest pointers fail instead of aliasing.
    const auto address = fresh ? next_object_ : free_objects_.front();
    const auto bytes = memory.write(address, object_size);
    std::ranges::fill(bytes, std::byte{});
    write32(bytes, 0, vtables_[static_cast<std::size_t>(object->type)]);
    object->address = address;
    const auto parent = object->refs ? object->device : 0u;
    const auto place = (address - arena_begin_) / object_size;
    if (place >= places_.size()) {
        places_.resize(std::size_t{place} + 256);
    }
    places_[place] = object.get();
    objects_.emplace(address, std::move(object));
    if (fresh) {
        next_object_ += object_size;
    } else {
        free_objects_.pop_front();
    }
    if (parent) {
        ++objects_.at(parent)->refs;
    }
    return address;
}

Texture* GuestEngine::texture(const Device& device, std::uint32_t address) const noexcept {
    for (const auto type : {GuestInterface::texture, GuestInterface::cube_texture, GuestInterface::volume_texture}) {
        if (auto* const found = child<Texture>(device, address, type)) {
            return found;
        }
    }
    return nullptr;
}

Object& GuestEngine::owner(Object& object) const {
    if (object.type == GuestInterface::surface || object.type == GuestInterface::volume) {
        const auto& surface = static_cast<const Surface&>(object);
        if (surface.texture_level) {
            return *objects_.at(surface.container);
        }
    }
    return object;
}

std::uint32_t GuestEngine::add_ref(Object& object) {
    auto& target = owner(object);
    if (!target.refs++ && target.device) {
        ++objects_.at(target.device)->refs;
    }
    return target.refs;
}

std::uint32_t GuestEngine::release(Object& object) {
    auto& target = owner(object);
    if (!target.refs) {
        return 0;
    }
    const auto refs = --target.refs;
    if (!refs) {
        if (target.type == GuestInterface::device) {
            destroy_device(static_cast<Device&>(target));
            return 0;
        }
        const auto device = target.device;
        if (!target.pins) {
            destroy(target.address);
        }
        if (device) {
            release(*objects_.at(device));
        }
    }
    return refs;
}

void GuestEngine::pin(std::uint32_t address) {
    if (address) {
        ++owner(object_at(address)).pins;
    }
}

void GuestEngine::unpin(std::uint32_t address) {
    if (!address) {
        return;
    }
    auto& target = owner(object_at(address));
    if (!--target.pins && !target.refs) {
        destroy(target.address);
    }
}

void GuestEngine::destroy(std::uint32_t address) {
    auto node = objects_.extract(address);
    if (node.empty()) {
        return;
    }
    auto& object = *node.mapped();
    if (recorder_) {
        recorder_->forget(address);
    }
    places_[(address - arena_begin_) / object_size] = nullptr;
    switch (object.type) {
    case GuestInterface::surface:
    case GuestInterface::volume:
        release_locks(static_cast<Surface&>(object).own);
        break;
    case GuestInterface::texture:
    case GuestInterface::cube_texture:
    case GuestInterface::volume_texture: {
        auto& texture = static_cast<Texture&>(object);
        release_locks(texture.storage);
        for (const auto level : texture.children) {
            if (recorder_) {
                recorder_->forget(level);
            }
            places_[(level - arena_begin_) / object_size] = nullptr;
            objects_.erase(level);
            free_objects_.push_back(level);
        }
        break;
    }
    case GuestInterface::vertex_buffer:
    case GuestInterface::index_buffer: {
        const auto& buffer = static_cast<const Buffer&>(object);
        renderer_->forget_buffer(buffer.identity);
        arena_.release(buffer.bits);
        break;
    }
    case GuestInterface::query:
        if (const auto count = static_cast<const Query&>(object).occlusion) {
            renderer_->forget_occlusion(count);
        }
        break;
    case GuestInterface::state_block:
        for (const auto held : static_cast<const SavedState&>(object).held) {
            unpin(held);
        }
        break;
    default: break;
    }
    free_objects_.push_back(address);
}

void GuestEngine::destroy_device(Device& device) {
    // Every remaining child has only internal references.
    device.refs = 1;
    drop_recording(device);
    unbind_registers(device);
    release_frame_buffers(device);
    for (const auto& [fvf, declaration] : device.fvf_declarations) {
        unpin(declaration);
    }
    std::vector<std::uint32_t> remaining;
    for (const auto& [address, object] : objects_) {
        if (object->device == device.address) {
            remaining.push_back(address);
        }
    }
    if (!remaining.empty()) {
        throw std::logic_error("A D3D9 device retired with live children");
    }
    const auto factory = device.factory;
    ++generation_;
    destroy(device.address);
    release(*objects_.at(factory));
}

// Stores an object in a guest output pointer and adds the caller's reference.
std::uint32_t GuestEngine::give(const GuestMemory& memory, std::uint32_t destination, std::uint32_t address) {
    store(memory, destination, address);
    if (address) {
        add_ref(*objects_.at(address));
    }
    return ok;
}

std::uint32_t GuestEngine::query_interface(Object& object, Args args, const GuestMemory& memory) {
    const auto iid = read_guid(memory, args[1]);
    if (!supports_iid(object.type, iid)) {
        store(memory, args[2], 0);
        return static_cast<std::uint32_t>(E_NOINTERFACE);
    }
    return give(memory, args[2], object.address);
}

std::uint32_t GuestEngine::private_data(Object& object, std::uint32_t operation, Args args, const GuestMemory& memory) {
    const auto key = read_guid(memory, args[1]);
    if (operation == PIRATES_SLOT(IDirect3DResource9, SetPrivateData)) {
        if (args[4]) {
            return refuse("SetPrivateData: interface pointers are not supported");
        }
        const auto bytes = memory.read(args[2], args[3]);
        object.private_data.insert_or_assign(key, std::vector(bytes.begin(), bytes.end()));
        return ok;
    }
    const auto entry = object.private_data.find(key);
    if (entry == object.private_data.end()) {
        return static_cast<std::uint32_t>(D3DERR_NOTFOUND);
    }
    if (operation == PIRATES_SLOT(IDirect3DResource9, FreePrivateData)) {
        object.private_data.erase(entry);
        return ok;
    }
    const auto& bytes = entry->second;
    const auto capacity = read32(memory.read(args[3], 4));
    store(memory, args[3], static_cast<std::uint32_t>(bytes.size()));
    if (!args[2]) {
        return ok;
    }
    if (capacity < bytes.size()) {
        return static_cast<std::uint32_t>(D3DERR_MOREDATA);
    }
    std::ranges::copy(bytes, output(memory, args[2], bytes.size()).begin());
    return ok;
}

// The methods of IDirect3DResource9 other than GetType.
std::uint32_t GuestEngine::resource_method(Object& object, std::uint32_t slot, Args args, const GuestMemory& memory) {
    switch (slot) {
    case PIRATES_SLOT(IDirect3DResource9, GetDevice): return give(memory, args[1], object.device);
    case PIRATES_SLOT(IDirect3DResource9, SetPrivateData):
    case PIRATES_SLOT(IDirect3DResource9, GetPrivateData):
    case PIRATES_SLOT(IDirect3DResource9, FreePrivateData): return private_data(object, slot, args, memory);
    case PIRATES_SLOT(IDirect3DResource9, SetPriority): return std::exchange(object.priority, args[1]);
    case PIRATES_SLOT(IDirect3DResource9, GetPriority): return object.priority;
    default: return invalid_call;
    }
}

std::uint32_t GuestEngine::dispatch(GuestThunk thunk, Args args, const GuestMemory& memory) {
    if (thunk.type == GuestInterface::exports) {
        return (args[0] & 0x7fffffffu) == D3D_SDK_VERSION ? publish(std::make_unique<Factory>(), memory) : 0;
    }
    auto* const object = find<Object>(args[0], thunk.type);
    if (!object) {
        const auto stale = text("{}::{}: {} is not a live object", guest_interface_name(thunk.type),
                                       guest_method(thunk).name, hex(args[0]));
        return refuse(stale, thunk.slot == 1 || thunk.slot == 2 ? 0 : invalid_call);
    }
    switch (thunk.slot) {
    case 0: return query_interface(*object, args, memory);
    case 1: return add_ref(*object);
    case 2: return release(*object);
    default: break;
    }
    switch (thunk.type) {
    case GuestInterface::factory: return factory_method(static_cast<Factory&>(*object), thunk.slot, args, memory);
    case GuestInterface::device: return device_method(static_cast<Device&>(*object), thunk.slot, args, memory);
    case GuestInterface::surface:
    case GuestInterface::volume: return surface_method(static_cast<Surface&>(*object), thunk.slot, args, memory);
    case GuestInterface::texture:
    case GuestInterface::cube_texture:
    case GuestInterface::volume_texture:
        return texture_method(static_cast<Texture&>(*object), thunk.slot, args, memory);
    case GuestInterface::vertex_buffer:
    case GuestInterface::index_buffer: return buffer_method(static_cast<Buffer&>(*object), thunk.slot, args, memory);
    case GuestInterface::vertex_declaration:
        return declaration_method(static_cast<Declaration&>(*object), thunk.slot, args, memory);
    case GuestInterface::query: return query_method(static_cast<Query&>(*object), thunk.slot, args, memory);
    case GuestInterface::state_block:
        return saved_state_method(static_cast<SavedState&>(*object), thunk.slot, args, memory);
    case GuestInterface::vertex_shader:
    case GuestInterface::pixel_shader: return shader_method(static_cast<Shader&>(*object), thunk.slot, args, memory);
    case GuestInterface::swap_chain:
        return swap_chain_method(static_cast<SwapChain&>(*object), thunk.slot, args, memory);
    case GuestInterface::exports: break;
    }
    return invalid_call;
}

// ---- Factory

bool GuestEngine::adapter_format(std::uint32_t format) const noexcept {
    return (config_.current_mode && config_.current_mode->format == format) ||
           std::ranges::find(config_.display_modes, format, &DisplayMode::format) !=
               config_.display_modes.end();
}

bool GuestEngine::renderable(std::uint32_t format) const {
    const auto info = format_info(format);
    return info && !info->depth &&
           renderer_->supports_image({.width = 16, .height = 16, .format = format, .render_target = true});
}

bool GuestEngine::depth_format(std::uint32_t format) const {
    const auto info = format_info(format);
    return info && info->depth &&
           renderer_->supports_image({.width = 16, .height = 16, .format = format, .depth_stencil = true});
}

std::uint32_t GuestEngine::factory_method(Factory& factory, std::uint32_t slot, Args args, const GuestMemory& memory) {
    if (slot == PIRATES_SLOT(IDirect3D9, GetAdapterCount)) {
        return 1;
    }
    if (slot == PIRATES_SLOT(IDirect3D9, RegisterSoftwareDevice)) {
        return refuse("RegisterSoftwareDevice is not supported");
    }
    const bool primary = args[1] == D3DADAPTER_DEFAULT;
    if (slot == PIRATES_SLOT(IDirect3D9, GetAdapterModeCount)) {
        return primary ? static_cast<std::uint32_t>(
            std::ranges::count(config_.display_modes, args[2], &DisplayMode::format)) : 0u;
    }
    if (slot == PIRATES_SLOT(IDirect3D9, GetAdapterMonitor)) {
        constexpr std::uint32_t primary_monitor = 0x00010001;
        return primary ? primary_monitor : 0;
    }
    if (!primary) {
        return invalid_call;
    }
    switch (slot) {
    case PIRATES_SLOT(IDirect3D9, GetAdapterIdentifier): {
        const auto identifier = output(memory, args[3], adapter_identifier_size);
        std::ranges::fill(identifier, std::byte{});
        const auto length = std::min({config_.adapter.description.size(), config_.adapter.description.find('\0'),
                                      sizeof(D3DADAPTER_IDENTIFIER9::Description) - 1});
        std::memcpy(identifier.data() + offsetof(D3DADAPTER_IDENTIFIER9, Description),
                    config_.adapter.description.data(), length);
        write32(identifier, offsetof(D3DADAPTER_IDENTIFIER9, VendorId), config_.adapter.vendor_id);
        write32(identifier, offsetof(D3DADAPTER_IDENTIFIER9, DeviceId), config_.adapter.device_id);
        return ok;
    }
    case PIRATES_SLOT(IDirect3D9, EnumAdapterModes): {
        auto index = args[3];
        for (const auto& mode : config_.display_modes) {
            if (mode.format == args[2] && !index--) {
                write_mode(output(memory, args[4], sizeof(D3DDISPLAYMODE)), mode);
                return ok;
            }
        }
        return invalid_call;
    }
    case PIRATES_SLOT(IDirect3D9, GetAdapterDisplayMode): {
        const auto result = output(memory, args[2], sizeof(D3DDISPLAYMODE));
        if (!config_.current_mode) {
            return not_available;
        }
        write_mode(result, *config_.current_mode);
        return ok;
    }
    case PIRATES_SLOT(IDirect3D9, CreateDevice): return create_device(factory, args, memory);
    default: break;
    }
    if (args[2] < D3DDEVTYPE_HAL || args[2] > D3DDEVTYPE_NULLREF) {
        return static_cast<std::uint32_t>(D3DERR_INVALIDDEVICE);
    }
    if (args[2] != D3DDEVTYPE_HAL) {
        return not_available;
    }
    switch (slot) {
    case PIRATES_SLOT(IDirect3D9, CheckDeviceType): {
        const auto target = args[4] == D3DFMT_UNKNOWN && args[5] ? args[3] : args[4];
        return adapter_format(args[3]) && renderable(target) ? ok : not_available;
    }
    case PIRATES_SLOT(IDirect3D9, CheckDeviceFormat): return check_resource_format(args);
    case PIRATES_SLOT(IDirect3D9, CheckDeviceMultiSampleType):
        if (args[5] > D3DMULTISAMPLE_16_SAMPLES) {
            return invalid_call;
        }
        if (args[5] != D3DMULTISAMPLE_NONE || (!renderable(args[3]) && !depth_format(args[3]))) {
            return not_available;
        }
        if (args[6]) {
            store(memory, args[6], 1);
        }
        return ok;
    case PIRATES_SLOT(IDirect3D9, CheckDepthStencilMatch):
        return adapter_format(args[3]) && renderable(args[4]) && depth_format(args[5]) ? ok : not_available;
    case PIRATES_SLOT(IDirect3D9, CheckDeviceFormatConversion):
        return args[3] == args[4] || (renderable(args[3]) && renderable(args[4])) ? ok : not_available;
    case PIRATES_SLOT(IDirect3D9, GetDeviceCaps): return write_caps(args[3], memory);
    default: return invalid_call;
    }
}

std::uint32_t GuestEngine::write_caps(std::uint32_t destination, const GuestMemory& memory) const {
    write_device_caps(output(memory, destination, device_caps_size).first<device_caps_size>());
    return ok;
}

// The static answer, narrowed to what the running Vulkan device offers.
std::uint32_t GuestEngine::check_resource_format(Args args) const {
    const auto status = check_format(args[3], args[4], args[5], args[6]);
    if (static_cast<std::int32_t>(status) < 0) {
        return status;
    }
    ImageDesc probe{.width = 16, .height = 16, .format = args[6],
                    .render_target = (args[4] & D3DUSAGE_RENDERTARGET) != 0,
                    .depth_stencil = (args[4] & D3DUSAGE_DEPTHSTENCIL) != 0};
    if (args[5] == D3DRTYPE_CUBETEXTURE) {
        probe.kind = ImageKind::cube;
    } else if (args[5] == D3DRTYPE_VOLUME || args[5] == D3DRTYPE_VOLUMETEXTURE) {
        probe.kind = ImageKind::volume;
        probe.depth = 4;
    }
    return renderer_->supports_image(probe) ? status : not_available;
}

bool GuestEngine::window_live(std::uint32_t window) const {
    return window && (!config_.window_is_live || config_.window_is_live(window));
}

// Validates a request and resolves its defaults in place.
std::uint32_t GuestEngine::check_parameters(PresentParameters& parameters, std::uint32_t focus_window) {
    auto& value = parameters;
    const auto window = value.window ? value.window : focus_window;
    constexpr std::uint32_t known_flags = D3DPRESENTFLAG_LOCKABLE_BACKBUFFER | D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL |
                                          D3DPRESENTFLAG_DEVICECLIP | D3DPRESENTFLAG_VIDEO;
    if (value.swap_effect < D3DSWAPEFFECT_DISCARD || value.swap_effect > D3DSWAPEFFECT_COPY ||
        value.count > max_backbuffers || (value.swap_effect == D3DSWAPEFFECT_COPY && value.count > 1)) {
        return refuse(text("CreateDevice: swap effect {} with {} backbuffers", value.swap_effect, value.count));
    }
    if (value.multisample || value.multisample_quality) {
        return refuse(text("CreateDevice: multisample type {}", value.multisample), not_available);
    }
    if (value.flags & ~known_flags) {
        return refuse("CreateDevice: presentation flags " + hex(value.flags));
    }
    if (value.interval != D3DPRESENT_INTERVAL_DEFAULT && value.interval != D3DPRESENT_INTERVAL_ONE &&
        value.interval != D3DPRESENT_INTERVAL_IMMEDIATE) {
        return refuse("CreateDevice: presentation interval " + hex(value.interval));
    }
    value.count = std::max(value.count, 1u);
    if (value.windowed) {
        if (value.refresh) {
            return invalid_call;
        }
        if (value.format == D3DFMT_UNKNOWN && config_.current_mode) {
            value.format = config_.current_mode->format;
        }
        if (!value.width || !value.height) {
            const auto extent = config_.client_extent ? config_.client_extent(window) : std::nullopt;
            if (!extent || !extent->width || !extent->height) {
                return refuse("CreateDevice: the window extent for a zero backbuffer size is unknown");
            }
            value.width = value.width ? value.width : extent->width;
            value.height = value.height ? value.height : extent->height;
        }
    } else {
        if (!window_live(window)) {
            return refuse("CreateDevice: fullscreen window " + hex(window) + " is not a live top-level window");
        }
        const auto mode = std::ranges::find_if(config_.display_modes, [&](const DisplayMode& candidate) {
            return candidate.width == value.width && candidate.height == value.height &&
                   (!value.refresh || candidate.refresh_rate == value.refresh);
        });
        if (mode == config_.display_modes.end()) {
            return refuse(text("CreateDevice: display mode {}x{} at {} Hz is not advertised", value.width,
                                      value.height, value.refresh));
        }
        if (value.format == D3DFMT_UNKNOWN) {
            return invalid_call;
        }
    }
    if (!Frame::bgra_size(value.width, value.height) || !renderable(value.format)) {
        return refuse("CreateDevice: backbuffer format " + hex(value.format), not_available);
    }
    if (value.automatic_depth && !depth_format(value.depth_format)) {
        return refuse("CreateDevice: depth format " + hex(value.depth_format), not_available);
    }
    return ok;
}

std::uint32_t GuestEngine::create_device(Factory& factory, Args args, const GuestMemory& memory) {
    store(memory, args[6], 0);
    if (args[2] != D3DDEVTYPE_HAL) {
        return refuse(text("CreateDevice: device type {}", args[2]), not_available);
    }
    constexpr std::uint32_t processing = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_HARDWARE_VERTEXPROCESSING |
                                         D3DCREATE_MIXED_VERTEXPROCESSING;
    constexpr std::uint32_t known = processing | D3DCREATE_FPU_PRESERVE | D3DCREATE_MULTITHREADED |
        D3DCREATE_DISABLE_DRIVER_MANAGEMENT | D3DCREATE_NOWINDOWCHANGES; // The caps offer no pure device.
    if ((args[4] & ~known) || std::popcount(args[4] & processing) != 1) {
        return refuse("CreateDevice: behavior flags " + hex(args[4]));
    }
    PresentParameters parameters{};
    std::memcpy(&parameters, memory.read(args[5], sizeof(parameters)).data(), sizeof(parameters));
    if (const auto status = check_parameters(parameters, args[3]); status != ok) {
        return status;
    }
    auto created = std::make_unique<Device>();
    created->factory = factory.address;
    created->creation = {args[1], args[2], args[3], args[4]};
    created->software_vertices = (args[4] & D3DCREATE_SOFTWARE_VERTEXPROCESSING) != 0;
    const auto address = publish(std::move(created), memory);
    add_ref(factory);
    auto& device = *find<Device>(address, GuestInterface::device);
    std::uint32_t status{};
    try {
        status = configure(device, parameters, memory);
    } catch (...) {
        destroy_device(device);
        throw;
    }
    if (status != ok) {
        destroy_device(device);
        return status;
    }
    std::memcpy(output(memory, args[5], sizeof(parameters)).data(), &parameters, sizeof(parameters));
    store(memory, args[6], address);
    return ok;
}

// Creates the implicit swap chain and depth buffer, and resets every register.
std::uint32_t GuestEngine::configure(Device& device, const PresentParameters& parameters, const GuestMemory& memory) {
    const auto attach = [&](const ImageDesc& description, bool lockable, std::uint32_t usage,
                            std::uint32_t container) -> std::pair<std::uint32_t, std::uint32_t> {
        auto surface = std::make_unique<Surface>(GuestInterface::surface);
        surface->refs = 0;
        surface->pins = 1;
        surface->device = device.address;
        surface->container = container;
        const auto status = make_storage(surface->own, description, 1, usage, D3DPOOL_DEFAULT, lockable, "backbuffer");
        return status == ok ? std::pair{ok, publish(std::move(surface), memory)} : std::pair{status, 0u};
    };
    const ImageDesc color{.width = parameters.width, .height = parameters.height, .format = parameters.format,
                          .render_target = true};
    auto created = std::make_unique<SwapChain>();
    created->refs = 0;
    created->pins = 1;
    created->device = device.address;
    created->parameters = parameters;
    if (config_.picture_size) {
        config_.picture_size(parameters.width, parameters.height);
    }
    created->front = renderer_->create_image(color);
    if (!created->front) {
        return refuse("CreateDevice: no image for the front buffer", out_of_memory);
    }
    device.chain = publish(std::move(created), memory);
    auto& chain = *find<SwapChain>(device.chain, GuestInterface::swap_chain);
    for (std::uint32_t index = 0; index < parameters.count; ++index) {
        const auto [status, surface] = attach(color, (parameters.flags & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) != 0,
                                              D3DUSAGE_RENDERTARGET, chain.address);
        if (status != ok) {
            return status;
        }
        chain.backbuffers.push_back(surface);
    }
    if (parameters.automatic_depth) {
        const ImageDesc depth{.width = parameters.width, .height = parameters.height,
                              .format = parameters.depth_format, .depth_stencil = true};
        const auto [status, surface] = attach(depth, false, D3DUSAGE_DEPTHSTENCIL, 0);
        if (status != ok) {
            return status;
        }
        device.automatic_depth = surface;
    }
    device.registers = default_registers(parameters.automatic_depth != 0);
    device.inside_scene = false;
    bind_target(device, device.targets[0], chain.backbuffers.front());
    bind_target(device, device.depth, device.automatic_depth);
    reset_view(device);
    device.invalidate();

    refresh_start_ = config_.scheduler ? config_.scheduler->elapsed() : std::chrono::nanoseconds{};
    ++generation_;
    return ok;
}

void GuestEngine::bind_target(Device& device, std::uint32_t& slot, std::uint32_t address) {
    pin(address);
    unpin(std::exchange(slot, address));
    device.targets_changed = true;
    device.output_changed = true;
}

// SetRenderTarget zero covers the whole target with the viewport and scissor.
void GuestEngine::reset_view(Device& device) {
    auto& surface = *find<Surface>(device.targets[0], GuestInterface::surface);
    const auto& layout = storage(surface).at(surface.face, surface.level).layout;
    device.registers.viewport = {0, 0, layout.width, layout.height, 0, 1};
    device.registers.scissor = {0, 0, static_cast<std::int32_t>(layout.width),
                                static_cast<std::int32_t>(layout.height)};
    device.programs_changed = true;
}

void GuestEngine::release_frame_buffers(Device& device) {
    for (auto& target : device.targets) {
        bind_target(device, target, 0);
    }
    bind_target(device, device.depth, 0);
    device.call.targets = {};
    unpin(std::exchange(device.automatic_depth, 0u));
    if (auto* const chain = find<SwapChain>(device.chain, GuestInterface::swap_chain)) {
        for (const auto surface : std::exchange(chain->backbuffers, {})) {
            unpin(surface);
        }
    }
    unpin(std::exchange(device.chain, 0u));
}

std::uint32_t GuestEngine::reset(Device& device, std::uint32_t address, const GuestMemory& memory) {
    PresentParameters parameters{};
    std::memcpy(&parameters, memory.read(address, sizeof(parameters)).data(), sizeof(parameters));
    if (const auto status = check_parameters(parameters, device.creation[2]); status != ok) {
        device.lost = true;
        return status;
    }
    for (const auto& [object_address, object] : objects_) {
        if (object->device != device.address || !object->refs) {
            continue;
        }
        bool blocks = object->type == GuestInterface::swap_chain;
        if (object->type == GuestInterface::surface) {
            const auto& surface = static_cast<const Surface&>(*object);
            blocks = !surface.texture_level && surface.own.pool == D3DPOOL_DEFAULT;
        } else if (object->type == GuestInterface::texture || object->type == GuestInterface::cube_texture ||
                   object->type == GuestInterface::volume_texture) {
            blocks = static_cast<const Texture&>(*object).storage.pool == D3DPOOL_DEFAULT;
        } else if (object->type == GuestInterface::vertex_buffer || object->type == GuestInterface::index_buffer) {
            blocks = static_cast<const Buffer&>(*object).pool == D3DPOOL_DEFAULT;
        }
        if (blocks) {
            device.lost = true;
            const auto* const held = object->type == GuestInterface::swap_chain ? nullptr : texture(device, object_address);
            const auto size = held ? held->storage.description : ImageDesc{};
            return refuse(text("Reset: the guest still holds a default-pool {} ({}x{}, format {}, {} references)",
                               guest_interface_name(object->type), size.width, size.height, size.format,
                               object->refs));
        }
    }
    drop_recording(device);
    unbind_registers(device);
    release_frame_buffers(device);
    const auto status = configure(device, parameters, memory);
    device.lost = status != ok;
    if (status == ok) {
        std::memcpy(output(memory, address, sizeof(parameters)).data(), &parameters, sizeof(parameters));
    }
    return status;
}

// ---- Swap chain and presentation

std::uint32_t GuestEngine::swap_chain_method(SwapChain& chain, std::uint32_t slot, Args args,
                                             const GuestMemory& memory) {
    auto& device = *find<Device>(chain.device, GuestInterface::device);
    switch (slot) {
    case PIRATES_SLOT(IDirect3DSwapChain9, GetFrontBufferData): return front_buffer(chain, args[1]);
    case PIRATES_SLOT(IDirect3DSwapChain9, GetBackBuffer): return backbuffer(chain, args[1], args[2], args[3], memory);
    case PIRATES_SLOT(IDirect3DSwapChain9, GetRasterStatus): return raster_status(device, args[1], memory);
    case PIRATES_SLOT(IDirect3DSwapChain9, GetDisplayMode): return display_mode(chain, args[1], memory);
    case PIRATES_SLOT(IDirect3DSwapChain9, GetDevice): return give(memory, args[1], chain.device);
    case PIRATES_SLOT(IDirect3DSwapChain9, GetPresentParameters):
        std::memcpy(output(memory, args[1], sizeof(PresentParameters)).data(), &chain.parameters,
                    sizeof(PresentParameters));
        return ok;
    default: return invalid_call;
    }
}

std::uint32_t GuestEngine::backbuffer(SwapChain& chain, std::uint32_t index, std::uint32_t type,
                                      std::uint32_t destination, const GuestMemory& memory) {
    if (index >= chain.backbuffers.size() || type != D3DBACKBUFFER_TYPE_MONO) {
        store(memory, destination, 0);
        return invalid_call;
    }
    return give(memory, destination, chain.backbuffers[index]);
}

std::uint32_t GuestEngine::display_mode(const SwapChain& chain, std::uint32_t destination,
                                        const GuestMemory& memory) const {
    const auto result = output(memory, destination, sizeof(D3DDISPLAYMODE));
    const auto& parameters = chain.parameters;
    if (parameters.windowed) {
        if (!config_.current_mode) {
            return not_available;
        }
        write_mode(result, *config_.current_mode);
        return ok;
    }
    const auto mode = std::ranges::find_if(config_.display_modes, [&](const DisplayMode& candidate) {
        return candidate.width == parameters.width && candidate.height == parameters.height &&
               (!parameters.refresh || candidate.refresh_rate == parameters.refresh);
    });
    write_mode(result, {parameters.width, parameters.height, mode->refresh_rate, mode->format});
    return ok;
}

// The beam follows the host's clock. Without one, each query advances it, so that polling loops reach both phases.
std::uint32_t GuestEngine::raster_status(Device& device, std::uint32_t destination, const GuestMemory& memory) {
    const auto height = find<SwapChain>(device.chain, GuestInterface::swap_chain)->parameters.height;
    constexpr std::uint32_t step = 16;
    constexpr std::uint32_t blank_lines = 48;
    const auto lines = height + blank_lines;
    if (config_.clock) {
        const std::int64_t rate = config_.current_mode && config_.current_mode->refresh_rate
            ? config_.current_mode->refresh_rate : 60;
        const auto period = static_cast<std::int64_t>(nanos_per_second) / rate;
        const auto phase = config_.clock().count() % period;
        device.scanline = static_cast<std::uint32_t>(std::max<std::int64_t>(phase, 0) * lines / period) % lines;
    } else {
        device.scanline = (device.scanline + step) % lines;
    }
    const bool blank = device.scanline >= height;
    const auto result = output(memory, destination, 8);
    write32(result, 0, blank);
    write32(result, 4, blank ? 0 : device.scanline);
    return ok;
}

std::uint32_t GuestEngine::front_buffer(SwapChain& chain, std::uint32_t destination) {
    auto& device = *find<Device>(chain.device, GuestInterface::device);
    auto* const surface = child<Surface>(device, destination, GuestInterface::surface);
    if (!surface) {
        return invalid_call;
    }
    auto& target = storage(*surface);
    auto& level = target.at(surface->face, surface->level);
    const auto& parameters = chain.parameters;
    if (target.pool == D3DPOOL_DEFAULT || target.description.format != D3DFMT_A8R8G8B8 || level.mapped ||
        level.layout.width != parameters.width || level.layout.height != parameters.height) {
        return refuse("GetFrontBufferData: needs an unlocked system A8R8G8B8 surface of the same size");
    }
    if (!chain.front) { // Gone with a lost device.
        return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    }
    std::vector<std::byte> pixels(std::size_t{parameters.width} * parameters.height *
                                  format_info(parameters.format)->block_bytes);
    if (const auto status = renderer_->read_image({chain.front}, pixels); status != ok) {
        return status;
    }
    level.bytes.resize(level.layout.bytes);
    level.host_current = true;
    const auto size = *Frame::bgra_size(parameters.width, parameters.height);
    return convert_to_bgra(parameters.format, pixels, std::span(level.bytes).first(size)) ? ok : invalid_call;
}

// The copy that a sink without the renderer's images gets.
std::uint32_t GuestEngine::read_frame(Device& device, SwapChain& chain, Frame& frame) {
    const auto& parameters = chain.parameters;
    auto& surface = *find<Surface>(chain.backbuffers.front(), GuestInterface::surface);
    const auto size = *Frame::bgra_size(parameters.width, parameters.height);
    frame.width = parameters.width;
    frame.height = parameters.height;
    frame.guest_format = parameters.format;
    frame.bgra.resize(size);
    const auto pixel = surface.own.format.block_bytes;
    std::uint32_t status{};
    if (parameters.format == D3DFMT_X8R8G8B8 || parameters.format == D3DFMT_A8R8G8B8) {
        status = renderer_->read_image(surface.own.view(0, 0), frame.bgra);
    } else {
        scratch_.resize(std::size_t{parameters.width} * parameters.height * pixel);
        status = renderer_->read_image(surface.own.view(0, 0), scratch_);
        if (status == ok && !convert_to_bgra(parameters.format, scratch_, frame.bgra)) {
            return refuse("Present: backbuffer format " + hex(parameters.format));
        }
    }
    if (status != ok) {
        return refuse("Present: the renderer failed to read the backbuffer with " + hex(status), status);
    }
    renderer_->flush();
    if (device.gamma && !parameters.windowed) {
        const auto& ramp = *device.gamma;
        for (std::size_t offset = 0; offset < size; offset += 4) {
            for (std::size_t channel = 0; channel < 3; ++channel) {
                auto& value = frame.bgra[offset + channel];
                value = static_cast<std::byte>(ramp[(2 - channel) * 256 + std::to_integer<std::size_t>(value)] >> 8);
            }
        }
    }
    return ok;
}

std::uint32_t GuestEngine::capture(GuestInterface type, Args args, const GuestMemory& memory, PresentWork& work) {
    const std::lock_guard lock(dispatch_mutex_);
    SwapChain* chain{};
    if (type == GuestInterface::swap_chain) {
        chain = find<SwapChain>(args[0], type);
    } else if (const auto* device = find<Device>(args[0], type)) {
        chain = find<SwapChain>(device->chain, GuestInterface::swap_chain);
        if (!chain) {
            return static_cast<std::uint32_t>(D3DERR_DEVICELOST); // After a failed Reset.
        }
    }
    if (!chain) {
        return invalid_call;
    }
    auto& device = *find<Device>(chain->device, GuestInterface::device);
    const auto& parameters = chain->parameters;
    if (device.inside_scene) {
        return invalid_call;
    }
    if (device.lost || (!parameters.windowed && !window_live(parameters.window ? parameters.window
                                                                                : device.creation[2]))) {
        return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    }
    if (args.size() > 5 && args[5]) {
        return refuse("Present: flags " + hex(args[5]));
    }
    for (const auto address : {args[1], args[2]}) {
        if (!address) {
            continue;
        }
        Rect rect{};
        static_assert(sizeof(rect) == 16);
        std::memcpy(&rect, memory.read(address, sizeof(rect)).data(), sizeof(rect));
        if (rect.left || rect.top || std::bit_cast<std::uint32_t>(rect.right) != parameters.width ||
            std::bit_cast<std::uint32_t>(rect.bottom) != parameters.height) {
            return refuse("Present: partial source or destination rectangles are not supported");
        }
    }
    const auto window = parameters.window ? parameters.window : device.creation[2];
    if ((args[3] && args[3] != window) || args[4]) {
        return refuse("Present: another window or a dirty region is not supported");
    }
    auto& surface = *find<Surface>(chain->backbuffers.front(), GuestInterface::surface);
    if (surface.own.at(0, 0).mapped) {
        return invalid_call;
    }
    if (config_.image_sink) {
        auto& image = work.image;
        image.color = surface.own.view(0, 0);
        image.width = parameters.width;
        image.height = parameters.height;
        if (auto* const depth = find<Surface>(device.depth, GuestInterface::surface)) {
            const auto& pixels = storage(*depth);
            if (pixels.description.width == image.width && pixels.description.height == image.height) {
                image.depth = pixels.image;
            }
        }
        for (std::size_t index = 0; index < work.gamma.size(); ++index) {
            work.gamma[index] = device.gamma && !parameters.windowed
                ? (*device.gamma)[index] : static_cast<std::uint16_t>(index % 256 * 257);
        }
        image.gamma_changed = std::exchange(device.gamma_changed, false);
        image.waits = parameters.interval != D3DPRESENT_INTERVAL_IMMEDIATE;
    } else if (const auto status = read_frame(device, *chain, work.frame); status != ok) {
        return status;
    }
    work.chain = chain->address;
    work.generation = generation_;
    work.paced = config_.scheduler && parameters.interval != D3DPRESENT_INTERVAL_IMMEDIATE;
    if (work.paced) {
        std::uint64_t rate = parameters.refresh;
        if (!rate) {
            const auto mode = std::ranges::find_if(config_.display_modes, [&](const DisplayMode& candidate) {
                return candidate.width == parameters.width && candidate.height == parameters.height;
            });
            rate = !parameters.windowed && mode != config_.display_modes.end() ? mode->refresh_rate
                 : config_.current_mode ? config_.current_mode->refresh_rate : 0u;
        }
        rate = rate ? rate : 60u;
        work.period = std::chrono::nanoseconds(
            static_cast<std::chrono::nanoseconds::rep>((nanos_per_second + rate - 1) / rate));
        work.start = refresh_start_;
    }
    if (recorder_) {
        recorder_->finish_frame(device, *chain, memory);
    }
    return ok;
}

bool GuestEngine::deliver(PresentWork& work) {
    if (!config_.image_sink) {
        return config_.frame_sink(std::move(work.frame));
    }
    const FinishedFrame frame{work.image.color, work.image.depth, work.gamma, work.image.gamma_changed,
                              work.image.width, work.image.height, work.image.waits};
    return config_.image_sink(frame);
}

std::uint32_t GuestEngine::present(GuestInterface type, Args args, const GuestMemory& memory) {
    const std::lock_guard delivery(present_mutex_);
    if (delivering_) {
        return invalid_call;
    }
    PresentWork work;
    if (const auto status = capture(type, args, memory, work); status != ok) {
        return status;
    }
    if (work.paced && paced_generation_ != work.generation) {
        // The virtual refresh starts again with each device and Reset.
        paced_generation_ = work.generation;
        next_refresh_ = work.start + work.period;
    }
    delivering_ = true;
    bool delivered = false;
    try {
        if (!work.paced) {
            delivered = deliver(work);
        } else if (const auto reached = await_refresh()) {
            delivered = deliver(work);
            if (delivered) {
                const auto accepted = std::max(*reached, config_.scheduler->elapsed());
                next_refresh_ = accepted > std::chrono::nanoseconds::max() - work.period
                    ? std::nullopt : std::optional{accepted + work.period};
            }
        }
    } catch (const std::bad_alloc&) {
        delivering_ = false;
        throw;
    } catch (...) {
        // A failed consumer cannot acknowledge the guest's frame.
    }
    delivering_ = false;
    if (!delivered) {
        return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
    }
    finish_present(work);
    return ok;
}

std::optional<std::chrono::nanoseconds> GuestEngine::await_refresh() {
    if (!next_refresh_) {
        return {};
    }
    auto& scheduler = *config_.scheduler;
    auto current = scheduler.elapsed();
    if (current < std::chrono::nanoseconds::zero()) {
        return {};
    }
    if (current < *next_refresh_) {
        if (!scheduler.wait_until(*next_refresh_)) {
            return {};
        }
        current = scheduler.elapsed();
    }
    return current >= *next_refresh_ ? std::optional{current} : std::nullopt;
}

// Rotates the buffers after an accepted frame. A copy swap effect keeps the backbuffer contents.
void GuestEngine::finish_present(const PresentWork& work) {
    const std::lock_guard lock(dispatch_mutex_);
    auto* const chain = find<SwapChain>(work.chain, GuestInterface::swap_chain);
    if (!chain || generation_ != work.generation) {
        return;
    }
    auto& device = *find<Device>(chain->device, GuestInterface::device);
    const auto& parameters = chain->parameters;
    auto& first = find<Surface>(chain->backbuffers.front(), GuestInterface::surface)->own;
    if (parameters.swap_effect == D3DSWAPEFFECT_COPY) {
        const Rect full{0, 0, static_cast<std::int32_t>(parameters.width),
                        static_cast<std::int32_t>(parameters.height)};
        if (const auto status = renderer_->copy_image(first.view(0, 0), full, {chain->front}, full, CopyFilter::point);
            status != ok) {
            report("Present: the renderer failed to update the front buffer with " + hex(status));
        }
        return;
    }
    auto retired = std::move(chain->front);
    chain->front = std::move(first.image);
    for (std::size_t index = 0; index < chain->backbuffers.size(); ++index) {
        auto& current = find<Surface>(chain->backbuffers[index], GuestInterface::surface)->own;
        const bool last = index + 1 == chain->backbuffers.size();
        current.image = last ? std::move(retired)
                             : std::move(find<Surface>(chain->backbuffers[index + 1],
                                 GuestInterface::surface)->own.image);
        current.at(0, 0).host_current = false;
    }
    device.targets_changed = true;
}

// ---- Construction

std::shared_ptr<Engine> make_guest_engine(std::uint32_t arena_address, std::uint32_t arena_size,
                                                   std::shared_ptr<Renderer> renderer, GuestConfig config) {
    return std::make_shared<GuestEngine>(arena_address, arena_size, std::move(renderer), std::move(config));
}

} // namespace pirates::d3d9
