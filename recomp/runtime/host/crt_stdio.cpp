// msvcr71's files: streams (fopen) and low-level ones (_open), over the same files as kernel32's (win32_files.cpp).
// A stream opened without "b" is text, as on Windows: CR LF on the disk is LF in the program, and Ctrl+Z ends it.
#include <cstring>
#include <map>

#include "crt.hpp"
#include "strf.hpp"
#include "win32_files.hpp"

namespace qilin::host::win {
namespace {

struct Stream {
    uint32_t file = 0;
    bool text = false, append = false, read = false, write = false, ended = false;
};
std::map<uint32_t, Stream> g_streams;  // by the FILE's address in guest memory
std::map<uint32_t, Stream> g_low;      // by the number _open gave

uint32_t errno_of(uint32_t error) {
    switch (error) {
    case kErrorFileNotFound:
    case kErrorPathNotFound:
    case kErrorInvalidName: return 2;   // ENOENT
    case kErrorFileExists: return 17;   // EEXIST
    case 112: return 28;                // ENOSPC
    default: return 13;                 // EACCES
    }
}

// Reads as the stream's mode has it. `bytes` are the program's: CR LF counts once.
uint32_t read_stream(Stream& s, uint8_t* to, uint32_t bytes) {
    uint32_t done = 0;
    if (!s.text) {
        read_open_file(s.file, to, bytes, &done);
        return done;
    }
    uint32_t got = 0;
    while (got < bytes && !s.ended) {
        uint32_t n = 0;
        read_open_file(s.file, to + got, bytes - got, &n);
        if (!n) break;
        uint8_t* const from = to + got;
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (from[i] == 0x1A) {
                seek_open_file(s.file, int64_t(i) - int64_t(n), 1);
                s.ended = true;
                break;
            }
            if (from[i] == '\r') {
                uint8_t next = 0;
                if (i + 1 < n) next = from[i + 1];
                else if (uint32_t one = 0; read_open_file(s.file, &next, 1, &one) && one) seek_open_file(s.file, -1, 1);
                if (next == '\n') continue;
            }
            from[out++] = from[i];
        }
        got += out;
    }
    return got;
}
uint32_t write_stream(Stream& s, const uint8_t* from, uint32_t bytes) {
    if (s.append) seek_open_file(s.file, 0, 2);
    uint32_t done = 0;
    if (!s.text) {
        write_open_file(s.file, from, bytes, &done);
        return done;
    }
    std::vector<uint8_t> out;
    out.reserve(bytes + bytes / 16 + 1);
    for (uint32_t i = 0; i < bytes; ++i) {
        if (from[i] == '\n') out.push_back('\r');
        out.push_back(from[i]);
    }
    return write_open_file(s.file, out.data(), uint32_t(out.size()), &done) ? bytes : 0;
}

uint32_t add_stream(rt::Context& c, const Stream& s) {
    const uint32_t at = heap_alloc(32);
    if (!at) stop(c, "no room for a FILE");
    std::memset(c.mem + at, 0, 32);
    g_streams[at] = s;
    return at;
}
Stream& stream_of(const rt::Context& c, uint32_t at) {
    const auto it = g_streams.find(at);
    if (it == g_streams.end()) stop(c, strf("a file function was given %08X, which isn't an open FILE", at));
    return it->second;
}

void crt_fopen(rt::Context& c) {
    const std::string name = guest_string(c, arg(c, 0)), mode = guest_string(c, arg(c, 1));
    if (mode.empty() || !std::strchr("rwa", mode[0])) stop(c, strf("fopen with the mode \"%s\"", mode.c_str()));
    const bool both = mode.find('+') != std::string::npos;
    Stream s;
    s.text = mode.find('b') == std::string::npos;
    s.append = mode[0] == 'a';
    s.read = mode[0] == 'r' || both;
    s.write = mode[0] != 'r' || both;
    const Disposition how = mode[0] == 'r'   ? Disposition::open_existing
                            : mode[0] == 'w' ? Disposition::create_always
                                             : Disposition::open_always;
    uint32_t error = 0;
    s.file = open_guest_file(name, s.read, s.write, how, &error);
    if (!s.file) {
        set_last_error(c, error);
        set_errno(c, errno_of(error));
        return ret(c, 0, 0);
    }
    if (s.append) seek_open_file(s.file, 0, 2);
    ret(c, add_stream(c, s), 0);
}
void crt_tmpfile(rt::Context& c) {
    static uint32_t number = 0;
    uint32_t error = 0;
    Stream s;
    s.read = s.write = true;
    for (uint32_t tries = 0; !s.file && tries < 1000; ++tries)
        s.file = open_guest_file(temp_path() + strf("t%u.tmp", ++number), true, true, Disposition::create_new, &error);
    if (!s.file) {
        set_errno(c, errno_of(error));
        return ret(c, 0, 0);
    }
    delete_open_file_on_close(s.file);
    ret(c, add_stream(c, s), 0);
}
void crt_fclose(rt::Context& c) {
    const uint32_t at = arg(c, 0);
    bool written = true;
    close_open_file(stream_of(c, at).file, &written);
    g_streams.erase(at);
    heap_free(at);
    if (!written) set_errno(c, 28);  // ENOSPC
    ret(c, written ? 0 : 0xFFFFFFFFu, 0);
}
void crt_fread(rt::Context& c) {
    const uint32_t to = arg(c, 0), size = arg(c, 1), count = arg(c, 2);
    Stream& s = stream_of(c, arg(c, 3));
    const uint64_t bytes = uint64_t(size) * count;
    if (!bytes || !s.read) return ret(c, 0, 0);
    ret(c, read_stream(s, range(c, to, bytes), uint32_t(bytes)) / size, 0);
}
void crt_fwrite(rt::Context& c) {
    const uint32_t from = arg(c, 0), size = arg(c, 1), count = arg(c, 2);
    Stream& s = stream_of(c, arg(c, 3));
    const uint64_t bytes = uint64_t(size) * count;
    if (!bytes || !s.write) return ret(c, 0, 0);
    ret(c, write_stream(s, range(c, from, bytes), uint32_t(bytes)) / size, 0);
}
void crt_fseek(rt::Context& c) {
    Stream& s = stream_of(c, arg(c, 0));
    const uint32_t whence = arg(c, 2);
    s.ended = false;
    const bool good = whence <= 2 && seek_open_file(s.file, int32_t(arg(c, 1)), int(whence)) >= 0;
    if (!good) set_errno(c, 22);  // EINVAL
    ret(c, good ? 0 : 0xFFFFFFFFu, 0);
}
void crt_ftell(rt::Context& c) { ret(c, uint32_t(seek_open_file(stream_of(c, arg(c, 0)).file, 0, 1)), 0); }
void crt_fflush(rt::Context& c) {
    bool good = true;
    if (const uint32_t at = arg(c, 0)) good = flush_open_file(stream_of(c, at).file);
    else
        for (const auto& [address, s] : g_streams) good = flush_open_file(s.file) && good;
    ret(c, good ? 0 : 0xFFFFFFFFu, 0);
}

// _open(path, flags, mode) ...
void crt_open(rt::Context& c) {
    constexpr uint32_t kWriteOnly = 1, kReadWrite = 2, kAppend = 8, kCreate = 0x100, kTruncate = 0x200,
                       kExclusive = 0x400, kBinary = 0x8000;
    const uint32_t flags = arg(c, 1);
    Stream s;
    s.text = !(flags & kBinary);
    s.append = (flags & kAppend) != 0;
    s.read = !(flags & kWriteOnly);
    s.write = (flags & (kWriteOnly | kReadWrite)) != 0;
    Disposition how = Disposition::open_existing;
    if ((flags & kCreate) && (flags & kExclusive)) how = Disposition::create_new;
    else if ((flags & kCreate) && (flags & kTruncate)) how = Disposition::create_always;
    else if (flags & kCreate) how = Disposition::open_always;
    else if (flags & kTruncate) how = Disposition::truncate_existing;
    uint32_t error = 0;
    s.file = open_guest_file(text_at(c, arg(c, 0)), s.read, s.write, how, &error);
    if (!s.file) {
        set_errno(c, errno_of(error));
        return ret(c, 0xFFFFFFFFu, 0);
    }
    uint32_t number = 3;
    while (g_low.contains(number)) ++number;
    g_low[number] = s;
    ret(c, number, 0);
}
void crt_write(rt::Context& c) {
    const auto it = g_low.find(arg(c, 0));
    const uint32_t bytes = arg(c, 2);
    if (it == g_low.end() || !it->second.write) {
        set_errno(c, 9);  // EBADF
        return ret(c, 0xFFFFFFFFu, 0);
    }
    const uint32_t done = write_stream(it->second, range(c, arg(c, 1), bytes), bytes);
    if (done < bytes) set_errno(c, 28);
    ret(c, done || !bytes ? done : 0xFFFFFFFFu, 0);
}
void crt_close(rt::Context& c) {
    const auto it = g_low.find(arg(c, 0));
    if (it == g_low.end()) {
        set_errno(c, 9);
        return ret(c, 0xFFFFFFFFu, 0);
    }
    bool written = true;
    close_open_file(it->second.file, &written);
    g_low.erase(it);
    if (!written) set_errno(c, 28);
    ret(c, written ? 0 : 0xFFFFFFFFu, 0);
}

}  // namespace

void register_crt_stdio() {
    static constexpr Import crt[] = {
        {"fopen", crt_fopen},   {"tmpfile", crt_tmpfile}, {"fclose", crt_fclose}, {"fread", crt_fread},
        {"fwrite", crt_fwrite}, {"fseek", crt_fseek},     {"ftell", crt_ftell},   {"fflush", crt_fflush},
        {"_open", crt_open},    {"_write", crt_write},    {"_close", crt_close},
    };
    register_imports("msvcr71.dll", crt);
}

}  // namespace qilin::host::win
