#include "image.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

#include "strf.hpp"

static_assert(std::endian::native == std::endian::little,
              "qilin reads little-endian guest data with memcpy: big-endian hosts are not supported");

namespace qilin {
namespace {

constexpr uint32_t kMaxImage = 256u << 20;

// Internal: parse failures unwind to Image::parse, which turns them into an
// std::unexpected. Keeps the many bounds checks below to one line each.
struct ParseError {
    std::string what;
};
[[noreturn]] void bad(std::string what) { throw ParseError{std::move(what)}; }

struct Reader {
    std::span<const uint8_t> d;
    const char* of;  // "file" or "image", for the message
    void need(uint64_t o, uint64_t n) const {
        if (o + n > d.size()) bad(strf("read past the end of the %s at %#llx", of, static_cast<unsigned long long>(o)));
    }
    uint32_t u32(uint64_t o) const {
        need(o, 4);
        uint32_t v;
        std::memcpy(&v, d.data() + o, 4);
        return v;
    }
    uint16_t u16(uint64_t o) const {
        need(o, 2);
        uint16_t v;
        std::memcpy(&v, d.data() + o, 2);
        return v;
    }
    std::string str(uint64_t o) const {
        need(o, 1);
        const auto from = d.begin() + ptrdiff_t(o);
        const auto limit = from + ptrdiff_t(std::min<uint64_t>(4096, d.size() - o));
        const auto end = std::find(from, limit, uint8_t(0));
        if (end == limit) bad("unterminated string");
        return std::string(from, end);
    }
};

void read_resources(const Reader& m, uint32_t root, uint32_t base, std::vector<Resource>& out) {
    const auto name = [&](uint32_t id) {
        if (!(id & 0x80000000u)) return strf("#%u", unsigned(id));
        const uint64_t at = uint64_t(root) + (id & 0x7FFFFFFFu);
        const uint32_t n = m.u16(at);
        std::string s;
        for (uint32_t k = 0; k < n; ++k) {
            const uint16_t ch = m.u16(at + 2 + 2 * uint64_t(k));
            s += ch < 0x80 ? char(ch) : '?';
        }
        return s;
    };
    const auto entries = [&](uint64_t dir, auto&& each) {
        const uint32_t n = uint32_t(m.u16(dir + 12)) + m.u16(dir + 14);
        if (n > 4096) bad("implausible resource directory");
        for (uint32_t k = 0; k < n; ++k) each(m.u32(dir + 16 + 8 * uint64_t(k)), m.u32(dir + 20 + 8 * uint64_t(k)));
    };
    const auto sub = [&](uint32_t to) {
        if (!(to & 0x80000000u)) bad("resource directory of fewer than three levels");
        return uint64_t(root) + (to & 0x7FFFFFFFu);
    };
    entries(root, [&](uint32_t type, uint32_t types) {
        entries(sub(types), [&](uint32_t id, uint32_t languages) {
            entries(sub(languages), [&](uint32_t language, uint32_t leaf) {
                if (leaf & 0x80000000u) bad("resource directory of more than three levels");
                const uint32_t rva = m.u32(uint64_t(root) + leaf), size = m.u32(uint64_t(root) + leaf + 4);
                m.need(rva, size);
                if (out.size() > 65536) bad("implausibly many resources");
                out.push_back({name(type), name(id), language, base + rva, size});
            });
        });
    });
}

}  // namespace

std::expected<Image, std::string> Image::parse(std::span<const uint8_t> file, uint32_t at) try {
    Image x;
    const Reader f{file, "file"};
    if (file.size() < 0x40 || f.u16(0) != 0x5A4D) bad("not a Windows program (no MZ header)");
    const uint64_t pe = f.u32(0x3C);
    if (f.u32(pe) != 0x4550) bad("not a Windows program (no PE header)");
    if (f.u16(pe + 4) != 0x14C) bad("not a 32-bit x86 program");
    const uint32_t count = f.u16(pe + 6), optional = f.u16(pe + 20);
    x.timestamp = f.u32(pe + 8);
    x.characteristics = f.u16(pe + 22);
    const uint64_t o = pe + 24;
    if (optional < 96 || f.u16(o) != 0x10B) bad("not a PE32 image");
    const uint32_t entry = f.u32(o + 16);
    x.preferred_base = f.u32(o + 28);
    x.size_image = f.u32(o + 56);
    x.size_headers = f.u32(o + 60);
    x.subsystem = f.u16(o + 68);
    x.stack_reserve = f.u32(o + 72), x.stack_commit = f.u32(o + 76);
    x.heap_reserve = f.u32(o + 80), x.heap_commit = f.u32(o + 84);
    const uint32_t directories = std::min<uint32_t>(f.u32(o + 92), 16);
    if (optional < 96 + 8 * directories) bad("the optional header is too short for its directories");
    x.base = at ? at : x.preferred_base;
    if (x.base % 0x10000) bad("the image base isn't a multiple of 64 KB");
    if (!x.size_image || x.size_image > kMaxImage) bad("implausible image size");
    if (uint64_t(x.base) + x.size_image > 0x7FFF0000ull) bad("the image reaches past 2 GB");
    if (x.size_headers > file.size() || x.size_headers > x.size_image) bad("the headers are larger than the file or the image");

    x.image_.assign(x.size_image, 0);
    std::memcpy(x.image_.data(), file.data(), x.size_headers);
    if (!count || count > 96) bad("implausible section count");
    uint32_t previous = x.size_headers;
    for (uint32_t k = 0; k < count; ++k) {
        const uint64_t h = o + optional + 40 * uint64_t(k);
        f.need(h, 40);
        Section s;
        const char* n = reinterpret_cast<const char*>(file.data()) + h;
        s.name.assign(n, std::find(n, n + 8, '\0'));
        const uint32_t vsize = f.u32(h + 8), rva = f.u32(h + 12), rsize = f.u32(h + 16);
        s.raw = f.u32(h + 20);
        s.flags = f.u32(h + 36);
        s.vsize = vsize ? vsize : rsize;
        s.rsize = std::min(rsize, s.vsize);  // the file's is rounded up to its alignment
        if (rva < previous) bad("section " + s.name + " overlaps what is before it");
        if (uint64_t(rva) + s.vsize > x.size_image) bad("section " + s.name + " exceeds the image");
        if (uint64_t(s.raw) + s.rsize > file.size()) bad("section " + s.name + " extends past the end of the file");
        previous = rva + s.vsize;
        s.va = x.base + rva;
        s.code = s.executable() && s.rsize;
        if (s.rsize) std::memcpy(x.image_.data() + rva, file.data() + s.raw, s.rsize);
        x.sections.push_back(std::move(s));
    }
    for (size_t i = 0; i < x.sections.size(); ++i)
        if (x.sections[i].code) x.code_index_.push_back(uint16_t(i));  // in address order already

    const Reader m{x.image_, "image"};
    struct Directory {
        uint64_t rva = 0;
        uint32_t size = 0;
    };
    const auto directory = [&](uint32_t k) {
        Directory d;
        if (k < directories) d = {f.u32(o + 96 + 8 * uint64_t(k)), f.u32(o + 100 + 8 * uint64_t(k))};
        if (d.rva) m.need(d.rva, d.size);
        return d;
    };

    // Relocations first: everything below reads addresses at the new base.
    const uint32_t delta = x.base - x.preferred_base;
    if (const Directory d = directory(5); d.rva) {
        for (uint64_t b = d.rva, end = d.rva + d.size; b + 8 <= end;) {
            const uint32_t page = m.u32(b), size = m.u32(b + 4);
            if (size < 8 || size % 2 || b + size > end) bad("malformed relocation block");
            for (uint64_t e = b + 8; e < b + size; e += 2) {
                const uint16_t r = m.u16(e);
                if (r >> 12 == 0) continue;  // padding
                if (r >> 12 != 3) bad(strf("relocation of type %u, which x86 images don't have", unsigned(r >> 12)));
                const uint32_t rva = page + (r & 0xFFFu);
                const uint32_t v = m.u32(rva) + delta;
                std::memcpy(x.image_.data() + rva, &v, 4);
                x.relocations.push_back(x.base + rva);
            }
            b += size;
        }
        std::ranges::sort(x.relocations);
    } else if (delta) {
        bad("the image has no relocations: it can only be at its own base");
    }
    if (entry) {
        x.entry = x.base + entry;
        if (!x.code_section_at(x.entry)) bad("the entry point isn't in a code section");
    }
    const auto rva_of = [&](uint32_t va) {
        if (!x.mapped(va)) bad(strf("address %#x outside the image", unsigned(va)));
        return uint64_t(va - x.base);
    };

    if (const Directory d = directory(1); d.rva) {
        for (uint64_t e = d.rva;; e += 20) {
            const uint32_t names = m.u32(e), module = m.u32(e + 12), table = m.u32(e + 16);
            if (!module) break;
            const std::string dll = m.str(module);
            for (uint32_t k = 0;; ++k) {
                const uint32_t v = m.u32(uint64_t(names ? names : table) + 4 * uint64_t(k));
                if (!v) break;
                if (x.imports.size() > 16384) bad("implausibly many imports");
                x.imports.push_back({dll, v & 0x80000000u ? strf("#%u", unsigned(v & 0xFFFFu)) : m.str(uint64_t(v) + 2),
                                     x.base + table + 4 * k});
            }
        }
        std::ranges::sort(x.imports, {}, &Import::slot);
        if (!x.imports.empty()) x.iat_lo = x.imports.front().slot, x.iat_hi = x.imports.back().slot + 4;
    }

    if (const Directory d = directory(0); d.rva) {
        const uint32_t first = m.u32(d.rva + 16), functions = m.u32(d.rva + 20), names = m.u32(d.rva + 24);
        const uint64_t table = m.u32(d.rva + 28), name_table = m.u32(d.rva + 32), ordinals = m.u32(d.rva + 36);
        if (functions > 65536 || names > 65536) bad("implausible export table");
        const auto make = [&](uint32_t k) {
            Export e;
            e.ordinal = first + k;
            const uint32_t rva = m.u32(table + 4 * uint64_t(k));
            if (rva >= d.rva && rva - d.rva < d.size) e.forward = m.str(rva);
            else if (rva) e.address = x.base + rva;
            return e;
        };
        std::vector<bool> named(functions);
        for (uint32_t k = 0; k < names; ++k) {
            const uint32_t i = m.u16(ordinals + 2 * uint64_t(k));
            if (i >= functions) bad("export name for a function that isn't there");
            Export e = make(i);
            e.name = m.str(m.u32(name_table + 4 * uint64_t(k)));
            named[i] = true;
            x.exports.push_back(std::move(e));
        }
        for (uint32_t k = 0; k < functions; ++k) {
            if (named[k]) continue;
            Export e = make(k);
            if (e.address || !e.forward.empty()) x.exports.push_back(std::move(e));
        }
    }

    if (const Directory d = directory(2); d.rva) read_resources(m, uint32_t(d.rva), x.base, x.resources);

    if (const Directory d = directory(6); d.rva) {
        for (uint64_t e = d.rva; e + 28 <= d.rva + d.size; e += 28) {
            const uint64_t data = m.u32(e + 24);
            const uint32_t size = m.u32(e + 16);
            if (m.u32(e + 12) != 2 || size <= 24 || data + size > file.size()) continue;  // not CodeView, or cut off
            if (f.u32(data) == 0x53445352) x.debug_path = f.str(data + 24);       // RSDS
            else if (f.u32(data) == 0x3031424E) x.debug_path = f.str(data + 16);  // NB10
        }
    }

    if (const Directory d = directory(9); d.rva) {
        x.tls.directory = x.base + uint32_t(d.rva);
        x.tls.data_lo = m.u32(d.rva), x.tls.data_hi = m.u32(d.rva + 4);
        x.tls.index = m.u32(d.rva + 8);
        x.tls.zero_fill = m.u32(d.rva + 16);
        if (x.tls.data_hi < x.tls.data_lo) bad("malformed TLS directory");
        if (const uint32_t list = m.u32(d.rva + 12))
            for (uint64_t a = rva_of(list); const uint32_t fn = m.u32(a); a += 4) x.tls.callbacks.push_back(fn);
    }

    if (const Directory d = directory(10); d.rva) {
        const uint32_t size = m.u32(d.rva);
        if (size >= 0x40) x.security_cookie = m.u32(d.rva + 0x3C);
        if (size >= 0x48) {
            const uint32_t list = m.u32(d.rva + 0x40), n = m.u32(d.rva + 0x44);
            if (n > 65536) bad("implausible exception handler table");
            x.has_safe_handlers = list != 0;
            for (uint32_t k = 0; list && k < n; ++k) x.safe_handlers.push_back(x.base + m.u32(rva_of(list) + 4 * uint64_t(k)));
        }
    }
    return x;
} catch (const ParseError& e) {
    return std::unexpected(e.what);
}

uint8_t Image::u8(uint32_t va) const {
    if (!mapped(va, 1)) throw ImageError(strf("u8 read outside the image at %#x", unsigned(va)));
    return image_[va - base];
}

uint32_t Image::u32(uint32_t va) const {
    if (!mapped(va, 4)) throw ImageError(strf("u32 read outside the image at %#x", unsigned(va)));
    uint32_t v;
    std::memcpy(&v, image_.data() + (va - base), 4);
    return v;
}

const Section* Image::section_at(uint32_t va) const {
    for (auto& s : sections)
        if (s.contains(va)) return &s;
    return nullptr;
}

const Section* Image::code_section_at(uint32_t va) const {
    // Last code section starting at or below va (sections don't overlap).
    auto it = std::ranges::upper_bound(code_index_, va, {}, [&](uint16_t i) { return sections[i].va; });
    if (it == code_index_.begin()) return nullptr;
    const Section& s = sections[*std::prev(it)];
    return va < s.file_end() ? &s : nullptr;
}

const Import* Image::import_at(uint32_t slot) const {
    const auto it = std::ranges::lower_bound(imports, slot, {}, &Import::slot);
    return it != imports.end() && it->slot == slot ? &*it : nullptr;
}

}  // namespace qilin
