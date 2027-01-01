// The present layer without a window: the test card through each of the
// picture's options and read back. 77: no Vulkan device here (skipped).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "avi.hpp"
#include "file_store.hpp"
#include "host/film.hpp"
#include "jpeg.hpp"
#include "log.hpp"
#include "present.hpp"
#include "test_card.hpp"

using namespace qilin;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) ++failures, qilin::log_error("FAIL: %s\n", what);
}

// The largest difference of a colour between two pictures of one size, or the mean of them.
struct Apart {
    int most = 255;
    double mean = 255;
};
Apart apart(const gfx::Image& a, const gfx::Image& b) {
    if (a.width != b.width || a.height != b.height || a.rgba.size() != b.rgba.size() || a.rgba.empty()) return {};
    Apart d{0, 0};
    for (size_t k = 0; k < a.rgba.size(); ++k) {
        if (k % 4 == 3) continue;
        const int one = std::abs(int(a.rgba[k]) - int(b.rgba[k]));
        d.most = std::max(d.most, one), d.mean += one;
    }
    d.mean /= double(a.rgba.size() / 4 * 3);
    return d;
}

gfx::Image clockwise(const gfx::Image& from) {
    gfx::Image to{from.height, from.width, std::vector<uint8_t>(from.rgba.size())};
    for (uint32_t y = 0; y < from.height; ++y)
        for (uint32_t x = 0; x < from.width; ++x)
            std::copy_n(&from.rgba[(size_t(y) * from.width + x) * 4], 4, &to.rgba[(size_t(x) * to.width + (from.height - 1 - y)) * 4]);
    return to;
}

}  // namespace

// Our own JPEG and AVI files: a picture comes back nearly as it was, and a film says what is in it.
void jpeg_and_film() {
    gfx::Image want;
    want.width = 53, want.height = 37, want.rgba.resize(53 * 37 * 4, 255);
    for (uint32_t y = 0; y < 37; ++y)
        for (uint32_t x = 0; x < 53; ++x) want.rgba[(y * 53 + x) * 4] = uint8_t(4 * x), want.rgba[(y * 53 + x) * 4 + 1] = uint8_t(6 * y), want.rgba[(y * 53 + x) * 4 + 2] = uint8_t(200 - 3 * x);
    std::string file;
    for (const uint32_t quality : {60u, 90u, 100u}) {
        file = gfx::jpeg(want.rgba.data(), want.width, want.height, quality);
        gfx::Image got;
        check(gfx::jpeg_pixels(file, got.width, got.height, got.rgba) && got.width == 53 && got.height == 37, "a JPEG is read again");
        int64_t off = 0;
        for (size_t k = 0; k < std::min(got.rgba.size(), want.rgba.size()); ++k) off += std::abs(int(got.rgba[k]) - int(want.rgba[k]));
        check(off < int64_t(want.rgba.size()) * (quality > 90 ? 1 : 4), "and is nearly the same");
    }
    gfx::Image none;
    check(!gfx::jpeg_pixels(file.substr(0, 200), none.width, none.height, none.rgba) && !gfx::jpeg_pixels("", none.width, none.height, none.rgba), "half a JPEG is refused");
    const auto path = std::filesystem::temp_directory_path() / "qilin_present_tests.avi";
    {
        gfx::Avi film;
        check(film.open(path, 53, 37, 30, 48000), "a film is begun");
        const std::vector<int16_t> quiet(3200, 5);
        for (int k = 0; k < 3; ++k) film.picture(k == 1 ? std::string() : file), film.sound(quiet);
        check(film.pictures() == 3 && film.sound_frames() == 4800 && film.close(), "and ended");
    }
    std::string bytes;
    check(platform::read_file(path, bytes), "it is there");
    const auto le32 = [&](size_t at) { return uint32_t(uint8_t(bytes[at])) | uint32_t(uint8_t(bytes[at + 1])) << 8 | uint32_t(uint8_t(bytes[at + 2])) << 16 | uint32_t(uint8_t(bytes[at + 3])) << 24; };
    const size_t movie = bytes.find("movi"), index = bytes.rfind("idx1");
    check(bytes.size() > 400 && le32(4) == bytes.size() - 8 && le32(movie - 4) == index - movie && le32(index + 4) == 16 * 6, "its sizes are right");
    const size_t header = bytes.find("hdrl");
    check(header + le32(header - 4) == movie - 8 && le32(bytes.find("avih") + 8 + 16) == 3, "and its header's");
    for (size_t k = 0; k < 6; ++k) check(bytes.compare(movie + le32(index + 8 + 16 * k + 8), 4, bytes, index + 8 + 16 * k, 4) == 0, "each part is where the index says");
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// A film under way keeps its size, as the window's shape changes; each picture stands at the time it was asked for.
std::string g_told;
void film_keeps_its_size() {
    using Film = qilin::host::Film;
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "qilin_present_tests-film.avi";
    Film film(+[](std::string what) { g_told = std::move(what); });
    film.set({.rate = 30, .lines = 48, .sound = false});
    check(film.begin(path) && film.size().first == 0, "a film begins, of no size yet");
    const auto picture = [](uint32_t w, uint32_t h) {
        gfx::Image im;
        im.width = w, im.height = h, im.rgba.assign(size_t(w) * h * 4, 128);
        return im;
    };
    Film::Clock::time_point now{std::chrono::seconds(5)};
    for (int k = 0; k < 10; ++k, now += std::chrono::milliseconds(34)) {
        check(film.due(now), "a picture is wanted each thirtieth");
        const auto [w, h] = film.size();
        check(k == 0 ? w == 0 : w == 64 && h == 48, "the film's size is known from its first picture on");
        film.picture(k == 4 ? picture(80, 48) : picture(64, 48), film.time());  // (one asked for before it began)
    }
    film.end();
    film.finish();
    std::string bytes;
    check(qilin::platform::read_file(path, bytes) && bytes.find("avih") != std::string::npos, "the film is written");
    const auto le32 = [&](size_t at) { return uint32_t(uint8_t(bytes[at])) | uint32_t(uint8_t(bytes[at + 1])) << 8 | uint32_t(uint8_t(bytes[at + 2])) << 16 | uint32_t(uint8_t(bytes[at + 3])) << 24; };
    if (const size_t header = bytes.find("avih"); header != std::string::npos) check(le32(header + 8 + 32) == 64 && le32(header + 8 + 16) >= 10, "with its size, and the missed one made up for");
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

int main(int argc, char** argv) {
    jpeg_and_film();
    film_keeps_its_size();
    const std::string folder = argc > 1 ? std::string(argv[1]) + "/" : "";  // the pictures, to look at
    std::string why;
    const auto presenter = gfx::Presenter::create({}, &why);
    if (!presenter) return qilin::log_error("qilin_present_tests: skipped: %s\n", why.c_str()), 77;
    gfx::Presenter& p = *presenter;
    qilin::log_out("qilin_present_tests: %s\n", p.device_name().c_str());
    constexpr uint32_t kW = gfx::TestCard::kWidth, kH = gfx::TestCard::kHeight;
    gfx::TestCard card(p);
    const auto shown = [&](const char* name, uint32_t w, uint32_t h) {
        gfx::Image im = p.read_presented(w, h);
        check(im.width == w && im.height == h, name);
        if (!folder.empty()) check(gfx::write_png(folder + name + ".png", im), "the picture written");
        return im;
    };
    gfx::Picture plain;
    plain.vsync = false;
    p.set_picture(plain);

    // As it came: read back, and shown at its own size.
    p.present(card.draw(0));
    const gfx::Image want = gfx::TestCard::picture(0);
    check(apart(p.read_frame(), want).most == 0, "the frame read back is the card");
    check(apart(shown("plain", kW, kH), want).most <= 1, "the frame shown at its size is the card");

    // For a film, without waiting: the same pictures in turn, each with its time, three under way at most; fitted even
    // where the window shows whole multiples alone.
    check(p.take_presented().image.rgba.empty(), "nothing is taken that wasn't asked for");
    const auto taken = [&] {
        gfx::Presenter::Followed f;
        for (int k = 0; k < 2000 && f.image.rgba.empty(); ++k) {
            f = p.take_presented();
            if (f.image.rgba.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return f;
    };
    check(p.ask_presented(kW, kH, 1.5) && p.ask_presented(960, 480, 2.5) && p.ask_presented(kW, kH, 3.5), "three are asked for");
    check(!p.ask_presented(kW, kH, 4.5), "a fourth is not");
    const gfx::Presenter::Followed first = taken(), second = taken(), third = taken();
    check(first.at == 1.5 && second.at == 2.5 && third.at == 3.5, "in turn");
    check(first.image.width == kW && apart(first.image, want).most <= 1 && apart(third.image, want).most <= 1, "each is the card");
    check(second.image.width == 960 && apart(second.image, p.read_presented(960, 480)).most <= 1, "and of its own size");
    gfx::Picture whole = plain;
    whole.scaling = gfx::Picture::Scaling::Integer;
    p.set_picture(whole);
    check(p.ask_presented(kW * 3 / 2, kH * 3 / 2, 5), "asked for again");
    const gfx::Image filled = taken().image;
    check(!filled.rgba.empty() && (filled.rgba[0] | filled.rgba[1] | filled.rgba[2]) != 0, "no bars around a film's picture");
    check(p.picture().scaling == gfx::Picture::Scaling::Integer, "the window's picture is as it was");
    p.set_picture(plain);

    // Bars beside a picture of another shape; nothing of it outside.
    const gfx::Image wide = shown("wide", 960, 480);
    check(wide.rgba[0] == 0 && wide.rgba[4 * 159] == 0 && wide.rgba[4 * 160] == 255, "black bars beside 4:3 in 2:1");

    // The colours and the gamma ramp.
    gfx::Picture grey = plain;
    grey.saturation = 0;
    p.set_picture(grey);
    const gfx::Image bw = shown("grey", kW, kH);
    bool is_grey = true;
    for (size_t k = 0; k < bw.rgba.size(); k += 4) is_grey &= std::abs(bw.rgba[k] - bw.rgba[k + 1]) <= 1 && std::abs(bw.rgba[k] - bw.rgba[k + 2]) <= 1;
    check(is_grey, "saturation 0 is black and white");
    gfx::Picture warm = plain;
    warm.saturation = 0, warm.warmth = 0.5f;
    p.set_picture(warm);
    const gfx::Image warmer = shown("warm", kW, kH);
    bool redder = true;
    for (size_t k = 0; k < bw.rgba.size(); k += 4)
        if (bw.rgba[k] > 40 && bw.rgba[k] < 200) redder &= warmer.rgba[k] > bw.rgba[k] && warmer.rgba[k + 2] < bw.rgba[k + 2];
    check(redder, "warmth makes greys redder");
    gfx::Picture sharp = plain;
    sharp.sharpening = 1;
    p.set_picture(sharp);
    check(apart(shown("sharp", kW, kH), want).most > 1, "sharpened at its own size");
    p.set_picture(plain);
    uint8_t ramp[3][256];
    for (auto& channel : ramp)
        for (int k = 0; k < 256; ++k) channel[k] = uint8_t(255 - k);
    p.set_gamma_ramp(ramp);
    gfx::Image turned = want;
    for (size_t k = 0; k < turned.rgba.size(); ++k)
        if (k % 4 != 3) turned.rgba[k] = uint8_t(255 - turned.rgba[k]);
    check(apart(shown("ramp", kW, kH), turned).most <= 1, "the gamma ramp turned round");
    for (auto& channel : ramp)
        for (int k = 0; k < 256; ++k) channel[k] = uint8_t(k);
    p.set_gamma_ramp(ramp);

    // SMAA, FSR 1 and the CRT look: each runs, changes the picture, and not into another one.
    const gfx::Image big = shown("fit", 1000, 750);
    const auto option = [&](const char* name, auto change) {
        gfx::Picture q = plain;
        change(q);
        p.set_picture(q);
        const Apart d = apart(shown(name, 1000, 750), big);
        check(d.mean > 0.0005 && d.mean < 60, name);
        qilin::log_out("%s: %.3f apart from the plain picture\n", name, d.mean);
    };
    option("smaa", [](gfx::Picture& q) { q.smaa = true; });
    option("fsr1", [](gfx::Picture& q) { q.fsr = true; });
    // Finer colours: the same picture to a level or two, FSR 1's too.
    gfx::Picture fine = plain;
    fine.fine_colours = true;
    p.set_picture(fine);
    check(apart(shown("fine", kW, kH), want).most <= 1, "finer colours are the card's");
    gfx::Picture upscaled = plain;
    upscaled.fsr = true;
    p.set_picture(upscaled);
    const gfx::Image coarse_fsr = shown("fsr1_coarse", 1000, 750);
    upscaled.fine_colours = true;
    p.set_picture(upscaled);
    check(apart(shown("fsr1_fine", 1000, 750), coarse_fsr).most <= 4, "FSR 1 with finer colours");
    // A wide-gamut screen's own colours: greys stay, and a red is less of its red.
    gfx::Picture managed = plain;
    managed.screen = {0.82f, 0.19f, -0.01f, 0.03f, 0.97f, 0, 0.02f, 0.07f, 0.91f};
    p.set_picture(managed);
    const gfx::Image own = shown("managed", kW, kH);
    bool tamer = true;
    for (size_t k = 0; k < own.rgba.size(); k += 4)
        if (want.rgba[k] > want.rgba[k + 1] + 60 && want.rgba[k] > want.rgba[k + 2] + 60) tamer &= own.rgba[k] < want.rgba[k] && own.rgba[k + 1] >= want.rgba[k + 1];
    check(tamer && apart(own, want).most > 8, "a wide-gamut screen is told less red");
    managed.saturation = 0;
    p.set_picture(managed);
    check(apart(shown("managed_grey", kW, kH), bw).most <= 1, "its greys stay as they are");

    // Turned for a phone's screen (turned.hpp), and turned back here: the same picture, in every look, bars and all.
    for (const auto& [name, change] : std::initializer_list<std::pair<const char*, void (*)(gfx::Picture&)>>{
             {"plain", [](gfx::Picture&) {}}, {"smooth", [](gfx::Picture& q) { q.smooth = true; }}, {"fsr1", [](gfx::Picture& q) { q.fsr = true; }},
             {"crt", [](gfx::Picture& q) { q.look = gfx::Picture::Look::Crt, q.scanlines = 0.5f, q.mask = 0; }}}) {
        gfx::Picture q = plain;
        change(q);
        p.set_picture(q);
        for (const uint32_t wide_as : {1000u, 420u}) {
            const gfx::Image upright = p.read_presented(wide_as, 540);
            for (int turns = 1; turns < 4; ++turns) {
                gfx::Image im = p.read_presented(wide_as, 540, false, turns);
                check(im.width == (turns & 1 ? 540 : wide_as) && im.height == (turns & 1 ? wide_as : 540), "a turned picture's size");
                for (int k = turns; k < 4; ++k) im = clockwise(im);
                const Apart d = apart(im, upright);
                if (d.most > 2) qilin::log_error("%s, %u wide, turned by %d: %d apart, %.3f on average\n", name, wide_as, turns * 90, d.most, d.mean);
                check(d.most <= 2, "a turned picture is the same");
            }
        }
    }
    p.set_picture(plain);

    option("crt", [](gfx::Picture& q) { q.look = gfx::Picture::Look::Crt; });

    // FSR 3: the scene asked for small and jittered, then made whole again.
    gfx::Picture temporal = plain;
    temporal.fsr3 = true, temporal.fsr3_ratio = 1.5f;
    p.set_picture(temporal);
    bool small = false;
    for (int k = 0; k < 24; ++k) {
        const gfx::Frame f = card.draw(0);
        const gfx::Presenter::Scene s = p.scene();
        small |= s.active && s.width < kW && s.width >= kW / 2;
        p.end_scene(f, {});
        p.present(f);
    }
    if (p.refusals().fsr3 != gfx::Presenter::Refusals::Why::No) qilin::log_out("fsr3: this device can't\n");
    else {
        check(small, "FSR 3 asks for a smaller scene");
        const Apart d = apart(shown("fsr3", kW, kH), want);
        qilin::log_out("fsr3: %.3f apart from the card\n", d.mean);
        check(d.mean < 20, "FSR 3's picture is the card's");
    }
    p.set_picture(plain);

    // At twice the resolution the frame read back is the game's size.
    card.let_go();
    {
        gfx::TestCard twice(p, 2);
        p.finish();
        for (int k = 0; k < 3; ++k) p.present(twice.draw(0));
        check(p.resolution_scale_x() == 2 && apart(p.read_frame(), want).most <= 1, "a frame at twice the size");
        check(p.read_frame(true).width == 2 * kW, "the same as rendered");
    }

    // What can't be shown is refused, and the picture stays.
    gfx::Frame nothing;
    p.present(nothing);
    check(apart(p.read_frame(), want).most <= 1, "a frame of nothing leaves the picture");

    // A lost device and another in its place, with the settings there were.
    const uint32_t made = p.device().made;
    p.lose("told so by the test");
    check(p.lost() && p.read_frame().rgba.empty() && !p.device().device, "lost: nothing is drawn");
    check(p.renew(false, &why), "another device on the same card");
    check(!p.lost() && p.device().made == made + 1, "and it is another one");
    if (!p.lost()) {
        p.present(card.draw(7));
        check(apart(p.read_frame(), gfx::TestCard::picture(7)).most == 0, "the card on the new device");
    }
    card.let_go();
    p.finish();
    check(p.validation_errors() == 0, "nothing for the validation layer to say");
    if (failures) return qilin::log_error("%d failed\n", failures), 1;
    qilin::log_out("all passed\n");
    return 0;
}
