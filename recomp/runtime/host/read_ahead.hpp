// Files read before the game asks for them.
//
// A scene that loads opens dozens of small files of one folder, one after another, and waits for each: the sounds of a
// battle, the shaders. On a memory card or a hard disk that is most of the wait. The first one opened sends the rest of
// its folder here, and a thread reads them once from beginning to end, so that the system has them in its own cache
// when the game's turn comes. Small files are kept as well, up to a limit, those asked for longest ago going first: the
// game opens the same 150 sounds again at every change of scene, and under a virus scanner or on a memory card each
// open takes longer than reading it.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "path.hpp"

namespace qilin::host {

class ReadAhead {
public:
    using Bytes = std::vector<uint8_t>;
    explicit ReadAhead(size_t most_kept = 0) : most_kept_(most_kept) {}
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
    // A file read before, whole; none if it isn't here or was of another size.
    std::shared_ptr<const Bytes> kept(const std::filesystem::path& file, uint64_t size) {
        const std::lock_guard hold(mutex_);
        const auto it = kept_.find(file);
        if (it == kept_.end() || it->second.bytes->size() != size) return nullptr;
        it->second.asked = ++asked_;
        return it->second.bytes;
    }
    // What is kept goes; files asked for from now on are read, and kept, again. (Who has one of them still has it.)
    void let_go() {
        const std::lock_guard hold(mutex_);
        kept_.clear(), kept_bytes_ = 0;
    }
    size_t files_read() {
        const std::lock_guard hold(mutex_);
        return read_;
    }

private:
    struct Kept {
        std::shared_ptr<const Bytes> bytes;
        uint64_t asked = 0;
    };
    void keep(const std::filesystem::path& file, std::shared_ptr<const Bytes> bytes) {
        if (!bytes || bytes->size() > most_kept_) return;
        if (const auto old = kept_.find(file); old != kept_.end()) kept_bytes_ -= old->second.bytes->size(), kept_.erase(old);
        while (kept_bytes_ + bytes->size() > most_kept_) {
            const auto oldest = std::min_element(kept_.begin(), kept_.end(), [](const auto& a, const auto& b) { return a.second.asked < b.second.asked; });
            kept_bytes_ -= oldest->second.bytes->size();
            kept_.erase(oldest);
        }
        kept_bytes_ += bytes->size();
        kept_[file] = {std::move(bytes), ++asked_};
    }
    void run() {
        std::vector<uint8_t> piece(size_t(64) << 10);
        std::unique_lock hold(mutex_);
        for (;;) {
            wake_.wait(hold, [this] { return stop_ || !files_.empty(); });
            if (stop_) return;
            const std::filesystem::path file = std::move(files_.front());
            files_.pop_front();
            busy_ = true;
            hold.unlock();
            std::FILE* const f = open_file(file, "rb");
            std::shared_ptr<Bytes> whole;
            if (f) {
                std::setvbuf(f, nullptr, _IONBF, 0);
                if (most_kept_) whole = std::make_shared<Bytes>();
                for (size_t n = piece.size(); n == piece.size();) {
                    n = std::fread(piece.data(), 1, piece.size(), f);
                    if (whole) whole->insert(whole->end(), piece.begin(), piece.begin() + std::ptrdiff_t(n));
                }
                if (std::ferror(f)) whole = nullptr;
                std::fclose(f);
                if (whole) whole->shrink_to_fit();
            }
            hold.lock();
            keep(file, std::move(whole));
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
    const size_t most_kept_;
    size_t kept_bytes_ = 0;
    uint64_t asked_ = 0;
    std::map<std::filesystem::path, Kept> kept_;
    std::thread thread_;
};

// The game's large archives and its music, read once from beginning to end while the disk has nothing else to do. A scene
// reads them some kilobytes here and there, which a hard disk or a memory card takes seconds over, where the system's
// cache takes none. A fast disk gains nothing: the first megabytes tell, and it ends there. `busy`: how long ago the game
// last read from the disk. How many bytes it read.
template <class Busy>
uint64_t read_while_idle(const std::vector<std::filesystem::path>& files, Busy busy, double fast = 600e6) {
    using Clock = std::chrono::steady_clock;
    constexpr size_t kPiece = size_t(1) << 20;
    constexpr uint64_t kTry = 24 * kPiece;
    std::vector<char> bytes(kPiece);
    uint64_t done = 0;
    bool judged = false;
    Clock::duration taken{};
    for (const std::filesystem::path& file : files) {
        std::FILE* const f = open_file(file, "rb");
        if (!f) continue;
        std::setvbuf(f, nullptr, _IONBF, 0);
        for (;;) {
            while (busy() < std::chrono::milliseconds(300)) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const auto began = Clock::now();
            const size_t n = std::fread(bytes.data(), 1, kPiece, f);
            taken += Clock::now() - began, done += n;
            if (!judged && done >= kTry) {
                judged = true;
                if (double(done) > fast * std::chrono::duration<double>(taken).count()) {
                    std::fclose(f);
                    return done;
                }
            }
            if (n < kPiece) break;
        }
        std::fclose(f);
    }
    return done;
}

}  // namespace qilin::host
