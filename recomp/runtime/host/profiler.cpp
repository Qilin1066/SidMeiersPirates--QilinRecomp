// QILIN_PROFILE: see profiler.hpp.
#include "profiler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace qilin::host::profiler {
namespace {

struct Frame {
    float total_ms, game_ms;
    bool aside;
};

// The file asked for, or null: QILIN_PROFILE unset, empty or 0 (which
// profiled into a file named "0"), or a file that can't be written, said
// now rather than at the end of the run.
const char* asked_file() {
    static const char* const file = []() -> const char* {
        const char* env = std::getenv("QILIN_PROFILE");
        if (!env || !*env || std::strcmp(env, "0") == 0) return nullptr;
        const char* path = std::strcmp(env, "1") == 0 ? "profile.txt" : env;
        if (std::FILE* f = std::fopen(path, "a")) return std::fclose(f), path;
        std::fprintf(stderr,
                     "qilin: no profile: %s can't be written (does its folder exist, and may it be written to?)\n",
                     path);
        return nullptr;
    }();
    return file;
}

// QILIN_PROFILE_FROM=<frame>: the frames before it are set aside, so that a
// scene is measured without the start and the loading that lead to it.
// QILIN_PROFILE_TO=<frame>: the same of the frames from it on.
bool not_wanted(size_t frame) {
    const auto number = [](const char* name, unsigned long long none) {
        const char* env = std::getenv(name);
        return env ? std::strtoull(env, nullptr, 10) : none;
    };
    static const unsigned long long from = number("QILIN_PROFILE_FROM", 0), to = number("QILIN_PROFILE_TO", ~0ull);
    return frame < from || frame >= to;
}

// Every frame's times beside the report (<file>.frames.csv), for a graph or
// to compare two runs frame by frame.
void write_frames(const std::string& report, const std::vector<Frame>& frames) {
    std::FILE* f = std::fopen((report + ".frames.csv").c_str(), "w");
    if (!f) return;
    std::fprintf(f, "frame,total_ms,game_ms\n");
    for (size_t i = 0; i < frames.size(); ++i)
        std::fprintf(f, "%zu,%.3f,%.3f\n", i, double(frames[i].total_ms), double(frames[i].game_ms));
    std::fclose(f);
}

// The frames' times: the average, the lows, the percentiles and how even
// they were. Returns the frames wanted, the slowest first; those alike
// to half a millisecond by the game's part. (At a steady rate every frame
// takes the same, and the ones listed were any: the one that had needed 15 ms
// of its 16.7 wasn't among them.)
std::vector<uint32_t> write_summary(std::FILE* f, const std::vector<Frame>& frames) {
    const size_t all = frames.size();
    // The lows as the overlay counts them: the mean of the slowest 1% (0.1%),
    // of the frames wanted.
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < all; ++i)
        if (!frames[i].aside) order.push_back(i);
    const size_t n = order.size();
    std::sort(order.begin(), order.end(),
              [&](uint32_t a, uint32_t b) { return frames[a].total_ms > frames[b].total_ms; });
    double sum = 0;
    for (uint32_t i : order) sum += frames[i].total_ms;
    auto low = [&](size_t per_thousand) {
        const size_t k = std::max<size_t>(1, n * per_thousand / 1000);
        double w = 0;
        for (size_t i = 0; i < k && i < n; ++i) w += frames[order[i]].total_ms;
        return w > 0 ? 1000.0 * double(k) / w : 0.0;
    };
    std::vector<float> sorted;
    for (uint32_t i : order) sorted.push_back(frames[i].total_ms);
    std::sort(sorted.begin(), sorted.end());
    auto pct = [&](double p) {
        return sorted.empty() ? 0.0 : double(sorted[std::min(sorted.size() - 1, size_t(p * double(sorted.size())))]);
    };
    std::fprintf(f, "QILIN_PROFILE: %zu frames (and %zu outside QILIN_PROFILE_FROM and _TO, left out)\n", n, all - n);
    if (n) {
        std::fprintf(f, "average %.2f ms (%.1f fps); 1%% low %.1f fps, 0.1%% low %.1f fps; worst %.1f ms\n",
                     sum / double(n), 1000.0 * double(n) / sum, low(10), low(1), double(frames[order[0]].total_ms));
        std::fprintf(f, "frame time percentiles: 50%% %.2f, 90%% %.2f, 99%% %.2f, 99.9%% %.2f ms\n", pct(0.5), pct(0.9),
                     pct(0.99), pct(0.999));
        // Consistency: the spread of frame times, and how much one differs
        // from the one before (what shows as judder at a steady rate).
        double var = 0, step = 0;
        size_t steps = 0;
        const double mean = sum / double(n);
        for (size_t k = 0; k < order.size(); ++k) {
            const uint32_t i = order[k];
            var += (frames[i].total_ms - mean) * (frames[i].total_ms - mean);
            if (i && !frames[i - 1].aside)
                step += std::abs(double(frames[i].total_ms) - frames[i - 1].total_ms), ++steps;
        }
        std::fprintf(f,
                     "consistency: standard deviation %.2f ms, a frame's time differs from the last one's by %.2f ms "
                     "on average\n",
                     std::sqrt(var / double(n)), steps ? step / double(steps) : 0.0);
        std::vector<float> game;
        for (const uint32_t i : order) game.push_back(frames[i].game_ms);
        std::sort(game.begin(), game.end());
        const auto part = [&](double p) { return double(game[std::min(n - 1, size_t(p * double(n)))]); };
        std::fprintf(f, "the game's part of a frame: 50%% %.2f, 90%% %.2f, 99%% %.2f, 99.9%% %.2f, at most %.2f ms\n",
                     part(0.5), part(0.9), part(0.99), part(0.999), double(game[n - 1]));
        const auto halves = [&](uint32_t i) { return std::floor(frames[i].total_ms * 2); };
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            const float x = halves(a), y = halves(b);
            return x != y ? x > y : frames[a].game_ms > frames[b].game_ms;
        });
    }
    return order;
}

}  // namespace
}  // namespace qilin::host::profiler

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>

#include "host.hpp"

#include <atomic>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace qilin::host::profiler {
namespace {

constexpr int kDepth = 48;  // return addresses kept per sample, leaf first

struct State {
    std::atomic<HANDLE> game{nullptr};  // the guest thread that has the processor (a real handle, duplicated)
    std::thread sampler;
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> frames_done{0};  // a sample falls in frame number frames_done
    std::string path;
    // Written by the game thread (frames) and the sampler (samples), read
    // once both have stopped.
    std::vector<Frame> frames;
    std::vector<uint32_t> sample_frame;   // per sample: its frame
    std::vector<uint32_t> sample_offset;  // per sample: its first address in pcs
    std::vector<uint64_t> pcs;
    uint64_t failed = 0;
};
State* g = nullptr;

// One sample: the game thread stopped, its return addresses copied with the
// image's unwind data, and let go before anything is allocated (the game
// thread may hold the heap's lock).
int capture(HANDLE thread, uint64_t* out) {
    if (SuspendThread(thread) == DWORD(-1)) return -1;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    int n = 0;
    if (GetThreadContext(thread, &ctx)) {
        while (n < kDepth && ctx.Rip) {
            out[n++] = ctx.Rip;
            DWORD64 image = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
            if (!fn) {  // a leaf without unwind data: its return address is at rsp
                if (!ctx.Rsp) break;
                ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                ctx.Rsp += 8;
                continue;
            }
            void* handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &handler, &frame, nullptr);
        }
    } else {
        n = -1;
    }
    ResumeThread(thread);
    return n;
}

void sample_loop(State& s) {
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    LARGE_INTEGER due;
    due.QuadPart = -10000;  // 1 ms, relative
    SetWaitableTimer(timer, &due, 1, nullptr, nullptr, FALSE);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    uint64_t stack[kDepth];
    while (!s.stop.load(std::memory_order_relaxed)) {
        WaitForSingleObject(timer, 100);
        const uint32_t frame = s.frames_done.load(std::memory_order_relaxed);
        const int n = capture(s.game.load(std::memory_order_relaxed), stack);
        if (n <= 0) {
            ++s.failed;
            continue;
        }
        s.sample_frame.push_back(frame);
        s.sample_offset.push_back(uint32_t(s.pcs.size()));
        s.pcs.insert(s.pcs.end(), stack, stack + n);
    }
    CloseHandle(timer);
}

struct Symbols {
    HANDLE process = GetCurrentProcess();
    const DWORD64 own = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
    std::unordered_map<uint64_t, std::string> names;  // by address
    Symbols() {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(process, nullptr, TRUE);
    }
    ~Symbols() { SymCleanup(process); }
    // A function's name (with its module for code outside the game's), or
    // the module and offset when nothing better is known.
    const std::string& name(uint64_t pc) {
        auto it = names.find(pc);
        if (it != names.end()) return it->second;
        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512];
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buffer);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 511;
        std::string out;
        IMAGEHLP_MODULE64 mod{};
        mod.SizeOfStruct = sizeof(mod);
        const bool have_mod = SymGetModuleInfo64(process, pc, &mod) != FALSE;
        DWORD64 displacement = 0;
        uintptr_t offset = 0;
        const uint32_t lifted =
            have_mod && mod.BaseOfImage == own && g_lifted_function_at ? g_lifted_function_at(pc, &offset) : 0;
        if (SymFromAddr(process, pc, &displacement, sym)) {
            out = sym->Name;
            if (have_mod && _stricmp(mod.ModuleName, "qilin_run") != 0) out = std::string(mod.ModuleName) + "!" + out;
        } else {
            char text[96];
            if (lifted)  // (without a PDB)
                std::snprintf(text, sizeof text, "near fn_%08X", unsigned(lifted));
            else if (have_mod)
                std::snprintf(text, sizeof text, "%s+0x%llx", mod.ModuleName,
                              static_cast<unsigned long long>(pc - mod.BaseOfImage));
            else
                std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(pc));
            out = text;
        }
        return names.emplace(pc, std::move(out)).first->second;
    }
    // The source line at pc ("file.cpp:123"), or empty; asked of the PDB
    // once an address (each lookup in the lifted code's PDB is slow).
    std::unordered_map<uint64_t, std::string> lines;
    const std::string& line(uint64_t pc) {
        auto it = lines.find(pc);
        if (it != lines.end()) return it->second;
        IMAGEHLP_LINE64 info{};
        info.SizeOfStruct = sizeof(info);
        DWORD displacement = 0;
        std::string out;
        if (SymGetLineFromAddr64(process, pc, &displacement, &info) && info.FileName) {
            const char* file = info.FileName;
            for (const char* p = info.FileName; *p; ++p)
                if (*p == '\\' || *p == '/') file = p + 1;
            out = std::string(file) + ":" + std::to_string(info.LineNumber);
        }
        return lines.emplace(pc, std::move(out)).first->second;
    }
};

struct Tally {
    uint64_t samples = 0;
    std::unordered_map<std::string, uint64_t> leaf, inclusive;
};

void tally(Tally& t, Symbols& sym, const State& s, size_t i) {
    const uint32_t from = s.sample_offset[i];
    const uint32_t to = i + 1 < s.sample_offset.size() ? s.sample_offset[i + 1] : uint32_t(s.pcs.size());
    ++t.samples;
    std::unordered_set<std::string> seen;  // a function counted once a sample, however deep it recurs
    for (uint32_t k = from; k < to; ++k) {
        // Return addresses point after the call: one back names the caller's line.
        const std::string& n = sym.name(k == from ? s.pcs[k] : s.pcs[k] - 1);
        if (k == from) ++t.leaf[n];
        if (seen.insert(n).second) ++t.inclusive[n];
    }
}

void top(FILE* f, const char* title, const std::unordered_map<std::string, uint64_t>& m, uint64_t total, size_t count,
         const std::unordered_map<std::string, uint64_t>* other = nullptr, uint64_t other_total = 0) {
    std::vector<std::pair<std::string, uint64_t>> v(m.begin(), m.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::fprintf(f, "\n%s\n", title);
    for (size_t i = 0; i < v.size() && i < count; ++i) {
        const double pct = total ? 100.0 * double(v[i].second) / double(total) : 0.0;
        if (other) {
            auto it = other->find(v[i].first);
            const double opct =
                other_total && it != other->end() ? 100.0 * double(it->second) / double(other_total) : 0.0;
            std::fprintf(f, "  %6.2f%%  (other frames %6.2f%%)  %s\n", pct, opct, v[i].first.c_str());
        } else {
            std::fprintf(f, "  %6.2f%%  %s\n", pct, v[i].first.c_str());
        }
    }
}

void report() {
    State& s = *g;
    s.stop = true;
    if (s.sampler.joinable()) s.sampler.join();
    FILE* f = std::fopen(s.path.c_str(), "w");
    if (!f) {
        std::fprintf(
            stderr,
            "qilin_run: the profile couldn't be written to %s (does its folder exist, and may it be written to?)\n",
            s.path.c_str());
        return;
    }
    write_frames(s.path, s.frames);
    const size_t all = s.frames.size();
    const std::vector<uint32_t> order = write_summary(f, s.frames);
    const size_t n = order.size();
    std::fprintf(f, "%zu samples of the game's threads (%llu failed)\n", s.sample_frame.size(),
                 static_cast<unsigned long long>(s.failed));
    // Slow: the slowest 1% of frames.
    const size_t slow_count = std::max<size_t>(1, n / 100);
    std::vector<uint8_t> slow(all + 1, 0);
    for (size_t i = 0; i < slow_count && i < n; ++i) slow[order[i]] = 1;
    Symbols sym;
    Tally in_slow, rest;
    std::unordered_map<uint32_t, Tally> per_frame;
    const size_t worst_listed = std::min<size_t>(25, n);
    std::unordered_set<uint32_t> worst;
    for (size_t i = 0; i < worst_listed; ++i) worst.insert(order[i]);
    for (size_t i = 0; i < s.sample_frame.size(); ++i) {
        const uint32_t fr = s.sample_frame[i];
        if (fr >= all || s.frames[fr].aside) continue;
        tally(slow[fr] ? in_slow : rest, sym, s, i);
        if (worst.count(fr)) tally(per_frame[fr], sym, s, i);
    }
    std::fprintf(f, "\nThe slowest 1%% of frames (%zu): %llu samples; the others: %llu\n", slow_count,
                 static_cast<unsigned long long>(in_slow.samples), static_cast<unsigned long long>(rest.samples));
    top(f, "Slowest 1% of frames, inclusive (a function and what it calls):", in_slow.inclusive, in_slow.samples, 80,
        &rest.inclusive, rest.samples);
    top(f, "Slowest 1% of frames, leaf (where the thread was):", in_slow.leaf, in_slow.samples, 50, &rest.leaf,
        rest.samples);
    top(f, "Other frames, inclusive:", rest.inclusive, rest.samples, 50);
    top(f, "Other frames, leaf:", rest.leaf, rest.samples, 40);
    // Every sample's stack, root first, folded (flame-graph tools' input):
    // `slow;` for the slowest 1% of frames, `other;` for the rest; and in
    // `.worst.folded` the five slowest frames' own, `frame <n>;` first.
    std::set<uint32_t> five;
    for (size_t i = 0; i < 5 && i < n; ++i) five.insert(order[i]);
    FILE* folded = std::fopen((s.path + ".folded").c_str(), "w");
    FILE* worst_folded = std::fopen((s.path + ".worst.folded").c_str(), "w");
    if (folded || worst_folded) {
        std::unordered_map<std::string, uint64_t> stacks, worst_stacks;
        for (size_t i = 0; i < s.sample_frame.size(); ++i) {
            const uint32_t fr = s.sample_frame[i];
            if (fr >= all || s.frames[fr].aside) continue;
            const uint32_t from = s.sample_offset[i];
            const uint32_t to = i + 1 < s.sample_offset.size() ? s.sample_offset[i + 1] : uint32_t(s.pcs.size());
            std::string stack;
            for (uint32_t k = to; k-- > from;) stack += ";" + sym.name(k == from ? s.pcs[k] : s.pcs[k] - 1);
            ++stacks[(slow[fr] ? "slow" : "other") + stack];
            if (five.contains(fr)) ++worst_stacks["frame " + std::to_string(fr) + stack];
        }
        for (auto [file, m] : {std::pair{folded, &stacks}, std::pair{worst_folded, &worst_stacks}}) {
            if (!file) continue;
            for (const auto& [line, count] : *m)
                std::fprintf(file, "%s %llu\n", line.c_str(), static_cast<unsigned long long>(count));
            std::fclose(file);
        }
    }
    std::fprintf(f, "\nThe %zu slowest frames, each with its heaviest functions:\n", worst_listed);
    for (size_t i = 0; i < worst_listed; ++i) {
        const uint32_t fr = order[i];
        std::fprintf(f, "\nframe %u: %.1f ms (the game %.1f ms)\n", fr,
                     double(s.frames[fr].total_ms), double(s.frames[fr].game_ms));
        auto it = per_frame.find(fr);
        if (it == per_frame.end()) continue;
        top(f, "  inclusive:", it->second.inclusive, it->second.samples, 25);
        top(f, "  leaf:", it->second.leaf, it->second.samples, 8);
    }
    // QILIN_PROFILE_LINES=<part of a name>: where the functions so named
    // spent their own time, by source line (inlined code by its own line),
    // in every frame and in the slowest 1%.
    if (const char* want = std::getenv("QILIN_PROFILE_LINES"); want && *want) {
        std::unordered_map<std::string, uint64_t> lines, slow_lines;
        uint64_t total = 0, slow_total = 0;
        for (size_t i = 0; i < s.sample_frame.size(); ++i) {
            const uint32_t fr = s.sample_frame[i];
            if (fr >= all || s.frames[fr].aside) continue;
            const uint64_t pc = s.pcs[s.sample_offset[i]];
            if (sym.name(pc).find(want) == std::string::npos) continue;
            std::string l = sym.line(pc);
            if (l.empty()) l = "(no line)";
            ++total, ++lines[l];
            if (slow[fr]) ++slow_total, ++slow_lines[l];
        }
        std::fprintf(
            f,
            "\nOwn time of functions named like \"%s\", by line (%llu samples, %llu in the slowest 1%% of frames):\n",
            want, static_cast<unsigned long long>(total), static_cast<unsigned long long>(slow_total));
        top(f, "All frames:", lines, total, 150);
        top(f, "Slowest 1% of frames:", slow_lines, slow_total, 40);
    }
    std::fclose(f);
    std::fprintf(stderr, "qilin: profile written to %s\n", s.path.c_str());
}

}  // namespace

void on_processor() {
    if (!g) return;
    thread_local const HANDLE self = [] {  // (never closed: the sampler may be using it)
        HANDLE h = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
        return h;
    }();
    g->game.store(self, std::memory_order_relaxed);
}

static void begin(const char* file) {
    g = new State;
    g->path = file;
    g->frames.reserve(1 << 16);
    on_processor();
    g->sampler = std::thread(sample_loop, std::ref(*g));
    std::fprintf(stderr, "qilin: profiling the game's threads into %s\n", g->path.c_str());
}

void at_start() {
    if (const char* e = std::getenv("QILIN_PROFILE_START"); e && *e == '1')
        if (const char* const file = asked_file()) begin(file);
}

void first_frame(double total_ms) {
    if (g) frame(total_ms, total_ms);
    else frame(0, 0);  // the profile begins
}

void frame(double total_ms, double game_ms) {
    const char* const file = asked_file();
    if (!file) return;
    if (!g) return begin(file);  // the first frame's time runs from before the profile began
    g->frames.push_back({float(total_ms), float(game_ms), not_wanted(g->frames.size())});
    g->frames_done.store(uint32_t(g->frames.size()), std::memory_order_relaxed);
}

void finish() {
    if (g) report(), g = nullptr;
}

}  // namespace qilin::host::profiler

#else

// The frames' times alone: no stacks.
namespace qilin::host::profiler {
namespace {
struct State {
    std::string path;
    std::vector<Frame> frames;
};
State* g = nullptr;

void report() {
    write_frames(g->path, g->frames);
    std::FILE* f = std::fopen(g->path.c_str(), "w");
    if (!f) return;
    write_summary(f, g->frames);
    std::fprintf(f, "(where the time went isn't sampled on this system)\n");
    std::fclose(f);
    std::fprintf(stderr, "qilin: frame times written to %s\n", g->path.c_str());
}
}  // namespace

void frame(double total_ms, double game_ms) {
    const char* const file = asked_file();
    if (!file) return;
    if (!g) {
        g = new State;
        g->path = file;
        g->frames.reserve(1 << 16);
        std::fprintf(stderr, "qilin: the frames' times go to %s\n", file);
        return;  // the first frame's time runs from before
    }
    g->frames.push_back({float(total_ms), float(game_ms), not_wanted(g->frames.size())});
}

void on_processor() {}
void at_start() {}
void first_frame(double) {}
void finish() {
    if (g) report(), g = nullptr;
}
}  // namespace qilin::host::profiler

#endif
