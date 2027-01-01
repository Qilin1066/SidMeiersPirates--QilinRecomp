// One thread has the renderer at a time: the game's, or the one it lends it to while a picture is drawn beside it
// (host/between.hpp). QILIN_CHECK_THREADS=1, and the tests: an entry into the renderer or the presenter by a thread
// that doesn't have it is reported. Otherwise an entry costs a look at one flag.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace pirates::d3d9::one_thread {

inline std::atomic<bool> checked{[] {
    const char* const wanted = std::getenv("QILIN_CHECK_THREADS");
    return wanted && std::string_view(wanted) == "1";
}()};
inline std::atomic<std::uint32_t> faults{};
inline std::atomic<std::uint64_t> entries{}; // By the thread it is lent to: that something was looked at.
inline std::atomic<bool> lent{};
inline thread_local bool borrowed = false;
inline std::atomic<std::thread::id> inside{};

inline void fault(const char* entry, const char* why) noexcept {
    if (faults.fetch_add(1) < 50) {
        std::fprintf(stderr, "threads: %s %s\n", entry, why);
    }
}

// For as long as an entry takes. Entries of one thread may hold others.
class Use {
public:
    explicit Use(const char* entry) noexcept : on_(checked.load(std::memory_order_relaxed)) {
        if (!on_) {
            return;
        }
        if (borrowed) {
            entries.fetch_add(1, std::memory_order_relaxed);
        } else if (lent.load()) {
            fault(entry, "while the renderer is lent to another thread");
        }
        std::thread::id none{};
        const auto self = std::this_thread::get_id();
        first_ = inside.compare_exchange_strong(none, self);
        if (!first_ && none != self) {
            fault(entry, "while another thread is inside");
        }
    }
    ~Use() {
        if (on_ && first_) {
            inside.store({});
        }
    }
    Use(const Use&) = delete;
    Use& operator=(const Use&) = delete;

private:
    bool on_;
    bool first_{};
};

// Waits for the one that has borrowed it. Set with the renderer, by who lends it.
inline std::atomic<void (*)()> wait_for_loan{};
// Before the lender uses what it has lent: a window's event or a setting may come at any time.
inline void have_back() {
    if (!borrowed && lent.load()) {
        if (const auto wait = wait_for_loan.load()) {
            wait();
        }
    }
}

// The lender calls lend, and the borrower holds a Loan, whose end gives it back.
inline void lend() noexcept { lent.store(true); }
class Loan {
public:
    Loan() noexcept { borrowed = true; }
    ~Loan() {
        borrowed = false;
        lent.store(false);
    }
    Loan(const Loan&) = delete;
    Loan& operator=(const Loan&) = delete;
};

} // namespace pirates::d3d9::one_thread
