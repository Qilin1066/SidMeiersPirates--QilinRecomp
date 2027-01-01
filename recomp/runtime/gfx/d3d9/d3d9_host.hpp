#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

// What the D3D9 front end needs of whoever runs the guest: its memory, a display and somewhere to put frames.
namespace pirates::d3d9 {

enum class GuestAccess { read, write, execute, string };

struct GuestFaultAccess {
    GuestAccess operation;
    std::uint32_t address;
    std::size_t size;
};

class GuestFault : public std::out_of_range {
public:
    using std::out_of_range::out_of_range;
    GuestFault(const char* message, GuestFaultAccess access) : std::out_of_range(message), access_(access) {}
    [[nodiscard]] const std::optional<GuestFaultAccess>& access() const noexcept { return access_; }

private:
    std::optional<GuestFaultAccess> access_;
};

// Both functions throw GuestFault for a range that is not the guest's. The bytes stay valid while the guest waits.
class GuestMemory {
public:
    virtual ~GuestMemory() = default;
    [[nodiscard]] virtual std::span<const std::byte> read(std::uint32_t address, std::size_t size) const = 0;
    [[nodiscard]] virtual std::span<std::byte> write(std::uint32_t address, std::size_t size) const = 0;
};

[[nodiscard]] inline std::uint32_t read32(std::span<const std::byte> bytes, std::size_t offset = 0) {
    std::uint32_t value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}
inline void write32(std::span<std::byte> bytes, std::size_t offset, std::uint32_t value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

struct AdapterIdentity {
    std::string description = "Pirates Direct3D9 surface bridge";
    std::uint32_t vendor_id{};
    std::uint32_t device_id{};
};

struct DisplayMode {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t refresh_rate;
    std::uint32_t format;
    bool operator==(const DisplayMode&) const = default;
};

// Optional clock for virtual refresh pacing. All samples use the same
// monotonic, nonnegative time base. A failed or short wait rejects delivery.
// Calls run outside the bridge dispatch mutex. The scheduler must not wait
// for another thread to Present through the same bridge.
class RefreshScheduler {
public:
    virtual ~RefreshScheduler() = default;
    [[nodiscard]] virtual std::chrono::nanoseconds elapsed() const noexcept = 0;
    virtual bool wait_until(std::chrono::nanoseconds deadline) = 0;
};

struct Frame {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t guest_format{};
    std::vector<std::byte> bgra; // Tightly packed, top-to-bottom rows.

    [[nodiscard]] static constexpr std::optional<std::size_t> bgra_size(std::uint32_t width,
                                                                        std::uint32_t height) noexcept {
        constexpr std::uint64_t bytes_per_pixel = 4;
        constexpr std::uint64_t max_frame_bytes = 128u * 1024u * 1024u;
        const auto pixels = std::uint64_t{width} * height;
        if (!pixels || pixels > max_frame_bytes / bytes_per_pixel) {
            return {};
        }
        return static_cast<std::size_t>(pixels * bytes_per_pixel);
    }
};

// A sink owns the frame passed to it. Calls are synchronous and serialized for
// this bridge and run outside its dispatch mutex. Recursive Present on the same
// bridge fails. A sink can make another COM call using its own guest stack.
// A sink must not wait for another thread to Present through the same bridge.
using FrameSink = std::function<bool(Frame)>;

class Renderer;

// A complete D3D9 implementation behind the guest's virtual tables (d3d9_methods.hpp): an interface's index and a slot
// select the method. The engine serializes its own state and owns its arena.
class Engine {
public:
    virtual ~Engine() = default;
    // Returns the guest's EAX, or the bits of a float result. Arguments start with the object pointer.
    virtual std::uint32_t call(std::uint32_t interface_index, std::uint32_t slot, std::span<const std::uint32_t> args,
                               const GuestMemory& memory) = 0;
    // After the graphics device was lost: lets go of every image and, once there is a new renderer, goes on with that.
    // The guest's device is lost until it calls Reset. Nothing may be called while the renderer is null.
    virtual void replace_renderer(std::shared_ptr<Renderer> renderer) = 0;
    // The programs and pipelines made so far, for a file, and made ready again from it.
    [[nodiscard]] virtual std::vector<std::byte> save_programs() = 0;
    virtual void load_programs(std::span<const std::byte> saved) = 0;
};

} // namespace pirates::d3d9
