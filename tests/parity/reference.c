#include <stdint.h>

uint32_t __cdecl reference_step(uint32_t value, uint32_t salt) {
    const uint32_t scaled = (value ^ salt) * 33u + 0x9e3779b9u;
    return (scaled << 7u) | (scaled >> 25u);
}
