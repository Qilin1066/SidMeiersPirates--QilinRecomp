#pragma once

#include "pcm_output.hpp"
#include "wasapi_render_packet.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace pirates {

class WasapiOutput {
public:
    static constexpr std::uint32_t sample_rate = PcmOutput::sample_rate;
    static constexpr std::uint32_t channels = PcmOutput::channels;
    using Render = std::function<void(std::span<std::int16_t>, std::uint32_t padding_frames)>;
    using Submit = wasapi::SubmitPacket;
    // Fill the samples before calling Submit on the worker thread. The sample span is invalid after Submit.
    // The callback must neither retain Submit nor transfer it to another thread.
    using RenderAndSubmit = std::function<void(std::span<std::int16_t>, std::uint32_t padding_frames, const Submit&)>;
    // Delivers valid padding during endpoint recovery or after a failed buffer acquisition.
    using ObservePadding = PcmOutputCallbacks::ObservePadding;
    // Runs on the worker after a successful open, before rendering that generation.
    // The endpoint ID view lasts for the callback and is empty when identification is unavailable.
    using ObserveEndpointOpen = std::function<void(std::uint64_t generation, std::wstring_view endpoint_id)>;

    explicit WasapiOutput(Render render);
    [[nodiscard]] static WasapiOutput with_submit(RenderAndSubmit render, ObservePadding observe = {});
    [[nodiscard]] static WasapiOutput with_submit(RenderAndSubmit render, ObservePadding observe,
                                                  ObserveEndpointOpen observe_open);
    [[nodiscard]] static std::unique_ptr<PcmOutput> create_backend(PcmOutputCallbacks callbacks);
    ~WasapiOutput();
    // Wait for the first endpoint. An established stream can accept playback while it reconnects.
    [[nodiscard]] bool start();

private:
    struct TransactionalTag {};
    WasapiOutput(TransactionalTag, RenderAndSubmit render, ObservePadding observe,
                 ObserveEndpointOpen observe_open = {});
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
