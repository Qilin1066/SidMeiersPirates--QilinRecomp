#include "fixed_function_shader.hpp"
#include "legacy_shader.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

std::vector<std::uint32_t> read_words(const fs::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(input.tellg());
    constexpr std::streamoff max_input_size = 64 * 1024 * 1024;
    if (!input || size <= 0 || size > max_input_size || size % 4 != 0) {
        throw std::invalid_argument("Expected a nonempty little-endian DWORD file of at most 64 MiB");
    }
    std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), size)) {
        throw std::runtime_error("Could not read shader input");
    }
    std::vector<std::uint32_t> words;
    words.reserve(bytes.size() / 4);
    for (std::size_t offset = 0; offset < bytes.size(); offset += 4) {
        words.push_back(std::uint32_t{bytes[offset]} | (std::uint32_t{bytes[offset + 1]} << 8) |
                        (std::uint32_t{bytes[offset + 2]} << 16) | (std::uint32_t{bytes[offset + 3]} << 24));
    }
    return words;
}

void write_words(const fs::path& path, std::span<const std::uint32_t> words) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    for (const auto word : words) {
        const char bytes[]{static_cast<char>(word & 0xffu), static_cast<char>((word >> 8) & 0xffu),
                           static_cast<char>((word >> 16) & 0xffu), static_cast<char>(word >> 24)};
        output.write(bytes, sizeof(bytes));
    }
    output.close();
    if (!output) {
        throw std::runtime_error("Could not write the SPIR-V module");
    }
}

int run(int argc, auto** argv) {
    constexpr auto usage = "Usage: PiratesShaderTranslate d3d INPUT OUTPUT\n"
                           "       PiratesShaderTranslate fixed STATE.json OUTPUT\n"
                           "       PiratesShaderTranslate validate INPUT\n";
    if (argc == 2 && fs::path(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    try {
        if (argc == 3 && fs::path(argv[1]) == "validate") {
            pirates::shader::validate_spirv(read_words(argv[2]));
            return 0;
        }
        if (argc != 4) {
            std::cerr << usage;
            return 2;
        }
        const fs::path mode = argv[1];
        const fs::path input_path = argv[2];
        const fs::path output_path = argv[3];
        if (fs::exists(output_path) && fs::equivalent(input_path, output_path)) {
            throw std::invalid_argument("The shader input and output must be different files");
        }
        pirates::shader::ShaderSource source;
        if (mode == "d3d") {
            source = pirates::shader::translate_d3d(read_words(input_path));
        } else if (mode == "fixed") {
            std::ifstream input(input_path, std::ios::binary);
            if (!input) {
                throw std::runtime_error("Could not open fixed-function state JSON");
            }
            source = pirates::shader::translate_fixed_function(
                pirates::shader::parse_fixed_function(nlohmann::json::parse(input)));
        } else {
            throw std::invalid_argument("Unknown shader translation mode");
        }
        const auto words = pirates::shader::compile_spirv(source);
        write_words(output_path, words);
        std::cout << "Validated Vulkan 1.3 SPIR-V (" << words.size() << " words)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run(argc, argv); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
