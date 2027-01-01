#include "pe32_cfg.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::cerr << "Usage: PiratesPe32Analyze.exe TARGET\n";
        return 2;
    }
    try {
        std::ifstream input(std::filesystem::path(argv[1]), std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (!input || size <= 0 || static_cast<std::uint64_t>(size) > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("Could not open a nonempty PE32 input");
        }
        std::vector<std::byte> bytes(static_cast<std::size_t>(size));
        input.seekg(0);
        if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
            throw std::runtime_error("Could not read the PE32 input");
        }

        const pirates::Pe32AnalysisImage image(bytes);
        const auto result = pirates::analyze_pe32(image);
        std::cout << result.dump(2, ' ', true, nlohmann::json::error_handler_t::replace) << '\n';
        if (!std::cout) {
            throw std::runtime_error("Could not write the control-flow graph");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "PE32 analysis failed: " << error.what() << '\n';
        return 1;
    }
}
