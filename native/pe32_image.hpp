#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pirates {

using Pe32ImportSymbol = std::variant<std::string_view, std::uint16_t>;

struct Pe32ImportThunk {
    std::string_view module;
    Pe32ImportSymbol symbol;
    std::uint32_t guest_address;
};

enum class Pe32MissingImports { reject, trap };

struct Pe32UnimplementedImport {
    std::uint32_t guest_address;
    std::string module;
    std::string symbol;
};

class Pe32Image {
public:
    struct ResourceDirectory {
        std::uint32_t rva;
        std::uint32_t size;
    };

    // Loads and protects the image. Failures throw std::runtime_error.
    [[nodiscard]] static Pe32Image load(std::span<const std::byte> file,
                                        std::span<const Pe32ImportThunk> thunks = {},
                                        Pe32MissingImports missing = Pe32MissingImports::reject);

    [[nodiscard]] const std::byte* data() const noexcept { return memory_.get(); }
    [[nodiscard]] std::uint32_t base() const noexcept;
    [[nodiscard]] std::uint32_t size() const noexcept { return size_; }
    [[nodiscard]] std::uint32_t entry_rva() const noexcept { return entry_rva_; }
    [[nodiscard]] bool is_dll() const noexcept { return is_dll_; }
    [[nodiscard]] ResourceDirectory resource_directory() const noexcept { return resources_; }
    [[nodiscard]] std::span<const Pe32UnimplementedImport> unimplemented_imports() const noexcept {
        return unimplemented_imports_;
    }

private:
    struct FreeMapping {
        void operator()(std::byte* memory) const noexcept;
    };
    using Mapping = std::unique_ptr<std::byte, FreeMapping>;

    Pe32Image(Mapping memory, std::uint32_t size, std::uint32_t entry_rva, bool is_dll,
              ResourceDirectory resources, std::vector<Pe32UnimplementedImport> unimplemented_imports) noexcept;

    Mapping memory_;
    std::uint32_t size_;
    std::uint32_t entry_rva_;
    bool is_dll_;
    ResourceDirectory resources_;
    std::vector<Pe32UnimplementedImport> unimplemented_imports_;
};

} // namespace pirates
