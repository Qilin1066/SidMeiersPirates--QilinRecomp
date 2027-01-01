#pragma once

#include "d3d9_guest_engine.hpp"

#include <tuple>

// A developer's recording of chosen frames: the game's Direct3D calls with everything they point to, and before the
// first of them the calls that make the device as it was: its resources with their contents, its states and bindings.
// tools/d3d9_replay draws it again with Windows' own d3d9.dll and with this front end. It holds the game's data.
//
// A file is the magic and version words, then records: kind, body length, body. All values are little-endian.
//
//   frame_begin  frame (64 bits), behavior flags, backbuffer width, height, format
//   call         interface, slot and argument count (8 bits each, then a zero), result, and each argument: its kind and
//                value, and for bytes, whose value is their size, the bytes, padded to a word. The first argument is the
//                object, null for the device. An object's identity is its guest address.
//   expect       a Get call whose last argument is the value the game's device holds
//   bits         texture or surface, face, level, lock flags, a box (left, top, right, bottom, front, back), bytes of a
//                row, rows, slices, and the rows
//   buffer       buffer, offset, lock flags, size, bytes
//   forget       an object that is gone
//   note         text: what the recording does not hold, or a call that failed
//   frame_end    frame (64 bits), backbuffer, width, height, format, and its tight rows before the gamma ramp
namespace pirates::d3d9 {

namespace recording {
inline constexpr std::uint32_t magic = 0x39443350; // "P3D9"
inline constexpr std::uint32_t version = 1;
enum class Kind : std::uint32_t { frame_begin = 1, call, expect, bits, buffer, forget, note, frame_end };
enum class ArgKind : std::uint32_t { value, object, bytes, created, null };
struct Arg {
    ArgKind kind{};
    std::uint32_t value{};
    std::span<const std::byte> bytes{};
};
} // namespace recording

// "140,400-403,500-20000/500": frames, ranges and every nth of a range. Null if it cannot be read.
[[nodiscard]] std::function<bool(std::uint64_t)> parse_recorded_frames(std::string_view list);

// Sits between the engine and its dispatch, under the dispatch lock.
class Recorder {
public:
    Recorder(GuestEngine& engine, RecordConfig config);
    std::uint32_t call(GuestThunk thunk, Args args, const GuestMemory& memory);
    void finish_frame(Device& device, SwapChain& chain, const GuestMemory& memory);
    void forget(std::uint32_t address);

private:
    using Arg = recording::Arg;
    struct LockedRange {
        std::uint32_t offset{};
        std::uint32_t size{};
        std::uint32_t flags{};
    };
    struct PendingBits {
        std::uint32_t object{};
        std::uint32_t face{};
        std::uint32_t level{};
        std::uint32_t flags{};
        Box box{};
        BoxBytes size{};
        std::vector<std::byte> rows{};
    };

    void begin(Device& device);
    void drop(std::string_view reason);
    void ensure(std::uint32_t address);
    void contents(Storage& storage, std::uint32_t object);
    void registers(const Registers& values, const RegisterMask& mask);
    void expectations(const Registers& values);
    [[nodiscard]] std::optional<PendingBits> pending_bits(Object& object, std::uint32_t slot, Args args);
    void buffer_lock(Buffer& buffer, std::uint32_t slot, Args args);
    [[nodiscard]] std::vector<Arg> arguments(std::string_view signature, const Device* device, Args args);

    void word(std::uint32_t value);
    void put(std::span<const std::byte> bytes);
    [[nodiscard]] std::size_t open(recording::Kind kind);
    void close(std::size_t start);
    void write_call(recording::Kind kind, GuestThunk thunk, std::uint32_t result, std::span<const Arg> args);
    void device_call(std::uint32_t slot, std::initializer_list<Arg> args, recording::Kind kind = recording::Kind::call);
    void write_bits(const PendingBits& bits);
    void write_buffer(const Buffer& buffer, const LockedRange& range);
    void note(std::string_view text);

    GuestEngine& engine_;
    RecordConfig config_;
    std::uint64_t frame_{1}; // The one being drawn.
    std::uint64_t first_{};
    bool active_{};
    const GuestMemory* memory_{};
    std::vector<std::byte> file_;
    std::set<std::uint32_t> known_;
    std::unordered_map<std::uint32_t, std::vector<LockedRange>> buffer_locks_;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, std::uint32_t> lock_flags_;
};

} // namespace pirates::d3d9
