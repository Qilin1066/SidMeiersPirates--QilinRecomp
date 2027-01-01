// Things that take long to make and are needed a little later (graphics pipelines: 5 ms and more each, dozens where a
// scene begins): made by a few threads beside each other, from when they are asked for. Who needs one waits for it, and
// makes it itself if none of them has begun.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace qilin::gfx {

class MakeAhead {
public:
    class Work {
        friend class MakeAhead;
        std::function<void()> make_;
        std::exception_ptr error_;
        enum class At { asked, making, made } at_ = At::asked;
    };

    explicit MakeAhead(unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u)) : most_(threads) {}
    MakeAhead(const MakeAhead&) = delete;
    MakeAhead& operator=(const MakeAhead&) = delete;
    ~MakeAhead() {
        stop();
        for (std::thread& t : threads_) t.join();
    }

    std::shared_ptr<Work> ask(std::function<void()> make) {
        auto work = std::make_shared<Work>();
        work->make_ = std::move(make);
        {
            const std::lock_guard lock(mutex_);
            if (over_) return work;
            asked_.push_back(work);
            if (threads_.size() < most_ && threads_.size() < making_ + asked_.size()) try {
                    threads_.emplace_back([this] { run(); });
                } catch (const std::system_error&) {  // who needs it makes it
                }
        }
        wake_.notify_one();
        return work;
    }
    // Returns once it is made. What the making threw is thrown here.
    void need(Work& work) {
        std::unique_lock lock(mutex_);
        if (work.at_ == Work::At::asked) make(work, lock);
        made_.wait(lock, [&] { return work.at_ == Work::At::made; });
        if (work.error_) std::rethrow_exception(work.error_);
    }
    // No thread begins anything any more.
    void stop() {
        {
            const std::lock_guard lock(mutex_);
            over_ = true;
            asked_.clear();
        }
        wake_.notify_all();
    }
    bool idle() const {
        const std::lock_guard lock(mutex_);
        return making_ == 0;
    }

private:
    void make(Work& work, std::unique_lock<std::mutex>& lock) {
        work.at_ = Work::At::making;
        ++making_;
        lock.unlock();
        std::exception_ptr error;
        try {
            work.make_();
        } catch (...) {
            error = std::current_exception();
        }
        work.make_ = nullptr;
        lock.lock();
        --making_;
        work.error_ = error;
        work.at_ = Work::At::made;
        made_.notify_all();
    }
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            wake_.wait(lock, [&] { return over_ || !asked_.empty(); });
            if (over_) return;
            const auto work = std::move(asked_.front());
            asked_.pop_front();
            if (work->at_ == Work::At::asked) make(*work, lock);
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable wake_, made_;
    std::deque<std::shared_ptr<Work>> asked_;
    std::vector<std::thread> threads_;
    size_t most_, making_ = 0;
    bool over_ = false;
};

}  // namespace qilin::gfx
