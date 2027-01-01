// What a frame that takes long was held up by: the time and the number of files opened, read and looked for, of
// programs and pipelines made for a draw, and of images written. --times prints them for each frame over 50 ms
// (host/d3d9_game.cpp). Counted on the game's threads only, of which one runs at a time; cheap enough to stay on.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace qilin::load_cost {

enum class Part : uint32_t { open, list, read, program, pipeline, image, count };
inline constexpr std::array<const char*, size_t(Part::count)> kNames{"files opened", "folders read", "reads",
                                                                     "programs", "pipelines", "images written"};

struct Sum {
    uint64_t number = 0, ns = 0;
};
using Sums = std::array<Sum, size_t(Part::count)>;

struct Counter {
    std::atomic<uint64_t> number{0}, ns{0};
};
inline std::array<Counter, size_t(Part::count)> g_counters;

inline Sums sums() {
    Sums s;
    for (size_t i = 0; i < s.size(); ++i) s[i] = {g_counters[i].number.load(), g_counters[i].ns.load()};
    return s;
}

// From here to the end of the scope, as one of `part`.
class Timed {
public:
    explicit Timed(Part part) : part_(part) {}
    Timed(const Timed&) = delete;
    Timed& operator=(const Timed&) = delete;
    ~Timed() {
        Counter& c = g_counters[size_t(part_)];
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start_).count();
        c.number.fetch_add(1, std::memory_order_relaxed);
        c.ns.fetch_add(uint64_t(ns), std::memory_order_relaxed);
    }

private:
    using Clock = std::chrono::steady_clock;
    Part part_;
    Clock::time_point start_ = Clock::now();
};

}  // namespace qilin::load_cost
