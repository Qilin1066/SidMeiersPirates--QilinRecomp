#include "miles_record.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

#include "path.hpp"
#include "strf.hpp"

namespace qilin::host::win::mixer {

static_assert(std::endian::native == std::endian::little);

bool WavWriter::open(const std::filesystem::path& file, uint32_t rate) {
    file_.open(file, std::ios::binary | std::ios::trunc);
    rate_ = rate, frames_ = 0;
    if (file_) header();
    return bool(file_);
}
void WavWriter::header() {
    constexpr uint32_t kFrame = 8;
    const uint32_t data = uint32_t(std::min<uint64_t>(frames_ * kFrame, 0xFFFFFF00u));
    uint8_t h[56];
    const auto word = [&h](uint32_t at, uint32_t v) { std::memcpy(h + at, &v, 4); };
    std::memcpy(h, "RIFF", 4), word(4, data + 48), std::memcpy(h + 8, "WAVEfmt ", 8), word(16, 16);
    word(20, 3 | 2 << 16);  // floats, two channels
    word(24, rate_), word(28, rate_ * kFrame), word(32, kFrame | 32 << 16);
    std::memcpy(h + 36, "fact", 4), word(40, 4), word(44, uint32_t(frames_));
    std::memcpy(h + 48, "data", 4), word(52, data);
    file_.write(reinterpret_cast<const char*>(h), sizeof h);
}
void WavWriter::write(const float* frames, uint32_t count) {
    file_.write(reinterpret_cast<const char*>(frames), std::streamsize(count) * 8);
    frames_ += count;
}
void WavWriter::silence(uint64_t frames) {
    static const std::vector<float> none(2 * 4096);
    while (frames) {
        const uint32_t now = uint32_t(std::min<uint64_t>(frames, 4096));
        write(none.data(), now);
        frames -= now;
    }
}
void WavWriter::close() {
    if (!file_.is_open()) return;
    file_.seekp(0);
    header();  // with the length it came to
    file_.close();
}

bool Recorder::open(const std::filesystem::path& file, uint32_t rate, bool voices, std::string* why) {
    name_ = file, rate_ = rate, voices_ = voices;
    std::filesystem::path text = file;
    log_.open(text.replace_extension(".txt"), std::ios::binary | std::ios::trunc);
    if (mix_.open(file, rate) && log_) return true;
    *why = "the sound can't be written to " + utf8_path(file);
    return false;
}
void Recorder::log(uint64_t frame, const std::string& line) {
    log_ << strf("%llu ", static_cast<unsigned long long>(frame)) << line << '\n';
}
void Recorder::voice(uint64_t frame, uint32_t id, const float* frames, uint32_t count) {
    auto& v = files_[id];
    if (!v) {
        v = std::make_unique<Voice>();
        v->from = frame;
        std::filesystem::path name = name_;
        name.replace_filename(name_.stem().string() + strf("-%u.wav", id));
        v->file.open(name, rate_);
        log(frame, strf("voice-file %u", id));
    }
    v->file.silence(frame - v->from - v->file.frames());
    v->file.write(frames, count);
}
void Recorder::close() {
    files_.clear();
    mix_.close();
    log_.close();
}

}  // namespace qilin::host::win::mixer
