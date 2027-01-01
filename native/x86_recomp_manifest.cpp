#include "x86_recomp_manifest.hpp"

#include <nlohmann/json.hpp>
#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace pirates::recomp {

void require_code(const pirates::Pe32AnalysisImage& image, std::uint32_t rva) {
    for (const auto& section : image.sections) {
        if (section.executable && rva >= section.rva && rva - section.rva < section.bytes.size()) {
            return;
        }
    }
    throw std::invalid_argument("Configured RVA is outside file-backed executable sections: " +
                                std::to_string(rva));
}

namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

std::optional<std::uint32_t> number(std::string_view value) {
    const bool hex = value.starts_with("0x") || value.starts_with("0X");
    if (hex) {
        value.remove_prefix(2);
    }
    if (value.empty()) {
        return {};
    }
    std::uint32_t result{};
    const auto* end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result, hex ? 16 : 10);
    if (parsed.ec == std::errc{} && parsed.ptr == end) {
        return result;
    }
    return {};
}

std::uint32_t map_rva(const pirates::Pe32AnalysisImage& image, std::string_view key) {
    const auto rva = number(key);
    if (!rva) {
        throw std::invalid_argument("Invalid map RVA: " + std::string(key));
    }
    require_code(image, *rva);
    return *rva;
}

std::uint32_t map_uint(const Json& value, std::uint32_t max, std::string_view field) {
    if (value.is_number_integer()) {
        if (value.is_number_unsigned() ? value.get<std::uint64_t>() <= max
                                       : value.get<std::int64_t>() >= 0 && value.get<std::int64_t>() <= max) {
            return value.get<std::uint32_t>();
        }
    }
    throw std::invalid_argument("Invalid unsigned map field: " + std::string(field));
}

std::uint32_t read_rva(const Json& value) {
    if (value.is_string()) {
        if (const auto address = number(value.get_ref<const std::string&>())) {
            return *address;
        }
        throw std::invalid_argument("Invalid map RVA: " + value.get<std::string>());
    }
    return map_uint(value, UINT32_MAX, "rva");
}

const Pe32AnalysisSection& file_section(const Pe32AnalysisImage& image, std::uint32_t rva) {
    for (const auto& section : image.sections) {
        if (rva >= section.rva && rva - section.rva < section.bytes.size()) {
            return section;
        }
    }
    throw std::invalid_argument("Patch RVA is outside file-backed PE32 sections: " + std::to_string(rva));
}

void check_patch_size(const Pe32AnalysisSection& section, std::uint32_t rva, std::size_t size) {
    if (!size || size > section.bytes.size() - (rva - section.rva)) {
        throw std::invalid_argument("Patch must have a nonempty range inside one file-backed section at RVA " +
                                    std::to_string(rva));
    }
}

unsigned hex_nibble(char character) {
    if (character >= '0' && character <= '9') {
        return static_cast<unsigned>(character - '0');
    }
    if (character >= 'a' && character <= 'f') {
        return static_cast<unsigned>(character - 'a' + 10);
    }
    if (character >= 'A' && character <= 'F') {
        return static_cast<unsigned>(character - 'A' + 10);
    }
    throw std::invalid_argument("Patch bytes must contain hexadecimal byte pairs");
}

BytePatch read_patch(const Pe32AnalysisImage& image, const Json& record) {
    if (!record.is_object() || record.size() != 2 || !record.contains("rva")) {
        throw std::invalid_argument("Each byte patch requires rva and either bytes or nop");
    }
    const auto rva = read_rva(record.at("rva"));
    const auto& section = file_section(image, rva);
    if (const auto nop = record.find("nop"); nop != record.end()) {
        const auto count = map_uint(*nop, UINT32_MAX, "nop");
        if (!section.executable) {
            throw std::invalid_argument("NOP patch requires a file-backed executable section");
        }
        check_patch_size(section, rva, count);
        return {rva, std::vector<std::byte>(count, std::byte{0x90})};
    }
    if (!record.contains("bytes") || !record.at("bytes").is_string()) {
        throw std::invalid_argument("Each byte patch requires a hexadecimal bytes string or a nop count");
    }
    BytePatch patch{rva, {}};
    std::optional<unsigned> high;
    for (const auto character : record.at("bytes").get_ref<const std::string&>()) {
        if (character == ' ' || character == '\t' || character == '\r' || character == '\n') {
            if (high) {
                throw std::invalid_argument("Patch bytes may have whitespace only between byte pairs");
            }
            continue;
        }
        const auto nibble = hex_nibble(character);
        if (high) {
            check_patch_size(section, rva, patch.bytes.size() + 1);
            patch.bytes.push_back(static_cast<std::byte>((*high << 4) | nibble));
            high.reset();
        } else {
            high = nibble;
        }
    }
    if (high) {
        throw std::invalid_argument("Patch bytes must contain complete hexadecimal byte pairs");
    }
    check_patch_size(section, rva, patch.bytes.size());
    return patch;
}

std::filesystem::path replacement_path(const fs::path& manifest, const Json& body) {
    const auto& value = body.get_ref<const std::string&>();
    if (value.empty() || value.find('\0') != std::string::npos) {
        throw std::invalid_argument("Replacement body must name a C++23 source fragment");
    }
    const fs::path path(std::u8string(value.begin(), value.end()));
    const auto resolved = fs::absolute(manifest.parent_path() / path).lexically_normal();
    if (!fs::is_regular_file(resolved)) {
        throw std::invalid_argument("Replacement body is not a regular file: " + value);
    }
    return resolved;
}

pirates::x86::CallSignature read_signature(const Json& description) {
    using pirates::x86::CallConvention;
    if (!description.is_object() || description.size() != 2) {
        throw std::invalid_argument("Each ABI annotation requires convention and argument_words");
    }
    std::string_view name = description.at("convention").get_ref<const std::string&>();
    if (name.starts_with("__")) {
        name.remove_prefix(2);
    }
    constexpr std::pair<std::string_view, CallConvention> conventions[]{
        {"cdecl", CallConvention::cdecl_call}, {"stdcall", CallConvention::stdcall_call},
        {"fastcall", CallConvention::fastcall_call}, {"thiscall", CallConvention::thiscall_call},
    };
    for (const auto& [text, convention] : conventions) {
        if (name == text) {
            const auto words = map_uint(description.at("argument_words"), UINT16_MAX, "argument_words");
            const pirates::x86::CallSignature signature{convention, static_cast<std::uint16_t>(words)};
            static_cast<void>(pirates::x86::callee_pop_bytes(signature));
            return signature;
        }
    }
    throw std::invalid_argument("Unknown x86 calling convention: " + std::string(name));
}

Json json_from_toml(const toml::node& value) {
    if (const auto* table = value.as_table()) {
        Json object = Json::object();
        for (const auto& [key, member] : *table) {
            object[std::string(key.str())] = json_from_toml(member);
        }
        return object;
    }
    if (const auto* array = value.as_array()) {
        Json result = Json::array();
        for (const auto& element : *array) {
            result.push_back(json_from_toml(element));
        }
        return result;
    }
    if (const auto* string = value.as_string()) {
        return string->get();
    }
    if (const auto* integer = value.as_integer()) {
        return integer->get();
    }
    throw std::invalid_argument("Manifest TOML values must be tables, arrays, strings or integers");
}

Json read_json(std::istream& input) {
    std::vector<std::set<std::string>> object_keys;
    const auto check_key = [&](int, Json::parse_event_t event, Json& token) {
        if (event == Json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == Json::parse_event_t::object_end) {
            object_keys.pop_back();
        } else if (event == Json::parse_event_t::key) {
            const auto& key = token.get_ref<const std::string&>();
            if (!object_keys.back().insert(key).second) {
                throw std::invalid_argument("Duplicate JSON key in symbol and override map: " + key);
            }
        }
        return true;
    };
    return Json::parse(input, check_key);
}

Json read_document(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Could not open the patch and override manifest");
    }
    auto extension = path.extension().string();
    std::ranges::transform(extension, extension.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (extension == ".toml") {
        const auto source = path.u8string();
        const auto table = toml::parse(input, std::string_view(reinterpret_cast<const char*>(source.data()),
                                                             source.size()));
        return json_from_toml(table);
    }
    return read_json(input);
}

} // namespace

LiftMap read_map(const fs::path& path, const Pe32AnalysisImage& image) {
    LiftMap map;
    if (path.empty()) {
        return map;
    }
    const auto document = read_document(path);
    if (!document.is_object()) {
        throw std::invalid_argument("The patch and override manifest must contain a top-level object or table");
    }
    std::set<std::uint32_t> override_addresses;
    for (const auto& [key, value] : document.items()) {
        if (key == "entry" && value.is_string()) {
            map.entry = value.get<std::string>();
            if (map.entry.empty()) {
                throw std::invalid_argument("Map entry must select a symbol, export or RVA");
            }
        } else if (key == "symbols" && value.is_object()) {
            std::set<std::uint32_t> addresses;
            std::multimap<std::string_view, std::uint32_t, std::less<>> exports;
            for (const auto& exported : image.exports) {
                exports.emplace(exported.name, exported.rva);
            }
            for (const auto& [address, name] : value.items()) {
                const auto rva = map_rva(image, address);
                if (!addresses.insert(rva).second) {
                    throw std::invalid_argument("Duplicate symbol RVA: " + address);
                }
                const auto symbol = name.get<std::string>();
                if (symbol.empty() || !map.symbols.try_emplace(symbol, rva).second) {
                    throw std::invalid_argument("Map symbol names must be nonempty and unique");
                }
                const auto [first, last] = exports.equal_range(symbol);
                if (std::ranges::any_of(first, last, [rva](const auto& exported) { return exported.second != rva; })) {
                    throw std::invalid_argument("Map symbol collides with a PE32 export: " + symbol);
                }
                map.roots.push_back(rva);
            }
        } else if (key == "abi" && value.is_object()) {
            std::set<std::uint32_t> addresses;
            for (const auto& [address, description] : value.items()) {
                const auto rva = map_rva(image, address);
                if (!addresses.insert(rva).second) {
                    throw std::invalid_argument("Duplicate function ABI RVA: " + address);
                }
                map.functions.push_back({rva, read_signature(description)});
                map.roots.push_back(rva);
            }
        } else if ((key == "overrides" || key == "replacements") && value.is_object()) {
            for (const auto& [address, stub] : value.items()) {
                const auto rva = map_rva(image, address);
                if (!override_addresses.insert(rva).second) {
                    throw std::invalid_argument("Duplicate override RVA: " + address);
                }
                const bool replacement = key == "replacements";
                if (!stub.is_object() || stub.size() != 2 || !stub.contains("stack_bytes") ||
                    !stub.contains(replacement ? "body" : "eax")) {
                    throw std::invalid_argument(replacement ? "Each replacement requires stack_bytes and body"
                                                            : "Each override requires stack_bytes and eax");
                }
                const auto pop = static_cast<std::uint16_t>(map_uint(stub.at("stack_bytes"), UINT16_MAX,
                                                                    "stack_bytes"));
                if (replacement) {
                    map.overrides.push_back({rva, pop, 0u, replacement_path(path, stub.at("body"))});
                } else {
                    map.overrides.push_back({rva, pop, map_uint(stub.at("eax"), UINT32_MAX, "eax")});
                }
                map.roots.push_back(rva);
            }
        } else if (key == "seh_handlers" && value.is_array()) {
            std::set<std::uint32_t> handlers;
            for (const auto& item : value) {
                const auto handler = read_rva(item);
                require_code(image, handler);
                if (!handlers.insert(handler).second) {
                    throw std::invalid_argument("Duplicate SEH handler RVA");
                }
                map.seh_handlers.push_back(handler);
            }
        } else if (key == "patches" && value.is_array()) {
            for (const auto& record : value) {
                map.patches.push_back(read_patch(image, record));
            }
        } else if (key == "jump_tables" && value.is_object()) {
            std::set<std::uint32_t> sites;
            for (const auto& [address, table] : value.items()) {
                const auto site = map_rva(image, address);
                if (!sites.insert(site).second) {
                    throw std::invalid_argument("Duplicate jump-table site RVA: " + address);
                }
                if (!table.is_object() || table.size() != 1 || !table.contains("targets") ||
                    !table.at("targets").is_array() || table.at("targets").empty()) {
                    throw std::invalid_argument("Each jump table requires a nonempty targets array");
                }
                Pe32JumpTableOverride jump_table{site, {}};
                for (const auto& item : table.at("targets")) {
                    const auto target = read_rva(item);
                    require_code(image, target);
                    jump_table.targets.push_back(target);
                }
                map.jump_tables.push_back(std::move(jump_table));
            }
        } else {
            throw std::invalid_argument("Invalid patch and override manifest field: " + key);
        }
    }
    return map;
}

void apply_byte_patches(std::span<std::byte> file, const Pe32AnalysisImage& image,
                        std::span<const BytePatch> patches) {
    struct Write {
        std::size_t offset;
        const BytePatch* patch;
    };
    std::vector<Write> writes;
    const auto file_address = reinterpret_cast<std::uintptr_t>(file.data());
    const auto headers_size = image.bytes_at(0).size();
    for (const auto& patch : patches) {
        const auto& section = file_section(image, patch.rva);
        check_patch_size(section, patch.rva, patch.bytes.size());
        const auto address = reinterpret_cast<std::uintptr_t>(section.bytes.data() + (patch.rva - section.rva));
        if (address < file_address || address - file_address < headers_size ||
            address - file_address > file.size() || patch.bytes.size() > file.size() - (address - file_address)) {
            throw std::invalid_argument("Patch range does not refer to writable PE32 section bytes");
        }
        writes.push_back({address - file_address, &patch});
    }
    std::ranges::sort(writes, {}, &Write::offset);
    std::size_t next_offset = 0;
    for (const auto& write : writes) {
        if (write.offset < next_offset) {
            throw std::invalid_argument("Duplicate or overlapping byte patches at RVA " +
                                        std::to_string(write.patch->rva));
        }
        next_offset = write.offset + write.patch->bytes.size();
    }
    for (const auto& write : writes) {
        std::ranges::copy(write.patch->bytes, file.subspan(write.offset).begin());
    }
}

} // namespace pirates::recomp
