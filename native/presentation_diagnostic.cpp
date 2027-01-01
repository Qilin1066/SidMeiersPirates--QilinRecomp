#include "win32_presenter.hpp"
#include "win32_d3d9.hpp"

#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace pirates::smoke {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

PresentationFrame diagnostic_frame(Clock::time_point start) {
    const auto elapsed = std::chrono::duration<float>(Clock::now() - start).count();
    const auto pulse = 0.5f + 0.5f * std::sin(elapsed * 2.0f);
    return PresentationFrame{.clear = {0.03f, 0.13f + 0.17f * pulse, 0.35f, 1.0f}};
}

template<class Predicate>
PresenterStats wait_for_state(Win32Presenter& presenter, Clock::time_point deadline,
                              Predicate reached, const char* failure) {
    for (;;) {
        presenter.check_failure();
        const auto stats = presenter.stats();
        if (reached(stats)) {
            return stats;
        }
        if (stats.closed || Clock::now() >= deadline) {
            throw std::runtime_error(failure);
        }
        std::this_thread::sleep_for(2ms);
    }
}

void exercise_window_transitions(Win32Presenter& presenter, Clock::time_point start, std::uint32_t slots) {
    const auto deadline = Clock::now() + 15s;
    auto first = [&](const PresenterStats& stats) {
        if (stats.presented < 2) {
            presenter.present(diagnostic_frame(start));
            return false;
        }
        return true;
    };
    const auto initial = wait_for_state(presenter, deadline, first, "Initial presentation did not complete");

    constexpr auto maximum = std::numeric_limits<std::uint32_t>::max();
    for (const auto invalid : {PresentationExtent{0, 363}, PresentationExtent{709, 0},
                               PresentationExtent{65536, 363}, PresentationExtent{709, 65536},
                               PresentationExtent{maximum, 363}, PresentationExtent{709, maximum}}) {
        bool rejected = false;
        try {
            presenter.resize(invalid.width, invalid.height);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        if (!rejected) {
            throw std::runtime_error("Presenter accepted a client extent outside the WM_SIZE range");
        }
    }
    const auto requested = initial.width == 709 && initial.height == 363 ? PresentationExtent{713, 367}
                                                                        : PresentationExtent{709, 363};
    presenter.resize(requested.width, requested.height);
    const auto recreated = wait_for_state(presenter, deadline, [&](const PresenterStats& stats) {
        if (stats.recreations > initial.recreations && stats.drawable &&
            stats.width == requested.width && stats.height == requested.height) {
            return true;
        }
        presenter.present(diagnostic_frame(start));
        return false;
    }, "Resize did not recreate the swapchain at the requested client extent");
    const auto resized = wait_for_state(presenter, deadline, [&](const PresenterStats& stats) {
        if (stats.presented > recreated.presented) {
            return true;
        }
        presenter.present(diagnostic_frame(start));
        return false;
    }, "The resized swapchain did not present a frame");

    presenter.minimize();
    const auto paused = wait_for_state(presenter, deadline, [](const PresenterStats& stats) {
        return !stats.drawable;
    }, "Minimize did not suspend presentation");

    const auto submit_start = Clock::now();
    for (unsigned frame = 0; frame < 32; ++frame) {
        if (!presenter.present(diagnostic_frame(start))) {
            throw std::runtime_error("An open presenter rejected a frame while minimized");
        }
    }
    if (Clock::now() - submit_start > 1s) {
        throw std::runtime_error("Minimized frame submissions blocked the producer");
    }
    std::this_thread::sleep_for(35ms);
    const auto suspended = presenter.stats();
    if (suspended.presented != paused.presented || suspended.coalesced <= paused.coalesced) {
        throw std::runtime_error("Minimize did not suspend presents and coalesce queued frames");
    }

    presenter.restore();
    const auto restored = wait_for_state(presenter, deadline, [&](const PresenterStats& stats) {
        if (stats.drawable && stats.recreations > resized.recreations &&
            stats.presented >= paused.presented + slots) {
            return true;
        }
        presenter.present(diagnostic_frame(start));
        return false;
    }, "Restore did not recreate the swapchain and resume presentation");
    if (restored.slot_mask != (1u << slots) - 1) {
        throw std::runtime_error("Presentation did not cycle through all configured frame slots");
    }
}

} // namespace

void run_presentation(const PresentationOptions& options, std::uint64_t frames, bool exercise_resize,
                      std::optional<PresentationExtent> initial_client) {
    const auto start = Clock::now();
    std::optional<Win32Presenter> active;
    if (initial_client) {
        active.emplace(options, *initial_client);
    } else {
        active.emplace(options);
    }
    auto& presenter = *active;
    if (initial_client) {
        const auto initial = wait_for_state(presenter, start + 15s, [](const PresenterStats& stats) {
            return stats.drawable;
        }, "The requested initial client size did not become drawable");
        if (initial.width != initial_client->width || initial.height != initial_client->height) {
            throw std::runtime_error("The Win32 client did not start at the requested dimensions");
        }
        std::printf("PASS: Initial Win32 client size %ux%u pixels\n", initial.width, initial.height);
    }
    if (exercise_resize) {
        exercise_window_transitions(presenter, start, options.frames_in_flight);
    }

    auto last_present = Clock::now();
    auto last_count = presenter.stats().presented;
    bool single_frame_submitted = false;
    for (;;) {
        presenter.check_failure();
        const auto stats = presenter.stats();
        if (stats.closed || (frames && stats.presented >= frames)) {
            break;
        }
        const auto now = Clock::now();
        if (stats.presented != last_count || !stats.drawable) {
            last_present = now;
            last_count = stats.presented;
        }
        if (now - last_present > 15s) {
            throw std::runtime_error("The presentation window timed out");
        }
        if (frames != 1 || !single_frame_submitted) {
            single_frame_submitted = presenter.present(diagnostic_frame(start));
        }
        std::this_thread::sleep_for(2ms);
    }

    presenter.finish();
    const auto stats = presenter.stats();
    if (frames && stats.presented < frames) {
        throw std::runtime_error("The presentation window closed before the requested frames completed");
    }
    if (options.max_fps && stats.min_frame_interval_us &&
        stats.min_frame_interval_us + 100 < 1'000'000 / options.max_fps) {
        throw std::runtime_error("The presenter exceeded the configured frame-rate cap");
    }
    if (initial_client && options.max_fps && frames > 1) {
        if (!stats.min_frame_interval_us) {
            throw std::runtime_error("No consecutive presents measured the configured frame-rate cap");
        }
        std::printf("PASS: %u FPS cap over consecutive presents (minimum interval %llu us)\n",
                    options.max_fps, static_cast<unsigned long long>(stats.min_frame_interval_us));
    }
    if (options.histogram && frames > 1 && !stats.histogram_samples) {
        throw std::runtime_error("The requested frame-time histogram did not record any samples");
    }
    std::printf("PASS: 64-bit Vulkan 1.3 Win32 presentation on %s (%llu frames, %llu coalesced, "
                "%llu swapchain creations, %d frame slots, %u histogram samples)\n",
                stats.device_name.c_str(), static_cast<unsigned long long>(stats.presented), static_cast<unsigned long long>(stats.coalesced),
                static_cast<unsigned long long>(stats.recreations), std::popcount(stats.slot_mask),
                stats.histogram_samples);
}

void run_bgra_presentation() {
    constexpr PresentationExtent initial{320, 240};
    constexpr PresentationExtent resized{352, 256};
    for (const auto slots : {2u, 3u}) {
        Win32Presenter presenter(PresentationOptions{.frames_in_flight = slots, .bgra_upload = true}, initial);
        const auto wait = [&](auto reached, const char* failure) {
            return wait_for_state(presenter, Clock::now() + 5s, reached, failure);
        };
        const auto wait_for_extent = [&](PresentationExtent extent) {
            wait([extent](const PresenterStats& stats) {
                return stats.drawable && stats.width == extent.width && stats.height == extent.height;
            }, "The BGRA diagnostic client did not reach the requested extent");
        };
        const auto submit = [&](PresentationExtent extent, std::uint32_t phase) {
            Win32D3d9Frame data{.width = extent.width, .height = extent.height, .guest_format = 22, .bgra = {}};
            data.bgra.resize(*Win32D3d9Frame::bgra_size(extent.width, extent.height));
            for (std::uint32_t y = 0; y < extent.height; ++y) {
                for (std::uint32_t x = 0; x < extent.width; ++x) {
                    const auto offset = (y * extent.width + x) * 4;
                    data.bgra[offset] = static_cast<std::byte>((x + phase * 31) & 255);
                    data.bgra[offset + 1] = static_cast<std::byte>((y + phase * 17) & 255);
                    data.bgra[offset + 2] = static_cast<std::byte>((x + y + phase * 11) & 255);
                    data.bgra[offset + 3] = std::byte{255};
                }
            }
            if (!presenter.present_bgra(std::make_shared<const Win32D3d9Frame>(std::move(data)))) {
                throw std::runtime_error("The BGRA diagnostic frame was rejected before presentation");
            }
        };

        wait_for_extent(initial);
        const auto short_frame = std::make_shared<const Win32D3d9Frame>(
            Win32D3d9Frame{.width = initial.width, .height = initial.height, .guest_format = 22, .bgra = {}});
        if (presenter.present_bgra(short_frame)) {
            throw std::runtime_error("The BGRA presenter accepted a truncated payload");
        }

        for (std::uint32_t sequence = 1; sequence <= slots + 1; ++sequence) {
            submit(initial, sequence);
            wait([sequence](const PresenterStats& stats) {
                return stats.bgra_presented == sequence;
            }, "The Vulkan swapchain did not present the uploaded BGRA frame");
        }
        const auto first = presenter.stats();
        if (first.slot_mask != (1u << slots) - 1 || first.bgra_presented != first.presented) {
            throw std::runtime_error("BGRA uploads did not cycle through all frame slots");
        }

        presenter.resize(resized.width, resized.height);
        wait_for_extent(resized);
        submit(initial, slots + 2);
        const auto after_discard = wait([](const PresenterStats& stats) {
            return stats.bgra_discarded == 1;
        }, "A stale-size upload was not discarded after resize");
        if (after_discard.presented != first.presented || after_discard.recreations <= first.recreations) {
            throw std::runtime_error("Discarding a stale-size upload did not preserve the resize boundary");
        }
        submit(resized, slots + 3);
        wait([&](const PresenterStats& stats) {
            return stats.bgra_presented == first.bgra_presented + 1;
        }, "The resized swapchain did not present the matching upload");

        if (!presenter.present({})) {
            throw std::runtime_error("The upload profile rejected a plain clear frame");
        }
        const auto last = wait([&](const PresenterStats& stats) {
            return stats.presented == first.presented + 2;
        }, "The plain clear path did not present after BGRA uploads");
        presenter.finish();
        if (last.bgra_presented != first.bgra_presented + 1 || last.bgra_discarded != 1) {
            throw std::runtime_error("The clear path changed the BGRA upload counters");
        }
        std::printf("PASS: %u Win32 Vulkan frame slots, %llu BGRA uploads, resize discard and clear path on %s\n",
                    slots, static_cast<unsigned long long>(last.bgra_presented), last.device_name.c_str());
    }
}

} // namespace pirates::smoke
