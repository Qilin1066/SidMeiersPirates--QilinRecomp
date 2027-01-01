// What the C runtime's files share (crt_*.cpp).
#pragma once

#include <cstdint>

#include "winhost.hpp"

namespace qilin::host::win {

// The C runtime's data of one guest thread.
struct ThreadData {
    uint32_t errno_at = 0;     // its errno in guest memory
    uint32_t seed = 1;         // rand's
    uint32_t token = 0;        // where strtok goes on
    uint32_t object = 0, info = 0;  // the C++ exception being handled, for `throw;`
};
ThreadData& thread_data(const rt::Context& c);

// Character classes, MSVCR71's masks.
inline constexpr uint16_t kUpper = 1, kLower = 2, kDigit = 4, kSpace = 8, kPunct = 16, kControl = 32, kBlank = 64,
                          kHex = 128, kLetter = 256;
uint16_t character_type(uint8_t a);  // code page 1252's (win32_kernel.cpp)
// By the C runtime's LC_CTYPE: the "C" locale, or 1252 once the game has called setlocale(LC_CTYPE, "").
uint16_t crt_type(int32_t ch);
uint8_t crt_lower(uint8_t ch);
uint8_t crt_upper(uint8_t ch);

}  // namespace qilin::host::win
