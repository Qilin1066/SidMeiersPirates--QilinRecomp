// The sound of a run, written down for the tests: the mix as it goes to the device, each voice's part of it by itself,
// and what was asked of the mixer, every line with the frame it holds from. In virtual time the same every run.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>

namespace qilin::host::win::mixer {

// A WAV file of 32-bit floats, stereo.
class WavWriter {
public:
    bool open(const std::filesystem::path& file, uint32_t rate);
    void write(const float* frames, uint32_t count);
    void silence(uint64_t frames);
    void close();
    uint64_t frames() const { return frames_; }
    ~WavWriter() { close(); }

private:
    void header();
    std::ofstream file_;
    uint32_t rate_ = 0;
    uint64_t frames_ = 0;
};

class Recorder {
public:
    // `file` for the mix, beside it file.txt, and with `voices` file-N.wav for each, from its first sound on.
    bool open(const std::filesystem::path& file, uint32_t rate, bool voices, std::string* why);
    void log(uint64_t frame, const std::string& line);
    void mix(const float* frames, uint32_t count) { mix_.write(frames, count); }
    void silence(uint64_t frames) { mix_.silence(frames); }
    bool voices() const { return voices_; }
    void voice(uint64_t frame, uint32_t id, const float* frames, uint32_t count);
    void close();

private:
    struct Voice {
        WavWriter file;
        uint64_t from = 0;
    };
    std::filesystem::path name_;
    uint32_t rate_ = 0;
    bool voices_ = false;
    WavWriter mix_;
    std::ofstream log_;
    std::map<uint32_t, std::unique_ptr<Voice>> files_;
};

}  // namespace qilin::host::win::mixer
