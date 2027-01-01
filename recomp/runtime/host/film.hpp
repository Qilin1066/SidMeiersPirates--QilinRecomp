// Films of the game (the menu's Display page): its last seconds, kept in memory until a key saves them, or one from a
// key's press to the next. Each picture shown is made a JPEG by threads of their own, and the file (gfx/avi.hpp) is
// written there too, so that the game goes on.
//
//   film.set(options);                        // what the player chose
//   if (film.due(now)) film.picture(...);     // after a picture was shown
//   film.sound(frames, count);                // the mix, on the mixing thread
//   film.stands_still();                      // the menu was open: the time isn't counted
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "avi.hpp"
#include "present.hpp"

namespace qilin::host {

class Film {
public:
    static constexpr uint32_t kSoundRate = 48000;
    static constexpr size_t kMostKept = size_t(384) << 20;  // of memory, whatever the seconds asked for
    using Clock = std::chrono::steady_clock;

    struct Options {
        bool last = false;  // the last seconds are kept
        uint32_t seconds = 15, rate = 30, lines = 720, quality = 90;
        bool sound = true;
        bool operator==(const Options&) const = default;
    };
    explicit Film(void (*tell)(std::string)) : tell_(tell) {}
    ~Film();
    Film(const Film&) = delete;
    Film& operator=(const Film&) = delete;

    void set(const Options& options);
    bool wants_sound() const { return on_ && options_.sound; }
    bool on() const { return on_; }
    bool recording() const { return recording_; }
    uint32_t lines() const { return options_.lines; }

    bool due(Clock::time_point now);  // a picture for the film is wanted now; counts the time
    void picture(gfx::Image image, double at);  // as it was at that time
    double time() const { return time_; }       // the film's, of the picture shown last
    std::pair<uint32_t, uint32_t> size();       // of the film being recorded, which it keeps; 0: none is
    void sound(const float* frames, uint32_t count);
    void stands_still();

    // The last seconds into that file, on a thread of its own; told as it is done. False: there are none yet.
    bool save(const std::filesystem::path& file);
    bool begin(const std::filesystem::path& file);
    void end();     // (told, once the file is whole)
    void finish();  // at the game's end: what was begun is whole on return

private:
    struct Picture {
        double at = 0;  // seconds of the film's time
        gfx::Image image;
        std::string jpeg;
        bool done = false;
    };
    using Kept = std::shared_ptr<Picture>;
    void start();
    void stop();
    void run();
    void write_ready(std::unique_lock<std::mutex>& lock);
    void trim();
    void close_file();
    void say(const std::filesystem::path& file, bool good) const;

    void (*const tell_)(std::string);
    Options options_;
    std::atomic<bool> on_{false}, recording_{false};
    bool ending_ = false, stopping_ = false;
    std::vector<std::thread> threads_;
    std::mutex mutex_;  // of all below
    std::condition_variable work_, idle_;
    std::deque<Kept> waiting_;  // to be made JPEGs
    std::deque<Kept> kept_;     // the last seconds
    size_t kept_bytes_ = 0, working_ = 0;
    double time_ = 0, next_ = 0;  // the film's time: that of the game's pictures
    Clock::time_point last_{};
    std::deque<int16_t> heard_;       // the last seconds' sound
    // The film being recorded.
    std::deque<Kept> to_write_;
    std::vector<int16_t> to_sound_;
    std::unique_ptr<gfx::Avi> file_;
    std::filesystem::path path_;
    double began_ = 0;
    uint32_t width_ = 0, height_ = 0, rate_ = 30;
    bool writing_ = false;
};

}  // namespace qilin::host
