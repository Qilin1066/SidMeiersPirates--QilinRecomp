#include "film.hpp"

#include <algorithm>
#include <cmath>
#include <system_error>
#include <utility>

#include "jpeg.hpp"
#include "path.hpp"

namespace qilin::host {
namespace {
constexpr size_t kMostWaiting = 12;  // pictures: a processor too slow for the film loses some, and the game none
int16_t sample(float v) { return int16_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767)); }
}  // namespace

Film::~Film() {
    finish();
    stop();
}

void Film::set(const Options& options) {
    if (options == options_ && on_ == (options.last || recording_)) return;
    std::unique_lock lock(mutex_);
    const bool other = options.rate != options_.rate || options.lines != options_.lines || options.sound != options_.sound || !options.last;
    if (recording_) {  // (the film under way keeps its size)
        options_.last = options.last, options_.seconds = options.seconds, options_.quality = options.quality;
    } else {
        options_ = options;
        if (other) kept_.clear(), heard_.clear(), kept_bytes_ = 0;
    }
    lock.unlock();
    if (options_.last || recording_) start();
    else stop();
}

void Film::start() {
    if (on_.exchange(true)) return;
    stopping_ = false, last_ = {}, next_ = time_;
    try {
        while (threads_.size() < 2) threads_.emplace_back([this] { run(); });
    } catch (const std::system_error&) {
        if (threads_.empty()) on_ = false;
    }
}
void Film::stop() {
    if (!on_.exchange(false)) return;
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    work_.notify_all();
    for (std::thread& t : threads_) t.join();
    threads_.clear();
    waiting_.clear(), kept_.clear(), heard_.clear(), kept_bytes_ = 0;
}

void Film::stands_still() { last_ = {}; }

bool Film::due(Clock::time_point now) {
    if (!on_) return false;
    if (!options_.last && !recording_) return stop(), false;  // (the film asked for is done)
    const std::lock_guard lock(mutex_);
    if (last_ != Clock::time_point{}) time_ += std::min(std::chrono::duration<double>(now - last_).count(), 5.0);
    last_ = now;
    if (time_ + 0.002 < next_) return false;
    next_ = std::max(next_ + 1.0 / double(options_.rate), time_ - 1.0 / double(options_.rate));
    return waiting_.size() < kMostWaiting;
}

std::pair<uint32_t, uint32_t> Film::size() {
    const std::lock_guard lock(mutex_);
    return recording_ && file_ ? std::pair(width_, height_) : std::pair(0u, 0u);
}

void Film::picture(gfx::Image image, double at) {
    if (!on_ || image.rgba.empty()) return;
    const std::lock_guard lock(mutex_);
    if (image.width != width_ || image.height != height_) {
        if (recording_ && file_) return;  // (asked for before the film began; those since have its size)
        kept_.clear(), heard_.clear(), kept_bytes_ = 0;
        width_ = image.width, height_ = image.height;
    }
    auto each = std::make_shared<Picture>();
    each->at = at, each->image = std::move(image);
    waiting_.push_back(each);
    if (options_.last) kept_.push_back(each);
    if (recording_ && !ending_) {
        if (!file_) {
            file_ = std::make_unique<gfx::Avi>(), began_ = at, rate_ = options_.rate;
            // (The picture was asked for a moment ago: the sound begins where it does.)
            if (const size_t since = size_t(std::max(time_ - at, 0.0) * kSoundRate) * 2; to_sound_.size() > since) to_sound_.erase(to_sound_.begin(), to_sound_.end() - std::ptrdiff_t(since));
            if (!file_->open(path_, width_, height_, rate_, options_.sound ? kSoundRate : 0)) {
                file_.reset(), recording_ = false;
                say(path_, false);
            }
        }
        if (file_) to_write_.push_back(each);
    }
    trim();
    work_.notify_one();
}

void Film::trim() {
    while (!kept_.empty() && (kept_.front()->at < time_ - double(options_.seconds) || kept_bytes_ > kMostKept)) {
        kept_bytes_ -= std::min(kept_bytes_, kept_.front()->jpeg.size());
        kept_.pop_front();
    }
}

void Film::sound(const float* frames, uint32_t count) {
    if (!on_ || !options_.sound) return;
    const std::lock_guard lock(mutex_);
    if (options_.last) {
        for (uint32_t k = 0; k < 2 * count; ++k) heard_.push_back(sample(frames[k]));
        const size_t most = size_t(options_.seconds + 2) * kSoundRate * 2;
        if (heard_.size() > most) heard_.erase(heard_.begin(), heard_.begin() + std::ptrdiff_t(heard_.size() - most));
    }
    if (recording_)
        for (uint32_t k = 0; k < 2 * count; ++k) to_sound_.push_back(sample(frames[k]));
}

void Film::run() {
    std::unique_lock lock(mutex_);
    for (;;) {
        work_.wait(lock, [&] { return stopping_ || !waiting_.empty(); });
        if (waiting_.empty()) return;
        const Kept each = waiting_.front();
        waiting_.pop_front();
        ++working_;
        const uint32_t quality = options_.quality;
        lock.unlock();
        std::string jpeg = gfx::jpeg(each->image.rgba.data(), each->image.width, each->image.height, std::min(quality, 82u));
        each->image = {};
        lock.lock();
        each->jpeg = std::move(jpeg), each->done = true;
        if (!kept_.empty() && kept_.front()->at <= each->at) kept_bytes_ += each->jpeg.size();
        write_ready(lock);
        --working_;
        idle_.notify_all();
    }
}

// What is there of the film being recorded, in order. (One thread at a time, and without the lock while it writes.)
void Film::write_ready(std::unique_lock<std::mutex>& lock) {
    if (writing_ || !file_) return;
    writing_ = true;
    while (!to_write_.empty() && to_write_.front()->done) {
        const Kept each = to_write_.front();
        to_write_.pop_front();
        const std::vector<int16_t> heard = std::exchange(to_sound_, {});
        const double at = each->at - began_;
        lock.unlock();
        // (Each picture at its time: one that was missed is the one before for longer.)
        while (file_->pictures() && double(file_->pictures()) / double(rate_) + 0.5 / double(rate_) < at) file_->picture({});
        if (double(file_->pictures()) / double(rate_) <= at + 1.0 / double(rate_)) file_->picture(each->jpeg);
        file_->sound(heard);
        lock.lock();
        if (file_->full()) ending_ = true;
    }
    if (ending_ && to_write_.empty()) close_file();
    writing_ = false;
}

void Film::close_file() {
    if (!file_) return;
    file_->sound(std::exchange(to_sound_, {}));
    const bool good = file_->pictures() && file_->close();
    file_.reset();
    recording_ = ending_ = false;
    say(path_, good);
}

void Film::say(const std::filesystem::path& file, bool good) const {
    const std::string name = utf8_path(file.filename());
    if (tell_) tell_(good ? "Film: films/" + name + " in the data folder." : "The film " + name + " couldn't be written: is the disk full?");
}

bool Film::save(const std::filesystem::path& file) {
    std::vector<Kept> pictures;
    std::vector<int16_t> heard;
    double end = 0;
    {
        const std::lock_guard lock(mutex_);
        if (!on_ || kept_.size() < 2) return false;
        pictures.assign(kept_.begin(), kept_.end()), heard.assign(heard_.begin(), heard_.end());
        end = time_;
        ++working_;
    }
    const uint32_t rate = options_.rate, width = width_, height = height_;
    const bool sounds = options_.sound;
    try {
        std::thread([this, file, pictures = std::move(pictures), heard = std::move(heard), end, rate, width, height, sounds] {
            const double from = pictures.front()->at;
            // The last of both belong together.
            const size_t samples = std::min(size_t((end - from) * kSoundRate) * 2, heard.size() & ~size_t(1));
            size_t at = heard.size() - samples;
            gfx::Avi avi;
            bool good = avi.open(file, width, height, rate, sounds ? kSoundRate : 0);
            for (const Kept& each : pictures) {
                {
                    std::unique_lock lock(mutex_);
                    (void)idle_.wait_for(lock, std::chrono::seconds(5), [&] { return each->done; });
                    if (!each->done) break;
                }
                const double when = each->at - from;
                while (avi.pictures() && (double(avi.pictures()) + 0.5) / double(rate) < when) avi.picture({});
                if (double(avi.pictures()) / double(rate) > when + 1.0 / double(rate) || avi.full()) continue;
                avi.picture(each->jpeg);
                const size_t next = std::min(heard.size(), heard.size() - samples + size_t(when * kSoundRate) * 2);
                if (next > at) avi.sound(std::span(heard).subspan(at, next - at)), at = next;
            }
            if (at < heard.size()) avi.sound(std::span(heard).subspan(at));
            good = avi.pictures() && avi.close() && good;
            say(file, good);
            const std::lock_guard lock(mutex_);
            --working_;
            idle_.notify_all();
        }).detach();
    } catch (const std::system_error&) {
        const std::lock_guard lock(mutex_);
        --working_;
        return false;
    }
    return true;
}

bool Film::begin(const std::filesystem::path& file) {
    if (recording_) return false;
    {
        const std::lock_guard lock(mutex_);
        recording_ = true, ending_ = false, path_ = file;
        to_write_.clear(), to_sound_.clear();
    }
    start();
    return on_;
}

void Film::end() {
    std::unique_lock lock(mutex_);
    if (!recording_) return;
    ending_ = true;
    if (!file_) recording_ = false;  // (not a picture since)
    else if (!writing_ && to_write_.empty()) close_file();
}

void Film::finish() {
    end();
    std::unique_lock lock(mutex_);
    (void)idle_.wait_for(lock, std::chrono::seconds(10), [&] { return waiting_.empty() && !working_ && !file_; });
}

}  // namespace qilin::host
