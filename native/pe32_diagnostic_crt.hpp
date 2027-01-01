#pragma once

#include "pe32_diagnostic_cpu.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pirates {

class DiagnosticInput;
class GuestHeap;
class Win32Thunks;

// Small, nonblocking CRT and Win32 imports the PC executable reaches through the diagnostic runner.
// Each call either matches the documented x86 result or throws with the unsupported input named.
// Formats with the MSVCR71 rules from consecutive 32-bit argument words. Returns no value for a conversion
// or argument outside the checked subset, before the caller writes any output.
[[nodiscard]] std::optional<std::string> format_legacy_text(std::string_view format, std::uint32_t arguments,
                                                            const X86Memory& memory);

class DiagnosticCrt {
public:
    struct Locale {
        // Compares complete strings with the selected LC_CTYPE and the legacy _stricmp result.
        std::function<int(std::string_view, std::string_view)> compare_case_insensitive;
        std::function<bool()> c_ctype;
    };

    DiagnosticCrt(DiagnosticCpu& cpu, GuestHeap& heap, const Win32Thunks& threads, Locale locale,
                  std::function<void(std::string_view)> debug_output, DiagnosticInput& input);

    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    // Sets the process environment that GetEnvironmentStringsW copies, as NAME=VALUE entries.
    void configure_environment(std::span<const std::wstring> entries);
    // Returns false when EIP belongs to another import.
    bool invoke(X86ThreadState& thread, const X86Memory& memory);

private:
    struct Calls;
    friend struct Calls;
    // A read-only file held in memory. Text streams have their line ends converted already.
    struct Stream {
        std::vector<std::byte> bytes;
        std::size_t position{};
        bool text{};
        bool end{};
    };

    DiagnosticCpu& cpu_;
    GuestHeap& heap_;
    const Win32Thunks& threads_;
    Locale locale_;
    std::function<void(std::string_view)> debug_output_;
    std::map<std::uint32_t, std::uint32_t> token_positions_;
    std::int32_t cursor_display_count_{};
    std::uint32_t bink_error_{};
    std::wstring environment_ = std::wstring(2, L'\0');
    std::set<std::uint32_t> environment_copies_;
    std::uint32_t error_mode_{};
    DiagnosticInput& input_;
    std::map<std::uint32_t, Stream> streams_; // By guest FILE address.
    std::uint32_t created_guids_{};
};

} // namespace pirates
