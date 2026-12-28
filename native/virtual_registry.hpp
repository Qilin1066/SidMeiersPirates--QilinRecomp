#pragma once

#include "win32_thunks.hpp"

namespace pirates {

enum class RegistryCall { open, query, set, close, enumerate };

class VirtualRegistry {
public:
    explicit VirtualRegistry(std::filesystem::path config_file);
    ~VirtualRegistry();
    VirtualRegistry(const VirtualRegistry&) = delete;
    VirtualRegistry& operator=(const VirtualRegistry&) = delete;

    std::uint32_t call(RegistryCall operation, std::span<const std::uint32_t> args,
                       const X86Memory& memory);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
