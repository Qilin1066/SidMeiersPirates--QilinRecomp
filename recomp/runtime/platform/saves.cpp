// The game's saves as a whole (see saves.hpp).
#include "saves.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <span>
#include <system_error>
#include <thread>
#include <utility>

#include "file_store.hpp"
#include "file_time.hpp"
#include "log.hpp"
#include "mods.hpp"
#include "path.hpp"
#include "save_shelf.hpp"

namespace qilin::platform::saves {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kPrefix = "pirates-saves-", kZip = ".zip";
constexpr int kHistory = 8;  // (earlier_saves.cpp's kKept)
constexpr std::string_view kChampions = "champ.ion";  // the Hall of Champions, beside the saves
constexpr uint64_t kMost = uint64_t(256) << 20;  // all the saves together: far past what a player has

char lower(char ch) { return ch >= 'A' && ch <= 'Z' ? char(ch - 'A' + 'a') : ch; }
std::string lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = lower(ch);
    return out;
}

void say(std::string* error, std::string why) {
    if (error) *error = std::move(why);
}

// ---- times
int64_t unix_time(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec) return 0;
    return std::chrono::floor<std::chrono::seconds>(qilin::unix_time(t)).count();
}
void set_unix_time(const fs::path& p, int64_t time) {
    if (time <= 0) return;
    std::error_code ec;
    const std::chrono::microseconds began = qilin::unix_time(fs::file_time_type{});  // (the file clock's beginning)
    fs::last_write_time(p,
                        fs::file_time_type(std::chrono::duration_cast<fs::file_time_type::duration>(
                            std::chrono::seconds(time) - began)),
                        ec);
}
std::tm local(int64_t time) {
    std::tm out{};
    const std::time_t t = std::time_t(time);
#if defined(_WIN32)
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
    return out;
}

// ---- names
bool is_utf8(std::string_view text) {
    for (size_t at = 0; at < text.size();) {
        const uint8_t lead = uint8_t(text[at]);
        const size_t more = lead < 0x80                   ? 0
                            : lead >= 0xC2 && lead < 0xE0 ? 1
                            : lead >= 0xE0 && lead < 0xF0 ? 2
                            : lead >= 0xF0 && lead < 0xF5 ? 3
                                                          : 9;
        if (more >= text.size() - at) return false;
        uint32_t c = more ? lead & (0x3Fu >> more) : lead;
        for (size_t k = 1; k <= more; ++k) {
            if ((uint8_t(text[at + k]) & 0xC0) != 0x80) return false;
            c = c << 6 | (uint8_t(text[at + k]) & 0x3Fu);
        }
        if ((more == 2 && c < 0x800) || (more == 3 && (c < 0x10000 || c > 0x10FFFF)) || (c >= 0xD800 && c < 0xE000))
            return false;
        at += more + 1;
    }
    return true;
}
// One name of a path that every host can have: not one that would leave the folder, or that a host reads as something else
// than a name (a drive, a stream, a device).
bool good_part(const std::string& part) {
    if (part.empty() || part.size() > 200 || part.find_first_not_of('.') == std::string::npos || part.back() == '.' || part.back() == ' ')
        return false;
    for (const char ch : part)
        if (uint8_t(ch) < 0x20 || std::string_view("<>:\"|?*").contains(ch)) return false;
    const std::string stem = lower(std::string_view(part).substr(0, part.find('.')));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return false;
    return !(stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '0' && stem[3] <= '9');
}
std::vector<std::string> parts_of(std::string_view name) {
    std::vector<std::string> parts;
    for (size_t at = 0; at <= name.size();) {
        const size_t end = std::min(name.find_first_of("/\\", at), name.size());
        parts.emplace_back(name.substr(at, end - at));
        at = end + 1;
    }
    return parts;
}
std::string joined(const std::vector<std::string>& parts, size_t first) {
    std::string out;
    for (size_t k = first; k < parts.size(); ++k) {
        if (!good_part(parts[k])) return {};
        out += (out.empty() ? "" : "/") + parts[k];
    }
    return out;
}
std::string any_name(std::string_view name) { return is_utf8(name) ? joined(parts_of(name), 0) : std::string(); }
// A path in an archive as the game's own, or "" for anything else: "<save>.pirates_savegame" without the folders
// above it, the Hall of Champions in the same way, or "Custom/..." (the player's flags and faces).
std::string own_name(std::string_view name) {
    if (!is_utf8(name)) return {};  // (a path made of it throws)
    const std::vector<std::string> parts = parts_of(name);
    size_t first = parts.size();
    if (is_save(parts.back()) || lower(parts.back()) == kChampions) {
        first = parts.size() - 1;
    } else {
        for (size_t k = 0; k + 1 < parts.size() && first == parts.size(); ++k)
            if (lower(parts[k]) == "custom") first = k;
    }
    return joined(parts, first);
}

// The file `name` under `folder`, each folder and the file itself by the
// name it has there, whatever its case.
fs::path place(const fs::path& folder, std::string_view name) {
    fs::path p = folder;
    for (size_t at = 0; at <= name.size();) {
        const size_t end = std::min(name.find('/', at), name.size());
        p = existing_any_case(p / native_path(name.substr(at, end - at)));
        at = end + 1;
    }
    return p;
}

// ---- the archive
uint32_t crc32(std::string_view bytes) {
    static constexpr auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t k = 0; k < 256; ++k) {
            uint32_t c = k;
            for (int bit = 0; bit < 8; ++bit) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[k] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (const char ch : bytes) c = table[(c ^ uint8_t(ch)) & 0xFF] ^ (c >> 8);
    return ~c;
}
void put16(std::string& out, uint32_t v) { out += char(v & 0xFF), out += char(v >> 8 & 0xFF); }
void put32(std::string& out, uint32_t v) { put16(out, v & 0xFFFF), put16(out, v >> 16); }
uint32_t get16(std::string_view in, size_t at) {
    return uint32_t(uint8_t(in[at])) | uint32_t(uint8_t(in[at + 1])) << 8;
}
uint32_t get32(std::string_view in, size_t at) { return get16(in, at) | get16(in, at + 2) << 16; }

// Lengths and distances as the format counts them: each code's first, and how many bits follow it.
constexpr std::array<uint16_t, 29> kLength{3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                           31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<uint8_t, 29> kLengthBits{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<uint16_t, 30> kDistance{1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                             193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
// Deflated data (RFC 1951), as other programs pack a .zip: `size` bytes of it into `out`. By the code's lengths, a bit
// at a time: a save takes some hundredths of a second.
class Inflate {
public:
    Inflate(std::string_view in, std::string& out, size_t size) : in_(in), out_(out), size_(size) {}
    bool run() {
        out_.clear();
        out_.reserve(size_);
        for (bool last = false; !last;) {
            last = bits(1) != 0;
            const uint32_t kind = bits(2);
            if (!(kind == 0 ? stored() : kind == 1 ? fixed() : kind == 2 && own())) return false;
        }
        return good_ && out_.size() == size_;
    }

private:
    struct Codes {
        std::array<uint16_t, 16> count{};
        std::array<uint16_t, 288> symbol{};
        // False: more codes than there are of these lengths.
        bool make(std::span<const uint8_t> lengths) {
            count = {};
            for (const uint8_t l : lengths) ++count[l];
            count[0] = 0;
            int left = 1;
            std::array<uint16_t, 16> at{};
            for (size_t l = 1; l < 16; ++l) {
                left = 2 * left - count[l];
                if (left < 0) return false;
                if (l < 15) at[l + 1] = uint16_t(at[l] + count[l]);
            }
            for (size_t k = 0; k < lengths.size(); ++k)
                if (lengths[k]) symbol[at[lengths[k]]++] = uint16_t(k);
            return true;
        }
    };
    uint32_t bits(uint32_t n) {
        while (held_ < n) {
            if (at_ == in_.size()) good_ = false;
            hold_ |= (at_ < in_.size() ? uint32_t(uint8_t(in_[at_++])) : 0u) << held_;
            held_ += 8;
        }
        const uint32_t v = hold_ & ((1u << n) - 1);
        hold_ >>= n, held_ -= n;
        return v;
    }
    uint32_t next(const Codes& codes) {
        // How many codes of this length stand before the one read so far, and how many shorter ones there are.
        uint32_t before = 0, shorter = 0;
        for (size_t l = 1; l < codes.count.size(); ++l) {
            before = 2 * before + bits(1);
            const uint32_t here = codes.count[l];
            if (before < here) return codes.symbol[shorter + before];
            before -= here, shorter += here;
        }
        good_ = false;
        return 0;
    }
    bool stored() {
        hold_ = 0, held_ = 0;
        if (in_.size() - at_ < 4) return false;
        const uint32_t n = get16(in_, at_);
        if ((n ^ get16(in_, at_ + 2)) != 0xFFFF || in_.size() - at_ - 4 < n || size_ - out_.size() < n) return false;
        out_ += in_.substr(at_ + 4, n);
        at_ += 4 + size_t(n);
        return true;
    }
    bool fixed() {
        std::array<uint8_t, 288> lengths;
        for (size_t k = 0; k < lengths.size(); ++k) lengths[k] = k < 144 ? 8 : k < 256 ? 9 : k < 280 ? 7 : 8;
        std::array<uint8_t, 30> far;
        far.fill(5);
        return literals_.make(lengths) && distances_.make(far) && codes();
    }
    bool own() {
        const size_t literals = bits(5) + 257, distances = bits(5) + 1, of_lengths = bits(4) + 4;
        if (literals > 286 || distances > 30) return false;
        static constexpr std::array<uint8_t, 19> kOrder{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        std::array<uint8_t, 320> lengths{};
        for (size_t k = 0; k < of_lengths; ++k) lengths[kOrder[k]] = uint8_t(bits(3));
        Codes packed;
        if (!packed.make(std::span(lengths).first(19))) return false;
        lengths = {};
        for (size_t k = 0; k < literals + distances;) {
            const uint32_t what = next(packed);
            if (!good_) return false;
            if (what < 16) {
                lengths[k++] = uint8_t(what);
                continue;
            }
            if (what == 16 && !k) return false;
            const uint8_t length = what == 16 ? lengths[k - 1] : uint8_t(0);
            const size_t times = what == 16 ? 3 + bits(2) : what == 17 ? 3 + bits(3) : 11 + bits(7);
            if (k + times > literals + distances) return false;
            for (size_t n = 0; n < times; ++n) lengths[k++] = length;
        }
        return literals_.make(std::span(lengths).first(literals)) && distances_.make(std::span(lengths).subspan(literals, distances)) && codes();
    }
    bool codes() {
        for (;;) {
            uint32_t what = next(literals_);
            if (!good_) return false;
            if (what == 256) return true;
            if (what < 256) {
                if (out_.size() == size_) return false;
                out_ += char(what);
                continue;
            }
            if ((what -= 257) >= kLength.size()) return false;
            const size_t n = kLength[what] + bits(kLengthBits[what]);
            const uint32_t far = next(distances_);
            if (!good_ || far >= kDistance.size()) return false;
            const size_t back = kDistance[far] + bits(far < 4 ? 0 : far / 2 - 1);
            if (!good_ || back > out_.size() || size_ - out_.size() < n) return false;
            for (size_t k = 0; k < n; ++k) out_ += out_[out_.size() - back];
        }
    }

    std::string_view in_;
    std::string& out_;
    size_t size_, at_ = 0;
    uint32_t hold_ = 0, held_ = 0;
    bool good_ = true;
    Codes literals_, distances_;
};
bool inflate(std::string_view in, std::string& out, size_t size) { return Inflate(in, out, size).run(); }

// The same way in, with the codes the format gives: a save takes up a tenth of its megabyte.
class Deflate {
public:
    static std::string of(std::string_view in) {
        Deflate d;
        d.put(1, 1), d.put(1, 2);  // the last block, with the fixed codes
        std::vector<uint32_t> newest(size_t(1) << kHashBits), before(kWindow);  // a place in `in`, plus one
        const auto enter = [&](size_t at) {
            uint32_t& first = newest[hash(in, at)];
            before[at % kWindow] = first, first = uint32_t(at + 1);
        };
        for (size_t at = 0; at < in.size();) {
            size_t length = 0, back = 0;
            if (in.size() - at >= 4) {
                const size_t most = std::min<size_t>(258, in.size() - at);
                uint32_t there = newest[hash(in, at)];
                for (int tries = 0; tries < 16 && there && at - (there - 1) < kWindow && length < most; ++tries) {
                    const size_t from = there - 1;
                    size_t n = 0;
                    while (n < most && in[from + n] == in[at + n]) ++n;
                    if (n > length) length = n, back = at - from;
                    const uint32_t next = before[from % kWindow];
                    if (next >= there) break;
                    there = next;
                }
            }
            if (length < 4) length = 1, d.literal(uint8_t(in[at]));
            else d.copy(uint32_t(length), uint32_t(back));
            for (const size_t end = at + length; at < end; ++at)
                if (in.size() - at >= 4) enter(at);
        }
        d.code(0, 7);  // the end
        if (d.held_) d.out_ += char(d.hold_ & 0xFF);
        return std::move(d.out_);
    }

private:
    static constexpr unsigned kHashBits = 15;
    static constexpr size_t kWindow = 32768;
    static size_t hash(std::string_view in, size_t at) { return get32(in, at) * 2654435761u >> (32 - kHashBits); }
    void put(uint32_t value, uint32_t n) {
        hold_ |= uint64_t(value) << held_, held_ += n;
        for (; held_ >= 8; held_ -= 8, hold_ >>= 8) out_ += char(hold_ & 0xFF);
    }
    void code(uint32_t value, uint32_t n) {  // (a code's first bit is its highest)
        uint32_t turned = 0;
        for (uint32_t k = 0; k < n; ++k) turned |= (value >> k & 1) << (n - 1 - k);
        put(turned, n);
    }
    void literal(uint32_t v) { v < 144 ? code(0x30 + v, 8) : code(0x190 + v - 144, 9); }
    // The last of `table`'s starts at or below `v`, and v past it in so many bits.
    template <size_t N>
    static size_t which(const std::array<uint16_t, N>& table, uint32_t v) {
        return size_t(std::ranges::upper_bound(table, v) - table.begin()) - 1;
    }
    void copy(uint32_t length, uint32_t back) {
        const size_t l = which(kLength, length), b = which(kDistance, back);
        l < 23 ? code(uint32_t(l) + 1, 7) : code(0xC0 + uint32_t(l) - 23, 8);
        put(length - kLength[l], kLengthBits[l]);
        code(uint32_t(b), 5);
        put(back - kDistance[b], b < 4 ? 0 : uint32_t(b) / 2 - 1);
    }
    std::string out_;
    uint64_t hold_ = 0;
    uint32_t held_ = 0;
};

uint32_t dos_time(int64_t time) {
    const std::tm t = local(time);
    if (time <= 0 || t.tm_year < 80 || t.tm_year > 207) return 0x00210000;  // 1980-01-01
    return uint32_t(t.tm_year - 80) << 25 | uint32_t(t.tm_mon + 1) << 21 | uint32_t(t.tm_mday) << 16 |
           uint32_t(t.tm_hour) << 11 | uint32_t(t.tm_min) << 5 | uint32_t(t.tm_sec / 2);
}
int64_t from_dos_time(uint32_t v) {
    std::tm t{};
    t.tm_year = int(v >> 25) + 80, t.tm_mon = int(v >> 21 & 15) - 1, t.tm_mday = int(v >> 16 & 31);
    t.tm_hour = int(v >> 11 & 31), t.tm_min = int(v >> 5 & 63), t.tm_sec = int(v & 31) * 2;
    t.tm_isdst = -1;
    return std::max<int64_t>(0, int64_t(std::mktime(&t)));
}

bool same(const std::vector<File>& a, const std::vector<File>& b) {
    return std::ranges::equal(a, b,
                              [](const File& x, const File& y) { return x.name == y.name && x.bytes == y.bytes; });
}
void sort(std::vector<File>& files) { std::ranges::sort(files, {}, &File::name); }

// (Windows: the files of the saves and the backups pass its 260 characters in a
// long data folder. For the system alone: what is shown and kept in a file is
// the path as it was given.)
fs::path long_form(const fs::path& folder) {
    std::error_code ec;
    const fs::path whole = fs::absolute(folder, ec);
    return ec ? folder : long_folder(whole);
}
bool unfinished(std::string_view name) {
    return name.starts_with(".qilin.tmp.write.");
}  // file_store.cpp's temporaries
// What a Mac puts beside each file, in a .zip and on a drive of another system: named as the file is, and none of it.
bool of_mac(std::string_view name) { return name.starts_with("._"); }
}  // namespace

bool is_save(std::string_view name) {
    const std::string l = lower(name);
    return l.size() > kSaveEnding.size() && l.ends_with(kSaveEnding);
}
std::string damage(std::string_view start, uint64_t size) {
    // The length of the line the list shows, the line (name|(difficulty)|place|date), and the world: a little over a
    // megabyte, whoever's it is.
    constexpr uint64_t kWorld = 1'000'000;
    constexpr uint32_t kLongestLine = 400;
    uint32_t line = 0;
    for (size_t k = 0; k < 4 && k < start.size(); ++k) line |= uint32_t(uint8_t(start[k])) << 8 * k;
    if (start.size() < 4 || line == 0 || line > kLongestLine || start.size() - 4 < std::min<uint64_t>(line, size - 4) ||
        std::ranges::count(start.substr(4, line), '|') < 3)
        return "it isn't a saved game";
    return size < line + kWorld ? "a part of it is missing" : "";
}
Title title(std::string_view start) {
    if (start.size() < 4 || !damage(start, uint64_t(1) << 40).empty()) return {};
    uint32_t line = 0;
    for (size_t k = 0; k < 4; ++k) line |= uint32_t(uint8_t(start[k])) << 8 * k;
    std::string_view rest = start.substr(4, line);
    std::array<std::string, 4> part;  // captain, (difficulty), place, date
    for (size_t k = 0; k < part.size(); ++k) {
        const size_t cut = k + 1 < part.size() ? rest.find('|') : std::string_view::npos;
        for (const char each : rest.substr(0, cut)) {
            // (Code page 1252, whose letters are Latin-1's.)
            const uint8_t c = uint8_t(each);
            if (c >= 0xA0) part[k] += char(0xC0 | c >> 6), part[k] += char(0x80 | (c & 0x3F));
            else if (c >= 0x20 && c < 0x80) part[k] += char(c);
        }
        rest = cut == std::string_view::npos ? std::string_view() : rest.substr(cut + 1);
    }
    return {std::move(part[0]), std::move(part[2]), std::move(part[3])};
}
std::vector<Listed> listed(const fs::path& folder) {
    std::vector<Listed> out;
    std::error_code ec;
    for (fs::directory_iterator it(long_form(folder), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string file = utf8_path(it->path().filename());
        std::error_code entry;
        if (!is_save(file) || !it->is_regular_file(entry)) continue;
        Listed one;
        one.name = file.substr(0, file.size() - kSaveEnding.size());
        one.time = unix_time(it->path());
        const std::tm at = local(one.time);
        char when[32];
        if (std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", &at)) one.when = when;
        std::string start(512, '\0');
        std::FILE* const f = open_file(it->path(), "rb");
        start.resize(f ? std::fread(start.data(), 1, start.size(), f) : 0);
        if (f) std::fclose(f);
        const uint64_t size = it->file_size(entry);
        one.damage = !f || entry ? "it can't be read" : damage(start, size);
        one.title = title(start);
        out.push_back(std::move(one));
    }
    std::ranges::sort(out, [](const Listed& a, const Listed& b) { return a.time != b.time ? a.time > b.time : a.name < b.name; });
    return out;
}
fs::path game_folder(const fs::path& data) { return data / "documents" / "My Games" / "Pirates"; }

bool collect(const fs::path& given, std::vector<File>& files, std::string* error) {
    const fs::path folder = long_form(given);
    files.clear();
    uint64_t total = 0;
    const auto failed = [&](const fs::path& at, const std::string& why) {
        say(error, utf8_path(at.filename()) + " can't be read" + (why.empty() ? "" : " (" + why + ")"));
        files.clear();
        return false;
    };
    const auto take = [&](const fs::directory_entry& e) {
        std::error_code entry;
        if (!e.is_regular_file(entry) || unfinished(utf8_path(e.path().filename())) || of_mac(utf8_path(e.path().filename()))) return true;
        File f;
        f.name = own_name(utf8_path(e.path().lexically_relative(folder)));
        if (f.name.empty()) return true;
        total += e.file_size(entry);
        if (entry || total > kMost) return failed(e.path(), entry ? entry.message() : "the saves' folder is too large");
        if (!read_file_waiting(e.path(), f.bytes)) return failed(e.path(), "");
        f.time = unix_time(e.path());
        files.push_back(std::move(f));
        return true;
    };
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return true;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (!take(*it)) return false;
    if (ec) return failed(folder, ec.message());
    const fs::path custom = place(folder, "Custom");
    if (fs::is_directory(custom, ec))
        for (fs::recursive_directory_iterator it(custom, ec), end; !ec && it != end; it.increment(ec))
            if (!take(*it)) return false;
    if (ec && ec != std::errc::no_such_file_or_directory) return failed(custom, ec.message());
    sort(files);
    return true;
}

std::vector<Save> list(const std::vector<File>& files) {
    std::vector<Save> out;
    for (const File& f : files)
        if (is_save(f.name))
            out.push_back({f.name.substr(0, f.name.size() - kSaveEnding.size()), f.bytes.size(), f.time});
    return out;
}

std::string pack(const std::vector<File>& files) {
    std::string out, directory;
    for (const File& f : files) {
        const uint32_t at = uint32_t(out.size()), crc = crc32(f.bytes), when = dos_time(f.time),
                       size = uint32_t(f.bytes.size());
        const std::string small = Deflate::of(f.bytes);
        const bool packed = small.size() < f.bytes.size();
        const std::string& held = packed ? small : f.bytes;
        std::string common;
        put16(common, 0x0800);          // the name is UTF-8
        put16(common, packed ? 8 : 0);  // deflated, or stored
        put32(common, when);
        put32(common, crc);
        put32(common, uint32_t(held.size()));
        put32(common, size);
        put16(common, uint32_t(f.name.size()));
        put16(common, 0);
        out += "PK\3\4";
        put16(out, 20);
        out += common + f.name + held;
        directory += "PK\1\2";
        put16(directory, 20);
        put16(directory, 20);
        directory += common;
        put16(directory, 0), put16(directory, 0), put16(directory, 0);
        put32(directory, 0);
        put32(directory, at);
        directory += f.name;
    }
    const uint32_t at = uint32_t(out.size());
    out += directory;
    out += "PK\5\6";
    put32(out, 0);
    put16(out, uint32_t(files.size())), put16(out, uint32_t(files.size()));
    put32(out, uint32_t(directory.size()));
    put32(out, at);
    put16(out, 0);
    return out;
}

static std::optional<std::vector<File>> unpacked(std::string_view in, std::string (*name_of)(std::string_view), uint64_t most, std::string* error) {
    const auto fail = [&](const char* why) {
        say(error, why);
        return std::nullopt;
    };
    // The end record, within the last 64 KB (a comment may follow it).
    size_t end = in.size() < 22 ? std::string_view::npos : in.rfind("PK\5\6", in.size() - 22);
    if (end == std::string_view::npos || in.size() - end > 22 + 0xFFFF)
        return fail("it isn't a .zip file, or its end is missing");
    const uint32_t count = get16(in, end + 10);
    size_t at = get32(in, end + 16);
    std::vector<File> files;
    uint64_t total = 0;
    for (uint32_t k = 0; k < count; ++k) {
        if (at > end || end - at < 46 || in.substr(at, 4) != "PK\1\2") return fail("the .zip file is damaged");
        const uint32_t method = get16(in, at + 10), when = get32(in, at + 12), crc = get32(in, at + 16),
                       size = get32(in, at + 24), packed = get32(in, at + 20), name_size = get16(in, at + 28),
                       extra = get16(in, at + 30), comment = get16(in, at + 32), local_at = get32(in, at + 42);
        if (end - at - 46 < name_size) return fail("the .zip file is damaged");
        File f;
        f.name = name_of(in.substr(at + 46, name_size));
        at += size_t(46) + name_size + extra + comment;
        if (f.name.empty()) continue;  // a folder's entry, or not the game's
        if (const size_t slash = f.name.rfind('/'); of_mac(std::string_view(f.name).substr(slash == std::string::npos ? 0 : slash + 1))) continue;
        if (get16(in, at - comment - extra - name_size - 46 + 8) & 1) return fail("the .zip file has a password");
        if (method != 0 && method != 8) return fail("the .zip file is packed in a way that can't be read here: unpack it, and give the folder instead");
        if (local_at > in.size() || in.size() - local_at < 30 || in.substr(local_at, 4) != "PK\3\4")
            return fail("the .zip file is damaged");
        const size_t body = size_t(local_at) + 30 + get16(in, local_at + 26) + get16(in, local_at + 28);
        if (body > in.size() || in.size() - body < packed || (total += size) > most || (method == 0 && packed != size))
            return fail("the .zip file is damaged");
        if (method == 0) f.bytes = in.substr(body, size);
        else if (!inflate(in.substr(body, packed), f.bytes, size)) return fail("the .zip file is damaged");
        if (crc32(f.bytes) != crc) return fail("the .zip file is damaged: a file's checksum is wrong");
        f.time = from_dos_time(when);
        files.push_back(std::move(f));
    }
    sort(files);
    if (std::ranges::adjacent_find(files, {}, &File::name) != files.end())
        return fail("the .zip file holds a file twice");
    return files;
}
std::optional<std::vector<File>> unpack(std::string_view in, std::string* error) {
    auto files = unpacked(in, own_name, kMost, error);
    if (files && files->empty()) say(error, "it holds no saves of this game"), files.reset();
    return files;
}
std::optional<std::vector<File>> unzip(std::string_view in, std::string* error) {
    return unpacked(in, any_name, uint64_t(2) << 30, error);
}

std::optional<std::vector<File>> open(const fs::path& given, std::string* error) {
    const fs::path source = long_form(given);
    std::error_code ec;
    if (!fs::is_directory(source, ec)) {
        std::string bytes;
        if (!read_file(source, bytes)) {
            say(error, fs::exists(source, ec) ? "it can't be read" : "there's no such file or folder");
            return std::nullopt;
        }
        if (is_save(utf8_path(source.filename()))) {  // one save by itself
            File f;
            f.name = own_name(utf8_path(source.filename()));
            f.bytes = std::move(bytes);
            f.time = unix_time(source);
            if (f.name.empty()) return say(error, "its name can't be a save's"), std::nullopt;
            return std::vector<File>{std::move(f)};
        }
        return unpack(bytes, error);
    }
    for (const fs::path& folder : {source, game_folder(source), source / "My Games" / "Pirates"}) {
        std::vector<File> files;
        if (!collect(folder, files, error)) return std::nullopt;
        if (!list(files).empty()) return files;
    }
    say(error, "it holds no saves of this game (files ending in .pirates_savegame)");
    return std::nullopt;
}

bool restore(const fs::path& given_folder, const std::vector<File>& files, std::string* error) {
    const fs::path folder_of = long_form(given_folder);
    struct Before {
        fs::path path;
        std::optional<std::string> bytes;  // none: it wasn't there
        int64_t time = 0;
    };
    std::vector<Before> done;
    std::vector<fs::path> made;  // folders, the outer ones first
    const auto undo = [&] {
        for (const Before& b : done) {
            std::error_code ec;
            if (!b.bytes)
                fs::remove(b.path, ec);
            else if (atomic_write(b.path, *b.bytes))
                set_unix_time(b.path, b.time);
        }
        // (One with something in it stays.)
        for (auto it = made.rbegin(); it != made.rend(); ++it) {
            std::error_code ec;
            fs::remove(*it, ec);
        }
    };
    for (const File& f : files) {
        Before b;
        b.path = place(folder_of, f.name);
        std::error_code ec;
        const size_t before = made.size();
        for (fs::path folder = b.path.parent_path(); folder.has_relative_path() && !fs::exists(folder, ec);
             folder = folder.parent_path())
            made.push_back(folder);
        std::reverse(made.begin() + std::ptrdiff_t(before), made.end());
        fs::create_directories(b.path.parent_path(), ec);
        if (fs::exists(b.path, ec)) {
            if (lower(f.name) == kChampions && fs::file_size(b.path, ec) >= f.bytes.size() && !ec) continue;  // (who earned a place since keeps it)
            std::string bytes;
            if (!read_file(b.path, bytes)) {
                say(error, f.name + " can't be read, so it isn't replaced");
                undo();
                return false;
            }
            b.time = unix_time(b.path);
            b.bytes = std::move(bytes);
        }
        if (!atomic_write(b.path, f.bytes)) {
            say(error, f.name + " can't be written (a full or read-only disk?)");
            undo();
            return false;
        }
        set_unix_time(b.path, f.time);
        done.push_back(std::move(b));
    }
    return true;
}

fs::path backup_folder(const fs::path& data) { return data / "save-backups"; }

// ---- The history of each save.
fs::path history_of(const fs::path& data, const fs::path& save) {
    const fs::path below = save.lexically_normal().lexically_relative((data / "documents").lexically_normal());
    if (below.empty() || *below.begin() == ".." || *below.begin() == ".") return {};
    return long_form(data) / "save-history" / below;
}
// Which of the copies the next one takes the room of: a free number, one of over two months ago, else the one whose
// neighbours are closest together for their age. So whoever saves ten times in an hour still has a state of yesterday.
static int to_drop(const fs::path& history) {
    std::array<int64_t, kHistory + 1> age{};
    const int64_t today = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    for (int n = 1; n <= kHistory; ++n) {
        const int64_t at = unix_time(history / (std::to_string(n) + ".bin"));
        if (!at) return n;
        age[size_t(n)] = std::max(age[size_t(n - 1)], today - at);  // (a clock set back: no younger than the one before)
    }
    if (age[kHistory] > 60 * 86400) return kHistory;
    int which = 2;
    double least = 2;
    for (int n = 2; n < kHistory; ++n) {
        const double older = double(age[size_t(n + 1)]), gap = older - double(age[size_t(n - 1)]);
        if (const double part = gap / (older + 60); part < least) least = part, which = n;
    }
    return which;
}
bool keep_history(const fs::path& data, const fs::path& save) {
    std::error_code ec;
    if (!fs::exists(save, ec)) return true;
    const fs::path history = history_of(data, save);
    if (history.empty()) return true;
    if (fs::file_size(save, ec) == 0) return true;  // (nothing to go back to)
    fs::create_directories(history, ec);
    const fs::path next = history / "next.bin";
    if (ec || !atomic_copy(save, next)) return false;
    const int gone = to_drop(history);
    fs::remove(history / (std::to_string(gone) + ".bin"), ec);
    for (int n = gone - 1; n >= 1; --n)
        fs::rename(history / (std::to_string(n) + ".bin"), history / (std::to_string(n + 1) + ".bin"), ec);
    fs::rename(next, history / "1.bin", ec);
    return !ec;
}

fs::path being_written(const fs::path& save) {
    fs::path p = save;
    return p += ".saving";
}
bool put_in_place(const fs::path& data, const fs::path& save) {
    const fs::path written = being_written(save);
    if (!keep_history(data, save)) log_error("qilin_run: the save before this one couldn't be kept in save-history\n");
    if (is_save(utf8_path(save.filename()))) made_with(data, utf8_path(save.stem()), mods::running());
    // (Another program may hold the old one for a moment: a virus scanner, a backup.)
    for (int tries = 0; tries < 20; ++tries) {
        std::error_code ec;
        fs::rename(written, save, ec);
        if (!ec) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (atomic_copy(written, save)) {
        std::error_code ec;
        fs::remove(written, ec);
        return true;
    }
    // Under a name of its own, where the game lists it.
    fs::path beside = save.parent_path() / (save.stem().native() + fs::path(" (new)").native());
    beside += save.extension();
    std::error_code ec;
    fs::rename(written, beside, ec);
    tell("The save " + utf8_path(save.stem()) + " is held by another program" +
         (ec ? ", and the new one couldn't be kept." : ": the new one is " + utf8_path(beside.stem()) + "."));
    return false;
}
void mend(const fs::path& data) {
    const fs::path folder = long_form(game_folder(data));
    const auto start_of = [](const fs::path& file, uint64_t* size) {
        std::string start(512, '\0');
        std::error_code ec;
        *size = fs::file_size(file, ec);
        std::FILE* const f = ec ? nullptr : open_file(file, "rb");
        start.resize(f ? std::fread(start.data(), 1, start.size(), f) : 0);
        if (f) std::fclose(f);
        return std::pair(f != nullptr, start);
    };
    std::vector<fs::path> broken;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = utf8_path(it->path().filename());
        uint64_t size = 0;
        if (!is_save(name) || of_mac(name)) continue;
        // (One another program holds can't be read: that is no damage.)
        if (const auto [read, start] = start_of(it->path(), &size); read && !damage(start, size).empty()) broken.push_back(it->path());
    }
    for (const fs::path& save : broken) {
        File good;
        const fs::path history = history_of(data, game_folder(data) / save.filename());
        for (int n = 1; n <= kHistory && good.bytes.empty() && !history.empty(); ++n) {
            const fs::path copy = history / (std::to_string(n) + ".bin");
            uint64_t size = 0;
            if (const auto [read, start] = start_of(copy, &size); !read || !damage(start, size).empty() || !read_file(copy, good.bytes)) good.bytes.clear();
            else good.time = unix_time(copy);
        }
        const std::string name = utf8_path(save.filename());
        for (const Backup& b : good.bytes.empty() ? backups(backup_folder(data)) : std::vector<Backup>()) {
            std::string packed;
            if (!read_file(long_form(b.file), packed)) continue;
            auto files = unpack(packed, nullptr);
            if (!files) continue;
            const auto it = std::ranges::find(*files, name, &File::name);
            if (it == files->end() || !damage(std::string_view(it->bytes).substr(0, 512), it->bytes.size()).empty()) continue;
            good = std::move(*it);
            break;
        }
        if (good.bytes.empty()) continue;  // (the game's list leaves it out, and says so)
        std::string was;
        if (!read_file(save, was) || (!was.empty() && keep_aside(save, ".damaged", was).empty()) || !atomic_write(save, good.bytes)) continue;
        set_unix_time(save, good.time);
        const std::tm at = local(good.time);
        char when[32] = "";
        (void)std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", &at);
        tell("The save " + utf8_path(save.stem()) + " was damaged: it is as it was on " + when + ".");
    }
}
size_t remove_unfinished(const fs::path& data) {
    std::vector<fs::path> found;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(long_form(data) / "documents", ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = utf8_path(it->path().filename());
        if (std::error_code entry; !it->is_regular_file(entry)) continue;
        if (unfinished(name) || (name.ends_with(".saving") && is_save(name.substr(0, name.size() - 7))))
            found.push_back(it->path());
    }
    return size_t(std::ranges::count_if(found, [](const fs::path& p) {
        std::error_code gone;
        return fs::remove(p, gone);
    }));
}

// ---- What the player is told while the game runs.
namespace {
std::mutex g_notes_mutex;
std::vector<std::string>& notes() {
    static auto& all = *new std::vector<std::string>;  // (a save may be closed as the process ends)
    return all;
}
}  // namespace
void tell(std::string note) {
    log_error("qilin_run: %s\n", note.c_str());
    const std::lock_guard lock(g_notes_mutex);
    notes().push_back(std::move(note));
}
std::vector<std::string> take_notes() {
    const std::lock_guard lock(g_notes_mutex);
    return std::exchange(notes(), {});
}

// ---- What the game keeps beside the saves.
void look_after_game_files(const fs::path& data) {
    const fs::path folder = long_form(game_folder(data)), copies = long_form(data) / "kept-files";
    for (const std::string_view name : {std::string_view("Config.ini"), std::string_view("KeyMap.ini"), kChampions}) {
        const fs::path file = place(folder, name), copy = copies / native_path(name);
        std::string bytes, kept;
        std::error_code ec;
        if (!fs::exists(file, ec) || !read_file_waiting(file, bytes)) continue;
        (void)read_file(copy, kept);
        const bool text = name.ends_with(".ini");
        if (!(text ? bytes.empty() || bytes.contains('\0') : bytes.size() < kept.size())) {
            fs::create_directories(copies, ec);
            if (bytes != kept) (void)atomic_write(copy, bytes);
        } else if (!kept.empty() && atomic_write(file, kept)) {
            tell(std::string(name) + " was damaged, by a crash or a power cut: it is as it was at the start before.");
        }
    }
}

// ---- The original game's saves.
std::vector<fs::path> original_folders(const fs::path& documents, const fs::path& game) {
    std::vector<fs::path> out;
    std::vector<std::string> names = {"Sid Meier's Pirates!"};
    if (game.has_filename()) names.push_back(utf8_path(game.filename()));
    for (const std::string& name : names) {
        const fs::path folder = existing_any_case(documents / "My Games" / native_path(name));
        std::vector<File> files;
        if (std::ranges::find(out, folder) == out.end() && collect(folder, files, nullptr) && !list(files).empty())
            out.push_back(folder);
    }
    return out;
}
std::vector<fs::path> wine_documents(const fs::path& home, const fs::path& game) {
    std::vector<fs::path> drives, out;
    for (fs::path at = game; at.has_relative_path(); at = at.parent_path())
        if (at.filename() == "drive_c") drives.push_back(at);
    const auto inside = [](const fs::path& folder, auto&& take) {
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) take(it->path());
    };
    const auto prefix = [&](const fs::path& p) { drives.push_back(p / "drive_c"); };
    if (!home.empty()) {
        prefix(home / ".wine");
        for (const char* each : {"Games", "Games/Heroic/Prefixes", "Games/Heroic/Prefixes/default", ".cxoffice", ".local/share/bottles/bottles",
                                 ".var/app/com.usebottles.bottles/data/bottles/bottles", "Library/Application Support/CrossOver/Bottles"})
            inside(home / each, prefix);
        for (const char* each : {".local/share/Steam", ".steam/steam", ".var/app/com.valvesoftware.Steam/.local/share/Steam"})
            inside(home / each / "steamapps/compatdata", [&](const fs::path& p) { prefix(p / "pfx"); });
    }
    std::error_code ec;
    for (const fs::path& drive : drives) {
        if (!fs::is_directory(drive / "users", ec)) continue;
        inside(drive / "users", [&](const fs::path& user) {
            for (const char* each : {"Documents", "My Documents"}) {
                const fs::path real = fs::canonical(user / each, ec);  // (one may be a link to the other, or to the home's)
                if (!ec && std::ranges::find(out, real) == out.end()) out.push_back(real);
            }
        });
    }
    return out;
}
std::optional<size_t> import_new(const fs::path& from, const fs::path& data, std::string* error) {
    auto files = open(from, error);
    if (!files) return std::nullopt;
    const fs::path to = game_folder(data);
    std::erase_if(*files, [&](const File& f) {
        std::error_code ec;
        return fs::exists(place(long_form(to), f.name), ec);
    });
    if (!restore(to, *files, error)) return std::nullopt;
    return list(*files).size();
}

std::optional<size_t> import_beside(std::vector<File> files, const fs::path& data, std::string* error) {
    const fs::path to = game_folder(data);
    std::error_code ec;
    std::erase_if(files, [&](File& f) {
        const auto taken = [&] { return fs::exists(place(long_form(to), f.name), ec); };
        if (!taken()) return false;
        std::string there;
        if (!is_save(f.name) || (read_file(place(long_form(to), f.name), there) && there == f.bytes)) return true;
        const std::string stem = f.name.substr(0, f.name.size() - kSaveEnding.size());
        for (int n = 2; n < 100 && taken(); ++n) f.name = stem + " (" + std::to_string(n) + ")" + std::string(kSaveEnding);
        return taken();
    });
    if (!restore(to, files, error)) return std::nullopt;
    return list(files).size();
}

// Whether back_up made that name itself. "... before the boss.zip" or "... - Copy.zip" is the player's: listed, never deleted.
static bool made_here(const fs::path& file) {
    const std::string name = utf8_path(file.filename());
    const std::string after = name.substr(kPrefix.size() + 15, name.size() - kPrefix.size() - 15 - kZip.size());
    return after.empty() ||
           (after.size() == 3 && after[0] == '_' && after.find_first_not_of("0123456789", 1) == std::string::npos);
}

static int64_t now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
static std::string stamp(int64_t time) {  // "20261222-142530", local
    const std::tm t = local(time);
    char text[32];
    return std::strftime(text, sizeof text, "%Y%m%d-%H%M%S", &t) ? text : "";
}
// The stamp a second after that one, "" for one that is no date.
static std::string second_after(const std::string& text) {
    int year = 0, hour = 0, minute = 0, second = 0;
    unsigned month = 0, date = 0;
    if (std::sscanf(text.c_str(), "%4d%2u%2u-%2d%2d%2d", &year, &month, &date, &hour, &minute, &second) != 6) return {};
    const std::chrono::year_month_day whole{std::chrono::year(year), std::chrono::month(month), std::chrono::day(date)};
    if (!whole.ok() || hour > 23 || minute > 59 || second > 59) return {};
    const auto next = std::chrono::sys_days(whole) + std::chrono::seconds(hour * 3600 + minute * 60 + second + 1);
    const std::chrono::year_month_day on{std::chrono::floor<std::chrono::days>(next)};
    const auto left = int((next - std::chrono::sys_days(on)).count());
    if (int(on.year()) > 9999) return {};
    char out[32];
    std::snprintf(out, sizeof out, "%04d%02u%02u-%02d%02d%02d", int(on.year()), unsigned(on.month()),
                  unsigned(on.day()), left / 3600, left / 60 % 60, left % 60);
    return out;
}

std::vector<Backup> backups(const fs::path& folder) {
    std::vector<Backup> out;
    std::error_code ec;
    for (fs::directory_iterator it(long_form(folder), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = utf8_path(it->path().filename());
        // "pirates-saves-20261222-142530.zip", with "_02" after the time for a second one within the second.
        if (!name.starts_with(kPrefix) || !name.ends_with(kZip) || name.size() < kPrefix.size() + 15 + kZip.size())
            continue;
        const std::string t = name.substr(kPrefix.size(), 15);
        if (t[8] != '-' || std::ranges::count_if(t, [](char ch) { return ch >= '0' && ch <= '9'; }) != 14) continue;
        std::string when = t;
        // One named by a clock that ran ahead (or after such a one: back_up) is dated by when it was written.
        if (const auto written = it->last_write_time(ec); !ec && t > stamp(now() + 60))
            when = std::min(t, stamp(std::chrono::floor<std::chrono::seconds>(qilin::unix_time(written)).count()));
        ec.clear();
        out.push_back({folder / it->path().filename(), when.substr(0, 4) + "-" + when.substr(4, 2) + "-" +
                                                           when.substr(6, 2) + " " + when.substr(9, 2) + ":" +
                                                           when.substr(11, 2)});
    }
    std::ranges::sort(
        out, [](const Backup& a, const Backup& b) { return a.file.filename().native() > b.file.filename().native(); });
    return out;
}

bool back_up(const fs::path& folder, const std::vector<File>& files, size_t keep, fs::path* made, std::string* error,
             const fs::path& spare) {
    if (made) made->clear();
    if (list(files).empty()) return true;
    std::vector<Backup> before = backups(folder);
    std::string when = stamp(now());
    const auto has_these = [&](const Backup& b) {
        std::string bytes;
        if (!read_file(long_form(b.file), bytes)) return false;
        const auto its = unpack(bytes, nullptr);
        return its && same(*its, files);
    };
    if (!before.empty() && has_these(before.front())) return true;
    // The names give the order, and are in local time: in the hour that comes twice as summer time ends, or after a
    // clock set back, a new one named by the clock came behind the older ones, was offered as older, and went first.
    // It is named after the newest instead (which stands at its own date: backups).
    if (!before.empty())
        if (const std::string first = utf8_path(before.front().file.filename()).substr(kPrefix.size(), 15);
            first > when)
            if (const std::string next = second_after(first); !next.empty()) when = next;
    std::error_code ec;
    fs::create_directories(long_form(folder), ec);
    const std::string archive = pack(files);
    fs::path file;
    bool ok = false;
    // Within the second of the newest: after it by name too, whichever of the others are gone.
    const std::string stem = std::string(kPrefix) + when,
                      newest = before.empty() ? "" : utf8_path(before.front().file.filename());
    int n = !newest.starts_with(stem)    ? 1
            : newest[stem.size()] == '_' ? std::atoi(newest.c_str() + stem.size() + 1) + 1
                                         : 2;
    for (; n < 100 && !ok; ++n) {
        char again[8] = "";
        if (n > 1) std::snprintf(again, sizeof again, "_%02d", n);
        file = folder / (stem + again + std::string(kZip));
        if (fs::exists(long_form(file), ec)) continue;
        ok = atomic_create(long_form(file), archive);
        if (!ok) break;
    }
    if (!ok) {
        say(error, utf8_path(folder) + " can't be written to");
        return false;
    }
    if (made) *made = file;
    std::erase_if(before, [](const Backup& b) { return !made_here(b.file); });
    // `before` is newest first: `many` of them more than may stay. The last of
    // each day is the first of that day here.
    size_t many = before.size() + 1 > keep ? before.size() + 1 - keep : 0;
    std::vector<bool> gone(before.size());
    const auto drop = [&](size_t k) {
        if (!many || gone[k] || before[k].file == spare) return;
        gone[k] = true, --many;
        fs::remove(long_form(before[k].file), ec);
    };
    for (size_t k = before.size(); k-- > std::max<size_t>(1, keep * 2 / 3);)
        if (before[k].when.substr(0, 10) == before[k - 1].when.substr(0, 10)) drop(k);
    for (size_t k = before.size(); k-- > 0;) drop(k);
    return true;
}

}  // namespace qilin::platform::saves
