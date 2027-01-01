// The registry the game sees: its own, in the player's folder (registry.txt), never the host's. It starts empty, so
// what the game looks up of Windows' (Direct3D's switches, the browser) isn't there, and what it writes (the saved
// games' file type) stays in it.
//
// The file has one value a line, tabs between: key, name, type, and the data in hexadecimal. A key without values is
// a line of its own.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>

#include "path.hpp"
#include "platform/file_store.hpp"
#include "strf.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

struct NoCase {
    bool operator()(const std::string& a, const std::string& b) const {
        const size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i < n; ++i) {
            const uint8_t x = lower_ansi(uint8_t(a[i])), y = lower_ansi(uint8_t(b[i]));
            if (x != y) return x < y;
        }
        return a.size() < b.size();
    }
};
struct Value {
    uint32_t type = 0;
    std::vector<uint8_t> data;
};
using Key = std::map<std::string, Value, NoCase>;

std::map<std::string, Key, NoCase> g_keys;  // by the whole path, "HKEY_CURRENT_USER\\Software\\..."
std::map<uint32_t, std::string> g_open;
bool g_changed = false;

constexpr const char* kRoots[] = {"HKEY_CLASSES_ROOT", "HKEY_CURRENT_USER", "HKEY_LOCAL_MACHINE", "HKEY_USERS"};

std::optional<std::string> path_of(uint32_t handle) {
    if (handle >= 0x80000000u && handle < 0x80000004u) return kRoots[handle - 0x80000000u];
    const auto it = g_open.find(handle);
    return it == g_open.end() ? std::nullopt : std::optional(it->second);
}
// A key below an open one; its subkey's backslashes as Windows takes them (none at the end).
std::optional<std::string> path_below(const rt::Context& c, uint32_t handle, uint32_t name) {
    auto path = path_of(handle);
    if (!path || !name) return path;
    std::string_view rest = text_at(c, name);
    while (!rest.empty() && rest.back() == '\\') rest.remove_suffix(1);
    return rest.empty() ? path : *path + "\\" + std::string(rest);
}
bool exists(const std::string& path) {
    for (const char* root : kRoots)
        if (same_name(path, root)) return true;
    return g_keys.contains(path);
}
uint32_t open(std::string path) {
    // Away from files' and the scheduler's handles, which CloseHandle takes.
    static uint32_t next = 0x80001000u;
    next += 4;
    g_open[next] = std::move(path);
    return next;
}

std::string escaped(std::string_view s) {
    std::string out;
    for (const char ch : s) {
        if (uint8_t(ch) < 32 || ch == '%') out += strf("%%%02X", unsigned(uint8_t(ch)));
        else out += ch;
    }
    return out;
}
int digit(char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1; }
std::string unescaped(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && digit(s[i + 1]) >= 0 && digit(s[i + 2]) >= 0) {
            out += char(digit(s[i + 1]) * 16 + digit(s[i + 2]));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

void load() {
    std::FILE* f = open_file(config().user / "registry.txt", "rb");
    if (!f) return;
    std::string text;
    char block[4096];
    for (size_t n; (n = std::fread(block, 1, sizeof block, f)) > 0;) text.append(block, n);
    std::fclose(f);
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        std::string_view part[4];
        size_t parts = 0;
        while (parts < 4) {
            const size_t tab = parts < 3 ? line.find('\t') : std::string_view::npos;
            part[parts++] = line.substr(0, tab);
            if (tab == std::string_view::npos) break;
            line.remove_prefix(tab + 1);
        }
        if (part[0].empty()) continue;
        Key& key = g_keys[unescaped(part[0])];
        if (parts != 4) continue;
        Value v;
        for (const char ch : part[2])
            if (digit(ch) >= 0) v.type = v.type * 16 + uint32_t(digit(ch));
        for (size_t i = 0; i + 1 < part[3].size(); i += 2)
            v.data.push_back(uint8_t(digit(part[3][i]) * 16 + digit(part[3][i + 1])));
        key[unescaped(part[1])] = std::move(v);
    }
}

void open_key(rt::Context& c, uint32_t out, uint32_t arg_bytes) {
    const auto path = path_below(c, arg(c, 0), arg(c, 1));
    if (!path) return ret(c, kErrorInvalidHandle, arg_bytes);
    if (!exists(*path)) {
        if (out) st32(c, out, 0);
        return ret(c, kErrorFileNotFound, arg_bytes);
    }
    st32(c, out, open(*path));
    ret(c, 0, arg_bytes);
}
void reg_open_key(rt::Context& c) { open_key(c, arg(c, 2), 12); }
void reg_open_key_ex(rt::Context& c) { open_key(c, arg(c, 4), 20); }
void reg_create_key_ex(rt::Context& c) {
    const auto path = path_below(c, arg(c, 0), arg(c, 1));
    const uint32_t options = arg(c, 4), out = arg(c, 7), disposition = arg(c, 8);
    if (!path) return ret(c, kErrorInvalidHandle, 36);
    if (options & ~1u) stop(c, strf("RegCreateKeyExA with options %X isn't implemented", options));
    const bool there = exists(*path);
    if (!there) {
        // Every key above it too. The root itself is always there.
        for (size_t cut = path->find('\\'); cut != std::string::npos;) {
            cut = path->find('\\', cut + 1);
            g_keys[path->substr(0, cut)];
        }
        g_changed = true;
    }
    st32(c, out, open(*path));
    if (disposition) st32(c, disposition, there ? 2 : 1);
    ret(c, 0, 36);
}
void reg_close_key(rt::Context& c) {
    const uint32_t key = arg(c, 0);
    const bool root = key >= 0x80000000u && key < 0x80000004u;
    ret(c, root || g_open.erase(key) ? 0 : kErrorInvalidHandle, 4);
}
bool is_text(uint32_t type) { return type == 1 || type == 2 || type == 7; }  // REG_SZ, _EXPAND_SZ, _MULTI_SZ
// RegQueryValueExA(key, name, reserved, type*, data*, size*)
void reg_query_value_ex(rt::Context& c) {
    const auto path = path_of(arg(c, 0));
    const uint32_t name = arg(c, 1), type = arg(c, 3), data = arg(c, 4), size = arg(c, 5);
    if (!path) return ret(c, kErrorInvalidHandle, 24);
    if (data && !size) return ret(c, kErrorInvalidParameter, 24);
    const auto key = g_keys.find(*path);
    if (key == g_keys.end()) return ret(c, kErrorFileNotFound, 24);
    const auto it = key->second.find(name ? std::string(text_at(c, name)) : std::string());
    if (it == key->second.end()) return ret(c, kErrorFileNotFound, 24);
    const Value& v = it->second;
    const uint32_t room = size ? ld32(c, size) : 0, need = uint32_t(v.data.size());
    if (type) st32(c, type, v.type);
    if (size) st32(c, size, need);
    if (data && room < need) return ret(c, kErrorMoreData, 24);
    if (data && need) {
        std::memcpy(range(c, data, need), v.data.data(), need);
        if (is_text(v.type) && room > need && v.data.back()) st8(c, data + need, 0);
    }
    ret(c, 0, 24);
}
// RegSetValueExA(key, name, reserved, type, data, size)
void reg_set_value_ex(rt::Context& c) {
    const auto path = path_of(arg(c, 0));
    const uint32_t name = arg(c, 1), data = arg(c, 4), size = arg(c, 5);
    if (!path) return ret(c, kErrorInvalidHandle, 24);
    Value v{arg(c, 3), {}};
    if (size) v.data.assign(range(c, data, size), range(c, data, size) + size);
    g_keys[*path][name ? std::string(text_at(c, name)) : std::string()] = std::move(v);
    g_changed = true;
    ret(c, 0, 24);
}

}  // namespace

void finish_registry() {
    if (!g_changed) return;
    std::string text;
    for (const auto& [path, key] : g_keys) {
        if (key.empty()) text += escaped(path) + "\n";
        for (const auto& [name, v] : key) {
            text += escaped(path) + "\t" + escaped(name) + strf("\t%X\t", v.type);
            for (const uint8_t b : v.data) text += strf("%02X", unsigned(b));
            text += '\n';
        }
    }
    // Beside it, then in its place: a stop in the middle, or a power cut, leaves the old one.
    if (!platform::atomic_write(config().user / "registry.txt", text))
        return warn("the game's registry couldn't be written\n");
    g_changed = false;
}

void register_registry() {
    g_keys.clear();
    g_open.clear();
    g_changed = false;
    load();
    static constexpr Import imports[] = {
        {"RegOpenKeyA", reg_open_key},
        {"RegOpenKeyExA", reg_open_key_ex},
        {"RegCreateKeyExA", reg_create_key_ex},
        {"RegCloseKey", reg_close_key},
        {"RegQueryValueExA", reg_query_value_ex},
        {"RegSetValueExA", reg_set_value_ex},
    };
    register_imports("advapi32.dll", imports);
}

}  // namespace qilin::host::win
