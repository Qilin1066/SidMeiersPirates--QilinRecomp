#include "d3d9_guest_engine.hpp"

#include <bit>
#include <cstring>
#include <utility>

#define DEVICE_SLOT(name) PIRATES_SLOT(IDirect3DDevice9, name)

namespace pirates::d3d9 {
namespace {

static_assert(sizeof(Light) == 104);
static_assert(sizeof(Material) == 68);
static_assert(sizeof(Viewport) == 24);
static_assert(sizeof(Matrix) == 64 && sizeof(Rect) == 16 && sizeof(DeclarationElement) == 8);

constexpr std::uint32_t declaration_end = 0xff;
constexpr std::uint32_t virtual_texture_memory = 512u * 1024u * 1024u;

template<class T>
T read_value(const GuestMemory& memory, std::uint32_t address) {
    T value{};
    std::memcpy(&value, memory.read(address, sizeof(T)).data(), sizeof(T));
    return value;
}

// Sampler numbers 256 to 260 follow the sixteen pixel samplers in the register file.
std::optional<std::uint32_t> sampler_index(std::uint32_t sampler) noexcept {
    if (sampler < pixel_samplers) {
        return sampler;
    }
    if (sampler >= D3DDMAPSAMPLER && sampler <= D3DVERTEXTEXTURESAMPLER3) {
        return sampler - D3DDMAPSAMPLER + static_cast<std::uint32_t>(pixel_samplers);
    }
    return std::nullopt;
}

// Render states that reach the renderer as fixed pipeline state and never enter a program.
constexpr bool output_only(std::uint32_t state) noexcept {
    switch (state) {
    case D3DRS_ZENABLE:
    case D3DRS_FILLMODE:
    case D3DRS_ZWRITEENABLE:
    case D3DRS_SRCBLEND:
    case D3DRS_DESTBLEND:
    case D3DRS_CULLMODE:
    case D3DRS_ZFUNC:
    case D3DRS_ALPHABLENDENABLE:
    case D3DRS_STENCILENABLE:
    case D3DRS_STENCILFAIL:
    case D3DRS_STENCILZFAIL:
    case D3DRS_STENCILPASS:
    case D3DRS_STENCILFUNC:
    case D3DRS_STENCILREF:
    case D3DRS_STENCILMASK:
    case D3DRS_STENCILWRITEMASK:
    case D3DRS_COLORWRITEENABLE:
    case D3DRS_BLENDOP:
    case D3DRS_SCISSORTESTENABLE:
    case D3DRS_SLOPESCALEDEPTHBIAS:
    case D3DRS_DEPTHBIAS: return true;
    default: return false;
    }
}

std::uint32_t last_shader_version(GuestInterface type) noexcept {
    return type == GuestInterface::vertex_shader ? 0xfffe0300u : 0xffff0300u;
}

// Copies shader tokens up to and including the end token.
std::vector<std::uint32_t> read_shader(const GuestMemory& memory, std::uint32_t address, std::uint32_t version) {
    constexpr std::size_t max_tokens = 65536;
    constexpr std::uint32_t comment = 0xfffe;
    constexpr std::uint32_t end = 0xffff;
    std::vector<std::uint32_t> tokens{version};
    while (tokens.size() < max_tokens) {
        const auto token = read_value<std::uint32_t>(memory, address + static_cast<std::uint32_t>(tokens.size() * 4));
        tokens.push_back(token);
        if (token == end) {
            return tokens;
        }
        if ((token & 0xffff) == comment) {
            const auto length = std::size_t{token >> 16 & 0x7fff};
            const auto body = memory.read(address + static_cast<std::uint32_t>(tokens.size() * 4), length * 4);
            const auto start = tokens.size();
            tokens.resize(start + length);
            std::memcpy(tokens.data() + start, body.data(), body.size());
        }
    }
    return {};
}

// The FVF with exactly these elements, or zero.
std::uint32_t equivalent_fvf(std::span<const DeclarationElement> elements) {
    std::uint32_t position = 0;
    std::uint32_t weights = 0;
    std::uint32_t indices = 0;
    std::uint32_t sets = 0;
    std::uint32_t result = 0;
    for (const auto& element : elements) {
        switch (element.usage) {
        case D3DDECLUSAGE_POSITION: position = element.type == D3DDECLTYPE_FLOAT4 ? D3DFVF_XYZW : D3DFVF_XYZ; break;
        case D3DDECLUSAGE_POSITIONT: position = D3DFVF_XYZRHW; break;
        case D3DDECLUSAGE_BLENDWEIGHT: weights = element.type + 1u; break;
        case D3DDECLUSAGE_BLENDINDICES:
            indices = 1;
            result |= element.type == D3DDECLTYPE_UBYTE4 ? D3DFVF_LASTBETA_UBYTE4
                    : element.type == D3DDECLTYPE_D3DCOLOR ? D3DFVF_LASTBETA_D3DCOLOR : 0u;
            break;
        case D3DDECLUSAGE_NORMAL: result |= D3DFVF_NORMAL; break;
        case D3DDECLUSAGE_PSIZE: result |= D3DFVF_PSIZE; break;
        case D3DDECLUSAGE_COLOR: result |= element.usage_index ? D3DFVF_SPECULAR : D3DFVF_DIFFUSE; break;
        case D3DDECLUSAGE_TEXCOORD: {
            constexpr std::array<std::uint32_t, 4> sizes{3, 0, 1, 2};
            if (element.type > D3DDECLTYPE_FLOAT4 || element.usage_index >= texture_stages) {
                return 0;
            }
            result |= sizes[element.type] << (16 + element.usage_index * 2);
            ++sets;
            break;
        }
        default: return 0;
        }
    }
    if (weights + indices) {
        position = D3DFVF_XYZ + 2 + 2 * (weights + indices);
    }
    if (sets > texture_stages || weights + indices > 5) {
        return 0;
    }
    result |= position | sets << D3DFVF_TEXCOUNT_SHIFT;
    // Order, offsets and gaps decide the rest.
    const auto layout = layout_from_fvf(result);
    return layout && std::ranges::equal(layout->declaration, elements) ? result : 0;
}

std::optional<Rect> clip(const Rect& left, const Rect& right) noexcept {
    const Rect result{std::max(left.left, right.left), std::max(left.top, right.top), std::min(left.right, right.right),
                      std::min(left.bottom, right.bottom)};
    return result.left < result.right && result.top < result.bottom ? std::optional{result} : std::nullopt;
}

} // namespace

// ---- Register bindings

RegisterTarget GuestEngine::writable(Device& device) noexcept {
    return device.recording ? RegisterTarget{device.recording->values, &device.recording->mask}
                            : RegisterTarget{device.registers, nullptr};
}

// Binds a resource identity. A recorded binding is kept alive by the recording instead of the register.
void GuestEngine::bind(Device& device, std::uint32_t& slot, std::uint32_t address) {
    pin(address);
    if (device.recording) {
        if (address) {
            device.recording->held.push_back(address);
        }
        slot = address;
    } else {
        unpin(std::exchange(slot, address));
    }
}

namespace {

// Calls visit with every resource identity in the register file.
template<class Visit>
void visit_bindings(Registers& registers, Visit&& visit) {
    for (auto& texture : registers.textures) {
        visit(texture);
    }
    for (auto& stream : registers.streams) {
        visit(stream.buffer);
    }
    visit(registers.indices);
    visit(registers.declaration);
    visit(registers.vertex_shader);
    visit(registers.pixel_shader);
}

} // namespace

void GuestEngine::unbind_registers(Device& device) {
    visit_bindings(device.registers, [&](std::uint32_t& slot) { unpin(std::exchange(slot, 0u)); });
    device.textures = {};
    device.call = {};
    device.layout = nullptr;
    device.invalidate();
}

void GuestEngine::drop_recording(Device& device) {
    const auto recording = std::move(device.recording);
    if (recording) {
        for (const auto held : recording->held) {
            unpin(held);
        }
    }
}

// ---- State blocks

std::uint32_t GuestEngine::publish_state(Device& device, StateBlock block, std::uint32_t destination,
                                         const GuestMemory& memory) {
    auto created = std::make_unique<SavedState>(std::move(block));
    created->device = device.address;
    std::erase_if(created->held = created->block.references(), [](std::uint32_t address) { return !address; });
    const auto held = created->held;
    store(memory, destination, publish(std::move(created), memory));
    for (const auto address : held) {
        pin(address);
    }
    return ok;
}

std::uint32_t GuestEngine::begin_recording(Device& device) {
    if (device.recording) {
        return invalid_call;
    }
    device.recording = std::make_unique<Recording>();
    device.recording->values = device.registers;
    return ok;
}

std::uint32_t GuestEngine::end_recording(Device& device, std::uint32_t destination, const GuestMemory& memory) {
    if (!device.recording) {
        return invalid_call;
    }
    store(memory, destination, 0);
    const auto status = publish_state(device, StateBlock(device.recording->mask, device.recording->values), destination,
                                      memory);
    drop_recording(device);
    return status;
}

std::uint32_t GuestEngine::saved_state_method(SavedState& state, std::uint32_t slot, Args args,
                                              const GuestMemory& memory) {
    auto& device = *find<Device>(state.device, GuestInterface::device);
    if (slot == PIRATES_SLOT(IDirect3DStateBlock9, GetDevice)) {
        return give(memory, args[1], state.device);
    }
    if (device.recording) {
        return invalid_call;
    }
    if (slot == PIRATES_SLOT(IDirect3DStateBlock9, Capture)) {
        state.block.capture(device.registers);
        auto held = state.block.references();
        std::erase_if(held, [](std::uint32_t address) { return !address; });
        for (const auto address : held) {
            pin(address);
        }
        for (const auto address : std::exchange(state.held, std::move(held))) {
            unpin(address);
        }
        return ok;
    }
    std::vector<std::uint32_t> previous;
    visit_bindings(device.registers, [&](std::uint32_t& binding) { previous.push_back(binding); });
    state.block.apply(device.registers);
    visit_bindings(device.registers, [&](std::uint32_t& binding) { pin(binding); });
    for (const auto address : previous) {
        unpin(address);
    }
    device.invalidate();
    return ok;
}

// ---- Shaders, declarations and queries

std::uint32_t GuestEngine::create_shader(Device& device, GuestInterface type, std::uint32_t address,
                                         std::uint32_t destination, const GuestMemory& memory) {
    store(memory, destination, 0);
    const bool vertex = type == GuestInterface::vertex_shader;
    const auto version = read_value<std::uint32_t>(memory, address);
    if (version < (vertex ? 0xfffe0100u : 0xffff0100u) || version > last_shader_version(type)) {
        return refuse("Create shader: version token " + hex(version));
    }
    auto code = read_shader(memory, address, version);
    if (code.empty()) {
        return refuse("Create shader: the token stream has no end");
    }
    if (!programs_.accepts_shader(vertex ? ProgramStage::vertex : ProgramStage::pixel, code)) {
        return refuse(text("Create shader: the program builder rejects version {} with {} tokens", hex(version),
                                  code.size()));
    }
    auto created = std::make_unique<Shader>(type);
    created->device = device.address;
    created->code = std::make_shared<const std::vector<std::uint32_t>>(std::move(code));
    store(memory, destination, publish(std::move(created), memory));
    return ok;
}

std::uint32_t GuestEngine::shader_method(Shader& shader, std::uint32_t slot, Args args, const GuestMemory& memory) {
    if (slot == PIRATES_SLOT(IDirect3DVertexShader9, GetDevice)) {
        return give(memory, args[1], shader.device);
    }
    const auto bytes = std::as_bytes(std::span(*shader.code));
    if (args[1]) {
        if (read_value<std::uint32_t>(memory, args[2]) < bytes.size()) {
            return static_cast<std::uint32_t>(D3DERR_MOREDATA);
        }
        std::ranges::copy(bytes, output(memory, args[1], bytes.size()).begin());
    }
    store(memory, args[2], static_cast<std::uint32_t>(bytes.size()));
    return ok;
}

std::uint32_t GuestEngine::create_declaration(Device& device, std::uint32_t address, std::uint32_t destination,
                                              const GuestMemory& memory) {
    store(memory, destination, 0);
    auto created = std::make_unique<Declaration>();
    for (std::uint32_t index = 0;; ++index) {
        const auto element = read_value<DeclarationElement>(
            memory, address + index * static_cast<std::uint32_t>(sizeof(DeclarationElement)));
        if (element.stream == declaration_end) {
            break;
        }
        if (index == MAXD3DDECLLENGTH) {
            return refuse("CreateVertexDeclaration: the element list has no end");
        }
        created->elements.push_back(element);
    }
    auto layout = layout_from_declaration(created->elements);
    if (!layout) {
        return refuse(text("CreateVertexDeclaration: {} elements are not a supported layout",
                                  created->elements.size()));
    }
    created->layout = std::move(*layout);
    created->device = device.address;
    store(memory, destination, publish(std::move(created), memory));
    return ok;
}

std::uint32_t GuestEngine::declaration_method(Declaration& declaration, std::uint32_t slot, Args args,
                                              const GuestMemory& memory) {
    if (slot == PIRATES_SLOT(IDirect3DVertexDeclaration9, GetDevice)) {
        return give(memory, args[1], declaration.device);
    }
    const auto count = static_cast<std::uint32_t>(declaration.elements.size()) + 1;
    if (args[1]) {
        const auto result = output(memory, args[1], count * sizeof(DeclarationElement));
        const auto elements = std::as_bytes(std::span(declaration.elements));
        std::ranges::copy(elements, result.begin());
        constexpr DeclarationElement end{declaration_end, 0, D3DDECLTYPE_UNUSED, 0, 0, 0};
        std::memcpy(result.data() + elements.size(), &end, sizeof(end));
    }
    store(memory, args[2], count);
    return ok;
}

// An active FVF is visible as an equivalent declaration, which the device creates once.
std::uint32_t GuestEngine::current_declaration(Device& device, std::uint32_t destination, const GuestMemory& memory) {
    const auto& registers = device.registers;
    if (registers.declaration || !registers.fvf) {
        return give(memory, destination, registers.declaration);
    }
    const auto known = device.fvf_declarations.find(registers.fvf);
    if (known != device.fvf_declarations.end()) {
        return give(memory, destination, known->second);
    }
    auto layout = layout_from_fvf(registers.fvf);
    if (!layout) {
        return refuse("GetVertexDeclaration: FVF " + hex(registers.fvf));
    }
    auto created = std::make_unique<Declaration>();
    created->elements = layout->declaration;
    created->layout = std::move(*layout);
    created->device = device.address;
    created->refs = 0;
    created->pins = 1;
    const auto address = publish(std::move(created), memory);
    device.fvf_declarations.emplace(registers.fvf, address);
    return give(memory, destination, address);
}

std::uint32_t GuestEngine::create_query(Device& device, std::uint32_t kind, std::uint32_t destination,
                                        const GuestMemory& memory) {
    if (kind != D3DQUERYTYPE_EVENT && kind != D3DQUERYTYPE_OCCLUSION) {
        return refuse(text("CreateQuery: type {} is not supported", kind), not_available);
    }
    if (!destination) {
        return ok; // A support test.
    }
    auto created = std::make_unique<Query>();
    created->kind = kind;
    created->device = device.address;
    store(memory, destination, publish(std::move(created), memory));
    return ok;
}

// A renderer without occlusion counts reports the full viewport as visible, so no guest hides an object that was never
// measured.
std::uint32_t GuestEngine::query_method(Query& query, std::uint32_t slot, Args args, const GuestMemory& memory) {
    const auto& device = *find<Device>(query.device, GuestInterface::device);
    switch (slot) {
    case PIRATES_SLOT(IDirect3DQuery9, GetDevice): return give(memory, args[1], query.device);
    case PIRATES_SLOT(IDirect3DQuery9, GetType): return query.kind;
    case PIRATES_SLOT(IDirect3DQuery9, GetDataSize): return 4;
    case PIRATES_SLOT(IDirect3DQuery9, Issue):
        if (args[1] == D3DISSUE_BEGIN && query.kind == D3DQUERYTYPE_OCCLUSION) {
            if (query.building) {
                renderer_->end_occlusion(query.occlusion);
            }
            renderer_->forget_occlusion(query.occlusion);
            query.occlusion = renderer_->begin_occlusion();
            query.building = true;
            return ok;
        }
        if (args[1] != D3DISSUE_END) {
            return invalid_call;
        }
        if (std::exchange(query.building, false)) {
            renderer_->end_occlusion(query.occlusion);
        }
        query.mark = renderer_->mark();
        query.issued = true;
        return ok;
    default: break;
    }
    if (query.building || (args[3] & ~static_cast<std::uint32_t>(D3DGETDATA_FLUSH))) {
        return invalid_call;
    }
    constexpr std::uint32_t not_yet = 1; // S_FALSE
    if (query.issued && !renderer_->reached(query.mark)) {
        return not_yet;
    }
    std::uint32_t value = 1;
    if (query.kind == D3DQUERYTYPE_OCCLUSION) {
        value = device.registers.viewport.width * device.registers.viewport.height;
        if (query.occlusion) {
            const auto samples = renderer_->occlusion(query.occlusion);
            if (!samples) {
                return not_yet;
            }
            value = static_cast<std::uint32_t>(std::min<std::uint64_t>(*samples, 0xffffffffu));
        } else {
            report("Occlusion query: the renderer has no count, so the whole viewport is reported");
        }
    }
    if (args[1] && args[2]) {
        const auto size = std::min<std::size_t>(args[2], sizeof(value));
        std::memcpy(output(memory, args[1], size).data(), &value, size);
    }
    return ok;
}

// ---- Device methods

std::uint32_t GuestEngine::set_target(Device& device, std::uint32_t index, std::uint32_t address) {
    if (index >= render_targets) {
        return invalid_call;
    }
    if (!address) {
        if (!index) {
            return invalid_call;
        }
        bind_target(device, device.targets[index], 0);
        return ok;
    }
    if (index) {
        return refuse(text("SetRenderTarget: index {} exceeds the one simultaneous target in the caps", index));
    }
    auto* const surface = child<Surface>(device, address, GuestInterface::surface);
    if (!surface || !storage(*surface).description.render_target) {
        return refuse("SetRenderTarget: " + hex(address) + " is not a render target");
    }
    bind_target(device, device.targets[index], address);
    reset_view(device);
    return ok;
}

std::uint32_t GuestEngine::set_depth(Device& device, std::uint32_t address) {
    if (address) {
        auto* const surface = child<Surface>(device, address, GuestInterface::surface);
        if (!surface || !storage(*surface).description.depth_stencil) {
            return refuse("SetDepthStencilSurface: " + hex(address) + " is not a depth surface");
        }
    }
    bind_target(device, device.depth, address);
    return ok;
}

std::uint32_t GuestEngine::clear(Device& device, Args args, const GuestMemory& memory) {
    const auto count = args[1];
    const auto flags = args[3];
    const auto z = std::bit_cast<float>(args[5]);
    constexpr std::uint32_t known = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL;
    if (!flags || (flags & ~known) || (count && !args[2]) || ((flags & D3DCLEAR_ZBUFFER) && !(z >= 0 && z <= 1))) {
        return refuse(text("Clear: flags {} with {} rectangles and depth {}", hex(flags), count, z));
    }
    if (device.lost) {
        return ok; // As Direct3D does: a lost device takes drawing and shows none. Its images may be gone.
    }
    if (const auto status = resolve_targets(device); status != ok) {
        return status;
    }
    auto* const depth = find<Surface>(device.depth, GuestInterface::surface);
    if (((flags & D3DCLEAR_ZBUFFER) && !depth) ||
        ((flags & D3DCLEAR_STENCIL) && (!depth || !storage(*depth).format.stencil))) {
        return refuse("Clear: flags " + hex(flags) + " need an attachment that is not bound");
    }
    const auto& registers = device.registers;
    const auto& viewport = registers.viewport;
    std::optional<Rect> bounds = Rect{static_cast<std::int32_t>(viewport.x), static_cast<std::int32_t>(viewport.y),
                                      static_cast<std::int32_t>(viewport.x + viewport.width),
                                      static_cast<std::int32_t>(viewport.y + viewport.height)};
    if (registers.render_states[D3DRS_SCISSORTESTENABLE]) {
        bounds = clip(*bounds, registers.scissor);
    }
    std::vector<Rect> rects;
    if (bounds && !count) {
        rects.push_back(*bounds);
    } else if (bounds) {
        const auto words = memory.read(args[2], std::size_t{count} * sizeof(Rect));
        for (std::uint32_t index = 0; index < count; ++index) {
            Rect rect;
            std::memcpy(&rect, words.data() + index * sizeof(Rect), sizeof(rect));
            if (const auto visible = clip(rect, *bounds)) {
                rects.push_back(*visible);
            }
        }
    }
    if (rects.empty()) {
        return ok;
    }
    const auto status = renderer_->clear(device.call.targets, rects, flags, args[4], z, args[6]);
    if (status != ok) {
        return refuse("Clear: the renderer failed with " + hex(status), status);
    }
    if (flags & D3DCLEAR_TARGET) {
        for (const auto address : device.targets) {
            if (auto* const target = find<Surface>(address, GuestInterface::surface)) {
                note_written(storage(*target), target->face, target->level);
            }
        }
    }
    if (depth && (flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL))) {
        note_written(storage(*depth), depth->face, depth->level);
    }
    return ok;
}

// The device's cursor is the host's pointer, which the config's functions show.
void GuestEngine::show_cursor(const Device& device) const {
    if (config_.cursor) {
        config_.cursor(device.cursor_visible ? device.cursor.get() : nullptr);
    }
}

std::uint32_t GuestEngine::cursor_method(Device& device, std::uint32_t slot, Args args) {
    if (slot == DEVICE_SLOT(ShowCursor)) {
        const bool before = std::exchange(device.cursor_visible, args[1] != 0);
        if (before != device.cursor_visible) {
            show_cursor(device);
        }
        return before;
    }
    if (slot == DEVICE_SLOT(SetCursorPosition)) {
        if (config_.cursor_position) {
            config_.cursor_position(std::bit_cast<std::int32_t>(args[1]), std::bit_cast<std::int32_t>(args[2]));
        }
        return 0;
    }
    auto* const surface = child<Surface>(device, args[3], GuestInterface::surface);
    if (!surface) {
        return invalid_call;
    }
    auto& image = storage(*surface);
    const auto& layout = image.at(surface->face, surface->level).layout;
    if (image.description.format != D3DFMT_A8R8G8B8 || !std::has_single_bit(layout.width) ||
        !std::has_single_bit(layout.height) || args[1] >= layout.width || args[2] >= layout.height) {
        return refuse(text("SetCursorProperties: {}x{} format {}", layout.width, layout.height,
                                  hex(image.description.format)));
    }
    if (!config_.cursor) {
        return refuse("SetCursorProperties: accepted, but presented frames do not show the cursor", ok);
    }
    if (const auto status = load_host(image, surface->face, surface->level); status != ok) {
        return status;
    }
    auto picture = std::make_unique<CursorPicture>(CursorPicture{layout.width, layout.height, args[1], args[2], {}});
    picture->bgra.resize(std::size_t{layout.width} * layout.height * 4);
    const auto& bytes = image.at(surface->face, surface->level).bytes;
    for (std::size_t row = 0; !bytes.empty() && row < layout.height; ++row) {
        std::memcpy(picture->bgra.data() + row * layout.width * 4, bytes.data() + row * layout.row_pitch,
                    std::size_t{layout.width} * 4);
    }
    device.cursor = std::move(picture);
    if (device.cursor_visible) {
        show_cursor(device);
    }
    return ok;
}

std::uint32_t GuestEngine::device_method(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory) {
    auto& registers = device.registers;
    if (!device.targets[0]) { // A Reset failed and left no swap chain: only another one helps.
        switch (slot) {
        case DEVICE_SLOT(TestCooperativeLevel): return static_cast<std::uint32_t>(D3DERR_DEVICENOTRESET);
        case DEVICE_SLOT(Reset): return reset(device, args[1], memory);
        default: return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
        }
    }
    auto& chain = *find<SwapChain>(device.chain, GuestInterface::swap_chain);
    switch (slot) {
    case DEVICE_SLOT(TestCooperativeLevel): {
        const auto window = chain.parameters.window ? chain.parameters.window : device.creation[2];
        if (!chain.parameters.windowed && !window_live(window)) {
            return static_cast<std::uint32_t>(D3DERR_DEVICELOST);
        }
        return device.lost ? static_cast<std::uint32_t>(D3DERR_DEVICENOTRESET) : ok;
    }
    case DEVICE_SLOT(GetAvailableTextureMem): return virtual_texture_memory;
    case DEVICE_SLOT(EvictManagedResources): return ok; // The renderer owns video memory.
    case DEVICE_SLOT(GetDirect3D): return give(memory, args[1], device.factory);
    case DEVICE_SLOT(GetDeviceCaps): return write_caps(args[1], memory);
    case DEVICE_SLOT(GetDisplayMode): return args[1] ? invalid_call : display_mode(chain, args[2], memory);
    case DEVICE_SLOT(GetCreationParameters):
        std::memcpy(output(memory, args[1], sizeof(device.creation)).data(), device.creation.data(),
                    sizeof(device.creation));
        return ok;
    case DEVICE_SLOT(SetCursorProperties):
    case DEVICE_SLOT(SetCursorPosition):
    case DEVICE_SLOT(ShowCursor): return cursor_method(device, slot, args);
    case DEVICE_SLOT(CreateAdditionalSwapChain):
        store(memory, args[2], 0);
        return refuse("CreateAdditionalSwapChain is not supported");
    case DEVICE_SLOT(GetSwapChain):
        store(memory, args[2], 0);
        return args[1] ? invalid_call : give(memory, args[2], device.chain);
    case DEVICE_SLOT(GetNumberOfSwapChains): return 1;
    case DEVICE_SLOT(Reset): return reset(device, args[1], memory);
    case DEVICE_SLOT(GetBackBuffer):
        return args[1] ? invalid_call : backbuffer(chain, args[2], args[3], args[4], memory);
    case DEVICE_SLOT(GetRasterStatus): return args[1] ? invalid_call : raster_status(device, args[2], memory);
    case DEVICE_SLOT(SetDialogBoxMode): return args[1] ? refuse("SetDialogBoxMode: GDI dialogs are not supported") : ok;
    case DEVICE_SLOT(SetGammaRamp):
        if (!args[1]) {
            device.gamma = std::make_unique<GammaRamp>(read_value<GammaRamp>(memory, args[3]));
            device.gamma_changed = true;
        }
        return 0;
    case DEVICE_SLOT(GetGammaRamp): {
        if (args[1]) {
            return 0;
        }
        GammaRamp ramp;
        for (std::size_t index = 0; index < ramp.size(); ++index) {
            ramp[index] = static_cast<std::uint16_t>(index % 256 * 257);
        }
        const auto& current = device.gamma ? *device.gamma : ramp;
        std::memcpy(output(memory, args[2], sizeof(ramp)).data(), current.data(), sizeof(ramp));
        return 0;
    }
    case DEVICE_SLOT(CreateTexture): return create_texture(device, GuestInterface::texture, args, memory);
    case DEVICE_SLOT(CreateVolumeTexture): return create_texture(device, GuestInterface::volume_texture, args, memory);
    case DEVICE_SLOT(CreateCubeTexture): return create_texture(device, GuestInterface::cube_texture, args, memory);
    case DEVICE_SLOT(CreateVertexBuffer): return create_buffer(device, GuestInterface::vertex_buffer, args, memory);
    case DEVICE_SLOT(CreateIndexBuffer): return create_buffer(device, GuestInterface::index_buffer, args, memory);
    case DEVICE_SLOT(CreateRenderTarget):
    case DEVICE_SLOT(CreateDepthStencilSurface):
    case DEVICE_SLOT(CreateOffscreenPlainSurface): return create_surface(device, slot, args, memory);
    case DEVICE_SLOT(UpdateSurface): return update_surface(device, args, memory);
    case DEVICE_SLOT(UpdateTexture): return update_texture(device, args);
    case DEVICE_SLOT(GetRenderTargetData): return read_target(device, args);
    case DEVICE_SLOT(GetFrontBufferData): return args[1] ? invalid_call : front_buffer(chain, args[2]);
    case DEVICE_SLOT(StretchRect): return stretch_rect(device, args, memory);
    case DEVICE_SLOT(ColorFill): return color_fill(device, args, memory);
    case DEVICE_SLOT(SetRenderTarget): return set_target(device, args[1], args[2]);
    case DEVICE_SLOT(SetDepthStencilSurface): return set_depth(device, args[1]);
    case DEVICE_SLOT(GetRenderTarget):
    case DEVICE_SLOT(GetDepthStencilSurface): {
        const bool color = slot == DEVICE_SLOT(GetRenderTarget);
        if (color && args[1] >= render_targets) {
            return invalid_call;
        }
        const auto address = color ? device.targets[args[1]] : device.depth;
        give(memory, args[color ? 2 : 1], address);
        return address ? ok : static_cast<std::uint32_t>(D3DERR_NOTFOUND);
    }
    case DEVICE_SLOT(BeginScene):
    case DEVICE_SLOT(EndScene): {
        const bool entering = slot == DEVICE_SLOT(BeginScene);
        if (device.inside_scene == entering) {
            return invalid_call;
        }
        device.inside_scene = entering;
        return ok;
    }
    case DEVICE_SLOT(Clear): return clear(device, args, memory);
    case DEVICE_SLOT(CreateStateBlock):
        store(memory, args[2], 0);
        if (args[1] < D3DSBT_ALL || args[1] > D3DSBT_VERTEXSTATE || device.recording) {
            return invalid_call;
        }
        return publish_state(device, StateBlock(args[1], registers), args[2], memory);
    case DEVICE_SLOT(BeginStateBlock): return begin_recording(device);
    case DEVICE_SLOT(EndStateBlock): return end_recording(device, args[1], memory);
    case DEVICE_SLOT(SetClipStatus):
        device.clip_status = read_value<std::array<std::uint32_t, 2>>(memory, args[1]);
        return ok;
    case DEVICE_SLOT(GetClipStatus):
        std::memcpy(output(memory, args[1], sizeof(device.clip_status)).data(), device.clip_status.data(),
                    sizeof(device.clip_status));
        return ok;
    case DEVICE_SLOT(ValidateDevice):
        store(memory, args[1], 1);
        return device.lost || resolve_draw_state(device) == ok ? ok : static_cast<std::uint32_t>(D3DERR_CONFLICTINGRENDERSTATE);
    case DEVICE_SLOT(SetPaletteEntries):
        device.palettes.insert_or_assign(args[1], read_value<std::array<std::byte, 1024>>(memory, args[2]));
        return ok;
    case DEVICE_SLOT(GetPaletteEntries): {
        const auto entry = device.palettes.find(args[1]);
        if (entry == device.palettes.end()) {
            return invalid_call;
        }
        std::ranges::copy(entry->second, output(memory, args[2], entry->second.size()).begin());
        return ok;
    }
    case DEVICE_SLOT(SetCurrentTexturePalette):
        if (!device.palettes.contains(args[1])) {
            return invalid_call;
        }
        device.palette = args[1];
        return ok;
    case DEVICE_SLOT(GetCurrentTexturePalette): store(memory, args[1], device.palette); return ok;
    case DEVICE_SLOT(SetSoftwareVertexProcessing): device.software_vertices = args[1] != 0; return ok;
    case DEVICE_SLOT(GetSoftwareVertexProcessing): return device.software_vertices;
    case DEVICE_SLOT(SetNPatchMode): {
        const auto segments = std::bit_cast<float>(args[1]);
        if (segments > 1) {
            return refuse(text("SetNPatchMode: {} segments", segments));
        }
        device.patch_segments = args[1];
        return ok;
    }
    case DEVICE_SLOT(GetNPatchMode): return device.patch_segments;
    case DEVICE_SLOT(DrawPrimitive):
        return draw(device, {.primitive = args[1], .primitives = args[3], .first = args[2]}, memory);
    case DEVICE_SLOT(DrawIndexedPrimitive):
        return draw(device, {.primitive = args[1], .primitives = args[6],
                             .base_vertex = std::bit_cast<std::int32_t>(args[2]), .first = args[5], .indexed = true},
                    memory);
    case DEVICE_SLOT(DrawPrimitiveUP):
        return draw(device, {.primitive = args[1], .primitives = args[2], .user = true, .user_vertices = args[3],
                             .user_stride = args[4]}, memory);
    case DEVICE_SLOT(DrawIndexedPrimitiveUP): {
        const auto vertices = std::uint64_t{args[2]} + args[3];
        if ((args[6] != D3DFMT_INDEX16 && args[6] != D3DFMT_INDEX32) || vertices > 0xffffffffu) {
            return refuse(text("DrawIndexedPrimitiveUP: index format {}", hex(args[6])));
        }
        return draw(device, {.primitive = args[1], .primitives = args[4], .indexed = true, .user = true,
                             .user_vertices = args[7], .user_vertex_count = static_cast<std::uint32_t>(vertices),
                             .user_stride = args[8], .user_indices = args[5],
                             .user_indices_32 = args[6] == D3DFMT_INDEX32}, memory);
    }
    case DEVICE_SLOT(ProcessVertices): return refuse("ProcessVertices is not supported");
    case DEVICE_SLOT(DrawRectPatch):
    case DEVICE_SLOT(DrawTriPatch):
    case DEVICE_SLOT(DeletePatch): return refuse("Patch primitives are not supported");
    case DEVICE_SLOT(CreateVertexDeclaration): return create_declaration(device, args[1], args[2], memory);
    case DEVICE_SLOT(GetVertexDeclaration): return current_declaration(device, args[1], memory);
    case DEVICE_SLOT(CreateVertexShader):
        return create_shader(device, GuestInterface::vertex_shader, args[1], args[2], memory);
    case DEVICE_SLOT(CreatePixelShader):
        return create_shader(device, GuestInterface::pixel_shader, args[1], args[2], memory);
    case DEVICE_SLOT(CreateQuery): return create_query(device, args[1], args[2], memory);
    case DEVICE_SLOT(SetLight):
    case DEVICE_SLOT(GetLight):
    case DEVICE_SLOT(LightEnable):
    case DEVICE_SLOT(GetLightEnable): return light_method(device, slot, args, memory);
    case DEVICE_SLOT(SetVertexShaderConstantF):
    case DEVICE_SLOT(GetVertexShaderConstantF):
    case DEVICE_SLOT(SetVertexShaderConstantI):
    case DEVICE_SLOT(GetVertexShaderConstantI):
    case DEVICE_SLOT(SetVertexShaderConstantB):
    case DEVICE_SLOT(GetVertexShaderConstantB):
    case DEVICE_SLOT(SetPixelShaderConstantF):
    case DEVICE_SLOT(GetPixelShaderConstantF):
    case DEVICE_SLOT(SetPixelShaderConstantI):
    case DEVICE_SLOT(GetPixelShaderConstantI):
    case DEVICE_SLOT(SetPixelShaderConstantB):
    case DEVICE_SLOT(GetPixelShaderConstantB): return constants(device, slot, args, memory);
    case DEVICE_SLOT(SetTexture):
    case DEVICE_SLOT(SetStreamSource):
    case DEVICE_SLOT(SetStreamSourceFreq):
    case DEVICE_SLOT(SetIndices):
    case DEVICE_SLOT(SetVertexDeclaration):
    case DEVICE_SLOT(SetFVF):
    case DEVICE_SLOT(SetVertexShader):
    case DEVICE_SLOT(SetPixelShader): return input_method(device, slot, args, memory);
    default: return state_method(device, slot, args, memory);
    }
}

// ---- Registers

std::uint32_t GuestEngine::light_method(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory) {
    const auto index = args[1];
    if (slot == DEVICE_SLOT(SetLight)) {
        const auto light = read_value<Light>(memory, args[2]);
        if (light.type < D3DLIGHT_POINT || light.type > D3DLIGHT_DIRECTIONAL) {
            return refuse(text("SetLight: type {}", light.type));
        }
        const auto target = writable(device);
        target.registers.lights[index].light = light;
        if (target.mask) {
            target.mask->lights.insert(index);
        } else {
            device.lights_changed = device.programs_changed = true;
        }
        return ok;
    }
    if (slot == DEVICE_SLOT(LightEnable)) {
        const auto target = writable(device);
        target.registers.lights[index].enabled = args[2] != 0; // An unset light starts with the default values.
        if (target.mask) {
            target.mask->light_enables.insert(index);
        } else {
            device.lights_changed = device.programs_changed = true;
        }
        return ok;
    }
    const auto light = device.registers.lights.find(index);
    if (light == device.registers.lights.end()) {
        return invalid_call;
    }
    if (slot == DEVICE_SLOT(GetLightEnable)) {
        store(memory, args[2], light->second.enabled ? 128u : 0u); // The runtime's value for an enabled light.
    } else {
        std::memcpy(output(memory, args[2], sizeof(Light)).data(), &light->second.light, sizeof(Light));
    }
    return ok;
}

std::uint32_t GuestEngine::constants(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory) {
    const auto first = args[1];
    const auto count = args[3];
    const auto target = writable(device);
    const auto in_range = [&](std::size_t limit) { return first <= limit && count <= limit - first; };
    const auto failure = [&] {
        return refuse(text("Shader constants: {} registers from {} exceed the register file", count, first));
    };
    const auto set_values = [&](auto& values, auto* mask) {
        using Value = std::ranges::range_value_t<decltype(values)>;
        if (!in_range(values.size())) {
            return failure();
        }
        const auto bytes = memory.read(args[2], count * sizeof(Value));
        if (!target.mask && std::memcmp(values.data() + first, bytes.data(), bytes.size()) == 0) {
            return ok;
        }
        std::memcpy(values.data() + first, bytes.data(), bytes.size());
        for (std::uint32_t index = 0; mask && index < count; ++index) {
            mask->set(first + index);
        }
        device.constants_changed = device.pixel_constants_changed = device.constants_changed || !target.mask;
        return ok;
    };
    const auto get_values = [&](const auto& values) {
        using Value = std::ranges::range_value_t<decltype(values)>;
        if (!in_range(values.size())) {
            return failure();
        }
        const auto result = output(memory, args[2], count * sizeof(Value));
        std::memcpy(result.data(), values.data() + first, result.size());
        return ok;
    };
    const auto set_bools = [&](std::uint32_t& values, auto* mask) {
        if (!in_range(16)) {
            return failure();
        }
        const auto bytes = memory.read(args[2], std::size_t{count} * 4);
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto bit = 1u << (first + index);
            values = read32(bytes, std::size_t{index} * 4) ? values | bit : values & ~bit;
            if (mask) {
                mask->set(first + index);
            }
        }
        device.constants_changed = device.pixel_constants_changed = device.constants_changed || !target.mask;
        return ok;
    };
    const auto get_bools = [&](std::uint32_t values) {
        if (!in_range(16)) {
            return failure();
        }
        const auto result = output(memory, args[2], std::size_t{count} * 4);
        for (std::uint32_t index = 0; index < count; ++index) {
            write32(result, std::size_t{index} * 4, values >> (first + index) & 1);
        }
        return ok;
    };
    auto& live = device.registers;
    auto& values = target.registers;
    auto* const mask = target.mask;
    switch (slot) {
    case DEVICE_SLOT(SetVertexShaderConstantF): return set_values(
        values.vertex_floats, mask ? &mask->vertex_floats : nullptr);
    case DEVICE_SLOT(SetVertexShaderConstantI): return set_values(
        values.vertex_ints, mask ? &mask->vertex_ints : nullptr);
    case DEVICE_SLOT(SetVertexShaderConstantB): return set_bools(
        values.vertex_bools, mask ? &mask->vertex_bools : nullptr);
    case DEVICE_SLOT(SetPixelShaderConstantF): return set_values(
        values.pixel_floats, mask ? &mask->pixel_floats : nullptr);
    case DEVICE_SLOT(SetPixelShaderConstantI): return set_values(values.pixel_ints, mask ? &mask->pixel_ints : nullptr);
    case DEVICE_SLOT(SetPixelShaderConstantB): return set_bools(
        values.pixel_bools, mask ? &mask->pixel_bools : nullptr);
    case DEVICE_SLOT(GetVertexShaderConstantF): return get_values(live.vertex_floats);
    case DEVICE_SLOT(GetVertexShaderConstantI): return get_values(live.vertex_ints);
    case DEVICE_SLOT(GetVertexShaderConstantB): return get_bools(live.vertex_bools);
    case DEVICE_SLOT(GetPixelShaderConstantF): return get_values(live.pixel_floats);
    case DEVICE_SLOT(GetPixelShaderConstantI): return get_values(live.pixel_ints);
    case DEVICE_SLOT(GetPixelShaderConstantB): return get_bools(live.pixel_bools);
    default: return invalid_call;
    }
}

// Calls that bind resources or select the vertex format.
std::uint32_t GuestEngine::input_method(Device& device, std::uint32_t slot, Args args, const GuestMemory&) {
    const auto target = writable(device);
    auto& registers = target.registers;
    auto* const mask = target.mask;
    switch (slot) {
    case DEVICE_SLOT(SetTexture): {
        const auto index = sampler_index(args[1]);
        const auto* const selected = args[2] ? texture(device, args[2]) : nullptr;
        if (!index || (args[2] && (!selected || selected->storage.pool == D3DPOOL_SCRATCH))) {
            return refuse(text("SetTexture: sampler {} with {}", args[1], hex(args[2])));
        }
        if (!mask && registers.textures[*index] == args[2]) {
            return ok;
        }
        bind(device, registers.textures[*index], args[2]);
        if (mask) {
            mask->textures.set(*index);
        } else {
            device.textures_changed = true;
        }
        return ok;
    }
    case DEVICE_SLOT(SetStreamSource): {
        const auto stream = args[1];
        if (stream >= vertex_streams ||
            (args[2] && !child<Buffer>(device, args[2], GuestInterface::vertex_buffer))) {
            return refuse(text("SetStreamSource: stream {} with {}", stream, hex(args[2])));
        }
        auto& binding = registers.streams[stream];
        if (!mask && args[2] && binding.buffer == args[2] && binding.offset == args[3] && binding.stride == args[4]) {
            return ok;
        }
        bind(device, binding.buffer, args[2]);
        // A null buffer keeps the previous offset and stride, as the runtime does.
        if (args[2]) {
            binding.offset = args[3];
            binding.stride = args[4];
        }
        if (mask) {
            mask->streams.set(stream);
        }
        return ok;
    }
    case DEVICE_SLOT(SetStreamSourceFreq): {
        constexpr std::uint32_t both = 0xc0000000; // D3DSTREAMSOURCE_INDEXEDDATA and INSTANCEDATA
        if (args[1] >= vertex_streams || !args[2] || (args[2] & both) == both) {
            return invalid_call;
        }
        registers.streams[args[1]].frequency = args[2];
        if (mask) {
            mask->stream_frequencies.set(args[1]);
        }
        return ok;
    }
    case DEVICE_SLOT(SetIndices):
        if (args[1] && !child<Buffer>(device, args[1], GuestInterface::index_buffer)) {
            return refuse("SetIndices: " + hex(args[1]) + " is not an index buffer");
        }
        if (!mask && registers.indices == args[1]) {
            return ok;
        }
        bind(device, registers.indices, args[1]);
        if (mask) {
            mask->indices = true;
        }
        return ok;
    case DEVICE_SLOT(SetVertexDeclaration):
    case DEVICE_SLOT(SetFVF): {
        const bool declaration = slot == DEVICE_SLOT(SetVertexDeclaration);
        if (declaration ? args[1] && !child<Declaration>(device, args[1], GuestInterface::vertex_declaration)
                        : args[1] && !layouts_.contains(args[1]) && !layout_from_fvf(args[1])) {
            return refuse((declaration ? "SetVertexDeclaration: " : "SetFVF: ") + hex(args[1]));
        }
        if (!declaration && !args[1]) {
            return ok; // The runtime ignores a zero FVF.
        }
        const auto selected = declaration ? args[1] : 0u;
        const auto fvf = declaration ? 0u : args[1];
        if (!mask && registers.declaration == selected && registers.fvf == fvf) {
            return ok;
        }
        bind(device, registers.declaration, selected);
        registers.fvf = fvf;
        if (mask) {
            mask->vertex_format = true;
        } else {
            device.layout_changed = true;
        }
        return ok;
    }
    case DEVICE_SLOT(SetVertexShader):
    case DEVICE_SLOT(SetPixelShader): {
        const bool vertex = slot == DEVICE_SLOT(SetVertexShader);
        const auto type = vertex ? GuestInterface::vertex_shader : GuestInterface::pixel_shader;
        if (args[1] && !child<Shader>(device, args[1], type)) {
            return refuse(text("{}: {} is not such a shader", guest_interface_name(type), hex(args[1])));
        }
        auto& binding = vertex ? registers.vertex_shader : registers.pixel_shader;
        if (!mask && binding == args[1]) {
            return ok;
        }
        bind(device, binding, args[1]);
        if (mask) {
            (vertex ? mask->vertex_shader : mask->pixel_shader) = true;
        } else {
            device.programs_changed = true;
        }
        return ok;
    }
    default: return invalid_call;
    }
}

std::uint32_t GuestEngine::state_method(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory) {
    const auto target = writable(device);
    auto& registers = target.registers;
    auto& live = device.registers;
    auto* const mask = target.mask;
    const auto changed = [&](bool& flag) { flag = flag || !mask; };
    const auto write_value = [&]<class T>(std::uint32_t address, const T& value) {
        std::memcpy(output(memory, address, sizeof(T)).data(), &value, sizeof(T));
        return ok;
    };
    switch (slot) {
    case DEVICE_SLOT(SetRenderState): {
        const auto state = args[1];
        if (!mask && state < live.render_states.size() && live.render_states[state] == args[2]) {
            return ok;
        }
        const auto status = set_render_state(registers, state, args[2]);
        if (status != ok) {
            return refuse(text("SetRenderState: state {} value {}", state, hex(args[2])), status);
        }
        if (mask) {
            mask->render_states.set(state);
        } else {
            device.output_changed = true;
            device.programs_changed = device.programs_changed || !output_only(state);
        }
        return ok;
    }
    case DEVICE_SLOT(GetRenderState):
        if (args[1] >= live.render_states.size()) {
            return invalid_call;
        }
        store(memory, args[2], live.render_states[args[1]]);
        return ok;
    case DEVICE_SLOT(SetTextureStageState): {
        const auto stage = args[1];
        const auto state = args[2];
        const auto value = args[3];
        if (!mask && stage < texture_stages && state < live.stage_states[stage].size() &&
            live.stage_states[stage][state] == value) {
            return ok;
        }
        const auto status = set_stage_state(registers, stage, state, value);
        if (status != ok) {
            return refuse(text("SetTextureStageState: stage {} state {} value {}", stage, state, hex(value)),
                status);
        }
        if (mask) {
            mask->stage_states[stage].set(state);
        }
        changed(device.programs_changed);
        return ok;
    }
    case DEVICE_SLOT(GetTextureStageState):
        if (args[1] >= texture_stages || !args[2] || args[2] >= live.stage_states[0].size()) {
            return invalid_call;
        }
        store(memory, args[3], live.stage_states[args[1]][args[2]]);
        return ok;
    case DEVICE_SLOT(SetSamplerState):
    case DEVICE_SLOT(GetSamplerState): {
        const auto index = sampler_index(args[1]);
        const auto state = args[2];
        if (!index || !state || state >= live.sampler_registers[0].size()) {
            return refuse(text("Sampler state: sampler {} state {}", args[1], state));
        }
        if (slot == DEVICE_SLOT(GetSamplerState)) {
            store(memory, args[3], live.sampler_registers[*index][state]);
            return ok;
        }
        if (!mask && live.sampler_registers[*index][state] == args[3]) {
            return ok;
        }
        const auto status = set_sampler_state(registers, args[1], state, args[3]);
        if (status != ok) {
            return refuse(text("SetSamplerState: sampler {} state {} value {}", args[1], state, hex(args[3])),
                          status);
        }
        if (mask) {
            mask->sampler_registers[*index].set(state);
        }
        changed(device.textures_changed);
        return ok;
    }
    case DEVICE_SLOT(SetTransform):
    case DEVICE_SLOT(MultiplyTransform): {
        const auto transform = args[1];
        auto* const matrix = transform_register(registers, transform);
        if (!matrix) {
            return refuse(text("SetTransform: state {}", transform));
        }
        auto value = read_value<Matrix>(memory, args[2]);
        if (slot == DEVICE_SLOT(MultiplyTransform)) {
            const auto left = value;
            for (std::size_t row = 0; row < 4; ++row) {
                for (std::size_t column = 0; column < 4; ++column) {
                    float sum = 0;
                    for (std::size_t inner = 0; inner < 4; ++inner) {
                        sum += left[row * 4 + inner] * (*matrix)[inner * 4 + column];
                    }
                    value[row * 4 + column] = sum;
                }
            }
        }
        if (!mask && std::memcmp(matrix, &value, sizeof(value)) == 0) {
            return ok;
        }
        *matrix = value;
        auto& flag = transform == D3DTS_PROJECTION ? device.programs_changed : device.constants_changed;
        if (mask) {
            if (transform == D3DTS_VIEW) {
                mask->view = true;
            } else if (transform == D3DTS_PROJECTION) {
                mask->projection = true;
            } else if (transform >= D3DTS_WORLD) {
                mask->world.set(transform - D3DTS_WORLD);
            } else {
                mask->texture_matrices.set(transform - D3DTS_TEXTURE0);
            }
        }
        changed(flag);
        return ok;
    }
    case DEVICE_SLOT(GetTransform): {
        const auto* const matrix = transform_register(live, args[1]);
        return matrix ? write_value(args[2], *matrix) : invalid_call;
    }
    case DEVICE_SLOT(SetViewport): {
        const auto value = read_value<Viewport>(memory, args[1]);
        auto& surface = *find<Surface>(device.targets[0], GuestInterface::surface);
        const auto& layout = storage(surface).at(surface.face, surface.level).layout;
        if (!value.width || !value.height || std::uint64_t{value.x} + value.width > layout.width ||
            std::uint64_t{value.y} + value.height > layout.height || !(value.min_z >= 0 && value.min_z <= 1) ||
            !(value.max_z >= 0 && value.max_z <= 1)) {
            return refuse(text("SetViewport: {},{} {}x{} depth {} to {} in a {}x{} target", value.x, value.y,
                                      value.width, value.height, value.min_z, value.max_z, layout.width,
                                      layout.height));
        }
        if (!mask && registers.viewport == value) {
            return ok;
        }
        registers.viewport = value;
        if (mask) {
            mask->viewport = true;
        }
        changed(device.programs_changed);
        return ok;
    }
    case DEVICE_SLOT(GetViewport): return write_value(args[1], live.viewport);
    case DEVICE_SLOT(SetScissorRect): {
        const auto value = read_value<Rect>(memory, args[1]);
        if (value.left < 0 || value.top < 0 || value.left > value.right || value.top > value.bottom) {
            return invalid_call;
        }
        registers.scissor = value;
        if (mask) {
            mask->scissor = true;
        }
        return ok;
    }
    case DEVICE_SLOT(GetScissorRect): return write_value(args[1], live.scissor);
    case DEVICE_SLOT(SetMaterial):
        registers.material = read_value<Material>(memory, args[1]);
        if (mask) {
            mask->material = true;
        }
        changed(device.constants_changed);
        return ok;
    case DEVICE_SLOT(GetMaterial): return write_value(args[1], live.material);
    case DEVICE_SLOT(SetClipPlane):
        if (args[1] >= registers.clip_planes.size()) {
            return invalid_call;
        }
        registers.clip_planes[args[1]] = read_value<Vector4>(memory, args[2]);
        if (mask) {
            mask->clip_planes.set(args[1]);
        }
        changed(device.constants_changed);
        return ok;
    case DEVICE_SLOT(GetClipPlane):
        return args[1] < live.clip_planes.size() ? write_value(args[2], live.clip_planes[args[1]]) : invalid_call;
    case DEVICE_SLOT(GetTexture): {
        const auto index = sampler_index(args[1]);
        return index ? give(memory, args[2], live.textures[*index]) : invalid_call;
    }
    case DEVICE_SLOT(GetFVF): {
        const auto* const selected = find<Declaration>(live.declaration, GuestInterface::vertex_declaration);
        store(memory, args[1], selected ? equivalent_fvf(selected->elements) : live.fvf);
        return ok;
    }
    case DEVICE_SLOT(GetVertexShader): return give(memory, args[1], live.vertex_shader);
    case DEVICE_SLOT(GetPixelShader): return give(memory, args[1], live.pixel_shader);
    case DEVICE_SLOT(GetIndices): return give(memory, args[1], live.indices);
    case DEVICE_SLOT(GetStreamSource): {
        if (args[1] >= vertex_streams) {
            return invalid_call;
        }
        const auto& stream = live.streams[args[1]];
        store(memory, args[3], stream.offset);
        store(memory, args[4], stream.stride);
        return give(memory, args[2], stream.buffer);
    }
    case DEVICE_SLOT(GetStreamSourceFreq):
        if (args[1] >= vertex_streams) {
            return invalid_call;
        }
        store(memory, args[2], live.streams[args[1]].frequency);
        return ok;
    default: return refuse(text("IDirect3DDevice9 slot {} is not supported", slot));
    }
}

// ---- Draws

std::uint32_t GuestEngine::resolve_targets(Device& device) {
    if (!device.targets_changed) {
        return ok;
    }
    Targets targets;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    const auto view = [&](std::uint32_t address) -> ImageView {
        auto* const surface = find<Surface>(address, GuestInterface::surface);
        if (!surface) {
            return {};
        }
        auto& pixels = storage(*surface);
        const auto& layout = pixels.at(surface->face, surface->level).layout;
        width = layout.width;
        height = layout.height;
        return pixels.view(surface->face, surface->level);
    };
    targets.color[0] = view(device.targets[0]);
    const auto color_width = width;
    const auto color_height = height;
    for (std::size_t index = 1; index < render_targets; ++index) {
        targets.color[index] = view(device.targets[index]);
        if (targets.color[index] && (width != color_width || height != color_height)) {
            return refuse(text("Render target {} is {}x{}, but target zero is {}x{}", index, width, height,
                                      color_width, color_height));
        }
    }
    targets.depth = view(device.depth);
    if (targets.depth && (width < color_width || height < color_height)) {
        return refuse(text("A {}x{} depth surface cannot cover a {}x{} render target", width, height,
            color_width,
                                  color_height));
    }
    device.call.targets = std::move(targets);
    device.targets_changed = false;
    return ok;
}

std::uint32_t GuestEngine::resolve_textures(Device& device) {
    if (!device.textures_changed && device.texture_epoch == texture_epoch_) {
        return ok;
    }
    bool changed = false;
    for (std::size_t index = 0; index < pixel_samplers; ++index) {
        std::shared_ptr<Image> image;
        auto sampler = device.registers.samplers[index];
        if (const auto address = device.registers.textures[index]) {
            auto& bound = *texture(device, address);
            if (const auto status = prepare(bound.storage); status != ok) {
                return status;
            }
            image = bound.storage.image;
            sampler.max_mip_level = std::max(sampler.max_mip_level, bound.lod);
        }
        if (image != device.textures[index] || !(sampler == device.samplers[index])) {
            // The programs depend on a texture's presence and kind, not on which it is.
            const auto& old = device.textures[index];
            changed = changed || !old || !image || old->description().kind != image->description().kind;
            device.textures[index] = std::move(image);
            device.samplers[index] = sampler;
        }
        // (Here too for after a call that was reset.)
        if (device.call.textures[index] != device.textures[index]) {
            device.call.textures[index] = device.textures[index];
        }
        device.call.samplers[index] = sampler;
    }
    device.textures_changed = false;
    device.texture_epoch = texture_epoch_;
    device.programs_changed = device.programs_changed || changed;
    return ok;
}

std::uint32_t GuestEngine::resolve_layout(Device& device) {
    if (!device.layout_changed) {
        return device.layout ? ok : invalid_call;
    }
    const auto& registers = device.registers;
    device.layout = nullptr;
    if (registers.declaration) {
        device.layout = &find<Declaration>(registers.declaration, GuestInterface::vertex_declaration)->layout;
    } else if (registers.fvf) {
        auto known = layouts_.find(registers.fvf);
        if (known == layouts_.end()) {
            auto layout = layout_from_fvf(registers.fvf);
            if (!layout) {
                return refuse("Draw: FVF " + hex(registers.fvf));
            }
            known = layouts_.emplace(registers.fvf, std::make_unique<VertexLayout>(std::move(*layout))).first;
        }
        device.layout = known->second.get();
    }
    if (!device.layout) {
        return refuse("Draw: no vertex declaration or FVF is set");
    }
    device.layout_changed = false;
    device.elements_changed = true;
    device.programs_changed = true;
    return ok;
}

std::uint32_t GuestEngine::resolve_programs(Device& device) {
    if (!device.programs_changed && !device.constants_changed) {
        return ok;
    }
    const auto& registers = device.registers;
    if (device.lights_changed) {
        constexpr std::size_t max_active_lights = 8;
        device.lights.clear();
        for (const auto& [index, slot] : registers.lights) {
            if (!slot.enabled) {
                continue;
            }
            if (device.lights.size() == max_active_lights) {
                report("Draw: more than eight lights are enabled; the later ones are ignored");
                break;
            }
            device.lights.push_back(slot.light);
        }
        device.lights_changed = false;
    }
    const auto bytecode = [&](std::uint32_t address, GuestInterface type) {
        const auto* const shader = find<Shader>(address, type);
        return shader ? shader->code : nullptr;
    };
    const ProgramInputs inputs{
        .render_states = registers.render_states,
        .stage_states = registers.stage_states,
        .samplers = device.samplers,
        .textures = device.textures,
        .elements = device.layout->elements,
        .pretransformed = device.layout->pretransformed,
        .texcoord_sizes = device.layout->texcoord_sizes,
        .viewport = registers.viewport,
        .view = registers.view,
        .projection = registers.projection,
        .world = registers.world,
        .texture_matrices = registers.texture_matrices,
        .material = registers.material,
        .lights = device.lights,
        .clip_planes = registers.clip_planes,
        .vertex_floats = registers.vertex_floats,
        .vertex_ints = registers.vertex_ints,
        .vertex_bools = registers.vertex_bools,
        .pixel_floats = registers.pixel_floats,
        .pixel_ints = registers.pixel_ints,
        .pixel_bools = registers.pixel_bools,
        .vertex_shader = bytecode(registers.vertex_shader, GuestInterface::vertex_shader),
        .pixel_shader = bytecode(registers.pixel_shader, GuestInterface::pixel_shader),
        .primitive = device.primitive,
    };
    try {
        if (!device.programs_changed) {
            programs_.update_constants(inputs, !device.pixel_constants_changed, device.programs);
            device.call.vertex_constants = device.programs.vertex_constants;
            device.call.pixel_constants = device.programs.pixel_constants;
            device.constants_changed = device.pixel_constants_changed = false;
            return ok;
        }
        programs_.build(inputs, device.programs);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::runtime_error& error) {
        return refuse(std::string("Draw: ") + error.what());
    }
    auto& call = device.call;
    const bool same = device.programs.vertex == call.vertex_program && !device.elements_changed;
    call.vertex_program = device.programs.vertex;
    call.pixel_program = device.programs.pixel;
    call.vertex_constants = device.programs.vertex_constants;
    call.pixel_constants = device.programs.pixel_constants;
    if (!same) {
        device.elements.clear();
        device.streams_read = 0;
        for (const auto& element : device.layout->elements) {
            if (call.vertex_program->attribute_mask >> element.location & 1) {
                device.elements.push_back(element);
                device.streams_read |= 1u << element.stream;
            }
        }
        device.elements_changed = false;
        call.elements = device.elements;
    }
    device.programs_changed = device.constants_changed = device.pixel_constants_changed = false;
    return ok;
}

std::uint32_t GuestEngine::resolve_draw_state(Device& device) {
    for (const auto step : {&GuestEngine::resolve_targets, &GuestEngine::resolve_textures, &GuestEngine::resolve_layout,
                            &GuestEngine::resolve_programs}) {
        if (const auto status = (this->*step)(device); status != ok) {
            return status;
        }
    }
    const auto& registers = device.registers;
    auto& call = device.call;
    if (device.output_changed) {
        auto* const depth = find<Surface>(device.depth, GuestInterface::surface);
        call.output = output_state(registers, depth != nullptr, depth && storage(*depth).format.stencil);
        device.output_changed = false;
    }
    call.viewport = registers.viewport;
    call.scissor.reset();
    if (registers.render_states[D3DRS_SCISSORTESTENABLE]) {
        const auto& target = call.targets.color[0];
        const auto& image = target.image->description();
        const Rect bounds{0, 0, static_cast<std::int32_t>(std::max(image.width >> target.level, 1u)),
                          static_cast<std::int32_t>(std::max(image.height >> target.level, 1u))};
        call.scissor = clip(registers.scissor, bounds).value_or(Rect{});
    }
    return ok;
}

namespace {

void forget_streams(Device& device) noexcept {
    for (auto left = std::exchange(device.streams_set, 0u); left; left &= left - 1) {
        device.call.streams[static_cast<std::size_t>(std::countr_zero(left))] = {};
    }
    device.call.indices = {};
}

} // namespace

std::uint32_t GuestEngine::resolve_streams(Device& device, const DrawRequest& request, std::uint32_t count,
                                           const GuestMemory& memory) {
    auto& call = device.call;
    forget_streams(device); // Of a draw that was refused halfway.
    call.index_identity = call.index_revision = 0;
    if (request.user) {
        const auto vertices = request.indexed ? request.user_vertex_count : count;
        if (!request.user_stride || !vertices || device.streams_read & ~1u) {
            return refuse(text("User pointer draw: {} vertices with stride {} and streams {}", vertices,
                                      request.user_stride, hex(device.streams_read)));
        }
        // The last vertex may end before its stride.
        const auto last = std::min(request.user_stride, std::max(device.layout->minimum_strides[0], 1u));
        const auto size = std::uint64_t{vertices - 1} * request.user_stride + last;
        if (size > 0xffffffffu) {
            return invalid_call;
        }
        device.streams_set = 1;
        call.streams[0] = {.bytes = memory.read(request.user_vertices, static_cast<std::size_t>(size)),
                           .stride = request.user_stride};
        if (request.indexed) {
            call.indices_32 = request.user_indices_32;
            call.indices = memory.read(request.user_indices, std::size_t{count} * (call.indices_32 ? 4 : 2));
        }
        return ok;
    }
    for (std::uint32_t stream = 0; stream < vertex_streams; ++stream) {
        if (!(device.streams_read >> stream & 1)) {
            continue;
        }
        const auto& binding = device.registers.streams[stream];
        const auto* const buffer = find<Buffer>(binding.buffer, GuestInterface::vertex_buffer);
        if (!buffer || binding.offset >= buffer->size || binding.frequency != 1) {
            return refuse(text("Draw: stream {} has {} at offset {} with frequency {}", stream,
                                      buffer ? "a buffer" : "no buffer", binding.offset, hex(binding.frequency)));
        }
        if (!request.indexed) {
            const auto end = (std::uint64_t{request.first} + count - 1) * binding.stride + binding.offset +
                             device.layout->minimum_strides[stream];
            if (end > buffer->size) {
                return refuse(text("Draw: {} vertices from {} exceed stream {} of {} bytes", count,
                    request.first,
                                          stream, buffer->size));
            }
        }
        device.streams_set |= 1u << stream;
        // An open write lock has no revision yet, so its bytes must not be cached.
        call.streams[stream] = {.bytes = memory.read(buffer->bits + binding.offset, buffer->size - binding.offset),
                                .stride = binding.stride, .identity = buffer->writing ? 0 : buffer->identity,
                                .revision = buffer->revision, .offset = binding.offset};
    }
    if (request.indexed) {
        const auto* const buffer = find<Buffer>(device.registers.indices, GuestInterface::index_buffer);
        const std::uint32_t width = buffer && buffer->format == D3DFMT_INDEX32 ? 4 : 2;
        if (!buffer || (std::uint64_t{request.first} + count) * width > buffer->size) {
            return refuse(text("DrawIndexedPrimitive: {} indices from {} exceed {} bytes", count, request.first,
                                      buffer ? buffer->size : 0u));
        }
        call.indices_32 = width == 4;
        call.indices = memory.read(buffer->bits, buffer->size);
        call.index_identity = buffer->writing ? 0 : buffer->identity;
        call.index_revision = buffer->revision;
    }
    return ok;
}

std::uint32_t GuestEngine::draw(Device& device, const DrawRequest& request, const GuestMemory& memory) {
    const auto count = element_count(request.primitive, request.primitives);
    if (!device.inside_scene || !count) {
        return refuse(text("Draw: primitive type {} count {} {} a scene", request.primitive, request.primitives,
                                  device.inside_scene ? "inside" : "outside"));
    }
    if (!*count || !request.primitives || device.lost) {
        return ok;
    }
    // Programs depend on whether the primitives are points: sprites, and sizes of their own.
    if ((device.primitive == D3DPT_POINTLIST) != (request.primitive == D3DPT_POINTLIST)) {
        device.programs_changed = true;
    }
    device.primitive = request.primitive;
    if (const auto status = resolve_draw_state(device); status != ok) {
        return status;
    }
    if (const auto status = resolve_streams(device, request, *count, memory); status != ok) {
        return status;
    }
    auto& call = device.call;
    call.primitive = request.primitive;
    call.vertex_count = *count;
    call.base_vertex = request.base_vertex;
    call.first = request.first;
    const bool visible = !call.scissor || call.scissor->left < call.scissor->right;
    if (visible && config_.before_draw) {
        const auto& set = device.registers;
        constexpr std::uint32_t texcoord_index = 11, eye_position = 2; // D3DTSS_TEXCOORDINDEX, D3DTSS_TCI_* >> 16
        std::uint8_t made = 0;
        for (std::uint32_t stage = 0; stage < texture_stages; ++stage)
            if (set.stage_states[stage][texcoord_index] >> 16 == eye_position) made = static_cast<std::uint8_t>(made | 1u << stage);
        config_.before_draw(call, {set.view, set.projection, set.world[0], device.layout->pretransformed,
                                   set.vertex_shader != 0, made});
    }
    const auto status = visible ? renderer_->draw(call) : ok;
    forget_streams(device); // The spans end with the call.
    if (status != ok) {
        return refuse("Draw: the renderer failed with " + hex(status), status);
    }
    for (const auto address : device.targets) {
        if (auto* const surface = find<Surface>(address, GuestInterface::surface)) {
            note_written(storage(*surface), surface->face, surface->level);
        }
    }
    if (auto* const surface = find<Surface>(device.depth, GuestInterface::surface)) {
        note_written(storage(*surface), surface->face, surface->level);
    }
    if (request.user) {
        // User pointer draws leave the bindings they bypass empty.
        auto& stream = device.registers.streams[0];
        unpin(std::exchange(stream.buffer, 0u));
        stream.offset = stream.stride = 0;
        if (request.indexed) {
            unpin(std::exchange(device.registers.indices, 0u));
        }
    }
    return ok;
}

} // namespace pirates::d3d9
