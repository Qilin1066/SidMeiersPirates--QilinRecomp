#include "draw_copy.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <limits>

namespace qilin::host::draw_copy {

namespace d3d9 = pirates::d3d9;

namespace {

constexpr uint64_t kWarm = 30;  // turns a buffer counts as one that changes after it last did
constexpr size_t kBlock = size_t(1) << 20;

// Of those that the draw reads, the ones that are there.
template <class Call, class Visit>
void each_stream(Call& call, Visit&& visit) {
    for (uint32_t left = d3d9::streams_of(call.elements); left; left &= left - 1)
        if (auto& stream = call.streams[size_t(std::countr_zero(left))]; !stream.bytes.empty()) visit(stream);
}

}  // namespace

std::span<std::byte> Store::take(size_t size) {
    while (block_ < blocks_.size() && blocks_[block_].size() - used_ < size) ++block_, used_ = 0;
    if (block_ == blocks_.size()) blocks_.emplace_back(std::max(size, kBlock));
    const auto out = std::span(blocks_[block_]).subspan(used_, size);
    used_ = std::min(blocks_[block_].size(), used_ + (size + 15) / 16 * 16);
    return out;
}
std::span<const std::byte> Store::keep(std::span<const std::byte> bytes) {
    const auto out = take(bytes.size());
    if (!bytes.empty()) std::memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}

Range detach(d3d9::DrawCall& call, Store& store) {
    int64_t from = call.first;
    Range range{0, call.vertex_count};
    if (!call.indices.empty()) {
        const size_t size = call.indices_32 ? 4 : 2, begins = size_t(call.first) * size;
        const size_t wanted = size_t(call.vertex_count) * size;
        if (begins + wanted > call.indices.size()) {  // (the renderer refuses it, by name)
            call.indices = store.keep(call.indices);
            call.index_identity = 0;
            each_stream(call, [&](d3d9::VertexStream& stream) { stream.bytes = store.keep(stream.bytes), stream.identity = 0; });
            return range;
        }
        call.indices = store.keep(call.indices.subspan(begins, wanted));
        call.index_identity = call.index_revision = 0;
        call.first = 0;
        uint32_t low = std::numeric_limits<uint32_t>::max(), high = 0;
        const auto look = [&]<typename T>(T index) {
            for (size_t k = 0; k < call.vertex_count; ++k) {
                std::memcpy(&index, call.indices.data() + k * sizeof(T), sizeof(T));
                low = std::min(low, uint32_t(index)), high = std::max(high, uint32_t(index));
            }
        };
        if (call.indices_32) look(uint32_t{});
        else look(uint16_t{});
        from = int64_t(call.base_vertex) + low;
        range = {low, high - low + 1};
        call.base_vertex = -int32_t(low);
    } else {
        call.first = 0;
    }
    from = std::max<int64_t>(from, 0);
    each_stream(call, [&](d3d9::VertexStream& stream) {
        const size_t begins = std::min(size_t(from) * stream.stride, stream.bytes.size());
        const size_t wanted = stream.stride ? size_t(range.count) * stream.stride : 256;
        stream.bytes = store.keep(stream.bytes.subspan(begins, std::min(wanted, stream.bytes.size() - begins)));
        stream.identity = stream.revision = 0, stream.offset = 0;
    });
    return range;
}

void keep_numbers(d3d9::DrawCall& call, Store& store) {
    call.vertex_constants = store.keep(call.vertex_constants);
    call.pixel_constants = store.keep(call.pixel_constants);
    const auto elements = store.keep(std::as_bytes(call.elements));
    call.elements = {reinterpret_cast<const d3d9::VertexElement*>(elements.data()), call.elements.size()};
}

bool Buffers::changing(const d3d9::DrawCall& call, uint64_t turn) {
    bool copy = false;
    std::array<Known*, d3d9::vertex_streams + 1> seen;
    size_t count = 0;
    const auto look = [&](uint64_t identity, uint64_t revision) {
        if (!identity) return void(copy = true);
        const auto [at, added] = known_.try_emplace(identity);
        Known& k = at->second;
        if (added || k.revision != revision) k.revision = revision, k.written = turn;
        copy |= turn - k.written < kWarm;
        seen[count++] = &k;
    };
    if (!call.indices.empty()) look(call.index_identity, call.index_revision);
    each_stream(call, [&](const d3d9::VertexStream& stream) { look(stream.identity, stream.revision); });
    if (copy) return true;
    for (size_t k = 0; k < count; ++k) seen[k]->read = turn;
    return false;
}

bool Buffers::forget(uint64_t identity, uint64_t turn) {
    const auto known = known_.find(identity);
    if (known == known_.end()) return false;
    const uint64_t read = known->second.read;
    known_.erase(known);
    return read && read + 3 > turn;
}

bool reads(const d3d9::DrawCall& call, uint64_t identity) {
    return (!call.indices.empty() && call.index_identity == identity) ||
           std::ranges::any_of(call.streams, [&](const d3d9::VertexStream& v) {
               return !v.bytes.empty() && v.identity == identity;
           });
}

}  // namespace qilin::host::draw_copy
