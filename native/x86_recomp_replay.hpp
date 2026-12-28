#pragma once

#include "win32_replay.hpp"
#include "x86_lift_runtime.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>

namespace pirates::recomp {

struct ReplayOutcome {
    std::uint32_t eip;
    std::array<std::uint32_t, 8> registers;
    std::uint32_t eflags;
};

class ReplaySession final : public Win32Trace {
public:
    ReplaySession(std::filesystem::path path, bool playback, std::uint32_t image_base,
                  std::uint32_t entry, std::span<const std::uint32_t> arguments);

    [[nodiscard]] bool playback() const noexcept override { return playback_; }
    TraceResult observe(std::string_view api, std::span<const std::uint32_t> args,
                        const std::function<TraceResult()>& live) override;
    [[nodiscard]] std::uint32_t check_outcome(int exit_code, const std::optional<ReplayOutcome>& guest);
    [[nodiscard]] bool expects_frame() const;
    void check_frame(std::uint32_t width, std::uint32_t height, std::uint64_t hash);
    void save() const;

private:
    std::filesystem::path path_;
    nlohmann::json document_;
    bool playback_;
    std::size_t cursor_{};
};

[[nodiscard]] std::uint32_t diagnostic_frame_state(int exit_code, const std::optional<ReplayOutcome>& guest);

} // namespace pirates::recomp
