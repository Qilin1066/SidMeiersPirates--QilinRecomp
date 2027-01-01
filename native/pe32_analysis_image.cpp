#include "pe32_analysis_image.hpp"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace pirates {
namespace {

using Bytes = std::span<const std::byte>;

[[noreturn]] void bad_pe(const char* message) {
    throw std::runtime_error(message);
}

Bytes checked_slice(Bytes bytes, std::uint64_t offset, std::uint64_t size) {
    if (offset > bytes.size() || size > bytes.size() - offset) {
        bad_pe("Truncated PE32 file or table");
    }
    return bytes.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
}

template<class T>
T read(Bytes bytes, std::uint64_t offset = 0) {
    T value{};
    const auto source = checked_slice(bytes, offset, sizeof(value));
    std::memcpy(&value, source.data(), sizeof(value));
    return value;
}

std::string read_name(const Pe32AnalysisImage& image, std::uint32_t rva) {
    const auto bytes = image.bytes_at(rva);
    const auto end = std::ranges::find(bytes, std::byte{0});
    if (!rva || bytes.empty() || end == bytes.end() || end == bytes.begin()) {
        bad_pe("Invalid PE32 import or export name");
    }
    return std::string(reinterpret_cast<const char*>(bytes.data()),
                       static_cast<std::size_t>(end - bytes.begin()));
}

Bytes directory_bytes(const Pe32AnalysisImage& image, const IMAGE_DATA_DIRECTORY& directory) {
    if (!directory.VirtualAddress && !directory.Size) {
        return {};
    }
    if (!directory.VirtualAddress || !directory.Size) {
        bad_pe("Incomplete PE32 data directory");
    }
    return checked_slice(image.bytes_at(directory.VirtualAddress), 0, directory.Size);
}

template<class T>
Bytes read_table(const Pe32AnalysisImage& image, std::uint32_t rva, std::uint32_t count) {
    if (count && !rva) {
        bad_pe("Missing PE32 table RVA");
    }
    return checked_slice(image.bytes_at(rva), 0, std::uint64_t{count} * sizeof(T));
}

void read_exports(Pe32AnalysisImage& image, const IMAGE_DATA_DIRECTORY& directory) {
    const auto table = directory_bytes(image, directory);
    if (table.empty()) {
        return;
    }

    const auto info = read<IMAGE_EXPORT_DIRECTORY>(table);
    const auto addresses = read_table<DWORD>(image, info.AddressOfFunctions, info.NumberOfFunctions);
    const auto names = read_table<DWORD>(image, info.AddressOfNames, info.NumberOfNames);
    const auto ordinals = read_table<WORD>(image, info.AddressOfNameOrdinals, info.NumberOfNames);
    std::vector<bool> named(info.NumberOfFunctions);
    const auto export_end = std::uint64_t{directory.VirtualAddress} + directory.Size;
    const auto is_local = [&](std::uint32_t rva) {
        return rva && (rva < directory.VirtualAddress || rva >= export_end);
    };
    for (std::uint64_t i = 0; i < info.NumberOfNames; ++i) {
        const auto index = read<WORD>(ordinals, i * sizeof(WORD));
        if (index >= info.NumberOfFunctions) {
            bad_pe("PE32 export ordinal is outside the address table");
        }
        const auto rva = read<DWORD>(addresses, std::uint64_t{index} * sizeof(DWORD));
        const auto name_rva = read<DWORD>(names, i * sizeof(DWORD));
        if (is_local(rva)) {
            image.exports.push_back({rva, read_name(image, name_rva)});
        }
        named[index] = true;
    }
    for (std::uint64_t i = 0; i < info.NumberOfFunctions; ++i) {
        const auto rva = read<DWORD>(addresses, i * sizeof(DWORD));
        if (!named[static_cast<std::size_t>(i)] && is_local(rva)) {
            auto name = std::to_string(std::uint64_t{info.Base} + i);
            name.insert(name.begin(), '#');
            image.exports.push_back({rva, std::move(name)});
        }
    }
}

void read_imports(Pe32AnalysisImage& image, const IMAGE_DATA_DIRECTORY& directory, std::uint32_t image_size) {
    const auto table = directory_bytes(image, directory);
    if (table.empty()) {
        return;
    }

    for (std::size_t offset = 0; offset < table.size(); offset += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        const auto info = read<IMAGE_IMPORT_DESCRIPTOR>(table, offset);
        if (!info.OriginalFirstThunk && !info.TimeDateStamp && !info.ForwarderChain &&
            !info.Name && !info.FirstThunk) {
            return;
        }
        if (!info.Name || !info.FirstThunk || (!info.OriginalFirstThunk && info.TimeDateStamp)) {
            bad_pe("Incomplete or bound PE32 import descriptor without a lookup table");
        }

        const auto module = read_name(image, info.Name);
        const auto lookup = image.bytes_at(info.OriginalFirstThunk ? info.OriginalFirstThunk : info.FirstThunk);
        bool terminated = false;
        for (std::size_t slot = 0; slot + sizeof(DWORD) <= lookup.size(); slot += sizeof(DWORD)) {
            const auto value = read<DWORD>(lookup, slot);
            const auto iat_rva = std::uint64_t{info.FirstThunk} + slot;
            if (iat_rva + sizeof(DWORD) > image_size) {
                bad_pe("PE32 import address is outside the image");
            }
            if (!value) {
                terminated = true;
                break;
            }
            std::string symbol;
            std::optional<std::uint16_t> ordinal;
            if (value & IMAGE_ORDINAL_FLAG32) {
                if (value & 0x7fff0000u) {
                    bad_pe("Invalid PE32 import ordinal");
                }
                ordinal = static_cast<std::uint16_t>(IMAGE_ORDINAL32(value));
                symbol = std::to_string(*ordinal);
                symbol.insert(symbol.begin(), '#');
            } else {
                // Skip the 16-bit hint at the start of IMAGE_IMPORT_BY_NAME.
                symbol = read_name(image, value + sizeof(WORD));
            }
            image.imports.push_back({static_cast<std::uint32_t>(iat_rva), module, std::move(symbol), ordinal});
        }
        if (!terminated) {
            bad_pe("Unterminated PE32 import lookup table");
        }
    }
    bad_pe("Unterminated PE32 import descriptor table");
}

void read_static_tls(Pe32AnalysisImage& image, const IMAGE_DATA_DIRECTORY& directory) {
    const auto bytes = directory_bytes(image, directory);
    if (bytes.empty()) {
        return;
    }

    const auto info = read<IMAGE_TLS_DIRECTORY32>(bytes);
    const auto to_rva = [&](std::uint32_t address, bool image_end_allowed = false) {
        if (!address || address < image.image_base || address - image.image_base > image.image_size ||
            (!image_end_allowed && address - image.image_base == image.image_size)) {
            bad_pe("PE32 TLS address is outside the image");
        }
        return address - image.image_base;
    };
    const auto containing = [&](std::uint32_t rva, std::uint32_t size) {
        return std::ranges::find_if(image.sections, [&](const Pe32AnalysisSection& section) {
            return rva >= section.rva && std::uint64_t{rva - section.rva} + size <= section.virtual_size;
        });
    };

    const auto index_rva = to_rva(info.AddressOfIndex);
    const auto index_section = containing(index_rva, sizeof(std::uint32_t));
    if (index_section == image.sections.end() || !index_section->writable) {
        bad_pe("PE32 TLS index is outside writable mapped data");
    }

    const auto alignment_code = (info.Characteristics & IMAGE_SCN_ALIGN_MASK) >> 20;
    if (alignment_code > 14) {
        bad_pe("Invalid PE32 TLS alignment");
    }
    const auto alignment = alignment_code ? (std::uint32_t{1} << (alignment_code - 1)) : std::uint32_t{4};
    Pe32AnalysisTls tls{index_rva, 0, 0, info.SizeOfZeroFill, alignment, {}};

    if (info.StartAddressOfRawData || info.EndAddressOfRawData) {
        tls.initial_rva = to_rva(info.StartAddressOfRawData, true);
        const auto end = to_rva(info.EndAddressOfRawData, true);
        if (end < tls.initial_rva) {
            bad_pe("Reversed PE32 TLS template bounds");
        }
        tls.initial_size = end - tls.initial_rva;
        if (tls.initial_size) {
            const auto source_section = containing(tls.initial_rva, tls.initial_size);
            if (source_section == image.sections.end() || source_section->executable ||
                image.bytes_at(tls.initial_rva).size() < tls.initial_size) {
                bad_pe("PE32 TLS template is outside file-backed non-executable data");
            }
        }
    }
    if (std::uint64_t{tls.initial_size} + tls.zero_fill > std::numeric_limits<std::uint32_t>::max()) {
        bad_pe("PE32 TLS block exceeds the guest address space");
    }

    if (info.AddressOfCallBacks) {
        const auto callbacks = image.bytes_at(to_rva(info.AddressOfCallBacks));
        bool terminated = false;
        for (std::size_t offset = 0; offset + sizeof(std::uint32_t) <= callbacks.size();
             offset += sizeof(std::uint32_t)) {
            const auto address = read<std::uint32_t>(callbacks, offset);
            if (!address) {
                terminated = true;
                break;
            }
            const auto callback_rva = to_rva(address);
            const auto code_section = containing(callback_rva, 1);
            if (code_section == image.sections.end() || !code_section->executable ||
                image.bytes_at(callback_rva).empty()) {
                bad_pe("PE32 TLS callback is outside file-backed executable code");
            }
            tls.callbacks.push_back(callback_rva);
        }
        if (!terminated) {
            bad_pe("Unterminated PE32 TLS callback array");
        }
    }
    image.static_tls = std::move(tls);
}

} // namespace

Pe32AnalysisImage::Pe32AnalysisImage(std::span<const std::byte> file) {
    const auto dos = read<IMAGE_DOS_HEADER>(file);
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < static_cast<LONG>(sizeof(dos))) {
        bad_pe("Invalid PE32 DOS header");
    }
    const auto nt = static_cast<std::uint64_t>(dos.e_lfanew);
    if (read<DWORD>(file, nt) != IMAGE_NT_SIGNATURE) {
        bad_pe("Invalid PE32 signature");
    }
    const auto coff = read<IMAGE_FILE_HEADER>(file, nt + sizeof(DWORD));
    if (coff.Machine != IMAGE_FILE_MACHINE_I386 || !(coff.Characteristics & IMAGE_FILE_EXECUTABLE_IMAGE) ||
        !coff.NumberOfSections || coff.NumberOfSections > 96) {
        bad_pe("Expected an x86 PE32 image");
    }

    const auto optional_offset = nt + sizeof(DWORD) + sizeof(coff);
    const auto optional_bytes = checked_slice(file, optional_offset, coff.SizeOfOptionalHeader);
    constexpr auto directory_offset = offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
    IMAGE_OPTIONAL_HEADER32 opt{};
    const auto fixed_header = checked_slice(optional_bytes, 0, directory_offset);
    std::memcpy(&opt, fixed_header.data(), fixed_header.size());
    if (opt.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        opt.NumberOfRvaAndSizes > (optional_bytes.size() - directory_offset) / sizeof(IMAGE_DATA_DIRECTORY) ||
        !opt.SizeOfImage || std::uint64_t{opt.ImageBase} + opt.SizeOfImage > (std::uint64_t{1} << 32) ||
        opt.SizeOfHeaders > opt.SizeOfImage) {
        bad_pe("Invalid PE32 optional header");
    }
    const auto directory_count = std::min<std::size_t>(opt.NumberOfRvaAndSizes, IMAGE_NUMBEROF_DIRECTORY_ENTRIES);
    std::memcpy(opt.DataDirectory, optional_bytes.data() + directory_offset,
                directory_count * sizeof(IMAGE_DATA_DIRECTORY));

    const auto section_table_offset = optional_offset + coff.SizeOfOptionalHeader;
    headers_ = checked_slice(file, 0, opt.SizeOfHeaders);
    const auto section_table = checked_slice(headers_, section_table_offset,
                                            std::uint64_t{coff.NumberOfSections} * sizeof(IMAGE_SECTION_HEADER));

    image_base = opt.ImageBase;
    entry_rva = opt.AddressOfEntryPoint;
    image_size = opt.SizeOfImage;
    is_dll = (coff.Characteristics & IMAGE_FILE_DLL) != 0;
    sections.reserve(coff.NumberOfSections);
    for (std::uint64_t index = 0; index < coff.NumberOfSections; ++index) {
        const auto section = read<IMAGE_SECTION_HEADER>(section_table, index * sizeof(IMAGE_SECTION_HEADER));
        const auto virtual_size = section.Misc.VirtualSize ? section.Misc.VirtualSize : section.SizeOfRawData;
        if (!virtual_size) {
            continue;
        }
        if (std::uint64_t{section.VirtualAddress} + virtual_size > opt.SizeOfImage) {
            bad_pe("PE32 section extends outside the image");
        }

        const auto raw = section.SizeOfRawData ? checked_slice(file, section.PointerToRawData, section.SizeOfRawData)
                                               : Bytes{};
        const auto* name = reinterpret_cast<const char*>(section.Name);
        const auto* end = std::find(name, name + IMAGE_SIZEOF_SHORT_NAME, '\0');
        sections.push_back({std::string(name, end), section.VirtualAddress,
                            raw.first(std::min<std::size_t>(raw.size(), virtual_size)),
                            (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0, virtual_size,
                            (section.Characteristics & IMAGE_SCN_MEM_WRITE) != 0});
    }

    std::ranges::sort(sections, {}, &Pe32AnalysisSection::rva);
    std::uint64_t previous_end = headers_.size();
    for (const auto& section : sections) {
        if (section.rva < previous_end) {
            bad_pe("Overlapping PE32 sections");
        }
        previous_end = std::uint64_t{section.rva} + section.virtual_size;
    }

    read_exports(*this, opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT]);
    read_imports(*this, opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT], opt.SizeOfImage);
    const auto& resources = opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_RESOURCE];
    static_cast<void>(directory_bytes(*this, resources));
    resource_rva = resources.VirtualAddress;
    resource_size = resources.Size;
    read_static_tls(*this, opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS]);
}

std::span<const std::byte> Pe32AnalysisImage::bytes_at(std::uint32_t rva) const noexcept {
    if (rva < headers_.size()) {
        return headers_.subspan(rva);
    }
    const auto next = std::ranges::upper_bound(sections, rva, {}, &Pe32AnalysisSection::rva);
    if (next != sections.begin()) {
        const auto& section = *(next - 1);
        const auto offset = rva - section.rva;
        if (offset < section.bytes.size()) {
            return section.bytes.subspan(offset);
        }
    }
    return {};
}

} // namespace pirates
