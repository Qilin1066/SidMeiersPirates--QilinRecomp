#pragma once

#include "pe32_image.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pirates {

struct DiagnosticGuestModule {
    std::string name; // Lowercase file name.
    std::filesystem::path path;
    std::string guest_path;
    std::string sha256;
    Pe32Image image;
};

// Original DLLs loaded next to the diagnostic target, in command-line order. Each one binds to the host thunks
// and to the exports of the modules before it.
class DiagnosticGuestModules {
public:
    // Loads every name from the directory. The thunks must outlive this object.
    DiagnosticGuestModules(std::span<const std::wstring> names, const std::filesystem::path& directory,
                           std::span<const Pe32ImportThunk> thunks);

    // The thunks for the main image, with every loaded module's exports in place of its thunks.
    [[nodiscard]] std::span<const Pe32ImportThunk> binding() const noexcept { return binding_; }
    [[nodiscard]] std::span<const std::unique_ptr<DiagnosticGuestModule>> modules() const noexcept { return modules_; }
    [[nodiscard]] std::vector<const Pe32Image*> images() const;
    [[nodiscard]] const DiagnosticGuestModule* find(std::uint32_t base) const noexcept;
    [[nodiscard]] const DiagnosticGuestModule* find_containing(std::uint32_t address) const noexcept;
    // Accepts the file name, with or without its .dll extension, or the full guest path.
    [[nodiscard]] const DiagnosticGuestModule* find(std::string_view name) const;
    [[nodiscard]] static std::optional<std::uint32_t> find_export(const DiagnosticGuestModule& module,
                                                                  const Pe32ImportSymbol& symbol);

private:
    std::vector<std::unique_ptr<DiagnosticGuestModule>> modules_;
    std::vector<Pe32ImportThunk> binding_;
};

} // namespace pirates
