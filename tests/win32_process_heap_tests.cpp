#include "win32_process_heap.hpp"
#include "x86_abi.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {

using namespace pirates;
constexpr std::uint32_t stack_address = 0x10000;
constexpr std::uint32_t arena_address = 0x20000;
constexpr std::uint32_t return_address = 0x30000;

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class Harness {
public:
    std::uint32_t call(std::string_view name, std::initializer_list<std::uint32_t> args = {}) {
        const auto imports = Win32ProcessHeap::imports();
        const auto import = std::ranges::find_if(imports, [name](const Pe32ImportThunk& entry) {
            return entry.symbol == Pe32ImportSymbol{name};
        });
        check(import != imports.end(), "Missing heap import");
        check(Win32ProcessHeap::describe(import->guest_address).has_value(), "Missing heap import description");
        thread_.eip = import->guest_address;
        thread_.esp = stack_address;
        x86_abi::write32(stack_, 0, return_address);
        std::size_t offset = sizeof(std::uint32_t);
        for (const auto argument : args) {
            x86_abi::write32(stack_, offset, argument);
            offset += sizeof(std::uint32_t);
        }
        check(heap_.invoke(thread_, memory_), "Known heap import was not invoked");
        check(thread_.eip == return_address && thread_.esp == stack_address + offset,
              "Heap import did not restore the return address and pop the x86 stdcall arguments");
        return thread_.eax;
    }

    void set_error(std::uint32_t code) { thread_.last_error = code; }
    [[nodiscard]] std::uint32_t error() const { return thread_.last_error; }
    [[nodiscard]] X86Memory& memory() { return memory_; }

private:
    std::array<std::byte, 128> stack_{};
    std::array<std::byte, 4096> arena_{};
    std::array<X86MemoryRegion, 2> regions_{{
        {stack_address, stack_},
        {arena_address, arena_},
    }};
    X86Memory memory_{regions_};
    Win32ProcessHeap heap_{arena_, arena_address};
    X86ThreadState thread_{};
};

void check_growable_heaps() {
    Harness harness;
    constexpr std::uint32_t failed = UINT32_MAX;
    const auto fixed = harness.call("HeapCreate", {0, 0, 256});
    const auto heap = harness.call("HeapCreate", {HEAP_NO_SERIALIZE, 0, 0});
    const auto small = harness.call("HeapAlloc", {heap, 0, 16});
    check(small && harness.call("HeapSize", {heap, 0, small}) == 16, "HeapSize did not return the requested size");
    std::ranges::fill(harness.memory().write(small, 16), std::byte{0x35});
    check(!harness.call("HeapAlloc", {fixed, 0, 1024}), "A heap with a maximum size grew");
    const auto filler = harness.call("HeapAlloc", {heap, 0, 1500});
    check(filler && !harness.call("HeapReAlloc", {heap, HEAP_REALLOC_IN_PLACE_ONLY, small, 1000}),
          "An in-place reallocation moved to another segment");
    const auto moved = harness.call("HeapReAlloc", {heap, HEAP_ZERO_MEMORY, small, 1000});
    check(moved && !harness.call("HeapReAlloc", {heap, 0, moved, 2100}), "A private heap grew past its arena");
    const auto contents = harness.memory().read(moved, 1000);
    check(std::ranges::all_of(contents.first(16), [](auto value) { return value == std::byte{0x35}; }) &&
          std::ranges::all_of(contents.subspan(16), [](auto value) { return value == std::byte{}; }),
          "Moving between segments lost data or did not zero the tail");
    const auto extra = harness.call("HeapAlloc", {heap, 0, 400});
    check(extra && harness.call("HeapSize", {heap, 0, extra}) == 400 &&
          harness.call("HeapSize", {fixed, 0, extra}) == failed, "An allocation belongs to the wrong heap");
    check(harness.call("HeapFree", {heap, 0, moved}) == TRUE && harness.call("HeapFree", {heap, 0, extra}) == TRUE &&
          harness.call("HeapDestroy", {heap}) == TRUE && harness.call("HeapDestroy", {fixed}) == TRUE,
          "Could not release a grown heap");
    const auto process = harness.call("GetProcessHeap");
    check(harness.call("HeapAlloc", {process, 0, 3900}) != 0, "HeapDestroy kept a segment");
}

void check_private_heaps() {
    Harness harness;
    const auto process = harness.call("GetProcessHeap");
    const auto first = harness.call("HeapCreate", {0, 16, 128});
    const auto second = harness.call("HeapCreate", {0, 0, 128});
    check(process && first && second && first != second && first != process,
          "Private heaps must have distinct handles");
    const auto payload = harness.call("HeapAlloc", {first, HEAP_ZERO_MEMORY, 12});
    const auto other = harness.call("HeapAlloc", {second, 0, 12});
    const auto ordinary = harness.call("HeapAlloc", {process, 0, 12});
    check(payload && other && ordinary && payload != other && payload != ordinary && payload % 8 == 0,
          "Private heap payloads must be separate and aligned");
    check(std::ranges::all_of(harness.memory().read(payload, 12), [](auto value) { return value == std::byte{}; }),
          "HeapAlloc did not zero private heap storage");

    const auto backing = arena_address + 8;
    check(harness.call("HeapFree", {process, 0, backing}) == FALSE,
          "The default heap accepted a private backing reservation as a caller allocation");
    harness.set_error(0x1234);
    check(!harness.call("HeapReAlloc", {process, 0, backing, 32}) && harness.error() == 0x1234,
          "The default heap resized a private backing reservation or changed LastError");
    check(harness.call("HeapFree", {process, 0, payload}) == FALSE &&
          harness.call("HeapFree", {second, 0, payload}) == FALSE,
          "HeapFree accepted a block from a different heap");
    check(harness.call("HeapDestroy", {process}) == FALSE && harness.error() == ERROR_INVALID_HANDLE,
          "HeapDestroy accepted the default heap handle");

    std::ranges::fill(harness.memory().write(payload, 12), std::byte{0x42});
    check(!harness.call("HeapReAlloc", {first, 0, payload, 128}), "Private heap exceeded its capacity");
    const auto grown = harness.call("HeapReAlloc", {first, HEAP_ZERO_MEMORY | HEAP_REALLOC_IN_PLACE_ONLY, payload, 32});
    check(grown == payload, "Private heap failed to grow an allocation in place");
    const auto contents = harness.memory().read(grown, 32);
    check(std::ranges::all_of(contents.first(12), [](auto value) { return value == std::byte{0x42}; }) &&
          std::ranges::all_of(contents.subspan(12), [](auto value) { return value == std::byte{}; }),
          "HeapReAlloc did not preserve the old data and zero the new tail");

    harness.memory().write(grown + 32, 1)[0] = std::byte{};
    check(harness.call("HeapFree", {first, 0, grown}) == FALSE && harness.error() == ERROR_INVALID_DATA,
          "Private heap failed to detect a corrupted payload guard");
    check(harness.call("HeapFree", {second, 0, other}) == TRUE &&
          harness.call("HeapFree", {second, 0, other}) == FALSE && harness.error() == ERROR_INVALID_ADDRESS,
          "Private heap accepted a double free");

    check(harness.call("HeapDestroy", {first}) == TRUE, "Private backing was not released");
    const auto reclaimed = harness.call("HeapAlloc", {process, HEAP_ZERO_MEMORY, 128});
    check(reclaimed == backing, "HeapDestroy did not return the backing reservation to the arena");
    check(!harness.call("HeapAlloc", {first, 0, 1}) && harness.call("HeapDestroy", {first}) == FALSE,
          "An invalidated private handle remained usable");
    check(harness.call("HeapFree", {process, 0, reclaimed}) == TRUE &&
          harness.call("HeapFree", {process, 0, ordinary}) == TRUE &&
          harness.call("HeapDestroy", {second}) == TRUE,
          "Could not clean up valid allocations and the second private heap");
    const auto next = harness.call("HeapCreate", {0, 0, 0});
    check(next && next != first && next != second && harness.call("HeapDestroy", {next}) == TRUE,
          "Zero-maximum private heap was not bounded or a stale handle was reused");
    check(!harness.call("HeapCreate", {0, 128, 64}) && harness.error() == ERROR_INVALID_PARAMETER,
          "HeapCreate accepted an initial size larger than the maximum");
    check(!harness.call("HeapCreate", {0, 0, 65536}) && harness.error() == ERROR_NOT_ENOUGH_MEMORY,
          "HeapCreate allowed a reservation larger than the supplied arena");
    check(!harness.call("HeapCreate", {HEAP_CREATE_ENABLE_EXECUTE, 0, 128}) &&
          harness.error() == ERROR_NOT_SUPPORTED, "HeapCreate accepted executable memory");
}

void check_fixed_allocations() {
    Harness harness;
    const auto process = harness.call("GetProcessHeap");
    const auto global = harness.call("GlobalAlloc", {GMEM_ZEROINIT, 7});
    const auto local = harness.call("LocalAlloc", {LMEM_ZEROINIT, 9});
    check(global && local && global != local, "Fixed global and local allocations must have distinct pointers");
    check(std::ranges::all_of(harness.memory().read(global, 7), [](auto value) { return value == std::byte{}; }) &&
          std::ranges::all_of(harness.memory().read(local, 9), [](auto value) { return value == std::byte{}; }),
          "Fixed allocation zero-init did not clear the payloads");
    check(harness.call("HeapFree", {process, 0, global}) == FALSE &&
          harness.call("GlobalFree", {local}) == local && harness.error() == ERROR_INVALID_HANDLE &&
          harness.call("LocalFree", {global}) == global && harness.error() == ERROR_INVALID_HANDLE,
          "The default heap or wrong fixed-memory API freed a foreign allocation");
    check(!harness.call("GlobalAlloc", {GMEM_MOVEABLE, 8}) && harness.error() == ERROR_NOT_SUPPORTED &&
          !harness.call("LocalAlloc", {LMEM_MOVEABLE, 8}) && harness.error() == ERROR_NOT_SUPPORTED,
          "Movable requests were falsely reported as supported");
    check(harness.call("GlobalFree", {global}) == 0 && harness.call("GlobalFree", {global}) == global &&
          harness.error() == ERROR_INVALID_HANDLE, "GlobalFree did not enforce allocation lifetime");
    harness.memory().write(local + 9, 1)[0] = std::byte{};
    check(harness.call("LocalFree", {local}) == local && harness.error() == ERROR_INVALID_DATA,
          "LocalFree did not report a corrupted guard");
    check(harness.call("LocalFree", {0}) == 0 && harness.call("GlobalFree", {0}) == 0,
          "The fixed free API rejected a null handle");
}

} // namespace

int main() {
    try {
        check_private_heaps();
        check_growable_heaps();
        check_fixed_allocations();
        std::cout << "PASS: Win32 x86 private heap lifecycle, reservations, guards and fixed local/global allocation\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
