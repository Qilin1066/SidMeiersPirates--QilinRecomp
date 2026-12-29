#pragma once

#include "guest_heap.hpp"
#include "win32_thunks.hpp"

namespace pirates {

// One default process heap backed by a dedicated, writable guest mapping.
class Win32ProcessHeap {
public:
    Win32ProcessHeap(std::span<std::byte> arena, std::uint32_t guest_base);

    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    [[nodiscard]] static std::optional<Win32ThunkDescription> describe(std::uint32_t address) noexcept;
    bool invoke(X86ThreadState& thread, const X86Memory& memory);

private:
    GuestHeap heap_;
};

} // namespace pirates
