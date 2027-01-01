// qilin_d3d9_replay: draws a recording of the game's Direct3D calls (qilin_run --record) with Windows' own Direct3D 9
// and with this project's, and compares the pictures. A developer's tool for Windows; the game itself is not run, and
// no window is shown.
//
//   qilin_d3d9_replay FILE.p3d9... [--out DIR] [--draws] [--state N]... [--save N]... [--at X,Y,RIGHT,BOTTOM]
//                    [--software | --on12]
//
// Without --draws it compares whole frames: the recorded picture with ours drawn again, which must be the same, and ours
// with Direct3D's. With --draws it compares after every call that draws, and gives ours Direct3D's pixels where they
// differ, so that each draw is judged by itself. --state prints the states of a draw, --save writes its pictures.
// --at names the draws that change a part of a target, as Direct3D draws them.
// Direct3D is the graphics driver's, with --software its vertices are processed on the CPU, and with --on12 it is
// Microsoft's over Direct3D 12: where the two disagree, the driver has its own way.
#include "player.hpp"

#include "d3d9_abi.hpp"
#include "d3d9_guest_engine.hpp"
#include "d3d9_record.hpp"
#include "present.hpp"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <utility>

#define DEVICE_SLOT(name) PIRATES_SLOT(IDirect3DDevice9, name)

namespace {

namespace d3d9 = pirates::d3d9;
namespace slots = d3d9::slots;
namespace gfx = qilin::gfx;
using d3d9::GuestInterface;
using d3d9::read32;
using d3d9::recording::Kind;
using replay::Arg;
using replay::Call;
using replay::Picture;

constexpr auto device_type = static_cast<std::uint32_t>(GuestInterface::device);

struct Options {
    std::vector<std::string> files;
    std::string out;
    bool draws{};
    replay::SystemKind system{};
    std::set<std::uint32_t> states;
    std::set<std::uint32_t> saves;
    std::optional<std::array<std::uint32_t, 4>> part; // Left, top, right, bottom.
};

// Eight-bit RGBA; an absent alpha is opaque.
std::optional<gfx::Image> image_of(const Picture& picture) {
    std::vector<std::byte> bgra(std::size_t{picture.width} * picture.height * 4);
    if (!d3d9::convert_to_bgra(picture.format, picture.pixels, bgra)) {
        return std::nullopt;
    }
    gfx::Image image{picture.width, picture.height, std::vector<std::uint8_t>(bgra.size())};
    const auto info = d3d9::format_info(picture.format);
    for (std::size_t at = 0; at < bgra.size(); at += 4) {
        for (std::size_t channel = 0; channel < 4; ++channel) {
            image.rgba[at + channel] = std::to_integer<std::uint8_t>(bgra[at + (channel < 3 ? 2 - channel : 3)]);
        }
        if (!info->alpha) {
            image.rgba[at + 3] = 255;
        }
    }
    return image;
}

struct Difference {
    std::size_t any{}, over_two{}, over_eight{}, over_32{};
    std::size_t unexplained{}; // Over eight, and not a value the other picture has among its neighbours.
    std::uint32_t most{};
    double mean{};
    std::array<std::uint32_t, 4> box{~0u, ~0u, 0, 0}; // Of those over two.
};

Difference compare(const gfx::Image& left, const gfx::Image& right, gfx::Image* picture = nullptr) {
    Difference result;
    if (picture) {
        *picture = {left.width, left.height, std::vector<std::uint8_t>(left.rgba.size(), 255)};
    }
    const auto within = [](const gfx::Image& around, const gfx::Image& point, std::uint32_t x, std::uint32_t y) {
        constexpr int slack = 8;
        for (std::size_t channel = 0; channel < 4; ++channel) {
            int low = 255;
            int high = 0;
            for (std::uint32_t row = y ? y - 1 : 0; row <= std::min(y + 1, around.height - 1); ++row) {
                for (std::uint32_t column = x ? x - 1 : 0; column <= std::min(x + 1, around.width - 1); ++column) {
                    const int value = around.rgba[(std::size_t{row} * around.width + column) * 4 + channel];
                    low = std::min(low, value);
                    high = std::max(high, value);
                }
            }
            const int value = point.rgba[(std::size_t{y} * point.width + x) * 4 + channel];
            if (value < low - slack || value > high + slack) {
                return false;
            }
        }
        return true;
    };
    double sum = 0;
    for (std::uint32_t y = 0; y < left.height; ++y) {
        for (std::uint32_t x = 0; x < left.width; ++x) {
            const auto at = (std::size_t{y} * left.width + x) * 4;
            std::uint32_t most = 0;
            for (std::size_t channel = 0; channel < 4; ++channel) {
                const auto apart = static_cast<std::uint32_t>(std::abs(left.rgba[at + channel] - right.rgba[at + channel]));
                most = std::max(most, apart);
                sum += apart;
                if (picture && channel < 3) {
                    picture->rgba[at + channel] = static_cast<std::uint8_t>(std::min(apart * 8, 255u));
                }
            }
            result.any += most > 0;
            result.over_two += most > 2;
            result.over_eight += most > 8;
            result.over_32 += most > 32;
            result.most = std::max(result.most, most);
            if (most > 2) {
                auto& box = result.box;
                box = {std::min(box[0], x), std::min(box[1], y), std::max(box[2], x + 1), std::max(box[3], y + 1)};
            }
            if (most > 8 && !(within(left, right, x, y) && within(right, left, x, y))) {
                ++result.unexplained;
            }
        }
    }
    result.mean = sum / static_cast<double>(left.rgba.size());
    return result;
}

std::string line(const Difference& d, const gfx::Image& image) {
    std::array<char, 256> text{};
    const double pixels = static_cast<double>(image.width) * image.height / 100;
    std::snprintf(text.data(), text.size(),
                  "%zu pixels differ (%.3f%%), over 2: %zu (%.3f%%), over 8: %zu, over 32: %zu, unexplained: %zu, most %u, mean %.4f",
                  d.any, static_cast<double>(d.any) / pixels, d.over_two, static_cast<double>(d.over_two) / pixels,
                  d.over_eight, d.over_32, d.unexplained, static_cast<unsigned>(d.most), d.mean);
    return text.data();
}

// The states a draw is made with, as the calls set them.
class States {
public:
    void note(const Call& call) {
        if (call.type != device_type) {
            return;
        }
        const auto v = [&](std::size_t index) { return call.args[index].value; };
        switch (call.slot) {
        case DEVICE_SLOT(SetRenderState): render_[v(0)] = v(1); break;
        case DEVICE_SLOT(SetTextureStageState): stage_[{v(0), v(1)}] = v(2); break;
        case DEVICE_SLOT(SetSamplerState): sampler_[{v(0), v(1)}] = v(2); break;
        case DEVICE_SLOT(SetTexture): texture_[v(0)] = v(1); break;
        case DEVICE_SLOT(SetVertexShader): vertex_shader_ = v(0); break;
        case DEVICE_SLOT(SetPixelShader): pixel_shader_ = v(0); break;
        case DEVICE_SLOT(SetFVF): format_ = "FVF " + replay::hresult(v(0)); break;
        case DEVICE_SLOT(SetVertexDeclaration): format_ = "declaration " + declarations_[v(0)]; break;
        case DEVICE_SLOT(CreateVertexDeclaration): {
            std::string text;
            const auto bytes = call.args[0].bytes;
            for (std::size_t at = 0; at + 8 < bytes.size(); at += 8) {
                const auto byte = [&](std::size_t k) { return std::to_string(std::to_integer<unsigned>(bytes[at + k])); };
                text += "[stream " + byte(0) + " offset " + byte(2) + " type " + byte(4) + " usage " + byte(6) + "." + byte(7) + "]";
            }
            declarations_[v(1)] = text;
            break;
        }
        case DEVICE_SLOT(CreateTexture):
            made_[v(6)] = std::to_string(v(0)) + "x" + std::to_string(v(1)) + " levels " + std::to_string(v(2)) + " usage " +
                          replay::hresult(v(3)) + " format " + replay::hresult(v(4)) + " pool " + std::to_string(v(5));
            break;
        case DEVICE_SLOT(SetMaterial): material_ = floats(call.args[0].bytes); break;
        case DEVICE_SLOT(SetLight): lights_[v(0)] = floats(call.args[1].bytes); break;
        case DEVICE_SLOT(LightEnable): enabled_[v(0)] = v(1); break;
        case DEVICE_SLOT(SetTransform): transforms_[v(0)] = floats(call.args[1].bytes); break;
        default: break;
        }
    }
    void print(const Call& call) const {
        std::printf("    %s", replay::method_name(call.type, call.slot).c_str());
        for (const auto& arg : call.args) {
            std::printf(" %s", arg.kind == Arg::Kind::bytes ? "(bytes)" : std::to_string(arg.value).c_str());
        }
        std::printf("\n    %s, vertex shader %X, pixel shader %X\n    render states:", format_.c_str(),
                    static_cast<unsigned>(vertex_shader_), static_cast<unsigned>(pixel_shader_));
        for (const auto& [state, value] : render_) {
            std::printf(" %u=%X", static_cast<unsigned>(state), static_cast<unsigned>(value));
        }
        for (const auto& [sampler, id] : texture_) {
            if (!id) {
                continue;
            }
            const auto made = made_.find(id);
            std::printf("\n    texture %u: %X %s; sampler", static_cast<unsigned>(sampler), static_cast<unsigned>(id),
                        made != made_.end() ? made->second.c_str() : "");
            for (const auto& [key, value] : sampler_) {
                if (key.first == sampler) {
                    std::printf(" %u=%X", static_cast<unsigned>(key.second), static_cast<unsigned>(value));
                }
            }
        }
        for (std::uint32_t stage = 0; stage < 8; ++stage) {
            std::string text;
            for (const auto& [key, value] : stage_) {
                if (key.first == stage) {
                    text += " " + std::to_string(key.second) + "=" + replay::hresult(value).substr(4);
                }
            }
            if (!text.empty()) {
                std::printf("\n    stage %u:%s", static_cast<unsigned>(stage), text.c_str());
            }
        }
        std::printf("\n    material%s", material_.c_str());
        for (const auto& [index, text] : lights_) {
            const auto on = enabled_.find(index);
            if (on != enabled_.end() && on->second) {
                std::printf("\n    light %u:%s", static_cast<unsigned>(index), text.c_str());
            }
        }
        for (const auto& [index, text] : transforms_) {
            std::printf("\n    transform %u:%s", static_cast<unsigned>(index), text.c_str());
        }
        std::printf("\n");
    }

private:
    static std::string floats(std::span<const std::byte> bytes) {
        std::string text;
        for (std::size_t at = 0; at + 4 <= bytes.size(); at += 4) {
            std::array<char, 32> number{};
            std::snprintf(number.data(), number.size(), " %.5g", static_cast<double>(std::bit_cast<float>(read32(bytes, at))));
            text += number.data();
        }
        return text;
    }
    std::map<std::uint32_t, std::uint32_t> render_, texture_, enabled_;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> stage_, sampler_;
    std::map<std::uint32_t, std::string> made_, declarations_, lights_, transforms_;
    std::uint32_t vertex_shader_{}, pixel_shader_{};
    std::string format_, material_;
};

// The surface a call draws on, or zero.
std::uint32_t drawn_on(const Call& call, std::uint32_t target) {
    if (call.type != device_type) {
        return 0;
    }
    switch (call.slot) {
    case DEVICE_SLOT(StretchRect): return call.args[2].value;
    case DEVICE_SLOT(ColorFill): return call.args[0].value;
    case DEVICE_SLOT(Clear):
    case DEVICE_SLOT(DrawPrimitive):
    case DEVICE_SLOT(DrawIndexedPrimitive):
    case DEVICE_SLOT(DrawPrimitiveUP):
    case DEVICE_SLOT(DrawIndexedPrimitiveUP): return target;
    default: return 0;
    }
}

void save(const Options& options, const std::string& name, const gfx::Image& theirs, const gfx::Image& ours,
          const gfx::Image& difference) {
    if (options.out.empty()) {
        return;
    }
    gfx::write_png(options.out + "/" + name + "_direct3d.png", theirs);
    gfx::write_png(options.out + "/" + name + "_ours.png", ours);
    gfx::write_png(options.out + "/" + name + "_difference.png", difference);
}

void say_failures(const char* whose, std::vector<std::string>& failures, std::set<std::string>& said) {
    for (const auto& failure : failures) {
        if (said.insert(whose + failure).second) {
            std::printf("  %s refused: %s\n", whose, failure.c_str());
        }
    }
    failures.clear();
}

void say_changes(const std::array<std::uint32_t, 4>& part, const gfx::Image& before, const gfx::Image& after,
                 std::uint32_t number, const Call& call) {
    std::size_t count = 0;
    std::string example;
    for (std::uint32_t y = part[1]; y < std::min(part[3], after.height); ++y) {
        for (std::uint32_t x = part[0]; x < std::min(part[2], after.width); ++x) {
            const auto at = (std::size_t{y} * after.width + x) * 4;
            if (std::memcmp(&before.rgba[at], &after.rgba[at], 4) != 0 && !count++) {
                const auto color = [&](const gfx::Image& image) {
                    std::string text;
                    for (std::size_t channel = 0; channel < 4; ++channel) {
                        text += (channel ? "," : "") + std::to_string(image.rgba[at + channel]);
                    }
                    return text;
                };
                example = std::to_string(x) + "," + std::to_string(y) + " from " + color(before) + " to " + color(after);
            }
        }
    }
    if (count) {
        std::printf("  draw %u (%s) changes %zu pixels: %s\n", static_cast<unsigned>(number),
                    replay::method_name(call.type, call.slot).c_str(), count, example.c_str());
    }
}

int play(const Options& options, const std::string& file) {
    std::ifstream input(std::filesystem::path(file), std::ios::binary);
    if (!input) {
        throw replay::Failure("cannot read " + file);
    }
    const std::vector<char> bytes{std::istreambuf_iterator<char>(input), {}};
    const auto records = replay::read_records(std::as_bytes(std::span(bytes)));
    const auto stem = std::filesystem::path(file).stem().string();
    std::optional<replay::Player> theirs;
    std::optional<replay::Player> ours;
    States states;
    std::set<std::string> said;
    std::uint32_t number = 0;
    std::size_t expected = 0;
    std::size_t held = 0;
    std::map<std::string, int> notes;
    std::map<std::uint32_t, gfx::Image> before; // By target.
    int worse = 0;
    for (const auto& record : records) {
        const auto& body = record.body;
        switch (static_cast<Kind>(record.kind)) {
        case Kind::frame_begin: {
            const auto behavior = read32(body, 8);
            const auto width = read32(body, 12);
            const auto height = read32(body, 16);
            const auto format = read32(body, 20);
            theirs.reset();
            ours.reset();
            theirs.emplace(replay::make_system_device(width, height, format, options.system));
            ours.emplace(replay::make_own_device(width, height, format, behavior));
            std::printf("%s: %ux%u, behavior %X\n  Direct3D: %s\n  ours: %s\n", stem.c_str(), static_cast<unsigned>(width),
                        static_cast<unsigned>(height), static_cast<unsigned>(behavior),
                        theirs->device().name().c_str(), ours->device().name().c_str());
            break;
        }
        case Kind::call: {
            const Call call(body);
            states.note(call);
            theirs->call(call);
            ours->call(call);
            say_failures("Direct3D", theirs->failures, said);
            say_failures("ours", ours->failures, said);
            const auto target = drawn_on(call, theirs->target());
            if (!target) {
                break;
            }
            ++number;
            const bool wanted = options.saves.contains(number);
            if (options.states.contains(number)) {
                std::printf("  draw %u\n", static_cast<unsigned>(number));
                states.print(call);
            }
            if (!options.draws && !wanted && !options.part) {
                break;
            }
            const auto right = theirs->read(target);
            const auto left = ours->read(target);
            const auto right_image = image_of(right);
            const auto left_image = image_of(left);
            if (!right_image || !left_image) {
                if (said.insert("format" + replay::hresult(right.format)).second) {
                    std::printf("  not compared: a target of format %s\n", replay::hresult(right.format).c_str());
                }
                break;
            }
            if (options.part) {
                auto& last = before[target];
                last.rgba.resize(right_image->rgba.size());
                say_changes(*options.part, last, *right_image, number, call);
                last = *right_image;
            }
            gfx::Image picture;
            const auto difference = compare(*left_image, *right_image, wanted ? &picture : nullptr);
            if (wanted) {
                save(options, stem + "_draw" + std::to_string(number), *right_image, *left_image, picture);
            }
            if (!options.draws || !difference.any) {
                break;
            }
            if (difference.over_two) {
                const auto& box = difference.box;
                std::printf("  draw %u (%s, target %X %ux%u): %s; at %u,%u to %u,%u\n", static_cast<unsigned>(number),
                            replay::method_name(call.type, call.slot).c_str(), static_cast<unsigned>(target),
                            static_cast<unsigned>(right.width), static_cast<unsigned>(right.height),
                            line(difference, *left_image).c_str(), static_cast<unsigned>(box[0]),
                            static_cast<unsigned>(box[1]), static_cast<unsigned>(box[2]), static_cast<unsigned>(box[3]));
            }
            ours->write(target, right);
            break;
        }
        case Kind::expect: {
            const Call call(body);
            std::string found;
            ++expected;
            if (theirs->holds(call, found)) {
                ++held;
            } else if (const auto text = replay::method_name(call.type, call.slot) + " " +
                           std::to_string(call.args[0].value) +
                           (call.args.size() > 2 ? " " + std::to_string(call.args[1].value) : "") + found;
                       said.insert(text).second) {
                std::printf("  state: %s\n", text.c_str());
            }
            break;
        }
        case Kind::bits: theirs->bits(body); ours->bits(body); break;
        case Kind::buffer: theirs->buffer(body); ours->buffer(body); break;
        case Kind::forget: theirs->forget(read32(body)); ours->forget(read32(body)); break;
        case Kind::note: {
            std::string text(reinterpret_cast<const char*>(body.data()), body.size());
            ++notes[text.c_str()];
            break;
        }
        case Kind::frame_end: {
            const auto frame = read32(body) | std::uint64_t{read32(body, 4)} << 32;
            const auto surface = read32(body, 8);
            const Picture recorded{read32(body, 12), read32(body, 16), read32(body, 20),
                                   {body.begin() + 24, body.end()}};
            say_failures("Direct3D", theirs->failures, said);
            say_failures("ours", ours->failures, said);
            const auto right = image_of(theirs->read(surface));
            const auto left = image_of(ours->read(surface));
            const auto was = image_of(recorded);
            std::printf("  frame %llu: %u draws and clears; %zu of %zu states held\n",
                        static_cast<unsigned long long>(frame), static_cast<unsigned>(number), held, expected);
            if (options.draws || !right || !left || !was) {
                break;
            }
            gfx::Image picture;
            const auto again = compare(*left, *was);
            std::printf("    ours, drawn again, and the game's: %s\n", again.any ? line(again, *left).c_str() : "the same");
            const auto difference = compare(*left, *right, &picture);
            std::printf("    ours and Direct3D's: %s\n", line(difference, *left).c_str());
            worse += difference.unexplained > 0;
            save(options, "frame_" + std::to_string(frame), *right, *left, picture);
            break;
        }
        }
        say_failures("Direct3D", theirs->failures, said);
        say_failures("ours", ours->failures, said);
    }
    for (const auto& [text, count] : notes) {
        std::printf("  note: %s%s\n", text.c_str(), count > 1 ? (" (" + std::to_string(count) + " times)").c_str() : "");
    }
    return worse;
}

} // namespace

int main(int argc, char** argv) try {
    Options options;
    bool usage = false;
    for (int index = 1; index < argc; ++index) {
        const std::string_view word = argv[index];
        const auto next = [&] { return index + 1 < argc ? argv[++index] : ""; };
        if (word == "--out") {
            options.out = next();
            std::filesystem::create_directories(options.out);
        } else if (word == "--draws") {
            options.draws = true;
        } else if (word == "--software") {
            options.system = replay::SystemKind::software;
        } else if (word == "--on12") {
            options.system = replay::SystemKind::on12;
        } else if (word == "--state" || word == "--save") {
            (word == "--state" ? options.states : options.saves).insert(static_cast<std::uint32_t>(std::atoi(next())));
        } else if (word == "--at") {
            std::array<unsigned, 4> part{};
            usage |= std::sscanf(next(), "%u,%u,%u,%u", &part[0], &part[1], &part[2], &part[3]) != 4;
            options.part = {part[0], part[1], part[2], part[3]};
        } else if (word.starts_with("--")) {
            usage = true;
        } else {
            options.files.emplace_back(word);
        }
    }
    if (usage || options.files.empty()) {
        std::fprintf(stderr, "usage: qilin_d3d9_replay FILE.p3d9... [--out DIR] [--draws] [--state N]... [--save N]... "
                             "[--at X,Y,RIGHT,BOTTOM] [--software | --on12]\n");
        return 2;
    }
    int worse = 0;
    for (const auto& file : options.files) {
        worse += play(options, file);
    }
    std::printf("%d frames with differences that rounding, filtering or edges do not explain\n", worse);
    return 0;
} catch (const std::exception& error) {
    std::fflush(stdout);
    std::fprintf(stderr, "qilin_d3d9_replay: %s\n", error.what());
    return 1;
}
