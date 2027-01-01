// A film as a file every player opens: JPEG pictures and plain sound in an .avi, written as they come. Our own writer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "file_store.hpp"
#include "path.hpp"

namespace qilin::gfx {

class Avi {
public:
    static constexpr uint64_t kMost = uint64_t(1900) << 20;  // (past two gigabytes an index like this one can't say where)

    Avi() = default;
    ~Avi() { (void)close(); }
    Avi(const Avi&) = delete;
    Avi& operator=(const Avi&) = delete;

    // `rate`: pictures a second; `sound`: frames of two 16-bit samples a second, 0 for a silent film.
    bool open(const std::filesystem::path& file, uint32_t width, uint32_t height, uint32_t rate, uint32_t sound) {
        file_ = open_file(file, "wb");
        width_ = width, height_ = height, rate_ = rate, sound_ = sound;
        pictures_ = 0, samples_ = 0, largest_ = 0, at_ = 0, index_.clear(), good_ = file_ != nullptr;
        put(header());
        return good_;
    }
    bool is_open() const { return file_ != nullptr; }
    uint32_t pictures() const { return pictures_; }
    uint64_t sound_frames() const { return samples_; }
    bool full() const { return at_ + 16 * index_.size() > kMost; }
    // A JPEG file's bytes; none: the last picture stays for another turn.
    void picture(std::string_view jpeg) {
        chunk("00dc", jpeg, 0x10);
        ++pictures_, largest_ = jpeg.size() > largest_ ? uint32_t(jpeg.size()) : largest_;
    }
    void sound(std::span<const int16_t> both) {
        if (!sound_ || both.empty()) return;
        std::string bytes;
        bytes.reserve(both.size() * 2);
        for (const int16_t v : both) bytes += char(uint16_t(v) & 255), bytes += char(uint16_t(v) >> 8);
        chunk("01wb", bytes, 0x10);
        samples_ += both.size() / 2;
    }
    // The index, and the numbers that are known only now. False: something couldn't be written.
    bool close() {
        if (!file_) return false;
        const uint64_t movie_end = at_;
        std::string index = "idx1";
        le32(index, uint32_t(16 * index_.size()));
        for (const Entry& e : index_) index += e.picture ? "00dc" : "01wb", le32(index, e.flags), le32(index, e.at), le32(index, e.size);
        put(index);
        const uint64_t end = at_;
        movie_ = uint32_t(movie_end - kHeader + 4), whole_ = uint32_t(end - 8);
        good_ = good_ && std::fseek(file_, 0, SEEK_SET) == 0;
        put(header());
        good_ = (std::fclose(file_) == 0) && good_;
        file_ = nullptr;
        return good_;
    }

private:
    struct Entry {
        bool picture = false;
        uint32_t flags = 0, at = 0, size = 0;
    };
    static constexpr uint32_t kHeader = 12 + 8 + 4 + 64 + (8 + 4 + 64 + 48) + (8 + 4 + 64 + 24) + 12;  // up to the first chunk

    static void le16(std::string& to, uint32_t v) { to += char(uint8_t(v)), to += char(uint8_t(v >> 8)); }
    static void le32(std::string& to, uint32_t v) { le16(to, v & 0xFFFF), le16(to, v >> 16); }
    void put(std::string_view bytes) {
        good_ = good_ && platform::write_bytes(file_, bytes.data(), bytes.size()) == bytes.size();
        at_ += bytes.size();
    }
    void chunk(const char* name, std::string_view bytes, uint32_t flags) {
        if (!file_) return;
        index_.push_back({name[1] == '0', flags, uint32_t(at_ - kHeader + 4), uint32_t(bytes.size())});
        std::string head = name;
        le32(head, uint32_t(bytes.size()));
        put(head), put(bytes);
        if (bytes.size() & 1) put(std::string_view("\0", 1));
    }
    std::string header() const {
        std::string h = "RIFF";
        le32(h, whole_), h += "AVI LIST";
        le32(h, kHeader - 12 - 8 - 12), h += "hdrlavih";
        le32(h, 56);
        for (const uint32_t v : {1000000 / (rate_ ? rate_ : 1), largest_ * rate_ + sound_ * 4, 0u, 0x10u | 0x100u, pictures_, 0u, sound_ ? 2u : 1u, largest_, width_, height_, 0u, 0u, 0u, 0u}) le32(h, v);
        h += "LIST";
        le32(h, 4 + 64 + 48), h += "strlstrh";
        le32(h, 56), h += "vidsMJPG";
        for (const uint32_t v : {0u, 0u, 0u, 1u, rate_, 0u, pictures_, largest_, 0xFFFFFFFFu, 0u}) le32(h, v);
        le16(h, 0), le16(h, 0), le16(h, width_), le16(h, height_);
        h += "strf";
        le32(h, 40), le32(h, 40), le32(h, width_), le32(h, height_), le16(h, 1), le16(h, 24), h += "MJPG";
        for (const uint32_t v : {width_ * height_ * 3, 0u, 0u, 0u, 0u}) le32(h, v);
        // (A silent film has the sound's place too, for nothing: a player passes over what it says to.)
        if (sound_) {
            h += "LIST";
            le32(h, 4 + 64 + 24), h += "strlstrh";
            le32(h, 56), h += "auds", h.append(4, '\0');
            for (const uint32_t v : {0u, 0u, 0u, 4u, sound_ * 4, 0u, uint32_t(samples_), sound_ * 4, 0xFFFFFFFFu, 4u}) le32(h, v);
            h.append(8, '\0');
            h += "strf";
            le32(h, 16), le16(h, 1), le16(h, 2), le32(h, sound_), le32(h, sound_ * 4), le16(h, 4), le16(h, 16);
        } else {
            h += "JUNK";
            le32(h, 4 + 64 + 24), h.append(4 + 64 + 24, '\0');
        }
        h += "LIST";
        le32(h, movie_), h += "movi";
        return h;
    }

    std::FILE* file_ = nullptr;
    uint32_t width_ = 0, height_ = 0, rate_ = 0, sound_ = 0, pictures_ = 0, largest_ = 0, movie_ = 4, whole_ = 0;
    uint64_t at_ = 0, samples_ = 0;
    std::vector<Entry> index_;
    bool good_ = false;
};

}  // namespace qilin::gfx
