// The lifted video library against the original: decodes each of the game's
// introductory videos with binkw32.dll's lifted code to one frame and
// compares the picture's SHA-256 with what the original library made of it
// under an x86 emulator (BGRX, 32 bits a pixel). Needs the player's game, so
// it isn't one of the tests CI runs:
//
//   qilin_bink_check <the game's folder> <an empty folder for what it writes>
//
// Runtime code: no std::format.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>

#include "clock.hpp"
#include "game_file.hpp"
#include "host.hpp"
#include "load.hpp"
#include "path.hpp"
#include "sched.hpp"
#include "sha256.hpp"
#include "winhost.hpp"

using namespace qilin;

namespace qilin::rt {
void before_entry(Context&, uint32_t) {}
void after_return(Context&, uint32_t) {}
bool instead_of(Context&, uint32_t) { return false; }
}  // namespace qilin::rt

namespace {

struct Video {
    const char* name;
    uint32_t frame;
    std::string_view sha256;
};
constexpr Video kVideos[] = {
    {"Logos.bik", 75, "dd97009c2b52c06e048283b94bb050ab172730d1376cb7408b387590fd4447b7"},
    {"firaxis_logo.bik", 135, "0992939391fae3a623acdcc1d5ac9c624ce8a0c8bdeef910397f64bc8607cd97"},
    {"PiratesOpening1.bik", 250, "bf0fa83b7bf56a118eb65ea4cbfbd2e9728381dc0c32a7e603a957d86dc0034d"},
};
constexpr uint32_t kWidth = 640, kHeight = 480, kBgrxWhole = 0x80000003u;

uint32_t bink(rt::Context& c, const char* name, std::initializer_list<uint32_t> args) {
    const uint32_t at = host::import_address("binkw32.dll", name);
    if (!at) rt::trap(0, name);
    return host::call_guest(c, at, args);
}

bool check(rt::Context& c, const Video& v, uint32_t pixels) {
    const std::string path = std::string("C:\\Pirates\\Assets\\Bink\\") + v.name;
    const uint32_t name = host::guest_alloc(uint32_t(path.size() + 1));
    for (size_t k = 0; k <= path.size(); ++k) host::st8(c, name + uint32_t(k), uint8_t(path.c_str()[k]));
    bink(c, "_BinkSetSoundSystem@8", {host::import_address("binkw32.dll", "_BinkOpenDirectSound@4"), 0});
    const uint32_t movie = bink(c, "_BinkOpen@8", {name, 0});
    if (!movie) {
        std::printf("%s: BinkOpen failed: %s\n", v.name, host::guest_string(c, bink(c, "_BinkGetError@0", {})).c_str());
        return false;
    }
    std::chrono::nanoseconds decoding{0}, longest{0};
    for (uint32_t frame = 1;; ++frame) {
        const auto start = std::chrono::steady_clock::now();
        bink(c, "_BinkDoFrame@4", {movie});
        const auto took = std::chrono::steady_clock::now() - start;
        decoding += took;
        if (took > longest) longest = took;
        if (frame == v.frame) break;
        bink(c, "_BinkNextFrame@4", {movie});
    }
    const auto start = std::chrono::steady_clock::now();
    bink(c, "_BinkCopyToBuffer@28", {movie, pixels, 4 * kWidth, kHeight, 0, 0, kBgrxWhole});
    const auto copy = std::chrono::steady_clock::now() - start;
    const std::string hash = sha256_hex({c.mem + pixels, size_t(4) * kWidth * kHeight});
    bink(c, "_BinkClose@4", {movie});
    const auto ms = [](std::chrono::nanoseconds t) { return double(t.count()) / 1e6; };
    std::printf("%s frame %u: %s, %s (%.2f ms a frame, the longest %.2f, the copy %.2f)\n", v.name, unsigned(v.frame),
                hash == v.sha256 ? "as the original" : "DIFFERENT", hash.c_str(), ms(decoding) / v.frame, ms(longest), ms(copy));
    return hash == v.sha256;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: qilin_bink_check <the game's folder> <an empty folder>\n");
        return 2;
    }
    const auto program = find_executable(native_path(argv[1]));
    std::string error;
    rt::Context c{};
    c.mem = host::map_guest_ram(&error);
    c.mem_size = uint64_t(1) << 32;
    if (!program || !c.mem) {
        std::fprintf(stderr, "%s\n", program ? error.c_str() : program.error().c_str());
        return 2;
    }
    host::vm().init(c.mem, host::kUserLo, host::kUserHi, true);
    host::set_current(&c);
    host::win::Config config;
    config.game = program->parent_path();
    config.user = native_path(argv[2]);
    host::win::register_all(config);
    if (!host::load_modules(c, {gen::kModules, gen::kModuleCount}, *program, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    host::sched::init_thread_block(c, 0x200000, 0);
    host::sched::init_main(c);
    if (!host::start_libraries(c, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    std::thread([] {  // (the three take seconds)
        std::this_thread::sleep_for(std::chrono::seconds(60));
        static char text[16384];
        const size_t n = host::sched::describe_threads(text, sizeof text);
        std::printf("no end after a minute. The threads:\n%.*s", int(n), text);
        std::fflush(nullptr);
        std::_Exit(1);
    }).detach();
    const uint32_t pixels = host::guest_alloc(4 * kWidth * kHeight);
    int bad = 0;
    for (const Video& v : kVideos) bad += !check(c, v, pixels);
    std::fflush(nullptr);
    std::_Exit(bad ? 1 : 0);  // (the library's own threads still wait)
}
