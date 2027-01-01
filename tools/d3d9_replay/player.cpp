#include "player.hpp"

#include "d3d9_abi.hpp"
#include "d3d9_guest_engine.hpp"
#include "d3d9_record.hpp"

#include <cstdio>
#include <cstring>

#define DEVICE_SLOT(name) PIRATES_SLOT(IDirect3DDevice9, name)
#define TEXTURE_SLOT(name) PIRATES_SLOT(IDirect3DTexture9, name)

namespace replay {
namespace {

using namespace pirates::d3d9; // Its own names win over those.
namespace d3d9 = pirates::d3d9;
namespace slots = d3d9::slots;
using d3d9::GuestInterface;
using d3d9::read32;

constexpr auto texture_type = static_cast<std::uint32_t>(GuestInterface::texture);
constexpr auto cube_type = static_cast<std::uint32_t>(GuestInterface::cube_texture);
constexpr auto volume_type = static_cast<std::uint32_t>(GuestInterface::volume_texture);
constexpr auto surface_type = static_cast<std::uint32_t>(GuestInterface::surface);
constexpr auto device_type = static_cast<std::uint32_t>(GuestInterface::device);

Arg value(std::uint32_t number) { return {Arg::Kind::value, number, {}, {}}; }
Arg object(std::uint32_t id) { return {id ? Arg::Kind::object : Arg::Kind::null, id, {}, {}}; }
Arg created(std::uint32_t id) { return {Arg::Kind::created, id, {}, {}}; }
constexpr Arg null_arg{Arg::Kind::null, 0, {}, {}};

bool failed(std::uint32_t result) { return static_cast<std::int32_t>(result) < 0; }

} // namespace

std::string hresult(std::uint32_t value) {
    std::array<char, 16> text{};
    std::snprintf(text.data(), text.size(), "%08X", static_cast<unsigned>(value));
    return text.data();
}

std::string method_name(std::uint32_t type, std::uint32_t slot) {
    return std::string(d3d9::guest_method({static_cast<GuestInterface>(type), slot}).name);
}

std::vector<Record> read_records(std::span<const std::byte> file) {
    if (file.size() < 8 || read32(file) != d3d9::recording::magic || read32(file, 4) != d3d9::recording::version) {
        throw Failure("not a recording of this version");
    }
    std::vector<Record> records;
    for (std::size_t at = 8; at < file.size();) {
        if (file.size() - at < 8 || read32(file, at + 4) > file.size() - at - 8) {
            throw Failure("the recording is cut short");
        }
        const auto size = read32(file, at + 4);
        records.push_back({read32(file, at), file.subspan(at + 8, size)});
        at += 8 + std::size_t{size};
    }
    return records;
}

Call::Call(std::span<const std::byte> body) {
    const auto head = read32(body);
    type = head & 0xff;
    slot = head >> 8 & 0xff;
    result = read32(body, 4);
    std::size_t at = 8;
    for (std::uint32_t index = 0; index < (head >> 16 & 0xff); ++index) {
        Arg arg{static_cast<Arg::Kind>(read32(body, at)), read32(body, at + 4), {}, {}};
        at += 8;
        if (arg.kind == Arg::Kind::bytes) {
            arg.bytes = body.subspan(at, arg.value);
            at += (std::size_t{arg.value} + 3) & ~std::size_t{3};
        }
        if (index) {
            args.push_back(arg);
        } else {
            object = arg.value;
        }
    }
}

std::uint32_t Player::device_call(std::uint32_t slot, std::initializer_list<Arg> args) {
    return device_->call(device_type, slot, 0, args);
}

void Player::note_created(const Call& call) {
    const auto& a = call.args;
    const auto v = [&](std::size_t index) { return a[index].value; };
    if (call.type == texture_type || call.type == cube_type) {
        if (call.slot == TEXTURE_SLOT(GetSurfaceLevel)) {
            const bool cube = call.type == cube_type;
            auto level = resources_.at(call.object);
            level.parent = call.object;
            level.face = cube ? v(0) : 0;
            level.level = v(cube);
            level.type = surface_type;
            level.width = std::max(level.width >> level.level, 1u);
            level.height = std::max(level.height >> level.level, 1u);
            resources_[a.back().value] = level;
        }
        return;
    }
    if (call.type != device_type) {
        return;
    }
    switch (call.slot) {
    case DEVICE_SLOT(CreateTexture):
        resources_[v(6)] = {texture_type, v(0), v(1), 1, v(2), v(3), v(4), v(5), 0, 0, 0};
        break;
    case DEVICE_SLOT(CreateCubeTexture):
        resources_[v(5)] = {cube_type, v(0), v(0), 1, v(1), v(2), v(3), v(4), 0, 0, 0};
        break;
    case DEVICE_SLOT(CreateVolumeTexture):
        resources_[v(7)] = {volume_type, v(0), v(1), v(2), v(3), v(4), v(5), v(6), 0, 0, 0};
        break;
    case DEVICE_SLOT(CreateRenderTarget):
        resources_[v(6)] = {surface_type, v(0), v(1), 1, 1, D3DUSAGE_RENDERTARGET, v(2), D3DPOOL_DEFAULT, 0, 0, 0};
        break;
    case DEVICE_SLOT(CreateDepthStencilSurface):
        resources_[v(6)] = {surface_type, v(0), v(1), 1, 1, D3DUSAGE_DEPTHSTENCIL, v(2), D3DPOOL_DEFAULT, 0, 0, 0};
        break;
    case DEVICE_SLOT(CreateOffscreenPlainSurface):
        // A plain surface can be locked in any pool, as a dynamic texture can.
        resources_[v(4)] = {surface_type, v(0), v(1), 1, 1, D3DUSAGE_DYNAMIC, v(2), v(3), 0, 0, 0};
        break;
    case DEVICE_SLOT(CreateVertexBuffer):
    case DEVICE_SLOT(CreateIndexBuffer):
        resources_[v(4)] = {static_cast<std::uint32_t>(call.slot == DEVICE_SLOT(CreateVertexBuffer)
                                                           ? GuestInterface::vertex_buffer : GuestInterface::index_buffer),
                            v(0), 1, 1, 1, v(1), v(2), v(3), 0, 0, 0};
        break;
    default: break;
    }
}

void Player::call(const Call& call) {
    const auto result = device_->call(call.type, call.slot, call.object, call.args);
    if (failed(result)) {
        failures.push_back(method_name(call.type, call.slot) + " " + hresult(result));
        return;
    }
    note_created(call);
    if (call.type == device_type && call.slot == DEVICE_SLOT(SetRenderTarget) && !call.args[0].value) {
        target_ = call.args[1].value;
    }
}

bool Player::holds(const Call& call, std::string& found) {
    std::vector<std::byte> buffer;
    auto args = call.args;
    std::span<const std::byte> wanted;
    for (auto& arg : args) {
        if (arg.kind == Arg::Kind::bytes) {
            wanted = arg.bytes;
            buffer.resize(arg.bytes.size());
            arg.kind = Arg::Kind::output;
            arg.result = buffer;
        }
    }
    if (failed(device_->call(call.type, call.slot, 0, args))) {
        return true; // Not a state it knows.
    }
    for (std::size_t at = 0; at + 4 <= wanted.size(); at += 4) {
        const auto expected = read32(wanted, at);
        const auto got = read32(buffer, at);
        // Zero has two signs, and a state that does not exist reads as this.
        constexpr std::uint32_t no_state = 0xbaadcafe;
        if (expected != got && got != no_state && ((expected | got) & 0x7fffffff)) {
            found = " word " + std::to_string(at / 4) + ": " + hresult(got) + " there, " + hresult(expected) + " here";
            return false;
        }
    }
    return true;
}

std::uint32_t Player::staging(std::uint32_t width, std::uint32_t height, std::uint32_t format) {
    auto& id = staging_[{width, height, format}];
    if (!id) {
        const auto fresh = next_++;
        const auto result = device_call(DEVICE_SLOT(CreateOffscreenPlainSurface), {value(width), value(height), value(format),
                                                                                value(D3DPOOL_SYSTEMMEM), created(fresh), null_arg});
        if (failed(result)) {
            throw Failure("no system surface of format " + hresult(format) + ": " + hresult(result));
        }
        id = fresh;
    }
    return id;
}

// Rows into an area of a surface that cannot be locked.
void Player::place(std::uint32_t surface, std::uint32_t format, std::uint32_t width, std::uint32_t height,
                   std::uint32_t left, std::uint32_t top, std::span<const std::byte> rows, std::size_t row,
                   std::uint32_t count) {
    const auto source = staging(width, height, format);
    const auto locked = device_->lock(surface_type, source, 0, 0, nullptr, 0);
    for (std::uint32_t line = 0; line < count; ++line) {
        std::memcpy(locked.bytes + std::size_t{line} * locked.row_pitch, rows.data() + line * row, row);
    }
    device_->unlock(surface_type, source, 0, 0);
    const std::array point{left, top};
    const auto result = device_call(DEVICE_SLOT(UpdateSurface), {object(source), null_arg, object(surface),
        {Arg::Kind::bytes, 8, std::as_bytes(std::span(point)), {}}});
    if (failed(result)) {
        failures.push_back("the contents of a surface: UpdateSurface " + hresult(result));
    }
}

void Player::bits(std::span<const std::byte> body) {
    const auto id = read32(body);
    const auto face = read32(body, 4);
    const auto level = read32(body, 8);
    const auto flags = read32(body, 12);
    std::array<std::uint32_t, 6> box{};
    std::memcpy(box.data(), body.data() + 16, sizeof(box));
    const std::size_t row = read32(body, 40);
    const auto count = read32(body, 44);
    const auto slices = read32(body, 48);
    const auto rows = body.subspan(52);
    const auto found = resources_.find(id);
    if (found == resources_.end()) {
        failures.push_back("contents of a resource that could not be made");
        return;
    }
    const auto& resource = found->second;
    const auto width = std::max(resource.width >> level, 1u);
    const auto height = std::max(resource.height >> level, 1u);
    const bool whole = !box[0] && !box[1] && box[2] == width && box[3] == height && !box[4] &&
                       box[5] == std::max(resource.depth >> level, 1u);
    if (resource.pool != D3DPOOL_DEFAULT || (resource.usage & D3DUSAGE_DYNAMIC)) {
        const auto locked = device_->lock(resource.type, id, face, level, whole ? nullptr : &box, flags);
        if (!locked.bytes) {
            failures.push_back("a lock of a resource");
            return;
        }
        for (std::uint32_t slice = 0; slice < slices; ++slice) {
            for (std::uint32_t line = 0; line < count; ++line) {
                std::memcpy(locked.bytes + std::size_t{slice} * locked.slice_pitch + std::size_t{line} * locked.row_pitch,
                            rows.data() + (std::size_t{slice} * count + line) * row, row);
            }
        }
        device_->unlock(resource.type, id, face, level);
        return;
    }
    if (resource.type == volume_type) {
        failures.push_back("the contents of a default-pool volume are not set");
        return;
    }
    auto surface = id;
    if (resource.type != surface_type) {
        surface = next_++;
        std::vector<Arg> args;
        if (resource.type == cube_type) {
            args.push_back(value(face));
        }
        args.push_back(value(level));
        args.push_back(created(surface));
        if (failed(device_->call(resource.type, TEXTURE_SLOT(GetSurfaceLevel), id, args))) {
            failures.push_back("the surface of a level");
            return;
        }
    }
    place(surface, resource.format, box[2] - box[0], box[3] - box[1], box[0], box[1], rows, row, count);
    if (surface != id) {
        device_->forget(surface);
    }
}

void Player::buffer(std::span<const std::byte> body) {
    const auto id = read32(body);
    const auto found = resources_.find(id);
    if (found == resources_.end()) {
        failures.push_back("contents of a buffer that could not be made");
        return;
    }
    auto* const bytes = device_->lock_buffer(found->second.type, id, read32(body, 4), read32(body, 12), read32(body, 8));
    if (!bytes) {
        failures.push_back("a lock of a buffer");
        return;
    }
    std::memcpy(bytes, body.data() + 16, read32(body, 12));
    device_->unlock_buffer(found->second.type, id);
}

void Player::forget(std::uint32_t id) {
    resources_.erase(id);
    device_->forget(id);
}

Picture Player::read(std::uint32_t surface) {
    const auto& resource = resources_.at(surface);
    Picture picture{resource.width, resource.height, resource.format, {}};
    const auto info = d3d9::format_info(resource.format);
    const auto copy = staging(resource.width, resource.height, resource.format);
    const auto result = device_call(DEVICE_SLOT(GetRenderTargetData), {object(surface), object(copy)});
    if (!info || failed(result)) {
        throw Failure("GetRenderTargetData " + hresult(result));
    }
    const std::size_t row = std::size_t{resource.width} * info->block_bytes;
    picture.pixels.resize(row * resource.height);
    const auto locked = device_->lock(surface_type, copy, 0, 0, nullptr, D3DLOCK_READONLY);
    for (std::uint32_t line = 0; line < resource.height; ++line) {
        std::memcpy(picture.pixels.data() + line * row, locked.bytes + std::size_t{line} * locked.row_pitch, row);
    }
    device_->unlock(surface_type, copy, 0, 0);
    return picture;
}

void Player::write(std::uint32_t surface, const Picture& picture) {
    place(surface, picture.format, picture.width, picture.height, 0, 0, picture.pixels,
          picture.pixels.size() / picture.height, picture.height);
}

} // namespace replay
