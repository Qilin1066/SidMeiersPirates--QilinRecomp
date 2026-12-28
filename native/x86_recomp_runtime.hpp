#pragma once

#include "x86_call_abi.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace pirates::recomp {

struct Region {
    std::uint32_t rva;
    std::uint32_t virtual_size;
    bool writable;
    std::span<const std::uint8_t> bytes;
    bool executable{};
};

struct Import {
    std::uint32_t iat_rva;
    std::string_view module;
    std::string_view name;
    std::optional<std::uint16_t> ordinal;
};

struct StaticTls {
    std::uint32_t index_rva;
    std::uint32_t initial_rva;
    std::uint32_t initial_size;
    std::uint32_t zero_fill;
    std::uint32_t alignment;
    std::span<const std::uint32_t> callbacks;
};

struct ResourceDirectory {
    std::uint32_t rva{};
    std::uint32_t size{};
};

struct Program {
    std::uint32_t image_base;
    std::uint32_t image_size;
    std::uint32_t entry_va;
    bool is_dll;
    std::span<const Region> regions;
    std::span<const Import> imports;
    bool (*step)(x86::GuestContext&);
    void (*initialize_image)(std::span<std::byte>) = nullptr;
    std::optional<x86::CallSignature> entry_signature = std::nullopt;
    std::uint32_t (*function_at)(std::uint32_t) = nullptr;
    std::optional<StaticTls> static_tls = std::nullopt;
    ResourceDirectory resources{};
    std::uint32_t (*block_end)(std::uint32_t) = nullptr;
    bool (*is_replacement)(std::uint32_t) = nullptr;
    // A hook executes current guest bytes. Return false when the instruction remains unsupported.
    bool (*fallback)(x86::GuestContext&) = nullptr;
};

int run(const Program& program, int argc, wchar_t** argv);

} // namespace pirates::recomp
