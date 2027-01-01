// ole32, oleaut32, shell32, version and wtsapi32: what the game asks of them. It looks up DirectX's version through
// DxDiag, its own in its file, and the player's documents folder. What would reach out of the game (its web page, a
// shortcut on the desktop) isn't done, and the game is told so.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <random>

#include "clock.hpp"
#include "path.hpp"
#include "strf.hpp"
#include "win32_window.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

constexpr uint32_t kNoInterface = 0x80004002u, kFalse = 1, kInvalidArgument = 0x80070057u, kNotRegistered = 0x80040154u;

using Guid = std::array<uint32_t, 4>;
constexpr Guid kDxDiagProvider = {0xA65B8071u, 0x42133BFEu, 0x1D495B9Au, 0xA71C46A4u};
constexpr Guid kShellLink = {0x00021401u, 0x00000000u, 0x000000C0u, 0x46000000u};
constexpr Guid kUnknown = {0x00000000u, 0x00000000u, 0x000000C0u, 0x46000000u};
Guid guid_at(const rt::Context& c, uint32_t at) {
    return {ld32(c, at), ld32(c, at + 4), ld32(c, at + 8), ld32(c, at + 12)};
}
std::string name_of(const Guid& g) { return strf("{%08X-%08X-%08X-%08X}", g[0], g[1], g[2], g[3]); }

uint32_t g_initialized = 0;
void co_initialize(rt::Context& c) { ret(c, g_initialized++ ? kFalse : 0, 4); }
void co_uninitialize(rt::Context& c) {
    if (g_initialized) --g_initialized;
    ret(c, c.eax, 0);
}
void co_create_guid(rt::Context& c) {
    std::array<uint32_t, 4> words{};
    if (clock::is_virtual()) {
        static uint32_t count = 0;
        words = {uint32_t(clock::system_time()), ++count, 0x50495241u, 0x54455321u};
    } else {
        std::random_device device;
        for (uint32_t& w : words) w = device();
    }
    words[1] = (words[1] & 0x0FFFFFFFu) | 0x40000000u;
    words[2] = (words[2] & 0xFFFFFF3Fu) | 0x80u;
    for (uint32_t i = 0; i < 4; ++i) st32(c, arg(c, 0) + 4 * i, words[i]);
    ret(c, 0, 4);
}

// ------------------------------------------------------------ DxDiag: its one container here has DirectX's version
// (9.0c). An object is its table and its count.
uint32_t make_object(rt::Context& c, uint32_t table) {
    const uint32_t at = heap_alloc(16);
    if (!at) stop(c, "no room for a COM object");
    st32(c, at, table);
    st32(c, at + 4, 1);
    return at;
}
void query_interface(rt::Context& c) {
    // Every interface the game asks an object for is the one it has.
    const uint32_t self = arg(c, 0), out = arg(c, 2);
    const Guid wanted = guid_at(c, arg(c, 1));
    if (wanted != kUnknown) {
        st32(c, out, 0);
        return ret(c, kNoInterface, 12);
    }
    st32(c, self + 4, ld32(c, self + 4) + 1);
    st32(c, out, self);
    ret(c, 0, 12);
}
void add_ref(rt::Context& c) {
    const uint32_t self = arg(c, 0), count = ld32(c, self + 4) + 1;
    st32(c, self + 4, count);
    ret(c, count, 4);
}
void release(rt::Context& c) {
    const uint32_t self = arg(c, 0), count = ld32(c, self + 4) - 1;
    st32(c, self + 4, count);
    if (!count) heap_free(self);
    ret(c, count, 4);
}
void dxdiag_unimplemented(rt::Context& c) { stop(c, "a DxDiag method the game isn't known to use was called"); }

uint32_t make_bstr(std::u16string_view text, rt::Context& c) {
    const uint32_t at = heap_alloc(uint32_t(text.size() * 2 + 6));
    if (!at) stop(c, "no room for a string");
    st32(c, at, uint32_t(text.size() * 2));
    for (size_t i = 0; i < text.size(); ++i) st16(c, at + 4 + uint32_t(2 * i), text[i]);
    st16(c, at + 4 + uint32_t(2 * text.size()), 0);
    return at + 4;
}
void get_prop(rt::Context& c) {
    const std::u16string name = guest_wide(c, arg(c, 1));
    const uint32_t out = arg(c, 2);
    uint16_t type = 19;  // VT_UI4
    uint32_t value = 0;
    if (name == u"dwDirectXVersionMajor") value = 9;
    else if (name == u"dwDirectXVersionMinor") value = 0;
    else if (name == u"szDirectXVersionLetter") type = 8, value = make_bstr(u"c", c);  // VT_BSTR
    else return ret(c, kInvalidArgument, 12);
    st16(c, out, type);
    st32(c, out + 8, value);
    ret(c, 0, 12);
}
uint32_t container_table(rt::Context& c) {
    static uint32_t at = 0;
    static constexpr NativeMethod one[] = {{"IDxDiagContainer::QueryInterface", query_interface},
                                           {"IDxDiagContainer::AddRef", add_ref},
                                           {"IDxDiagContainer::Release", release},
                                           {"IDxDiagContainer::GetNumberOfChildContainers", dxdiag_unimplemented},
                                           {"IDxDiagContainer::EnumChildContainerNames", dxdiag_unimplemented},
                                           {"IDxDiagContainer::GetChildContainer",
                                            [](rt::Context& x) {
                                                const std::u16string name = guest_wide(x, arg(x, 1));
                                                if (name != u"DxDiag_SystemInfo") return ret(x, kInvalidArgument, 12);
                                                st32(x, arg(x, 2), make_object(x, ld32(x, arg(x, 0))));
                                                ret(x, 0, 12);
                                            }},
                                           {"IDxDiagContainer::GetNumberOfProps", dxdiag_unimplemented},
                                           {"IDxDiagContainer::EnumPropNames", dxdiag_unimplemented},
                                           {"IDxDiagContainer::GetProp", get_prop}};
    if (!at) at = native_vtable(c, one, std::size(one));
    return at;
}
uint32_t provider_table(rt::Context& c) {
    static uint32_t at = 0;
    static constexpr NativeMethod one[] = {{"IDxDiagProvider::QueryInterface", query_interface},
                                           {"IDxDiagProvider::AddRef", add_ref},
                                           {"IDxDiagProvider::Release", release},
                                           {"IDxDiagProvider::Initialize", [](rt::Context& x) { ret(x, 0, 8); }},
                                           {"IDxDiagProvider::GetRootContainer", [](rt::Context& x) {
                                                st32(x, arg(x, 1), make_object(x, container_table(x)));
                                                ret(x, 0, 8);
                                            }}};
    if (!at) at = native_vtable(c, one, std::size(one));
    return at;
}
// (class, outer, context, interface, object*)
void co_create_instance(rt::Context& c) {
    const Guid which = guid_at(c, arg(c, 0));
    const uint32_t out = arg(c, 4);
    st32(c, out, 0);
    if (which == kDxDiagProvider) {
        st32(c, out, make_object(c, provider_table(c)));
        return ret(c, 0, 20);
    }
    if (which != kShellLink) warn("CoCreateInstance: there is no class %s\n", name_of(which).c_str());
    ret(c, kNotRegistered, 20);  // a shortcut would be made on the player's desktop: none is
}

// ------------------------------------------------------------ oleaut32
void sys_string_len(rt::Context& c) {
    const uint32_t s = arg(c, 0);
    ret(c, s ? ld32(c, s - 4) / 2 : 0, 4);
}
void variant_init(rt::Context& c) {
    st16(c, arg(c, 0), 0);
    ret(c, c.eax, 4);
}
void variant_clear(rt::Context& c) {
    const uint32_t v = arg(c, 0), type = ld16(c, v);
    if (type == 8 && ld32(c, v + 8)) heap_free(ld32(c, v + 8) - 4);
    else if (type > 8 && type != 11 && !(type >= 16 && type <= 23))
        stop(c, strf("VariantClear of the type %u isn't implemented", type));
    st16(c, v, 0);
    ret(c, 0, 4);
}

// ------------------------------------------------------------ shell32
void shell_execute(rt::Context& c) {
    // A program (none: the registry names no browser) and its words, the game's web address.
    std::string what = arg(c, 2) ? guest_string(c, arg(c, 2)) : std::string();
    if (const std::string words = arg(c, 3) ? guest_string(c, arg(c, 3)) : std::string(); !words.empty())
        what += (what.empty() ? "" : " ") + words;
    what = utf8_of_ansi(what);
    const size_t at = what.find("http://");
    if (const auto open = window_hooks().open_page; open && at != std::string::npos && open(what.substr(at))) return ret(c, 33, 24);
    warn("the game would open %s; nothing outside it is opened\n", what.c_str());
    ret(c, 31, 24);  // SE_ERR_NOASSOC
}
void sh_change_notify(rt::Context& c) { ret(c, c.eax, 16); }  // the file types it speaks of are in the game's registry
void sh_get_special_folder_path(rt::Context& c) {
    const uint32_t out = arg(c, 1), folder = arg(c, 2) & 0xFF;
    if (folder == 5) put_text(c, out, documents_path());  // CSIDL_PERSONAL
    else stop(c, strf("SHGetSpecialFolderPathA of the folder %X isn't implemented", folder));
    ret(c, 1, 16);
}

// ------------------------------------------------------------ version: a file's VERSIONINFO resource, a tree of
// {bytes, value's length, whether it is text, name, value, children}, all in UTF-16
std::vector<uint8_t> version_resource(const std::filesystem::path& path) {
    std::vector<uint8_t> file;
    if (std::FILE* f = open_file(path, "rb")) {
        std::array<uint8_t, 65536> block{};
        for (size_t n; (n = std::fread(block.data(), 1, block.size(), f)) > 0;)
            file.insert(file.end(), block.data(), block.data() + n);
        std::fclose(f);
    }
    const auto u16 = [&](size_t at) { return at + 2 <= file.size() ? uint32_t(file[at] | file[at + 1] << 8) : 0u; };
    const auto u32 = [&](size_t at) { return u16(at) | u16(at + 2) << 16; };
    const size_t pe = u32(0x3C);
    if (u16(0) != 0x5A4D || u32(pe) != 0x4550) return {};
    const size_t optional = pe + 24, sections = optional + u16(pe + 20);
    const uint32_t count = u16(pe + 6), table = u32(optional + (u16(optional) == 0x20B ? 112 : 96) + 8 * 2);
    const auto place = [&](uint32_t rva) -> size_t {
        for (uint32_t i = 0; i < count; ++i) {
            const size_t s = sections + 40 * size_t(i);
            const uint32_t from = u32(s + 12), size = std::max(u32(s + 8), u32(s + 16));
            if (rva >= from && rva - from < size) return size_t(rva - from) + u32(s + 20);
        }
        return file.size();
    };
    if (!table) return {};
    const size_t root = place(table);
    // Three levels: the type (16), then the first name and the first language.
    size_t at = root;
    for (int level = 0; level < 3; ++level) {
        const uint32_t entries = u16(at + 12) + u16(at + 14);
        uint32_t next = 0;
        for (uint32_t i = 0; i < entries && !next; ++i) {
            const size_t e = at + 16 + 8 * size_t(i);
            if (level || u32(e) == 16) next = u32(e + 4);
        }
        if (!next || ((next >> 31) != 0) != (level < 2)) return {};
        at = root + (next & 0x7FFFFFFF);
    }
    const size_t from = place(u32(at)), size = u32(at + 4);
    if (from + size > file.size()) return {};
    return {file.begin() + std::ptrdiff_t(from), file.begin() + std::ptrdiff_t(from + size)};
}
// The text is given in the game's code page, in a second part as large as the first.
void get_file_version_info_size(rt::Context& c) {
    if (const uint32_t out = arg(c, 1)) st32(c, out, 0);
    const std::filesystem::path path = host_file(text_at(c, arg(c, 0)));
    const size_t size = path.empty() ? 0 : version_resource(path).size();
    if (!size) return fail(c, path.empty() ? kErrorFileNotFound : 1812, 8);  // ERROR_RESOURCE_DATA_NOT_FOUND
    ret(c, uint32_t(size * 2), 8);
}
void get_file_version_info(rt::Context& c) {
    const std::filesystem::path path = host_file(text_at(c, arg(c, 0)));
    const uint32_t room = arg(c, 2), out = arg(c, 3);
    const std::vector<uint8_t> data = path.empty() ? std::vector<uint8_t>() : version_resource(path);
    if (data.empty()) return fail(c, path.empty() ? kErrorFileNotFound : 1812, 16);
    const size_t n = std::min<size_t>(room, data.size());
    std::memset(range(c, out, room), 0, room);
    std::memcpy(range(c, out, room), data.data(), n);
    ret(c, 1, 16);
}
// (block, path, value*, length*)
void ver_query_value(rt::Context& c) {
    const uint32_t block = arg(c, 0);
    std::string_view path = text_at(c, arg(c, 1));
    const auto up = [](uint32_t v) { return (v + 3) & ~3u; };
    uint32_t node = 0;  // from the block's start
    const uint32_t whole = ld16(c, block);
    const auto value_at = [&](uint32_t n) {
        uint32_t at = n + 6;
        while (ld16(c, block + at)) at += 2;
        return up(at + 2);
    };
    while (!path.empty()) {
        if (path[0] == '\\') {
            path.remove_prefix(1);
            continue;
        }
        const std::string_view name = path.substr(0, path.find('\\'));
        path.remove_prefix(name.size());
        const uint32_t length = ld16(c, block + node + 2), text = ld16(c, block + node + 4);
        const uint32_t end = node + ld16(c, block + node);
        uint32_t child = up(value_at(node) + length * (text ? 2 : 1)), found = 0;
        while (child + 6 < end && child < whole && !found) {
            const uint32_t size = ld16(c, block + child);
            if (!size) break;
            std::string its;
            for (const char16_t w : guest_wide(c, block + child + 6)) its += char(ansi_of(w).value_or('?'));
            if (same_name(its, name)) found = child;
            child = up(child + size);
        }
        if (!found) {
            st32(c, arg(c, 3), 0);
            return fail(c, kErrorResourceNotFound - 1, 16);  // ERROR_RESOURCE_TYPE_NOT_FOUND
        }
        node = found;
    }
    const uint32_t length = ld16(c, block + node + 2), at = value_at(node);
    uint32_t value = block + at;
    if (ld16(c, block + node + 4)) {
        value = block + whole + at / 2;
        for (uint32_t i = 0; i < length; ++i) st8(c, value + i, ansi_of(ld16(c, block + at + 2 * i)).value_or('?'));
    }
    st32(c, arg(c, 2), value);
    if (arg(c, 3)) st32(c, arg(c, 3), length);
    ret(c, 1, 16);
}

// ------------------------------------------------------------ wtsapi32: the session is never locked, as far as
// the game hears
void wts_register(rt::Context& c) { ret(c, 1, 8); }
void wts_unregister(rt::Context& c) { ret(c, 1, 4); }

}  // namespace

void register_com() {
    static constexpr Import ole[] = {{"CoInitialize", co_initialize},
                                     {"CoUninitialize", co_uninitialize},
                                     {"CoCreateGuid", co_create_guid},
                                     {"CoCreateInstance", co_create_instance}};
    register_imports("ole32.dll", ole);
    register_import("oleaut32.dll", 7, sys_string_len);
    register_import("oleaut32.dll", 8, variant_init);
    register_import("oleaut32.dll", 9, variant_clear);
    static constexpr Import shell[] = {{"ShellExecuteA", shell_execute},
                                       {"SHChangeNotify", sh_change_notify},
                                       {"SHGetSpecialFolderPathA", sh_get_special_folder_path}};
    register_imports("shell32.dll", shell);
    static constexpr Import version[] = {{"GetFileVersionInfoSizeA", get_file_version_info_size},
                                         {"GetFileVersionInfoA", get_file_version_info},
                                         {"VerQueryValueA", ver_query_value}};
    register_imports("version.dll", version);
    static constexpr Import sessions[] = {{"WTSRegisterSessionNotification", wts_register},
                                          {"WTSUnRegisterSessionNotification", wts_unregister}};
    register_imports("wtsapi32.dll", sessions);
}

}  // namespace qilin::host::win
