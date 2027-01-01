#include "win32_presenter.hpp"
#include "vulkan_debug.hpp"
#include "win32_d3d9.hpp"
#include "win32_swapchain.hpp"

#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace pirates::smoke {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

[[noreturn]] void win32_error(const char* operation) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
}

struct CloseEvent {
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};

std::unique_ptr<void, CloseEvent> make_wake_event() {
    std::unique_ptr<void, CloseEvent> result(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!result) {
        win32_error("CreateEventW");
    }
    return result;
}

enum class WindowAction { resize, minimize, restore, close };

struct WindowRequest {
    WindowAction action;
    std::uint32_t width{};
    std::uint32_t height{};
};

PresentationExtent checked_client_extent(PresentationExtent extent) {
    // The guest WM_SIZE payload carries two unsigned 16-bit client dimensions.
    constexpr auto maximum = std::numeric_limits<std::uint16_t>::max();
    if (!extent.width || !extent.height || extent.width > maximum || extent.height > maximum) {
        throw std::invalid_argument("Win32 client dimensions must be between 1 and 65535");
    }
    return extent;
}

struct LinkedPresentation {
    PresentationExtent client{};
    std::uint32_t max_fps{};
};

std::optional<LinkedPresentation> linked_presentation() {
    constexpr auto key = "PIRATES_LINKED_PRESENTATION";
    std::array<char, 32> value{};
    const auto length = GetEnvironmentVariableA(key, value.data(), static_cast<DWORD>(value.size()));
    if (!length) {
        return std::nullopt;
    }
    if (length < value.size()) {
        LinkedPresentation config;
        const auto* current = value.data();
        const auto end = current + length;
        const auto read_dimension = [&](std::uint32_t& dimension, char separator) {
            const auto parsed = std::from_chars(current, end, dimension);
            if (parsed.ec != std::errc{} || parsed.ptr == end || *parsed.ptr != separator ||
                dimension == 0 || dimension > 16384) {
                return false;
            }
            current = parsed.ptr + 1;
            return true;
        };
        if (read_dimension(config.client.width, 'x') && read_dimension(config.client.height, '@')) {
            const auto rate = std::from_chars(current, end, config.max_fps);
            if (rate.ec == std::errc{} && rate.ptr == end && config.max_fps <= 1000) {
                return config;
            }
        }
    }
    throw std::invalid_argument("Invalid PIRATES_LINKED_PRESENTATION. Expected WIDTHxHEIGHT@FPS");
}

class WindowDpiAwareness {
public:
    WindowDpiAwareness() noexcept
        : previous_(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~WindowDpiAwareness() {
        if (previous_) {
            SetThreadDpiAwarenessContext(previous_);
        }
    }
    WindowDpiAwareness(const WindowDpiAwareness&) = delete;
    WindowDpiAwareness& operator=(const WindowDpiAwareness&) = delete;

private:
    DPI_AWARENESS_CONTEXT previous_;
};

class PresentationWindow {
public:
    explicit PresentationWindow(std::function<void(const HostWindowMessage&)> input_sink = {},
                                std::optional<PresentationExtent> initial_client = {})
        : input_sink_(std::move(input_sink)), ex_style_(input_sink_ ? 0 : WS_EX_NOACTIVATE) {
        const auto module = GetModuleHandleW(nullptr);
        static const auto registered_class = register_class(module);
        window_ = CreateWindowExW(ex_style_, registered_class, L"Pirates Vulkan presentation",
                                  WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 480, 320,
                                  nullptr, nullptr, module, this);
        if (!window_) {
            win32_error("CreateWindowExW");
        }
        if (initial_client) {
            try {
                // The hidden HWND supplies its actual monitor DPI before it is shown.
                apply({WindowAction::resize, initial_client->width, initial_client->height});
            } catch (...) {
                DestroyWindow(window_);
                throw;
            }
        }
        ShowWindow(window_, SW_SHOWNOACTIVATE);
    }

    ~PresentationWindow() {
        if (window_) {
            DestroyWindow(window_);
        }
    }

    PresentationWindow(const PresentationWindow&) = delete;
    PresentationWindow& operator=(const PresentationWindow&) = delete;
    HWND handle() const noexcept { return window_; }
    std::uint32_t width() const noexcept { return width_; }
    std::uint32_t height() const noexcept { return height_; }
    std::uint64_t revision() const noexcept { return revision_; }
    bool drawable() const noexcept { return !minimized_ && width_ && height_; }
    bool closed() const noexcept { return closed_; }

    void pump() {
        // Bound the input batch so a busy Win32 queue cannot monopolize the owner thread.
        MSG message{};
        for (unsigned count = 0; count != 64 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++count) {
            if (message.message == WM_QUIT) {
                closed_ = true;
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if (closed_) {
                break;
            }
        }
        check_input_failure();
    }

    void check_input_failure() const {
        if (input_failure_) {
            std::rethrow_exception(input_failure_);
        }
    }

    void apply(const WindowRequest& request) {
        switch (request.action) {
        case WindowAction::resize: {
            RECT rect{0, 0, static_cast<LONG>(request.width), static_cast<LONG>(request.height)};
            if (!AdjustWindowRectExForDpi(&rect, WS_OVERLAPPEDWINDOW, FALSE, ex_style_,
                                          GetDpiForWindow(window_))) {
                win32_error("AdjustWindowRectExForDpi");
            }
            if (!SetWindowPos(window_, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top,
                              SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE)) {
                win32_error("SetWindowPos");
            }
            break;
        }
        case WindowAction::minimize:
            ShowWindow(window_, SW_SHOWMINNOACTIVE);
            break;
        case WindowAction::restore:
            ShowWindow(window_, SW_SHOWNOACTIVATE);
            break;
        case WindowAction::close:
            SendMessageW(window_, WM_CLOSE, 0, 0);
            break;
        }
    }

private:
    static const wchar_t* register_class(HINSTANCE module) {
        WNDCLASSEXW details{};
        details.cbSize = sizeof(details);
        details.lpfnWndProc = dispatch;
        details.hInstance = module;
        details.hCursor = LoadCursor(nullptr, IDC_ARROW);
        details.lpszClassName = L"PiratesVulkanPresentationWindow";
        const auto atom = RegisterClassExW(&details);
        if (!atom) {
            win32_error("RegisterClassExW");
        }
        return details.lpszClassName;
    }

    void forward_input(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        if (!input_sink_ || input_failure_) {
            return;
        }
        const auto position = GetMessagePos();
        POINT point{GET_X_LPARAM(position), GET_Y_LPARAM(position)};
        switch (message) {
        case WM_SETFOCUS: case WM_KILLFOCUS:
            wparam = 0; // The other HWND has no guest token.
            break;
        case WM_ACTIVATE: case WM_ACTIVATEAPP:
            lparam = 0; // Host window and thread identifiers are not guest identifiers.
            break;
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        case WM_MOVE: case WM_SIZE: case WM_CLOSE:
            break;
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
            point = POINT{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            break;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK: {
            POINT client{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            if (ClientToScreen(window, &client)) {
                point = client;
            }
            break;
        }
        default:
            return;
        }
        const HostWindowMessage event{message, static_cast<std::uint32_t>(wparam),
                                     std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(lparam)),
                                     static_cast<std::uint32_t>(GetMessageTime()), point.x, point.y};
        try {
            input_sink_(event);
        } catch (...) {
            input_failure_ = std::current_exception();
        }
    }

    static LRESULT CALLBACK dispatch(HWND window, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        if (message == WM_NCCREATE) {
            const auto& create = *reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create.lpCreateParams));
        }
        const auto self = reinterpret_cast<PresentationWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (self) {
            self->forward_input(window, message, wparam, lparam);
            switch (message) {
            case WM_SIZE: {
                RECT rect{};
                const bool minimized = wparam == SIZE_MINIMIZED;
                if (!minimized) {
                    GetClientRect(window, &rect);
                }
                const auto width = static_cast<std::uint32_t>(rect.right);
                const auto height = static_cast<std::uint32_t>(rect.bottom);
                if (self->width_ != width || self->height_ != height || self->minimized_ != minimized) {
                    self->width_ = width;
                    self->height_ = height;
                    self->minimized_ = minimized;
                    ++self->revision_;
                }
                return 0;
            }
            case WM_DPICHANGED: {
                const auto& rect = *reinterpret_cast<const RECT*>(lparam);
                SetWindowPos(window, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_CLOSE:
                // Keep the HWND alive until the worker has retired its surface.
                self->closed_ = true;
                return 0;
            case WM_DESTROY:
                self->closed_ = true;
                break;
            case WM_NCDESTROY:
                SetWindowLongPtrW(window, GWLP_USERDATA, 0);
                break;
            }
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    WindowDpiAwareness dpi_awareness_;
    const std::function<void(const HostWindowMessage&)> input_sink_;
    const DWORD ex_style_;
    std::exception_ptr input_failure_;
    HWND window_{};
    std::uint32_t width_{};
    std::uint32_t height_{};
    std::uint64_t revision_{};
    bool minimized_{};
    bool closed_{};
};

class FrameTimes {
public:
    void discontinuity() noexcept { previous_.reset(); }

    void presented(Clock::time_point now) {
        if (previous_) {
            const auto interval = std::chrono::duration_cast<std::chrono::microseconds>(now - *previous_);
            const auto bucket = static_cast<std::size_t>(std::min<std::int64_t>(interval.count() / 4000,
                                                                             bins_.size() - 1));
            if (samples_ == history_.size()) {
                --bins_[history_[cursor_]];
            } else {
                ++samples_;
            }
            history_[cursor_] = static_cast<std::uint8_t>(bucket);
            cursor_ = (cursor_ + 1) % history_.size();
            ++bins_[bucket];
            const auto us = static_cast<std::uint64_t>(interval.count());
            min_us_ = min_us_ ? std::min(*min_us_, us) : us;
        }
        previous_ = now;
    }

    const std::array<std::uint32_t, 16>& bins() const noexcept { return bins_; }
    std::uint32_t samples() const noexcept { return samples_; }
    std::uint64_t min_us() const noexcept { return min_us_.value_or(0); }

private:
    std::array<std::uint32_t, 16> bins_{};
    std::array<std::uint8_t, 120> history_{};
    std::size_t cursor_{};
    std::uint32_t samples_{};
    std::optional<Clock::time_point> previous_;
    std::optional<std::uint64_t> min_us_;
};

void verify_dpi_resize(PresentationWindow& window, VulkanValidationLog& validation) {
    WindowSwapchain renderer(window.handle(), 2, validation);
    constexpr PresentationFrame frame{};
    const auto present = [&] {
        const auto deadline = Clock::now() + 5s;
        while (Clock::now() < deadline) {
            window.pump();
            if (!window.drawable() || window.closed()) {
                break;
            }
            const auto result = renderer.render(window.width(), window.height(), window.revision(),
                                                frame.clear, {}, frame.guest);
            if (result.presented) {
                return result.recreations;
            }
            std::this_thread::sleep_for(2ms);
        }
        throw std::runtime_error("Timed out waiting for DPI resize presentation");
    };
    window.apply({WindowAction::resize, 600, 400});
    if (window.width() != 600 || window.height() != 400) {
        throw std::runtime_error("DPI-aware resize did not produce the requested client extent");
    }
    const auto before = present();
    const auto previous_revision = window.revision();
    RECT suggested{};
    if (!GetWindowRect(window.handle(), &suggested)) {
        win32_error("GetWindowRect");
    }
    suggested.right += 48;
    suggested.bottom += 32;
    // Deliver the message to the real presenter window without changing Windows display settings.
    SendMessageW(window.handle(), WM_DPICHANGED, MAKEWPARAM(144, 144), reinterpret_cast<LPARAM>(&suggested));
    RECT actual{};
    if (!GetWindowRect(window.handle(), &actual)) {
        win32_error("GetWindowRect");
    }
    if (!EqualRect(&suggested, &actual) || window.revision() == previous_revision || !window.drawable()) {
        throw std::runtime_error("WM_DPICHANGED did not apply the suggested rectangle");
    }
    if (present() != before + 1 || present() != before + 1) {
        throw std::runtime_error("DPI resize did not rebuild the swapchain exactly once");
    }
    std::puts("PASS: DPI-aware client sizing and Win32 WM_DPICHANGED swapchain recovery");
    std::fflush(stdout);
}

} // namespace

void run_swapchain_recovery_diagnostic(WsiRecoveryMode mode) {
    using Result = WsiResultInjection;
    struct Case {
        Result result;
        const char* name;
        bool submitted;
        bool presented;
        bool rebuild;
    };
    constexpr std::array cases{
        Case{Result::acquire_not_ready, "acquire NOT_READY", false, false, false},
        Case{Result::acquire_timeout, "acquire TIMEOUT", false, false, false},
        Case{Result::acquire_out_of_date, "acquire OUT_OF_DATE", false, false, true},
        Case{Result::acquire_suboptimal, "acquire SUBOPTIMAL", true, true, true},
        Case{Result::present_out_of_date, "present OUT_OF_DATE", true, false, true},
        Case{Result::present_suboptimal, "present SUBOPTIMAL", true, true, true},
    };
    constexpr PresentationFrame frame{};
    const bool verify_window_events = mode != WsiRecoveryMode::core_wsi;
    VulkanValidationLog validation;
    {
        PresentationWindow window;
        window.pump();
        const auto revision = window.revision();
        const auto verify = [&](std::uint32_t slots, const Case& scenario, bool allow_present_fences) {
            std::printf("Starting injected %s recovery across %u frame slots (%s)\n", scenario.name, slots,
                        allow_present_fences ? "present fences allowed" : "core WSI");
            std::fflush(stdout);
            WindowSwapchain renderer(window.handle(), slots, validation, allow_present_fences);
            if (!allow_present_fences && renderer.uses_present_fences()) {
                throw std::runtime_error("Core WSI recovery accidentally enabled present fences");
            }
            const auto draw = [&](std::optional<Result>* injection = nullptr) {
                const auto deadline = Clock::now() + 5s;
                for (;;) {
                    window.pump();
                    if (!window.drawable() || window.closed() || window.revision() != revision) {
                        throw std::runtime_error("The recovery diagnostic window changed extent");
                    }
                    const auto outcome = renderer.render(window.width(), window.height(), revision, frame.clear,
                                                         {}, frame.guest, injection);
                    if (injection ? !injection->has_value() : outcome.presented) {
                        return outcome;
                    }
                    if (Clock::now() >= deadline) {
                        throw std::runtime_error(std::string("Timed out exercising ") + scenario.name + "; " +
                                                 renderer.diagnostics());
                    }
                    std::this_thread::sleep_for(2ms);
                }
            };

            const auto before = draw();
            std::optional pending(scenario.result);
            const auto injected = draw(&pending);
            if (before.submission_slot != 0u ||
                injected.submission_slot != (scenario.submitted ? std::optional{1u} : std::nullopt) ||
                injected.recreations != before.recreations || injected.presented != scenario.presented) {
                throw std::runtime_error(std::string("Unexpected frame outcome for ") + scenario.name);
            }

            std::uint32_t recovered_slots = 0;
            const auto expected_recreations = before.recreations + static_cast<unsigned>(scenario.rebuild);
            const auto first_slot = scenario.submitted ? 2u % slots : 1u;
            for (std::uint32_t frame_index = 0; frame_index < slots; ++frame_index) {
                const auto recovered = draw();
                if (recovered.recreations != expected_recreations ||
                    recovered.submission_slot != (first_slot + frame_index) % slots) {
                    throw std::runtime_error(std::string("Unexpected rebuild or slot rotation after ") +
                                             scenario.name);
                }
                recovered_slots |= 1u << *recovered.submission_slot;
                if (!renderer.uses_present_fences() && scenario.rebuild && frame_index == 0) {
                    if (renderer.retired_chain_count() != 1) {
                        throw std::runtime_error("Core WSI retired the old chain before replacement reacquisition");
                    }
                    const auto paused = renderer.render(0, 0, revision + 1, frame.clear, {}, frame.guest);
                    if (paused.presented || paused.submission_slot || renderer.retired_chain_count() != 1) {
                        throw std::runtime_error("A non-drawable extent changed pending WSI retirement");
                    }
                }
            }
            if (recovered_slots != (1u << slots) - 1) {
                throw std::runtime_error(std::string("Recovery did not rotate through all slots after ") +
                                         scenario.name);
            }
            const auto wait_for_core_retirement = [&] {
                const auto deadline = Clock::now() + 5s;
                while (renderer.retired_chain_count() != 0) {
                    if (Clock::now() >= deadline) {
                        throw std::runtime_error("Core WSI did not retire old chains after replacement reacquisition; " +
                                                 renderer.diagnostics());
                    }
                    draw();
                }
            };
            if (!renderer.uses_present_fences() && scenario.rebuild) {
                wait_for_core_retirement();
                if (slots == 3 && scenario.result == Result::acquire_out_of_date) {
                    const auto skip_acquire = [&] {
                        std::optional skipped(Result::acquire_out_of_date);
                        if (draw(&skipped).submission_slot) {
                            throw std::runtime_error("An injected out-of-date acquire unexpectedly submitted work");
                        }
                    };
                    skip_acquire();
                    draw();
                    if (renderer.retired_chain_count() != 1) {
                        throw std::runtime_error("Core WSI did not retain the chain across the first rebuild");
                    }
                    skip_acquire();
                    skip_acquire(); // The next replacement is rebuilt again before it can present.
                    if (renderer.retired_chain_count() != 2) {
                        throw std::runtime_error("Core WSI lost pending retirement across consecutive rebuilds");
                    }
                    draw();
                    if (renderer.retired_chain_count() != 2) {
                        throw std::runtime_error("Core WSI retained a chain that never presented");
                    }
                    wait_for_core_retirement();
                    std::puts("PASS: core WSI retires both presented generations after replacement reacquisition");
                }
            }
            std::printf("Recovered from injected %s across %u frame slots using %s\n", scenario.name, slots,
                        renderer.uses_present_fences() ? "present fences" : "core WSI");
            std::fflush(stdout);
        };
        for (const bool allow_present_fences : {true, false}) {
            const auto case_mode = allow_present_fences ? WsiRecoveryMode::present_fences_allowed
                                                        : WsiRecoveryMode::core_wsi;
            if (mode != WsiRecoveryMode::all && mode != case_mode) {
                continue;
            }
            for (const auto slots : {2u, 3u}) {
                for (const auto& scenario : cases) {
                    verify(slots, scenario, allow_present_fences);
                }
            }
        }
        if (verify_window_events) {
            std::puts("Starting Win32 DPI resize recovery");
            std::fflush(stdout);
            verify_dpi_resize(window, validation);
        }
    }
    if (verify_window_events) {
        std::puts("Starting Win32 HWND input forwarding checks");
        std::fflush(stdout);
        std::deque<HostWindowMessage> events;
        PresentationWindow window([&](const HostWindowMessage& event) { events.push_back(event); });
        window.pump();
        events.clear();
        const auto hwnd = window.handle();
        POINT screen{-13, 27};
        if (!ClientToScreen(hwnd, &screen)) {
            win32_error("ClientToScreen");
        }
        const auto client_mouse = MAKELPARAM(-13, 27);
        const auto screen_wheel = MAKELPARAM(-651, -17);
        SendMessageW(hwnd, WM_KEYDOWN, 'Q', 1);
        SendMessageW(hwnd, WM_MOUSEMOVE, MK_SHIFT, client_mouse);
        SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), screen_wheel);
        SendMessageW(hwnd, WM_KILLFOCUS, reinterpret_cast<WPARAM>(hwnd), 0);
        SendMessageW(hwnd, WM_ACTIVATEAPP, FALSE, 12345);
        window.check_input_failure();
        if (events.size() != 5 ||
            events[0].message != WM_KEYDOWN || events[0].wparam != 'Q' || events[0].lparam != 1 ||
            events[1].message != WM_MOUSEMOVE || events[1].wparam != MK_SHIFT ||
            events[1].lparam != static_cast<std::int32_t>(client_mouse) ||
            events[1].screen_x != screen.x || events[1].screen_y != screen.y ||
            events[2].message != WM_MOUSEWHEEL || events[2].wparam != MAKEWPARAM(0, WHEEL_DELTA) ||
            events[2].lparam != std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(screen_wheel)) ||
            events[2].screen_x != -651 || events[2].screen_y != -17 ||
            events[3].message != WM_KILLFOCUS || events[3].wparam ||
            events[4].message != WM_ACTIVATEAPP || events[4].wparam || events[4].lparam) {
            throw std::runtime_error("Host input forwarding lost order, payload or signed screen coordinates");
        }
        events.clear();
        window.apply({WindowAction::resize, 367, 251});
        window.check_input_failure();
        if (std::ranges::none_of(events, [](const HostWindowMessage& event) {
                return event.message == WM_SIZE && event.wparam == SIZE_RESTORED &&
                       event.lparam == MAKELPARAM(367, 251);
            })) {
            throw std::runtime_error("Host input forwarding missed the client resize");
        }
        events.clear();
        RECT outer{};
        if (!GetWindowRect(hwnd, &outer) ||
            !SetWindowPos(hwnd, nullptr, outer.left + 8, outer.top + 5, 0, 0,
                          SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE)) {
            win32_error("Moving the input diagnostic window");
        }
        window.check_input_failure();
        if (std::ranges::none_of(events, [](const HostWindowMessage& event) { return event.message == WM_MOVE; })) {
            throw std::runtime_error("Host input forwarding missed a client move");
        }
        std::puts("PASS: real HWND keyboard, mouse, focus, move and resize forwarding");
        std::fflush(stdout);
    }
    validation.require_clean();
    if (mode == WsiRecoveryMode::all) {
        std::puts("PASS: all injected Vulkan swapchain results recovered with two and three frame slots");
    } else {
        std::printf("PASS: injected Vulkan swapchain results recovered with two and three frame slots (%s)\n",
                    mode == WsiRecoveryMode::core_wsi ? "core WSI" : "present fences allowed");
    }
}

class Win32Presenter::Impl {
    struct PendingFrame {
        PresentationFrame frame{};
        std::shared_ptr<const Win32D3d9Frame> bgra{};
    };

public:
    explicit Impl(PresentationOptions options, std::optional<PresentationExtent> initial_client = {})
        : options_(checked_options(std::move(options))), initial_client_(initial_client), wake_(make_wake_event()),
          owner_([this](std::stop_token stop) { worker(stop); }) {}

    ~Impl() { request_stop(); }

    void finish() {
        request_stop();
        if (owner_.joinable()) {
            owner_.join();
        }
        check_failure();
    }

    bool present(PresentationFrame frame) { return enqueue({.frame = std::move(frame)}); }

    bool present_bgra(std::shared_ptr<const Win32D3d9Frame> frame) {
        if (!options_.bgra_upload || !frame) {
            return false;
        }
        const auto size = Win32D3d9Frame::bgra_size(frame->width, frame->height);
        if (!size || *size != frame->bgra.size()) {
            return false;
        }
        return enqueue({.bgra = std::move(frame)});
    }

    void request(WindowRequest request) {
        {
            const std::lock_guard lock(mutex_);
            if (status_.closed) {
                return;
            }
            if (!requests_.empty() && requests_.back().action == request.action) {
                requests_.back() = request;
            } else {
                requests_.push_back(request);
            }
        }
        SetEvent(wake_.get());
    }

    PresenterStats stats() const {
        const std::lock_guard lock(mutex_);
        return status_;
    }

    void check_failure() const {
        std::exception_ptr failure;
        {
            const std::lock_guard lock(mutex_);
            failure = failure_;
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
    }

private:
    bool enqueue(PendingFrame frame) {
        {
            const std::lock_guard lock(mutex_);
            if (status_.closed) {
                return false;
            }
            if (pending_) {
                ++status_.coalesced;
            }
            pending_ = std::move(frame);
        }
        SetEvent(wake_.get());
        return true;
    }

    void request_stop() noexcept {
        owner_.request_stop();
        SetEvent(wake_.get());
    }

    static PresentationOptions checked_options(PresentationOptions options) {
        if (options.frames_in_flight < 2 || options.frames_in_flight > 3) {
            throw std::invalid_argument("Presentation requires two or three frames in flight");
        }
        return options;
    }

    void worker(std::stop_token stop) noexcept {
        try {
            VulkanValidationLog validation;
            run(stop, validation);
            validation.require_clean();
        } catch (...) {
            const std::lock_guard lock(mutex_);
            failure_ = std::current_exception();
        }
        const std::lock_guard lock(mutex_);
        status_.closed = true;
        status_.drawable = false;
    }

    void run(std::stop_token stop, VulkanValidationLog& validation) {
        PresentationWindow window(options_.input_sink, initial_client_);
        WindowSwapchain renderer(window.handle(), options_.frames_in_flight, validation, true, options_.bgra_upload);
        {
            const std::lock_guard lock(mutex_);
            status_.device_name = renderer.device_name();
        }
        FrameTimes timing;
        std::uint64_t last_revision = window.revision();
        const auto period = options_.max_fps ? std::chrono::nanoseconds(
            (1'000'000'000ull + options_.max_fps - 1) / options_.max_fps) : 0ns;
        auto deadline = Clock::time_point::min();

        while (!stop.stop_requested()) {
            window.pump();
            if (window.closed()) { return; }
            std::deque<WindowRequest> requests;
            {
                const std::lock_guard lock(mutex_);
                requests.swap(requests_);
            }
            for (const auto& request : requests) {
                window.apply(request);
                window.check_input_failure();
                if (window.closed()) { return; }
            }
            if (window.revision() != last_revision) {
                last_revision = window.revision();
                timing.discontinuity();
            }

            const auto now = Clock::now();
            const bool drawable = window.drawable();
            DWORD timeout = INFINITE;
            std::optional<PendingFrame> frame;
            {
                const std::lock_guard lock(mutex_);
                status_.drawable = drawable;
                status_.width = window.width();
                status_.height = window.height();
                if (drawable && pending_) {
                    if (now >= deadline) {
                        frame = std::exchange(pending_, std::nullopt);
                    } else {
                        timeout = static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count());
                    }
                }
            }

            if (frame) {
                const auto result = renderer.render(window.width(), window.height(), last_revision, frame->frame.clear,
                                                    options_.histogram ? std::span(timing.bins()) :
                                                                         std::span<const std::uint32_t>{},
                                                    frame->frame.guest, nullptr, frame->bgra.get());
                const auto submitted = Clock::now();
                {
                    const std::lock_guard lock(mutex_);
                    status_.recreations = result.recreations;
                    status_.slot_mask = result.slot_mask;
                    if (result.presented) {
                        ++status_.presented;
                        if (frame->bgra) {
                            ++status_.bgra_presented;
                        }
                        timing.presented(submitted);
                        status_.histogram_samples = timing.samples();
                        status_.min_frame_interval_us = timing.min_us();
                    } else if (result.discarded) {
                        ++status_.bgra_discarded;
                    } else if (pending_) {
                        ++status_.coalesced;
                    } else {
                        pending_ = std::move(frame);
                    }
                }
                if (result.presented) {
                    deadline = submitted + period;
                    continue;
                }
                if (result.discarded) {
                    continue;
                }
                // Keep pumping messages while the next acquire or frame fence is unavailable.
                timeout = 1;
            }

            const auto handle = wake_.get();
            if (MsgWaitForMultipleObjectsEx(1, &handle, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED) {
                win32_error("MsgWaitForMultipleObjectsEx");
            }
        }
    }

    const PresentationOptions options_;
    const std::optional<PresentationExtent> initial_client_;
    std::unique_ptr<void, CloseEvent> wake_;
    mutable std::mutex mutex_;
    std::optional<PendingFrame> pending_;
    std::deque<WindowRequest> requests_;
    PresenterStats status_;
    std::exception_ptr failure_;
    std::jthread owner_;
};

Win32Presenter::Win32Presenter(PresentationOptions options) {
    std::optional<PresentationExtent> initial_client;
    if (const auto config = linked_presentation()) {
        options.max_fps = config->max_fps;
        initial_client = config->client;
    }
    impl_ = std::make_unique<Impl>(std::move(options), initial_client);
}
Win32Presenter::Win32Presenter(PresentationOptions options, PresentationExtent initial_client)
    : impl_(std::make_unique<Impl>(std::move(options), checked_client_extent(initial_client))) {}
Win32Presenter::~Win32Presenter() = default;

bool Win32Presenter::present(PresentationFrame frame) { return impl_->present(std::move(frame)); }
bool Win32Presenter::present_bgra(std::shared_ptr<const Win32D3d9Frame> frame) {
    return impl_->present_bgra(std::move(frame));
}

void Win32Presenter::resize(std::uint32_t width, std::uint32_t height) {
    const auto extent = checked_client_extent({width, height});
    impl_->request({WindowAction::resize, extent.width, extent.height});
}

void Win32Presenter::minimize() { impl_->request({WindowAction::minimize}); }
void Win32Presenter::restore() { impl_->request({WindowAction::restore}); }
void Win32Presenter::close() { impl_->request({WindowAction::close}); }
PresenterStats Win32Presenter::stats() const { return impl_->stats(); }
void Win32Presenter::check_failure() const { impl_->check_failure(); }
void Win32Presenter::finish() { impl_->finish(); }

} // namespace pirates::smoke
