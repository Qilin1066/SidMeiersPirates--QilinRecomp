// The black bars a film has in its own picture, above and below.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>

#include "d3d9_picture_renderer.hpp"

namespace qilin::host {

// From where to where down its texture a draw of one or two triangles shows; nothing of any other draw.
inline std::optional<std::pair<float, float>> shown_rows(const pirates::d3d9::DrawCall& call) {
    constexpr uint8_t kFloat2 = 1, kTexture0 = 7;
    const auto element = std::ranges::find(call.elements, kTexture0, &pirates::d3d9::VertexElement::location);
    if (element == call.elements.end() || element->type != kFloat2 || !call.vertex_count || call.vertex_count > 6) return std::nullopt;
    const pirates::d3d9::VertexStream& stream = call.streams[element->stream];
    float first = INFINITY, last = -INFINITY;
    for (uint32_t k = 0; k < call.vertex_count; ++k) {
        int64_t index = int64_t(call.first) + k;
        if (!call.indices.empty()) {
            const size_t size = call.indices_32 ? 4 : 2, from = size_t(index) * size;
            if (from + size > call.indices.size()) return std::nullopt;
            uint32_t i = 0;
            std::memcpy(&i, call.indices.data() + from, size);
            index = int64_t(i) + call.base_vertex;
        }
        const int64_t at = index * stream.stride + element->offset + 4;
        if (at < 0 || uint64_t(at) + 4 > stream.bytes.size()) return std::nullopt;
        float v = 0;
        std::memcpy(&v, stream.bytes.data() + at, sizeof v);
        first = std::min(first, v), last = std::max(last, v);
    }
    if (!(first >= -0.01f && last <= 1.01f && last > first)) return std::nullopt;
    return std::pair(first, last);
}

// Whether the film's first and last lines are black now, as many as the game's films have: 40 of 480 (here two less, for
// what its packing blurs). `first` and `last`: where the film begins and ends in its image.
inline bool barred(const pirates::d3d9::Image& film, float first = 0, float last = 1) {
    const float bar = (last - first) * 38.0f / 480;
    return pirates::d3d9::PictureRenderer::dark(film, first, first + bar) && pirates::d3d9::PictureRenderer::dark(film, last - bar, last);
}
inline bool barred(const pirates::d3d9::DrawCall& call, const pirates::d3d9::Image& film) {
    const auto rows = shown_rows(call);
    return rows && barred(film, rows->first, rows->second);
}

}  // namespace qilin::host
