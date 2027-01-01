#include "pe32_cfg.hpp"
#include "x86_lifter.hpp"
#include "x86_recomp_manifest.hpp"

#include <windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;
using pirates::recomp::LiftMap;

struct Options {
    fs::path input;
    fs::path map;
    fs::path build_dir;
    std::wstring entry;
    std::size_t shard_size = 128;
    bool emit_only = false;
};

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

std::string utf8(const fs::path& text) {
    const auto bytes = text.u8string();
    return {bytes.begin(), bytes.end()};
}

Options parse(int argc, wchar_t** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::wstring_view arg = argv[index];
        if (arg == L"--emit-only") {
            options.emit_only = true;
        } else if (arg == L"--map" || arg == L"--manifest" || arg == L"--build-dir" || arg == L"--entry" ||
                   arg == L"--shard-size") {
            if (++index == argc || !argv[index][0]) {
                throw std::invalid_argument("Missing value for " + utf8(fs::path(arg)));
            }
            if (arg == L"--map" || arg == L"--manifest") {
                options.map = argv[index];
            } else if (arg == L"--build-dir") {
                options.build_dir = argv[index];
            } else if (arg == L"--entry") {
                options.entry = argv[index];
            } else {
                const auto size = number(utf8(fs::path(argv[index])));
                if (!size || !*size) {
                    throw std::invalid_argument("Shard size must be a positive integer");
                }
                options.shard_size = *size;
            }
        } else if (!arg.empty() && !arg.starts_with(L"-") && options.input.empty()) {
            options.input = argv[index];
        } else {
            throw std::invalid_argument("Unexpected argument " + utf8(fs::path(arg)));
        }
    }
    if (options.input.empty()) {
        throw std::invalid_argument("A PE32 input path is required");
    }
    if (options.build_dir.empty()) {
        options.build_dir = options.input.stem();
        options.build_dir += L".recomp";
    }
    options.build_dir = fs::absolute(options.build_dir).lexically_normal();
    options.input = fs::absolute(options.input).lexically_normal();
    if (!options.map.empty()) {
        options.map = fs::absolute(options.map).lexically_normal();
    }
    return options;
}

std::vector<std::byte> read_image(const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (!input || size <= 0 || static_cast<std::uint64_t>(size) > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("Could not open a nonempty PE32 input image");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("Could not read the PE32 input image");
    }
    return bytes;
}

std::uint32_t entry_rva(const pirates::Pe32AnalysisImage& image, const LiftMap& map, std::string_view selector) {
    if (selector.empty()) {
        return image.entry_rva;
    }
    if (const auto symbol = map.symbols.find(selector); symbol != map.symbols.end()) {
        return symbol->second;
    }
    std::optional<std::uint32_t> exported_rva;
    for (const auto& symbol : image.exports) {
        if (symbol.name == selector) {
            if (exported_rva && *exported_rva != symbol.rva) {
                throw std::invalid_argument("Ambiguous PE32 export: " + std::string(selector));
            }
            exported_rva = symbol.rva;
        }
    }
    if (exported_rva) {
        return *exported_rva;
    }
    if (const auto rva = number(selector)) {
        return *rva;
    }
    throw std::invalid_argument("Entry selector did not match a symbol, export or RVA: " + std::string(selector));
}

std::string cpp_string(std::string_view value) {
    std::ostringstream literal;
    literal << '"' << std::oct << std::setfill('0');
    std::size_t offset = 0;
    for (const unsigned char byte : value) {
        // Escaped bytes occupy up to four source characters. Keep each literal short.
        if (offset != 0 && offset % 512 == 0) {
            literal << "\"\n         \"";
        }
        ++offset;
        if (byte == '"' || byte == '\\') {
            literal << '\\' << static_cast<char>(byte);
        } else if (byte < 32 || byte >= 127) {
            literal << '\\' << std::setw(3) << static_cast<unsigned>(byte);
        } else {
            literal << static_cast<char>(byte);
        }
    }
    literal << '"';
    return literal.str();
}

constexpr std::size_t bytes_per_data_shard = 32 * 1024;
constexpr std::size_t imports_per_shard = 64;
constexpr std::size_t import_name_bytes_per_shard = 32 * 1024;
constexpr std::size_t max_import_name_bytes = 4096;
constexpr std::size_t shard_fanout = 64;

struct MetadataShard {
    std::string name;
    std::size_t offset{};
    std::span<const std::byte> data{};
    std::span<const pirates::Pe32AnalysisImport> imports{};
    std::size_t child_begin{};
    std::size_t child_end{};
};

struct MetadataGroup {
    std::string_view prefix;
    std::string_view argument;
    std::vector<MetadataShard> shards;
};

// Each level references only the preceding level. The bootstrap calls the final root.
void add_metadata_roots(MetadataGroup& group) {
    std::size_t first = 0;
    while (group.shards.size() - first > 1) {
        const auto end = group.shards.size();
        for (auto begin = first; begin < end; begin += shard_fanout) {
            group.shards.push_back({
                .name = std::string(group.prefix) + "_node_" + std::to_string(group.shards.size()),
                .child_begin = begin,
                .child_end = std::min(begin + shard_fanout, end),
            });
        }
        first = end;
    }
}

MetadataGroup data_shards(const pirates::Pe32AnalysisImage& image) {
    MetadataGroup group{"lift_data", "std::span<std::byte>", {}};
    for (const auto& section : image.sections) {
        for (std::size_t offset = 0; offset < section.bytes.size(); offset += bytes_per_data_shard) {
            group.shards.push_back({
                .name = "lift_data_leaf_" + std::to_string(group.shards.size()),
                .offset = section.rva + offset,
                .data = section.bytes.subspan(offset, std::min(bytes_per_data_shard, section.bytes.size() - offset)),
            });
        }
    }
    add_metadata_roots(group);
    return group;
}

MetadataGroup import_shards(const pirates::Pe32AnalysisImage& image) {
    MetadataGroup group{"lift_imports", "std::span<Import>", {}};
    const std::span imports(image.imports);
    for (std::size_t offset = 0; offset < imports.size();) {
        std::size_t count = 0;
        std::size_t name_bytes = 0;
        while (count < std::min(imports_per_shard, imports.size() - offset)) {
            const auto& import = imports[offset + count];
            if (import.module.size() > max_import_name_bytes || import.symbol.size() > max_import_name_bytes) {
                throw std::runtime_error("PE32 import name exceeds the 4096-byte code generation limit at IAT RVA " +
                                         std::to_string(import.iat_rva));
            }
            const auto size = import.module.size() + import.symbol.size();
            if (name_bytes + size > import_name_bytes_per_shard) {
                break;
            }
            name_bytes += size;
            ++count;
        }
        group.shards.push_back({
            .name = "lift_imports_leaf_" + std::to_string(group.shards.size()),
            .offset = offset,
            .imports = imports.subspan(offset, count),
        });
        offset += count;
    }
    add_metadata_roots(group);
    return group;
}

void emit_data_leaf(const MetadataShard& shard, std::ostream& output) {
    output << "    static constexpr std::array<std::uint8_t, " << shard.data.size() << "> bytes{\n"
           << std::hex << std::setfill('0');
    for (std::size_t pos = 0; pos < shard.data.size(); ++pos) {
        if (pos % 16 == 0) {
            output << "        ";
        }
        output << "0x" << std::setw(2) << std::to_integer<unsigned>(shard.data[pos]) << ',';
        output << ((pos % 16 == 15 || pos + 1 == shard.data.size()) ? '\n' : ' ');
    }
    output << std::dec << "    };\n    std::memcpy(destination.data() + " << shard.offset
           << "u, bytes.data(), bytes.size());\n";
}

void emit_import_leaf(const MetadataShard& shard, std::ostream& output) {
    output << "    static constexpr std::array<Import, " << shard.imports.size() << "> entries{{\n";
    for (const auto& entry : shard.imports) {
        output << "        {" << entry.iat_rva << "u, " << cpp_string(entry.module) << ", "
               << cpp_string(entry.ordinal ? std::string_view{} : std::string_view(entry.symbol)) << ", ";
        if (entry.ordinal) {
            output << "std::uint16_t{" << *entry.ordinal << '}';
        } else {
            output << "std::nullopt";
        }
        output << "},\n";
    }
    output << "    }};\n    std::ranges::copy(entries, destination.begin() + " << shard.offset << "u);\n";
}

void emit_metadata(const MetadataGroup& group, const MetadataShard& shard, std::ostream& output) {
    output << "#include \"x86_recomp_runtime.hpp\"\n";
    if (!shard.data.empty()) {
        output << "#include <array>\n#include <cstring>\n";
    } else if (!shard.imports.empty()) {
        output << "#include <algorithm>\n#include <array>\n";
    }
    output << "#include \"lift_warnings_begin.hpp\"\n\nnamespace pirates::recomp::generated {\n";
    for (auto child = shard.child_begin; child < shard.child_end; ++child) {
        output << "void " << group.shards[child].name << '(' << group.argument << ");\n";
    }
    output << "void " << shard.name << '(' << group.argument << " destination) {\n";
    if (!shard.data.empty()) {
        emit_data_leaf(shard, output);
    } else if (!shard.imports.empty()) {
        emit_import_leaf(shard, output);
    } else {
        for (auto child = shard.child_begin; child < shard.child_end; ++child) {
            output << "    " << group.shards[child].name << "(destination);\n";
        }
    }
    output << "}\n} // namespace pirates::recomp::generated\n\n#include \"lift_warnings_end.hpp\"\n";
}

void emit_bootstrap(const pirates::Pe32AnalysisImage& image, std::uint32_t selected_rva,
                    const MetadataGroup& data, const MetadataGroup& imports, std::ostream& output) {
    output << "#include \"lifted_program.hpp\"\n#include \"x86_recomp_runtime.hpp\"\n"
              "#include <array>\n#include <vector>\n#include \"lift_warnings_begin.hpp\"\n\n"
              "namespace pirates::recomp::generated {\n";
    for (const auto* group : {&data, &imports}) {
        if (!group->shards.empty()) {
            output << "void " << group->shards.back().name << '(' << group->argument << ");\n";
        }
    }
    output << "} // namespace pirates::recomp::generated\n\n"
              "namespace {\nusing pirates::recomp::Region;\n"
              "constexpr std::array<Region, " << image.sections.size() << "> regions{{\n";
    for (const auto& section : image.sections) {
        output << "    {" << section.rva << "u, " << section.virtual_size << "u, "
               << (section.writable ? "true" : "false") << ", {}, "
               << (section.executable ? "true" : "false") << "},\n";
    }
    output << "}};\n";
    if (image.static_tls) {
        output << "constexpr std::array<std::uint32_t, " << image.static_tls->callbacks.size()
               << "> tls_callbacks{{\n";
        for (const auto rva : image.static_tls->callbacks) {
            output << "    " << rva << "u,\n";
        }
        output << "}};\n";
    }
    output << "} // namespace\n\n"
              "int wmain(int argc, wchar_t** argv) {\n"
              "    std::vector<pirates::recomp::Import> imports(" << image.imports.size() << "u);\n";
    if (!imports.shards.empty()) {
        output << "    pirates::recomp::generated::" << imports.shards.back().name << "(imports);\n";
    }
    output << "    return pirates::recomp::run({"
           << image.image_base << "u, " << image.image_size << "u, pirates::lifted::entry_va, "
           << (image.is_dll && selected_rva == image.entry_rva ? "true" : "false")
           << ", regions, imports, pirates::lifted::step";
    if (!data.shards.empty()) {
        output << ", pirates::recomp::generated::" << data.shards.back().name;
    } else {
        output << ", nullptr";
    }
    output << ", pirates::lifted::entry_signature, pirates::lifted::function_at, ";
    if (const auto& tls = image.static_tls) {
        output << "pirates::recomp::StaticTls{" << tls->index_rva << "u, " << tls->initial_rva << "u, "
               << tls->initial_size << "u, " << tls->zero_fill << "u, " << tls->alignment << "u, tls_callbacks}";
    } else {
        output << "std::nullopt";
    }
    output << ", {" << image.resource_rva << "u, " << image.resource_size << "u}, "
              "pirates::lifted::block_end, pirates::lifted::is_replacement}, argc, argv);\n}\n\n"
              "#include \"lift_warnings_end.hpp\"\n";
}

std::string cmake_literal(std::string_view value) {
    std::string padding;
    while (value.find("]" + padding + "]") != std::string_view::npos) {
        padding += '=';
    }
    return "[" + padding + "[" + std::string(value) + "]" + padding + "]";
}

std::string cmake_path(const fs::path& path) {
    const auto bytes = path.generic_u8string();
    return cmake_literal(std::string(bytes.begin(), bytes.end()));
}

void emit_source_list(std::ostream& output, const std::vector<pirates::LiftShard>& shards,
                      const MetadataGroup& data, const MetadataGroup& imports) {
    constexpr auto host_deps = " \"${_sdk_headers}/x86_recomp_runtime.hpp\" \"${_sdk_headers}/x86_call_abi.hpp\"";
    output << "x86recomp_source(bootstrap.cpp" << host_deps << " \"${CMAKE_CURRENT_SOURCE_DIR}/lifted_program.hpp\")\n";
    for (const auto& shard : shards) {
        if (!shard.filename.ends_with(".cpp")) {
            continue;
        }
        output << "x86recomp_source(" << shard.filename;
        for (std::string_view header : {"x86_call_abi.hpp", "x86_x87.hpp"}) {
            if (shard.contents.contains("#include \"" + std::string(header) + "\"")) {
                output << " \"${_sdk_headers}/" << header << '"';
            }
        }
        if (!shard.replacement_body.empty()) {
            output << ' ' << cmake_path(shard.replacement_body);
        }
        output << ")\n";
    }
    for (const auto* group : {&data, &imports}) {
        for (const auto& shard : group->shards) {
            output << "x86recomp_source(" << shard.name << ".cpp" << host_deps << ")\n";
        }
    }
}

void emit_project(std::ostream& output, const fs::path& tool, const fs::path& sdk, const std::string& config,
                  const Options& options) {
    output << "cmake_minimum_required(VERSION 3.25)\nproject(X86Recompiled LANGUAGES CXX)\n"
              "if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR\n"
              "    NOT (CMAKE_CXX_COMPILER_ID STREQUAL \"MSVC\" OR CMAKE_CXX_SIMULATE_ID STREQUAL \"MSVC\"))\n"
              "    message(FATAL_ERROR \"Select a Windows x64 MSVC or clang-cl toolchain\")\nendif()\n"
              "set(CMAKE_CONFIGURATION_TYPES " << config << " CACHE STRING \"Runtime configuration\" FORCE)\n"
              "set(X86RECOMP_SDK " << cmake_path(sdk) << " CACHE PATH \"Prebuilt x86recomp SDK\")\n"
              "option(X86RECOMP_REGENERATE \"Regenerate sources when lift inputs change\" ON)\n"
              "if(X86RECOMP_REGENERATE)\n"
              "    set(_lift_inputs " << cmake_path(tool) << ' '
           << cmake_path(options.input);
    if (!options.map.empty()) {
        output << ' ' << cmake_path(options.map);
    }
    output << ")\n"
              "    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_lift_inputs})\n"
              "    set(_generated_stamp \"${CMAKE_CURRENT_SOURCE_DIR}/generation.stamp\")\n"
              "    set(_relift FALSE)\n"
              "    if(NOT EXISTS \"${CMAKE_CURRENT_SOURCE_DIR}/sources.cmake\")\n"
              "        set(_relift TRUE)\n"
              "    endif()\n"
              "    foreach(_input IN LISTS _lift_inputs)\n"
              "        if(NOT EXISTS \"${_input}\" OR \"${_input}\" IS_NEWER_THAN \"${_generated_stamp}\")\n"
              "            set(_relift TRUE)\n"
              "        endif()\n"
              "    endforeach()\n"
              "    if(_relift)\n"
              "        execute_process(COMMAND " << cmake_path(tool) << ' ' << cmake_path(options.input)
           << " --emit-only --build-dir \"${CMAKE_CURRENT_SOURCE_DIR}/..\" --shard-size " << options.shard_size;
    if (!options.map.empty()) {
        output << " --manifest " << cmake_path(options.map);
    }
    if (!options.entry.empty()) {
        output << " --entry " << cmake_literal(utf8(fs::path(options.entry)));
    }
    output << " COMMAND_ERROR_IS_FATAL ANY)\n    endif()\nendif()\n"
              "add_executable(recompiled)\n"
              "target_compile_features(recompiled PRIVATE cxx_std_23)\n"
              "target_compile_options(recompiled PRIVATE /W4 /utf-8 $<$<CXX_COMPILER_ID:MSVC>:/permissive->)\n"
              "set_target_properties(recompiled PROPERTIES CXX_EXTENSIONS OFF UNITY_BUILD OFF\n"
              "    COMPILE_WARNING_AS_ERROR ON DISABLE_PRECOMPILE_HEADERS ON\n"
              "    RUNTIME_OUTPUT_DIRECTORY \"${CMAKE_CURRENT_SOURCE_DIR}/..\"\n";
    auto upper = config;
    for (char& ch : upper) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    output << "    RUNTIME_OUTPUT_DIRECTORY_" << upper << " \"${CMAKE_CURRENT_SOURCE_DIR}/..\")\n"
              "target_include_directories(recompiled PRIVATE \"${X86RECOMP_SDK}/include\")\n"
              "target_link_libraries(recompiled PRIVATE\n"
              "    \"${X86RECOMP_SDK}/runtime.lib\" \"${X86RECOMP_SDK}/lift-runtime.lib\"\n"
              "    \"${X86RECOMP_SDK}/pe32.lib\" \"${X86RECOMP_SDK}/vulkan-host.lib\"\n"
              "    \"${X86RECOMP_SDK}/d3d9-guest.lib\" \"${X86RECOMP_SDK}/d3d9-programs.lib\"\n"
              "    \"${X86RECOMP_SDK}/d3d9-state.lib\" \"${X86RECOMP_SDK}/spirv.lib\"\n"
              "    ole32 uuid dxguid winmm user32)\n";
    output << R"cmake(
# A packaged SDK can be used on its own. Refresh in-tree SDKs after a runtime header edit.
include("${X86RECOMP_SDK}/origin.cmake" OPTIONAL)
set(_sdk_headers "${X86RECOMP_SDK}/include")
if(DEFINED X86RECOMP_ORIGIN_SDK AND EXISTS "${X86RECOMP_ORIGIN_BUILD}/CMakeCache.txt"
    AND EXISTS "${X86RECOMP_ORIGIN_SOURCE}/x86_lift_runtime.hpp")
    file(REAL_PATH "${X86RECOMP_SDK}" _sdk)
    file(REAL_PATH "${X86RECOMP_ORIGIN_SDK}" _origin_sdk)
    if(_sdk STREQUAL _origin_sdk)
        set(_sdk_headers "${X86RECOMP_ORIGIN_SOURCE}")
        set(_refresh_inputs
            "${X86RECOMP_ORIGIN_SOURCE}/x86_lift_runtime.hpp"
            "${X86RECOMP_ORIGIN_SOURCE}/x86_call_abi.hpp"
            "${X86RECOMP_ORIGIN_SOURCE}/x86_x87.hpp"
            "${X86RECOMP_ORIGIN_SOURCE}/x86_recomp_runtime.hpp")
        # These headers define types shared by the runtime, PE32, and Vulkan archives.
        foreach(_abi_header IN ITEMS win32_thunks.hpp win32_d3d9.hpp win32_presenter.hpp)
            if(EXISTS "${X86RECOMP_ORIGIN_SOURCE}/${_abi_header}")
                list(APPEND _refresh_inputs "${X86RECOMP_ORIGIN_SOURCE}/${_abi_header}")
            endif()
        endforeach()
        set(_refresh_stamp "${CMAKE_CURRENT_BINARY_DIR}/x86recomp-sdk-refresh.stamp")
        set(_refresh_script "${CMAKE_CURRENT_BINARY_DIR}/refresh-recomp-sdk.cmake")
        file(CONFIGURE OUTPUT "${_refresh_script}" CONTENT [=[
file(LOCK "${origin_build}/x86recomp-sdk-refresh.lock" GUARD PROCESS TIMEOUT 240)
# Keep the nested build's MSBuild workers within the lifetime of the origin lock.
execute_process(COMMAND "${CMAKE_COMMAND}" -E env "MSBUILDDISABLENODEREUSE=1"
    "${CMAKE_COMMAND}" --build "${origin_build}"
    --config "${origin_config}" --target PiratesX86RecompSdk COMMAND_ERROR_IS_FATAL ANY)
]=] @ONLY)
        add_custom_command(OUTPUT "${_refresh_stamp}"
            COMMAND "${CMAKE_COMMAND}" "-Dorigin_build:PATH=${X86RECOMP_ORIGIN_BUILD}"
                "-Dorigin_config:STRING=)cmake" << config << R"cmake(" -P "${_refresh_script}"
            COMMAND "${CMAKE_COMMAND}" -E touch "${_refresh_stamp}"
            DEPENDS "${_refresh_script}" ${_refresh_inputs}
            VERBATIM)
        add_custom_target(refresh_recomp_sdk DEPENDS "${_refresh_stamp}")
        add_dependencies(recompiled refresh_recomp_sdk)
    endif()
endif()

# Visual Studio does not implement OBJECT_DEPENDS for C++ sources. Track each explicit
# input at configure time and change only the compile command of the sources that use it.
function(x86recomp_source filename)
    set(_paths "${_sdk_headers}/x86_lift_runtime.hpp" ${ARGN})
    if(NOT filename MATCHES "^lift_override_")
        list(APPEND _paths "${CMAKE_CURRENT_SOURCE_DIR}/lift_warnings_begin.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/lift_warnings_end.hpp")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_paths})
    set(_contents "")
    foreach(_path IN LISTS _paths)
        file(SHA256 "${_path}" _digest)
        string(APPEND _contents "${_digest}")
    endforeach()
    string(SHA256 _digest "${_contents}")
    set_property(SOURCE "${filename}" APPEND PROPERTY COMPILE_DEFINITIONS "X86RECOMP_DEPS_${_digest}")
    target_sources(recompiled PRIVATE "${filename}")
endfunction()
include("${CMAKE_CURRENT_SOURCE_DIR}/sources.cmake")
get_property(_tracked DIRECTORY PROPERTY CMAKE_CONFIGURE_DEPENDS)
list(REMOVE_DUPLICATES _tracked)
set_property(DIRECTORY PROPERTY CMAKE_CONFIGURE_DEPENDS "${_tracked}")
)cmake";
}

void write_source(const fs::path& path, const auto& emit) {
    std::ostringstream stream;
    emit(stream);
    const auto content = std::move(stream).str();
    std::ifstream previous(path, std::ios::binary | std::ios::ate);
    if (previous && previous.tellg() == static_cast<std::streamoff>(content.size())) {
        std::string old(content.size(), '\0');
        previous.seekg(0);
        if (previous.read(old.data(), static_cast<std::streamsize>(old.size())) && old == content) {
            return;
        }
    }
    previous.close();
    auto temporary = path;
    temporary += L".tmp." + std::to_wstring(GetCurrentProcessId());
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("Could not open generated file: " + utf8(path));
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.close();
    const auto saved = output && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!saved) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw std::runtime_error("Could not write generated file: " + utf8(path));
    }
}

fs::path tool_location() {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) {
        throw std::runtime_error("Could not locate x86recomp.exe");
    }
    return fs::path(std::wstring_view(path.data(), length));
}

std::string sdk_config(const fs::path& sdk) {
    std::ifstream input(sdk / L"config.txt");
    std::string config;
    input >> config;
    if (config != "Release" && config != "Debug" && config != "RelWithDebInfo" && config != "MinSizeRel") {
        throw std::runtime_error("Could not read the runtime configuration from the adjacent x86recomp-sdk folder");
    }
    return config;
}

std::wstring quote(std::wstring_view value) {
    std::wstring result(1, L'"');
    std::size_t slashes = 0;
    for (const auto ch : value) {
        if (ch == L'\\') {
            ++slashes;
        } else {
            result.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            result += ch;
            slashes = 0;
        }
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}

void cmake(std::initializer_list<std::wstring> arguments) {
    std::wstring command = L"cmake.exe";
    for (const auto& arg : arguments) {
        command += L' ';
        command += quote(arg);
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "Could not launch cmake.exe");
    }
    CloseHandle(child.hThread);
    const auto wait = WaitForSingleObject(child.hProcess, INFINITE);
    DWORD exit_code{};
    const bool got_exit = wait == WAIT_OBJECT_0 && GetExitCodeProcess(child.hProcess, &exit_code);
    CloseHandle(child.hProcess);
    if (!got_exit || exit_code != 0) {
        throw std::runtime_error("CMake failed to generate the native executable");
    }
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--help") {
        std::cout << "Usage: x86recomp INPUT [--manifest FILE] [--entry NAME|RVA] [--build-dir DIR]\n"
                     "                       [--shard-size BLOCKS] [--emit-only]\n"
                     "--manifest accepts JSON or TOML. --map is an alias.\n";
        return 0;
    }
    try {
        const auto options = parse(argc, argv);
        auto bytes = read_image(options.input);
        pirates::Pe32AnalysisImage image(bytes);
        auto map = pirates::recomp::read_map(options.map, image);
        if (!map.patches.empty()) {
            pirates::recomp::apply_byte_patches(bytes, image, map.patches);
            image = pirates::Pe32AnalysisImage(bytes);
        }
        const auto entry = entry_rva(image, map, options.entry.empty() ? map.entry : utf8(fs::path(options.entry)));
        pirates::recomp::require_code(image, entry);
        map.roots.push_back(entry);
        auto extra_entries = map.seh_handlers;
        if (image.static_tls) {
            extra_entries.insert(extra_entries.end(), image.static_tls->callbacks.begin(), image.static_tls->callbacks.end());
        }
        map.roots.insert(map.roots.end(), extra_entries.begin(), extra_entries.end());
        const auto cfg = pirates::analyze_pe32(image, map.roots, map.jump_tables);
        const auto shards = pirates::lift_pe32_shards(image, cfg, entry, options.shard_size, map.overrides,
                                                     map.functions, extra_entries);
        const auto data = data_shards(image);
        const auto imports = import_shards(image);

        const auto tool = tool_location();
        const auto sdk = fs::weakly_canonical(tool.parent_path() / L"x86recomp-sdk");
        const auto config = sdk_config(sdk);
        const auto generated = options.build_dir / L"generated";
        const auto build = options.build_dir / L"build";
        const auto executable = options.build_dir / L"recompiled.exe";
        const auto check_output = [&](const fs::path& path) {
            if (fs::exists(path) && (fs::equivalent(path, options.input) ||
                                    (!options.map.empty() && fs::equivalent(path, options.map)))) {
                throw std::runtime_error("An output path refers to an input file: " + utf8(path));
            }
            if (fs::exists(path)) {
                for (const auto& replacement : map.overrides) {
                    if (!replacement.body.empty() && fs::equivalent(path, replacement.body)) {
                        throw std::runtime_error("An output path refers to a replacement body: " + utf8(path));
                    }
                }
            }
        };
        std::set<std::string> generated_names;
        const auto register_generated = [&](std::string filename) {
            const auto path = fs::path(filename);
            if (path.empty() || path.filename() != path || path == "." || path == "..") {
                throw std::runtime_error("Invalid generated filename: " + filename);
            }
            check_output(generated / path);
            std::ranges::transform(filename, filename.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (!generated_names.insert(filename).second) {
                throw std::runtime_error("Generated filename collision: " + utf8(path));
            }
        };
        check_output(executable);
        register_generated("bootstrap.cpp");
        register_generated("CMakeLists.txt");
        register_generated("sources.cmake");
        register_generated("symbols.json");
        register_generated("generation.stamp");
        for (const auto& shard : shards) {
            register_generated(shard.filename);
        }
        for (const auto* group : {&data, &imports}) {
            for (const auto& shard : group->shards) {
                register_generated(shard.name + ".cpp");
            }
        }
        fs::create_directories(generated);
        for (const auto& shard : shards) {
            write_source(generated / shard.filename, [&](std::ostream& out) { out << shard.contents; });
        }
        for (const auto* group : {&data, &imports}) {
            for (const auto& shard : group->shards) {
                write_source(generated / (shard.name + ".cpp"),
                             [&](std::ostream& out) { emit_metadata(*group, shard, out); });
            }
        }
        write_source(generated / L"bootstrap.cpp",
                     [&](std::ostream& out) { emit_bootstrap(image, entry, data, imports, out); });
        write_source(generated / L"symbols.json", [&](std::ostream& out) {
            auto symbols = nlohmann::json::array();
            std::set<std::uint32_t> named;
            for (const auto& [name, rva] : map.symbols) {
                symbols.push_back({{"name", name}, {"rva", rva}, {"va", image.image_base + rva}});
                named.insert(rva);
            }
            for (const auto& symbol : image.exports) {
                if (named.insert(symbol.rva).second) {
                    symbols.push_back({{"name", symbol.name}, {"rva", symbol.rva},
                                       {"va", image.image_base + symbol.rva}});
                }
            }
            out << symbols.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        });
        write_source(generated / L"sources.cmake",
                     [&](std::ostream& out) { emit_source_list(out, shards, data, imports); });
        write_source(generated / L"CMakeLists.txt",
                     [&](std::ostream& out) { emit_project(out, tool, sdk, config, options); });
        const auto stamp = generated / L"generation.stamp";
        write_source(stamp, [](std::ostream& out) { out << "x86recomp\n"; });
        fs::last_write_time(stamp, fs::file_time_type::clock::now());
        std::cout << "Generated C++23 project in " << utf8(generated) << std::endl;
        if (!options.emit_only) {
            const std::wstring build_config(config.begin(), config.end());
            cmake({L"-S", generated.native(), L"-B", build.native(), L"-G", L"Visual Studio 17 2022", L"-A", L"x64"});
            cmake({L"--build", build.native(), L"--config", build_config});
            if (!fs::is_regular_file(executable)) {
                throw std::runtime_error("Build completed without producing recompiled.exe");
            }
            std::cout << utf8(executable) << '\n';
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "x86recomp: " << error.what() << '\n';
        return 1;
    }
}
