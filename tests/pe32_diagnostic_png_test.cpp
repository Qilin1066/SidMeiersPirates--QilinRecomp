// Writes one noisy and one flat PNG, and the BGRA pixels they came from, for the Python decoder to compare.
#include "../native/pe32_diagnostic_capture.hpp"

#include <fstream>
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) { return 2; }
    const std::filesystem::path folder(argv[1]);
    for (const bool noisy : {true, false}) {
        constexpr std::uint32_t width = 173, height = 211;
        std::vector<std::byte> pixels(std::size_t{width} * height * 4);
        std::uint32_t state = 0x12345678;
        for (std::size_t index = 0; index < pixels.size(); ++index) {
            state = state * 1664525u + 1013904223u;
            // Repeats at many distances mix with literals of every code length.
            pixels[index] = static_cast<std::byte>(noisy && state >> 30 ? state >> 24 : index / 9000);
        }
        const auto write = [&](const char* name, const std::vector<std::byte>& bytes) {
            std::ofstream(folder / name, std::ios::binary)
                .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        };
        write(noisy ? "noisy.bgra" : "flat.bgra", pixels);
        write(noisy ? "noisy.png" : "flat.png", pirates::encode_png(width, height, pixels));
    }
    try {
        static_cast<void>(pirates::encode_png(2, 2, {}));
    } catch (const std::invalid_argument&) {
        return 0;
    }
    std::cerr << "A mismatched pixel buffer was accepted\n";
    return 1;
}
