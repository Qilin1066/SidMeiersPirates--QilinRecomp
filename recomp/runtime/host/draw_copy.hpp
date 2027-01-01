// A draw kept beyond its call: its bytes copied, or left where they are while nobody writes there.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "d3d9_renderer.hpp"

namespace qilin::host::draw_copy {

// Bytes that stay where they are until clear.
class Store {
public:
    std::span<std::byte> take(size_t size);
    std::span<const std::byte> keep(std::span<const std::byte> bytes);
    void clear() { block_ = used_ = 0; }

private:
    std::vector<std::vector<std::byte>> blocks_;
    size_t block_ = 0, used_ = 0;
};

// The vertices a draw reads, from where its streams begin.
struct Range {
    uint32_t low = 0, count = 0;
};
// The bytes the draw reads moved into the store, those of its vertices and indices alone, with no identity.
Range detach(pirates::d3d9::DrawCall& call, Store& store);
// Its constants and its elements likewise.
void keep_numbers(pirates::d3d9::DrawCall& call, Store& store);

// Which vertex and index buffers change, by turns (steps, or pictures) that only go up.
class Buffers {
public:
    // Whether the draw's have changed lately, so that it is to be detached. If not, they are noted as read by it.
    bool changing(const pirates::d3d9::DrawCall& call, uint64_t turn);
    // It goes. True: a draw of this turn or the two before may still read it.
    bool forget(uint64_t identity, uint64_t turn);
    void clear() { known_.clear(); }

private:
    struct Known {
        uint64_t revision = 0;
        uint64_t written = 0;  // the turn it was last seen with other contents
        uint64_t read = 0;     // the turn a draw was last kept that reads it
    };
    struct Hash {
        size_t operator()(uint64_t identity) const noexcept { return size_t(identity ^ identity >> 16); }
    };
    std::unordered_map<uint64_t, Known, Hash> known_;
};
bool reads(const pirates::d3d9::DrawCall& call, uint64_t identity);

// The draw's element at an attribute's place, or none.
inline const pirates::d3d9::VertexElement* element_at(const pirates::d3d9::DrawCall& call, uint8_t location) {
    const auto found = std::ranges::find_if(
        call.elements, [&](const pirates::d3d9::VertexElement& e) { return e.location == location; });
    return found == call.elements.end() ? nullptr : &*found;
}

}  // namespace qilin::host::draw_copy
