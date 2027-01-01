#pragma once

#include "pcm_ring.hpp"
#include "win32_thunks.hpp"

#include <guiddef.h>

#include <array>
#include <functional>
#include <optional>
#include <vector>

namespace pirates {

inline constexpr GUID win32_gamepad_instance{
    0xe921aed1, 0xbbf3, 0x4eb7, {0x9e, 0x05, 0xc0, 0x98, 0x80, 0x22, 0xa6, 0xea},
};

struct Win32GamepadState {
    std::int16_t left_x{};
    std::int16_t left_y{};
    std::int16_t right_x{};
    std::int16_t right_y{};
    std::uint8_t left_trigger{};
    std::uint8_t right_trigger{};
    std::uint16_t buttons{}; // XINPUT_GAMEPAD button mask
};

struct Win32InputEnumeration {
    static constexpr std::size_t instance_size = 580;
    static constexpr std::size_t argument_count = 5;
    std::uint32_t status{};
    std::uint32_t callback{};
    std::uint32_t reference{};
    std::size_t count{};
    std::array<std::array<std::byte, instance_size>, 3> devices{};
    [[nodiscard]] std::span<const std::byte> record(std::size_t index) const noexcept { return devices[index]; }
};

struct Win32InputObjectEnumeration {
    static constexpr std::size_t instance_size = 316;
    static constexpr std::size_t argument_count = 4;
    std::uint32_t status{};
    std::uint32_t callback{};
    std::uint32_t reference{};
    std::size_t count{};
    std::array<std::array<std::byte, instance_size>, 8> objects{};
    [[nodiscard]] std::span<const std::byte> record(std::size_t index) const noexcept { return objects[index]; }
};

struct Win32MediaConfig {
    std::uint32_t arena_address{};
    std::uint32_t arena_size{};
    bool headless{};
    // An injected source replaces the interactive XInput reader. An empty state means disconnected.
    std::function<std::optional<Win32GamepadState>()> poll_gamepad{};
};

struct Win32MilesMemoryHooks {
    std::uint32_t allocate;
    std::uint32_t release;
};

inline constexpr std::size_t win32_miles_sample_capacity = 64;

enum class Win32MilesSampleKind { ordinary, positional };

struct Win32MilesSampleState {
    std::uint32_t status;
    std::optional<std::uint32_t> playback_rate;
};

inline constexpr std::uint32_t win32_miles_max_wave_bytes = 8 * 1024 * 1024 + 64 * 1024;

struct Win32MilesPcmWave {
    PcmFormat format;
    std::uint32_t data_offset;
    std::uint32_t data_bytes;
};

[[nodiscard]] std::optional<Win32MilesPcmWave> inspect_miles_pcm_wave(std::span<const std::byte> bytes) noexcept;

class Win32Media {
public:
    using PollXInputSlot = std::function<std::optional<Win32GamepadState>(std::uint32_t slot)>;
    // The caller registers this dedicated arena as writable in X86Memory.
    explicit Win32Media(Win32MediaConfig config);
    // An injected slot reader exercises physical selection without opening XInput.
    Win32Media(Win32MediaConfig config, PollXInputSlot poll_xinput_slot);
    ~Win32Media();
    Win32Media(const Win32Media&) = delete;
    Win32Media& operator=(const Win32Media&) = delete;

    static constexpr std::size_t import_count = 20;
    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    [[nodiscard]] static std::optional<Win32ThunkDescription> describe(std::uint32_t address) noexcept;
    [[nodiscard]] static std::string_view thunk_name(std::uint32_t address) noexcept;
    [[nodiscard]] static bool is_input_enumeration(std::uint32_t address) noexcept;
    [[nodiscard]] Win32InputEnumeration plan_input_enumeration(const X86ThreadState& thread,
                                                                const X86Memory& memory);
    [[nodiscard]] static bool is_input_object_enumeration(std::uint32_t address) noexcept;
    [[nodiscard]] Win32InputObjectEnumeration plan_input_object_enumeration(const X86ThreadState& thread,
                                                                            const X86Memory& memory);
    bool invoke(X86ThreadState& thread, const X86Memory& memory, bool* unimplemented = nullptr,
                Win32Trace* trace = nullptr);
    [[nodiscard]] Win32MilesMemoryHooks miles_memory_hooks() const;
    void open_miles_digital_driver(std::uint32_t handle, PcmFormat format, std::uint32_t ring_bytes);
    void open_miles_digital_driver(std::uint32_t handle, PcmFormat format, std::uint32_t ring_bytes,
                                   std::uint32_t output_pool);
    [[nodiscard]] bool close_miles_digital_driver(std::uint32_t handle);
    [[nodiscard]] std::optional<PcmFormat> miles_digital_driver_format(std::uint32_t handle) const;
    [[nodiscard]] std::uint32_t miles_fast_2d_provider_name(const X86Memory& memory);
    void set_miles_fast_2d_provider(std::uint32_t driver, std::uint32_t allocation);
    [[nodiscard]] bool register_miles_listener(std::uint32_t driver, std::uint32_t allocation);
    [[nodiscard]] bool release_miles_listener(std::uint32_t driver, std::uint32_t listener);
    [[nodiscard]] std::vector<std::uint32_t> miles_listener_allocations(std::uint32_t driver) const;
    [[nodiscard]] std::uint32_t allocate_miles_2d_sample(std::uint32_t driver);
    [[nodiscard]] bool register_miles_3d_sample(std::uint32_t driver, std::uint32_t allocation);
    [[nodiscard]] bool release_miles_sample(std::uint32_t driver, std::uint32_t sample, Win32MilesSampleKind kind);
    [[nodiscard]] bool init_miles_2d_sample(std::uint32_t driver, std::uint32_t sample);
    [[nodiscard]] std::optional<Win32MilesSampleState> miles_sample_state(
        std::uint32_t driver, std::uint32_t sample, Win32MilesSampleKind kind) const;
    [[nodiscard]] std::array<std::uint32_t, win32_miles_sample_capacity> miles_3d_sample_allocations(
        std::uint32_t driver) const;
    [[nodiscard]] bool miles_pcm_stream_slot_available(std::uint32_t driver) const;
    [[nodiscard]] bool open_miles_pcm_stream(std::uint32_t driver, std::uint32_t stream, std::span<const std::byte> wave);
    [[nodiscard]] bool close_miles_pcm_stream(std::uint32_t driver, std::uint32_t stream);
    [[nodiscard]] std::optional<Win32MilesPcmWave> miles_pcm_stream_info(std::uint32_t driver, std::uint32_t stream) const;
    void on_message(const X86WindowMessage& message);
    // Publish completed waveform header flags at a guest-memory synchronization point.
    void service(const X86Memory& memory);

    // Sends interleaved stereo S16 frames through the same mixer without an endpoint.
    void render_headless(std::span<std::int16_t> samples);
    // Models a single endpoint submission. Padding describes previously accepted frames still queued.
    // Supply a different nonzero generation to model a replacement endpoint.
    void render_headless_packet(std::span<std::int16_t> samples, std::uint32_t padding, bool accepted,
                                std::uint64_t generation = 1);
    // Models a successful padding query followed by a failed packet acquisition.
    void observe_headless_padding(std::uint32_t padding, std::uint64_t generation = 1);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
