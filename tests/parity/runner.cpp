#include "parity_cases.hpp"

#include <cstdio>

extern "C" std::uint32_t reference_step(std::uint32_t value, std::uint32_t salt);

bool write_case(std::uint32_t value, std::uint32_t salt) {
    return std::printf("%08lX\n", static_cast<unsigned long>(reference_step(value, salt))) == 9;
}

int main() {
    return for_each_parity_case(write_case) && std::fflush(stdout) != EOF ? 0 : 1;
}
