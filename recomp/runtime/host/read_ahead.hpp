// Files read before the game asks for them.
//
// A scene that loads opens dozens of small files of one folder, one after another, and waits for each: the sounds of a
// battle, the shaders. On a memory card or a hard disk that is most of the wait. The first one opened sends the rest of
// its folder here, and a thread reads them once from beginning to end, so that the system has them in its own cache
// when the game's turn comes. Nothing is kept and nothing is answered from here: what the game reads is always the
// file as it is then.
#pragma once

#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "path.hpp"

namespace qilin::host {

class ReadAhead {
public:
    ReadAhead() = default;
    ReadAhead(const ReadAhead&) = delete;
    ReadAhead& operator=(const ReadAhead&) = delete;
    // What hasn't been read by then isn't.
    ~ReadAhead() {
        {
            const std::lock_guard hold(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    void post(std::vector<std::filesystem::path> files) {
        if (files.empty()) return;
        {
            const std::lock_guard hold(mutex_);
            if (!thread_.joinable()) {
                try {
                    thread_ = std::thread([this] { run(); });
                } catch (const std::system_error&) {
                    return;  // the game reads them itself, as it would have
                }
            }
            for (std::filesystem::path& file : files) files_.push_back(std::move(file));
        }
        wake_.notify_all();
    }
    // Once everything posted is read.
    void wait() {
        std::unique_lock hold(mutex_);
        done_.wait(hold, [this] { return files_.empty() && !busy_; });
    }
    size_t files_read() {
        const std::lock_guard hold(mutex_);
        return read_;
    }

private:
    void run() {
        std::vector<char> bytes(size_t(64) << 10);
        std::unique_lock hold(mutex_);
        for (;;) {
            wake_.wait(hold, [this] { return stop_ || !files_.empty(); });
            if (stop_) return;
            const std::filesystem::path file = std::move(files_.front());
            files_.pop_front();
            busy_ = true;
            hold.unlock();
            std::FILE* const f = open_file(file, "rb");
            if (f) {
                std::setvbuf(f, nullptr, _IONBF, 0);
                while (std::fread(bytes.data(), 1, bytes.size(), f) == bytes.size()) {}
                std::fclose(f);
            }
            hold.lock();
            busy_ = false;
            if (f) ++read_;
            if (files_.empty()) done_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_, done_;
    std::deque<std::filesystem::path> files_;
    bool busy_ = false, stop_ = false;
    size_t read_ = 0;
    std::thread thread_;
};

}  // namespace qilin::host
