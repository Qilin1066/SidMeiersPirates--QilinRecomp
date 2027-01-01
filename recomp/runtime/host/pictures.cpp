#include "pictures.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "clock.hpp"
#include "film.hpp"
#include "game_picture.hpp"
#include "miles_mixer.hpp"
#include "saves.hpp"

namespace qilin::host {
namespace {

Film& film() {
    static Film one(+[](std::string what) { platform::saves::tell(std::move(what)); });
    return one;
}
void hear(const float* frames, uint32_t count) { film().sound(frames, count); }

clock::Clock::time_point g_photo_at{};  // no sooner
int g_photo_steps = 0;

// A picture of the film's size: the game's, without the menu and the bars beside it. Taken a few pictures after it was
// asked for: nobody waits for the card.
void show(gfx::Presenter& p) {
    Film& f = film();
    const bool due = f.due(clock::now());
    while (true) {
        gfx::Presenter::Followed done = p.take_presented();
        if (done.image.rgba.empty()) break;
        f.picture(std::move(done.image), done.at);
    }
    if (!due) return;
    // (A film under way keeps its size, whatever the window's shape becomes.)
    auto [across, lines] = f.size();
    if (!across) lines = f.lines(), across = uint32_t(std::lround(float(lines) * p.picture().aspect)) & ~1u;
    (void)p.ask_presented(across, lines, f.time());
}

}  // namespace

void connect_pictures(ui::GameHooks& hooks) {
    hooks.photo = [](uint32_t later) {
        g_photo_at = clock::now() + std::chrono::milliseconds(later), g_photo_steps = 0;
        game_picture().want_photo(true);
    };
    hooks.photo_ready = [] {
        // (The first steps were drawn without what stands beside the picture.)
        if (!game_picture().photo_there()) return false;
        return ++g_photo_steps >= 4 && clock::now() >= g_photo_at;
    };
    hooks.photo_draw = [](gfx::Presenter& p, const ui::PhotoSight& sight, bool shown) {
        const gfx::Frame frame = game_picture().draw_photo(sight);
        // (A page of the game's stands before an empty world: nothing of it turns.)
        if (!frame.width || game_picture().photo_seen().turned < 3) return false;
        p.present(frame, shown);
        game_picture().picture_done();
        return !p.lost();
    };
    hooks.photo_over = [] { game_picture().want_photo(false); };
    hooks.pictures = [](const platform::Settings::Pictures& s) {
        film().set({.last = s.film, .seconds = s.film_seconds, .rate = s.film_rate, .lines = s.film_lines, .quality = s.quality, .sound = s.film_sound});
        win::mixer::also_to(film().wants_sound() ? hear : nullptr);
    };
    hooks.film_save = [](const std::filesystem::path& file) { return film().save(file); };
    hooks.film_records = [] { return film().recording(); };
    hooks.film_record = [](const std::filesystem::path& file) {
        if (file.empty()) film().end();
        else if (film().begin(file)) win::mixer::also_to(film().wants_sound() ? hear : nullptr);
    };
    hooks.shown = show;
    hooks.stood_still = [] { film().stands_still(); };
}

void finish_pictures() {
    win::mixer::also_to(nullptr);
    film().finish();
}

}  // namespace qilin::host
