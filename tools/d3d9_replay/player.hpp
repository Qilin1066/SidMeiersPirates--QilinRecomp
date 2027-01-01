// Plays a recording of Direct3D calls (recomp/runtime/gfx/d3d9/d3d9_record.hpp) on a Direct3D 9 device: Windows' own,
// or this project's over Vulkan. Both get the same calls through the same virtual tables.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace replay {

struct Arg {
    enum class Kind : std::uint32_t { value, object, bytes, created, null, output };
    Kind kind{};
    std::uint32_t value{};
    std::span<const std::byte> bytes{}; // Of bytes.
    std::span<std::byte> result{};      // Of output.
};

// The interfaces' numbers and slots are the recording's: pirates::d3d9::GuestInterface and the tables' own order.
class Device {
public:
    struct Locked {
        std::byte* bytes{};
        std::uint32_t row_pitch{};
        std::uint32_t slice_pitch{};
    };
    virtual ~Device() = default;
    // The object is null for the device. Returns the HRESULT; new objects are kept under the identity given.
    virtual std::uint32_t call(std::uint32_t type, std::uint32_t slot, std::uint32_t object, std::span<const Arg> args) = 0;
    virtual void forget(std::uint32_t object) = 0;
    // Any level of a texture or a surface, whole or a box (null), and a range of a buffer.
    virtual Locked lock(std::uint32_t type, std::uint32_t object, std::uint32_t face, std::uint32_t level,
                        const std::array<std::uint32_t, 6>* box, std::uint32_t flags) = 0;
    virtual void unlock(std::uint32_t type, std::uint32_t object, std::uint32_t face, std::uint32_t level) = 0;
    virtual std::byte* lock_buffer(std::uint32_t type, std::uint32_t object, std::uint32_t offset, std::uint32_t size,
                                   std::uint32_t flags) = 0;
    virtual void unlock_buffer(std::uint32_t type, std::uint32_t object) = 0;
    [[nodiscard]] virtual std::string name() const = 0;
};

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// The system's d3d9.dll, from its own folder, with a window that is never shown: the graphics driver's Direct3D 9, the
// same with vertices processed on the CPU, or Microsoft's own over Direct3D 12, which shares no code with the driver's.
enum class SystemKind : std::uint8_t { driver, software, on12 };
std::unique_ptr<Device> make_system_device(std::uint32_t width, std::uint32_t height, std::uint32_t format,
                                           SystemKind kind);
// This project's front end and renderer.
std::unique_ptr<Device> make_own_device(std::uint32_t width, std::uint32_t height, std::uint32_t format,
                                        std::uint32_t behavior);

struct Record {
    std::uint32_t kind{};
    std::span<const std::byte> body;
};
std::vector<Record> read_records(std::span<const std::byte> file);

struct Call {
    std::uint32_t type{};
    std::uint32_t slot{};
    std::uint32_t result{};
    std::uint32_t object{};
    std::vector<Arg> args; // After the object.
    explicit Call(std::span<const std::byte> body);
};

struct Picture {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t format{};
    std::vector<std::byte> pixels; // Tight rows in the surface's format.
};

// Resources, uploads and readbacks over a Device.
class Player {
public:
    explicit Player(std::unique_ptr<Device> device) : device_(std::move(device)) {}
    void call(const Call& call);
    void bits(std::span<const std::byte> body);
    void buffer(std::span<const std::byte> body);
    void forget(std::uint32_t object);
    // True where the device holds the value the recording expects.
    bool holds(const Call& call, std::string& found);
    [[nodiscard]] Picture read(std::uint32_t surface);
    void write(std::uint32_t surface, const Picture& picture);
    [[nodiscard]] std::uint32_t target() const { return target_; }
    [[nodiscard]] Device& device() { return *device_; }
    std::vector<std::string> failures; // Calls refused here and not in the recording.

private:
    struct Resource {
        std::uint32_t type{};
        std::uint32_t width{}, height{}, depth{1}, levels{1}, usage{}, format{}, pool{};
        std::uint32_t parent{}, face{}, level{}; // A texture's level.
    };
    void note_created(const Call& call);
    std::uint32_t staging(std::uint32_t width, std::uint32_t height, std::uint32_t format);
    std::uint32_t device_call(std::uint32_t slot, std::initializer_list<Arg> args);
    void place(std::uint32_t surface, std::uint32_t format, std::uint32_t width, std::uint32_t height, std::uint32_t left,
               std::uint32_t top, std::span<const std::byte> rows, std::size_t row, std::uint32_t count);

    std::unique_ptr<Device> device_;
    std::map<std::uint32_t, Resource> resources_;
    std::map<std::array<std::uint32_t, 3>, std::uint32_t> staging_;
    std::uint32_t next_{16}; // Identities of the player's own objects, below any guest address.
    std::uint32_t target_{};
};

std::string hresult(std::uint32_t value);
std::string method_name(std::uint32_t type, std::uint32_t slot);

} // namespace replay
