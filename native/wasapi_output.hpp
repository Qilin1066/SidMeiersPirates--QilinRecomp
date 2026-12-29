#pragma once

#include "pcm_ring.hpp"
#include "wasapi_render_packet.hpp"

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
    using Submit = wasapi::SubmitPacket;
    // Fill the samples before calling Submit on the worker thread. The sample span is invalid after Submit.
    // The callback must neither retain Submit nor transfer it to another thread.
    using RenderAndSubmit = std::function<void(std::span<std::int16_t>, std::uint32_t padding_frames, const Submit&)>;

    explicit WasapiOutput(Render render);
    [[nodiscard]] static WasapiOutput with_submit(RenderAndSubmit render);
    ~WasapiOutput();
    // Wait for the first endpoint. An established stream can accept playback while it reconnects.
    [[nodiscard]] bool start();

private:
    struct TransactionalTag {};
    WasapiOutput(TransactionalTag, RenderAndSubmit render);
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
