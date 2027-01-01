#include <bit>
#include <cstdint>

extern "C" std::uint32_t reference_step(std::uint32_t value, std::uint32_t salt) {
    const std::uint32_t mixed = value ^ salt;
    const std::uint32_t shifted = mixed << 5;
    const std::uint32_t sum = shifted + 0x9e3779b9u + mixed;
    return std::rotr(sum, 25);
}
