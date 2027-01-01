#include "pe32_cfg.hpp"
#include "x86_lifter.hpp"

#include <nlohmann/json.hpp>

#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

struct Options {
    std::filesystem::path image;
    std::filesystem::path cfg;
    std::optional<std::uint32_t> rva;
    std::wstring_view export_name;
};

std::string ascii_argument(std::wstring_view text) {
    std::string name;
    name.reserve(text.size());
    for (wchar_t character : text) {
        if (static_cast<unsigned int>(character) > 0x7f) {
            throw std::invalid_argument("Function selectors must use ASCII");
        }
        name.push_back(static_cast<char>(character));
    }
    return name;
}

std::uint32_t parse_rva(std::wstring_view text) {
    const auto digits = ascii_argument(text);
    const bool hex = digits.starts_with("0x") || digits.starts_with("0X");
    const auto* first = digits.data() + (hex ? 2 : 0);
    const auto* last = digits.data() + digits.size();
    std::uint32_t value{};
    const auto result = std::from_chars(first, last, value, hex ? 16 : 10);
    if (result.ec != std::errc{} || result.ptr != last) {
        throw std::invalid_argument("Invalid function RVA");
    }
    return value;
}

Options parse(int argc, wchar_t* argv[]) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::wstring_view arg = argv[index];
        if (arg == L"--cfg" || arg == L"--function" || arg == L"--export") {
            if (++index == argc) {
                throw std::invalid_argument("Missing option value");
            }
            if (arg == L"--cfg" && options.cfg.empty()) {
                options.cfg = argv[index];
            } else if (arg == L"--function" && !options.rva && options.export_name.empty()) {
                options.rva = parse_rva(argv[index]);
            } else if (arg == L"--export" && !options.rva && options.export_name.empty()) {
                options.export_name = argv[index];
                if (options.export_name.empty()) {
                    throw std::invalid_argument("Missing export name");
                }
            } else {
                throw std::invalid_argument("Duplicate option or more than one function selector");
            }
        } else if (arg.starts_with(L"-") || options.image != std::filesystem::path{}) {
            throw std::invalid_argument("Unexpected argument");
        } else {
            options.image = argv[index];
        }
    }
    if (options.image.empty()) {
        throw std::invalid_argument("A PE32 input file is required");
    }
    return options;
}

std::vector<std::byte> read_image(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (!input || size <= 0 || static_cast<std::uint64_t>(size) > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("Could not open a nonempty PE32 image");
    }
    std::vector<std::byte> file(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(file.data()), static_cast<std::streamsize>(file.size()))) {
        throw std::runtime_error("Could not read the PE32 image");
    }
    return file;
}

std::optional<std::uint32_t> selected_root(const Options& options, const pirates::Pe32AnalysisImage& image) {
    if (options.export_name.empty()) {
        return options.rva;
    }
    const auto name = ascii_argument(options.export_name);
    for (const auto& symbol : image.exports) {
        if (symbol.name == name) {
            return symbol.rva;
        }
    }
    throw std::invalid_argument("PE32 export not found: " + name);
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--help") {
        std::cout << "Usage: PiratesPe32Lift.exe TARGET [--cfg CFG.json] [--function RVA | --export NAME]\n";
        return 0;
    }
    try {
        const auto options = parse(argc, argv);
        const auto file = read_image(options.image);
        const pirates::Pe32AnalysisImage image(file);
        nlohmann::json cfg;
        if (options.cfg.empty()) {
            cfg = pirates::analyze_pe32(image);
        } else {
            std::ifstream input(options.cfg, std::ios::binary);
            if (!input) {
                throw std::runtime_error("Could not open the control-flow graph");
            }
            cfg = nlohmann::json::parse(input);
        }
        if (cfg.at("image_base") != image.image_base || cfg.at("entry_rva") != image.entry_rva) {
            throw std::invalid_argument("CFG image base or entry RVA does not match the PE32 image");
        }
        pirates::lift_pe32(image, cfg, std::cout, selected_root(options, image));
        if (!std::cout) {
            throw std::runtime_error("Could not write lifted C++23");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "PE32 lift failed: " << error.what() << '\n';
        return 1;
    }
}
