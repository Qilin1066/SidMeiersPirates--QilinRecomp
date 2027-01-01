#pragma once

#include "d3d9_abi.hpp"
#include "d3d9_caps.hpp"
#include "d3d9_guest_objects.hpp"
#include "d3d9_method_list.hpp"
#include "d3d9_text.hpp"

#include <mutex>
#include <set>

// The engine class shared by the d3d9_guest sources.
#define PIRATES_SLOT(interface_type, name) (static_cast<std::uint32_t>(slots::interface_type::name))

namespace pirates::d3d9 {

namespace slots {
#define PIRATES_SLOT_NAME(name, args, kind) name,
#define PIRATES_SLOTS(type) enum class type : std::uint32_t { PIRATES_##type##_METHODS(PIRATES_SLOT_NAME) }
PIRATES_SLOTS(IDirect3D9);
PIRATES_SLOTS(IDirect3DDevice9);
PIRATES_SLOTS(IDirect3DResource9);
PIRATES_SLOTS(IDirect3DSurface9);
PIRATES_SLOTS(IDirect3DVolume9);
PIRATES_SLOTS(IDirect3DTexture9);
PIRATES_SLOTS(IDirect3DVertexBuffer9);
PIRATES_SLOTS(IDirect3DVertexDeclaration9);
PIRATES_SLOTS(IDirect3DQuery9);
PIRATES_SLOTS(IDirect3DStateBlock9);
PIRATES_SLOTS(IDirect3DVertexShader9);
PIRATES_SLOTS(IDirect3DSwapChain9);
#undef PIRATES_SLOTS
#undef PIRATES_SLOT_NAME
} // namespace slots

using Args = std::span<const std::uint32_t>;

inline constexpr std::uint32_t ok = S_OK;
inline constexpr std::uint32_t invalid_call = static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
inline constexpr std::uint32_t not_available = static_cast<std::uint32_t>(D3DERR_NOTAVAILABLE);
inline constexpr std::uint32_t out_of_memory = static_cast<std::uint32_t>(E_OUTOFMEMORY);

// A guest Set call with its destination: the live registers, or those of the state block being recorded.
struct RegisterTarget {
    Registers& registers;
    RegisterMask* mask;
};

struct DrawRequest {
    std::uint32_t primitive{};
    std::uint32_t primitives{};
    std::int32_t base_vertex{};
    std::uint32_t first{};
    bool indexed{};
    // User pointer draws bypass the bound stream and index buffer.
    bool user{};
    std::uint32_t user_vertices{};
    std::uint32_t user_vertex_count{};
    std::uint32_t user_stride{};
    std::uint32_t user_indices{};
    bool user_indices_32{};
};

class Recorder;

class GuestEngine final : public Engine {
public:
    GuestEngine(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Renderer> renderer,
                GuestConfig config);
    ~GuestEngine() override;

    std::uint32_t call(std::uint32_t interface_index, std::uint32_t slot, Args args, const GuestMemory& memory) override;
    void replace_renderer(std::shared_ptr<Renderer> renderer) override;
    [[nodiscard]] std::vector<std::byte> save_programs() override;
    void load_programs(std::span<const std::byte> saved) override;

private:
    friend class Recorder; // It records objects as they are.

    // ---- d3d9_guest.cpp: objects, factory, device lifetime and presentation
    std::uint32_t dispatch(GuestThunk thunk, Args args, const GuestMemory& memory);
    void report(std::string text);
    std::uint32_t refuse(std::string text, std::uint32_t result = invalid_call);
    [[nodiscard]] std::span<std::byte> output(const GuestMemory& memory, std::uint32_t address, std::size_t size) const;
    void store(const GuestMemory& memory, std::uint32_t address, std::uint32_t value) const;

    std::uint32_t publish(std::unique_ptr<Object> object, const GuestMemory& memory);
    template<class T>
    [[nodiscard]] T* find(std::uint32_t address, GuestInterface type) const noexcept {
        const auto place = (address - arena_begin_) / object_size;
        auto* const object = place < places_.size() ? places_[place] : nullptr;
        return object && object->address == address && object->type == type ? static_cast<T*>(object) : nullptr;
    }
    // Of any kind, and there.
    [[nodiscard]] Object& object_at(std::uint32_t address) const {
        const auto place = (address - arena_begin_) / object_size;
        auto* const object = place < places_.size() ? places_[place] : nullptr;
        return object && object->address == address ? *object : *objects_.at(address);
    }
    // Finds a child of this device.
    template<class T>
    [[nodiscard]] T* child(const Device& device, std::uint32_t address, GuestInterface type) const noexcept {
        auto* const found = find<T>(address, type);
        return found && found->device == device.address ? found : nullptr;
    }
    [[nodiscard]] Texture* texture(const Device& device, std::uint32_t address) const noexcept;
    [[nodiscard]] Object& owner(Object& object) const;
    std::uint32_t add_ref(Object& object);
    std::uint32_t release(Object& object);
    void pin(std::uint32_t address);
    void unpin(std::uint32_t address);
    void destroy(std::uint32_t address);
    void destroy_device(Device& device);
    std::uint32_t give(const GuestMemory& memory, std::uint32_t destination, std::uint32_t address);
    std::uint32_t query_interface(Object& object, Args args, const GuestMemory& memory);
    std::uint32_t private_data(Object& object, std::uint32_t operation, Args args, const GuestMemory& memory);
    std::uint32_t resource_method(Object& object, std::uint32_t slot, Args args, const GuestMemory& memory);

    std::uint32_t factory_method(Factory& factory, std::uint32_t slot, Args args, const GuestMemory& memory);
    [[nodiscard]] bool adapter_format(std::uint32_t format) const noexcept;
    [[nodiscard]] bool renderable(std::uint32_t format) const;
    [[nodiscard]] bool depth_format(std::uint32_t format) const;
    std::uint32_t check_resource_format(Args args) const;
    std::uint32_t write_caps(std::uint32_t destination, const GuestMemory& memory) const;
    std::uint32_t create_device(Factory& factory, Args args, const GuestMemory& memory);
    std::uint32_t check_parameters(PresentParameters& parameters, std::uint32_t focus_window);
    std::uint32_t configure(Device& device, const PresentParameters& parameters, const GuestMemory& memory);
    void release_frame_buffers(Device& device);
    std::uint32_t reset(Device& device, std::uint32_t address, const GuestMemory& memory);
    void bind_target(Device& device, std::uint32_t& slot, std::uint32_t address);
    void reset_view(Device& device);
    std::uint32_t swap_chain_method(SwapChain& chain, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t backbuffer(SwapChain& chain, std::uint32_t index, std::uint32_t type, std::uint32_t destination,
                             const GuestMemory& memory);
    std::uint32_t front_buffer(SwapChain& chain, std::uint32_t destination);
    std::uint32_t raster_status(Device& device, std::uint32_t destination, const GuestMemory& memory);
    std::uint32_t display_mode(const SwapChain& chain, std::uint32_t destination, const GuestMemory& memory) const;
    [[nodiscard]] bool window_live(std::uint32_t window) const;

    struct PresentWork {
        Frame frame{};
        struct {
            ImageView color{};
            std::shared_ptr<Image> depth{};
            std::uint32_t width{};
            std::uint32_t height{};
            bool gamma_changed{};
            bool waits{};
        } image{};
        std::array<std::uint16_t, 3 * 256> gamma{};
        std::uint32_t chain{};
        std::uint64_t generation{};
        bool paced{};
        std::chrono::nanoseconds start{};
        std::chrono::nanoseconds period{};
    };
    std::uint32_t present(GuestInterface type, Args args, const GuestMemory& memory);
    std::uint32_t capture(GuestInterface type, Args args, const GuestMemory& memory, PresentWork& work);
    [[nodiscard]] std::optional<std::chrono::nanoseconds> await_refresh();
    void finish_present(const PresentWork& work);
    [[nodiscard]] bool deliver(PresentWork& work);
    std::uint32_t read_frame(Device& device, SwapChain& chain, Frame& frame);
    // Arena memory, from more_memory once the arena is full.
    [[nodiscard]] std::optional<std::uint32_t> allocate(std::size_t size);
    void show_cursor(const Device& device) const;

    // ---- d3d9_guest_resources.cpp: textures, surfaces, buffers and copies
    std::uint32_t make_storage(Storage& storage, const ImageDesc& description, std::uint32_t levels,
                               std::uint32_t usage, std::uint32_t pool, bool lockable, std::string_view purpose);
    std::uint32_t create_texture(Device& device, GuestInterface type, Args args, const GuestMemory& memory);
    std::uint32_t create_surface(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t create_buffer(Device& device, GuestInterface type, Args args, const GuestMemory& memory);
    std::uint32_t texture_method(Texture& texture, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t texture_level(Texture& texture, std::uint32_t face, std::uint32_t level, std::uint32_t destination,
                                const GuestMemory& memory);
    std::uint32_t surface_method(Surface& surface, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t buffer_method(Buffer& buffer, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t describe_level(const Storage& storage, std::uint32_t level, std::uint32_t destination,
                                 const GuestMemory& memory) const;
    [[nodiscard]] Storage& storage(Surface& surface) const;
    std::uint32_t lock(Storage& storage, std::uint32_t face, std::uint32_t level, std::uint32_t destination,
                       std::uint32_t region, std::uint32_t flags, const GuestMemory& memory);
    std::uint32_t unlock(Storage& storage, std::uint32_t face, std::uint32_t level, const GuestMemory& memory);
    void release_locks(Storage& storage);
    std::uint32_t load_host(Storage& storage, std::uint32_t face, std::uint32_t level);
    std::uint32_t upload(Storage& storage, std::uint32_t face, std::uint32_t level, const Box& box);
    void mark_dirty(Storage& storage, std::uint32_t face, std::optional<Box> box);
    void note_written(Storage& storage, std::uint32_t face, std::uint32_t level);
    // Makes the image current for sampling.
    std::uint32_t prepare(Storage& storage);
    std::uint32_t update_surface(Device& device, Args args, const GuestMemory& memory);
    std::uint32_t update_texture(Device& device, Args args);
    std::uint32_t read_target(Device& device, Args args);
    std::uint32_t stretch_rect(Device& device, Args args, const GuestMemory& memory);
    std::uint32_t color_fill(Device& device, Args args, const GuestMemory& memory);

    // ---- d3d9_guest_device.cpp: registers, shaders, state blocks and draws
    std::uint32_t device_method(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t state_method(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t constants(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t light_method(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t input_method(Device& device, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t cursor_method(Device& device, std::uint32_t slot, Args args);
    std::uint32_t set_target(Device& device, std::uint32_t index, std::uint32_t address);
    std::uint32_t set_depth(Device& device, std::uint32_t address);
    std::uint32_t clear(Device& device, Args args, const GuestMemory& memory);
    std::uint32_t create_declaration(Device& device, std::uint32_t address, std::uint32_t destination,
                                     const GuestMemory& memory);
    std::uint32_t current_declaration(Device& device, std::uint32_t destination, const GuestMemory& memory);
    std::uint32_t create_shader(Device& device, GuestInterface type, std::uint32_t address, std::uint32_t destination,
                                const GuestMemory& memory);
    std::uint32_t create_query(Device& device, std::uint32_t kind, std::uint32_t destination, const GuestMemory& memory);
    std::uint32_t query_method(Query& query, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t declaration_method(Declaration& declaration, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t shader_method(Shader& shader, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t saved_state_method(SavedState& state, std::uint32_t slot, Args args, const GuestMemory& memory);
    std::uint32_t publish_state(Device& device, StateBlock block, std::uint32_t destination, const GuestMemory& memory);
    std::uint32_t begin_recording(Device& device);
    std::uint32_t end_recording(Device& device, std::uint32_t destination, const GuestMemory& memory);
    void drop_recording(Device& device);
    [[nodiscard]] static RegisterTarget writable(Device& device) noexcept;
    void bind(Device& device, std::uint32_t& slot, std::uint32_t address);
    void unbind_registers(Device& device);
    [[nodiscard]] std::uint32_t draw(Device& device, const DrawRequest& request, const GuestMemory& memory);
    std::uint32_t resolve_targets(Device& device);
    std::uint32_t resolve_textures(Device& device);
    std::uint32_t resolve_layout(Device& device);
    std::uint32_t resolve_programs(Device& device);
    std::uint32_t resolve_draw_state(Device& device);
    std::uint32_t resolve_streams(Device& device, const DrawRequest& request, std::uint32_t count,
                                  const GuestMemory& memory);

    static constexpr std::uint32_t object_size = 16;
    const std::uint32_t arena_begin_;
    const std::uint64_t arena_end_;
    std::uint32_t objects_end_{};
    std::uint32_t next_object_{};
    std::deque<std::uint32_t> free_objects_;
    std::array<std::uint32_t, guest_interfaces> vtables_{};
    bool vtables_written_{};
    GuestArena arena_;
    std::shared_ptr<Renderer> renderer_;
    GuestConfig config_;
    ProgramBuilder programs_;
    std::unordered_map<std::uint32_t, std::unique_ptr<Object>> objects_;
    std::vector<Object*> places_; // The same by their places in the arena.
    std::unordered_map<std::uint32_t, std::unique_ptr<VertexLayout>> layouts_; // By FVF.
    std::set<std::string, std::less<>> reported_;
    std::uint64_t texture_epoch_{1};
    std::uint64_t generation_{1};
    std::vector<std::byte> scratch_;
    std::mutex dispatch_mutex_;
    std::recursive_mutex present_mutex_;
    bool delivering_{};
    std::chrono::nanoseconds refresh_start_{};
    std::uint64_t paced_generation_{};
    std::optional<std::chrono::nanoseconds> next_refresh_;
    std::unique_ptr<Recorder> recorder_; // Null unless frames are to be recorded.
};

} // namespace pirates::d3d9
