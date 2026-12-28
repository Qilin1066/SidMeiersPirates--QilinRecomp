#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace pirates {

struct TraceWrite {
    std::uint32_t address;
    std::vector<std::byte> bytes;
};

struct TraceResult {
    std::uint32_t eax{};
    std::uint32_t last_error{};
    std::vector<TraceWrite> writes;
};

class Win32Trace {
public:
    virtual ~Win32Trace() = default;
    [[nodiscard]] virtual bool playback() const noexcept = 0;
    virtual TraceResult observe(std::string_view api, std::span<const std::uint32_t> args,
                                const std::function<TraceResult()>& live) = 0;
};

} // namespace pirates
