#include "state_log.hpp"

#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "clock.hpp"
#include "host.hpp"
#include "path.hpp"

namespace qilin::host {

namespace {

constexpr uint32_t kData = 0x725000, kDataEnd = 0x8F0000;  // the program's variables
constexpr uint64_t kAllEvery = 25;

uint64_t hash(uint64_t h, const uint8_t* bytes, size_t size) {
    for (size_t k = 0; k + 8 <= size; k += 8) {
        uint64_t v;
        std::memcpy(&v, bytes + k, 8);
        h = std::rotl((h ^ v) * 0x9E3779B97F4A7C15ull, 31);
    }
    return h;
}

}  // namespace

void log_state(const std::filesystem::path& file) {
    static std::FILE* const out = std::fopen(utf8_path(file).c_str(), "w");
    static const auto began = clock::now();
    static uint64_t frame = 0;
    const rt::Context* const c = current_context();
    if (!out || !c) return;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - began).count();
    std::fprintf(out, "%llu %lld %016llx", static_cast<unsigned long long>(++frame), static_cast<long long>(us),
                 static_cast<unsigned long long>(hash(1, c->mem + kData, kDataEnd - kData)));
    if (frame % kAllEvery == 0) {
        uint64_t all = 1, size = 0;
        for (uint64_t at = vm().lo(); at < vm().hi();) {
            const auto page = vm().query(uint32_t(at));
            if (!page || !page->size) break;
            if (page->state == VirtualMemory::kMemCommit) all = hash(all, c->mem + page->base, page->size), size += page->size;
            at = uint64_t(page->base) + page->size;
        }
        std::fprintf(out, " all %016llx %llu", static_cast<unsigned long long>(all), static_cast<unsigned long long>(size));
    }
    std::fputc('\n', out);
    std::fflush(out);
}

}  // namespace qilin::host
