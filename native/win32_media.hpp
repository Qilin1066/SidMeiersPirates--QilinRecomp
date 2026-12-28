#pragma once

#include "win32_thunks.hpp"

namespace pirates {

struct Win32MediaConfig {
    std::uint32_t arena_address{};
    std::uint32_t arena_size{};
    bool headless{};
};

class Win32Media {
public:
    // The caller registers this dedicated arena as writable in X86Memory.
    explicit Win32Media(Win32MediaConfig config);
    ~Win32Media();
    Win32Media(const Win32Media&) = delete;
    Win32Media& operator=(const Win32Media&) = delete;

    static constexpr std::size_t import_count = 17;
    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    [[nodiscard]] static std::optional<Win32ThunkDescription> describe(std::uint32_t address) noexcept;
    [[nodiscard]] static std::string_view thunk_name(std::uint32_t address) noexcept;
    bool invoke(X86ThreadState& thread, const X86Memory& memory, bool* unimplemented = nullptr,
                Win32Trace* trace = nullptr);
    void on_message(const X86WindowMessage& message);
    // Publish completed waveform header flags at a guest-memory synchronization point.
    void service(const X86Memory& memory);

    // Sends interleaved stereo S16 frames through the same mixer without an endpoint.
    void render_headless(std::span<std::int16_t> samples);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
