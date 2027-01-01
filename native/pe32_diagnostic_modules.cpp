#include "pe32_diagnostic_modules.hpp"

#include "pe32_diagnostic_cpu.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace pirates {
namespace {

std::string lowercase(std::string_view text) {
    std::string result(text);
    std::ranges::transform(result, result.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    return result;
}

std::string module_ansi(std::wstring_view text) {
    BOOL lossy{};
    std::string result(3 * text.size(), '\0');
    const auto size = WideCharToMultiByte(CP_ACP, 0, text.data(), static_cast<int>(text.size()), result.data(),
                                          static_cast<int>(result.size()), nullptr,
                                          GetACP() == CP_UTF8 ? nullptr : &lossy);
    if (!size || lossy) {
        throw std::invalid_argument("A guest module path has no ANSI form");
    }
    result.resize(static_cast<std::size_t>(size));
    return result;
}

std::vector<std::byte> read_module(const std::filesystem::path& path, const std::string& name) {
    constexpr std::uintmax_t limit = 64 * 1024 * 1024;
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    std::ifstream stream(path, std::ios::binary);
    if (error || !stream || !size || size > limit) {
        throw std::runtime_error("Could not read guest module " + name + " beside the target");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("Could not read guest module " + name);
    }
    return bytes;
}

std::string sha256_hex(std::span<std::byte> bytes) {
    std::array<unsigned char, 32> digest{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<unsigned char*>(bytes.data()),
                   static_cast<ULONG>(bytes.size()), digest.data(), static_cast<ULONG>(digest.size())) != 0) {
        throw std::runtime_error("Could not hash a guest module");
    }
    std::string text;
    for (const auto byte : digest) {
        text += std::format("{:02x}", byte);
    }
    return text;
}

Pe32ImportSymbol unresolved_symbol(const std::string& name) {
    std::uint16_t ordinal{};
    if (name.starts_with('#') &&
        std::from_chars(name.data() + 1, name.data() + name.size(), ordinal).ptr == name.data() + name.size()) {
        return ordinal;
    }
    return std::string_view(name);
}

} // namespace

DiagnosticGuestModules::DiagnosticGuestModules(std::span<const std::wstring> names,
                                               const std::filesystem::path& directory,
                                               std::span<const Pe32ImportThunk> thunks)
    : binding_(thunks.begin(), thunks.end()) {
    for (const auto& file : names) {
        if (file.empty() || file.find_first_of(L"\\/:") != std::wstring::npos ||
            !std::filesystem::path(file).has_extension()) {
            throw std::invalid_argument("--guest-module requires a DLL file name without a directory");
        }
        const auto path = directory / file;
        auto name = lowercase(module_ansi(file));
        if (find(std::string_view(name))) {
            throw std::invalid_argument("--guest-module names " + name + " twice");
        }
        auto bytes = read_module(path, name);
        auto hash = sha256_hex(bytes);
        try {
            modules_.push_back(std::make_unique<DiagnosticGuestModule>(DiagnosticGuestModule{
                std::move(name), path, module_ansi(path.native()), std::move(hash),
                Pe32Image::load_module(bytes, binding_, Pe32MissingImports::trap, DiagnosticCpu::module_window)}));
        } catch (const std::runtime_error& error) {
            throw std::runtime_error("Guest module " + module_ansi(file) + ": " + error.what());
        }

        const auto& module = *modules_.back();
        std::erase_if(binding_, [&](const Pe32ImportThunk& thunk) { return lowercase(thunk.module) == module.name; });
        std::vector<bool> ordinals(std::size_t{UINT16_MAX} + 1);
        for (const auto& entry : module.image.exports()) {
            if (!entry.guest_address) {
                continue; // A forwarder stays unbound, so an import of it is reported by name.
            }
            if (!entry.name.empty()) {
                binding_.push_back({module.name, std::string_view(entry.name), entry.guest_address});
            }
            if (!ordinals[entry.ordinal]) {
                ordinals[entry.ordinal] = true;
                binding_.push_back({module.name, entry.ordinal, entry.guest_address});
            }
        }
        // Later images share this module's trap tokens, which keeps every token unique.
        for (const auto& missing : module.image.unimplemented_imports()) {
            const auto symbol = unresolved_symbol(missing.symbol);
            const auto owner = lowercase(missing.module);
            if (std::ranges::none_of(binding_, [&](const Pe32ImportThunk& thunk) {
                    return thunk.symbol == symbol && lowercase(thunk.module) == owner;
                })) {
                binding_.push_back({missing.module, symbol, missing.guest_address});
            }
        }
    }
}

std::vector<const Pe32Image*> DiagnosticGuestModules::images() const {
    std::vector<const Pe32Image*> result;
    for (const auto& module : modules_) {
        result.push_back(&module->image);
    }
    return result;
}

const DiagnosticGuestModule* DiagnosticGuestModules::find(std::uint32_t base) const noexcept {
    const auto found = std::ranges::find_if(modules_, [base](const auto& module) {
        return module->image.base() == base;
    });
    return found == modules_.end() ? nullptr : found->get();
}

const DiagnosticGuestModule* DiagnosticGuestModules::find_containing(std::uint32_t address) const noexcept {
    const auto found = std::ranges::find_if(modules_, [address](const auto& module) {
        return address - module->image.base() < module->image.size();
    });
    return found == modules_.end() ? nullptr : found->get();
}

const DiagnosticGuestModule* DiagnosticGuestModules::find(std::string_view name) const {
    auto wanted = lowercase(name);
    std::ranges::replace(wanted, '/', '\\');
    if (wanted.find_first_of(".\\") == std::string::npos) {
        wanted += ".dll";
    }
    const auto found = std::ranges::find_if(modules_, [&](const auto& module) {
        return module->name == wanted || lowercase(module->guest_path) == wanted;
    });
    return found == modules_.end() ? nullptr : found->get();
}

std::optional<std::uint32_t> DiagnosticGuestModules::find_export(const DiagnosticGuestModule& module,
                                                                 const Pe32ImportSymbol& symbol) {
    const auto* name = std::get_if<std::string_view>(&symbol);
    const auto exports = module.image.exports();
    const auto found = std::ranges::find_if(exports, [&](const Pe32Export& entry) {
        return entry.guest_address && (name ? entry.name == *name : entry.ordinal == std::get<std::uint16_t>(symbol));
    });
    return found == exports.end() ? std::nullopt : std::optional(found->guest_address);
}

} // namespace pirates
