#include <array>
#include <cstdint>
#include <cstdio>
#include <random>

extern "C" std::uint32_t reference_step(std::uint32_t value, std::uint32_t salt);

bool write_case(std::uint32_t value, std::uint32_t salt) {
    return std::printf("%08lX\n", static_cast<unsigned long>(reference_step(value, salt))) == 9;
}

int main() {
    constexpr std::array<std::uint32_t, 8> edges{
        0u, 1u, 31u, 32u, 0x7fffffffu, 0x80000000u, 0xfffffffeu, 0xffffffffu
    };
    for (const auto value : edges) {
        for (const auto salt : edges) {
            if (!write_case(value, salt)) {
                return 1;
            }
        }
    }

    std::mt19937 random{20261228u};
    for (int i = 0; i < 100000; ++i) {
        const auto value = static_cast<std::uint32_t>(random());
        const auto salt = static_cast<std::uint32_t>(random());
        if (!write_case(value, salt)) {
            return 1;
        }
    }

    return std::fflush(stdout) == EOF ? 1 : 0;
}
