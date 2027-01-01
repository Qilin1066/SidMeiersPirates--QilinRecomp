#include "pe32_image.hpp"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

static_assert(sizeof(void*) == 8, "The PE32 mapper requires a 64-bit host.");

namespace pirates {
namespace {

constexpr std::uint64_t guest_limit = std::uint64_t{1} << 32;
constexpr std::uint32_t pe_page_size = 4096;

[[noreturn]] void fail(const char* message) {
    throw std::runtime_error(message);
}

std::span<const std::byte> checked_slice(std::span<const std::byte> bytes,
                                        std::size_t offset, std::size_t size) {
    if (offset > bytes.size() || size > bytes.size() - offset) {
        fail("Truncated PE32 file");
    }
    return bytes.subspan(offset, size);
}

template<class T>
T read(std::span<const std::byte> bytes, std::size_t offset) {
    T value{};
    const auto source = checked_slice(bytes, offset, sizeof(T));
    std::memcpy(&value, source.data(), sizeof(T));
    return value;
}

std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

DWORD section_protection(DWORD characteristics) {
    const bool execute = (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    const bool write = (characteristics & IMAGE_SCN_MEM_WRITE) != 0;
    if (execute && write) {
        fail("PE32 section requests writable executable memory");
    }
    if (execute) {
        return PAGE_EXECUTE_READ;
    }
    if (write) {
        return PAGE_READWRITE;
    }
    return (characteristics & IMAGE_SCN_MEM_READ) ? PAGE_READONLY : PAGE_NOACCESS;
}

struct Section {
    IMAGE_SECTION_HEADER header;
    std::uint32_t size;
    DWORD protection;
};

struct Layout {
    IMAGE_OPTIONAL_HEADER32 optional{};
    WORD characteristics{};
    std::vector<Section> sections;

    std::span<const std::byte> region_tail(const std::byte* base, std::uint64_t rva) const {
        if (rva < optional.SizeOfHeaders) {
            return {base + rva, optional.SizeOfHeaders - static_cast<std::size_t>(rva)};
        }
        for (const auto& section : sections) {
            const auto start = section.header.VirtualAddress;
            if (rva >= start && rva - start < section.size) {
                return {base + rva, section.size - static_cast<std::size_t>(rva - start)};
            }
        }
        fail("PE32 RVA is outside the mapped headers and sections");
    }
};

Layout parse_layout(std::span<const std::byte> file, const SYSTEM_INFO& system) {
    const auto dos = read<IMAGE_DOS_HEADER>(file, 0);
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER))) {
        fail("Invalid PE32 DOS header");
    }
    const auto nt = static_cast<std::size_t>(dos.e_lfanew);
    if (read<DWORD>(file, nt) != IMAGE_NT_SIGNATURE) {
        fail("Invalid PE32 signature");
    }
    const auto coff = read<IMAGE_FILE_HEADER>(file, nt + sizeof(DWORD));
    if (coff.Machine != IMAGE_FILE_MACHINE_I386 || !(coff.Characteristics & IMAGE_FILE_EXECUTABLE_IMAGE) ||
        coff.NumberOfSections == 0 || coff.NumberOfSections > 96) {
        fail("Expected a PE32 x86 executable image");
    }

    constexpr auto directory_offset = offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
    const auto optional_offset = nt + sizeof(DWORD) + sizeof(coff);
    const auto optional_bytes = checked_slice(file, optional_offset, coff.SizeOfOptionalHeader);
    if (optional_bytes.size() < directory_offset) {
        fail("Truncated PE32 optional header");
    }
    Layout layout;
    layout.characteristics = coff.Characteristics;
    auto& opt = layout.optional;
    std::memcpy(&opt, optional_bytes.data(), directory_offset);
    if (opt.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        opt.NumberOfRvaAndSizes > (optional_bytes.size() - directory_offset) / sizeof(IMAGE_DATA_DIRECTORY)) {
        fail("Invalid PE32 optional header");
    }
    const auto directory_count = std::min<std::size_t>(opt.NumberOfRvaAndSizes, IMAGE_NUMBEROF_DIRECTORY_ENTRIES);
    std::memcpy(opt.DataDirectory, optional_bytes.data() + directory_offset,
                directory_count * sizeof(IMAGE_DATA_DIRECTORY));

    const auto section_table = optional_offset + coff.SizeOfOptionalHeader;
    const auto section_table_end = section_table + coff.NumberOfSections * sizeof(IMAGE_SECTION_HEADER);
    const auto page = system.dwPageSize;
    if (!std::has_single_bit(opt.FileAlignment) || opt.FileAlignment < 512 || opt.FileAlignment > 65536 ||
        !std::has_single_bit(opt.SectionAlignment) || opt.SectionAlignment < page ||
        opt.SectionAlignment < opt.FileAlignment || opt.SizeOfHeaders < section_table_end ||
        opt.SizeOfHeaders > file.size() || opt.SizeOfHeaders % opt.FileAlignment != 0 ||
        opt.SizeOfImage == 0 || opt.SizeOfImage % opt.SectionAlignment != 0 ||
        opt.SizeOfHeaders > opt.SizeOfImage ||
        opt.ImageBase == 0 || opt.ImageBase % system.dwAllocationGranularity != 0 ||
        std::uint64_t{opt.ImageBase} + opt.SizeOfImage > guest_limit) {
        fail("Unsupported PE32 image size, base, or alignment");
    }

    layout.sections.reserve(coff.NumberOfSections);
    for (std::size_t index = 0; index < coff.NumberOfSections; ++index) {
        const auto section = read<IMAGE_SECTION_HEADER>(file, section_table + index * sizeof(IMAGE_SECTION_HEADER));
        const auto size = std::max(section.Misc.VirtualSize, section.SizeOfRawData);
        if (!size) {
            continue;
        }
        if (section.VirtualAddress % opt.SectionAlignment != 0 ||
            align_up(std::uint64_t{section.VirtualAddress} + size, page) > opt.SizeOfImage) {
            fail("Invalid PE32 section alignment or virtual extent");
        }
        if (section.SizeOfRawData) {
            if (section.PointerToRawData < opt.SizeOfHeaders ||
                section.PointerToRawData % opt.FileAlignment != 0 ||
                section.SizeOfRawData % opt.FileAlignment != 0) {
                fail("Invalid PE32 section file alignment");
            }
            checked_slice(file, section.PointerToRawData, section.SizeOfRawData);
        }
        layout.sections.push_back(Section{section, size, section_protection(section.Characteristics)});
    }
    std::ranges::sort(layout.sections, {}, [](const Section& section) { return section.header.VirtualAddress; });
    auto previous_end = align_up(opt.SizeOfHeaders, page);
    bool entry_in_code = opt.AddressOfEntryPoint == 0;
    for (const auto& section : layout.sections) {
        const auto start = section.header.VirtualAddress;
        if (start < previous_end) {
            fail("Overlapping PE32 virtual sections");
        }
        previous_end = align_up(std::uint64_t{start} + section.size, page);
        entry_in_code |= section.protection == PAGE_EXECUTE_READ && opt.AddressOfEntryPoint >= start &&
                         opt.AddressOfEntryPoint - start < section.size;
    }
    if (!entry_in_code) {
        fail("PE32 entry point is outside the executable sections");
    }
    return layout;
}

std::byte* reserve_at(std::uint64_t address, std::uint32_t size) {
    return static_cast<std::byte*>(VirtualAlloc(reinterpret_cast<void*>(address),
                                                size, MEM_RESERVE, PAGE_NOACCESS));
}

std::byte* reserve_image(const Layout& layout, const SYSTEM_INFO& system, const Pe32AddressWindow* window) {
    const auto& opt = layout.optional;
    const auto limit = window ? std::uint64_t{window->end} : guest_limit;
    if (!window || (opt.ImageBase >= window->begin && std::uint64_t{opt.ImageBase} + opt.SizeOfImage <= limit)) {
        if (auto* mapping = reserve_at(opt.ImageBase, opt.SizeOfImage)) {
            return mapping;
        }
    }
    if (layout.characteristics & IMAGE_FILE_RELOCS_STRIPPED ||
        !opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size) {
        fail("PE32 preferred base is unavailable and the image has no base relocations");
    }
    const auto granularity = system.dwAllocationGranularity;
    const auto first = window ? window->begin : reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress);
    auto address = align_up(first, granularity);
    while (address + opt.SizeOfImage <= limit) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info))) {
            break;
        }
        const auto region_end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (info.State == MEM_FREE && address + opt.SizeOfImage <= region_end) {
            if (auto* mapping = reserve_at(address, opt.SizeOfImage)) {
                return mapping;
            }
            // The queried range may have changed before allocation.
            address += granularity;
        } else {
            address = align_up(region_end, granularity);
        }
    }
    fail("No 32-bit virtual address range is available for the PE32 image");
}

void copy_region(std::byte* destination, std::size_t size, std::span<const std::byte> bytes) {
    if (!VirtualAlloc(destination, size, MEM_COMMIT, PAGE_READWRITE)) {
        fail("VirtualAlloc could not commit a PE32 image region");
    }
    if (!bytes.empty()) {
        std::memcpy(destination, bytes.data(), bytes.size());
    }
}

void protect_region(std::byte* address, std::size_t size, DWORD protection) {
    DWORD previous{};
    if (!VirtualProtect(address, size, protection, &previous)) {
        fail("VirtualProtect could not protect a PE32 image region");
    }
    if (protection == PAGE_EXECUTE_READ && !FlushInstructionCache(GetCurrentProcess(), address, size)) {
        fail("Could not flush the instruction cache for a PE32 section");
    }
}

class Fixups {
public:
    Fixups(const Layout& layout, std::byte* base) : layout_(layout), base_(base) {}

    void apply_relocations(std::uint32_t delta) const;
    void bind_imports(std::span<const Pe32ImportThunk> thunks, Pe32MissingImports missing,
                      std::vector<Pe32UnimplementedImport>& unresolved) const;
    [[nodiscard]] std::vector<Pe32Export> read_exports() const;

private:
    std::span<const std::byte> directory(std::size_t index) const;
    std::span<const std::byte> region_tail(std::uint64_t rva) const { return layout_.region_tail(base_, rva); }
    std::string_view string_at(std::uint64_t rva) const;

    template<class T>
    T load_at(std::uint64_t rva) const {
        return read<T>(region_tail(rva), 0);
    }

    template<class T>
    void store_at(std::uint64_t rva, T value) const {
        if (region_tail(rva).size() < sizeof(T)) {
            fail("PE32 fixup crosses an image region boundary");
        }
        std::memcpy(base_ + rva, &value, sizeof(T));
    }

    const Layout& layout_;
    std::byte* base_;
};

std::span<const std::byte> Fixups::directory(std::size_t index) const {
    const auto entry = layout_.optional.DataDirectory[index];
    if (!entry.VirtualAddress && !entry.Size) {
        return {};
    }
    if (!entry.VirtualAddress || !entry.Size) {
        fail("Incomplete PE32 data directory");
    }
    const auto tail = region_tail(entry.VirtualAddress);
    if (entry.Size > tail.size()) {
        fail("PE32 data directory extends outside its region");
    }
    return tail.first(entry.Size);
}

void Fixups::apply_relocations(std::uint32_t delta) const {
    const auto table = directory(IMAGE_DIRECTORY_ENTRY_BASERELOC);
    // Keep the relocation records immutable while targets in the image are being written.
    const std::vector<std::byte> records(table.begin(), table.end());
    for (std::size_t block_start = 0; block_start < records.size();) {
        const auto block = read<IMAGE_BASE_RELOCATION>(records, block_start);
        if (block_start % sizeof(DWORD) != 0 || block.VirtualAddress % pe_page_size != 0 ||
            block.SizeOfBlock < sizeof(block) || block.SizeOfBlock % sizeof(WORD) != 0 ||
            block.SizeOfBlock > records.size() - block_start) {
            fail("Invalid PE32 base relocation block");
        }
        const auto end = block_start + block.SizeOfBlock;
        for (auto cursor = block_start + sizeof(block); cursor < end; cursor += sizeof(WORD)) {
            const auto entry = read<WORD>(records, cursor);
            const auto rva = std::uint64_t{block.VirtualAddress} + (entry & 0x0fff);
            switch (entry >> 12) {
            case IMAGE_REL_BASED_ABSOLUTE:
                break;
            case IMAGE_REL_BASED_HIGHLOW:
                store_at(rva, load_at<std::uint32_t>(rva) + delta);
                break;
            case IMAGE_REL_BASED_HIGH:
                store_at(rva, static_cast<WORD>(load_at<WORD>(rva) + (delta >> 16)));
                break;
            case IMAGE_REL_BASED_LOW:
                store_at(rva, static_cast<WORD>(load_at<WORD>(rva) + delta));
                break;
            case IMAGE_REL_BASED_HIGHADJ: {
                cursor += sizeof(WORD);
                if (cursor >= end) {
                    fail("Missing PE32 HIGHADJ relocation addend");
                }
                // HIGHADJ combines the signed addend and rounds before taking the high half.
                const auto low = std::bit_cast<std::int16_t>(read<WORD>(records, cursor));
                const auto adjusted = (std::uint32_t{load_at<WORD>(rva)} << 16) +
                                      static_cast<std::uint32_t>(low) + delta + 0x8000u;
                store_at(rva, static_cast<WORD>(adjusted >> 16));
                break;
            }
            default:
                fail("Unsupported PE32 base relocation type");
            }
        }
        block_start = end;
    }
}

std::string_view Fixups::string_at(std::uint64_t rva) const {
    const auto bytes = region_tail(rva);
    const auto* start = reinterpret_cast<const char*>(bytes.data());
    const auto* end = static_cast<const char*>(std::memchr(start, '\0', bytes.size()));
    if (!end || end == start) {
        fail("Missing or unterminated PE32 symbol name");
    }
    return {start, static_cast<std::size_t>(end - start)};
}

bool module_matches(std::string_view left, std::string_view right) {
    const auto lower = [](char character) {
        return character >= 'A' && character <= 'Z' ? character - 'A' + 'a' : character;
    };
    return std::ranges::equal(left, right, [&](char a, char b) { return lower(a) == lower(b); });
}

std::optional<std::uint32_t> resolve_thunk(std::span<const Pe32ImportThunk> thunks, std::string_view module,
                            Pe32ImportSymbol symbol) {
    const auto matches = [&](const Pe32ImportThunk& thunk) {
        return module_matches(module, thunk.module) && thunk.symbol == symbol;
    };
    const auto thunk = std::ranges::find_if(thunks, matches);
    if (thunk == thunks.end() || thunk->guest_address == 0) {
        return std::nullopt;
    }
    if (std::find_if(thunk + 1, thunks.end(), matches) != thunks.end()) {
        fail("Ambiguous PE32 import thunk");
    }
    return thunk->guest_address;
}

std::string import_symbol_name(Pe32ImportSymbol symbol) {
    if (const auto name = std::get_if<std::string_view>(&symbol)) {
        return std::string(*name);
    }
    return "#" + std::to_string(std::get<std::uint16_t>(symbol));
}

void Fixups::bind_imports(std::span<const Pe32ImportThunk> thunks, Pe32MissingImports missing,
                          std::vector<Pe32UnimplementedImport>& unresolved) const {
    if (!directory(IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT).empty()) {
        fail("PE32 delay imports are unsupported");
    }
    const auto table = directory(IMAGE_DIRECTORY_ENTRY_IMPORT);
    if (table.empty()) {
        return;
    }

    constexpr std::uint32_t trap_start = 0xf3000000;
    constexpr std::uint32_t trap_end = 0xf4000000;
    constexpr std::uint32_t trap_stride = 16;
    auto next_trap = trap_start;
    const auto base = reinterpret_cast<std::uintptr_t>(base_);
    const auto end = base + layout_.optional.SizeOfImage;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> patches;
    for (std::size_t offset = 0; offset + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= table.size();
         offset += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        const auto descriptor = read<IMAGE_IMPORT_DESCRIPTOR>(table, offset);
        if (!descriptor.OriginalFirstThunk && !descriptor.TimeDateStamp && !descriptor.ForwarderChain &&
            !descriptor.Name && !descriptor.FirstThunk) {
            for (const auto& [rva, address] : patches) {
                store_at(rva, address);
            }
            return;
        }
        if (!descriptor.Name || !descriptor.FirstThunk) {
            fail("Incomplete PE32 import descriptor");
        }
        if (!descriptor.OriginalFirstThunk && descriptor.TimeDateStamp) {
            fail("PE32 bound imports require an original lookup table");
        }
        const auto module = string_at(descriptor.Name);
        const auto lookup_rva = descriptor.OriginalFirstThunk ? descriptor.OriginalFirstThunk : descriptor.FirstThunk;
        const auto lookup = region_tail(lookup_rva);
        const auto iat = region_tail(descriptor.FirstThunk);
        const auto slot_count = std::min(lookup.size(), iat.size()) / sizeof(std::uint32_t);

        std::size_t slot = 0;
        for (; slot < slot_count; ++slot) {
            const auto slot_offset = slot * sizeof(std::uint32_t);
            const auto value = read<std::uint32_t>(lookup, slot_offset);
            if (!value) {
                break;
            }
            Pe32ImportSymbol symbol;
            if (value & IMAGE_ORDINAL_FLAG32) {
                if (value & 0x7fff0000u) {
                    fail("Invalid PE32 import ordinal");
                }
                symbol = static_cast<std::uint16_t>(value);
            } else {
                load_at<WORD>(value);
                symbol = string_at(std::uint64_t{value} + sizeof(WORD));
            }
            auto address = resolve_thunk(thunks, module, symbol);
            if (!address) {
                auto name = import_symbol_name(symbol);
                if (missing == Pe32MissingImports::reject) {
                    throw std::runtime_error("Unresolved PE32 import " + std::string(module) + "!" + name);
                }
                while (next_trap < trap_end &&
                       ((next_trap >= base && next_trap < end) ||
                        std::ranges::find(thunks, next_trap, &Pe32ImportThunk::guest_address) != thunks.end())) {
                    next_trap += trap_stride;
                }
                if (next_trap == trap_end) {
                    fail("No guest tokens remain for unresolved PE32 imports");
                }
                address = next_trap;
                unresolved.push_back(Pe32UnimplementedImport{next_trap, std::string(module), std::move(name)});
                next_trap += trap_stride;
            }
            patches.emplace_back(std::uint64_t{descriptor.FirstThunk} + slot_offset, *address);
        }
        if (slot == slot_count) {
            fail("Unterminated PE32 import lookup table");
        }
    }
    fail("Unterminated PE32 import descriptor table");
}

std::vector<Pe32Export> Fixups::read_exports() const {
    const auto table = directory(IMAGE_DIRECTORY_ENTRY_EXPORT);
    if (table.empty()) {
        return {};
    }
    const auto header = read<IMAGE_EXPORT_DIRECTORY>(table, 0);
    constexpr std::uint32_t ordinal_limit = 0x10000;
    if (header.NumberOfFunctions > ordinal_limit || header.Base > ordinal_limit - header.NumberOfFunctions ||
        header.NumberOfNames > ordinal_limit) {
        fail("Invalid PE32 export directory");
    }
    const auto base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(base_));
    const auto table_rva = layout_.optional.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
    const auto word = [this](std::uint32_t array, std::uint32_t index, auto type) {
        return load_at<decltype(type)>(std::uint64_t{array} + std::uint64_t{index} * sizeof(type));
    };
    const auto make_export = [&](std::uint32_t index, std::string_view name) {
        const auto rva = word(header.AddressOfFunctions, index, std::uint32_t{});
        Pe32Export entry{std::string(name), static_cast<std::uint16_t>(header.Base + index), base + rva, {}};
        // An address inside the export directory is a forwarder string.
        if (rva >= table_rva && rva - table_rva < table.size()) {
            entry.forwarder = string_at(rva);
            entry.guest_address = 0;
        } else if (rva) {
            static_cast<void>(region_tail(rva));
        } else {
            entry.guest_address = 0;
        }
        return entry;
    };
    std::vector<Pe32Export> exports;
    std::vector<bool> named(header.NumberOfFunctions);
    for (std::uint32_t slot = 0; slot < header.NumberOfNames; ++slot) {
        const auto index = word(header.AddressOfNameOrdinals, slot, std::uint16_t{});
        if (index >= header.NumberOfFunctions) {
            fail("PE32 export name has an invalid ordinal");
        }
        named[index] = true;
        exports.push_back(make_export(index, string_at(word(header.AddressOfNames, slot, std::uint32_t{}))));
    }
    for (std::uint32_t index = 0; index < header.NumberOfFunctions; ++index) {
        if (!named[index] && word(header.AddressOfFunctions, index, std::uint32_t{})) {
            exports.push_back(make_export(index, {}));
        }
    }
    return exports;
}

} // namespace

Pe32Image::Pe32Image(Mapping memory, std::uint32_t size, std::uint32_t entry_rva, bool is_dll,
                     ResourceDirectory resources, std::vector<Pe32UnimplementedImport> unimplemented_imports) noexcept
    : memory_(std::move(memory)), size_(size), entry_rva_(entry_rva), is_dll_(is_dll),
      resources_(resources), unimplemented_imports_(std::move(unimplemented_imports)) {}

void Pe32Image::FreeMapping::operator()(std::byte* memory) const noexcept {
    VirtualFree(memory, 0, MEM_RELEASE);
}

std::uint32_t Pe32Image::base() const noexcept {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(data()));
}

Pe32Image Pe32Image::load(std::span<const std::byte> file, std::span<const Pe32ImportThunk> thunks,
                          Pe32MissingImports missing) {
    return load_image(file, thunks, missing, nullptr);
}

Pe32Image Pe32Image::load_module(std::span<const std::byte> file, std::span<const Pe32ImportThunk> thunks,
                                 Pe32MissingImports missing, Pe32AddressWindow window) {
    return load_image(file, thunks, missing, &window);
}

Pe32Image Pe32Image::load_image(std::span<const std::byte> file, std::span<const Pe32ImportThunk> thunks,
                                Pe32MissingImports missing, const Pe32AddressWindow* window) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto layout = parse_layout(file, system);
    const auto& opt = layout.optional;
    if (window && !(layout.characteristics & IMAGE_FILE_DLL)) {
        fail("A guest module must be a PE32 DLL");
    }
    if (window && opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress) {
        fail("PE32 static thread-local storage is unsupported in a guest module");
    }
    Mapping memory(reserve_image(layout, system, window));
    auto* base = memory.get();
    copy_region(base, opt.SizeOfHeaders, file.first(opt.SizeOfHeaders));
    for (const auto& section : layout.sections) {
        const auto& header = section.header;
        const auto raw = header.SizeOfRawData ? file.subspan(header.PointerToRawData, header.SizeOfRawData)
                                              : std::span<const std::byte>{};
        copy_region(base + header.VirtualAddress, section.size, raw);
    }

    const Fixups fixups(layout, base);
    const auto delta = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(base)) - opt.ImageBase;
    if (delta != 0) {
        fixups.apply_relocations(delta);
    }
    std::vector<Pe32UnimplementedImport> unresolved;
    fixups.bind_imports(thunks, missing, unresolved);
    auto exports = window ? fixups.read_exports() : std::vector<Pe32Export>{};

    protect_region(base, opt.SizeOfHeaders, PAGE_READONLY);
    for (const auto& section : layout.sections) {
        protect_region(base + section.header.VirtualAddress, section.size, section.protection);
    }
    const auto resources = opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE];
    Pe32Image image(std::move(memory), opt.SizeOfImage, opt.AddressOfEntryPoint,
                    (layout.characteristics & IMAGE_FILE_DLL) != 0,
                    {resources.VirtualAddress, resources.Size}, std::move(unresolved));
    image.preferred_base_ = opt.ImageBase;
    image.exports_ = std::move(exports);
    return image;
}

} // namespace pirates
