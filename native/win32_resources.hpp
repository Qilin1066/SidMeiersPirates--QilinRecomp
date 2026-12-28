#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace pirates {

struct Win32ResourceError {
    std::uint32_t code;
};

using Win32ResourceIdentifier = std::variant<std::uint16_t, std::wstring_view>;

class Win32Resources {
public:
    struct Data {
        std::uint32_t address;
        std::uint32_t size;
    };

    // The mapped guest image must outlive the resource view.
    Win32Resources(std::uint32_t image_base, std::uint32_t directory_rva, std::uint32_t directory_size,
                   std::span<const std::byte> image);

    std::uint32_t find(std::uint32_t module, Win32ResourceIdentifier name, Win32ResourceIdentifier type);
    [[nodiscard]] Data get(std::uint32_t module, std::uint32_t resource) const;
    [[nodiscard]] std::wstring load_string(std::uint32_t module, std::uint32_t id);
    void mark_loaded(std::uint32_t data_handle);
    [[nodiscard]] std::uint32_t lock(std::uint32_t data_handle) const;

private:
    void check_module(std::uint32_t module) const;

    std::uint32_t image_base_;
    std::uint32_t directory_rva_;
    std::span<const std::byte> image_;
    std::span<const std::byte> directory_;
    mutable std::mutex mutex_;
    std::map<std::uint32_t, Data> found_;
    std::set<std::uint32_t> loaded_;
};

} // namespace pirates
