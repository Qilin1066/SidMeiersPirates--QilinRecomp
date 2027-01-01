// One piece of work at a time on a thread beside the one that asks for it, which goes on meanwhile. One thread asks
// and waits; what the work touches is the other's until wait() has returned.
//
//   Aside aside;
//   aside.start([&] { draw(); });
//   ... if (!aside.busy()) ...
//   aside.wait();
#pragma once

#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#include "qilin/host/thread_priority.hpp"

namespace qilin::host {

class Aside {
public:
    Aside() = default;
    Aside(const Aside&) = delete;
    Aside& operator=(const Aside&) = delete;
    ~Aside() {
        wait();
        {
            const std::lock_guard lock(mutex_);
            over_ = true;
        }
        asked_.notify_one();
        if (thread_.joinable()) thread_.join();
    }

    // After the one before. Without another thread to be had it is done here, at once. The work lets no exception
    // out: nobody is there to catch it.
    void start(std::function<void()> work) {
        wait();
        if (!thread_.joinable()) try {
                thread_ = std::thread([this] { run(); });
            } catch (const std::exception&) {  // (none to be had, or no memory for one)
                return work();
            }
        {
            const std::lock_guard lock(mutex_);
            work_ = std::move(work);
            busy_.store(true, std::memory_order_relaxed);
        }
        asked_.notify_one();
    }
    bool busy() const { return busy_.load(std::memory_order_acquire); }
    void wait() {
        if (!busy()) return;
        std::unique_lock lock(mutex_);
        done_.wait(lock, [&] { return !busy(); });
    }

private:
    void run() {
        try {
            (void)raise_this_thread(ThreadRole::game);
        } catch (const std::exception&) {  // it goes on as it is
        }
        std::unique_lock lock(mutex_);
        for (;;) {
            asked_.wait(lock, [&] { return over_ || work_; });
            if (!work_) return;
            const auto work = std::exchange(work_, nullptr);
            lock.unlock();
            work();
            lock.lock();
            busy_.store(false, std::memory_order_release);
            done_.notify_one();
        }
    }

    std::mutex mutex_;
    std::condition_variable asked_, done_;
    std::function<void()> work_;
    std::atomic<bool> busy_{false};
    bool over_ = false;
    std::thread thread_;
};

}  // namespace qilin::host
