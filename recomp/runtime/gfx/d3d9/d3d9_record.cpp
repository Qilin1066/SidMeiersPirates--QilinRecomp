#include "d3d9_record.hpp"

#include <charconv>
#include <cstring>
#include <system_error>
#include <tuple>
#include <utility>

#define DEVICE_SLOT(name) PIRATES_SLOT(IDirect3DDevice9, name)
#define TEXTURE_SLOT(name) PIRATES_SLOT(IDirect3DTexture9, name)

namespace pirates::d3d9 {
namespace {

using recording::Arg;
using recording::ArgKind;
using recording::Kind;

constexpr std::uint32_t first_vertex_sampler = D3DDMAPSAMPLER;
constexpr std::uint32_t last_render_state = 209; // D3DRS_BLENDOPALPHA

// What a call that matters to a picture takes after its object. v: a value; o: an object; n: a new object; x: a shared
// handle, always null; structures: r rectangle, p point, m matrix, V viewport, M material, L light, 4 vector; R as many
// rectangles as the first argument says; d declaration, s shader; f, i, b registers; U vertices, I indices and J
// vertices of a user pointer draw.
std::string_view device_signature(std::uint32_t slot) noexcept {
    switch (slot) {
    case DEVICE_SLOT(CreateTexture): return "vvvvvvnx";
    case DEVICE_SLOT(CreateVolumeTexture): return "vvvvvvvnx";
    case DEVICE_SLOT(CreateCubeTexture): return "vvvvvnx";
    case DEVICE_SLOT(CreateVertexBuffer):
    case DEVICE_SLOT(CreateIndexBuffer): return "vvvvnx";
    case DEVICE_SLOT(CreateRenderTarget):
    case DEVICE_SLOT(CreateDepthStencilSurface): return "vvvvvvnx";
    case DEVICE_SLOT(CreateOffscreenPlainSurface): return "vvvvnx";
    case DEVICE_SLOT(UpdateSurface): return "orop";
    case DEVICE_SLOT(UpdateTexture):
    case DEVICE_SLOT(GetRenderTargetData): return "oo";
    case DEVICE_SLOT(StretchRect): return "ororv";
    case DEVICE_SLOT(ColorFill): return "orv";
    case DEVICE_SLOT(SetRenderTarget): return "vo";
    case DEVICE_SLOT(SetDepthStencilSurface): return "o";
    case DEVICE_SLOT(BeginScene):
    case DEVICE_SLOT(EndScene):
    case DEVICE_SLOT(BeginStateBlock): return "-";
    case DEVICE_SLOT(Clear): return "vRvvvv";
    case DEVICE_SLOT(SetTransform):
    case DEVICE_SLOT(MultiplyTransform): return "vm";
    case DEVICE_SLOT(SetViewport): return "V";
    case DEVICE_SLOT(SetMaterial): return "M";
    case DEVICE_SLOT(SetLight): return "vL";
    case DEVICE_SLOT(LightEnable):
    case DEVICE_SLOT(SetRenderState):
    case DEVICE_SLOT(SetStreamSourceFreq): return "vv";
    case DEVICE_SLOT(SetClipPlane): return "v4";
    case DEVICE_SLOT(CreateStateBlock): return "vn";
    case DEVICE_SLOT(EndStateBlock): return "n";
    case DEVICE_SLOT(SetTexture): return "vo";
    case DEVICE_SLOT(SetTextureStageState):
    case DEVICE_SLOT(SetSamplerState):
    case DEVICE_SLOT(DrawPrimitive): return "vvv";
    case DEVICE_SLOT(SetScissorRect): return "r";
    case DEVICE_SLOT(DrawIndexedPrimitive): return "vvvvvv";
    case DEVICE_SLOT(DrawPrimitiveUP): return "vvUv";
    case DEVICE_SLOT(DrawIndexedPrimitiveUP): return "vvvvIvJv";
    case DEVICE_SLOT(CreateVertexDeclaration): return "dn";
    case DEVICE_SLOT(SetVertexDeclaration):
    case DEVICE_SLOT(SetVertexShader):
    case DEVICE_SLOT(SetPixelShader):
    case DEVICE_SLOT(SetIndices): return "o";
    case DEVICE_SLOT(SetFVF): return "v";
    case DEVICE_SLOT(CreateVertexShader):
    case DEVICE_SLOT(CreatePixelShader): return "sn";
    case DEVICE_SLOT(SetVertexShaderConstantF):
    case DEVICE_SLOT(SetPixelShaderConstantF): return "vfv";
    case DEVICE_SLOT(SetVertexShaderConstantI):
    case DEVICE_SLOT(SetPixelShaderConstantI): return "viv";
    case DEVICE_SLOT(SetVertexShaderConstantB):
    case DEVICE_SLOT(SetPixelShaderConstantB): return "vbv";
    case DEVICE_SLOT(SetStreamSource): return "vovv";
    default: return {};
    }
}

bool is_texture(GuestInterface type) noexcept {
    return type == GuestInterface::texture || type == GuestInterface::cube_texture ||
           type == GuestInterface::volume_texture;
}
bool is_buffer(GuestInterface type) noexcept {
    return type == GuestInterface::vertex_buffer || type == GuestInterface::index_buffer;
}

std::string_view signature_of(GuestThunk thunk) noexcept {
    if (thunk.type == GuestInterface::device) {
        return device_signature(thunk.slot);
    }
    if (thunk.type == GuestInterface::state_block &&
        (thunk.slot == PIRATES_SLOT(IDirect3DStateBlock9, Capture) ||
         thunk.slot == PIRATES_SLOT(IDirect3DStateBlock9, Apply))) {
        return "-";
    }
    if (is_texture(thunk.type) && thunk.slot == TEXTURE_SLOT(SetLOD)) {
        return "v";
    }
    if (thunk.type == GuestInterface::texture && thunk.slot == TEXTURE_SLOT(AddDirtyRect)) {
        return "r";
    }
    return {};
}

Arg value(std::uint32_t number) { return {ArgKind::value, number, {}}; }
Arg object(std::uint32_t address) { return {address ? ArgKind::object : ArgKind::null, address, {}}; }
Arg created(std::uint32_t address) { return {ArgKind::created, address, {}}; }
Arg bytes(std::span<const std::byte> data) { return {ArgKind::bytes, static_cast<std::uint32_t>(data.size()), data}; }
template<class T>
Arg structure(const T& data) {
    return bytes(std::as_bytes(std::span(&data, 1)));
}
constexpr Arg null_arg{ArgKind::null, 0, {}};

// The registers of a fresh device that differ from these.
RegisterMask differences(const Registers& now, const Registers& fresh) {
    RegisterMask mask;
    const auto compare = [](auto& bits, const auto& left, const auto& right) {
        for (std::size_t index = 0; index < bits.size(); ++index) {
            bits.set(index, std::memcmp(&left[index], &right[index], sizeof(left[index])) != 0);
        }
    };
    compare(mask.render_states, now.render_states, fresh.render_states);
    for (std::size_t stage = 0; stage < texture_stages; ++stage) {
        compare(mask.stage_states[stage], now.stage_states[stage], fresh.stage_states[stage]);
    }
    for (std::size_t sampler = 0; sampler < now.sampler_registers.size(); ++sampler) {
        compare(mask.sampler_registers[sampler], now.sampler_registers[sampler], fresh.sampler_registers[sampler]);
    }
    compare(mask.textures, now.textures, fresh.textures);
    compare(mask.world, now.world, fresh.world);
    compare(mask.texture_matrices, now.texture_matrices, fresh.texture_matrices);
    compare(mask.clip_planes, now.clip_planes, fresh.clip_planes);
    compare(mask.vertex_floats, now.vertex_floats, fresh.vertex_floats);
    compare(mask.vertex_ints, now.vertex_ints, fresh.vertex_ints);
    compare(mask.pixel_floats, now.pixel_floats, fresh.pixel_floats);
    compare(mask.pixel_ints, now.pixel_ints, fresh.pixel_ints);
    mask.view = now.view != fresh.view;
    mask.projection = now.projection != fresh.projection;
    mask.viewport = mask.scissor = mask.material = true;
    mask.vertex_bools = now.vertex_bools;
    mask.pixel_bools = now.pixel_bools;
    for (const auto& [index, slot] : now.lights) {
        mask.lights.insert(index);
        mask.light_enables.insert(index);
    }
    for (std::size_t stream = 0; stream < vertex_streams; ++stream) {
        mask.streams.set(stream, now.streams[stream].buffer != 0);
        mask.stream_frequencies.set(stream, now.streams[stream].frequency != 1);
    }
    mask.indices = now.indices != 0;
    mask.vertex_format = now.declaration || now.fvf;
    mask.vertex_shader = now.vertex_shader != 0;
    mask.pixel_shader = now.pixel_shader != 0;
    return mask;
}

std::size_t shader_bytes(const GuestMemory& memory, std::uint32_t address) {
    std::size_t words = 1;
    for (;;) {
        const auto token = read32(memory.read(address + static_cast<std::uint32_t>(words * 4), 4));
        ++words;
        if (token == 0xffff) {
            return words * 4;
        }
        words += (token & 0xffff) == 0xfffe ? token >> 16 & 0x7fff : 0;
    }
}

std::size_t declaration_bytes(const GuestMemory& memory, std::uint32_t address) {
    std::size_t elements = 1;
    while ((read32(memory.read(address + static_cast<std::uint32_t>((elements - 1) * 8), 4)) & 0xffff) != 0xff) {
        ++elements;
    }
    return elements * 8;
}

} // namespace

std::function<bool(std::uint64_t)> parse_recorded_frames(std::string_view list) {
    struct Range {
        std::uint64_t first{};
        std::uint64_t last{};
        std::uint64_t step{1};
    };
    std::vector<Range> ranges;
    const auto number = [&](std::uint64_t& result) {
        const auto read = std::from_chars(list.data(), list.data() + list.size(), result);
        list.remove_prefix(static_cast<std::size_t>(read.ptr - list.data()));
        return read.ec == std::errc{} && result;
    };
    const auto take = [&](char expected) {
        const bool found = list.starts_with(expected);
        list.remove_prefix(found);
        return found;
    };
    do {
        Range wanted;
        if (!number(wanted.first)) {
            return {};
        }
        wanted.last = wanted.first;
        if ((take('-') && !number(wanted.last)) || (take('/') && !number(wanted.step))) {
            return {};
        }
        ranges.push_back(wanted);
    } while (take(','));
    if (!list.empty()) {
        return {};
    }
    return [wanted = std::move(ranges)](std::uint64_t frame) {
        return std::ranges::any_of(wanted, [&](const Range& r) {
            return frame >= r.first && frame <= r.last && (frame - r.first) % r.step == 0;
        });
    };
}

Recorder::Recorder(GuestEngine& engine, RecordConfig config) : engine_(engine), config_(std::move(config)) {}

// ---- Writing

void Recorder::word(std::uint32_t number) { put(std::as_bytes(std::span(&number, 1))); }

void Recorder::put(std::span<const std::byte> data) { file_.insert(file_.end(), data.begin(), data.end()); }

std::size_t Recorder::open(Kind kind) {
    word(static_cast<std::uint32_t>(kind));
    word(0);
    return file_.size();
}

void Recorder::close(std::size_t start) {
    file_.resize((file_.size() + 3) & ~std::size_t{3});
    write32(file_, start - 4, static_cast<std::uint32_t>(file_.size() - start));
}

void Recorder::write_call(Kind kind, GuestThunk thunk, std::uint32_t result, std::span<const Arg> args) {
    const auto start = open(kind);
    word(static_cast<std::uint32_t>(thunk.type) | thunk.slot << 8 | static_cast<std::uint32_t>(args.size()) << 16);
    word(result);
    for (const auto& arg : args) {
        word(static_cast<std::uint32_t>(arg.kind));
        word(arg.value);
        put(arg.bytes);
        file_.resize((file_.size() + 3) & ~std::size_t{3});
    }
    close(start);
}

void Recorder::device_call(std::uint32_t slot, std::initializer_list<Arg> args, Kind kind) {
    std::vector<Arg> all{null_arg};
    all.insert(all.end(), args.begin(), args.end());
    write_call(kind, {GuestInterface::device, slot}, ok, all);
}

void Recorder::write_bits(const PendingBits& bits) {
    const auto start = open(Kind::bits);
    for (const auto number : {bits.object, bits.face, bits.level, bits.flags, bits.box.left, bits.box.top,
                              bits.box.right, bits.box.bottom, bits.box.front, bits.box.back,
                              static_cast<std::uint32_t>(bits.size.row), bits.size.rows, bits.size.slices}) {
        word(number);
    }
    put(bits.rows);
    close(start);
}

void Recorder::write_buffer(const Buffer& buffer, const LockedRange& range) {
    const auto start = open(Kind::buffer);
    word(buffer.address);
    word(range.offset);
    word(range.flags);
    word(range.size);
    put(memory_->read(buffer.bits + range.offset, range.size));
    close(start);
}

void Recorder::note(std::string_view text) {
    const auto start = open(Kind::note);
    put(std::as_bytes(std::span(text)));
    close(start);
}

// ---- The device as it is

void Recorder::begin(Device& device) {
    active_ = true;
    first_ = frame_;
    file_.clear();
    known_.clear();
    buffer_locks_.clear();
    lock_flags_.clear();
    word(recording::magic);
    word(recording::version);
    const auto& parameters = engine_.find<SwapChain>(device.chain, GuestInterface::swap_chain)->parameters;
    const auto start = open(Kind::frame_begin);
    word(static_cast<std::uint32_t>(frame_));
    word(static_cast<std::uint32_t>(frame_ >> 32));
    word(device.creation[3]);
    word(parameters.width);
    word(parameters.height);
    word(parameters.format);
    close(start);

    ensure(device.targets[0]);
    device_call(DEVICE_SLOT(SetRenderTarget), {value(0), object(device.targets[0])});
    ensure(device.depth);
    device_call(DEVICE_SLOT(SetDepthStencilSurface), {object(device.depth)});
    registers(device.registers, differences(device.registers, default_registers(false)));
    if (device.recording) {
        note("The frame begins while a state block is being recorded, which is left out");
    }
    if (device.inside_scene) {
        device_call(DEVICE_SLOT(BeginScene), {});
    }
}

void Recorder::drop(std::string_view reason) {
    engine_.report(text("The recording of frame {} ends early: {}", first_, reason));
    active_ = false;
    file_ = {};
}

void Recorder::contents(Storage& storage, std::uint32_t address) {
    if (storage.description.depth_stencil) {
        note(text("The contents of depth surface {} before this are not recorded", hex(address)));
        return;
    }
    if (storage.description.render_target && storage.faces() && storage.levels) {
        note(text("Render target {} ({}x{} format {}) starts with what this renderer drew before", hex(address),
                  storage.description.width, storage.description.height, hex(storage.description.format)));
    }
    for (std::uint32_t face = 0; face < storage.faces(); ++face) {
        for (std::uint32_t level = 0; level < storage.levels; ++level) {
            auto& source = storage.at(face, level);
            if (source.host_current && source.bytes.empty() && storage.pool != D3DPOOL_DEFAULT) {
                continue; // Never written: zero in a new resource too.
            }
            if (engine_.load_host(storage, face, level) != ok) {
                note("An image could not be read: " + hex(address));
                continue;
            }
            PendingBits bits{address, face, level, 0, full_box(source.layout), {}, {}};
            bits.size = box_bytes(bits.box, source.layout, storage.format);
            for (std::uint32_t slice = 0; slice < bits.size.slices; ++slice) {
                for (std::uint32_t row = 0; row < bits.size.rows; ++row) {
                    const auto line = std::span(source.bytes).subspan(
                        std::size_t{slice} * source.layout.slice_pitch + std::size_t{row} * source.layout.row_pitch,
                        bits.size.row);
                    bits.rows.insert(bits.rows.end(), line.begin(), line.end());
                }
            }
            write_bits(bits);
        }
    }
}

// Writes the calls that make an object the recording does not have yet.
void Recorder::ensure(std::uint32_t address) {
    const auto entry = engine_.objects_.find(address);
    if (!address || entry == engine_.objects_.end() || known_.contains(address)) {
        return;
    }
    auto& target = *entry->second;
    if (target.type == GuestInterface::surface) {
        auto& surface = static_cast<Surface&>(target);
        if (surface.texture_level) {
            ensure(surface.container);
            const auto& parent = *engine_.objects_.at(surface.container);
            std::vector<Arg> args{object(surface.container)};
            if (parent.type == GuestInterface::cube_texture) {
                args.push_back(value(surface.face));
            }
            args.push_back(value(surface.level));
            args.push_back(created(address));
            write_call(Kind::call, {parent.type, TEXTURE_SLOT(GetSurfaceLevel)}, ok, args);
            known_.insert(address);
            return;
        }
        const auto& description = surface.own.description;
        const auto size = [&] { return std::pair{value(description.width), value(description.height)}; };
        const auto [width, height] = size();
        const auto format = value(description.format);
        if (description.render_target || description.depth_stencil) {
            const auto slot = description.depth_stencil ? DEVICE_SLOT(CreateDepthStencilSurface)
                                                        : DEVICE_SLOT(CreateRenderTarget);
            const auto last = value(!description.depth_stencil && surface.own.lockable);
            device_call(slot, {width, height, format, value(0), value(0), last, created(address), null_arg});
        } else {
            device_call(DEVICE_SLOT(CreateOffscreenPlainSurface),
                        {width, height, format, value(surface.own.pool), created(address), null_arg});
        }
        known_.insert(address);
        contents(surface.own, address);
    } else if (is_texture(target.type)) {
        auto& texture = static_cast<Texture&>(target);
        auto& storage = texture.storage;
        const auto& description = storage.description;
        const auto width = value(description.width);
        const auto height = value(description.height);
        const auto levels = value(storage.usage & D3DUSAGE_AUTOGENMIPMAP ? 0 : storage.levels);
        const auto usage = value(storage.usage);
        const auto format = value(description.format);
        const auto pool = value(storage.pool);
        switch (target.type) {
        case GuestInterface::cube_texture:
            device_call(DEVICE_SLOT(CreateCubeTexture), {width, levels, usage, format, pool, created(address), null_arg});
            break;
        case GuestInterface::volume_texture:
            device_call(DEVICE_SLOT(CreateVolumeTexture), {width, height, value(description.depth), levels, usage,
                                                           format, pool, created(address), null_arg});
            break;
        default:
            device_call(DEVICE_SLOT(CreateTexture), {width, height, levels, usage, format, pool, created(address),
                                                     null_arg});
        }
        known_.insert(address);
        contents(storage, address);
        if (texture.lod) {
            write_call(Kind::call, {target.type, TEXTURE_SLOT(SetLOD)}, ok,
                       std::array{object(address), value(texture.lod)});
        }
    } else if (is_buffer(target.type)) {
        auto& buffer = static_cast<Buffer&>(target);
        device_call(target.type == GuestInterface::vertex_buffer ? DEVICE_SLOT(CreateVertexBuffer)
                                                                 : DEVICE_SLOT(CreateIndexBuffer),
                    {value(buffer.size), value(buffer.usage), value(buffer.format), value(buffer.pool),
                     created(address), null_arg});
        known_.insert(address);
        write_buffer(buffer, {0, buffer.size, 0});
        if (buffer.writing) {
            buffer_locks_[address].push_back({0, buffer.size, 0});
        }
    } else if (target.type == GuestInterface::vertex_declaration) {
        auto elements = static_cast<Declaration&>(target).elements;
        elements.push_back({0xff, 0, D3DDECLTYPE_UNUSED, 0, 0, 0});
        device_call(DEVICE_SLOT(CreateVertexDeclaration), {bytes(std::as_bytes(std::span(elements))), created(address)});
        known_.insert(address);
    } else if (target.type == GuestInterface::vertex_shader || target.type == GuestInterface::pixel_shader) {
        const auto& code = *static_cast<Shader&>(target).code;
        device_call(target.type == GuestInterface::vertex_shader ? DEVICE_SLOT(CreateVertexShader)
                                                                 : DEVICE_SLOT(CreatePixelShader),
                    {bytes(std::as_bytes(std::span(code))), created(address)});
        known_.insert(address);
    } else if (target.type == GuestInterface::state_block) {
        const auto& block = static_cast<SavedState&>(target).block;
        Registers held = default_registers(false);
        block.apply(held);
        for (const auto reference : block.references()) {
            ensure(reference);
        }
        device_call(DEVICE_SLOT(BeginStateBlock), {});
        registers(held, block.mask());
        device_call(DEVICE_SLOT(EndStateBlock), {created(address)});
        known_.insert(address);
    }
}

void Recorder::registers(const Registers& now, const RegisterMask& mask) {
    for (const auto address : now.textures) {
        ensure(address);
    }
    for (const auto& stream : now.streams) {
        ensure(stream.buffer);
    }
    for (const auto address : {now.indices, now.declaration, now.vertex_shader, now.pixel_shader}) {
        ensure(address);
    }
    const auto each = [](const auto& bits, auto&& write) {
        for (std::size_t index = 0; index < bits.size(); ++index) {
            if (bits[index]) {
                write(static_cast<std::uint32_t>(index));
            }
        }
    };
    const auto sampler = [](std::uint32_t index) {
        return index < pixel_samplers ? index : index - static_cast<std::uint32_t>(pixel_samplers) + first_vertex_sampler;
    };
    const auto transform = [&](std::uint32_t state, const Matrix& matrix) {
        device_call(DEVICE_SLOT(SetTransform), {value(state), structure(matrix)});
    };
    each(mask.render_states, [&](std::uint32_t state) {
        device_call(DEVICE_SLOT(SetRenderState), {value(state), value(now.render_states[state])});
    });
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        each(mask.stage_states[stage], [&](std::uint32_t state) {
            device_call(DEVICE_SLOT(SetTextureStageState),
                        {value(stage), value(state), value(now.stage_states[stage][state])});
        });
    }
    for (std::uint32_t index = 0; index < now.sampler_registers.size(); ++index) {
        each(mask.sampler_registers[index], [&](std::uint32_t state) {
            device_call(DEVICE_SLOT(SetSamplerState),
                        {value(sampler(index)), value(state), value(now.sampler_registers[index][state])});
        });
    }
    each(mask.textures, [&](std::uint32_t index) {
        device_call(DEVICE_SLOT(SetTexture), {value(sampler(index)), object(now.textures[index])});
    });
    if (mask.view) {
        transform(D3DTS_VIEW, now.view);
    }
    if (mask.projection) {
        transform(D3DTS_PROJECTION, now.projection);
    }
    each(mask.world, [&](std::uint32_t index) { transform(D3DTS_WORLD + index, now.world[index]); });
    each(mask.texture_matrices, [&](std::uint32_t index) {
        transform(D3DTS_TEXTURE0 + index, now.texture_matrices[index]);
    });
    if (mask.viewport) {
        device_call(DEVICE_SLOT(SetViewport), {structure(now.viewport)});
    }
    if (mask.scissor) {
        device_call(DEVICE_SLOT(SetScissorRect), {structure(now.scissor)});
    }
    if (mask.material) {
        device_call(DEVICE_SLOT(SetMaterial), {structure(now.material)});
    }
    for (const auto index : mask.lights) {
        device_call(DEVICE_SLOT(SetLight), {value(index), structure(now.lights.at(index).light)});
    }
    for (const auto index : mask.light_enables) {
        device_call(DEVICE_SLOT(LightEnable), {value(index), value(now.lights.at(index).enabled)});
    }
    each(mask.clip_planes, [&](std::uint32_t index) {
        device_call(DEVICE_SLOT(SetClipPlane), {value(index), structure(now.clip_planes[index])});
    });
    const auto constants = [&](const auto& bits, const auto& values, std::uint32_t slot) {
        each(bits, [&](std::uint32_t index) {
            device_call(slot, {value(index), structure(values[index]), value(1)});
        });
    };
    const auto booleans = [&](const auto& bits, std::uint32_t values, std::uint32_t slot) {
        each(bits, [&](std::uint32_t index) {
            const std::uint32_t set = values >> index & 1;
            device_call(slot, {value(index), structure(set), value(1)});
        });
    };
    constants(mask.vertex_floats, now.vertex_floats, DEVICE_SLOT(SetVertexShaderConstantF));
    constants(mask.vertex_ints, now.vertex_ints, DEVICE_SLOT(SetVertexShaderConstantI));
    booleans(mask.vertex_bools, now.vertex_bools, DEVICE_SLOT(SetVertexShaderConstantB));
    constants(mask.pixel_floats, now.pixel_floats, DEVICE_SLOT(SetPixelShaderConstantF));
    constants(mask.pixel_ints, now.pixel_ints, DEVICE_SLOT(SetPixelShaderConstantI));
    booleans(mask.pixel_bools, now.pixel_bools, DEVICE_SLOT(SetPixelShaderConstantB));
    each(mask.streams, [&](std::uint32_t index) {
        const auto& stream = now.streams[index];
        device_call(DEVICE_SLOT(SetStreamSource),
                    {value(index), object(stream.buffer), value(stream.offset), value(stream.stride)});
    });
    each(mask.stream_frequencies, [&](std::uint32_t index) {
        device_call(DEVICE_SLOT(SetStreamSourceFreq), {value(index), value(now.streams[index].frequency)});
    });
    if (mask.indices) {
        device_call(DEVICE_SLOT(SetIndices), {object(now.indices)});
    }
    if (mask.vertex_format) {
        if (now.declaration) {
            device_call(DEVICE_SLOT(SetVertexDeclaration), {object(now.declaration)});
        } else {
            device_call(DEVICE_SLOT(SetFVF), {value(now.fvf)});
        }
    }
    if (mask.vertex_shader) {
        device_call(DEVICE_SLOT(SetVertexShader), {object(now.vertex_shader)});
    }
    if (mask.pixel_shader) {
        device_call(DEVICE_SLOT(SetPixelShader), {object(now.pixel_shader)});
    }
}

// What Direct3D must hold too after the same calls.
void Recorder::expectations(const Registers& now) {
    const auto expect = [&](std::uint32_t slot, std::initializer_list<Arg> args) {
        device_call(slot, args, Kind::expect);
    };
    for (std::uint32_t state = D3DRS_ZENABLE; state <= last_render_state; ++state) {
        expect(DEVICE_SLOT(GetRenderState), {value(state), structure(now.render_states[state])});
    }
    for (std::uint32_t stage = 0; stage < texture_stages; ++stage) {
        for (std::uint32_t state = 1; state < now.stage_states[stage].size(); ++state) {
            expect(DEVICE_SLOT(GetTextureStageState),
                   {value(stage), value(state), structure(now.stage_states[stage][state])});
        }
        expect(DEVICE_SLOT(GetTransform), {value(D3DTS_TEXTURE0 + stage), structure(now.texture_matrices[stage])});
    }
    for (std::uint32_t sampler = 0; sampler < pixel_samplers; ++sampler) {
        for (std::uint32_t state = 1; state < now.sampler_registers[sampler].size(); ++state) {
            expect(DEVICE_SLOT(GetSamplerState),
                   {value(sampler), value(state), structure(now.sampler_registers[sampler][state])});
        }
    }
    expect(DEVICE_SLOT(GetTransform), {value(D3DTS_VIEW), structure(now.view)});
    expect(DEVICE_SLOT(GetTransform), {value(D3DTS_PROJECTION), structure(now.projection)});
    for (std::uint32_t index = 0; index < 4; ++index) {
        expect(DEVICE_SLOT(GetTransform), {value(D3DTS_WORLD + index), structure(now.world[index])});
    }
    expect(DEVICE_SLOT(GetViewport), {structure(now.viewport)});
    expect(DEVICE_SLOT(GetScissorRect), {structure(now.scissor)});
    expect(DEVICE_SLOT(GetMaterial), {structure(now.material)});
    for (const auto& [index, slot] : now.lights) {
        expect(DEVICE_SLOT(GetLight), {value(index), structure(slot.light)});
    }
    expect(DEVICE_SLOT(GetVertexShaderConstantF),
           {value(0), bytes(std::as_bytes(std::span(now.vertex_floats))), value(256)});
    expect(DEVICE_SLOT(GetPixelShaderConstantF),
           {value(0), bytes(std::as_bytes(std::span(now.pixel_floats)).first(32 * 16)), value(32)});
}

// ---- Calls

std::vector<recording::Arg> Recorder::arguments(std::string_view signature, const Device* device, Args args) {
    std::vector<Arg> result;
    const auto at = [&](std::size_t size) {
        const auto address = args[result.size() + 1];
        return address ? bytes(memory_->read(address, size)) : null_arg;
    };
    const auto vertices = [&](std::uint32_t count, std::uint32_t stride) {
        const auto last = std::min(stride, std::max(device->layout->minimum_strides[0], 1u));
        return at(std::size_t{count - 1} * stride + last);
    };
    for (const char kind : signature) {
        if (result.size() + 1 >= args.size()) {
            break; // "-"
        }
        const auto word = args[result.size() + 1];
        switch (kind) {
        case 'v': result.push_back(value(word)); break;
        case 'o': result.push_back(object(word)); break;
        case 'n': {
            const auto address = word ? read32(memory_->read(word, 4)) : 0u;
            result.push_back(address ? created(address) : null_arg);
            known_.insert(address);
            break;
        }
        case 'x': result.push_back(null_arg); break;
        case 'r': result.push_back(at(sizeof(Rect))); break;
        case 'p': result.push_back(at(8)); break;
        case 'm': result.push_back(at(sizeof(Matrix))); break;
        case 'V': result.push_back(at(sizeof(Viewport))); break;
        case 'M': result.push_back(at(sizeof(Material))); break;
        case 'L': result.push_back(at(sizeof(Light))); break;
        case '4': result.push_back(at(sizeof(Vector4))); break;
        case 'R': result.push_back(args[1] ? at(std::size_t{args[1]} * sizeof(Rect)) : null_arg); break;
        case 'd': result.push_back(at(declaration_bytes(*memory_, word))); break;
        case 's': result.push_back(at(shader_bytes(*memory_, word))); break;
        case 'f':
        case 'i': result.push_back(at(std::size_t{args[3]} * 16)); break;
        case 'b': result.push_back(at(std::size_t{args[3]} * 4)); break;
        case 'U': result.push_back(vertices(element_count(args[1], args[2]).value_or(1), args[4])); break;
        case 'J': result.push_back(vertices(args[2] + args[3], args[8])); break;
        case 'I':
            result.push_back(at(std::size_t{element_count(args[1], args[4]).value_or(0)} *
                                (args[6] == D3DFMT_INDEX32 ? 4 : 2)));
            break;
        default: result.push_back(null_arg); break;
        }
    }
    return result;
}

// The pixels an unlock is about to put into a resource.
std::optional<Recorder::PendingBits> Recorder::pending_bits(Object& target, std::uint32_t slot, Args args) {
    const bool volume_method = target.type == GuestInterface::volume;
    const bool surface_method = volume_method || target.type == GuestInterface::surface;
    PendingBits bits;
    Storage* storage{};
    bool unlocks{};
    bool locks{};
    std::uint32_t flags{};
    if (surface_method) {
        auto& surface = static_cast<Surface&>(target);
        storage = &engine_.storage(surface);
        bits.object = surface.texture_level ? surface.container : surface.address;
        bits.face = surface.face;
        bits.level = surface.level;
        locks = slot == (volume_method ? PIRATES_SLOT(IDirect3DVolume9, LockBox) : PIRATES_SLOT(IDirect3DSurface9, LockRect));
        unlocks = slot == (volume_method ? PIRATES_SLOT(IDirect3DVolume9, UnlockBox)
                                         : PIRATES_SLOT(IDirect3DSurface9, UnlockRect));
        flags = locks ? args[3] : 0;
    } else if (is_texture(target.type)) {
        const std::size_t cube = target.type == GuestInterface::cube_texture;
        storage = &static_cast<Texture&>(target).storage;
        bits.object = target.address;
        locks = slot == TEXTURE_SLOT(LockRect);
        unlocks = slot == TEXTURE_SLOT(UnlockRect);
        if (locks || unlocks) {
            bits.face = cube ? args[1] : 0;
            bits.level = args[1 + cube];
            flags = locks ? args[4 + cube] : 0;
        }
    }
    const auto key = std::tuple{bits.object, bits.face, bits.level};
    if (locks) {
        lock_flags_[key] = flags;
    }
    if (!unlocks || !known_.contains(bits.object) || bits.face >= storage->faces() || bits.level >= storage->levels) {
        return std::nullopt;
    }
    const auto& level = storage->at(bits.face, bits.level);
    if (!level.mapped || !level.mapped->write) {
        return std::nullopt;
    }
    const auto found = lock_flags_.find(key);
    bits.flags = found != lock_flags_.end() ? found->second : 0;
    bits.box = level.mapped->box;
    bits.size = box_bytes(bits.box, level.layout, storage->format);
    const auto source = memory_->read(level.mapped->address, level.mapped->size);
    for (std::uint32_t slice = 0; slice < bits.size.slices; ++slice) {
        for (std::uint32_t row = 0; row < bits.size.rows; ++row) {
            const auto line = source.subspan(std::size_t{slice} * level.layout.slice_pitch +
                                                 std::size_t{row} * level.layout.row_pitch, bits.size.row);
            bits.rows.insert(bits.rows.end(), line.begin(), line.end());
        }
    }
    return bits;
}

// After a successful Lock or Unlock.
void Recorder::buffer_lock(Buffer& buffer, std::uint32_t slot, Args args) {
    if (slot == PIRATES_SLOT(IDirect3DVertexBuffer9, Lock)) {
        if (!(args[4] & D3DLOCK_READONLY)) {
            const auto size = args[2] ? args[2] : buffer.size - args[1];
            buffer_locks_[buffer.address].push_back({args[1], size, args[4]});
        }
    } else if (slot == PIRATES_SLOT(IDirect3DVertexBuffer9, Unlock) && !buffer.locks) {
        for (const auto& range : std::exchange(buffer_locks_[buffer.address], {})) {
            if (range.size) {
                write_buffer(buffer, range);
            }
        }
    }
}

std::uint32_t Recorder::call(GuestThunk thunk, Args args, const GuestMemory& memory) {
    memory_ = &memory;
    if (!active_) {
        auto* const device = thunk.type == GuestInterface::device ? engine_.find<Device>(args[0], thunk.type) : nullptr;
        // Releases and queries between frames do not begin one.
        if (!device || signature_of(thunk).empty() || !config_.wanted(frame_)) {
            return engine_.dispatch(thunk, args, memory);
        }
        begin(*device);
    }
    const auto signature = signature_of(thunk);
    std::optional<PendingBits> bits;
    auto* const target = engine_.find<Object>(args[0], thunk.type);
    if (target) {
        bits = pending_bits(*target, thunk.slot, args);
        if (thunk.type != GuestInterface::device && !signature.empty()) {
            ensure(args[0]);
        }
    }
    for (std::size_t index = 0; index < signature.size(); ++index) {
        if (signature[index] == 'o') {
            ensure(args[index + 1]);
        }
    }
    const bool resets = thunk.type == GuestInterface::device && thunk.slot == DEVICE_SLOT(Reset);
    if (resets) {
        drop("the device is reset");
        return engine_.dispatch(thunk, args, memory);
    }
    const auto result = engine_.dispatch(thunk, args, memory);
    if (!active_) {
        return result;
    }
    const auto name = [&] {
        return text("{}::{}", guest_interface_name(thunk.type), guest_method(thunk).name);
    };
    if (!signature.empty()) {
        if (static_cast<std::int32_t>(result) < 0 && guest_method(thunk).returns_value) {
            note(text("{} failed with {}", name(), hex(result)));
            return result;
        }
        std::vector<Arg> all{thunk.type == GuestInterface::device ? null_arg : object(args[0])};
        const auto rest = arguments(signature, engine_.find<Device>(args[0], GuestInterface::device), args);
        all.insert(all.end(), rest.begin(), rest.end());
        write_call(Kind::call, thunk, result, all);
    } else if (bits && result == ok) {
        write_bits(*bits);
    } else if (is_buffer(thunk.type) && target && result == ok && known_.contains(args[0])) {
        // A release may have retired the buffer, which forget() took out of the known ones.
        buffer_lock(static_cast<Buffer&>(*target), thunk.slot, args);
    } else if (thunk.type == GuestInterface::device &&
               (thunk.slot == DEVICE_SLOT(ProcessVertices) || thunk.slot == DEVICE_SLOT(SetNPatchMode) ||
                thunk.slot == DEVICE_SLOT(SetCurrentTexturePalette) ||
                thunk.slot == DEVICE_SLOT(SetSoftwareVertexProcessing))) {
        note(name() + " is not recorded");
    }
    return result;
}

void Recorder::forget(std::uint32_t address) {
    if (active_ && known_.erase(address)) {
        buffer_locks_.erase(address);
        const auto start = open(Kind::forget);
        word(address);
        close(start);
    }
}

// Called by a Present that is accepted, before the buffers rotate.
void Recorder::finish_frame(Device& device, SwapChain& chain, const GuestMemory& memory) {
    const auto frame = frame_++;
    if (!active_) {
        return;
    }
    memory_ = &memory;
    const auto address = chain.backbuffers.front();
    auto& storage = engine_.find<Surface>(address, GuestInterface::surface)->own;
    ensure(address);
    expectations(device.registers);
    if (engine_.load_host(storage, 0, 0) != ok) {
        drop("the backbuffer cannot be read");
        return;
    }
    const auto& level = storage.at(0, 0);
    const auto size = box_bytes(full_box(level.layout), level.layout, storage.format);
    const auto start = open(Kind::frame_end);
    word(static_cast<std::uint32_t>(frame));
    word(static_cast<std::uint32_t>(frame >> 32));
    word(address);
    word(level.layout.width);
    word(level.layout.height);
    word(storage.description.format);
    for (std::uint32_t row = 0; row < size.rows; ++row) {
        put(std::span(level.bytes).subspan(std::size_t{row} * level.layout.row_pitch, size.row));
    }
    close(start);
    if (!config_.wanted(frame_)) {
        active_ = false;
        config_.finished(first_, file_);
        file_ = {};
    }
}

} // namespace pirates::d3d9
