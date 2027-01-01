#pragma once

#include <array>
#include <cstdint>
#include <random>

template<class Callback>
bool for_each_parity_case(Callback&& callback) {
    constexpr std::array<std::uint32_t, 8> edges{
        0u, 1u, 31u, 32u, 0x7fffffffu, 0x80000000u, 0xfffffffeu, 0xffffffffu
    };
    for (const auto value : edges) {
        for (const auto salt : edges) {
            if (!callback(value, salt)) {
                return false;
            }
        }
    }

    std::mt19937 random{20261228u};
    for (int i = 0; i < 100000; ++i) {
        const auto value = static_cast<std::uint32_t>(random());
        const auto salt = static_cast<std::uint32_t>(random());
        if (!callback(value, salt)) {
            return false;
        }
    }
    return true;
}
