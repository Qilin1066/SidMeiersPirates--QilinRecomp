// The loader (load.hpp). Runtime code: no std::format.
#include "load.hpp"

#include <cstring>
#include <utility>
#include <vector>

#include "game_file.hpp"
#include "game_repairs.hpp"
#include "image.hpp"
#include "path.hpp"
#include "sha256.hpp"
#include "strf.hpp"

namespace qilin::host {

bool load_modules(rt::Context& c, std::span<const gen::BuildModule> wanted, const std::filesystem::path& program, std::string* error) {
    const auto fail = [&](std::string why) {
        *error = std::move(why);
        return false;
    };
    std::vector<Image> images;
    for (const gen::BuildModule& m : wanted) {
        std::filesystem::path path = program;
        if (&m != wanted.data()) {
            const auto found = find_in_folder(program.parent_path(), m.name);
            if (!found) return fail(found.error());
            path = *found;
        }
        const auto bytes = read_module_file(path);
        if (!bytes) return fail(bytes.error());
        if (const std::string hash = sha256_hex(*bytes); hash != m.sha256)
            return fail(strf("%s isn't the file this program was made from: its SHA-256 is %s, not %s", utf8_path(path).c_str(), hash.c_str(), m.sha256));
        auto image = Image::parse(*bytes, m.base);
        if (!image) return fail(utf8_path(path) + ": " + image.error());
        const uint32_t size = uint32_t(image->image().size());
        if (vm().reserve(m.base, size, 4, false) != m.base || !vm().commit(m.base, size, 4))
            return fail(strf("%s doesn't fit at %08X", m.name, unsigned(m.base)));
        std::memcpy(c.mem + m.base, image->image().data(), size);
        Module loaded;
        loaded.name = m.name;
        loaded.base = m.base;
        loaded.size = size;
        loaded.entry = image->entry;
        for (const Export& e : image->exports) {
            if (!e.address) return fail(strf("%s's export %s is another library's (%s), which the loader doesn't follow", m.name, e.name.c_str(), e.forward.c_str()));
            loaded.exports.push_back({e.name, e.ordinal, e.address});
        }
        for (const Section& s : image->sections) loaded.sections.push_back({s.name, s.va, s.end(), s.code, s.writable()});
        add_module(std::move(loaded));
        images.push_back(std::move(*image));
    }
    // Every module in place: what each takes from the others and from Windows.
    size_t imports = 0, missing = 0;
    std::string names;
    for (const Image& image : images)
        for (const Import& i : image.imports) {
            if (!import_address(i.module, i.name)) ++missing, names += (names.empty() ? "" : ", ") + i.module + " " + i.name;
            st32(c, i.slot, import_slot(i.module, i.name));
            ++imports;
        }
    std::printf("qilin_run: %zu modules, %zu imports\n", images.size(), imports);
    if (missing) std::printf("qilin_run: %zu imports aren't there, and a call to one stops the game: %s\n", missing, names.c_str());
    settle_spelling(c);  // (before the sentences can't be written to)
    for (const Image& image : images)
        for (const Section& s : image.sections)
            if (!s.writable() && s.vsize && !protect_guest_pages(s.va, s.vsize, error)) return fail("can't protect " + s.name + ": " + *error);
    return true;
}

bool start_libraries(rt::Context& c, std::string* error) {
    for (size_t k = 1; k < modules().size(); ++k) {
        const Module& m = modules()[k];
        if (m.entry && !call_guest(c, m.entry, {m.base, 1, 0})) {
            *error = m.name + " refused to start";
            return false;
        }
    }
    return true;
}

}  // namespace qilin::host
