#pragma once

#include "pcm_ring.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>

namespace pirates {

class WasapiOutput {
public:
    static constexpr std::uint32_t sample_rate = pcm_output_rate;
    static constexpr std::uint32_t channels = 2;
    using Render = std::function<void(std::span<std::int16_t>, std::uint32_t padding_frames)>;

    explicit WasapiOutput(Render render);
    ~WasapiOutput();
    [[nodiscard]] bool start();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
