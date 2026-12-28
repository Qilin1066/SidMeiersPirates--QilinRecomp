#include "virtual_registry.hpp"
#include "x86_abi.hpp"

#include <windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using Json = nlohmann::json;
using Args = std::span<const std::uint32_t>;
using x86_abi::read32;
using x86_abi::write32;

struct RegistryError { DWORD code; };
[[noreturn]] void fail(DWORD code) { throw RegistryError{code}; }

struct Root {
    std::uint32_t handle;
    std::wstring_view path;
};

constexpr std::array roots{
    Root{0x80000000, L"HKEY_CLASSES_ROOT"},
    Root{0x80000001, L"HKEY_CURRENT_USER"},
    Root{0x80000002, L"HKEY_LOCAL_MACHINE"},
    Root{0x80000003, L"HKEY_USERS"},
    Root{0x80000005, L"HKEY_CURRENT_CONFIG"},
};

const Root* root_handle(std::uint32_t value) {
    const auto found = std::ranges::find(roots, value, &Root::handle);
    return found == roots.end() ? nullptr : &*found;
}

struct OrdinalLess {
    using is_transparent = void;

    bool operator()(std::wstring_view lhs, std::wstring_view rhs) const {
        if (lhs.empty() || rhs.empty()) {
            return lhs.empty() && !rhs.empty();
        }
        return CompareStringOrdinal(lhs.data(), static_cast<int>(lhs.size()),
                                    rhs.data(), static_cast<int>(rhs.size()), TRUE) == CSTR_LESS_THAN;
    }
};

std::wstring decode(std::string_view text, UINT code_page) {
    if (text.empty()) {
        return {};
    }
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        text.find('\0') != std::string_view::npos) {
        fail(ERROR_INVALID_NAME);
    }
    const auto bytes = static_cast<int>(text.size());
    const auto count = MultiByteToWideChar(code_page, MB_ERR_INVALID_CHARS, text.data(), bytes, nullptr, 0);
    if (!count) {
        fail(GetLastError());
    }
    std::wstring result(static_cast<std::size_t>(count), L'\0');
    if (!MultiByteToWideChar(code_page, MB_ERR_INVALID_CHARS, text.data(), bytes, result.data(), count)) {
        fail(GetLastError());
    }
    return result;
}

std::string encode(std::wstring_view text, UINT code_page = CP_UTF8) {
    if (text.empty()) {
        return {};
    }
    const auto chars = static_cast<int>(text.size());
    const DWORD flags = code_page == CP_UTF8 ? WC_ERR_INVALID_CHARS : 0;
    const auto size = WideCharToMultiByte(code_page, flags, text.data(), chars, nullptr, 0, nullptr, nullptr);
    if (!size) {
        fail(GetLastError());
    }
    std::string result(static_cast<std::size_t>(size), '\0');
    if (!WideCharToMultiByte(code_page, flags, text.data(), chars, result.data(), size, nullptr, nullptr)) {
        fail(GetLastError());
    }
    return result;
}

std::wstring guest_name(const X86Memory& memory, std::uint32_t address) {
    return address ? decode(memory.string(address), CP_ACP) : std::wstring{};
}

std::wstring join_key(std::wstring_view base, std::wstring_view subkey) {
    std::wstring result(base);
    for (std::size_t start = 0; start < subkey.size();) {
        const auto end = subkey.find(L'\\', start);
        const auto component = subkey.substr(start, end == std::wstring_view::npos ? end : end - start);
        if (!component.empty()) {
            if (!result.empty()) {
                result.push_back(L'\\');
            }
            result.append(component);
        }
        if (end == std::wstring_view::npos) {
            break;
        }
        start = end + 1;
    }
    return result;
}

struct Value {
    std::uint32_t type;
    std::vector<std::byte> data;
};

using Values = std::map<std::wstring, Value, OrdinalLess>;
using Keys = std::map<std::wstring, Values, OrdinalLess>;

std::uint32_t unsigned_field(const Json& value, std::uint32_t limit) {
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() > limit) {
        throw std::runtime_error("Virtual registry JSON contains a number outside its allowed range");
    }
    return value.get<std::uint32_t>();
}

void load_keys(Keys& keys, const std::filesystem::path& file) {
    if (file.empty() || !std::filesystem::exists(file)) {
        return;
    }

    std::ifstream source(file, std::ios::binary);
    if (!source) {
        throw std::runtime_error("Could not open the virtual registry JSON file");
    }
    const auto config = Json::parse(source);
    if (unsigned_field(config.at("version"), 1) != 1 || !config.at("keys").is_object()) {
        throw std::runtime_error("Unsupported virtual registry JSON format");
    }

    std::set<std::wstring, OrdinalLess> explicit_keys;
    for (const auto& [name, entries] : config.at("keys").items()) {
        const auto path = join_key({}, decode(name, CP_UTF8));
        const auto hive = std::wstring_view(path).substr(0, path.find(L'\\'));
        if (!keys.contains(hive) || !entries.is_object() || !explicit_keys.emplace(path).second) {
            throw std::runtime_error("Invalid or duplicate virtual registry key");
        }
        for (auto slash = path.find(L'\\'); slash != std::wstring::npos; slash = path.find(L'\\', slash + 1)) {
            keys.try_emplace(path.substr(0, slash));
        }
        auto& values = keys[path];
        for (const auto& [value_name, fields] : entries.items()) {
            const auto qualified_name = decode(value_name, CP_UTF8);
            const auto& bytes = fields.at("data");
            if (!bytes.is_array() || bytes.size() > std::numeric_limits<std::uint32_t>::max()) {
                throw std::runtime_error("Invalid virtual registry value data");
            }
            Value value{unsigned_field(fields.at("type"), std::numeric_limits<std::uint32_t>::max()), {}};
            value.data.reserve(bytes.size());
            for (const auto& byte : bytes) {
                value.data.push_back(static_cast<std::byte>(unsigned_field(byte, 255)));
            }
            if (!values.emplace(qualified_name, std::move(value)).second) {
                throw std::runtime_error("Duplicate virtual registry value name");
            }
        }
    }
}

class ConfigUpdate {
public:
    explicit ConfigUpdate(const std::filesystem::path& dest) {
        static std::atomic<unsigned> suffix{0};
        for (;;) {
            temp_ = dest;
            temp_ += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
                     std::to_wstring(suffix.fetch_add(1, std::memory_order_relaxed));
            handle_ = CreateFileW(temp_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) {
                return;
            }
            const auto error = GetLastError();
            if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) {
                fail(error);
            }
        }
    }

    ~ConfigUpdate() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        if (!temp_.empty()) {
            DeleteFileW(temp_.c_str());
        }
    }

    ConfigUpdate(const ConfigUpdate&) = delete;
    ConfigUpdate& operator=(const ConfigUpdate&) = delete;

    void replace(const std::filesystem::path& dest, std::string_view contents) {
        while (!contents.empty()) {
            const auto count = static_cast<DWORD>(std::min<std::size_t>(contents.size(), 1u << 20));
            DWORD written{};
            if (!WriteFile(handle_, contents.data(), count, &written, nullptr)) {
                fail(GetLastError());
            }
            if (!written) {
                fail(ERROR_WRITE_FAULT);
            }
            contents.remove_prefix(written);
        }
        if (!FlushFileBuffers(handle_)) {
            fail(GetLastError());
        }
        if (!CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE))) {
            fail(GetLastError());
        }
        if (!MoveFileExW(temp_.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            fail(GetLastError());
        }
        temp_.clear();
    }

private:
    std::filesystem::path temp_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

void store_keys(const std::filesystem::path& file, const Keys& keys) {
    auto encoded = Json::object();
    for (const auto& [key, values] : keys) {
        auto& entries = encoded[encode(key)] = Json::object();
        for (const auto& [name, value] : values) {
            auto bytes = Json::array();
            for (const auto byte : value.data) {
                bytes.push_back(std::to_integer<unsigned int>(byte));
            }
            entries[encode(name)] = Json{{"type", value.type}, {"data", std::move(bytes)}};
        }
    }
    Json config{{"version", 1}, {"keys", std::move(encoded)}};
    ConfigUpdate update(file);
    update.replace(file, config.dump(2) + '\n');
}

} // namespace

class VirtualRegistry::Impl {
public:
    explicit Impl(std::filesystem::path config_file) : config_file_(std::move(config_file)) {
        for (const auto& root : roots) {
            keys_.try_emplace(std::wstring(root.path));
        }
        try {
            load_keys(keys_, config_file_);
        } catch (const RegistryError& error) {
            throw std::system_error(static_cast<int>(error.code), std::system_category(),
                                    "Invalid virtual registry JSON encoding");
        }
    }

    std::uint32_t call(RegistryCall operation, Args args, const X86Memory& memory);

private:
    struct Handle {
        std::wstring path;
        std::uint32_t rights;
    };

    const Values& values_for(std::uint32_t token, std::uint32_t rights) const;
    Handle resolve(std::uint32_t token) const;
    std::uint32_t open(Args args, const X86Memory& memory);
    std::uint32_t query(Args args, const X86Memory& memory) const;
    std::uint32_t set(Args args, const X86Memory& memory);
    std::uint32_t enumerate(Args args, const X86Memory& memory) const;

    static constexpr auto supported_rights = KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_ENUMERATE_SUB_KEYS;

    std::filesystem::path config_file_;
    std::mutex mutex_;
    Keys keys_;
    std::unordered_map<std::uint32_t, Handle> handles_;
    std::uint32_t next_handle_ = 0xe3000000;
};

VirtualRegistry::Impl::Handle VirtualRegistry::Impl::resolve(std::uint32_t token) const {
    if (const auto* root = root_handle(token)) {
        return {std::wstring(root->path), supported_rights};
    }
    const auto found = handles_.find(token);
    if (found == handles_.end()) {
        fail(ERROR_INVALID_HANDLE);
    }
    return found->second;
}

const Values& VirtualRegistry::Impl::values_for(std::uint32_t token, std::uint32_t rights) const {
    const auto key = resolve(token);
    if (!(key.rights & rights)) {
        fail(ERROR_ACCESS_DENIED);
    }
    return keys_.at(key.path);
}

std::uint32_t VirtualRegistry::Impl::open(Args args, const X86Memory& memory) {
    if (args[2] || (args[3] & (KEY_WOW64_32KEY | KEY_WOW64_64KEY)) == (KEY_WOW64_32KEY | KEY_WOW64_64KEY)) {
        return ERROR_INVALID_PARAMETER;
    }
    const auto result = memory.write(args[4], 4);
    write32(result, 0, 0);
    const auto key = resolve(args[0]);
    const auto subkey = guest_name(memory, args[1]);
    const auto path = join_key(key.path, subkey);
    const auto found = keys_.find(path);
    if (found == keys_.end()) {
        return ERROR_FILE_NOT_FOUND;
    }
    if (subkey.empty() && root_handle(args[0])) {
        write32(result, 0, args[0]);
        return ERROR_SUCCESS;
    }
    if (next_handle_ == 0xe4000000) {
        return ERROR_TOO_MANY_OPEN_FILES;
    }
    auto rights = args[3] & supported_rights;
    if (args[3] & (MAXIMUM_ALLOWED | GENERIC_ALL)) {
        rights |= supported_rights;
    }
    if (args[3] & GENERIC_READ) {
        rights |= KEY_QUERY_VALUE | KEY_ENUMERATE_SUB_KEYS;
    }
    if (args[3] & GENERIC_WRITE) {
        rights |= KEY_SET_VALUE;
    }
    handles_.emplace(next_handle_, Handle{found->first, rights});
    write32(result, 0, next_handle_++);
    return ERROR_SUCCESS;
}

std::uint32_t VirtualRegistry::Impl::query(Args args, const X86Memory& memory) const {
    if (args[2] || (args[4] && !args[5])) {
        return ERROR_INVALID_PARAMETER;
    }
    const auto& values = values_for(args[0], KEY_QUERY_VALUE);
    const auto found = values.find(guest_name(memory, args[1]));
    if (found == values.end()) {
        return ERROR_FILE_NOT_FOUND;
    }
    const auto& value = found->second;
    const auto size = args[5] ? memory.write(args[5], 4) : std::span<std::byte>{};
    const auto type = args[3] ? memory.write(args[3], 4) : std::span<std::byte>{};
    const auto needed = static_cast<std::uint32_t>(value.data.size());
    const bool too_small = args[4] && read32(size) < needed;
    if (args[4] && !too_small && needed) {
        const auto data = memory.write(args[4], needed);
        std::ranges::copy(value.data, data.begin());
    }
    if (!size.empty()) {
        write32(size, 0, needed);
    }
    if (!type.empty()) {
        write32(type, 0, value.type);
    }
    return too_small ? ERROR_MORE_DATA : ERROR_SUCCESS;
}

std::uint32_t VirtualRegistry::Impl::set(Args args, const X86Memory& memory) {
    if (args[2] || (!args[4] && args[5])) {
        return ERROR_INVALID_PARAMETER;
    }
    const auto key = resolve(args[0]);
    if (!(key.rights & KEY_SET_VALUE)) {
        return ERROR_ACCESS_DENIED;
    }
    auto name = guest_name(memory, args[1]);
    const auto input = args[5] ? memory.read(args[4], args[5]) : std::span<const std::byte>{};
    Value value{args[3], {}};
    if (!input.empty()) {
        value.data.assign(input.begin(), input.end());
    }
    if (config_file_.empty()) {
        keys_.at(key.path).insert_or_assign(std::move(name), std::move(value));
    } else {
        auto updated = keys_;
        updated.at(key.path).insert_or_assign(std::move(name), std::move(value));
        store_keys(config_file_, updated);
        keys_.swap(updated);
    }
    return ERROR_SUCCESS;
}

std::uint32_t VirtualRegistry::Impl::enumerate(Args args, const X86Memory& memory) const {
    if (args[4] || (args[5] && !args[6])) {
        return ERROR_INVALID_PARAMETER;
    }
    const auto key = resolve(args[0]);
    if (!(key.rights & KEY_ENUMERATE_SUB_KEYS)) {
        return ERROR_ACCESS_DENIED;
    }

    const auto prefix = key.path + L'\\';
    const auto same_prefix = [&](std::wstring_view path) {
        return path.size() > prefix.size() &&
               CompareStringOrdinal(path.data(), static_cast<int>(prefix.size()),
                                    prefix.data(), static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
    };
    auto index = args[1];
    for (auto entry = keys_.lower_bound(prefix); entry != keys_.end() && same_prefix(entry->first); ++entry) {
        const auto name = std::wstring_view(entry->first).substr(prefix.size());
        if (name.contains(L'\\')) {
            continue;
        }
        if (index != 0) {
            --index;
            continue;
        }
        const auto label = encode(name, CP_ACP);
        const auto count = memory.write(args[3], 4);
        const auto class_count = args[6] ? memory.write(args[6], 4) : std::span<std::byte>{};
        if (read32(count) <= label.size() || (args[5] && read32(class_count) == 0)) {
            return ERROR_MORE_DATA;
        }
        const auto output = memory.write(args[2], label.size() + 1);
        const auto class_name = args[5] ? memory.write(args[5], 1) : std::span<std::byte>{};
        const auto timestamp = args[7] ? memory.write(args[7], 8) : std::span<std::byte>{};
        std::ranges::copy(std::as_bytes(std::span{label.c_str(), label.size() + 1}), output.begin());
        write32(count, 0, static_cast<std::uint32_t>(label.size()));
        std::ranges::fill(class_name, std::byte{});
        if (!class_count.empty()) {
            write32(class_count, 0, 0);
        }
        std::ranges::fill(timestamp, std::byte{});
        return ERROR_SUCCESS;
    }
    return ERROR_NO_MORE_ITEMS;
}

std::uint32_t VirtualRegistry::Impl::call(RegistryCall operation, Args args, const X86Memory& memory) {
    const std::lock_guard lock(mutex_);
    switch (operation) {
    case RegistryCall::open: return open(args, memory);
    case RegistryCall::query: return query(args, memory);
    case RegistryCall::set: return set(args, memory);
    case RegistryCall::enumerate: return enumerate(args, memory);
    case RegistryCall::close:
        return root_handle(args[0]) || handles_.erase(args[0]) ? ERROR_SUCCESS : ERROR_INVALID_HANDLE;
    }
    return ERROR_INVALID_FUNCTION;
}

VirtualRegistry::VirtualRegistry(std::filesystem::path config_file)
    : impl_(std::make_unique<Impl>(std::move(config_file))) {}

VirtualRegistry::~VirtualRegistry() = default;

std::uint32_t VirtualRegistry::call(RegistryCall operation, Args args, const X86Memory& memory) {
    try {
        return impl_->call(operation, args, memory);
    } catch (const RegistryError& error) {
        return error.code;
    } catch (const std::bad_alloc&) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}

} // namespace pirates
