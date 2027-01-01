// A Windows program or library (PE32, x86): its sections as they lie in
// memory at the base it is lifted for, its imports, exports, relocations,
// TLS directory, resources, security cookie and registered handlers.
//
// Everything in the file is checked before it is used: a malformed one is an
// error message, never a crash. Runtime code too (no std::format): the
// loader (host/load.cpp) puts the same image into guest memory.
#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace qilin {

// Thrown only for programming errors: reading outside the mapped image.
struct ImageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Section {
    std::string name;
    uint32_t flags = 0;  // IMAGE_SCN_*
    uint32_t va = 0;     // virtual address (not relative)
    uint32_t vsize = 0;  // virtual size (the tail past rsize is zero)
    uint32_t raw = 0;    // file offset
    uint32_t rsize = 0;  // bytes present in the file, at most vsize
    bool code = false;   // holds x86 code

    bool writable() const { return flags & 0x80000000u; }
    bool executable() const { return flags & 0x20000000u; }
    uint32_t end() const { return va + vsize; }
    uint32_t file_end() const { return va + rsize; }
    bool contains(uint32_t a) const { return a >= va && a < end(); }
};

struct Import {
    std::string module;  // as the file spells it: "KERNEL32.dll"
    std::string name;    // "CreateFileA", or "#8" for an ordinal
    uint32_t slot = 0;   // its address in the import address table
};

struct Export {
    std::string name;  // empty: by ordinal only
    uint32_t ordinal = 0;
    uint32_t address = 0;  // 0: forwarded
    std::string forward;   // "NTDLL.RtlAllocateHeap"
};

struct Resource {
    std::string type, name;  // "#16" for a number
    uint32_t language = 0;
    uint32_t address = 0, size = 0;
};

struct Tls {
    uint32_t directory = 0;  // 0: none
    uint32_t data_lo = 0, data_hi = 0, index = 0, zero_fill = 0;
    std::vector<uint32_t> callbacks;
};

class Image {
public:
    // Errors (unreadable file, malformed header, ...) come back as a message.
    // `base`: where to relocate it to; 0 for the file's own.
    static std::expected<Image, std::string> parse(std::span<const uint8_t> file, uint32_t base = 0);

    uint32_t base = 0, preferred_base = 0;
    uint32_t size_headers = 0, size_image = 0, timestamp = 0, characteristics = 0;
    uint32_t entry = 0;  // 0: none
    uint16_t subsystem = 0;
    uint32_t stack_reserve = 0, stack_commit = 0, heap_reserve = 0, heap_commit = 0;
    bool dll() const { return characteristics & 0x2000u; }

    std::vector<Section> sections;
    std::vector<Import> imports;      // by slot
    uint32_t iat_lo = 0, iat_hi = 0;  // the import address tables: the loader writes them
    std::vector<Export> exports;
    std::vector<uint32_t> relocations;  // addresses of 32-bit words that hold addresses
    std::vector<Resource> resources;
    Tls tls;
    uint32_t security_cookie = 0;         // the load configuration's; 0: none named
    std::vector<uint32_t> safe_handlers;  // the registered exception handlers (SafeSEH)
    bool has_safe_handlers = false;
    std::string debug_path;  // the .pdb's

    // Flat guest image: image()[va - base], zero past a section's file bytes.
    std::span<const uint8_t> image() const { return image_; }
    uint32_t image_end() const { return base + uint32_t(image_.size()); }
    bool mapped(uint32_t va, uint32_t n = 1) const { return va >= base && uint64_t(va) + n <= image_end(); }
    uint8_t u8(uint32_t va) const;
    uint32_t u32(uint32_t va) const;

    const Section* section_at(uint32_t va) const;
    // Code section containing va, using the file-backed extent (va .. va+rsize).
    // O(log n): this sits in the analysis passes' hottest loops.
    const Section* code_section_at(uint32_t va) const;
    const Import* import_at(uint32_t slot) const;

    std::string to_json() const;  // (image_json.cpp, the tools')

private:
    std::vector<uint8_t> image_;
    // Indices into `sections` of the code sections, sorted by address. Indices
    // (not pointers) so Image stays safely copyable.
    std::vector<uint16_t> code_index_;
};

}  // namespace qilin
