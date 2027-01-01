#include "d3d9_game.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "between_clock.hpp"
#include "cache_seal.hpp"
#include "clock.hpp"
#include "chronicle.hpp"
#include "comfort.hpp"
#include "port_desk.hpp"
#include "d3d9_device.hpp"
#include "d3d9_one_thread.hpp"
#include "d3d9_guest.hpp"
#include "d3d9_record.hpp"
#include "game_picture.hpp"
#include "game_repairs.hpp"
#include "host.hpp"
#include "load_cost.hpp"
#include "file_store.hpp"
#include "file_worker.hpp"
#include "game_addresses.hpp"
#include "log.hpp"
#include "path.hpp"
#include "profiler.hpp"
#include "sched.hpp"
#include "start_steps.hpp"
#include "state_log.hpp"
#include "strf.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

namespace d3d9 = pirates::d3d9;
using Steady = std::chrono::steady_clock;

constexpr uint32_t kReadWrite = 4;            // PAGE_READWRITE
constexpr uint32_t kArena = 32u << 20;        // the objects and the first buffers; more as they're made
constexpr uint32_t kCreateDevice = 16;        // IDirect3D9's slots
constexpr uint32_t kFpuPreserve = 2;          // D3DCREATE_FPU_PRESERVE
constexpr uint32_t kDeviceReset = 16, kDevicePresent = 17;  // IDirect3DDevice9's
constexpr uint32_t kX8R8G8B8 = 22, kR5G6B5 = 23;

// The whole address space. A page nobody committed stops the game with its address, as in lifted code.
class FlatMemory final : public d3d9::GuestMemory {
public:
    std::span<const std::byte> read(uint32_t address, size_t size) const override {
        check(d3d9::GuestAccess::read, address, size);
        return {reinterpret_cast<const std::byte*>(base) + address, size};
    }
    std::span<std::byte> write(uint32_t address, size_t size) const override {
        check(d3d9::GuestAccess::write, address, size);
        return {reinterpret_cast<std::byte*>(base) + address, size};
    }
    uint8_t* base = nullptr;

private:
    static void check(d3d9::GuestAccess operation, uint32_t address, size_t size) {
        if (size && (address < kUserLo || address + uint64_t(size) > kUserHi))
            throw d3d9::GuestFault("an address outside the game's memory", {operation, address, size});
    }
};

std::string frame_name(uint64_t n) { return strf("frame_%06llu.png", static_cast<unsigned long long>(n)); }

struct Times {
    std::vector<float> frames;  // ms from one Present's end to the next's
    double present = 0, calls = 0;
    double stretch_calls = 0;  // calls as of the last stretch
    double card_drawing = 0, card_showing = 0;  // the graphics card's, as of the last stretch
    gfx::GpuWork work_drawing, work_showing;    // and what it was given to do
    // The thread's processor time at the first frame, the last stretch and the last frame (the end may come elsewhere).
    double cpu_start = 0, stretch_cpu = 0, cpu_last = 0;
    struct Method {
        double ms = 0;
        uint64_t count = 0;
    };
    std::map<uint32_t, Method> methods;  // by tag
    uint64_t count = 0;
    load_cost::Sums loads{};  // as of the last frame
    double long_ms = 0;       // of the frames over 50 ms
    uint64_t long_frames = 0;
    double first_ms = 0;  // from the process's start to the first picture
    Steady::time_point last{};
    double logged = 0;              // ms in --state-log's work, which is no part of any of the others
    // Pictures between steps.
    uint64_t between = 0, steps = 0, late = 0;  // late: put off for the game's step
    double between_ms = 0, between_most = 0, step_ms = 0;
    uint64_t beside = 0;  // of them drawn beside the game's thread, which the others' times leave out
    double beside_ms = 0;
    std::vector<float> gaps;     // from one picture shown to the next, while there are any between
    std::vector<float> lengths;  // of the game's steps, pictures between them or not
    Steady::time_point shown{};
};

// What a frame gave the card to do: what a phone's or a Raspberry Pi's pays for most.
void say_work(const char* what, const gfx::GpuWork& w, double frames) {
    constexpr double kMegabyte = 1048576;
    const auto each = [&](uint64_t n) { return double(n) / frames; };
    log_out("d3d9:   %s: %.2f passes (%.2f full-screen) loading %.2f MB and storing %.2f, %.2f copies of %.2f MB, %.2f clears outside, "
            "%.2f barriers, %.2f dispatches\n",
            what, each(w.passes), each(w.full_screen), each(w.loaded) / kMegabyte, each(w.stored) / kMegabyte, each(w.copies),
            each(w.copied) / kMegabyte, each(w.clears), each(w.barriers), each(w.dispatches));
}

// What a frame of more than 50 ms was held up by (load_cost.hpp).
void say_long_frame(Times& t) {
    const load_cost::Sums now = load_cost::sums();
    const load_cost::Sums before = std::exchange(t.loads, now);
    const double ms = double(t.frames.back());
    if (ms <= 50) return;
    t.long_ms += ms, ++t.long_frames;
    std::string line = strf("d3d9: frame %zu took %.0f ms:", t.frames.size(), ms);
    for (size_t i = 0; i < now.size(); ++i)
        if (const uint64_t n = now[i].number - before[i].number)
            line += strf(" %llu %s in %.1f ms,", static_cast<unsigned long long>(n), load_cost::kNames[i], double(now[i].ns - before[i].ns) / 1e6);
    line.back() = '\n';
    log_out("%s", line.c_str());
}

// The last 250 frames by themselves, so that a scene's cost can be read beside its pictures.
void say_stretch(Times& t, const gfx::D3D9Device& device, const gfx::Presenter& presenter) {
    constexpr size_t kStretch = 250;
    if (t.frames.size() % kStretch) return;
    double total = 0;
    for (size_t i = t.frames.size() - kStretch; i < t.frames.size(); ++i) total += t.frames[i];
    game_picture().wait();  // (the renderer's counts)
    const double cpu = thread_cpu_ms();
    log_out("d3d9: frames %zu to %zu: %.2f ms each, %.2f of it computing, %.2f in Direct3D\n",
            t.frames.size() - kStretch, t.frames.size(), total / kStretch, (cpu - t.stretch_cpu) / kStretch,
            (t.calls - t.stretch_calls) / kStretch);
    t.stretch_calls = t.calls;
    t.stretch_cpu = cpu;
    const double drawing = device.card_ms(), showing = presenter.card_ms();
    constexpr double kMegabyte = 1048576;
    log_out(
        "d3d9:   the graphics card: %.2f ms drawing, %.2f showing; %.0f MB of its memory, %.0f MB of the computer's\n",
        (drawing - t.card_drawing) / kStretch, (showing - t.card_showing) / kStretch,
        double(presenter.card_memory()) / kMegabyte, double(process_memory()) / kMegabyte);
    t.card_drawing = drawing;
    t.card_showing = showing;
    const gfx::GpuWork drawn = device.work(), shown = presenter.work();
    say_work("a frame's drawing", drawn - t.work_drawing, kStretch);
    say_work("its showing", shown - t.work_showing, kStretch);
    t.work_drawing = drawn, t.work_showing = shown;
}

struct Game {
    gfx::D3D9Device device;
    std::unique_ptr<gfx::Presenter> presenter;
    std::shared_ptr<d3d9::Engine> engine;
    FlatMemory memory;
    std::array<std::array<uint16_t, 256>, 3> gamma{};
    bool gamma_set = false;
    Times times;
    uint32_t programs_kept = 0;  // pipelines there were when the programs' file was written
    Steady::time_point kept_at = Steady::now();
    uint64_t pictures = 0;  // shown: the game's, and those between its steps
    // Pictures between two steps (see wait_for_step).
    BetweenClock between;
    bool stepped = false;            // the game waited for a step's time since its last frame
    bool began = false;              // and that wait has begun
    uint32_t drawn_live = 0;         // steps to leave alone, after one that couldn't be kept
    clock::Clock::time_point waited{}, step_began{};  // when that wait was over last; the same of the step before
    clock::Clock::time_point asked{};                // when it last began
    uint32_t step = 31;              // how long the steps of the loop that waited are, in ms
    double cost = 1;                 // of a picture, in ms
    double showing = 0.3;            // of it what stays this thread's where the picture is drawn beside it
    bool drawing = false;            // one is being drawn so, or waits to be shown
    double work = 0, pictures_ms = 0;  // the game's own in a step; the pictures' in this one
    bool slept = false;         // in this step's wait
    bool unseen = false;        // nothing was shown since the wait before it
    uint64_t shown_before = 0;  // the frames as that one began
};

D3D9Options g_options;
Game* g_game = nullptr;  // never destroyed: the process ends with the game
std::atomic<bool> g_finished{false};

void report(std::string_view line) { log_error("d3d9: %.*s\n", int(line.size()), line.data()); }

// The renderer as the engine shares it: the picture's (game_picture.hpp) over the device's, which keep it.
std::shared_ptr<d3d9::Renderer> shared_renderer(Game& g) {
    return {std::shared_ptr<void>(), &game_picture().start(g.device, *g.presenter)};
}

std::optional<d3d9::GuestRange> guest_range(uint32_t size) {
    size = (size + VirtualMemory::kGranularity - 1) / VirtualMemory::kGranularity * VirtualMemory::kGranularity;
    const uint32_t at = vm().reserve(0, size, kReadWrite, true);
    if (!at) return std::nullopt;
    if (!vm().commit(at, size, kReadWrite)) {
        vm().release(at);
        return std::nullopt;
    }
    return d3d9::GuestRange{at, size};
}

void set_gamma(Game& g, std::span<const uint16_t, 3 * 256> ramp) {
    if (g.gamma_set && std::equal(ramp.begin(), ramp.end(), &g.gamma[0][0])) return;
    std::copy(ramp.begin(), ramp.end(), &g.gamma[0][0]);
    g.gamma_set = true;
    uint8_t bytes[3][256];
    for (size_t channel = 0; channel < 3; ++channel)
        for (size_t k = 0; k < 256; ++k) bytes[channel][k] = uint8_t(g.gamma[channel][k] >> 8);
    g.presenter->set_gamma_ramp(bytes);
}

// The shaders and pipelines drawn with so far, for the next run, which then has them before it draws.
std::filesystem::path programs_file() { return g_options.cache_dir / "d3d9_programs.cache"; }
void keep_programs(Game& g) {
    const uint32_t made = g.device.pipelines();
    if (g_options.cache_dir.empty() || made == g.programs_kept || g.presenter->lost()) return;
    g.programs_kept = made;
    g.kept_at = Steady::now();
    // Sealed and written on the files' thread: made durable, a file takes 10 to 150 ms.
    platform::file_writes().post([bytes = g.engine->save_programs(), file = programs_file()]() -> std::string {
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        const auto seal = gfx::cache_seal(text);
        if (!platform::atomic_write(file, std::string(seal.data(), seal.size()).append(text)))
            log_error("d3d9: %s can't be written\n", utf8_path(file).c_str());
        return {};
    }, platform::kProgramsFileSlot);
}
void load_programs(Game& g) {
    std::string file;
    std::string_view text;  // (with none: what the game is known to draw with)
    if (!g_options.cache_dir.empty() && platform::read_file(programs_file(), file) && file.starts_with(gfx::kCacheSeal))
        text = gfx::unsealed_cache(file).value_or(text);
    g.engine->load_programs(std::as_bytes(std::span(text.data(), text.size())));
}

void dump(Game& g) {
    const uint64_t n = ++g.pictures;
    if (!g_options.dump_dir.empty() && !g_finished && n % g_options.dump_every == 0)
        gfx::write_png_later(utf8_path(g_options.dump_dir / frame_name(n)), g.presenter->read_frame());
    const auto now = Steady::now();
    if (g_options.times && g.times.shown != Steady::time_point{} && game_picture().two_steps())
        g.times.gaps.push_back(std::chrono::duration<float, std::milli>(now - g.times.shown).count());
    g.times.shown = now;
}

// ---- Pictures between two steps
// Some of the game's loops wait until a step's time is over, 2 ms at a time or asking for the time alone. The pictures between are made in that
// wait, by the same thread, which has nothing else to do; those the game has no time for are drawn beside it while it
// goes on. The game's own clock and its step stay as they are: where there is no second thread for it, a picture that
// would take longer than is left of the step is put off until the game's next frame is there.
// (Also where the player made the game so fast that its steps come faster than the pictures: shown one by one, as at the
// game's own rate, they would hold it back.)
float pictures_rate() { return game_picture().rate() == 0 ? 60.0f : game_picture().rate(); }
bool wants_between(const Game& g) {
    const float rate = game_picture().rate();
    if (!g_options.present_between) return false;
    return rate < 0 || (rate != 0 && rate > 1000.0f / float(g.step) + 1) || comfort::steps_crowd(pictures_rate());
}

// (Soon taken for more, slowly for less.)
void note_cost(double& cost, double ms) { cost += (std::min(ms, 12.0) - cost) / (ms > cost ? 2 : 16); }

void present_between(Game& g, const gfx::Frame& picture, Steady::time_point start) {
    if (picture.image && !g.presenter->lost()) g_options.present_between(*g.presenter, picture);
    game_picture().picture_done();
    if (picture.image && !g.presenter->lost()) dump(g);
    g.between.drawn(clock::now());
    const double ms = std::chrono::duration<double, std::milli>(Steady::now() - start).count();
    g.pictures_ms += ms;
    ++g.times.between, g.times.between_ms += ms, g.times.between_most = std::max(g.times.between_most, ms);
}

// What is drawn beside this thread, shown; waited for, if it isn't there.
void show_drawn(Game& g) {
    if (!std::exchange(g.drawing, false)) return;
    const auto start = Steady::now();
    game_picture().wait();
    const auto drawn = Steady::now();
    present_between(g, game_picture().finish_between(), start);
    const double showing = std::chrono::duration<double, std::milli>(Steady::now() - drawn).count(), beside = game_picture().between_ms();
    note_cost(g.showing, showing), note_cost(g.cost, showing + beside);
    ++g.times.beside, g.times.beside_ms += beside;
}

void show_between(Game& g, float at) {
    show_drawn(g);
    const auto start = Steady::now();
    present_between(g, game_picture().draw_between(at), start);
    note_cost(g.cost, std::chrono::duration<double, std::milli>(Steady::now() - start).count());
}

double ms_between(clock::Clock::time_point from, clock::Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

// QILIN_BESIDE=lose:N or end:N (the tests): the device is lost, or the game ends, as the Nth picture drawn beside the
// game is being drawn.
void try_beside(Game& g) {
    static const char* const wanted = std::getenv("QILIN_BESIDE");
    if (!wanted) return;
    static const std::string_view what(wanted);
    static uint64_t left = std::strtoull(what.substr(std::min(what.find(':') + 1, what.size())).data(), nullptr, 10);
    if (!left || --left) return;
    log_out("d3d9: QILIN_BESIDE=%s, and the picture is %s\n", wanted, game_picture().between_drawn() ? "drawn already" : "being drawn");
    if (what.starts_with("lose")) g.device.pretend_loss();
    if (what.starts_with("end")) g_options.over = true;  // (once the call is over)
}

// The next picture, drawn while the game goes on.
void begin_beside(Game& g, clock::Clock::time_point now) {
    if (g.drawing || g_finished) return;  // (the game's end waits for what is being drawn, and not for more)
    game_picture().start_between(g.between.at(g.between.moment(now)));
    g.drawing = true;
    try_beside(g);
}

// Whether the step that begins needs its time for itself. A game's thread with time to spare draws the picture at once:
// beside it, a picture is shown when the game comes round to it. (Virtual time has no later.)
bool step_is_long(const Game& g) { return clock::is_virtual() || g.work + g.cost > double(comfort::step_ms(g.step)) / 4; }

// A picture due while the game draws its next step, if the step has the time.
void while_drawing() {
    Game* const g = g_game;
    if (!g || !sched::on_main_thread() || g->presenter->lost() || !game_picture().two_steps()) return;
    if (g->drawing) {
        if (game_picture().between_drawn()) show_drawn(*g);
        return;
    }
    const auto now = clock::now();
    if (g->between.due() > now) return;
    const bool beside = game_picture().can_start_between();
    if (!clock::is_virtual()) {
        const double spent = ms_between(g->waited, now);
        const double left = std::max(g->work - (spent - g->pictures_ms), 0.0);
        const double until = beside ? std::max(left, g->cost) + g->showing : left + g->cost;
        if (spent + until > double(comfort::step_ms(g->step)) - 2) return;
    }
    if (!beside) return show_between(*g, g->between.at(g->between.moment(now)));
    begin_beside(*g, now);
}

const game::at::StepWait* step_wait(const rt::Context& c, uint32_t game::at::StepWait::* place) {
    if (!g_game || !sched::on_main_thread()) return nullptr;
    const auto* const site = std::ranges::find(game::at::kStepWaits, ld32(c, c.esp), place);
    return site == std::ranges::end(game::at::kStepWaits) ? nullptr : site;
}
// The same for a loop that asks for the time over and over, and never sleeps.
const game::at::StepWait* polled_wait(const rt::Context& c) {
    if (!g_game || !sched::on_main_thread()) return nullptr;
    const auto* const site = std::ranges::find(game::at::kPolledWaits, ld32(c, c.esp), &game::at::StepWait::asked);
    return site == std::ranges::end(game::at::kPolledWaits) ? nullptr : site;
}

// A loop that begins goes through some steps before it shows anything, and waited out the time of each with the last
// scene's picture standing. The steps stay as they are, their time too: the game's clock moves on by it at once, but for
// what the game's other threads have to do meanwhile.
void pass_unseen(uint32_t ms) {
    if (sched::others_ready()) sched::yield();
    else sched::leap(std::chrono::milliseconds(ms));
}

// The pictures due until `end`, made; `over`: when the game's step is.
void pictures_until(Game& g, clock::Clock::time_point end, clock::Clock::time_point over) {
    using std::chrono::milliseconds;
    // (One begun late in the step may take longer than the step: the game goes on then, and doesn't wait for it.)
    while (g.drawing && !clock::is_virtual() && !game_picture().between_drawn()) {
        const auto now = clock::now();
        if (now >= end) return;
        sched::sleep_until(std::min(end, now + milliseconds(1)));
    }
    show_drawn(g);
    while (g.between.due() <= end && !g.presenter->lost()) {
        const auto at = std::max(g.between.due(), clock::now());
        const auto done = at + std::chrono::duration_cast<clock::Clock::duration>(std::chrono::duration<double, std::milli>(g.cost));
        const bool late = !clock::is_virtual() && done > over;
        if (late && !game_picture().can_start_between()) {
            ++g.times.late;
            break;
        }
        if (at > clock::now()) sched::sleep_until(at);
        if (late) {
            begin_beside(g, clock::now());
            break;
        }
        show_between(g, g.between.at(g.between.moment(clock::now())));
    }
    if (clock::now() < end) sched::sleep_until(end);
}

// Each of those loops asks for the time, also where the step has taken all of it and there is nothing to wait for.
void step_asked(rt::Context& c) {
    comfort::time_asked(c);
    const auto* const polled = polled_wait(c);
    const auto* const site = polled ? polled : step_wait(c, &game::at::StepWait::asked);
    if (!site) return;
    Game& g = *g_game;
    if (!std::exchange(g.slept, false)) g.unseen = std::exchange(g.shown_before, frames_shown()) == frames_shown();
    const auto now = clock::now();
    g.stepped = true, g.step = site->step;
    if (site->asked == game::at::kStepWaits[2].asked) game_view().land_battle();
    for (const int open : {0, 2, 4})
        if (site->asked == game::at::kStepWaits[open].asked) game_view().open_scene();
    const bool first = !std::exchange(g.began, true);
    if (first) {
        g.step_began = g.waited;
        const double length = ms_between(std::exchange(g.asked, now), now);
        if (g_options.times && length < 500) g.times.lengths.push_back(float(length));  // (longer: another scene between)
        g.work += (std::clamp(ms_between(g.step_began, now) - g.pictures_ms, 0.0, 40.0) - g.work) / 8;
    }
    if (first && polled && game_picture().keeps_steps() && game_picture().two_steps() && !g.presenter->lost()) {
        // (To the last millisecond, which the game finds by itself: its steps are as long as ever.)
        const auto over = g.step_began + std::chrono::milliseconds(comfort::step_ms(site->step));
        if (const auto end = over - std::chrono::milliseconds(1); end > now) pictures_until(g, end, over);
    }
    g.pictures_ms = 0;
    g.waited = clock::now();
}

// Also in any other sleep of the game's during such a step: it takes 20 ms in the middle of each while it has something
// to load (0x4D147F). That one is to last no longer than asked for, so its pictures have to be done by its end.
bool wait_for_step(rt::Context& c, uint32_t ms) {
    if (!g_game || !sched::on_main_thread()) return false;
    if (comfort::sleeping(c)) return true;
    const auto* const site = step_wait(c, &game::at::StepWait::slept);
    if (site) {
        g_game->slept = true;
        if (g_game->unseen && !g_game->drawing && !clock::is_virtual()) return pass_unseen(ms), true;
    }
    if (!game_picture().keeps_steps() || g_game->presenter->lost()) return false;
    if (!site && (ms < 2 || ms > 1000 || !game_picture().two_steps())) return false;
    Game& g = *g_game;
    using std::chrono::milliseconds;
    const auto end = clock::now() + milliseconds(ms), over = site ? g.step_began + milliseconds(comfort::step_ms(site->step)) : end;
    const double pictures_ms = g.pictures_ms;
    pictures_until(g, end, over);
    if (!site) g.pictures_ms = pictures_ms;  // (the sleep takes its time with and without them)
    return true;
}

// The game's frame kept in place of drawn. False: it is there as any other, to be shown.
bool step_over(Game& g, const d3d9::FinishedFrame& frame) {
    if (!game_picture().end_step(frame)) {
        g.drawn_live = 60;
        g.between.reset();
        return false;
    }
    frame_shown();
    ++g.times.steps;
    const auto now = clock::now();
    g.between.set_rate(pictures_rate());
    g.between.step(game_view().clocked(), now);
    // (The loop has ended, or this is its first step: as it is, now.)
    const bool goes_on = std::exchange(g.stepped, false) && wants_between(g);
    bool beside = false;
    g.began = false;
    if (!goes_on || !game_picture().two_steps()) show_between(g, 1);
    else if (g.between.due() <= now && !(beside = step_is_long(g) && game_picture().can_start_between())) show_between(g, g.between.at(g.between.moment(now)));
    if (!goes_on && !game_picture().photo_wanted()) {
        game_picture().keep_steps(false);
        g.between.reset();
    }
    if (g.presenter->lost()) return true;
    if (g_options.step_over) g_options.step_over(*g.presenter);
    // (After what the shell does with the presenter between two frames, its menu among it.)
    if (beside && !g.presenter->lost() && game_picture().two_steps() && game_picture().can_start_between()) begin_beside(g, clock::now());
    return true;
}

// The times of a frame, or of a step kept in place of one, whose Present began at `start`; `others`: ms of it that were
// pictures between steps.
void frame_over(Game& g, Steady::time_point start, bool presented, double others = 0) {
    const auto now = Steady::now();
    (presented ? g.times.present : g.times.step_ms) += std::chrono::duration<double, std::milli>(now - start).count() - others;
    if (g.times.last == Steady::time_point{}) g.times.cpu_start = g.times.stretch_cpu = thread_cpu_ms();
    if (g.times.last != Steady::time_point{} && g_options.times) {
        g.times.cpu_last = thread_cpu_ms();
        g.times.frames.push_back(std::chrono::duration<float, std::milli>(now - g.times.last).count());
        say_long_frame(g.times);
        say_stretch(g.times, g.device, *g.presenter);
    }
    if (g.times.last == Steady::time_point{}) {
        profiler::first_frame(start_ms());
    } else {
        const auto since = [&](Steady::time_point t) {
            return std::chrono::duration<double, std::milli>(t - g.times.last).count();
        };
        profiler::frame(since(now), since(start));
    }
    g.times.last = now;
    if (now - g.kept_at > std::chrono::seconds(20)) game_picture().wait(), keep_programs(g), g.kept_at = now;
    ++g.times.count;
}

// A frame the game finished. Nothing is read back but for --dump-frames.
bool show(Game& g, const d3d9::FinishedFrame& frame) {
    if (!g_options.state_log.empty()) {
        const auto logging = Steady::now();
        log_state(g_options.state_log);
        g.times.logged += std::chrono::duration<double, std::milli>(Steady::now() - logging).count();
    }
    // (A picture of the steps before this one, and no part of what this one takes.)
    show_drawn(g);
    if (g.presenter->lost()) return false;
    const auto start = Steady::now();
    const double others = g.times.between_ms;
    set_gamma(g, frame.gamma);
    if (game_picture().keeps_steps() && step_over(g, frame)) {
        frame_over(g, start, false, g.times.between_ms - others);
        return !g.presenter->lost();
    }
    const gfx::Frame picture = game_picture().finish(frame);
    if (!picture.image) return false;
    if (g_options.present) g_options.present(*g.presenter, picture);
    else g.presenter->present(picture);
    if (g.presenter->lost()) return false;
    if (!frames_shown()) g.times.first_ms = start_ms(), start_step("the first picture");
    frame_shown();
    game_picture().frame_done();
    dump(g);
    if (g.drawn_live) --g.drawn_live;
    g.began = false;
    if ((std::exchange(g.stepped, false) && wants_between(g) && !g.drawn_live) || game_picture().photo_wanted()) {
        g.pictures_ms = 0;
        game_picture().keep_steps(true);
    }
    frame_over(g, start, true);
    return true;
}

// Another device after a lost one: every image goes, the presenter and the renderer are made again, and the game,
// told by Present that its device is lost, resets it.
void renew(Game& g, const rt::Context& c) {
    game_picture().wait();  // (the picture drawn beside this thread ends soon: nothing is drawn on a lost device)
    log_error("d3d9: %s: the graphics device is made again\n", g.presenter->lost_why().c_str());
    if (g_options.lost) g_options.lost(*g.presenter);
    const bool elsewhere = g.presenter->lost_elsewhere();
    const auto programs = g.engine->save_programs();
    g.engine->replace_renderer(nullptr);
    game_picture().stop();
    g.drawing = false;
    g.device.stop();
    std::string why;
    // (A driver brought up to date takes its card away for some seconds, and may need half a minute. Another card is no
    // help before that: the game would stay on the slower one.)
    for (const auto began = Steady::now();;) {
        const auto gone = Steady::now() - began;
        if (g.presenter->renew(elsewhere || gone > std::chrono::seconds(8), &why) && g.device.start(*g.presenter, report, &why)) break;
        if (const double seconds = std::chrono::duration<double>(gone).count(); g_options.waiting ? !g_options.waiting(seconds, why) : seconds > 60)
            stop(c, "no graphics device again: " + why);
        std::this_thread::sleep_for(std::chrono::milliseconds(gone > std::chrono::seconds(1) ? 250 : 100));
    }
    g.gamma_set = false;
    g.engine->replace_renderer(shared_renderer(g));
    g.engine->load_programs(programs);
    g.programs_kept = 0;
    if (g_options.made) g_options.made(*g.presenter);
}

void method(rt::Context& c);

uint32_t method_address(d3d9::GuestInterface type, uint32_t slot) {
    static std::deque<std::string> names;  // (the registry keeps their addresses)
    names.push_back(std::string(d3d9::guest_interface_name(type)) + "::" + std::string(d3d9::guest_method({type, slot}).name));
    return native_callback(names.back().c_str(), method, uint32_t(type) << 16 | slot);
}

std::shared_ptr<const CursorImage> pointer_image(const d3d9::CursorPicture& picture) {
    auto image = std::make_shared<CursorImage>();
    CursorImage::Frame frame{picture.width, picture.height, picture.hot_x, picture.hot_y, {}};
    frame.rgba.resize(picture.bgra.size());
    for (size_t k = 0; k + 3 < picture.bgra.size(); k += 4)
        for (const size_t channel : {0u, 1u, 2u, 3u})
            frame.rgba[k + channel] = std::to_integer<uint8_t>(picture.bgra[k + (channel < 3 ? 2 - channel : 3)]);
    image->frames.push_back(std::move(frame));
    image->order = {0};
    image->ticks = {1};
    return image;
}

d3d9::GuestConfig guest_config(Game& g) {
    d3d9::GuestConfig config;
    const auto card = g.device.card();
    config.adapter = {card.name, card.vendor, card.device};
    constexpr std::array<std::array<uint32_t, 2>, 14> sizes{{{640, 480}, {800, 600}, {1024, 768}, {1152, 864}, {1280, 720},
        {1280, 768}, {1280, 800}, {1280, 960}, {1280, 1024}, {1360, 768}, {1440, 900}, {1600, 900}, {1600, 1200}, {1920, 1080}}};
    for (const uint32_t format : {kX8R8G8B8, kR5G6B5})
        for (const auto& [width, height] : sizes) config.display_modes.push_back({width, height, 60, format});
    config.current_mode = d3d9::DisplayMode{g_options.desktop_width, g_options.desktop_height, 60, kX8R8G8B8};
    if (std::ranges::none_of(config.display_modes, [&](const d3d9::DisplayMode& mode) {
            return mode.width == config.current_mode->width && mode.height == config.current_mode->height;
        }))
        for (const uint32_t format : {kX8R8G8B8, kR5G6B5})
            config.display_modes.push_back({g_options.desktop_width, g_options.desktop_height, 60, format});
    config.picture_size = [](uint32_t width, uint32_t height) { game_picture().picture_size(width, height); };
    config.before_draw = [](const d3d9::DrawCall& draw, const d3d9::DrawFacts& facts) { game_picture().before_draw(draw, facts); };
    config.image_sink = [&g](const d3d9::FinishedFrame& frame) { return show(g, frame); };
    config.method_address = method_address;
    config.more_memory = guest_range;
    config.clock = [] { return std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now().time_since_epoch()); };
    config.window_is_live = [](uint32_t) { return window_exists(); };
    config.cursor = [](const d3d9::CursorPicture* picture) {
        if (g_options.cursor) g_options.cursor(picture ? pointer_image(*picture) : nullptr);
    };
    config.report = report;
    if (g_options.record) {
        config.record.wanted = g_options.record;
        config.record.finished = [](uint64_t first, std::span<const std::byte> bytes) {
            const auto file = g_options.record_dir / strf("frame_%06llu.p3d9", static_cast<unsigned long long>(first));
            if (platform::atomic_write(file, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())))
                log_out("d3d9: %s: %.1f MB\n", utf8_path(file).c_str(), double(bytes.size()) / 1e6);
            else log_error("d3d9: %s can't be written\n", utf8_path(file).c_str());
        };
    }
    return config;
}

Game& game(rt::Context& c) {
    if (g_game) return *g_game;
    auto made = std::make_unique<Game>();
    Game& g = *made;
    start_step("the game asks for Direct3D");
    g.memory.base = c.mem;
    gfx::Config config;
    if (g_options.configure) g_options.configure(config);
    if (!g_options.cache_dir.empty()) config.pipeline_cache = utf8_path(g_options.cache_dir / "vulkan_pipelines.cache");
    g.device.join(config);
    std::string why;
    g.presenter = gfx::Presenter::create(config, &why);
    if (!g.presenter) stop(c, "the game needs Vulkan 1.3: " + why);
    if (!g.device.start(*g.presenter, report, &why)) stop(c, "the game's renderer can't start: " + why);
    log_out("d3d9: %s\n", g.presenter->device_name().c_str());
    start_step("the graphics device");
    const auto arena = guest_range(kArena);
    if (!arena) stop(c, "no room in the game's memory for Direct3D's objects");
    g.engine = d3d9::make_guest_engine(arena->address, arena->size, shared_renderer(g), guest_config(g));
    load_programs(g);
    start_step("the last run's programs");
    profiler::at_start();
    g_game = made.release();
    if (g_options.made) g_options.made(*g.presenter);
    return g;
}

// QILIN_LOSE_DEVICE=reset: the device is lost as the game first resets it.
bool lose_at_reset() {
    static bool wanted = [] {
        const char* const e = std::getenv("QILIN_LOSE_DEVICE");
        return e && std::string_view(e) == "reset";
    }();
    return std::exchange(wanted, false);
}

uint32_t call(rt::Context& c, Game& g, d3d9::GuestThunk thunk, uint32_t count) {
    std::array<uint32_t, 12> args{};
    for (uint32_t k = 0; k < count; ++k) args[k] = arg(c, int(k));
    const bool resets = thunk.type == d3d9::GuestInterface::device && thunk.slot == kDeviceReset;
    if (resets && lose_at_reset()) g.device.pretend_loss();
    for (int tries = 1;; ++tries) {
        const uint32_t result = g.engine->call(uint32_t(thunk.type), thunk.slot, std::span(args).first(count), g.memory);
        g.device.tell_loss();  // (the renderer's own, which the presenter hasn't seen)
        if (!g.presenter->lost()) return result;
        renew(g, c);
        // (What the game asked for with this Reset is done on the new device: it needn't know.)
        if (!resets || tries == 3) return result;
    }
}

void method(rt::Context& c) {
    const uint32_t tag = native_tag();
    const d3d9::GuestThunk thunk{d3d9::GuestInterface(tag >> 16), tag & 0xFFFF};
    const d3d9::GuestMethod& m = d3d9::guest_method(thunk);
    Game& g = *g_game;
    const uint32_t created_with = thunk.type == d3d9::GuestInterface::factory && thunk.slot == kCreateDevice ? arg(c, 4) : 0;
    if (thunk.type == d3d9::GuestInterface::device && thunk.slot == kDevicePresent) {
        static bool settled = false;
        settled = settled || settle_effects(c);
        settle_piracopedia(c);
        comfort::picture(c);
        chronicle::picture(c);
    }
    const auto start = g_options.times ? Steady::now() : Steady::time_point{};
    // (What the call itself took: no pictures between steps that were made in it, and no log of the state.)
    const double others = g.times.between_ms + g.times.logged;
    const uint32_t result = call(c, g, thunk, m.args);
    if (g_options.times) {
        const double ms = std::chrono::duration<double, std::milli>(Steady::now() - start).count() - (g.times.between_ms + g.times.logged - others);
        auto& spent = g.times.methods[tag];
        g.times.calls += ms, spent.ms += ms, ++spent.count;
    }
    // Direct3D leaves the processor calculating with 24 bits, rounding to nearest, unless it is asked not to.
    static bool keeps_precision = false;
    const bool creates = thunk.type == d3d9::GuestInterface::factory && thunk.slot == kCreateDevice;
    if (creates) {
        keeps_precision = (created_with & kFpuPreserve) != 0;
        log_out("d3d9: CreateDevice with flags %X: %s\n", unsigned(created_with), result ? strf("%08X", unsigned(result)).c_str() : "made");
    }
    if ((creates || (thunk.type == d3d9::GuestInterface::device && thunk.slot == kDeviceReset)) && !keeps_precision && !result)
        c.fpcw = (c.fpcw & ~0x0F00u) | 0x3Fu;
    if (m.returns_float) ret_float(c, double(std::bit_cast<float>(result)), m.args * 4u);
    else ret(c, m.returns_value ? result : c.eax, m.args * 4u);
    if (g_options.over || (g_options.max_frames && frames_shown() >= g_options.max_frames)) end_process(0);
}

void create9(rt::Context& c) { ret(c, call(c, game(c), {d3d9::GuestInterface::exports, 0}, 1), 4); }

}  // namespace

D3D9Options& d3d9_options() { return g_options; }
gfx::Presenter* d3d9_presenter() { return g_game ? g_game->presenter.get() : nullptr; }

bool record_d3d9(std::string_view frames, const std::filesystem::path& folder) {
    g_options.record = d3d9::parse_recorded_frames(frames);
    g_options.record_dir = folder;
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    return g_options.record && !ec;
}

void register_d3d9() {
    register_import("d3d9.dll", "Direct3DCreate9", create9);
    set_sleep_hook(wait_for_step);
    set_time_hook(step_asked);
    set_save_hook(comfort::saving);
    set_letter_hook(comfort::letter);
    set_key_hook([](uint32_t key, bool shift) { return !comfort::key(key, shift) || desk::key(key, shift); });
    game_picture().set_kept(while_drawing);
}

void finish_d3d9() {
    if (g_finished.exchange(true)) return;
    profiler::finish();
    // (Nor may the thread that draws beside the game's be in the driver as the process ends, whoever ends it.)
    for (int k = 0; k < 2000 && !game_picture().between_drawn(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (g_game && sched::on_main_thread()) {
        // (The process's end stops its threads where they are: one in the driver would leave its locks held for the
        // driver's own end.)
        if (g_game->device.running()) g_game->device.stop_preparing(std::chrono::seconds(5));
        keep_programs(*g_game);
    }
    (void)platform::file_writes().wait(std::chrono::seconds(10));
    if (const size_t left = gfx::finish_png_writes(std::chrono::seconds(10)))
        log_error("qilin: %zu screenshots weren't written: the drive took more than 10 s\n", left);
    if (!g_game || !g_options.times || g_game->times.frames.empty()) return;
    auto& t = g_game->times;
    std::vector<float> sorted = t.frames;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (const float ms : sorted) sum += double(ms);
    const auto at = [&](double part) { return double(sorted[size_t(double(sorted.size() - 1) * part)]); };
    log_out(
        "d3d9: %zu frames: %.2f ms each on average, half under %.2f, one in a hundred over %.2f; of it %.2f ms in "
        "Direct3D, "
        "%.2f of that presenting; %.2f computing\n",
        sorted.size(), sum / double(sorted.size()), at(0.5), at(0.99), t.calls / double(t.count),
        t.present / double(t.count), (t.cpu_last - t.cpu_start) / double(sorted.size()));
    std::vector<std::pair<double, uint32_t>> most;
    for (const auto& [tag, spent] : t.methods) most.emplace_back(spent.ms, tag);
    std::sort(most.rbegin(), most.rend());
    for (size_t k = 0; k < most.size() && k < 12; ++k) {
        const d3d9::GuestThunk thunk{d3d9::GuestInterface(most[k].second >> 16), most[k].second & 0xFFFF};
        const auto& spent = t.methods[most[k].second];
        log_out("d3d9:   %-28.*s %7.1f calls a frame, %.3f ms\n", int(d3d9::guest_method(thunk).name.size()), d3d9::guest_method(thunk).name.data(),
                double(spent.count) / double(t.count), spent.ms / double(t.count));
    }
    // What the game asked for at all, by name.
    std::string called;
    for (const auto& [tag, spent] : t.methods) {
        const d3d9::GuestThunk thunk{d3d9::GuestInterface(tag >> 16), tag & 0xFFFF};
        called += strf(" %s::%s", std::string(d3d9::guest_interface_name(d3d9::GuestInterface(tag >> 16))).c_str(),
                       std::string(d3d9::guest_method(thunk).name).c_str());
    }
    log_out("d3d9: called:%s\n", called.c_str());
    log_out("d3d9: %llu frames over 50 ms, %.0f ms in all; the longest %.0f ms; the first picture %.0f ms after the start\n",
            static_cast<unsigned long long>(t.long_frames), t.long_ms, double(sorted.back()), t.first_ms);
    log_out("d3d9: %u pipelines had to be made during a draw\n", g_game->device.pipelines());
    if (!t.lengths.empty()) {
        double all = 0;
        for (const float l : t.lengths) all += double(l);
        log_out("d3d9: the game's steps: %zu, %.2f ms each\n", t.lengths.size(), all / double(t.lengths.size()));
    }
    if (const ObjectMotion::Counts& m = game_picture().motion_counts(); m.pictures) {
        const auto each = [&](uint64_t n) { return double(n) / double(m.pictures); };
        log_out("d3d9: motion for FSR 3 in %llu pictures, in %.3f ms: of %.1f draws %.1f stood still, %.1f were drawn again, "
                "%.1f were new, %.1f covered, %.1f refused\n", static_cast<unsigned long long>(m.pictures), m.ms / double(m.pictures),
                each(m.draws), each(m.still), each(m.moved), each(m.alone), each(m.covers), each(m.refused));
    }
    if (d3d9::one_thread::checked)
        log_out("d3d9: threads: %u entries into the renderer by the wrong one, %llu by the one beside the game's\n",
                d3d9::one_thread::faults.load(), static_cast<unsigned long long>(d3d9::one_thread::entries.load()));
    if (!t.between) return;
    if (t.beside)
        log_out("d3d9: %llu of the pictures between steps drawn beside the game's thread, in %.2f ms each\n",
                static_cast<unsigned long long>(t.beside), t.beside_ms / double(t.beside));
    std::vector<float> gaps = t.gaps;
    std::sort(gaps.begin(), gaps.end());
    const auto gap = [&](double part) { return gaps.empty() ? 0.0 : double(gaps[size_t(double(gaps.size() - 1) * part)]); };
    log_out("d3d9: %llu steps, %llu pictures between them: %.2f ms each, %.2f at most; a step kept in %.2f ms; %llu put off; "
            "from picture to picture half under %.2f ms, one in twenty over %.2f, one in a hundred over %.2f\n",
            static_cast<unsigned long long>(t.steps), static_cast<unsigned long long>(t.between), t.between_ms / double(t.between),
            t.between_most, t.step_ms / double(std::max<uint64_t>(t.steps, 1)), static_cast<unsigned long long>(t.late), gap(0.5), gap(0.95), gap(0.99));
    const Between::Counts& b = game_picture().between_counts();
    log_out("d3d9: between: %llu pairs of steps, %llu cuts, %llu drawn after all; %llu draws, %llu with a partner, %llu moving, "
            "%llu with moving vertices, %llu jumped, %llu alone\n",
            static_cast<unsigned long long>(b.steps), static_cast<unsigned long long>(b.cuts), static_cast<unsigned long long>(b.settled),
            static_cast<unsigned long long>(b.draws), static_cast<unsigned long long>(b.matched), static_cast<unsigned long long>(b.moved),
            static_cast<unsigned long long>(b.vertices), static_cast<unsigned long long>(b.jumped), static_cast<unsigned long long>(b.alone));
}

}  // namespace qilin::host::win
