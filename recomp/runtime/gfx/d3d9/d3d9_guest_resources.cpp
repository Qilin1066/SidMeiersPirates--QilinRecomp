#include "d3d9_guest_engine.hpp"

#include <atomic>
#include <cstring>
#include <utility>

namespace pirates::d3d9 {
namespace {

constexpr std::uint32_t lockable_depth_16 = D3DFMT_D16_LOCKABLE;
constexpr std::uint32_t lockable_depth_32 = D3DFMT_D32F_LOCKABLE;

ImageKind image_kind(GuestInterface type) noexcept {
    switch (type) {
    case GuestInterface::cube_texture: return ImageKind::cube;
    case GuestInterface::volume_texture: return ImageKind::volume;
    default: return ImageKind::flat;
    }
}

std::uint32_t resource_type(const Storage& storage) noexcept {
    switch (storage.description.kind) {
    case ImageKind::cube: return D3DRTYPE_CUBETEXTURE;
    case ImageKind::volume: return D3DRTYPE_VOLUMETEXTURE;
    default: return D3DRTYPE_TEXTURE;
    }
}

// Reads a D3DRECT-shaped or D3DBOX region. Nullopt reports an empty or out-of-range one.
std::optional<Box> read_region(const GuestMemory& memory, std::uint32_t address, const LevelLayout& layout,
                               const FormatInfo& format, bool volume) {
    if (!address) {
        return full_box(layout);
    }
    const auto words = memory.read(address, volume ? 24u : 16u);
    Box box{read32(words), read32(words, 4), read32(words, 8), read32(words, 12)};
    if (volume) {
        box.front = read32(words, 16);
        box.back = read32(words, 20);
    }
    const auto unit = format.block_extent;
    const auto aligned = [unit](std::uint32_t value, std::uint32_t limit) { return value % unit == 0 ||
        value == limit; };
    // Negative coordinates are out of range as unsigned values.
    if (box.left >= box.right || box.top >= box.bottom || box.front >= box.back || box.right > layout.width ||
        box.bottom > layout.height || box.back > layout.depth || box.left % unit || box.top % unit ||
        !aligned(box.right, layout.width) || !aligned(box.bottom, layout.height)) {
        return std::nullopt;
    }
    return box;
}

Rect rect_of(const Box& box) noexcept {
    return {static_cast<std::int32_t>(box.left), static_cast<std::int32_t>(box.top),
            static_cast<std::int32_t>(box.right), static_cast<std::int32_t>(box.bottom)};
}

ImageRegion region_of(const Box& box, std::uint32_t unit) noexcept {
    const auto extent = [unit](std::uint32_t size) { return (size + unit - 1) / unit * unit; };
    return {box.left, box.top, box.front, extent(box.right - box.left), extent(box.bottom - box.top),
            box.back - box.front};
}

// Copies the rows of a box between two buffers with the same pitches.
void copy_box(std::span<const std::byte> source, std::span<std::byte> destination, const BoxBytes& bytes,
              const LevelLayout& layout) {
    for (std::uint32_t slice = 0; slice < bytes.slices; ++slice) {
        const auto start = std::size_t{slice} * layout.slice_pitch;
        if (bytes.row == layout.row_pitch) {
            std::memcpy(destination.data() + start, source.data() + start, bytes.row * bytes.rows);
            continue;
        }
        for (std::uint32_t row = 0; row < bytes.rows; ++row) {
            const auto offset = start + std::size_t{row} * layout.row_pitch;
            std::memcpy(destination.data() + offset, source.data() + offset, bytes.row);
        }
    }
}

} // namespace

// ---- Creation

std::uint32_t GuestEngine::make_storage(Storage& storage, const ImageDesc& description, std::uint32_t levels,
                                        std::uint32_t usage, std::uint32_t pool, bool lockable,
                                        std::string_view purpose) {
    const auto info = format_info(description.format);
    if (!info) {
        return refuse(text("{}: format {} is not supported", purpose, hex(description.format)), not_available);
    }
    if (pool != D3DPOOL_SCRATCH && pool != D3DPOOL_SYSTEMMEM && !renderer_->supports_image(description)) {
        return refuse(text("{}: the renderer has no {}x{}x{} image of format {} with usage {}", purpose,
                                  description.width, description.height, description.depth, hex(description.format),
                                  hex(usage)), not_available);
    }
    storage.description = description;
    storage.format = *info;
    storage.usage = usage;
    storage.pool = pool;
    storage.levels = levels;
    storage.lockable = lockable;
    storage.contents.resize(std::size_t{storage.faces()} * levels);
    for (std::uint32_t level = 0; level < levels; ++level) {
        const auto layout = level_layout(description, level);
        if (!layout) {
            return refuse(text("{}: level {} has no layout", purpose, level));
        }
        for (std::uint32_t face = 0; face < storage.faces(); ++face) {
            storage.at(face, level).layout = *layout;
        }
    }
    if (pool == D3DPOOL_DEFAULT) {
        storage.image = renderer_->create_image(description);
        if (!storage.image) {
            return refuse(text("{}: no memory for a {}x{} image", purpose, description.width,
                description.height),
                          static_cast<std::uint32_t>(D3DERR_OUTOFVIDEOMEMORY));
        }
    }
    return ok;
}

std::uint32_t GuestEngine::create_texture(Device& device, GuestInterface type, Args args, const GuestMemory& memory) {
    // The three signatures differ only in their extents.
    const auto kind = image_kind(type);
    const std::size_t extents = kind == ImageKind::volume ? 3 : (kind == ImageKind::cube ? 1 : 2);
    ImageDesc description{.kind = kind, .width = args[1], .height = args[extents > 1 ? 2 : 1],
                          .depth = extents > 2 ? args[3] : 1u};
    const auto tail = args.subspan(1 + extents);
    auto levels = tail[0];
    const auto usage = tail[1];
    description.format = tail[2];
    const auto pool = tail[3];
    const auto destination = tail[4];
    store(memory, destination, 0);
    const auto name = guest_interface_name(type);
    constexpr std::uint32_t known_usage = D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_DYNAMIC |
                                          D3DUSAGE_AUTOGENMIPMAP | D3DUSAGE_SOFTWAREPROCESSING | D3DUSAGE_WRITEONLY;
    constexpr std::uint32_t targets = D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL;
    if (!description.width || !description.height || !description.depth || tail[5] || (usage & ~known_usage) ||
        pool > D3DPOOL_SCRATCH || (usage & targets) == targets || ((usage & targets) && pool != D3DPOOL_DEFAULT) ||
        ((usage & D3DUSAGE_DYNAMIC) && (pool == D3DPOOL_MANAGED || (usage & targets)))) {
        return refuse(text("Create {}: {}x{}x{} usage {} pool {}", name, description.width, description.height,
                                  description.depth, hex(usage), pool));
    }
    description.render_target = (usage & D3DUSAGE_RENDERTARGET) != 0;
    description.depth_stencil = (usage & D3DUSAGE_DEPTHSTENCIL) != 0;
    const auto full = full_mip_count(description.width, description.height, description.depth);
    if (levels > full) {
        return refuse(text("Create {}: {} levels exceed the chain of {}", name, levels, full));
    }
    levels = levels ? levels : full;
    description.levels = levels;
    auto created = std::make_unique<Texture>(type);
    if (usage & D3DUSAGE_AUTOGENMIPMAP) {
        if (args[1 + extents] > 1 || pool == D3DPOOL_SYSTEMMEM || pool == D3DPOOL_SCRATCH) {
            return invalid_call;
        }
        levels = description.levels = 1; // CheckDeviceFormat answers D3DOK_NOAUTOGEN for every format.
    }
    const auto status = make_storage(created->storage, description, levels, usage, pool,
                                     pool != D3DPOOL_DEFAULT || (usage & D3DUSAGE_DYNAMIC), name);
    if (status != ok) {
        return status;
    }
    created->device = device.address;
    created->children.reserve(created->storage.contents.size());
    store(memory, destination, publish(std::move(created), memory));
    return ok;
}

std::uint32_t GuestEngine::create_surface(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory) {
    const bool plain = slot == PIRATES_SLOT(IDirect3DDevice9, CreateOffscreenPlainSurface);
    const bool depth = slot == PIRATES_SLOT(IDirect3DDevice9, CreateDepthStencilSurface);
    const auto destination = args[plain ? 5 : 7];
    store(memory, destination, 0);
    const auto pool = plain ? args[4] : static_cast<std::uint32_t>(D3DPOOL_DEFAULT);
    if (!args[1] || !args[2] || args[plain ? 6 : 8] || pool > D3DPOOL_SCRATCH || pool == D3DPOOL_MANAGED) {
        return refuse(text("Create surface: {}x{} in pool {}", args[1], args[2], pool));
    }
    if (!plain && (args[4] || args[5])) {
        return refuse(text("Create surface: multisample type {}", args[4]), not_available);
    }
    const ImageDesc description{.width = args[1], .height = args[2], .format = args[3],
                                .render_target = !plain && !depth, .depth_stencil = depth};
    const auto usage = plain ? 0u : static_cast<std::uint32_t>(depth ? D3DUSAGE_DEPTHSTENCIL : D3DUSAGE_RENDERTARGET);
    const bool lockable = plain || (depth ? args[3] == lockable_depth_16 ||
        args[3] == lockable_depth_32 : args[6] != 0);
    auto created = std::make_unique<Surface>(GuestInterface::surface);
    const auto status = make_storage(created->own, description, 1, usage, pool, lockable,
                                     plain ? "CreateOffscreenPlainSurface"
                                           : (depth ? "CreateDepthStencilSurface" : "CreateRenderTarget"));
    if (status != ok) {
        return status;
    }
    created->device = device.address;
    store(memory, destination, publish(std::move(created), memory));
    return ok;
}

std::uint32_t GuestEngine::create_buffer(Device& device, GuestInterface type, Args args, const GuestMemory& memory) {
    const bool indices = type == GuestInterface::index_buffer;
    const auto size = args[1];
    const auto usage = args[2];
    const auto pool = args[4];
    store(memory, args[5], 0);
    if (!size || args[6] || pool > D3DPOOL_SCRATCH || ((usage & D3DUSAGE_DYNAMIC) && pool == D3DPOOL_MANAGED) ||
        (indices && args[3] != D3DFMT_INDEX16 && args[3] != D3DFMT_INDEX32)) {
        return refuse(text("Create {}: {} bytes, usage {}, format {}, pool {}", guest_interface_name(type), size,
                                  hex(usage), hex(args[3]), pool));
    }
    const auto bits = allocate(size);
    if (!bits) {
        return refuse(text("Create {}: the guest arena has no room for {} bytes", guest_interface_name(type),
            size),
                      out_of_memory);
    }
    try {
        std::ranges::fill(memory.write(*bits, size), std::byte{});
        auto created = std::make_unique<Buffer>(type);
        created->device = device.address;
        created->size = size;
        created->usage = usage;
        created->pool = pool;
        created->format = args[3];
        created->bits = *bits;
        // The renderer knows buffers by it, whichever engine made them.
        static std::atomic<std::uint64_t> last_identity;
        created->identity = ++last_identity;
        store(memory, args[5], publish(std::move(created), memory));
    } catch (...) {
        arena_.release(*bits);
        throw;
    }
    return ok;
}

// ---- Object methods

std::uint32_t GuestEngine::describe_level(const Storage& storage, std::uint32_t level, std::uint32_t destination,
                                          const GuestMemory& memory) const {
    if (level >= storage.levels) {
        return invalid_call;
    }
    const auto& layout = storage.contents[level].layout;
    const bool volume = storage.description.kind == ImageKind::volume;
    const auto result = output(memory, destination, volume ? 28u : 32u);
    write32(result, 0, storage.description.format);
    write32(result, 4, static_cast<std::uint32_t>(volume ? D3DRTYPE_VOLUME : D3DRTYPE_SURFACE));
    write32(result, 8, storage.usage);
    write32(result, 12, storage.pool);
    if (volume) {
        write32(result, 16, layout.width);
        write32(result, 20, layout.height);
        write32(result, 24, layout.depth);
    } else {
        write32(result, 16, D3DMULTISAMPLE_NONE);
        write32(result, 20, 0);
        write32(result, 24, layout.width);
        write32(result, 28, layout.height);
    }
    return ok;
}

std::uint32_t GuestEngine::texture_level(Texture& texture, std::uint32_t face, std::uint32_t level,
                                         std::uint32_t destination, const GuestMemory& memory) {
    auto& storage = texture.storage;
    if (face >= storage.faces() || level >= storage.levels) {
        return invalid_call;
    }
    store(memory, destination, 0);
    for (const auto address : texture.children) {
        const auto& existing = static_cast<const Surface&>(*objects_.at(address));
        if (existing.face == face && existing.level == level) {
            return give(memory, destination, address);
        }
    }
    auto created = std::make_unique<Surface>(
        texture.type == GuestInterface::volume_texture ? GuestInterface::volume : GuestInterface::surface);
    created->refs = 0;
    created->device = texture.device;
    created->container = texture.address;
    created->texture_level = true;
    created->face = face;
    created->level = level;
    const auto address = publish(std::move(created), memory);
    texture.children.push_back(address);
    return give(memory, destination, address);
}

std::uint32_t GuestEngine::texture_method(Texture& texture, std::uint32_t slot, Args args, const GuestMemory& memory) {
    auto& storage = texture.storage;
    // Cube methods name a face first. The other slots agree between the three vtables.
    const bool cube = texture.type == GuestInterface::cube_texture;
    const auto face = cube ? args.size() > 1 ? args[1] : 0u : 0u;
    const auto tail = args.subspan(cube && args.size() > 1 ? 2 : 1);
    switch (slot) {
    case PIRATES_SLOT(IDirect3DTexture9, PreLoad): return prepare(storage);
    case PIRATES_SLOT(IDirect3DTexture9, GetType): return resource_type(storage);
    case PIRATES_SLOT(IDirect3DTexture9, SetLOD):
        if (storage.pool != D3DPOOL_MANAGED) {
            return 0;
        }
        ++texture_epoch_;
        return std::exchange(texture.lod, std::min(args[1], storage.levels - 1));
    case PIRATES_SLOT(IDirect3DTexture9, GetLOD): return texture.lod;
    case PIRATES_SLOT(IDirect3DTexture9, GetLevelCount): return storage.levels;
    case PIRATES_SLOT(IDirect3DTexture9, SetAutoGenFilterType):
        if (args[1] != D3DTEXF_POINT && args[1] != D3DTEXF_LINEAR) {
            return refuse(text("SetAutoGenFilterType: filter {}", args[1]));
        }
        texture.filter = args[1];
        return ok;
    case PIRATES_SLOT(IDirect3DTexture9, GetAutoGenFilterType): return texture.filter;
    case PIRATES_SLOT(IDirect3DTexture9, GenerateMipSubLevels): return ok; // There are no automatic levels.
    case PIRATES_SLOT(IDirect3DTexture9, GetLevelDesc): return describe_level(storage, args[1], args[2], memory);
    case PIRATES_SLOT(IDirect3DTexture9, GetSurfaceLevel):
        return texture_level(texture, face, tail[0], tail[1], memory);
    case PIRATES_SLOT(IDirect3DTexture9, LockRect):
        return lock(storage, face, tail[0], tail[1], tail[2], tail[3], memory);
    case PIRATES_SLOT(IDirect3DTexture9, UnlockRect): return unlock(storage, face, tail[0], memory);
    case PIRATES_SLOT(IDirect3DTexture9, AddDirtyRect): {
        if (face >= storage.faces()) {
            return invalid_call;
        }
        const auto box = read_region(memory, tail[0], storage.contents[0].layout, storage.format,
                                     texture.type == GuestInterface::volume_texture);
        if (!box) {
            return invalid_call;
        }
        mark_dirty(storage, face, *box);
        return ok;
    }
    default: return resource_method(texture, slot, args, memory);
    }
}

Storage& GuestEngine::storage(Surface& surface) const {
    return surface.texture_level ? static_cast<Texture&>(*objects_.at(surface.container)).storage : surface.own;
}

std::uint32_t GuestEngine::surface_method(Surface& surface, std::uint32_t slot, Args args, const GuestMemory& memory) {
    auto& pixels = storage(surface);
    const bool volume = surface.type == GuestInterface::volume;
    // IDirect3DVolume9 lacks the priority, PreLoad and GetType slots of a resource.
    constexpr auto volume_offset = PIRATES_SLOT(IDirect3DSurface9, GetContainer) -
                                   PIRATES_SLOT(IDirect3DVolume9, GetContainer);
    if (volume && slot >= PIRATES_SLOT(IDirect3DVolume9, GetContainer)) {
        slot += static_cast<std::uint32_t>(volume_offset);
    }
    switch (slot) {
    case PIRATES_SLOT(IDirect3DSurface9, PreLoad): return ok;
    case PIRATES_SLOT(IDirect3DSurface9, GetType): return D3DRTYPE_SURFACE;
    case PIRATES_SLOT(IDirect3DSurface9, GetContainer): {
        const auto container = surface.container ? surface.container : surface.device;
        return query_interface(*objects_.at(container), args, memory);
    }
    case PIRATES_SLOT(IDirect3DSurface9, GetDesc): return describe_level(pixels, surface.level, args[1], memory);
    case PIRATES_SLOT(IDirect3DSurface9, LockRect):
        return lock(pixels, surface.face, surface.level, args[1], args[2], args[3], memory);
    case PIRATES_SLOT(IDirect3DSurface9, UnlockRect): return unlock(pixels, surface.face, surface.level, memory);
    case PIRATES_SLOT(IDirect3DSurface9, GetDC):
    case PIRATES_SLOT(IDirect3DSurface9, ReleaseDC): return refuse("IDirect3DSurface9::GetDC is not supported");
    default: return resource_method(surface, slot, args, memory);
    }
}

std::uint32_t GuestEngine::buffer_method(Buffer& buffer, std::uint32_t slot, Args args, const GuestMemory& memory) {
    const bool indices = buffer.type == GuestInterface::index_buffer;
    switch (slot) {
    case PIRATES_SLOT(IDirect3DVertexBuffer9, PreLoad): return ok;
    case PIRATES_SLOT(IDirect3DVertexBuffer9, GetType): return indices ? D3DRTYPE_INDEXBUFFER : D3DRTYPE_VERTEXBUFFER;
    case PIRATES_SLOT(IDirect3DVertexBuffer9, Lock): {
        constexpr std::uint32_t known = D3DLOCK_READONLY | D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE | D3DLOCK_NOSYSLOCK |
                                        D3DLOCK_DONOTWAIT | D3DLOCK_NO_DIRTY_UPDATE;
        const auto flags = args[4];
        if ((flags & ~known) || args[1] > buffer.size || args[2] > buffer.size - args[1] ||
            ((flags & D3DLOCK_READONLY) && (flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)))) {
            return refuse(text("{}::Lock: offset {} size {} flags {} in {} bytes",
                                      guest_interface_name(buffer.type), args[1], args[2], hex(flags), buffer.size));
        }
        store(memory, args[3], buffer.bits + args[1]);
        ++buffer.locks;
        buffer.writing = buffer.writing || !(flags & D3DLOCK_READONLY);
        return ok;
    }
    case PIRATES_SLOT(IDirect3DVertexBuffer9, Unlock):
        if (!buffer.locks) {
            return invalid_call;
        }
        if (!--buffer.locks && std::exchange(buffer.writing, false)) {
            ++buffer.revision;
        }
        return ok;
    case PIRATES_SLOT(IDirect3DVertexBuffer9, GetDesc): {
        const auto result = output(memory, args[1], indices ? 20u : 24u);
        write32(result, 0, indices ? buffer.format : static_cast<std::uint32_t>(D3DFMT_VERTEXDATA));
        write32(result, 4, static_cast<std::uint32_t>(indices ? D3DRTYPE_INDEXBUFFER : D3DRTYPE_VERTEXBUFFER));
        write32(result, 8, buffer.usage);
        write32(result, 12, buffer.pool);
        write32(result, 16, buffer.size);
        if (!indices) {
            write32(result, 20, buffer.format);
        }
        return ok;
    }
    default: return resource_method(buffer, slot, args, memory);
    }
}

// ---- Pixels

// Brings the host copy of a level up to date with the image.
std::uint32_t GuestEngine::load_host(Storage& storage, std::uint32_t face, std::uint32_t level) {
    auto& target = storage.at(face, level);
    if (target.host_current) {
        if (target.bytes.empty()) {
            target.bytes.resize(target.layout.bytes);
        }
        return ok;
    }
    const auto& layout = target.layout;
    const auto bytes = box_bytes(full_box(layout), layout, storage.format);
    scratch_.resize(bytes.row * bytes.rows * bytes.slices);
    const auto status = renderer_->read_image(storage.view(face, level), scratch_);
    if (status != ok) {
        return refuse("The renderer failed to read an image with " + hex(status), status);
    }
    target.bytes.resize(layout.bytes);
    const auto* source = scratch_.data();
    for (std::uint32_t slice = 0; slice < bytes.slices; ++slice) {
        for (std::uint32_t row = 0; row < bytes.rows; ++row) {
            std::memcpy(target.bytes.data() + std::size_t{slice} * layout.slice_pitch +
                            std::size_t{row} * layout.row_pitch,
                        source, bytes.row);
            source += bytes.row;
        }
    }
    target.host_current = true;
    return ok;
}

std::uint32_t GuestEngine::upload(Storage& storage, std::uint32_t face, std::uint32_t level, const Box& box) {
    const auto& source = storage.at(face, level);
    const auto bytes = box_bytes(box, source.layout, storage.format);
    if (!storage.image && !(storage.image = renderer_->create_image(storage.description))) { // (gone with a lost device)
        return refuse("No video memory for an image", static_cast<std::uint32_t>(D3DERR_OUTOFVIDEOMEMORY));
    }
    const auto status = renderer_->write_image(storage.view(face, level), region_of(box, storage.format.block_extent),
                                               std::span(source.bytes).subspan(bytes.offset), source.layout.row_pitch,
                                               source.layout.slice_pitch);
    return status == ok ? ok : refuse("The renderer failed to write an image with " + hex(status), status);
}

void GuestEngine::mark_dirty(Storage& storage, std::uint32_t face, std::optional<Box> box) {
    for (std::uint32_t level = 0; level < storage.levels; ++level) {
        auto& target = storage.at(face, level);
        const auto area = box ? scale_box(*box, level, target.layout, storage.format.block_extent)
                              : full_box(target.layout);
        target.dirty = target.dirty ? merge(*target.dirty, area) : area;
    }
    ++texture_epoch_;
}

void GuestEngine::note_written(Storage& storage, std::uint32_t face, std::uint32_t level) {
    auto& target = storage.at(face, level);
    target.host_current = false;
    target.dirty.reset();
}

std::uint32_t GuestEngine::lock(Storage& storage, std::uint32_t face, std::uint32_t level, std::uint32_t destination,
                                std::uint32_t region, std::uint32_t flags, const GuestMemory& memory) {
    constexpr std::uint32_t known = D3DLOCK_READONLY | D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE | D3DLOCK_NOSYSLOCK |
                                    D3DLOCK_DONOTWAIT | D3DLOCK_NO_DIRTY_UPDATE;
    if (face >= storage.faces() || level >= storage.levels) {
        return invalid_call;
    }
    auto& target = storage.at(face, level);
    const bool volume = storage.description.kind == ImageKind::volume;
    const auto box = read_region(memory, region, target.layout, storage.format, volume);
    if (!storage.lockable || target.mapped || !box || (flags & ~known) ||
        ((flags & D3DLOCK_READONLY) && (flags & D3DLOCK_DISCARD))) {
        return refuse(text("Lock: {} level {} with flags {} ({}x{} format {} usage {} pool {})",
                                  target.mapped ? "locked" : (storage.lockable ? "invalid region of" : "unlockable"),
                                  level, hex(flags), target.layout.width, target.layout.height,
                                  hex(storage.description.format), hex(storage.usage), storage.pool));
    }
    const auto result = output(memory, destination, volume ? 12u : 8u);
    const auto bytes = box_bytes(*box, target.layout, storage.format);
    const auto size = std::size_t{bytes.slices - 1} * target.layout.slice_pitch +
                      std::size_t{bytes.rows} * target.layout.row_pitch;
    const auto address = allocate(size);
    if (!address) {
        return refuse(text("Lock: the guest arena has no room for {} bytes", size), out_of_memory);
    }
    try {
        const auto bits = memory.write(*address, size);
        if (!(flags & D3DLOCK_DISCARD)) {
            if (target.host_current && target.bytes.empty()) {
                std::ranges::fill(bits, std::byte{});
            } else {
                if (const auto status = load_host(storage, face, level); status != ok) {
                    arena_.release(*address);
                    return status;
                }
                copy_box(std::span(target.bytes).subspan(bytes.offset), bits, bytes, target.layout);
            }
        }
    } catch (...) {
        arena_.release(*address);
        throw;
    }
    target.mapped = MappedBits{*address, size, *box, !(flags & D3DLOCK_READONLY), !(flags & D3DLOCK_NO_DIRTY_UPDATE)};
    write32(result, 0, target.layout.row_pitch);
    if (volume) {
        write32(result, 4, target.layout.slice_pitch);
    }
    write32(result, volume ? 8 : 4, *address);
    return ok;
}

std::uint32_t GuestEngine::unlock(Storage& storage, std::uint32_t face, std::uint32_t level, const GuestMemory& memory) {
    if (face >= storage.faces() || level >= storage.levels) {
        return invalid_call;
    }
    auto& target = storage.at(face, level);
    if (!target.mapped) {
        return invalid_call;
    }
    const auto mapped = *target.mapped;
    target.mapped.reset();
    std::uint32_t status = ok;
    if (mapped.write) {
        const auto source = memory.read(mapped.address, mapped.size);
        // A discarded level keeps nothing of its previous image.
        if (mapped.box == full_box(target.layout)) {
            target.host_current = true;
        }
        status = load_host(storage, face, level);
        if (status == ok) {
            const auto bytes = box_bytes(mapped.box, target.layout, storage.format);
            copy_box(source, std::span(target.bytes).subspan(bytes.offset), bytes, target.layout);
            if (storage.image && storage.pool == D3DPOOL_DEFAULT) {
                status = upload(storage, face, level, mapped.box);
            } else if (mapped.mark_dirty) {
                target.dirty = target.dirty ? merge(*target.dirty, mapped.box) : mapped.box;
            }
            ++texture_epoch_;
        }
    }
    arena_.release(mapped.address);
    return status;
}

void GuestEngine::release_locks(Storage& storage) {
    for (auto& level : storage.contents) {
        if (level.mapped) {
            arena_.release(level.mapped->address);
            level.mapped.reset();
        }
    }
}

std::uint32_t GuestEngine::prepare(Storage& storage) {
    if (storage.pool == D3DPOOL_SYSTEMMEM || storage.pool == D3DPOOL_SCRATCH) {
        return refuse("A system memory texture cannot be drawn");
    }
    if (!storage.image) {
        storage.image = renderer_->create_image(storage.description);
        if (!storage.image) {
            return refuse("No video memory for a managed texture", static_cast<std::uint32_t>(D3DERR_OUTOFVIDEOMEMORY));
        }
    }
    if (storage.pool == D3DPOOL_MANAGED) {
        for (std::uint32_t face = 0; face < storage.faces(); ++face) {
            for (std::uint32_t level = 0; level < storage.levels; ++level) {
                auto& source = storage.at(face, level);
                if (!source.dirty) {
                    continue;
                }
                const auto box = *std::exchange(source.dirty, std::nullopt);
                if (source.bytes.empty()) {
                    continue; // New images read as zero, like the untouched level.
                }
                if (const auto status = upload(storage, face, level, box); status != ok) {
                    source.dirty = box;
                    return status;
                }
            }
        }
    }
    return ok;
}

// ---- Copies between resources

std::uint32_t GuestEngine::update_surface(Device& device, Args args, const GuestMemory& memory) {
    auto* const from = child<Surface>(device, args[1], GuestInterface::surface);
    auto* const to = child<Surface>(device, args[3], GuestInterface::surface);
    if (!from || !to) {
        return invalid_call;
    }
    auto& source = storage(*from);
    auto& destination = storage(*to);
    auto& input = source.at(from->face, from->level);
    auto& target = destination.at(to->face, to->level);
    const auto box = read_region(memory, args[2], input.layout, source.format, false);
    std::uint32_t left = 0;
    std::uint32_t top = 0;
    if (args[4]) {
        const auto point = memory.read(args[4], 8);
        left = read32(point);
        top = read32(point, 4);
    }
    const auto unit = source.format.block_extent;
    if (source.pool != D3DPOOL_SYSTEMMEM || destination.pool != D3DPOOL_DEFAULT ||
        destination.description.depth_stencil ||
        source.description.format != destination.description.format || input.mapped || target.mapped || !box ||
        left % unit || top % unit || left > target.layout.width || top > target.layout.height ||
        box->right - box->left > target.layout.width - left || box->bottom - box->top > target.layout.height - top) {
        return refuse(text("UpdateSurface: pool {} format {} to pool {} format {}", source.pool,
                                  hex(source.description.format), destination.pool,
                                  hex(destination.description.format)));
    }
    if (const auto status = load_host(source, from->face, from->level); status != ok) {
        return status;
    }
    if (const auto status = prepare(destination); status != ok) {
        return status;
    }
    const auto bytes = box_bytes(*box, input.layout, source.format);
    const Box placed{left, top, left + box->right - box->left, top + box->bottom - box->top};
    const auto status = renderer_->write_image(destination.view(to->face, to->level), region_of(placed, unit),
                                               std::span(input.bytes).subspan(bytes.offset), input.layout.row_pitch,
                                               input.layout.slice_pitch);
    if (status != ok) {
        return refuse("UpdateSurface: the renderer failed with " + hex(status), status);
    }
    note_written(destination, to->face, to->level);
    return ok;
}

std::uint32_t GuestEngine::update_texture(Device& device, Args args) {
    auto* const from = texture(device, args[1]);
    auto* const to = texture(device, args[2]);
    if (!from || !to || from->type != to->type) {
        return invalid_call;
    }
    auto& source = from->storage;
    auto& destination = to->storage;
    if (source.pool != D3DPOOL_SYSTEMMEM || destination.pool != D3DPOOL_DEFAULT ||
        source.description.format != destination.description.format || source.levels < destination.levels) {
        return refuse(text("UpdateTexture: pool {} format {} levels {} to pool {} format {} levels {}",
            source.pool,
                                  hex(source.description.format), source.levels, destination.pool,
                                  hex(destination.description.format), destination.levels));
    }
    // A longer source chain aligns with the destination at the level of equal size.
    const auto same_size = [&](std::uint32_t offset) {
        const auto& left = source.at(0, offset).layout;
        const auto& right = destination.at(0, 0).layout;
        return left.width == right.width && left.height == right.height && left.depth == right.depth;
    };
    std::uint32_t skipped = 0;
    while (skipped + destination.levels <= source.levels && !same_size(skipped)) {
        ++skipped;
    }
    if (skipped + destination.levels > source.levels) {
        return refuse("UpdateTexture: no source level matches the destination size");
    }
    if (const auto status = prepare(destination); status != ok) {
        return status;
    }
    for (std::uint32_t face = 0; face < source.faces(); ++face) {
        const auto base = source.at(face, 0).dirty;
        for (std::uint32_t level = 0; level < destination.levels; ++level) {
            auto& input = source.at(face, level + skipped);
            auto area = input.dirty;
            if (base) {
                const auto scaled = scale_box(*base, level + skipped, input.layout, source.format.block_extent);
                area = area ? merge(*area, scaled) : scaled;
            }
            if (!area) {
                continue;
            }
            if (input.mapped || destination.at(face, level).mapped) {
                return invalid_call;
            }
            if (const auto status = load_host(source, face, level + skipped); status != ok) {
                return status;
            }
            const auto bytes = box_bytes(*area, input.layout, source.format);
            const auto status = renderer_->write_image(destination.view(face, level),
                region_of(*area, source.format.block_extent), std::span(input.bytes).subspan(bytes.offset),
                input.layout.row_pitch, input.layout.slice_pitch);
            if (status != ok) {
                return refuse("UpdateTexture: the renderer failed with " + hex(status), status);
            }
            note_written(destination, face, level);
        }
    }
    for (auto& level : source.contents) {
        level.dirty.reset();
    }
    return ok;
}

std::uint32_t GuestEngine::read_target(Device& device, Args args) {
    auto* const from = child<Surface>(device, args[1], GuestInterface::surface);
    auto* const to = child<Surface>(device, args[2], GuestInterface::surface);
    if (!from || !to) {
        return invalid_call;
    }
    auto& source = storage(*from);
    auto& destination = storage(*to);
    auto& input = source.at(from->face, from->level);
    auto& target = destination.at(to->face, to->level);
    if (!source.description.render_target || destination.pool != D3DPOOL_SYSTEMMEM || input.mapped || target.mapped ||
        source.description.format != destination.description.format || input.layout.width != target.layout.width ||
        input.layout.height != target.layout.height) {
        return refuse(text("GetRenderTargetData: {}x{} format {} to {}x{} format {} in pool {}",
                                  input.layout.width, input.layout.height, hex(source.description.format),
                                  target.layout.width, target.layout.height, hex(destination.description.format),
                                  destination.pool));
    }
    if (const auto status = load_host(source, from->face, from->level); status != ok) {
        return status;
    }
    target.bytes = input.bytes;
    target.host_current = true;
    target.dirty = full_box(target.layout);
    return ok;
}

std::uint32_t GuestEngine::stretch_rect(Device& device, Args args, const GuestMemory& memory) {
    auto* const from = child<Surface>(device, args[1], GuestInterface::surface);
    auto* const to = child<Surface>(device, args[3], GuestInterface::surface);
    if (!from || !to || args[5] > D3DTEXF_LINEAR) {
        return refuse(text("StretchRect: surfaces {} and {} with filter {}", hex(args[1]), hex(args[3]),
            args[5]));
    }
    auto& source = storage(*from);
    auto& destination = storage(*to);
    auto& input = source.at(from->face, from->level);
    auto& target = destination.at(to->face, to->level);
    const auto source_box = read_region(memory, args[2], input.layout, source.format, false);
    const auto target_box = read_region(memory, args[4], target.layout, destination.format, false);
    const bool depth = source.format.depth || destination.format.depth;
    const bool plain = !destination.description.render_target && !destination.description.depth_stencil;
    if (!source_box || !target_box || source.pool != D3DPOOL_DEFAULT || destination.pool != D3DPOOL_DEFAULT ||
        input.mapped || target.mapped || (plain && (to->texture_level || source.description.render_target))) {
        return refuse(text("StretchRect: pool {} usage {} to pool {} usage {}", source.pool, hex(source.usage),
                                  destination.pool, hex(destination.usage)));
    }
    const bool stretched = source_box->right - source_box->left != target_box->right - target_box->left ||
                           source_box->bottom - source_box->top != target_box->bottom - target_box->top;
    if ((plain && stretched) ||
        (depth && (device.inside_scene || stretched || *source_box != full_box(input.layout) ||
                   *target_box != full_box(target.layout) ||
                   source.description.format != destination.description.format))) {
        return refuse("StretchRect: this depth or offscreen copy must be unscaled and of one format");
    }
    // (Made again where the device was lost: a film goes on without asking whether it was.)
    for (auto* const pixels : {&source, &destination}) {
        if (const auto status = prepare(*pixels); status != ok) {
            return status;
        }
    }
    const auto status = renderer_->copy_image(source.view(from->face, from->level), rect_of(*source_box),
                                              destination.view(to->face, to->level), rect_of(*target_box),
                                              args[5] == D3DTEXF_LINEAR ? CopyFilter::linear : CopyFilter::point);
    if (status != ok) {
        return refuse(text("StretchRect: the renderer failed from format {} to {} with {}",
                                  hex(source.description.format), hex(destination.description.format), hex(status)),
                      status);
    }
    note_written(destination, to->face, to->level);
    return ok;
}

std::uint32_t GuestEngine::color_fill(Device& device, Args args, const GuestMemory& memory) {
    auto* const surface = child<Surface>(device, args[1], GuestInterface::surface);
    if (!surface) {
        return invalid_call;
    }
    auto& destination = storage(*surface);
    auto& target = destination.at(surface->face, surface->level);
    const auto box = read_region(memory, args[2], target.layout, destination.format, false);
    if (!box || destination.pool != D3DPOOL_DEFAULT || target.mapped || destination.description.depth_stencil ||
        (surface->texture_level && !destination.description.render_target)) {
        return refuse(text("ColorFill: pool {} usage {}", destination.pool, hex(destination.usage)));
    }
    if (const auto status = prepare(destination); status != ok) {
        return status;
    }
    std::uint32_t status{};
    if (destination.description.render_target) {
        Targets targets;
        targets.color[0] = destination.view(surface->face, surface->level);
        const std::array area{rect_of(*box)};
        status = renderer_->clear(targets, area, D3DCLEAR_TARGET, args[3], 1, 0);
    } else {
        const auto texel = encode_texel(destination.description.format, args[3]);
        if (!texel.size) {
            return refuse("ColorFill: format " + hex(destination.description.format));
        }
        const auto width = box->right - box->left;
        const auto height = box->bottom - box->top;
        const auto pitch = static_cast<std::uint32_t>(width * texel.size);
        scratch_.resize(std::size_t{pitch} * height);
        for (std::size_t offset = 0; offset < scratch_.size(); offset += texel.size) {
            std::memcpy(scratch_.data() + offset, texel.bytes.data(), texel.size);
        }
        status = renderer_->write_image(destination.view(surface->face, surface->level), region_of(*box, 1), scratch_,
                                        pitch, pitch * height);
    }
    if (status != ok) {
        return refuse("ColorFill: the renderer failed with " + hex(status), status);
    }
    note_written(destination, surface->face, surface->level);
    return ok;
}

} // namespace pirates::d3d9
