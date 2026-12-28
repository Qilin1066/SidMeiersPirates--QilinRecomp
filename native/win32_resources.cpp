#include "win32_resources.hpp"

#include <windows.h>

#include <bit>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>

namespace pirates {
namespace {

constexpr std::uint32_t flag = 0x80000000u;
constexpr std::size_t entry_size = 8;

bool contains(std::span<const std::byte> bytes, std::size_t offset, std::size_t size) noexcept {
    return offset <= bytes.size() && size <= bytes.size() - offset;
}

std::span<const std::byte> subrange(std::span<const std::byte> bytes, std::size_t offset, std::size_t size) {
    if (!contains(bytes, offset, size)) {
        throw Win32ResourceError{ERROR_BAD_EXE_FORMAT};
    }
    return bytes.subspan(offset, size);
}

template<class T>
T read_integer(std::span<const std::byte> bytes, std::size_t offset) {
    static_assert(std::endian::native == std::endian::little);
    T value;
    std::memcpy(&value, subrange(bytes, offset, sizeof(value)).data(), sizeof(value));
    return value;
}

std::span<const std::byte> entries(std::span<const std::byte> directory, std::uint32_t offset) {
    constexpr std::size_t header_size = 16;
    const auto header = subrange(directory, offset, header_size);
    const auto count = std::size_t{read_integer<std::uint16_t>(header, 12)} + read_integer<std::uint16_t>(header, 14);
    return subrange(directory, std::size_t{offset} + header_size, count * entry_size);
}

bool matches(std::span<const std::byte> directory, std::uint32_t entry, Win32ResourceIdentifier identifier) {
    if (const auto* numeric = std::get_if<std::uint16_t>(&identifier)) {
        return entry == *numeric;
    }
    if (!(entry & flag)) {
        return false;
    }
    auto query = std::get<std::wstring_view>(identifier);
    const auto offset = entry & ~flag;
    const auto length = read_integer<std::uint16_t>(directory, offset);
    static_assert(sizeof(wchar_t) == sizeof(std::uint16_t));
    const auto bytes = subrange(directory, std::size_t{offset} + sizeof(std::uint16_t), length * sizeof(wchar_t));
    if (query.size() != length) {
        return false;
    }
    if (query.empty()) {
        return true;
    }
    std::wstring candidate(length, L'\0');
    std::memcpy(candidate.data(), bytes.data(), bytes.size());
    return CompareStringOrdinal(query.data(), length, candidate.data(), length, TRUE) == CSTR_EQUAL;
}

std::uint32_t child(std::span<const std::byte> directory, std::uint32_t parent,
                    Win32ResourceIdentifier identifier, std::uint32_t missing_error) {
    const auto nodes = entries(directory, parent);
    for (std::size_t offset = 0; offset < nodes.size(); offset += entry_size) {
        if (matches(directory, read_integer<std::uint32_t>(nodes, offset), identifier)) {
            const auto child_offset = read_integer<std::uint32_t>(nodes, offset + 4);
            if (!(child_offset & flag)) {
                throw Win32ResourceError{ERROR_BAD_EXE_FORMAT};
            }
            return child_offset & ~flag;
        }
    }
    throw Win32ResourceError{missing_error};
}

std::uint32_t select_language_entry(std::span<const std::byte> directory, std::uint32_t parent) {
    const auto nodes = entries(directory, parent);
    std::optional<std::uint32_t> lowest_id;
    std::uint32_t selected_offset{};
    for (std::size_t offset = 0; offset < nodes.size(); offset += entry_size) {
        const auto language = read_integer<std::uint32_t>(nodes, offset);
        const auto leaf = read_integer<std::uint32_t>(nodes, offset + 4);
        if (language > UINT16_MAX || (leaf & flag)) {
            throw Win32ResourceError{ERROR_BAD_EXE_FORMAT};
        }
        if (!lowest_id || language < *lowest_id) {
            lowest_id = language;
            selected_offset = leaf;
        }
    }
    if (!lowest_id) {
        throw Win32ResourceError{ERROR_RESOURCE_LANG_NOT_FOUND};
    }
    return selected_offset;
}

} // namespace

Win32Resources::Win32Resources(std::uint32_t image_base, std::uint32_t directory_rva, std::uint32_t directory_size,
                               std::span<const std::byte> image)
    : image_base_(image_base), directory_rva_(directory_rva), image_(image) {
    if (!image_base || image.empty() || image.size() - 1 > UINT32_MAX - image_base || !directory_rva ||
        directory_size < 16 || !contains(image, directory_rva, directory_size)) {
        throw std::invalid_argument("PE resource directory is outside the mapped guest image");
    }
    directory_ = image.subspan(directory_rva, directory_size);
}

void Win32Resources::check_module(std::uint32_t module) const {
    if (module && module != image_base_) {
        throw Win32ResourceError{ERROR_INVALID_HANDLE};
    }
}

std::uint32_t Win32Resources::find(std::uint32_t module, Win32ResourceIdentifier name,
                                   Win32ResourceIdentifier type) {
    check_module(module);
    const auto type_directory = child(directory_, 0, type, ERROR_RESOURCE_TYPE_NOT_FOUND);
    const auto name_directory = child(directory_, type_directory, name, ERROR_RESOURCE_NAME_NOT_FOUND);
    if (!type_directory || !name_directory || type_directory == name_directory) {
        throw Win32ResourceError{ERROR_BAD_EXE_FORMAT};
    }
    const auto offset = select_language_entry(directory_, name_directory);
    const auto leaf = subrange(directory_, offset, 16);
    const auto data_rva = read_integer<std::uint32_t>(leaf, 0);
    const auto size = read_integer<std::uint32_t>(leaf, 4);
    if (data_rva >= image_.size() || !contains(image_, data_rva, size)) {
        throw Win32ResourceError{ERROR_BAD_EXE_FORMAT};
    }
    const auto handle = image_base_ + directory_rva_ + offset;
    const std::lock_guard lock(mutex_);
    found_.try_emplace(handle, Data{image_base_ + data_rva, size});
    return handle;
}

Win32Resources::Data Win32Resources::get(std::uint32_t module, std::uint32_t resource) const {
    check_module(module);
    const std::lock_guard lock(mutex_);
    const auto found = found_.find(resource);
    if (found == found_.end()) {
        throw Win32ResourceError{ERROR_INVALID_HANDLE};
    }
    return found->second;
}

std::wstring Win32Resources::load_string(std::uint32_t module, std::uint32_t id) {
    constexpr std::uint16_t string_table_type = 6;
    constexpr std::uint32_t entries_per_table = 16;
    const auto table = static_cast<std::uint16_t>((id & UINT16_MAX) / entries_per_table + 1);
    auto index = id % entries_per_table;
    const auto data = get(module, find(module, table, string_table_type));
    auto bytes = image_.subspan(data.address - image_base_, data.size);
    for (;;) {
        const auto length = read_integer<std::uint16_t>(bytes, 0);
        const auto payload = subrange(bytes, sizeof(length), length * sizeof(wchar_t));
        if (index == 0) {
            std::wstring value(length, L'\0');
            if (!payload.empty()) {
                std::memcpy(value.data(), payload.data(), payload.size());
            }
            return value;
        }
        --index;
        bytes = bytes.subspan(sizeof(length) + payload.size());
    }
}

void Win32Resources::mark_loaded(std::uint32_t data_handle) {
    const std::lock_guard lock(mutex_);
    loaded_.insert(data_handle);
}

std::uint32_t Win32Resources::lock(std::uint32_t data_handle) const {
    const std::lock_guard lock(mutex_);
    if (!loaded_.contains(data_handle)) {
        throw Win32ResourceError{ERROR_INVALID_HANDLE};
    }
    return data_handle;
}

} // namespace pirates
