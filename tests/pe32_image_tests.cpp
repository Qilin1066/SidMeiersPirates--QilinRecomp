#include "guest_harness.hpp"
#include "pe32_image.hpp"
#include "win32_thunks.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

constexpr std::size_t nt = 0x80;
constexpr std::size_t optional_offset = nt + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
constexpr std::size_t section_offset = optional_offset + sizeof(IMAGE_OPTIONAL_HEADER32);
constexpr std::size_t text_raw = 0x400;
constexpr std::size_t rdata_raw = 0x600;
constexpr std::size_t data_raw = 0x800;
constexpr std::size_t rsrc_raw = 0xa00;
constexpr std::size_t reloc_raw = 0xc00;
constexpr std::uint32_t image_size = 0x7000;
constexpr std::uint32_t read_only_iat = 0x30c0;
constexpr std::uint32_t writable_iat = 0x4080;
using pirates::Pe32Image;
using pirates::Pe32ImportThunk;

constexpr std::array thunks{
    Pe32ImportThunk{"fixture.dll", std::string_view{"Named"}, 0xf0000010},
    Pe32ImportThunk{"Fixture.dll", std::uint16_t{17}, 0xf0000020},
};

void check(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

template<class T>
void put(std::vector<std::byte>& file, std::size_t offset, const T& value) {
    check(offset <= file.size() && sizeof(T) <= file.size() - offset, "Fixture write out of range");
    std::memcpy(file.data() + offset, &value, sizeof(T));
}

template<class T>
T get(const std::byte* address) {
    T value{};
    std::memcpy(&value, address, sizeof(T));
    return value;
}

IMAGE_SECTION_HEADER section(const char* name, std::uint32_t rva, std::uint32_t raw,
                             std::uint32_t virtual_size, DWORD flags) {
    IMAGE_SECTION_HEADER result{};
    std::memcpy(result.Name, name, std::strlen(name));
    result.Misc.VirtualSize = virtual_size;
    result.VirtualAddress = rva;
    result.SizeOfRawData = 0x200;
    result.PointerToRawData = raw;
    result.Characteristics = flags;
    return result;
}

std::vector<std::byte> fixture(std::uint32_t base, bool original_lookup = true) {
    std::vector<std::byte> file(0xe00);
    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = nt;
    put(file, 0, dos);
    put<DWORD>(file, nt, IMAGE_NT_SIGNATURE);

    IMAGE_FILE_HEADER coff{};
    coff.Machine = IMAGE_FILE_MACHINE_I386;
    coff.NumberOfSections = 5;
    coff.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_32BIT_MACHINE;
    coff.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER32);
    put(file, nt + sizeof(DWORD), coff);

    IMAGE_OPTIONAL_HEADER32 opt{};
    opt.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    opt.AddressOfEntryPoint = 0x1000;
    opt.ImageBase = base;
    opt.SectionAlignment = 0x1000;
    opt.FileAlignment = 0x200;
    opt.SizeOfImage = image_size;
    opt.SizeOfHeaders = text_raw;
    opt.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT] = {0x3000, 2 * sizeof(IMAGE_IMPORT_DESCRIPTOR)};
    opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC] = {0x6000, 30};
    put(file, optional_offset, opt);

    constexpr auto read = IMAGE_SCN_MEM_READ;
    const std::array sections{
        section(".text",  0x1000, text_raw,  0x100, read | IMAGE_SCN_MEM_EXECUTE),
        section(".rdata", 0x3000, rdata_raw, 0x200, read),
        section(".data",  0x4000, data_raw,  0x900, read | IMAGE_SCN_MEM_WRITE),
        section(".rsrc",  0x5000, rsrc_raw,  0x200, read),
        section(".reloc", 0x6000, reloc_raw, 0x200, read),
    };
    for (std::size_t index = 0; index < sections.size(); ++index) {
        put(file, section_offset + index * sizeof(IMAGE_SECTION_HEADER), sections[index]);
    }

    put(file, text_raw, std::byte{0xc3});
    put<std::uint32_t>(file, text_raw + 0x24, 0xfffffff0u);
    put(file, rsrc_raw, std::byte{0xa5});
    put<std::uint32_t>(file, data_raw, base + 0x1144);
    put<std::uint16_t>(file, data_raw + 4, 0x2731);
    put<std::uint16_t>(file, data_raw + 6, 0xfffd);
    put<std::uint16_t>(file, data_raw + 8, 0x1200);
    put<std::uint16_t>(file, data_raw + 10, 0x7821);

    IMAGE_IMPORT_DESCRIPTOR descriptor{};
    descriptor.OriginalFirstThunk = original_lookup ? 0x3060 : 0;
    descriptor.Name = 0x3040;
    descriptor.FirstThunk = original_lookup ? read_only_iat : writable_iat;
    put(file, rdata_raw, descriptor);
    put(file, rdata_raw + 0x40, "FIXTURE.DLL");
    put(file, rdata_raw + 0x82, "Named");
    const std::array<std::uint32_t, 3> lookup{0x3080, IMAGE_ORDINAL_FLAG32 | 17u, 0};
    for (std::size_t index = 0; index < lookup.size(); ++index) {
        const auto slot = index * sizeof(lookup[0]);
        put(file, rdata_raw + 0x60 + slot, lookup[index]);
        put(file, (original_lookup ? rdata_raw + 0xc0 : data_raw + 0x80) + slot, lookup[index]);
    }

    put(file, reloc_raw, IMAGE_BASE_RELOCATION{0x4000, 20});
    constexpr std::array<std::uint16_t, 6> relocations{0x3000, 0x1004, 0x2006, 0x4008, 0xfffb, 0x000a};
    for (std::size_t index = 0; index < relocations.size(); ++index) {
        put(file, reloc_raw + sizeof(IMAGE_BASE_RELOCATION) + index * sizeof(relocations[0]), relocations[index]);
    }
    // A last block with one entry needs no padding before a following block.
    put(file, reloc_raw + 20, IMAGE_BASE_RELOCATION{0x1000, 10});
    put<std::uint16_t>(file, reloc_raw + 28, 0x3024);
    return file;
}

MEMORY_BASIC_INFORMATION query(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    check(VirtualQuery(address, &info, sizeof(info)) == sizeof(info), "VirtualQuery failed");
    return info;
}

struct ReleaseReservation {
    void operator()(void* memory) const noexcept { VirtualFree(memory, 0, MEM_RELEASE); }
};

std::unique_ptr<void, ReleaseReservation> reserve(std::uint32_t address) {
    return std::unique_ptr<void, ReleaseReservation>(
        VirtualAlloc(reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)),
                     image_size, MEM_RESERVE, PAGE_NOACCESS));
}

void check_iat(const Pe32Image& image, std::uint32_t iat) {
    check(get<std::uint32_t>(image.data() + iat) == thunks[0].guest_address, "Named import IAT mismatch");
    check(get<std::uint32_t>(image.data() + iat + 4) == thunks[1].guest_address, "Ordinal import IAT mismatch");
    check(get<std::uint32_t>(image.data() + iat + 8) == 0, "IAT terminator mismatch");
}

std::uint32_t available_fixture_base() {
    constexpr std::array candidates{0x30000000u, 0x40000000u, 0x50000000u, 0x60000000u};
    for (const auto base : candidates) {
        if (const auto reservation = reserve(base)) {
            return base;
        }
    }
    throw std::runtime_error("Could not reserve a preferred base for the test fixture");
}

void preferred_mapping(std::uint32_t base) {

    {
        const auto image = Pe32Image::load(fixture(base), thunks);
        check(image.base() == base && image.size() == image_size, "Image was not placed at its preferred base");
        check(image.entry_rva() == 0x1000, "Entry point RVA mismatch");
        const auto* bytes = image.data();
        check(query(bytes).Protect == PAGE_READONLY, "Headers should be read-only");
        check(query(bytes + 0x1000).Protect == PAGE_EXECUTE_READ, ".text protection mismatch");
        check(query(bytes + 0x2000).State == MEM_RESERVE, "Section gap should remain uncommitted");
        check(query(bytes + 0x3000).Protect == PAGE_READONLY, ".rdata protection mismatch");
        check(query(bytes + 0x4000).Protect == PAGE_READWRITE, ".data protection mismatch");
        check(query(bytes + 0x5000).Protect == PAGE_READONLY, ".rsrc protection mismatch");
        check(bytes[0x1000] == std::byte{0xc3} && bytes[0x5000] == std::byte{0xa5}, "Section copy mismatch");
        check(bytes[0x48ff] == std::byte{}, "Virtual section tail was not zero-filled");
        check(get<std::uint32_t>(bytes + 0x4000) == base + 0x1144, "Unexpected relocation at preferred base");
        check_iat(image, read_only_iat);
    }
    check(query(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(base))).State == MEM_FREE,
          "Image reservation was not released");
}

void runtime_import_bindings(std::uint32_t base) {
    auto file = fixture(base);
    put(file, rdata_raw + 0x40, "KERNEL32.DLL");
    put(file, rdata_raw + 0x82, "ReadFile");
    put<std::uint32_t>(file, rdata_raw + 0x64, 0);
    put<std::uint32_t>(file, data_raw + 0x84, 0);
    const auto entries = pirates::Win32Thunks::imports();
    const auto read_file = std::ranges::find_if(entries, [](const Pe32ImportThunk& thunk) {
        return thunk.module == "kernel32.dll" && thunk.symbol == pirates::Pe32ImportSymbol{"ReadFile"};
    });
    check(read_file != entries.end(), "ReadFile thunk missing from the runtime table");
    const auto image = Pe32Image::load(file, entries);
    check(get<std::uint32_t>(image.data() + read_only_iat) == read_file->guest_address,
          "PE32 IAT did not bind the runtime thunk token");
}


void traced_missing_import(std::uint32_t base) {
    const auto image = Pe32Image::load(fixture(base), std::span(thunks).first(1), pirates::Pe32MissingImports::trap);
    const auto missing = image.unimplemented_imports();
    check(missing.size() == 1 && missing.front().module == "FIXTURE.DLL" && missing.front().symbol == "#17",
          "Trap mode did not retain the unresolved ordinal and module");
    check(get<std::uint32_t>(image.data() + read_only_iat) == thunks[0].guest_address &&
          get<std::uint32_t>(image.data() + read_only_iat + 4) == missing.front().guest_address,
          "Trap mode did not distinguish implemented and unresolved IAT entries");

    struct Context { const std::byte* slot; };
    Context context{image.data() + read_only_iat + 4};
    const auto run_entry = [](void* opaque, pirates::X86ThreadState& thread, const pirates::X86Memory&) {
        const auto& mock_translation = *static_cast<const Context*>(opaque);
        thread.eip = get<std::uint32_t>(mock_translation.slot);
        return pirates::GuestStep{pirates::GuestStepKind::import_call};
    };
    pirates::Win32Thunks runtime(std::filesystem::temp_directory_path());
    std::ostringstream output;
    pirates::GuestHarness harness(runtime, output, {.unimplemented_imports = missing});
    const pirates::X86Memory memory(std::span<const pirates::X86MemoryRegion>{});
    pirates::X86ThreadState thread{0, 0x100000, image.base() + image.entry_rva(), 0};
    check(harness.run(thread, memory, run_entry, &context) == pirates::GuestRunResult::fault &&
          output.str().find("\"symbol\":\"#17\"") != std::string::npos,
          "Dispatching the mapped IAT trap did not report the unresolved ordinal");
}


void forced_relocation(std::uint32_t base, bool positive) {
    const auto occupied = reserve(base);
    const auto pointer = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(base));
    check(occupied != nullptr || query(pointer).State != MEM_FREE, "Could not occupy the preferred base");
    const auto image = Pe32Image::load(fixture(base, false), thunks);
    check(positive ? image.base() > base : image.base() < base, "Unexpected relocation delta sign");

    const auto delta = image.base() - base;
    const auto* data = image.data() + 0x4000;
    check(get<std::uint32_t>(data) == image.base() + 0x1144, "HIGHLOW relocation mismatch");
    check(get<std::uint16_t>(data + 4) == static_cast<std::uint16_t>(0x2731 + (delta >> 16)),
          "HIGH relocation mismatch");
    check(get<std::uint16_t>(data + 6) == 0xfffd, "LOW relocation mismatch for 64 KiB-aligned image bases");
    check(get<std::uint16_t>(data + 8) == static_cast<std::uint16_t>(0x1200 + (delta >> 16)),
          "HIGHADJ relocation mismatch");
    check(get<std::uint16_t>(data + 10) == 0x7821, "ABSOLUTE padding unexpectedly changed a value");
    check(get<std::uint32_t>(image.data() + 0x1024) == 0xfffffff0u + delta,
          "HIGHLOW relocation arithmetic did not wrap to 32 bits");
    check_iat(image, writable_iat);
}

template<class Action>
void expect_failure(Action action, std::string_view expected) {
    try {
        action();
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find(expected) != std::string_view::npos, error.what());
        return;
    }
    throw std::runtime_error("Expected the malformed image to be rejected");
}

void invalid_inputs(std::uint32_t base) {
    auto misaligned = fixture(base);
    put<DWORD>(misaligned, section_offset + offsetof(IMAGE_SECTION_HEADER, VirtualAddress), 0x1001);
    expect_failure([&] { static_cast<void>(Pe32Image::load(misaligned, thunks)); }, "section alignment");

    auto overlap = fixture(base);
    put<DWORD>(overlap, section_offset + sizeof(IMAGE_SECTION_HEADER) +
              offsetof(IMAGE_SECTION_HEADER, VirtualAddress), 0x1000);
    expect_failure([&] { static_cast<void>(Pe32Image::load(overlap, thunks)); }, "Overlapping");

    auto writable_code = fixture(base);
    put<DWORD>(writable_code, section_offset + offsetof(IMAGE_SECTION_HEADER, Characteristics),
               IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE);
    expect_failure([&] { static_cast<void>(Pe32Image::load(writable_code, thunks)); }, "writable executable");

    auto truncated = fixture(base);
    truncated.resize(reloc_raw + 10);
    expect_failure([&] { static_cast<void>(Pe32Image::load(truncated, thunks)); }, "Truncated");

    auto unbound = fixture(base);
    expect_failure([&] { static_cast<void>(Pe32Image::load(unbound)); }, "FIXTURE.DLL!Named");

    auto unterminated = fixture(base);
    put<DWORD>(unterminated, rdata_raw + offsetof(IMAGE_IMPORT_DESCRIPTOR, OriginalFirstThunk), 0x31fc);
    put<std::uint32_t>(unterminated, rdata_raw + 0x1fc, 0x3080);
    expect_failure([&] { static_cast<void>(Pe32Image::load(unterminated, thunks)); }, "Unterminated PE32 import");

    const auto occupied = reserve(base);
    check(occupied != nullptr, "Could not reserve the invalid-relocation test base");
    auto bad_reloc = fixture(base);
    put(bad_reloc, reloc_raw, IMAGE_BASE_RELOCATION{0x4000, 32});
    expect_failure([&] { static_cast<void>(Pe32Image::load(bad_reloc, thunks)); }, "relocation block");
    auto no_reloc = fixture(base);
    constexpr auto reloc_directory = optional_offset + offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory) +
                                     IMAGE_DIRECTORY_ENTRY_BASERELOC * sizeof(IMAGE_DATA_DIRECTORY);
    put(no_reloc, reloc_directory, IMAGE_DATA_DIRECTORY{});
    expect_failure([&] { static_cast<void>(Pe32Image::load(no_reloc, thunks)); }, "no base relocations");
}

} // namespace

int main() {
    try {
        const auto base = available_fixture_base();
        preferred_mapping(base);
        runtime_import_bindings(base);
        traced_missing_import(base);
        SYSTEM_INFO system{};
        GetSystemInfo(&system);
        forced_relocation(static_cast<std::uint32_t>(
            reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress)), true);
        forced_relocation(base, false);
        invalid_inputs(base);
        std::puts("PASS: PE32 mapping, protections, relocation and IAT binding");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "PE32 loader test failed: %s\n", error.what());
        return 1;
    }
}
