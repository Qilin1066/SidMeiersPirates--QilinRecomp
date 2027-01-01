#include "pe32_diagnostic_capture.hpp"
#include "pe32_diagnostic_cpu.hpp"
#include "pe32_diagnostic_crt.hpp"
#include "pe32_diagnostic_input.hpp"
#include "pe32_diagnostic_modules.hpp"
#include "guest_heap.hpp"
#include "vulkan_d3d9_full.hpp"
#include "vulkan_d3d9_surfaces.hpp"
#include "vulkan_debug.hpp"
#include "win32_media.hpp"
#include "win32_process_heap.hpp"
#include "win32_resources.hpp"
#include "x86_abi.hpp"

#include <windows.h>
#include <d3d9.h>
#include <dxdiag.h>
#include <winver.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <clocale>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <sstream>
#include <stop_token>
#include <streambuf>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using pirates::DiagnosticCpu;
using pirates::GuestHarness;
using pirates::GuestRunResult;
using pirates::GuestTraceOptions;
using pirates::Pe32Image;
using pirates::Pe32ImportThunk;
using pirates::Pe32MissingImports;
using pirates::Pe32UnimplementedImport;
using pirates::Win32D3d9;
using pirates::Win32Media;
using pirates::Win32MediaConfig;
using pirates::Win32Thunks;
using pirates::X86Memory;
using pirates::X86MemoryAccess;
using pirates::X86MemoryFault;
using pirates::X86ThreadState;
using Json = nlohmann::json;
namespace fs = std::filesystem;

struct Options {
    fs::path target;
    fs::path data_directory;
    fs::path abi_file;
    fs::path report = L"pe32-stubs.hpp";
    std::vector<std::wstring> guest_arguments;
    std::vector<std::wstring> guest_environment;
    std::vector<std::wstring> guest_modules;
    std::vector<std::uint32_t> trace_addresses;
    std::optional<pirates::Win32D3d9DisplayMode> fullscreen_mode;
    std::uint64_t instruction_limit = 1'000'000;
    std::uint32_t crt_heap_capacity = DiagnosticCpu::crt_heap_size;
    bool strict{};
    bool vulkan_d3d9{};
    bool full_d3d9{};
    bool trace_thunk_entry{};
    bool instruction_budget_only{};
    bool cooperative_threads{};
    bool trace_d3d9_return{};
    bool trace_guest_exports{};
    bool help{};
    fs::path input_script;
    pirates::DiagnosticCaptureOptions capture;
    bool capture_option{};
    std::uint64_t stop_after_frames{};
    std::uint64_t virtual_mips{};
    bool list_imports{};
};

std::uint32_t parse_trace_address(std::wstring_view text) {
    const bool hex = text.starts_with(L"0x") || text.starts_with(L"0X");
    if (hex) { text.remove_prefix(2); }
    std::array<char, 10> digits{};
    if (text.empty() || text.size() > (hex ? 8u : digits.size()) ||
        std::ranges::any_of(text, [](wchar_t value) { return value > 0x7f; })) {
        throw std::invalid_argument("Invalid 32-bit thunk trace address");
    }
    std::ranges::transform(text, digits.begin(), [](wchar_t value) { return static_cast<char>(value); });
    std::uint32_t address{};
    const auto end = digits.data() + text.size();
    const auto result = std::from_chars(digits.data(), end, address, hex ? 16 : 10);
    if (result.ec != std::errc{} || result.ptr != end) {
        throw std::invalid_argument("Invalid 32-bit thunk trace address");
    }
    return address;
}

Options parse_args(int argc, wchar_t** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::wstring_view argument(argv[index]);
        const auto next = [&]() -> std::wstring_view {
            if (++index >= argc) {
                throw std::invalid_argument("Missing option value");
            }
            return argv[index];
        };
        const auto positive = [&] {
            const auto value = next();
            if (value.empty() || value.size() > 18 ||
                !std::ranges::all_of(value, [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
                throw std::invalid_argument("Frame counts and rates must be positive decimal numbers");
            }
            const auto parsed = std::stoull(std::wstring(value));
            if (!parsed) { throw std::invalid_argument("Frame counts and rates must be positive decimal numbers"); }
            return parsed;
        };
        if (argument == L"--strict-stubs") {
            options.strict = true;
        } else if (argument == L"--input-script") {
            options.input_script = next();
            if (options.input_script.empty()) { throw std::invalid_argument("The input script needs a path"); }
        } else if (argument == L"--capture-frames") {
            options.capture.directory = next();
            if (options.capture.directory.empty()) {
                throw std::invalid_argument("The capture directory needs a path");
            }
        } else if (argument == L"--capture-every") {
            options.capture.every = positive();
            options.capture_option = true;
        } else if (argument == L"--capture-limit") {
            options.capture.limit = positive();
            options.capture_option = true;
        } else if (argument == L"--stop-after-frames") {
            options.stop_after_frames = positive();
        } else if (argument == L"--virtual-mips") {
            options.virtual_mips = positive();
        } else if (argument == L"--list-imports") {
            options.list_imports = true;
            options.vulkan_d3d9 = true;
            options.cooperative_threads = true;
        } else if (argument == L"--vulkan-d3d9") {
            options.vulkan_d3d9 = true;
        } else if (argument == L"--d3d9-full") {
            options.full_d3d9 = true;
        } else if (argument == L"--vulkan-d3d9-headless-fullscreen") {
            if (options.fullscreen_mode) {
                throw std::invalid_argument("Specify the headless fullscreen mode once");
            }
            const auto positive_decimal = [&] {
                const auto value = next();
                if (value.empty() || value.size() > 10 ||
                    !std::ranges::all_of(value, [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
                    throw std::invalid_argument("Headless fullscreen requires positive decimal width, height and refresh rate");
                }
                const auto parsed = std::stoull(std::wstring(value));
                if (!parsed || parsed > std::numeric_limits<std::uint32_t>::max()) {
                    throw std::invalid_argument("Headless fullscreen mode field exceeds its positive 32-bit range");
                }
                return static_cast<std::uint32_t>(parsed);
            };
            const pirates::Win32D3d9DisplayMode mode{positive_decimal(), positive_decimal(), positive_decimal(),
                                                    D3DFMT_X8R8G8B8};
            if (!Win32D3d9::headless_fullscreen_mode_fits(mode, DiagnosticCpu::graphics_size)) {
                throw std::invalid_argument("Headless fullscreen backbuffers exceed the diagnostic graphics arena");
            }
            options.fullscreen_mode = mode;
            options.vulkan_d3d9 = true;
        } else if (argument == L"--trace-thunk-entry") {
            options.trace_thunk_entry = true;
        } else if (argument == L"--trace-thunk-address") {
            options.trace_addresses.push_back(parse_trace_address(next()));
        } else if (argument == L"--instruction-budget-only") {
            options.instruction_budget_only = true;
        } else if (argument == L"--cooperative-threads") {
            options.cooperative_threads = true;
        } else if (argument == L"--trace-d3d9-return") {
            options.trace_d3d9_return = true;
        } else if (argument == L"--guest-module") {
            options.guest_modules.emplace_back(next());
        } else if (argument == L"--trace-guest-exports") {
            options.trace_guest_exports = true;
        } else if (argument == L"--report") {
            options.report = next();
        } else if (argument == L"--stub-abi") {
            options.abi_file = next();
        } else if (argument == L"--data-dir") {
            options.data_directory = next();
        } else if (argument == L"--guest-arg") {
            options.guest_arguments.emplace_back(next());
        } else if (argument == L"--guest-env") {
            const auto value = next();
            const auto equals = value.find(L'=');
            if (equals == std::wstring_view::npos || equals == 0) {
                throw std::invalid_argument("Guest environment entries require NAME=VALUE");
            }
            options.guest_environment.emplace_back(value);
        } else if (argument == L"--max-instructions") {
            const auto value = next();
            if (value.empty() || !std::ranges::all_of(value, [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
                throw std::invalid_argument("Invalid instruction budget");
            }
            options.instruction_limit = std::stoull(std::wstring(value));
            if (!options.instruction_limit) {
                throw std::invalid_argument("Instruction budget must be positive");
            }
        } else if (argument == L"--crt-heap-mib") {
            const auto value = next();
            if (value.empty() || value.size() > 2 ||
                !std::ranges::all_of(value, [](wchar_t c) { return c >= L'0' && c <= L'9'; })) {
                throw std::invalid_argument("CRT heap size must be a decimal number of MiB");
            }
            constexpr std::uint32_t mebibyte = 1024 * 1024;
            const auto capacity = static_cast<std::uint32_t>(std::stoul(std::wstring(value))) * mebibyte;
            if (capacity < DiagnosticCpu::crt_heap_size || capacity > DiagnosticCpu::max_crt_heap_size) {
                throw std::invalid_argument("CRT heap size must be between 4 and 64 MiB");
            }
            options.crt_heap_capacity = capacity;
        } else if (argument == L"--help" || argument == L"-h") {
            options.help = true;
        } else if (argument.starts_with(L"-") || !options.target.empty()) {
            throw std::invalid_argument("Unknown argument or more than one target");
        } else {
            options.target = argument;
        }
    }
    if (options.full_d3d9 && !options.fullscreen_mode && !options.help) {
        throw std::invalid_argument("--d3d9-full requires --vulkan-d3d9-headless-fullscreen");
    }
    if (options.capture_option && options.capture.directory.empty()) {
        throw std::invalid_argument("Capture intervals and limits require --capture-frames");
    }
    if ((!options.capture.directory.empty() || options.stop_after_frames) && !options.fullscreen_mode) {
        throw std::invalid_argument("Frame capture and frame limits require --vulkan-d3d9-headless-fullscreen");
    }
    return options;
}

std::string hex32(std::uint32_t value) { return std::format("0x{:08x}", value); }

class DiagnosticRefreshScheduler final : public pirates::Win32D3d9RefreshScheduler {
public:
    explicit DiagnosticRefreshScheduler(std::shared_ptr<pirates::ManualWin32Clock> clock) : clock_(std::move(clock)) {}

    std::chrono::nanoseconds elapsed() const noexcept override { return clock_->elapsed(); }

    bool wait_until(std::chrono::nanoseconds deadline) override {
        const auto now = clock_->elapsed();
        if (deadline > now) {
            clock_->advance(deadline - now);
        }
        return true;
    }

private:
    std::shared_ptr<pirates::ManualWin32Clock> clock_;
};

// Executed instructions advance the virtual clock, so that a guest can wait by polling it. Runs stay reproducible.
struct ClockedStep {
    DiagnosticCpu& cpu;
    pirates::ManualWin32Clock& clock;
    std::uint64_t mips;
    pirates::GuestExecutor inner;
    void* context;
    std::uint64_t counted{};

    static pirates::GuestStep step(void* opaque, X86ThreadState& thread, const X86Memory& memory) {
        auto& self = *static_cast<ClockedStep*>(opaque);
        const auto result = self.inner(self.context, thread, memory);
        const auto microseconds = (self.cpu.instructions_executed() - self.counted) / self.mips;
        if (microseconds) {
            self.counted += microseconds * self.mips;
            self.clock.advance(std::chrono::microseconds(microseconds));
        }
        return result;
    }
};

std::string trace_line(const Json& event) {
    auto line = event.dump(-1, ' ', true, Json::error_handler_t::replace);
    line.push_back('\n');
    return line;
}

// Writes per-import tracing from a helper thread, so that a slow disk does not stall the guest. Any other output
// to stderr waits until it and everything before it is written. An aborted process loses at most the last
// tenth of a second of per-import lines, or what the disk has not accepted yet.
class TraceBuffer final : public std::streambuf {
public:
    TraceBuffer() : target_(std::cerr.rdbuf(this)), writer_([this](std::stop_token stop) { write_pending(stop); }) {
        active_ = this;
    }
    ~TraceBuffer() override {
        active_ = nullptr;
        sync();
        writer_.request_stop();
        writer_.join();
        std::cerr.rdbuf(target_);
    }
    TraceBuffer(const TraceBuffer&) = delete;
    TraceBuffer& operator=(const TraceBuffer&) = delete;

    // Unlike std::cerr, this does not wait for the output.
    static void write_bulk(std::string_view text) {
        auto* const target = active_ ? static_cast<std::streambuf*>(active_) : std::cerr.rdbuf();
        target->sputn(text.data(), static_cast<std::streamsize>(text.size()));
    }

private:
    static constexpr std::size_t batch = 256 * 1024;
    static constexpr std::size_t limit = 16 * 1024 * 1024;

    std::streamsize xsputn(const char* text, std::streamsize size) override {
        std::unique_lock lock(mutex_);
        drained_.wait(lock, [this] { return pending_.size() < limit; });
        pending_.append(text, static_cast<std::size_t>(size));
        if (pending_.size() >= batch && !requested_) {
            requested_ = true;
            wake_.notify_one();
        }
        return size;
    }
    int_type overflow(int_type value) override {
        if (!traits_type::eq_int_type(value, traits_type::eof())) {
            const auto character = traits_type::to_char_type(value);
            xsputn(&character, 1);
        }
        return traits_type::not_eof(value);
    }
    int sync() override {
        std::unique_lock lock(mutex_);
        requested_ = true;
        wake_.notify_one();
        drained_.wait(lock, [this] { return pending_.empty() && !writing_; });
        return 0;
    }

    void write_pending(std::stop_token stop) {
        std::string text;
        std::string lines;
        std::unique_lock lock(mutex_);
        while (!stop.stop_requested()) {
            wake_.wait_for(lock, stop, std::chrono::milliseconds(100), [this] { return requested_; });
            requested_ = false;
            if (!pending_.empty()) {
                text.swap(pending_);
                writing_ = true;
                lock.unlock();
                write_lines(text, lines);
                text.clear();
                lock.lock();
                writing_ = false;
            }
            drained_.notify_all();
        }
    }

    // The CRT splits large writes to its unbuffered stderr into many small ones, so this writes the handle itself,
    // with the line ends that stream would use.
    static void write_lines(std::string_view text, std::string& lines) {
        const auto handle = GetStdHandle(STD_ERROR_HANDLE);
        if (!handle || handle == INVALID_HANDLE_VALUE) { return; }
        lines.clear();
        for (const auto character : text) {
            if (character == '\n') { lines.push_back('\r'); }
            lines.push_back(character);
        }
        for (std::size_t written = 0; written < lines.size();) {
            DWORD count{};
            const auto size = static_cast<DWORD>(std::min<std::size_t>(lines.size() - written, 1024 * 1024));
            if (!WriteFile(handle, lines.data() + written, size, &count, nullptr) || !count) { return; }
            written += count;
        }
    }

    static inline TraceBuffer* active_{};
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::condition_variable_any drained_;
    std::string pending_;
    bool requested_{};
    bool writing_{};
    std::streambuf* target_;
    std::jthread writer_;
};

// Import calls repeat a few thousand distinct records that differ only in the return address.
class ImportTraceLines {
public:
    template<class MakeEvent>
    void write(std::uint64_t key, std::optional<std::uint32_t> guest_return, MakeEvent&& make_event) {
        if (!guest_return) {
            TraceBuffer::write_bulk(trace_line(make_event()));
            return;
        }
        auto found = lines_.find(key);
        if (found == lines_.end()) {
            constexpr std::string_view field = "\"guest_return\":\"";
            Json event = make_event();
            event["guest_return"] = "";
            const auto line = trace_line(event);
            const auto split = line.find(field) + field.size();
            found = lines_.emplace(key, std::pair(line.substr(0, split), line.substr(split))).first;
        }
        line_.assign(found->second.first);
        std::format_to(std::back_inserter(line_), "0x{:08x}", *guest_return);
        line_.append(found->second.second);
        TraceBuffer::write_bulk(line_);
    }

private:
    std::unordered_map<std::uint64_t, std::pair<std::string, std::string>> lines_;
    std::string line_;
};

void print_trace(const Json& event) {
    const auto line = trace_line(event);
    // stderr flushes after each output operation. Emit the complete record in one write.
    std::cerr.write(line.data(), static_cast<std::streamsize>(line.size()));
}

// The local compatibility objects never delegate COM activation or DxDiag work to the host.
class DiagnosticDxDiag {
    enum class Interface : std::uint32_t { provider, container };
    enum class Container { root, system_info };

    struct Method {
        std::string_view name;
        std::size_t arity;
    };

    struct Thunk {
        Interface type;
        std::uint32_t slot;
        const Method* method;
    };

    struct Object {
        Interface type{};
        std::uint32_t references{};
        bool initialized{};
        Container container{};
    };

    struct VersionLetter {
        static constexpr std::uint32_t max_bytes = 256;
        std::array<std::byte, max_bytes> bytes{};
        std::uint32_t size{};
    };

    struct LiveString {
        std::uint32_t pointer{};
        std::uint32_t byte_length{};
    };

    struct VersionResult {
        HRESULT status = E_FAIL;
        std::uint32_t value{};
        std::optional<VersionLetter> letter{};
    };

    struct VersionProperty {
        std::string_view guest_name;
        const wchar_t* host_name;
        VARTYPE type;
    };

    static constexpr GUID provider_class{0xa65b8071, 0x3bfe, 0x4213, {0x9a, 0x5b, 0x49, 0x1d, 0xa4, 0x46, 0x1c, 0xa7}};
    static constexpr GUID provider_iid{0x9c6b4cb0, 0x23f8, 0x49cc, {0xa3, 0xed, 0x45, 0xa5, 0x50, 0x00, 0xa6, 0xd2}};
    static constexpr GUID container_iid{0x7d0f462f, 0x4064, 0x4862, {0xbc, 0x7f, 0x93, 0x3e, 0x50, 0x58, 0xc1, 0x0f}};
    static constexpr std::array provider_methods{Method{"QueryInterface", 3}, Method{"AddRef", 1}, Method{"Release", 1},
                                                 Method{"Initialize", 2}, Method{"GetRootContainer", 2}};
    static constexpr std::array container_methods{
        Method{"QueryInterface", 3}, Method{"AddRef", 1}, Method{"Release", 1},
        Method{"GetNumberOfChildContainers", 2}, Method{"EnumChildContainerNames", 4}, Method{"GetChildContainer", 3},
        Method{"GetNumberOfProps", 2}, Method{"EnumPropNames", 4}, Method{"GetProp", 3},
    };
    static constexpr std::uint32_t thunk_base = 0xf1100400;
    static constexpr std::uint32_t interface_stride = 0x100;
    static constexpr std::uint32_t thunk_stride = 16;
    static constexpr std::uint32_t container_vtable_offset = 32;
    static constexpr std::uint32_t object_offset = 128;
    static constexpr std::uint32_t object_size = sizeof(std::uint32_t);
    static constexpr std::uint32_t max_objects = 128;
    static constexpr std::uint32_t string_offset = object_offset + max_objects * object_size;
    static constexpr std::uint32_t bstr_prefix_size = sizeof(std::uint32_t);
    static constexpr std::size_t max_strings = 128;
    static constexpr std::string_view system_info_name = "DxDiag_SystemInfo";
    static constexpr std::array version_properties{
        VersionProperty{"dwDirectXVersionMajor", L"dwDirectXVersionMajor", VT_UI4},
        VersionProperty{"dwDirectXVersionMinor", L"dwDirectXVersionMinor", VT_UI4},
        VersionProperty{"szDirectXVersionLetter", L"szDirectXVersionLetter", VT_BSTR},
    };
    using VersionResults = std::array<VersionResult, version_properties.size()>;
    static_assert(string_offset < DiagnosticCpu::com_size && sizeof(wchar_t) == 2);

public:
    DiagnosticDxDiag(std::uint32_t base, const X86Memory& memory)
        : base_(base), strings_(memory.write(base + string_offset, DiagnosticCpu::com_size - string_offset),
                                base + string_offset) {
        write_vtable(Interface::provider, provider_methods, memory);
        write_vtable(Interface::container, container_methods, memory);
    }

    static bool requests_provider(const X86ThreadState& thread, const X86Memory& memory) {
        return requests_class(thread, memory, provider_class);
    }

    // The sandbox never writes shortcuts, so the shell link class stays unregistered.
    static bool requests_shell_link(const X86ThreadState& thread, const X86Memory& memory) {
        constexpr GUID shell_link{0x00021401, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
        return requests_class(thread, memory, shell_link);
    }

    void refuse_class(X86ThreadState& thread, const X86Memory& memory, bool com_initialized) {
        pirates::x86_abi::stdcall(thread, memory, 5, [&](auto args) -> std::uint32_t {
            if (!args[4]) {
                return static_cast<std::uint32_t>(E_INVALIDARG);
            }
            pirates::x86_abi::write32(checked_output(memory, args[4]), 0, 0);
            return static_cast<std::uint32_t>(com_initialized ? REGDB_E_CLASSNOTREG : CO_E_NOTINITIALIZED);
        });
    }

    static bool requests_class(const X86ThreadState& thread, const X86Memory& memory, const GUID& class_id) {
        try {
            const auto frame = memory.read(thread.esp, 2 * sizeof(std::uint32_t));
            return read_guid(memory, pirates::x86_abi::read32(frame, 4)) == class_id;
        } catch (const X86MemoryFault&) {
            return false;
        }
    }

    void create(X86ThreadState& thread, const X86Memory& memory, bool com_initialized) {
        pirates::x86_abi::stdcall(thread, memory, 5, [&](auto args) -> std::uint32_t {
            if (!args[4]) {
                return static_cast<std::uint32_t>(E_INVALIDARG);
            }
            const auto output = checked_output(memory, args[4]);
            pirates::x86_abi::write32(output, 0, 0);
            if (!com_initialized) {
                return static_cast<std::uint32_t>(CO_E_NOTINITIALIZED);
            }
            if (args[2] != CLSCTX_INPROC_SERVER) {
                return static_cast<std::uint32_t>(REGDB_E_CLASSNOTREG);
            }
            if (args[1]) {
                return static_cast<std::uint32_t>(CLASS_E_NOAGGREGATION);
            }
            if (!args[3]) {
                return static_cast<std::uint32_t>(E_POINTER);
            }
            const auto iid = read_guid(memory, args[3]);
            if (iid != IID_IUnknown && iid != provider_iid) {
                return static_cast<std::uint32_t>(E_NOINTERFACE);
            }
            return publish(Interface::provider, output, memory);
        });
    }

    static std::optional<pirates::Win32ThunkDescription> describe(std::uint32_t address) noexcept {
        if (const auto thunk = decode(address)) {
            return pirates::Win32ThunkDescription{"dxdiagn.dll", thunk->method->name, interface_name(thunk->type)};
        }
        return std::nullopt;
    }

    std::uint32_t clear_bstr(X86ThreadState& thread, const X86Memory& memory, std::uint32_t address) {
        const auto pointer = pirates::x86_abi::read32(memory.read(address, 12), 8);
        const auto tag = checked_output(memory, address, sizeof(VARTYPE));
        if (pointer) {
            const auto allocation = std::ranges::find(live_strings_, pointer, &LiveString::pointer);
            if (allocation == live_strings_.end() ||
                strings_.free(pointer - bstr_prefix_size) != pirates::GuestHeapStatus::ok) {
                return static_cast<std::uint32_t>(E_INVALIDARG);
            }
            *allocation = {};
            thread.last_error = ERROR_SUCCESS;
        }
        std::ranges::fill(tag, std::byte{});
        return S_OK;
    }

    std::optional<std::uint32_t> bstr_length(const X86Memory& memory, std::uint32_t pointer) const {
        if (!pointer) {
            return 0;
        }
        const auto allocation = std::ranges::find(live_strings_, pointer, &LiveString::pointer);
        if (allocation == live_strings_.end()) {
            return std::nullopt;
        }
        const auto prefix = memory.read(pointer - bstr_prefix_size, bstr_prefix_size);
        if (pirates::x86_abi::read32(prefix) != allocation->byte_length) {
            return std::nullopt;
        }
        return allocation->byte_length / static_cast<std::uint32_t>(sizeof(wchar_t));
    }

    // Nullopt delegates unrelated tokens to the ordinary diagnostic dispatcher.
    std::optional<bool> invoke(X86ThreadState& thread, const X86Memory& memory) {
        const auto thunk = decode(thread.eip);
        if (!thunk) {
            return std::nullopt;
        }
        auto result = thread;
        bool unsupported = false;
        std::optional<std::string> requested_name;
        bool system_info = false;
        pirates::x86_abi::stdcall(result, memory, thunk->method->arity, [&](auto args) -> std::uint32_t {
            auto* object = find_object(args[0], thunk->type);
            if (!object) {
                return static_cast<std::uint32_t>(E_INVALIDARG);
            }
            if (thunk->slot == 0) {
                return query_interface(*object, args, memory);
            }
            if (thunk->slot == 1) {
                return add_ref(*object);
            }
            if (thunk->slot == 2) {
                if (--object->references == 0) {
                    pirates::x86_abi::write32(memory.write(args[0], 4), 0, 0);
                }
                return object->references;
            }
            if (thunk->type == Interface::container) {
                system_info = object->container == Container::system_info;
                if (thunk->method->name == "GetChildContainer" || thunk->method->name == "GetProp") {
                    requested_name = read_request_name(memory, args[1]);
                }
                if (thunk->method->name == "GetChildContainer" && requested_name) {
                    if (const auto child = get_child(object->container, *requested_name, args[2], memory)) {
                        return *child;
                    }
                }
                if (system_info && thunk->method->name == "GetProp" && requested_name) {
                    const auto property = std::ranges::find(version_properties, std::string_view(*requested_name),
                                                            &VersionProperty::guest_name);
                    if (property != version_properties.end()) {
                        const auto index = static_cast<std::size_t>(property - version_properties.begin());
                        return write_version(memory, args[2], index);
                    }
                }
                unsupported = true;
                return static_cast<std::uint32_t>(E_NOTIMPL);
            }
            if (thunk->slot == 3) {
                if (!args[1]) {
                    return static_cast<std::uint32_t>(E_POINTER);
                }
                const auto params = memory.read(args[1], 16);
                if (pirates::x86_abi::read32(params) != params.size() ||
                    pirates::x86_abi::read32(params, 4) != DXDIAG_DX9_SDK_VERSION) {
                    return static_cast<std::uint32_t>(E_INVALIDARG);
                }
                // No host WHQL work and no access through the reserved pointer.
                object->initialized = true;
                return S_OK;
            }
            if (!object->initialized) {
                return static_cast<std::uint32_t>(CO_E_NOTINITIALIZED);
            }
            if (!args[1]) {
                return static_cast<std::uint32_t>(E_POINTER);
            }
            return publish(Interface::container, checked_output(memory, args[1]), memory);
        });
        if (unsupported) {
            Json event{{"event", "unsupported_dxdiag_method"}, {"severity", "fatal"}, {"module", "dxdiagn.dll"},
                       {"interface", interface_name(thunk->type)}, {"symbol", thunk->method->name},
                       {"eip", hex32(thread.eip)}, {"guest_return", hex32(result.eip)}};
            if (requested_name) {
                event["requested_name"] = *requested_name;
            }
            if (system_info) {
                event["container_name"] = system_info_name;
            }
            print_trace(event);
            return false;
        }
        thread = result;
        return true;
    }

private:
    static std::optional<std::string> read_request_name(const X86Memory& memory, std::uint32_t address) {
        static_assert(sizeof(wchar_t) == 2);
        constexpr std::size_t max_name_units = 128;
        std::array<wchar_t, max_name_units + 1> name{};
        std::size_t units = 0;
        try {
            for (; units < name.size(); ++units) {
                const auto cursor = std::uint64_t{address} + units * sizeof(wchar_t);
                if (cursor > pirates::x86_abi::address_limit - sizeof(wchar_t)) {
                    return std::nullopt;
                }
                const auto bytes = memory.read(static_cast<std::uint32_t>(cursor), sizeof(wchar_t));
                std::memcpy(&name[units], bytes.data(), sizeof(wchar_t));
                if (!name[units]) {
                    break;
                }
            }
        } catch (const X86MemoryFault&) {
            return std::nullopt;
        }
        if (units == name.size()) {
            return std::nullopt;
        }
        if (!units) {
            return std::string{};
        }
        std::array<char, max_name_units * 4> utf8{};
        const auto saved_error = GetLastError();
        const auto length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name.data(), static_cast<int>(units),
                                                utf8.data(), static_cast<int>(utf8.size()), nullptr, nullptr);
        SetLastError(saved_error);
        if (!length) {
            return std::nullopt;
        }
        return std::string(utf8.data(), static_cast<std::size_t>(length));
    }

    static GUID read_guid(const X86Memory& memory, std::uint32_t address) {
        GUID value{};
        const auto bytes = memory.read(address, sizeof(value));
        std::memcpy(&value, bytes.data(), sizeof(value));
        return value;
    }

    static std::string_view interface_name(Interface type) noexcept {
        return type == Interface::provider ? "IDxDiagProvider" : "IDxDiagContainer";
    }

    static std::optional<Thunk> decode(std::uint32_t address) noexcept {
        if (address < thunk_base || (address - thunk_base) % thunk_stride) {
            return std::nullopt;
        }
        const auto interface_index = (address - thunk_base) / interface_stride;
        const auto slot = (address - thunk_base) % interface_stride / thunk_stride;
        if (interface_index == 0 && slot < provider_methods.size()) {
            return Thunk{Interface::provider, slot, &provider_methods[slot]};
        }
        if (interface_index == 1 && slot < container_methods.size()) {
            return Thunk{Interface::container, slot, &container_methods[slot]};
        }
        return std::nullopt;
    }

    std::uint32_t vtable(Interface type) const noexcept {
        return base_ + (type == Interface::provider ? 0u : container_vtable_offset);
    }

    void write_vtable(Interface type, std::span<const Method> methods, const X86Memory& memory) const {
        const auto output = memory.write(vtable(type), methods.size() * object_size);
        const auto first = thunk_base + interface_stride * static_cast<std::uint32_t>(type);
        for (std::uint32_t slot = 0; slot < methods.size(); ++slot) {
            pirates::x86_abi::write32(output, slot * object_size, first + slot * thunk_stride);
        }
    }

    std::span<std::byte> checked_output(const X86Memory& memory, std::uint32_t address,
                                       std::size_t size = sizeof(std::uint32_t)) const {
        if (address < base_ + DiagnosticCpu::com_size && std::uint64_t{address} + size > base_) {
            throw X86MemoryFault("DxDiag output overlaps its guest object arena", {X86MemoryAccess::write, address, size});
        }
        return memory.write(address, size);
    }

    Object* find_object(std::uint32_t address, Interface type) noexcept {
        const auto first = base_ + object_offset;
        if (address < first || (address - first) % object_size) {
            return nullptr;
        }
        const auto index = (address - first) / object_size;
        if (index >= objects_.size() || !objects_[index].references || objects_[index].type != type) {
            return nullptr;
        }
        return &objects_[index];
    }

    std::uint32_t publish(Interface type, std::span<std::byte> output, const X86Memory& memory,
                          Container container = Container::root) {
        const auto free = std::ranges::find(objects_, 0u, &Object::references);
        if (free == objects_.end()) {
            pirates::x86_abi::write32(output, 0, 0);
            return static_cast<std::uint32_t>(E_OUTOFMEMORY);
        }
        const auto guest = base_ + object_offset + static_cast<std::uint32_t>(free - objects_.begin()) * object_size;
        pirates::x86_abi::write32(memory.write(guest, 4), 0, vtable(type));
        *free = Object{.type = type, .references = 1, .container = container};
        pirates::x86_abi::write32(output, 0, guest);
        return S_OK;
    }

    std::optional<std::uint32_t> get_child(Container parent, std::string_view name, std::uint32_t destination,
                                           const X86Memory& memory) {
        const auto fold = [](unsigned char byte) {
            return byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte;
        };
        const auto matches_profile = std::ranges::equal(name, system_info_name, {}, fold, fold);
        if (parent == Container::root && !matches_profile) {
            // Other native child containers may exist. Report their requested names explicitly.
            return std::nullopt;
        }
        if (!destination) {
            return static_cast<std::uint32_t>(E_POINTER);
        }
        const auto output = checked_output(memory, destination);
        if (parent != Container::root || name != system_info_name) {
            pirates::x86_abi::write32(output, 0, 0);
            return static_cast<std::uint32_t>(E_INVALIDARG);
        }
        return publish(Interface::container, output, memory, Container::system_info);
    }

    static VersionResults query_host_versions() noexcept {
        VersionResults results;
        const auto failed_profile = [&](HRESULT status) {
            results.fill(VersionResult{status});
            return results;
        };
        // This runs in a private STA. Guest identifiers and pointers never enter the host apartment.
        auto status = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(status)) {
            return failed_profile(status);
        }
        struct Apartment {
            ~Apartment() { ::CoUninitialize(); }
        } apartment;
        const auto release = [](IUnknown* object) { object->Release(); };

        void* raw_provider{};
        status = ::CoCreateInstance(provider_class, nullptr, CLSCTX_INPROC_SERVER | CLSCTX_NO_CODE_DOWNLOAD,
                                    provider_iid, &raw_provider);
        const std::unique_ptr<IDxDiagProvider, decltype(release)> provider(static_cast<IDxDiagProvider*>(raw_provider),
                                                                         release);
        if (FAILED(status) || !provider) {
            return failed_profile(FAILED(status) ? status : E_UNEXPECTED);
        }
        DXDIAG_INIT_PARAMS params{sizeof(DXDIAG_INIT_PARAMS), DXDIAG_DX9_SDK_VERSION, FALSE, nullptr};
        status = provider->Initialize(&params);
        if (FAILED(status)) {
            return failed_profile(status);
        }

        IDxDiagContainer* raw_root{};
        status = provider->GetRootContainer(&raw_root);
        const std::unique_ptr<IDxDiagContainer, decltype(release)> root(raw_root, release);
        if (FAILED(status) || !root) {
            return failed_profile(FAILED(status) ? status : E_UNEXPECTED);
        }

        IDxDiagContainer* raw_system{};
        status = root->GetChildContainer(L"DxDiag_SystemInfo", &raw_system);
        const std::unique_ptr<IDxDiagContainer, decltype(release)> system(raw_system, release);
        if (FAILED(status) || !system) {
            return failed_profile(FAILED(status) ? status : E_UNEXPECTED);
        }

        for (std::size_t index = 0; index < version_properties.size(); ++index) {
            const auto& property = version_properties[index];
            VARIANT value{};
            auto& result = results[index];
            result.status = system->GetProp(property.host_name, &value);
            if (SUCCEEDED(result.status)) {
                if (V_VT(&value) != property.type) {
                    result.status = DISP_E_TYPEMISMATCH;
                } else if (property.type == VT_UI4) {
                    result.value = V_UI4(&value);
                } else if (const auto bstr = V_BSTR(&value)) {
                    const auto length = ::SysStringByteLen(bstr);
                    if (length > VersionLetter::max_bytes || length % sizeof(wchar_t)) {
                        result.status = E_UNEXPECTED;
                    } else {
                        auto& letter = result.letter.emplace();
                        letter.size = length;
                        std::memcpy(letter.bytes.data(), bstr, length);
                    }
                }
            }
            ::VariantClear(&value);
        }
        return results;
    }

    std::uint32_t write_version(const X86Memory& memory, std::uint32_t address, std::size_t index) {
        if (!address) {
            return static_cast<std::uint32_t>(E_INVALIDARG);
        }
        const auto output = checked_output(memory, address, 16);
        if ((pirates::x86_abi::read32(output) & 0xffff) != VT_EMPTY) {
            // The compatibility profile accepts initialized storage without owning other guest variant payloads.
            return static_cast<std::uint32_t>(E_INVALIDARG);
        }
        if (!versions_) {
            VersionResults results;
            try {
                std::jthread worker([&] { results = query_host_versions(); });
            } catch (const std::system_error&) {
                results.fill(VersionResult{HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES)});
            } catch (const std::bad_alloc&) {
                results.fill(VersionResult{E_OUTOFMEMORY});
            }
            versions_ = results;
        }
        const auto& version = (*versions_)[index];
        if (SUCCEEDED(version.status)) {
            const auto type = version_properties[index].type;
            auto value = version.value;
            if (version.letter) {
                const auto& letter = *version.letter;
                const auto live = std::ranges::find(live_strings_, 0u, &LiveString::pointer);
                if (live == live_strings_.end()) {
                    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
                }
                constexpr std::uint32_t overhead = bstr_prefix_size + sizeof(wchar_t);
                const auto allocation = strings_.allocate(letter.size + overhead, true);
                if (allocation.status != pirates::GuestHeapStatus::ok) {
                    return static_cast<std::uint32_t>(E_OUTOFMEMORY);
                }
                const auto storage = memory.write(allocation.address, letter.size + overhead);
                pirates::x86_abi::write32(storage, 0, letter.size);
                std::memcpy(storage.data() + bstr_prefix_size, letter.bytes.data(), letter.size);
                value = allocation.address + bstr_prefix_size;
                *live = {value, letter.size};
            }
            std::ranges::fill(output, std::byte{});
            pirates::x86_abi::write32(output, 0, type);
            pirates::x86_abi::write32(output, 8, value);
        }
        return static_cast<std::uint32_t>(version.status);
    }

    static std::uint32_t add_ref(Object& object) noexcept {
        if (object.references != UINT32_MAX) {
            ++object.references;
        }
        return object.references;
    }

    std::uint32_t query_interface(Object& object, std::span<const std::uint32_t> args, const X86Memory& memory) {
        if (!args[2]) {
            return static_cast<std::uint32_t>(E_POINTER);
        }
        const auto output = checked_output(memory, args[2]);
        const auto requested = read_guid(memory, args[1]);
        const auto& own = object.type == Interface::provider ? provider_iid : container_iid;
        if (requested != IID_IUnknown && requested != own) {
            pirates::x86_abi::write32(output, 0, 0);
            return static_cast<std::uint32_t>(E_NOINTERFACE);
        }
        add_ref(object);
        pirates::x86_abi::write32(output, 0, args[0]);
        return S_OK;
    }

    const std::uint32_t base_;
    pirates::GuestHeap strings_;
    std::array<LiveString, max_strings> live_strings_{};
    std::array<Object, max_objects> objects_{};
    std::optional<VersionResults> versions_;
};

std::optional<std::uint32_t> checked_image_return(const Pe32Image& image, const X86ThreadState& thread,
                                                  const X86Memory& memory) {
    std::uint32_t continuation{};
    try {
        continuation = pirates::x86_abi::read32(memory.read(thread.esp, sizeof(continuation)));
    } catch (const X86MemoryFault&) {
        return std::nullopt;
    }
    if (continuation - image.base() >= image.size()) {
        return std::nullopt;
    }
    MEMORY_BASIC_INFORMATION page{};
    constexpr auto executable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!VirtualQuery(image.data() + (continuation - image.base()), &page, sizeof(page)) ||
        page.State != MEM_COMMIT || !(page.Protect & executable) || (page.Protect & PAGE_GUARD)) {
        return std::nullopt;
    }
    return continuation;
}

constexpr std::uint16_t d3d9_get_surface_level_slot = 18;

Json d3d9_surface_level_inputs(const X86ThreadState& thread, const X86Memory& memory) {
    const auto stack = memory.read(thread.esp, 4 * sizeof(std::uint32_t));
    return {{"level", pirates::x86_abi::read32(stack, 8)},
            {"output_present", pirates::x86_abi::read32(stack, 12) != 0}};
}

struct ThunkEntryTrace {
    DiagnosticCpu& cpu;
    const Win32Thunks& thunks;
    const Pe32Image& image;
    std::span<const Pe32ImportThunk> imports;
    std::span<const Pe32UnimplementedImport> unresolved;
    bool trace_entry;
    bool trace_d3d9_return;
    std::span<const std::uint32_t> entry_addresses;
    const pirates::DiagnosticGuestModules& guest_modules;

    struct D3d9Inputs {
        const char* field;
        Json values;
    };
    struct D3d9Return {
        std::string_view symbol;
        std::string_view interface_name;
        std::uint32_t thunk;
        std::uint32_t continuation;
        std::optional<D3d9Inputs> inputs{};
        std::uint32_t caps_address{};
    };
    std::optional<D3d9Return> pending{};
    ImportTraceLines lines{};

    static pirates::GuestStep step(void* context, X86ThreadState& thread, const X86Memory& memory) {
        auto& trace = *static_cast<ThunkEntryTrace*>(context);
        if (const auto call = std::exchange(trace.pending, std::nullopt); call && thread.eip == call->continuation) {
            trace.emit_d3d9_return(*call, thread.eax, memory);
        }
        const auto result = DiagnosticCpu::step(&trace.cpu, thread, memory);
        if (result.kind == pirates::GuestStepKind::import_call) {
            if (trace.trace_entry || std::ranges::find(trace.entry_addresses, thread.eip) != trace.entry_addresses.end()) {
                trace.emit(thread, memory);
            }
            if (trace.trace_d3d9_return) {
                trace.remember_d3d9_call(thread, memory);
            }
        }
        return result;
    }

private:
    static Json create_device_inputs(const X86ThreadState& thread, const X86Memory& memory) {
        using pirates::x86_abi::read32;
        const auto stack = memory.read(thread.esp, 8 * sizeof(std::uint32_t)); // Return address, this, six arguments.
        const auto presentation = memory.read(read32(stack, 24), 56);     // Wire size of x86 D3DPRESENT_PARAMETERS.
        const auto focus_window = read32(stack, 16);
        const auto device_window = read32(presentation, 28);
        const char* effective_window_source = "none";
        if (device_window) {
            effective_window_source = "device_window";
        } else if (focus_window) {
            effective_window_source = "focus_window";
        }
        return {{"adapter", read32(stack, 8)}, {"device_type", read32(stack, 12)},
                {"focus_window_present", focus_window != 0}, {"device_window_present", device_window != 0},
                {"windows_match", focus_window != 0 && focus_window == device_window},
                {"effective_window_source", effective_window_source},
                {"behavior_flags", read32(stack, 20)}, {"back_buffer_width", read32(presentation, 0)},
                {"back_buffer_height", read32(presentation, 4)}, {"back_buffer_format", read32(presentation, 8)},
                {"back_buffer_count", read32(presentation, 12)}, {"swap_effect", read32(presentation, 24)},
                {"multisample_type", read32(presentation, 16)}, {"multisample_quality", read32(presentation, 20)},
                {"windowed", read32(presentation, 32) != 0}, {"auto_depth_stencil", read32(presentation, 36) != 0},
                {"auto_depth_stencil_format", read32(presentation, 40)}, {"flags", read32(presentation, 44)},
                {"fullscreen_refresh_rate_hz", read32(presentation, 48)}, {"presentation_interval", read32(presentation, 52)}};
    }

    static std::optional<D3d9Inputs> factory_inputs(std::string_view symbol, const X86ThreadState& thread,
                                                    const X86Memory& memory) {
        using pirates::x86_abi::read32;
        if (symbol == "CreateDevice") {
            return D3d9Inputs{"create_device_inputs", create_device_inputs(thread, memory)};
        }
        if (symbol == "GetAdapterModeCount") {
            const auto stack = memory.read(thread.esp, 4 * sizeof(std::uint32_t)); // Return, this, adapter, format.
            return D3d9Inputs{"get_adapter_mode_count_inputs",
                {{"adapter", read32(stack, 8)}, {"format", read32(stack, 12)}}};
        }
        if (symbol == "EnumAdapterModes") {
            const auto stack = memory.read(thread.esp, 6 * sizeof(std::uint32_t)); // Includes the output pointer.
            return D3d9Inputs{"enum_adapter_modes_inputs",
                {{"adapter", read32(stack, 8)}, {"format", read32(stack, 12)}, {"index", read32(stack, 16)}}};
        }
        if (symbol == "CheckDeviceFormat") {
            const auto stack = memory.read(thread.esp, 8 * sizeof(std::uint32_t)); // Return, this, six scalars.
            return D3d9Inputs{"check_device_format_inputs",
                {{"adapter", read32(stack, 8)}, {"device_type", read32(stack, 12)}, {"adapter_format", read32(stack, 16)},
                 {"usage", read32(stack, 20)}, {"resource_type", read32(stack, 24)}, {"check_format", read32(stack, 28)}}};
        }
        if (symbol == "CheckDepthStencilMatch") {
            const auto stack = memory.read(thread.esp, 7 * sizeof(std::uint32_t)); // Return, this, five scalars.
            return D3d9Inputs{"check_depth_stencil_match_inputs",
                {{"adapter", read32(stack, 8)}, {"device_type", read32(stack, 12)}, {"adapter_format", read32(stack, 16)},
                 {"render_target_format", read32(stack, 20)}, {"depth_stencil_format", read32(stack, 24)}}};
        }
        return std::nullopt;
    }

    static std::string_view optional_method(std::string_view interface_name, std::uint16_t slot) noexcept {
        if (interface_name == "IDirect3DTexture9" && slot == d3d9_get_surface_level_slot) {
            return "GetSurfaceLevel";
        }
        if (interface_name != "IDirect3DDevice9") {
            return {};
        }
        // IDirect3DDevice9 guest vtable slots; the thunk keeps optional methods ordinal until dispatch.
        switch (slot) {
        case 21: return "SetGammaRamp";
        case 22: return "GetGammaRamp";
        case 23: return "CreateTexture";
        case 26: return "CreateVertexBuffer";
        case 44: return "SetTransform";
        case 45: return "GetTransform";
        case 47: return "SetViewport";
        case 48: return "GetViewport";
        case 57: return "SetRenderState";
        case 65: return "SetTexture";
        case 67: return "SetTextureStageState";
        case 69: return "SetSamplerState";
        case 81: return "DrawPrimitive";
        case 83: return "DrawPrimitiveUP";
        case 89: return "SetFVF";
        case 100: return "SetStreamSource";
        default: return {};
        }
    }

    static std::optional<D3d9Inputs> device_inputs(std::string_view symbol, const X86ThreadState& thread,
                                                   const X86Memory& memory) {
        using pirates::x86_abi::read32;
        if (symbol == "SetGammaRamp" || symbol == "GetGammaRamp") {
            const bool set = symbol == "SetGammaRamp";
            const auto stack = memory.read(thread.esp, (set ? 5u : 4u) * sizeof(std::uint32_t));
            Json inputs{{"swap_chain", read32(stack, 8)}, {"ramp_present", read32(stack, set ? 16 : 12) != 0}};
            if (set) {
                inputs["flags"] = read32(stack, 12);
            }
            return D3d9Inputs{set ? "set_gamma_ramp_inputs" : "get_gamma_ramp_inputs", std::move(inputs)};
        }
        if (symbol == "CreateTexture") {
            const auto stack = memory.read(thread.esp, 10 * sizeof(std::uint32_t));
            return D3d9Inputs{"create_texture_inputs", {
                {"width", read32(stack, 8)}, {"height", read32(stack, 12)}, {"levels", read32(stack, 16)},
                {"usage", read32(stack, 20)}, {"format", read32(stack, 24)}, {"pool", read32(stack, 28)},
                {"output_present", read32(stack, 32) != 0}, {"shared_handle_present", read32(stack, 36) != 0},
            }};
        }
        if (symbol == "CreateVertexBuffer") {
            const auto stack = memory.read(thread.esp, 8 * sizeof(std::uint32_t));
            return D3d9Inputs{"create_vertex_buffer_inputs", {
                {"length", read32(stack, 8)}, {"usage", read32(stack, 12)}, {"fvf", read32(stack, 16)},
                {"pool", read32(stack, 20)}, {"output_present", read32(stack, 24) != 0},
                {"shared_handle_present", read32(stack, 28) != 0},
            }};
        }
        if (symbol == "SetStreamSource") {
            const auto stack = memory.read(thread.esp, 6 * sizeof(std::uint32_t));
            return D3d9Inputs{"set_stream_source_inputs", {
                {"stream", read32(stack, 8)}, {"buffer_present", read32(stack, 12) != 0},
                {"offset", read32(stack, 16)}, {"stride", read32(stack, 20)},
            }};
        }
        if (symbol == "DrawPrimitive") {
            const auto stack = memory.read(thread.esp, 5 * sizeof(std::uint32_t));
            return D3d9Inputs{"draw_primitive_inputs", {
                {"primitive_type", read32(stack, 8)}, {"start_vertex", read32(stack, 12)},
                {"primitive_count", read32(stack, 16)},
            }};
        }
        if (symbol == "DrawIndexedPrimitive") {
            const auto stack = memory.read(thread.esp, 8 * sizeof(std::uint32_t));
            return D3d9Inputs{"draw_indexed_primitive_inputs", {
                {"primitive_type", read32(stack, 8)}, {"base_vertex", static_cast<std::int32_t>(read32(stack, 12))},
                {"min_index", read32(stack, 16)}, {"vertex_count", read32(stack, 20)},
                {"start_index", read32(stack, 24)}, {"primitive_count", read32(stack, 28)},
            }};
        }
        if (symbol == "SetTexture") {
            const auto stack = memory.read(thread.esp, 4 * sizeof(std::uint32_t));
            return D3d9Inputs{"set_texture_inputs",
                {{"stage", read32(stack, 8)}, {"texture_present", read32(stack, 12) != 0}}};
        }
        if (symbol == "SetTransform" || symbol == "GetTransform") {
            const auto stack = memory.read(thread.esp, 4 * sizeof(std::uint32_t));
            return D3d9Inputs{symbol == "SetTransform" ? "set_transform_inputs" : "get_transform_inputs",
                {{"state", read32(stack, 8)}, {"matrix_present", read32(stack, 12) != 0}}};
        }
        if (symbol == "SetViewport" || symbol == "GetViewport") {
            const auto stack = memory.read(thread.esp, 3 * sizeof(std::uint32_t));
            const auto pointer = read32(stack, 8);
            const bool set = symbol == "SetViewport";
            Json inputs{{"viewport_present", pointer != 0}};
            if (set && pointer) {
                try {
                    static_assert(sizeof(D3DVIEWPORT9) == 24);
                    const auto viewport = memory.read(pointer, sizeof(D3DVIEWPORT9));
                    inputs["viewport"] = {
                        {"x", read32(viewport, offsetof(D3DVIEWPORT9, X))},
                        {"y", read32(viewport, offsetof(D3DVIEWPORT9, Y))},
                        {"width", read32(viewport, offsetof(D3DVIEWPORT9, Width))},
                        {"height", read32(viewport, offsetof(D3DVIEWPORT9, Height))},
                        {"min_z_bits", read32(viewport, offsetof(D3DVIEWPORT9, MinZ))},
                        {"max_z_bits", read32(viewport, offsetof(D3DVIEWPORT9, MaxZ))},
                    };
                } catch (const X86MemoryFault&) {
                    // Report pointer presence even when the input record is unreadable.
                }
            }
            return D3d9Inputs{set ? "set_viewport_inputs" : "get_viewport_inputs", std::move(inputs)};
        }
        if (symbol == "SetRenderState") {
            const auto stack = memory.read(thread.esp, 4 * sizeof(std::uint32_t));
            return D3d9Inputs{"set_render_state_inputs",
                {{"state", read32(stack, 8)}, {"value", read32(stack, 12)}}};
        }
        if (symbol == "SetTextureStageState" || symbol == "SetSamplerState") {
            const auto stack = memory.read(thread.esp, 5 * sizeof(std::uint32_t));
            const bool sampler = symbol == "SetSamplerState";
            return D3d9Inputs{sampler ? "set_sampler_state_inputs" : "set_texture_stage_state_inputs",
                {{sampler ? "sampler" : "stage", read32(stack, 8)},
                 {"state", read32(stack, 12)}, {"value", read32(stack, 16)}}};
        }
        if (symbol == "SetFVF") {
            const auto stack = memory.read(thread.esp, 3 * sizeof(std::uint32_t));
            return D3d9Inputs{"set_fvf_inputs", {{"fvf", read32(stack, 8)}}};
        }
        if (symbol == "DrawPrimitiveUP") {
            const auto stack = memory.read(thread.esp, 6 * sizeof(std::uint32_t));
            return D3d9Inputs{"draw_primitive_up_inputs",
                {{"primitive_type", read32(stack, 8)}, {"primitive_count", read32(stack, 12)},
                 {"vertices_present", read32(stack, 16) != 0}, {"vertex_stride", read32(stack, 20)}}};
        }
        return std::nullopt;
    }

    static void remember_caps(D3d9Return& call, const X86ThreadState& thread, const X86Memory& memory) {
        using pirates::x86_abi::read32;
        if (call.interface_name == "IDirect3D9") {
            const auto stack = memory.read(thread.esp, 5 * sizeof(std::uint32_t));
            call.caps_address = read32(stack, 16);
            call.inputs = D3d9Inputs{"get_device_caps_inputs",
                {{"adapter", read32(stack, 8)}, {"device_type", read32(stack, 12)},
                 {"output_present", call.caps_address != 0}}};
        } else if (call.interface_name == "IDirect3DDevice9") {
            const auto stack = memory.read(thread.esp, 3 * sizeof(std::uint32_t));
            call.caps_address = read32(stack, 8);
        }
    }

    static Json caps_outputs(std::span<const std::byte> caps) {
        using pirates::x86_abi::read32;
        return {{"device_type", read32(caps, offsetof(D3DCAPS9, DeviceType))},
                {"adapter_ordinal", read32(caps, offsetof(D3DCAPS9, AdapterOrdinal))},
                {"presentation_intervals", read32(caps, offsetof(D3DCAPS9, PresentationIntervals))},
                {"device_caps", read32(caps, offsetof(D3DCAPS9, DevCaps))},
                {"primitive_misc_caps", read32(caps, offsetof(D3DCAPS9, PrimitiveMiscCaps))},
                {"raster_caps", read32(caps, offsetof(D3DCAPS9, RasterCaps))},
                {"texture_caps", read32(caps, offsetof(D3DCAPS9, TextureCaps))},
                {"texture_filter_caps", read32(caps, offsetof(D3DCAPS9, TextureFilterCaps))},
                {"texture_address_caps", read32(caps, offsetof(D3DCAPS9, TextureAddressCaps))},
                {"max_texture_width", read32(caps, offsetof(D3DCAPS9, MaxTextureWidth))},
                {"max_texture_height", read32(caps, offsetof(D3DCAPS9, MaxTextureHeight))},
                {"max_texture_blend_stages", read32(caps, offsetof(D3DCAPS9, MaxTextureBlendStages))},
                {"max_simultaneous_textures", read32(caps, offsetof(D3DCAPS9, MaxSimultaneousTextures))},
                {"vertex_shader_version", read32(caps, offsetof(D3DCAPS9, VertexShaderVersion))},
                {"pixel_shader_version", read32(caps, offsetof(D3DCAPS9, PixelShaderVersion))}};
    }

    void remember_d3d9_call(const X86ThreadState& thread, const X86Memory& memory) noexcept {
        const auto identity = thunks.describe(thread.eip);
        if (!identity || identity->module != "d3d9.dll") {
            return;
        }
        const auto* named = std::get_if<std::string_view>(&identity->symbol);
        const auto symbol = named ? *named
            : optional_method(identity->interface_name, std::get<std::uint16_t>(identity->symbol));
        if (symbol.empty()) {
            return;
        }
        try {
            if (const auto continuation = checked_image_return(image, thread, memory)) {
                pending = D3d9Return{symbol, identity->interface_name, thread.eip, *continuation};
                if (symbol == "GetDeviceCaps") {
                    remember_caps(*pending, thread, memory);
                } else if (identity->interface_name == "IDirect3D9") {
                    pending->inputs = factory_inputs(symbol, thread, memory);
                } else if (identity->interface_name == "IDirect3DDevice9") {
                    pending->inputs = device_inputs(symbol, thread, memory);
                } else if (identity->interface_name == "IDirect3DTexture9" && symbol == "GetSurfaceLevel") {
                    pending->inputs = D3d9Inputs{"get_surface_level_inputs", d3d9_surface_level_inputs(thread, memory)};
                }
            }
        } catch (...) {
            // The dispatcher handles malformed guest frames independently of tracing.
        }
    }

    static void emit_d3d9_return(const D3d9Return& call, std::uint32_t eax, const X86Memory& memory) noexcept {
        try {
            Json event{{"event", "d3d9_call_return"}, {"module", "d3d9.dll"}, {"symbol", call.symbol},
                       {"eip", hex32(call.thunk)}, {"guest_return", hex32(call.continuation)}, {"result_eax", hex32(eax)}};
            if (!call.interface_name.empty()) {
                event["interface"] = call.interface_name;
            }
            if (call.inputs) {
                event[call.inputs->field] = call.inputs->values;
            }
            if (eax == S_OK && call.caps_address) {
                try {
                    static_assert(sizeof(D3DCAPS9) == 304);
                    event["get_device_caps_outputs"] = caps_outputs(memory.read(call.caps_address, sizeof(D3DCAPS9)));
                } catch (const X86MemoryFault&) {
                    // Preserve the call return independently of optional output metadata.
                }
            }
            TraceBuffer::write_bulk(trace_line(event));
        } catch (...) {
            // The trace sink must not change guest dispatch.
        }
    }

    void emit(const X86ThreadState& thread, const X86Memory& memory) noexcept {
        try {
            std::optional<std::uint32_t> guest_return;
            std::string_view module; // Of a calling guest DLL.
            try {
                guest_return = pirates::x86_abi::read32(memory.read(thread.esp, sizeof(std::uint32_t)));
                if (const auto* caller = guest_modules.find_containing(*guest_return)) { module = caller->name; }
            } catch (const X86MemoryFault&) {
                // Leave invalid frames to the ordinary thunk dispatcher.
            }
            const auto key = (std::uint64_t{module.empty() ? 0 : static_cast<std::uint32_t>(
                std::hash<std::string_view>{}(module)) | 1u} << 32) | thread.eip;
            lines.write(key, guest_return, [&] {
                auto event = describe_call(thread.eip);
                if (!module.empty()) { event["caller"] = module; }
                return event;
            });
        } catch (...) {
            // The trace sink must not change guest dispatch.
        }
    }

    Json describe_call(std::uint32_t address) const {
        Json event{{"event", "iat_call_enter"}, {"eip", hex32(address)}};
        auto identity = thunks.describe(address);
        if (!identity) {
            identity = DiagnosticDxDiag::describe(address);
        }
        if (!identity) {
            const auto imported = std::ranges::find(imports, address, &Pe32ImportThunk::guest_address);
            if (imported != imports.end()) {
                identity = pirates::Win32ThunkDescription{imported->module, imported->symbol};
            } else {
                const auto missing = std::ranges::find(unresolved, address,
                                                       &Pe32UnimplementedImport::guest_address);
                if (missing != unresolved.end()) {
                    identity = pirates::Win32ThunkDescription{missing->module, std::string_view(missing->symbol)};
                }
            }
        }
        if (identity) {
            event["module"] = identity->module;
            if (!identity->interface_name.empty()) {
                event["interface"] = identity->interface_name;
            }
            if (const auto* name = std::get_if<std::string_view>(&identity->symbol)) {
                event["symbol"] = *name;
            } else {
                event[identity->interface_name.empty() ? "ordinal" : "slot"] =
                    std::get<std::uint16_t>(identity->symbol);
            }
        }
        return event;
    }
};

std::vector<std::byte> read_target(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        throw std::runtime_error("Could not open the target PE32 file");
    }
    const auto size = stream.tellg();
    if (size <= 0 || static_cast<std::uint64_t>(size) > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("Invalid target PE32 file size");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("Could not read the target PE32 file");
    }
    return bytes;
}

std::string guest_ansi(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }
    if (value.size() > DiagnosticCpu::crt_arguments_size) {
        throw std::invalid_argument("Guest CRT argument or environment entry exceeds the arena");
    }
    const auto count = static_cast<int>(value.size());
    const int length = WideCharToMultiByte(CP_ACP, 0, value.data(), count, nullptr, 0, nullptr, nullptr);
    if (!length) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Encode guest CRT argument");
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_ACP, 0, value.data(), count, result.data(), length, nullptr, nullptr) != length) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Encode guest CRT argument");
    }
    return result;
}

std::uint32_t convert_guest_acp(X86ThreadState& thread, const X86Memory& memory,
                                std::span<const std::uint32_t> args) {
    const auto capacity = std::bit_cast<std::int32_t>(args[5]);
    if (!args[2] || !args[3] || capacity < 0 || (capacity && (!args[4] || args[2] == args[4]))) {
        thread.last_error = ERROR_INVALID_PARAMETER;
        return 0;
    }
    auto input = args[3] == UINT32_MAX ? memory.wide_string(args[2]) : std::wstring(args[3], L'\0');
    if (args[3] == UINT32_MAX) {
        input.push_back(L'\0');
    } else {
        const auto source = memory.read(args[2], 2 * input.size());
        std::memcpy(input.data(), source.data(), source.size());
    }
    const auto convert = [&](char* output, int size) {
        const auto saved_error = GetLastError();
        const auto written = ::WideCharToMultiByte(CP_ACP, 0, input.data(), static_cast<int>(input.size()), output, size,
                                                   nullptr, nullptr);
        const auto error = GetLastError();
        SetLastError(saved_error);
        return std::pair{written, error};
    };
    const auto [required, query_error] = convert(nullptr, 0);
    if (!required) {
        thread.last_error = query_error;
        return 0;
    }
    if (!capacity) {
        return static_cast<std::uint32_t>(required);
    }

    const auto limit = std::min(capacity, required);
    const auto output = memory.write(args[4], static_cast<std::size_t>(limit));
    // The native short-buffer path can write a prefix before reporting failure.
    std::vector<std::byte> staged(output.begin(), output.end());
    const auto [written, error] = convert(reinterpret_cast<char*>(staged.data()), limit);
    if (written || error == ERROR_INSUFFICIENT_BUFFER) {
        std::ranges::copy(staged, output.begin());
    }
    if (!written) {
        thread.last_error = error;
    }
    return static_cast<std::uint32_t>(written);
}

constexpr std::size_t message_trace_limit = 512;

std::string diagnostic_message_text(std::string_view value) {
    value = value.substr(0, message_trace_limit);
    if (value.empty()) {
        return {};
    }
    std::array<wchar_t, message_trace_limit> wide{};
    std::array<char, message_trace_limit * 4> utf8{};
    const auto saved_error = GetLastError();
    const auto units = MultiByteToWideChar(CP_ACP, 0, value.data(), static_cast<int>(value.size()),
                                          wide.data(), static_cast<int>(wide.size()));
    const auto size = units ? WideCharToMultiByte(CP_UTF8, 0, wide.data(), units, utf8.data(),
                                                  static_cast<int>(utf8.size()), nullptr, nullptr) : 0;
    SetLastError(saved_error);
    return size ? std::string(utf8.data(), static_cast<std::size_t>(size)) : std::string{};
}

std::string default_legacy_locale_name(LCID user_locale) {
    const auto get_part = [user_locale](LCTYPE part) -> std::wstring {
        std::array<wchar_t, 128> text{};
        const int length = GetLocaleInfoW(user_locale, part, text.data(), static_cast<int>(text.size()));
        return length > 1 ? std::wstring(text.data(), static_cast<std::size_t>(length - 1)) : std::wstring{};
    };
    const auto language = get_part(LOCALE_SENGLANGUAGE);
    const auto country = get_part(LOCALE_SENGCOUNTRY);
    auto code_page = get_part(LOCALE_IDEFAULTANSICODEPAGE);
    if (language.empty() || country.empty() || code_page.empty()) {
        return {};
    }
    if (code_page == L"0") {
        code_page = std::to_wstring(GetACP());
    }
    return guest_ansi(language + L"_" + country + L"." + code_page);
}

class DiagnosticLocale {
public:
    enum class Case { lower, upper };

    DiagnosticLocale(std::uint32_t address, std::span<std::byte> storage)
        : address_(address), storage_(storage), user_locale_(GetUserDefaultLCID()),
          native_(default_legacy_locale_name(user_locale_)) {}

    std::uint32_t set(std::uint32_t category, std::uint32_t request, const X86Memory& guest) {
        if (category > LC_TIME) {
            return 0;
        }
        auto selection = categories_;
        if (request) {
            const auto requested = guest.string(request);
            if (requested.empty() ? native_.empty() : requested != "C") {
                return 0;
            }
            if (category == LC_ALL) {
                selection.fill(requested.empty());
            } else {
                selection[category - 1] = requested.empty();
            }
        }
        const auto name = format(category, selection);
        if (name.size() >= storage_.size()) {
            return 0;
        }
        std::memcpy(storage_.data(), name.c_str(), name.size() + 1);
        categories_ = selection;
        return address_;
    }

    bool c_ctype() const noexcept { return !categories_[LC_CTYPE - 1]; }

    int compare_case_insensitive(std::string_view left, std::string_view right) {
        const auto* native = categories_[LC_CTYPE - 1] ? &native_case(Case::lower) : nullptr;
        const auto lower_at = [&](std::string_view text, std::size_t index) -> int {
            const auto byte = static_cast<unsigned char>(index < text.size() ? text[index] : '\0');
            return native ? (*native)[byte] : ascii_lower(byte);
        };
        const auto common = std::min(left.size(), right.size());
        for (std::size_t index = 0; index <= common; ++index) {
            const auto difference = lower_at(left, index) - lower_at(right, index);
            if (difference) {
                return native ? difference : (difference < 0 ? -1 : 1);
            }
        }
        return 0;
    }

    std::uint32_t lowercase_int(std::uint32_t value) {
        const auto byte = static_cast<unsigned char>(value);
        if (categories_[LC_CTYPE - 1]) {
            // Legacy MSVCR71 narrows signed aliases, including EOF, in ANSI LC_CTYPE.
            return native_case(Case::lower)[byte];
        }
        return value <= UINT8_MAX ? ascii_lower(byte) : value;
    }

    void map_string_case(const X86Memory& memory, std::uint32_t address, Case conversion) {
        const auto input = memory.string(address);
        const auto* native = categories_[LC_CTYPE - 1] ? &native_case(conversion) : nullptr;
        const auto map = [native, conversion](unsigned char byte) {
            return native ? (*native)[byte] : ascii_case(byte, conversion);
        };
        if (!native && std::ranges::none_of(input, [&](char character) {
                const auto byte = static_cast<unsigned char>(character);
                return map(byte) != byte;
            })) {
            return;
        }
        // The legacy ANSI-locale path writes back the whole string, including its terminator.
        const auto output = memory.write(address, input.size() + (native ? 1u : 0u));
        std::ranges::transform(input, output.begin(), [&](char character) {
            return std::byte{map(static_cast<unsigned char>(character))};
        });
        if (native) {
            output.back() = std::byte{};
        }
    }

    std::uint32_t parse_decimal_integer(std::string_view text) const {
        while (!text.empty() && is_space(static_cast<unsigned char>(text.front()))) {
            text.remove_prefix(1);
        }
        const bool negative = text.starts_with('-');
        if (negative || text.starts_with('+')) {
            text.remove_prefix(1);
        }
        std::uint32_t value = 0;
        for (const auto character : text) {
            if (character < '0' || character > '9') {
                break;
            }
            // MSVCR71 performs 32-bit arithmetic even for strings beyond the int range.
            value = value * 10u + static_cast<std::uint32_t>(character - '0');
        }
        return negative ? 0u - value : value;
    }

    std::optional<double> parse_decimal_double(std::string_view text) const {
        while (!text.empty() && is_space(static_cast<unsigned char>(text.front()))) {
            text.remove_prefix(1);
        }
        const bool negative = text.starts_with('-');
        if (negative || text.starts_with('+')) {
            text.remove_prefix(1);
        }
        if (text.empty()) {
            return 0.0;
        }
        char point = '.';
        if (categories_[LC_NUMERIC - 1]) {
            std::array<char, 2> decimal{};
            const auto saved_error = GetLastError();
            const auto length = GetLocaleInfoA(user_locale_, LOCALE_SDECIMAL, decimal.data(),
                                               static_cast<int>(decimal.size()));
            SetLastError(saved_error);
            if (length != 2 || (decimal[0] != '.' && decimal[0] != ',')) {
                return std::nullopt;
            }
            point = decimal[0];
        }
        const auto first = text.front();
        if (first != point && (first < '0' || first > '9')) {
            return 0.0;
        }
        std::string normalized;
        if (point != '.' || text.find_first_of("dD") != std::string_view::npos) {
            if (point != '.') {
                // A foreign decimal point is an ordinary prefix terminator.
                text = text.substr(0, text.find('.'));
            }
            normalized.assign(text);
            std::ranges::replace(normalized, point, '.');
            std::ranges::replace(normalized, 'd', 'e');
            std::ranges::replace(normalized, 'D', 'E');
            text = normalized;
        }
        double value{};
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        if (result.ec == std::errc::invalid_argument) {
            return 0.0;
        }
        // The legacy CRT rounds some subnormals differently and its return load sets DE.
        if (result.ec != std::errc{} || (value > 0.0 && value < std::numeric_limits<double>::min())) {
            return std::nullopt;
        }
        return negative ? -value : value;
    }

    std::uint32_t digit_mask(unsigned char character) const {
        constexpr std::uint32_t crt_digit_flag = 4;
        if (character < 0x80) {
            return character >= '0' && character <= '9' ? crt_digit_flag : 0u;
        }
        return native_character_has_type(character, C1_DIGIT) ? crt_digit_flag : 0u;
    }

    std::uint32_t space_mask(unsigned char character) const {
        constexpr std::uint32_t crt_space_flag = 8;
        return is_space(character) ? crt_space_flag : 0u;
    }

private:
    using Categories = std::array<bool, 5>;
    static_assert(LC_ALL == 0 && LC_COLLATE == 1 && LC_CTYPE == 2 && LC_MONETARY == 3 &&
                  LC_NUMERIC == 4 && LC_TIME == 5);

    static unsigned char ascii_lower(unsigned char byte) noexcept {
        return byte >= 'A' && byte <= 'Z' ? static_cast<unsigned char>(byte + ('a' - 'A')) : byte;
    }

    static unsigned char ascii_case(unsigned char byte, Case conversion) noexcept {
        if (conversion == Case::lower) {
            return ascii_lower(byte);
        }
        return byte >= 'a' && byte <= 'z' ? static_cast<unsigned char>(byte - ('a' - 'A')) : byte;
    }

    const std::array<unsigned char, 256>& native_case(Case conversion) {
        auto& cached = conversion == Case::lower ? native_lower_ : native_upper_;
        if (!cached) {
            auto& table = cached.emplace();
            const auto flags = conversion == Case::lower ? LCMAP_LOWERCASE : LCMAP_UPPERCASE;
            const auto saved_error = GetLastError();
            for (std::size_t index = 1; index < table.size(); ++index) {
                const auto byte = static_cast<unsigned char>(index);
                const auto input = static_cast<char>(byte);
                char converted{};
                const auto length = LCMapStringA(user_locale_, flags, &input, 1, &converted, 1);
                table[index] = length == 1 && converted ? static_cast<unsigned char>(converted) : ascii_case(byte, conversion);
            }
            SetLastError(saved_error);
        }
        return *cached;
    }

    bool is_space(unsigned char character) const {
        if (character < 0x80) {
            return character == ' ' || (character >= '\t' && character <= '\r');
        }
        return native_character_has_type(character, C1_SPACE);
    }

    bool native_character_has_type(unsigned char character, WORD mask) const {
        if (!categories_[LC_CTYPE - 1]) {
            return false;
        }
        const auto input = static_cast<char>(character);
        const auto saved_error = GetLastError();
        WORD type{};
        const bool classified = GetStringTypeA(user_locale_, CT_CTYPE1, &input, 1, &type) != FALSE;
        SetLastError(saved_error);
        return classified && (type & mask) != 0;
    }

    std::string format(std::uint32_t category, const Categories& selection) const {
        const auto label = [&](bool use_native) -> std::string_view {
            return use_native ? std::string_view(native_) : std::string_view("C");
        };
        if (category != LC_ALL) {
            return std::string(label(selection[category - 1]));
        }
        if (std::ranges::all_of(selection, [&](bool value) { return value == selection.front(); })) {
            return std::string(label(selection.front()));
        }
        constexpr std::array names{"LC_COLLATE=", ";LC_CTYPE=", ";LC_MONETARY=", ";LC_NUMERIC=", ";LC_TIME="};
        std::string result;
        for (std::size_t index = 0; index < selection.size(); ++index) {
            result.append(names[index]);
            result.append(label(selection[index]));
        }
        return result;
    }

    std::uint32_t address_;
    std::span<std::byte> storage_;
    LCID user_locale_;
    std::string native_;
    Categories categories_{};
    std::optional<std::array<unsigned char, 256>> native_lower_;
    std::optional<std::array<unsigned char, 256>> native_upper_;
};

void append_command_argument(std::wstring& line, std::wstring_view argument) {
    const bool quoted = argument.empty() || argument.find_first_of(L" \t") != std::wstring_view::npos;
    if (quoted) {
        line.push_back(L'"');
    }
    std::size_t slashes = 0;
    for (const auto character : argument) {
        if (character == L'\\') {
            ++slashes;
            continue;
        }
        line.append(character == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        line.push_back(character);
        slashes = 0;
    }
    line.append(quoted ? 2 * slashes : slashes, L'\\');
    if (quoted) {
        line.push_back(L'"');
    }
}

struct MainArguments {
    std::vector<std::string> argv;
    std::uint32_t environment;
    std::uint32_t command_line;
    std::uint32_t executable_path;
    std::uint32_t empty_string;
};

MainArguments prepare_main_arguments(const Options& options, const fs::path& target, std::uint32_t base,
                                     const X86Memory& memory) {
    using pirates::x86_abi::write32;
    constexpr auto word = sizeof(std::uint32_t);
    auto bytes = memory.write(base, DiagnosticCpu::crt_arguments_size);
    std::size_t cursor = (options.guest_environment.size() + 1) * word;
    if (cursor > bytes.size()) {
        throw std::invalid_argument("Guest CRT argument vectors exceed the arena");
    }
    const auto put_string = [&](std::wstring_view value) {
        const auto encoded = guest_ansi(value);
        if (encoded.size() >= bytes.size() - cursor) {
            throw std::invalid_argument("Guest CRT arguments and environment exceed the arena");
        }
        const auto address = base + static_cast<std::uint32_t>(cursor);
        std::memcpy(bytes.data() + cursor, encoded.c_str(), encoded.size() + 1);
        cursor += encoded.size() + 1;
        return address;
    };
    const auto executable_path = put_string(target.native());
    std::vector<std::string> argv{guest_ansi(target.native())};
    argv.reserve(options.guest_arguments.size() + 1);
    for (std::size_t index = 0; index < options.guest_environment.size(); ++index) {
        write32(bytes, index * word, put_string(options.guest_environment[index]));
    }
    write32(bytes, options.guest_environment.size() * word, 0);
    std::wstring command_line;
    append_command_argument(command_line, target.native());
    for (const auto& argument : options.guest_arguments) {
        argv.push_back(guest_ansi(argument));
        command_line.push_back(L' ');
        append_command_argument(command_line, argument);
    }
    return {std::move(argv), base, put_string(command_line), executable_path, put_string(L"")};
}

std::uint32_t copy_argument_vector(const std::vector<std::string>& argv, pirates::GuestHeap& heap,
                                   const X86Memory& memory) {
    constexpr auto word = sizeof(std::uint32_t);
    auto cursor = (argv.size() + 1) * word;
    auto size = cursor;
    for (const auto& arg : argv) {
        size += arg.size() + 1;
    }
    if (size > DiagnosticCpu::crt_heap_size) {
        return 0;
    }
    const auto allocation = heap.allocate(static_cast<std::uint32_t>(size));
    if (!allocation.address) {
        return 0;
    }
    const auto bytes = memory.write(allocation.address, size);
    for (std::size_t i = 0; i < argv.size(); ++i) {
        pirates::x86_abi::write32(bytes, i * word, allocation.address + static_cast<std::uint32_t>(cursor));
        std::memcpy(bytes.data() + cursor, argv[i].c_str(), argv[i].size() + 1);
        cursor += argv[i].size() + 1;
    }
    pirates::x86_abi::write32(bytes, argv.size() * word, 0);
    return allocation.address;
}

std::string normalized_module(std::string name) {
    std::ranges::transform(name, name.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return name;
}

using Symbol = std::pair<std::string, std::string>;
struct StubAbi {
    std::uint32_t stack_bytes;
    std::uint32_t eax;
};
using AbiTable = std::map<Symbol, StubAbi>;

std::uint32_t json_number(const Json& value, std::uint32_t max_value) {
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() > max_value) {
        throw std::runtime_error("Stub ABI value is outside its allowed range");
    }
    return value.get<std::uint32_t>();
}

AbiTable read_abi(const fs::path& path) {
    AbiTable table;
    if (path.empty()) {
        return table;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw std::runtime_error("Could not open the stub ABI JSON file");
    }
    const auto input = Json::parse(stream);
    if (!input.is_object()) {
        throw std::runtime_error("Stub ABI file must contain an object of modules");
    }
    for (const auto& [module, symbols] : input.items()) {
        if (module.empty() || !symbols.is_object()) {
            throw std::runtime_error("Invalid module in stub ABI file");
        }
        for (const auto& [symbol, descriptor] : symbols.items()) {
            const auto bytes = json_number(descriptor.at("stack_bytes"), 0xfffcu);
            const auto eax = descriptor.contains("eax") ?
                             json_number(descriptor.at("eax"), std::numeric_limits<std::uint32_t>::max()) : 0;
            if (symbol.empty() || bytes % 4 || !table.emplace(Symbol{normalized_module(module), symbol},
                                                               StubAbi{bytes, eax}).second) {
                throw std::runtime_error("Invalid or duplicate stub ABI declaration");
            }
        }
    }
    return table;
}

std::optional<StubAbi> decorated_abi(std::string_view symbol) {
    if (!symbol.starts_with('_')) {
        return std::nullopt;
    }
    const auto suffix = symbol.find('@');
    if (suffix == std::string_view::npos || suffix <= 1) {
        return std::nullopt;
    }
    const auto digits = symbol.substr(suffix + 1);
    std::uint32_t count{};
    const auto answer = std::from_chars(digits.data(), digits.data() + digits.size(), count);
    if (answer.ec != std::errc{} || answer.ptr != digits.data() + digits.size() || count > 0xfffcu || count % 4) {
        return std::nullopt;
    }
    return StubAbi{count, 0};
}

std::string cpp_string(std::string_view value) {
    std::string result = "\"";
    for (unsigned char c : value) {
        if (c == '"' || c == '\\') {
            result.push_back('\\');
            result.push_back(static_cast<char>(c));
        } else if (c >= 0x20 && c < 0x7f) {
            result.push_back(static_cast<char>(c));
        } else {
            result += std::format("\\{:03o}", c);
        }
    }
    result.push_back('"');
    return result;
}

constexpr Pe32ImportThunk set_crt_app_type{"msvcr71.dll", std::string_view("__set_app_type"), 0xf1100020};
constexpr Pe32ImportThunk get_crt_fmode{"msvcr71.dll", std::string_view("__p__fmode"), 0xf1100030};
constexpr Pe32ImportThunk get_crt_commode{"msvcr71.dll", std::string_view("__p__commode"), 0xf1100040};
constexpr Pe32ImportThunk set_crt_control_fp{"msvcr71.dll", std::string_view("_controlfp"), 0xf1100050};
constexpr Pe32ImportThunk set_crt_control87{"msvcr71.dll", std::string_view("_control87"), 0xf1100740};
constexpr Pe32ImportThunk run_crt_initializers{"msvcr71.dll", std::string_view("_initterm"), 0xf1100060};
constexpr Pe32ImportThunk register_crt_exit{"msvcr71.dll", std::string_view("_onexit"), 0xf1100080};
constexpr Pe32ImportThunk run_crt_exit{"msvcr71.dll", std::string_view("_cexit"), 0xf1100090};
constexpr Pe32ImportThunk get_crt_main_arguments{"msvcr71.dll", std::string_view("__getmainargs"), 0xf11000a0};
constexpr Pe32ImportThunk crt_memset{"msvcr71.dll", std::string_view("memset"), 0xf11000b0};
constexpr Pe32ImportThunk get_command_line{"kernel32.dll", std::string_view("GetCommandLineA"), 0xf11000c0};
constexpr Pe32ImportThunk crt_malloc{"msvcr71.dll", std::string_view("malloc"), 0xf11000d0};
constexpr Pe32ImportThunk crt_free{"msvcr71.dll", std::string_view("free"), 0xf11000e0};
constexpr Pe32ImportThunk crt_memmove{"msvcr71.dll", std::string_view("memmove"), 0xf11000f0};
constexpr Pe32ImportThunk crt_setlocale{"msvcr71.dll", std::string_view("setlocale"), 0xf1100100};
constexpr Pe32ImportThunk crt_string_construct{
    "msvcp71.dll", std::string_view("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ"),
    0xf1100110};
constexpr Pe32ImportThunk crt_delete_array{"msvcr71.dll", std::string_view("??_V@YAXPAX@Z"), 0xf1100120};
constexpr Pe32ImportThunk crt_is_mb_lead{"msvcr71.dll", std::string_view("_ismbblead"), 0xf1100130};
constexpr Pe32ImportThunk get_startup_info{"kernel32.dll", std::string_view("GetStartupInfoA"), 0xf1100140};
constexpr Pe32ImportThunk get_key_state{"user32.dll", std::string_view("GetKeyState"), 0xf1100150};
constexpr Pe32ImportThunk get_crt_argv{"msvcr71.dll", std::string_view("__p___argv"), 0xf1100160};
constexpr Pe32ImportThunk crt_strchr{"msvcr71.dll", std::string_view("strchr"), 0xf1100170};
constexpr Pe32ImportThunk crt_strrchr{"msvcr71.dll", std::string_view("strrchr"), 0xf1100180};
constexpr Pe32ImportThunk crt_strstr{"msvcr71.dll", std::string_view("strstr"), 0xf1100190};
constexpr Pe32ImportThunk load_icon{"user32.dll", std::string_view("LoadIconA"), 0xf11001a0};
constexpr Pe32ImportThunk load_library{"kernel32.dll", std::string_view("LoadLibraryA"), 0xf11001b0};
constexpr Pe32ImportThunk get_proc_address{"kernel32.dll", std::string_view("GetProcAddress"), 0xf11001c0};
constexpr Pe32ImportThunk free_library{"kernel32.dll", std::string_view("FreeLibrary"), 0xf11001d0};
constexpr Pe32ImportThunk get_module_file_name{"kernel32.dll", std::string_view("GetModuleFileNameA"), 0xf11001e0};
constexpr Pe32ImportThunk crt_stricmp{"msvcr71.dll", std::string_view("_stricmp"), 0xf11001f0};
constexpr Pe32ImportThunk get_file_version_info_size{"version.dll", std::string_view("GetFileVersionInfoSizeA"),
                                                    0xf1100200};
constexpr Pe32ImportThunk get_file_version_info{"version.dll", std::string_view("GetFileVersionInfoA"), 0xf1100210};
constexpr Pe32ImportThunk query_version_value{"version.dll", std::string_view("VerQueryValueA"), 0xf1100220};
constexpr Pe32ImportThunk crt_atoi{"msvcr71.dll", std::string_view("atoi"), 0xf1100230};
constexpr Pe32ImportThunk crt_isdigit{"msvcr71.dll", std::string_view("isdigit"), 0xf1100240};
constexpr Pe32ImportThunk crt_strncmp{"msvcr71.dll", std::string_view("strncmp"), 0xf1100250};
constexpr Pe32ImportThunk crt_vsprintf{"msvcr71.dll", std::string_view("vsprintf"), 0xf1100260};
constexpr Pe32ImportThunk crt_tolower{"msvcr71.dll", std::string_view("tolower"), 0xf1100270};
constexpr Pe32ImportThunk crt_delete_scalar{"msvcr71.dll", std::string_view("??3@YAXPAX@Z"), 0xf1100280};
constexpr Pe32ImportThunk crt_strlwr{"msvcr71.dll", std::string_view("_strlwr"), 0xf1100290};
constexpr Pe32ImportThunk crt_strupr{"msvcr71.dll", std::string_view("_strupr"), 0xf11002a0};
constexpr Pe32ImportThunk crt_isspace{"msvcr71.dll", std::string_view("isspace"), 0xf11002b0};
constexpr Pe32ImportThunk crt_atof{"msvcr71.dll", std::string_view("atof"), 0xf11002c0};
constexpr Pe32ImportThunk crt_qsort{"msvcr71.dll", std::string_view("qsort"), 0xf11002d0};
constexpr Pe32ImportThunk variant_init{"oleaut32.dll", std::uint16_t{8}, 0xf11002e0};
constexpr Pe32ImportThunk variant_clear{"oleaut32.dll", std::uint16_t{9}, 0xf11002f0};
constexpr Pe32ImportThunk sys_string_len{"oleaut32.dll", std::uint16_t{7}, 0xf1100300};
constexpr Pe32ImportThunk wide_char_to_multi_byte{"kernel32.dll", std::string_view("WideCharToMultiByte"), 0xf1100310};
constexpr Pe32ImportThunk crt_strncpy{"msvcr71.dll", std::string_view("strncpy"), 0xf1100320};
constexpr Pe32ImportThunk message_box{"user32.dll", std::string_view("MessageBoxA"), 0xf1100330};
constexpr std::string_view crt_string_destructor_name =
    "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ";
constexpr Pe32ImportThunk crt_string_destruct{"msvcp71.dll", crt_string_destructor_name, 0xf1100340};
constexpr Pe32ImportThunk send_input{"user32.dll", std::string_view("SendInput"), 0xf1100350};
constexpr Pe32ImportThunk crt_exit{"msvcr71.dll", std::string_view("exit"), 0xf1100360};
constexpr Pe32ImportThunk crt_ci_pow{"msvcr71.dll", std::string_view("_CIpow"), 0xf1100370};
constexpr Pe32ImportThunk crt_sprintf{"msvcr71.dll", std::string_view("sprintf"), 0xf1100380};
constexpr Pe32ImportThunk crt_vsnprintf{"msvcr71.dll", std::string_view("_vsnprintf"), 0xf1100390};
constexpr Pe32ImportThunk crt_string_construct_cstr{
    "msvcp71.dll", std::string_view("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z"),
    0xf11003a0};
constexpr Pe32ImportThunk crt_string_construct_copy{
    "msvcp71.dll", std::string_view("??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z"),
    0xf11003b0};
constexpr Pe32ImportThunk miles_startup{"mss32.dll", std::string_view("_AIL_startup@0"), 0xf11003c0};
constexpr Pe32ImportThunk miles_shutdown{"mss32.dll", std::string_view("_AIL_shutdown@0"), 0xf11003d0};
// The diagnostic DxDiag vtables occupy the 0x400 and 0x500 ranges.
constexpr Pe32ImportThunk miles_open_driver{"mss32.dll", std::string_view("_AIL_open_digital_driver@16"), 0xf1100600};
constexpr Pe32ImportThunk miles_close_driver{"mss32.dll", std::string_view("_AIL_close_digital_driver@4"), 0xf1100610};
constexpr Pe32ImportThunk miles_driver_config{"mss32.dll", std::string_view("_AIL_digital_configuration@16"), 0xf1100620};
constexpr Pe32ImportThunk miles_enumerate_providers{"mss32.dll", std::string_view("_AIL_enumerate_3D_providers@12"),
                                                  0xf1100630};
constexpr Pe32ImportThunk miles_open_provider{"mss32.dll", std::string_view("_AIL_open_3D_provider@4"), 0xf1100640};
constexpr Pe32ImportThunk miles_close_provider{"mss32.dll", std::string_view("_AIL_close_3D_provider@4"), 0xf1100650};
constexpr Pe32ImportThunk crt_msize{"msvcr71.dll", std::string_view("_msize"), 0xf1100660};
constexpr Pe32ImportThunk miles_allocate_2d{"mss32.dll", std::string_view("_AIL_allocate_sample_handle@4"), 0xf1100670};
constexpr Pe32ImportThunk miles_allocate_3d{"mss32.dll", std::string_view("_AIL_allocate_3D_sample_handle@4"), 0xf1100680};
constexpr Pe32ImportThunk miles_release_2d{"mss32.dll", std::string_view("_AIL_release_sample_handle@4"), 0xf1100690};
constexpr Pe32ImportThunk miles_release_3d{"mss32.dll", std::string_view("_AIL_release_3D_sample_handle@4"), 0xf11006a0};
constexpr Pe32ImportThunk miles_init_2d{"mss32.dll", std::string_view("_AIL_init_sample@4"), 0xf11006b0};
constexpr Pe32ImportThunk miles_status_2d{"mss32.dll", std::string_view("_AIL_sample_status@4"), 0xf11006c0};
constexpr Pe32ImportThunk miles_status_3d{"mss32.dll", std::string_view("_AIL_3D_sample_status@4"), 0xf11006d0};
constexpr Pe32ImportThunk miles_rate_2d{"mss32.dll", std::string_view("_AIL_sample_playback_rate@4"), 0xf11006e0};
constexpr Pe32ImportThunk miles_open_stream{"mss32.dll", std::string_view("_AIL_open_stream@12"), 0xf11006f0};
constexpr Pe32ImportThunk miles_close_stream{"mss32.dll", std::string_view("_AIL_close_stream@4"), 0xf1100700};
constexpr Pe32ImportThunk miles_stream_ms{"mss32.dll", std::string_view("_AIL_stream_ms_position@12"), 0xf1100710};
constexpr Pe32ImportThunk miles_open_listener{"mss32.dll", std::string_view("_AIL_open_3D_listener@4"), 0xf1100720};
constexpr Pe32ImportThunk miles_close_listener{"mss32.dll", std::string_view("_AIL_close_3D_listener@4"), 0xf1100730};
constexpr std::size_t crt_string_object_size = 28;
constexpr std::uint32_t crt_string_buffer_offset = 4;
constexpr std::uint32_t crt_string_size_offset = 20;
constexpr std::uint32_t crt_string_capacity_offset = 24;
constexpr std::uint32_t crt_string_inline_capacity = 15;

struct CrtStringStorage {
    std::uint32_t owner;
    std::uint32_t capacity;
};

class DiagnosticMilesLifecycle {
public:
    using SampleKind = pirates::Win32MilesSampleKind;

    DiagnosticMilesLifecycle(DiagnosticCpu& cpu, Win32Media& media, const Win32Thunks& files)
        : cpu_(cpu), media_(media), files_(files) {
        stream_order_.reserve(pirates::win32_miles_sample_capacity);
    }

    void startup(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        if (started_) {
            return complete(thread, memory, 0, 0);
        }
        begin(thread, memory, Operation::startup, {&timer_pool_, &service_pool_});
    }

    void shutdown(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        if (!started_) {
            return complete(thread, memory, 0, 0);
        }
        retire_driver_resources(thread, memory, Operation::shutdown,
                                {&provider_, &output_pool_, &sample_pool_, &mix_pool_, &driver_, &timer_pool_,
                                 &service_pool_, &shared_driver_cache_});
    }

    void open_driver(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto rejected = thread;
        bool supported = false;
        pirates::x86_abi::stdcall(rejected, memory, 4, [&](auto args) {
            supported = args[0] == rate && args[1] == bits && args[2] == channels && !args[3];
            return 0u;
        });
        if (!supported || !started_ || driver_.address) {
            thread = rejected;
            return;
        }
        begin(thread, memory, Operation::open,
              {&driver_, &sample_pool_, &mix_pool_, &output_pool_, &shared_driver_cache_});
    }

    void close_driver(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto closed = thread;
        std::uint32_t handle{};
        pirates::x86_abi::stdcall(closed, memory, 1, [&](auto args) {
            handle = args[0];
            return 0u;
        });
        if (!handle || handle != driver_.address) {
            thread = closed;
            return;
        }
        retire_driver_resources(thread, memory, Operation::close,
                                {&provider_, &output_pool_, &sample_pool_, &mix_pool_, &driver_});
    }

    void driver_config(X86ThreadState& thread, const X86Memory& memory) const {
        pirates::x86_abi::stdcall(thread, memory, 4, [&](auto args) {
            const auto format = media_.miles_digital_driver_format(args[0]);
            if (!format) {
                return 0u;
            }
            constexpr char name[] = "DirectSound - MSS Mixer";
            const auto rate_out = args[1] ? memory.write(args[1], sizeof(std::uint32_t)) : std::span<std::byte>{};
            const auto format_out = args[2] ? memory.write(args[2], sizeof(std::uint32_t)) : std::span<std::byte>{};
            const auto name_out = args[3] ? memory.write(args[3], sizeof(name)) : std::span<std::byte>{};
            if (!rate_out.empty()) {
                pirates::x86_abi::write32(rate_out, 0, format->rate);
            }
            if (!format_out.empty()) {
                constexpr std::uint32_t format_flags = 3; // Miles 16-bit stereo PCM.
                pirates::x86_abi::write32(format_out, 0, format_flags);
            }
            if (!name_out.empty()) {
                std::memcpy(name_out.data(), name, sizeof(name));
            }
            return 1u;
        });
    }

    void enumerate_providers(X86ThreadState& thread, const X86Memory& memory) const {
        pirates::x86_abi::stdcall(thread, memory, 3, [&](auto args) {
            const auto cursor = memory.write(args[0], sizeof(std::uint32_t));
            const auto found = !pirates::x86_abi::read32(cursor) &&
                media_.miles_digital_driver_format(driver_.address).has_value();
            const auto provider = memory.write(args[1], sizeof(std::uint32_t));
            const auto name = found ? memory.write(args[2], sizeof(std::uint32_t)) : std::span<std::byte>{};
            const auto name_address = found ? media_.miles_fast_2d_provider_name(memory) : 0u;
            const auto next = found ? fast_2d_provider : 0u;
            pirates::x86_abi::write32(cursor, 0, next);
            pirates::x86_abi::write32(provider, 0, next);
            if (found) {
                pirates::x86_abi::write32(name, 0, name_address);
            }
            return found ? 1u : 0u;
        });
    }

    void open_provider(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto rejected = thread;
        bool supported = false;
        pirates::x86_abi::stdcall(rejected, memory, 1, [&](auto args) {
            supported = args[0] == fast_2d_provider && media_.miles_digital_driver_format(driver_.address).has_value();
            return supported ? 2u : 4u;
        });
        if (!supported || provider_.address) {
            thread = rejected;
            return;
        }
        begin(thread, memory, Operation::open_provider, {&provider_});
    }

    void close_provider(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto closed = thread;
        bool supported = false;
        pirates::x86_abi::stdcall(closed, memory, 1, [&](auto args) {
            supported = args[0] == fast_2d_provider;
            return 1u;
        });
        if (!supported || !provider_.address) {
            thread = closed;
            return;
        }
        retire_driver_resources(thread, memory, Operation::close_provider, {&provider_});
    }

    void allocate_sample(X86ThreadState& thread, const X86Memory& memory, SampleKind kind) {
        require_idle();
        if (kind == SampleKind::ordinary) {
            pirates::x86_abi::stdcall(thread, memory, 1, [&](auto args) {
                return media_.allocate_miles_2d_sample(args[0]);
            });
            return;
        }
        auto rejected = thread;
        bool supported = false;
        pirates::x86_abi::stdcall(rejected, memory, 1, [&](auto args) {
            supported = args[0] == fast_2d_provider && provider_.address;
            return 0u;
        });
        if (!supported) {
            thread = rejected;
            return;
        }
        begin(thread, memory, Operation::allocate_sample, {&pending_sample_});
    }

    void release_sample(X86ThreadState& thread, const X86Memory& memory, SampleKind kind) {
        require_idle();
        if (kind == SampleKind::ordinary) {
            pirates::x86_abi::stdcall(thread, memory, 1, [&](auto args) {
                return static_cast<std::uint32_t>(media_.release_miles_sample(driver_.address, args[0], kind));
            });
            return;
        }
        auto rejected = thread;
        std::uint32_t handle{};
        pirates::x86_abi::stdcall(rejected, memory, 1, [&](auto args) {
            handle = args[0];
            return 0u;
        });
        if (!media_.miles_sample_state(driver_.address, handle, kind)) {
            thread = rejected;
            return;
        }
        pending_sample_.address = handle;
        begin(thread, memory, Operation::release_sample, {&pending_sample_});
    }

    void init_sample(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        pirates::x86_abi::stdcall(thread, memory, 1, [&](auto args) {
            return static_cast<std::uint32_t>(media_.init_miles_2d_sample(driver_.address, args[0]));
        });
    }

    void sample_value(X86ThreadState& thread, const X86Memory& memory, SampleKind kind, bool playback_rate) const {
        pirates::x86_abi::stdcall(thread, memory, 1, [&](auto args) -> std::uint32_t {
            const auto state = media_.miles_sample_state(driver_.address, args[0], kind);
            if (!state) {
                return 0;
            }
            return playback_rate ? state->playback_rate.value_or(0) : state->status;
        });
    }

    void open_stream(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto rejected = thread;
        std::optional<std::string_view> path;
        pirates::x86_abi::stdcall(rejected, memory, 3, [&](auto args) {
            if (driver_.address && args[0] == driver_.address && !args[2]) {
                path = memory.string(args[1]);
            }
            return 0u;
        });
        if (!path) {
            thread = rejected;
            return;
        }

        auto wave = files_.read_sandbox_file(*path, pirates::win32_miles_max_wave_bytes);
        const auto info = wave ? pirates::inspect_miles_pcm_wave(*wave) : std::nullopt;
        if (wave && !info) {
            thread = rejected;
            thread.last_error = ERROR_INVALID_DATA;
            return;
        }
        if (info && (info->format.rate != rate || info->format.channels != 1 || info->format.bits != bits)) {
            thread = rejected;
            thread.last_error = ERROR_NOT_SUPPORTED;
            return;
        }
        pending_stream_ = std::make_unique<Stream>();
        if (!info) {
            pending_stream_error_ = ERROR_FILE_NOT_FOUND;
            begin(thread, memory, Operation::open_stream_header, {&pending_stream_->handle});
            return;
        }
        pending_stream_error_ = ERROR_SUCCESS;
        pending_stream_->wave = std::move(*wave);
        if (info->data_bytes >= stream_buffer_threshold) {
            for (auto& buffer : pending_stream_->buffers) {
                buffer.bytes = stream_buffer_bytes;
            }
        } else {
            pending_stream_->buffers.front().bytes = info->data_bytes;
        }
        begin(thread, memory, Operation::open_stream_header, {&pending_stream_->handle, &pending_stream_->metadata});
    }

    void close_stream(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto rejected = thread;
        std::uint32_t handle{};
        pirates::x86_abi::stdcall(rejected, memory, 1, [&](auto args) {
            handle = args[0];
            return 0u;
        });
        const auto stream = streams_.find(handle);
        if (stream == streams_.end()) {
            thread = rejected;
            return;
        }
        if (!media_.close_miles_pcm_stream(driver_.address, handle)) {
            throw std::logic_error("Miles stream lost its PCM state");
        }
        closing_stream_ = handle;
        const auto pools = stream->second->release_order();
        begin(thread, memory, Operation::close_stream, Sequence(pools.begin(), pools.end()));
    }

    void stream_milliseconds(X86ThreadState& thread, const X86Memory& memory) const {
        pirates::x86_abi::stdcall(thread, memory, 3, [&](auto args) {
            const auto info = media_.miles_pcm_stream_info(driver_.address, args[0]);
            if (info) {
                const auto total = args[1] ? memory.write(args[1], sizeof(std::uint32_t)) : std::span<std::byte>{};
                const auto position = args[2] ? memory.write(args[2], sizeof(std::uint32_t)) : std::span<std::byte>{};
                const auto bytes_per_second = std::uint64_t{info->format.rate} * info->format.frame_bytes();
                if (!total.empty()) {
                    const auto duration = (std::uint64_t{info->data_bytes} * 1000 + bytes_per_second / 2) /
                                          bytes_per_second;
                    pirates::x86_abi::write32(total, 0, static_cast<std::uint32_t>(duration));
                }
                if (!position.empty()) {
                    pirates::x86_abi::write32(position, 0, 0);
                }
            }
            return 0u;
        });
    }

    void open_listener(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto rejected = thread;
        bool supported = false;
        pirates::x86_abi::stdcall(rejected, memory, 1, [&](auto args) {
            supported = args[0] == fast_2d_provider && provider_.address;
            return 0u;
        });
        if (!supported) {
            thread = rejected;
            return;
        }
        begin(thread, memory, Operation::open_listener, {&pending_listener_});
    }

    void close_listener(X86ThreadState& thread, const X86Memory& memory) {
        require_idle();
        auto rejected = thread;
        std::uint32_t handle{};
        pirates::x86_abi::stdcall(rejected, memory, 1, [&](auto args) {
            handle = args[0];
            return 1u;
        });
        const auto live = media_.miles_listener_allocations(driver_.address);
        if (std::ranges::find(live, handle) == live.end()) {
            thread = rejected;
            return;
        }
        pending_listener_.address = handle;
        begin(thread, memory, Operation::close_listener, {&pending_listener_});
    }

private:
    enum class Operation {
        none, startup, shutdown, open, close, open_provider, close_provider,
        allocate_sample, discard_sample, release_sample, open_stream_header, open_stream_buffers,
        discard_stream, close_stream, open_listener, close_listener
    };
    enum class PoolKind { lifecycle, positional_sample, listener };
    struct Pool {
        std::uint32_t bytes;
        std::uint32_t address{};
        PoolKind kind{PoolKind::lifecycle};
    };
    struct Stream {
        Pool handle{272};
        Pool metadata{16};
        std::array<Pool, 3> buffers{};
        std::vector<std::byte> wave;

        std::array<Pool*, 5> release_order() {
            return {&buffers[0], &buffers[1], &buffers[2], &metadata, &handle};
        }
    };
    static constexpr auto voice_capacity = pirates::win32_miles_sample_capacity;
    using Sequence = std::vector<Pool*>;
    static constexpr std::uint32_t rate = 22050;
    static constexpr std::uint16_t bits = 16;
    static constexpr std::uint16_t channels = 2;
    static constexpr std::uint32_t primary_ring_bytes = 32768;
    static constexpr std::uint32_t fast_2d_provider = 21;
    static constexpr std::uint32_t positional_sample_bytes = 40;
    static constexpr std::uint32_t stream_buffer_bytes = 16384;
    static constexpr std::uint32_t stream_buffer_threshold = 61440;
    static constexpr std::uint32_t listener_bytes = 40;

    void require_idle() const {
        if (operation_ != Operation::none) {
            throw std::runtime_error("Reentrant Miles lifecycle call during a guest memory callback");
        }
    }

    static void complete(X86ThreadState& thread, const X86Memory& memory, std::size_t arity, std::uint32_t result) {
        pirates::x86_abi::stdcall(thread, memory, arity, [result](auto) { return result; });
    }

    void close_media_driver() {
        if (driver_.address && !media_.close_miles_digital_driver(driver_.address)) {
            throw std::logic_error("Miles digital driver lost its PCM state");
        }
    }

    void retire_driver_resources(X86ThreadState& thread, const X86Memory& memory, Operation operation,
                                 const Sequence& driver_pools) {
        const auto samples = media_.miles_3d_sample_allocations(driver_.address);
        const auto listeners = media_.miles_listener_allocations(driver_.address);
        Sequence release_order;
        release_order.reserve(stream_order_.size() * 5 + samples.size() + listeners.size() + driver_pools.size());
        if (operation != Operation::close_provider) {
            for (auto stream = stream_order_.rbegin(); stream != stream_order_.rend(); ++stream) {
                const auto pools = streams_.at(*stream)->release_order();
                release_order.insert(release_order.end(), pools.begin(), pools.end());
            }
        }
        for (std::size_t slot = 0; slot < samples.size(); ++slot) {
            const auto address = samples[slot];
            if (address) {
                retiring_samples_[slot] = {positional_sample_bytes, address, PoolKind::positional_sample};
                release_order.push_back(&retiring_samples_[slot]);
            }
        }
        retiring_listeners_.clear();
        retiring_listeners_.reserve(listeners.size());
        for (const auto address : listeners) {
            retiring_listeners_.push_back({listener_bytes, address, PoolKind::listener});
            release_order.push_back(&retiring_listeners_.back());
        }
        release_order.insert(release_order.end(), driver_pools.begin(), driver_pools.end());
        if (operation != Operation::close_provider) {
            close_media_driver();
        }
        begin(thread, memory, operation, std::move(release_order));
    }

    void begin(X86ThreadState& thread, const X86Memory& memory, Operation operation, Sequence pools) {
        operation_ = operation;
        sequence_ = std::move(pools);
        next_pool_ = 0;
        invoke_next(thread, memory);
    }

    void invoke_next(X86ThreadState& thread, const X86Memory& memory) {
        const bool allocate = operation_ == Operation::startup || operation_ == Operation::open ||
            operation_ == Operation::open_provider || operation_ == Operation::allocate_sample ||
            operation_ == Operation::open_stream_header || operation_ == Operation::open_stream_buffers ||
            operation_ == Operation::open_listener;
        while (next_pool_ < sequence_.size()) {
            auto* pool = sequence_[next_pool_++];
            if (!pool || !pool->bytes || allocate == (pool->address != 0)) {
                continue;
            }
            const auto hooks = media_.miles_memory_hooks();
            cpu_.begin_stdcall_callback(thread, memory, allocate ? hooks.allocate : hooks.release,
                allocate ? pool->bytes : pool->address,
                [this, pool, allocate](X86ThreadState& returned, const X86Memory& guest) {
                    if (allocate) {
                        record_allocation(*pool, returned.eax, guest);
                    } else {
                        if (pool->kind == PoolKind::positional_sample &&
                            (operation_ == Operation::release_sample || operation_ == Operation::close_provider) &&
                            !media_.release_miles_sample(driver_.address, pool->address, SampleKind::positional)) {
                            throw std::logic_error("Miles 3D sample lost its live voice slot");
                        }
                        if (operation_ == Operation::close_listener &&
                            !media_.release_miles_listener(driver_.address, pool->address)) {
                            throw std::logic_error("Miles listener lost its live wrapper");
                        }
                        pool->address = 0;
                    }
                    invoke_next(returned, guest);
                });
            return;
        }
        finish(thread, memory);
    }

    void record_allocation(Pool& pool, std::uint32_t address, const X86Memory& memory) {
        const pirates::X86FaultAccess access{X86MemoryAccess::write, address, pool.bytes};
        const bool is_stream = operation_ == Operation::open_stream_header || operation_ == Operation::open_stream_buffers;
        if (!address) {
            const auto detail = operation_ == Operation::startup ? "Miles startup allocator returned null" :
                operation_ == Operation::open_provider ? "Miles provider allocator returned null" :
                operation_ == Operation::open_listener ? "Miles listener allocator returned null" :
                is_stream ? "Miles stream allocator returned null" :
                "Miles driver allocator returned null";
            throw X86MemoryFault(detail, access);
        }
        static_cast<void>(memory.write(address, pool.bytes));
        const std::array existing{&timer_pool_, &service_pool_, &driver_, &sample_pool_,
                                  &mix_pool_, &output_pool_, &shared_driver_cache_, &provider_};
        const auto overlaps_range = [&](std::uint32_t active_address, std::uint32_t active_bytes) {
            return active_address && std::uint64_t{active_address} + active_bytes > address &&
                std::uint64_t{address} + pool.bytes > active_address;
        };
        const auto overlaps_pool = [&](const Pool* active) {
            return overlaps_range(active->address, active->bytes);
        };
        const auto overlaps_stream = [&](Stream& stream) {
            return std::ranges::any_of(stream.release_order(), overlaps_pool);
        };
        if (std::ranges::any_of(existing, overlaps_pool) ||
            std::ranges::any_of(streams_, [&](const auto& entry) { return overlaps_stream(*entry.second); }) ||
            (pending_stream_ && overlaps_stream(*pending_stream_)) ||
            std::ranges::any_of(media_.miles_3d_sample_allocations(driver_.address), [&](std::uint32_t sample) {
                return overlaps_range(sample, positional_sample_bytes);
            }) ||
            std::ranges::any_of(media_.miles_listener_allocations(driver_.address), [&](std::uint32_t listener) {
                return overlaps_range(listener, listener_bytes);
            })) {
            const auto detail = operation_ == Operation::startup ? "Miles startup allocator returned overlapping pools" :
                operation_ == Operation::open_provider ? "Miles provider allocator returned overlapping pools" :
                operation_ == Operation::open_listener ? "Miles listener allocator returned overlapping pools" :
                is_stream ? "Miles stream allocator returned overlapping pools" :
                "Miles driver allocator returned overlapping pools";
            throw X86MemoryFault(detail, access);
        }
        pool.address = address;
    }

    void discard_stream(X86ThreadState& thread, const X86Memory& memory) {
        const auto pools = pending_stream_->release_order();
        begin(thread, memory, Operation::discard_stream, Sequence(pools.begin(), pools.end()));
    }

    void begin_stream_buffers(X86ThreadState& thread, const X86Memory& memory) {
        if (pending_stream_error_ || !media_.miles_pcm_stream_slot_available(driver_.address)) {
            return discard_stream(thread, memory);
        }
        auto& buffers = pending_stream_->buffers;
        begin(thread, memory, Operation::open_stream_buffers, {&buffers[0], &buffers[1], &buffers[2]});
    }

    void publish_stream(X86ThreadState& thread, const X86Memory& memory) {
        const auto handle = pending_stream_->handle.address;
        const auto [entry, inserted] = streams_.try_emplace(handle);
        if (!inserted) {
            throw std::logic_error("Miles stream allocator reused a live handle");
        }
        bool opened{};
        try {
            opened = media_.open_miles_pcm_stream(driver_.address, handle, pending_stream_->wave);
        } catch (...) {
            streams_.erase(entry);
            throw;
        }
        if (!opened) {
            streams_.erase(entry);
            return discard_stream(thread, memory);
        }
        std::vector<std::byte>{}.swap(pending_stream_->wave);
        entry->second = std::move(pending_stream_);
        stream_order_.push_back(handle);
        complete(thread, memory, 3, handle);
        thread.last_error = ERROR_SUCCESS;
    }

    void finish(X86ThreadState& thread, const X86Memory& memory) {
        switch (std::exchange(operation_, Operation::none)) {
        case Operation::startup:
            started_ = true;
            complete(thread, memory, 0, 1);
            return;
        case Operation::shutdown:
            started_ = false;
            streams_.clear();
            stream_order_.clear();
            complete(thread, memory, 0, 1);
            return;
        case Operation::open:
            media_.open_miles_digital_driver(driver_.address, {rate, channels, bits}, primary_ring_bytes,
                                             output_pool_.address);
            complete(thread, memory, 4, driver_.address);
            return;
        case Operation::close:
            streams_.clear();
            stream_order_.clear();
            complete(thread, memory, 1, 0);
            return;
        case Operation::open_provider:
            media_.set_miles_fast_2d_provider(driver_.address, provider_.address);
            complete(thread, memory, 1, 0);
            return;
        case Operation::close_provider:
            media_.set_miles_fast_2d_provider(driver_.address, 0);
            complete(thread, memory, 1, 1);
            return;
        case Operation::allocate_sample:
            if (media_.register_miles_3d_sample(driver_.address, pending_sample_.address)) {
                complete(thread, memory, 1, std::exchange(pending_sample_.address, 0u));
            } else {
                begin(thread, memory, Operation::discard_sample, {&pending_sample_});
            }
            return;
        case Operation::discard_sample:
            complete(thread, memory, 1, 0);
            return;
        case Operation::release_sample:
            complete(thread, memory, 1, 1);
            return;
        case Operation::open_stream_header:
            begin_stream_buffers(thread, memory);
            return;
        case Operation::open_stream_buffers:
            publish_stream(thread, memory);
            return;
        case Operation::discard_stream:
            pending_stream_.reset();
            complete(thread, memory, 3, 0);
            thread.last_error = pending_stream_error_;
            return;
        case Operation::close_stream:
            streams_.erase(closing_stream_);
            std::erase(stream_order_, closing_stream_);
            complete(thread, memory, 1, 1);
            return;
        case Operation::open_listener:
            if (!media_.register_miles_listener(driver_.address, pending_listener_.address)) {
                throw std::logic_error("Miles listener could not register its wrapper");
            }
            complete(thread, memory, 1, std::exchange(pending_listener_.address, 0u));
            return;
        case Operation::close_listener:
            complete(thread, memory, 1, 1);
            return;
        case Operation::none:
            throw std::logic_error("Missing Miles memory operation");
        }
    }

    DiagnosticCpu& cpu_;
    Win32Media& media_;
    const Win32Thunks& files_;
    // Sizes and allocation order are from the installed 6.6a DLL's observed stereo PCM profile.
    Pool timer_pool_{37888};
    Pool service_pool_{19200};
    Pool driver_{884};
    Pool sample_pool_{1440};
    Pool mix_pool_{58640};
    Pool output_pool_{43520};
    Pool shared_driver_cache_{448};
    Pool provider_{252};
    Pool pending_sample_{positional_sample_bytes, 0, PoolKind::positional_sample};
    Pool pending_listener_{listener_bytes, 0, PoolKind::listener};
    std::array<Pool, voice_capacity> retiring_samples_{};
    std::vector<Pool> retiring_listeners_;
    std::map<std::uint32_t, std::unique_ptr<Stream>> streams_;
    std::vector<std::uint32_t> stream_order_;
    std::unique_ptr<Stream> pending_stream_;
    std::uint32_t pending_stream_error_{};
    std::uint32_t closing_stream_{};
    Sequence sequence_{};
    std::size_t next_pool_{};
    Operation operation_{Operation::none};
    bool started_{};
};

template <typename Plan>
void complete_input_enumeration(X86ThreadState& thread, const X86Memory& memory, std::uint32_t result) {
    pirates::x86_abi::stdcall(thread, memory, Plan::argument_count, [result](auto) { return result; });
}

template <typename Plan>
void invoke_input_enum_callback(DiagnosticCpu& cpu, X86ThreadState& thread, const X86Memory& memory,
                                std::shared_ptr<const Plan> plan, std::size_t index) {
    cpu.begin_stdcall_callback(thread, memory, plan->callback, plan->record(index), plan->reference,
        [&cpu, plan, index](X86ThreadState& completed, const X86Memory& guest) {
            const auto next = index + 1;
            if (!completed.eax || next == plan->count) {
                complete_input_enumeration<Plan>(completed, guest, plan->status);
                return;
            }
            invoke_input_enum_callback(cpu, completed, guest, plan, next);
        });
}

template <typename Plan>
bool begin_input_enumeration(DiagnosticCpu& cpu, X86ThreadState& thread, const X86Memory& memory, Plan plan) {
    if (plan.status == static_cast<std::uint32_t>(E_NOTIMPL)) {
        return false;
    }
    if (plan.count) {
        invoke_input_enum_callback(cpu, thread, memory, std::make_shared<const Plan>(std::move(plan)), 0);
    } else {
        complete_input_enumeration<Plan>(thread, memory, plan.status);
    }
    return true;
}

constexpr std::size_t version_fixed_offset = 40;
constexpr std::size_t version_fixed_end = version_fixed_offset + sizeof(VS_FIXEDFILEINFO);
constexpr std::uint32_t version_ansi_marker = 0x58324546; // FE2X
constexpr std::uint32_t guest_startup_info_size = 68;
constexpr std::uint32_t crt_fmode_offset = 0;
constexpr std::uint32_t crt_commode_offset = 4;
constexpr std::uint32_t crt_locale_offset = 8;
constexpr std::size_t crt_locale_capacity = 2048;
constexpr std::uint32_t crt_argv_offset = crt_locale_offset + crt_locale_capacity;

std::uint32_t compare_guest_prefix(const X86Memory& memory, std::uint32_t left, std::uint32_t right,
                                   std::uint32_t count) {
    const auto read_byte = [&](std::uint32_t base, std::uint32_t offset) {
        if (offset > UINT32_MAX - base) {
            throw X86MemoryFault("Guest strncmp input crosses the x86 address limit",
                                 {X86MemoryAccess::read, base, std::size_t{offset} + 1});
        }
        return std::to_integer<unsigned char>(memory.read(base + offset, 1).front());
    };
    for (std::uint32_t offset = 0; offset < count; ++offset) {
        const auto left_byte = read_byte(left, offset);
        const auto right_byte = read_byte(right, offset);
        if (left_byte != right_byte) {
            return left_byte < right_byte ? UINT32_MAX : 1u;
        }
        if (!left_byte) {
            break;
        }
    }
    return 0;
}

std::uint32_t copy_guest_prefix(const X86Memory& memory, std::uint32_t destination, std::uint32_t source,
                                std::uint32_t count) {
    constexpr std::uint32_t max_count = 64 * 1024;
    if (!count) {
        return destination;
    }
    if (count > max_count) {
        throw std::runtime_error("Diagnostic strncpy exceeds the checked byte limit");
    }
    const auto output = memory.write(destination, count);
    std::vector<std::byte> prefix;
    prefix.reserve(count);
    for (std::uint32_t offset = 0; offset < count; ++offset) {
        if (offset > UINT32_MAX - source) {
            throw X86MemoryFault("Guest strncpy input crosses the x86 address limit",
                                 {X86MemoryAccess::read, source, std::size_t{offset} + 1});
        }
        const auto byte = memory.read(source + offset, 1).front();
        prefix.push_back(byte);
        if (byte == std::byte{}) {
            break;
        }
    }
    if (std::uint64_t{destination} + count > source && std::uint64_t{source} + prefix.size() > destination) {
        throw std::runtime_error("Diagnostic strncpy requires nonoverlapping buffers");
    }
    std::ranges::copy(prefix, output.begin());
    std::ranges::fill(output.subspan(prefix.size()), std::byte{});
    return destination;
}

std::wstring diagnostic_ansi_name(std::string_view name) {
    if (name.empty()) {
        return {};
    }
    const auto length = static_cast<int>(name.size());
    const auto chars = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, name.data(), length, nullptr, 0);
    if (!chars) {
        throw pirates::Win32ResourceError{GetLastError()};
    }
    std::wstring result(static_cast<std::size_t>(chars), L'\0');
    if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, name.data(), length, result.data(), chars)) {
        throw pirates::Win32ResourceError{GetLastError()};
    }
    return result;
}

bool same_diagnostic_image_path(std::string_view path, std::string_view main_path) {
    auto actual = diagnostic_ansi_name(path);
    auto expected = diagnostic_ansi_name(main_path);
    std::ranges::replace(actual, L'/', L'\\');
    std::ranges::replace(expected, L'/', L'\\');
    return CompareStringOrdinal(actual.data(), static_cast<int>(actual.size()),
                                expected.data(), static_cast<int>(expected.size()), TRUE) == CSTR_EQUAL;
}

void check_version_filename(const X86Memory& memory, std::uint32_t address, std::string_view main_path) {
    const auto filename = address ? memory.string(address) : std::string_view{};
    if (filename.empty()) {
        throw pirates::Win32ResourceError{ERROR_RESOURCE_DATA_NOT_FOUND};
    }
    if (!same_diagnostic_image_path(filename, main_path)) {
        throw pirates::Win32ResourceError{ERROR_FILE_NOT_FOUND};
    }
}

constexpr std::size_t version_key_offset = 6;

std::size_t align_version_field(std::size_t offset) {
    constexpr std::size_t alignment = 4;
    return (offset + alignment - 1) & ~(alignment - 1);
}

std::optional<std::size_t> version_key_end(std::span<const std::byte> block) {
    for (auto offset = version_key_offset; offset + 2 <= block.size(); offset += 2) {
        if (block[offset] == std::byte{} && block[offset + 1] == std::byte{}) {
            return offset;
        }
    }
    return std::nullopt;
}

std::uint32_t write_version_value(const X86Memory& memory, std::uint32_t output, std::uint32_t address,
                                  std::span<std::byte> length_output, std::uint32_t size, X86ThreadState& thread) {
    pirates::x86_abi::write32(memory.write(output, sizeof(std::uint32_t)), 0, address);
    if (!length_output.empty()) {
        pirates::x86_abi::write32(length_output, 0, size);
    }
    thread.last_error = ERROR_SUCCESS;
    return 1;
}

std::uint32_t query_root_version_value(const X86Memory& memory, std::span<const std::uint32_t> args,
                                       std::span<std::byte> length_output, X86ThreadState& thread) {
    const auto header = memory.read(args[0], version_key_offset);
    const auto lengths = pirates::x86_abi::read32(header);
    const auto block_length = static_cast<std::uint16_t>(lengths);
    const auto value_length = lengths >> 16;
    if (block_length < version_key_offset + 2) {
        thread.last_error = ERROR_INVALID_DATA;
        return 0;
    }
    if (header[4] != std::byte{} || header[5] != std::byte{}) {
        // Native ANSI root queries leave LastError unchanged for a nonbinary root.
        return 0;
    }
    const auto block = memory.read(args[0], block_length);
    const auto key_end = version_key_end(block);
    if (!key_end) {
        thread.last_error = ERROR_RESOURCE_TYPE_NOT_FOUND;
        return 0;
    }
    const auto value_offset = value_length ? align_version_field(*key_end + 2) : *key_end;
    if (value_offset >= block.size() || value_length > block.size() - value_offset) {
        thread.last_error = ERROR_RESOURCE_TYPE_NOT_FOUND;
        return 0;
    }
    return write_version_value(memory, args[2], args[0] + static_cast<std::uint32_t>(value_offset),
                               length_output, value_length, thread);
}

std::string_view next_version_component(std::string_view& path) {
    path.remove_prefix(std::min(path.find_first_not_of('\\'), path.size()));
    const auto component = path.substr(0, path.find('\\'));
    path.remove_prefix(component.size());
    return component;
}

bool is_version_translation_path(std::string_view path) {
    return normalized_module(std::string(next_version_component(path))) == "varfileinfo" &&
           normalized_module(std::string(next_version_component(path))) == "translation" &&
           next_version_component(path).empty();
}

std::string file_version_table(std::string_view path) {
    if (normalized_module(std::string(next_version_component(path))) != "stringfileinfo") {
        return {};
    }
    auto table = normalized_module(std::string(next_version_component(path)));
    if (table.size() != 8 || table.find_first_not_of("0123456789abcdef") != std::string::npos ||
        normalized_module(std::string(next_version_component(path))) != "fileversion" ||
        !next_version_component(path).empty()) {
        return {};
    }
    return table;
}

struct VersionNode {
    std::span<const std::byte> bytes;
    std::size_t key_end;
    std::uint32_t value_length;
    bool text;
};

std::optional<VersionNode> version_node(std::span<const std::byte> remaining) {
    if (remaining.size() < version_key_offset + 2) {
        return std::nullopt;
    }
    const auto lengths = pirates::x86_abi::read32(remaining);
    const auto length = static_cast<std::uint16_t>(lengths);
    if (length > remaining.size()) {
        return std::nullopt;
    }
    const auto bytes = remaining.first(length);
    const auto key_end = version_key_end(bytes);
    if (!key_end) {
        return std::nullopt;
    }
    return VersionNode{bytes, *key_end, lengths >> 16, bytes[4] != std::byte{} || bytes[5] != std::byte{}};
}

bool matches_version_key(const VersionNode& node, std::string_view lowercase) {
    if (node.key_end - version_key_offset != lowercase.size() * 2) {
        return false;
    }
    for (std::size_t index = 0; index < lowercase.size(); ++index) {
        const auto offset = version_key_offset + index * 2;
        auto character = std::to_integer<unsigned char>(node.bytes[offset]);
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<unsigned char>(character + ('a' - 'A'));
        }
        if (node.bytes[offset + 1] != std::byte{} || character != static_cast<unsigned char>(lowercase[index])) {
            return false;
        }
    }
    return true;
}

std::optional<VersionNode> version_child(const VersionNode& parent, std::string_view lowercase_key) {
    const auto value_offset = align_version_field(parent.key_end + 2);
    const auto value_size = parent.value_length * (parent.text ? 2u : 1u);
    for (auto next = align_version_field(value_offset + value_size); next < parent.bytes.size();) {
        const auto child = version_node(parent.bytes.subspan(next));
        if (!child) {
            break;
        }
        if (matches_version_key(*child, lowercase_key)) {
            return child;
        }
        next = align_version_field(next + child->bytes.size());
    }
    return std::nullopt;
}

std::uint32_t query_version_translation(const X86Memory& memory, std::span<const std::uint32_t> args,
                                        std::span<std::byte> length_output, X86ThreadState& thread) {
    const auto header = memory.read(args[0], version_key_offset);
    const auto block_length = static_cast<std::uint16_t>(pirates::x86_abi::read32(header));
    if (block_length < version_key_offset + 2) {
        thread.last_error = ERROR_INVALID_DATA;
        return 0;
    }
    const auto block = memory.read(args[0], block_length);
    const auto root = version_node(block);
    const auto var = root ? version_child(*root, "varfileinfo") : std::nullopt;
    const auto leaf = var ? version_child(*var, "translation") : std::nullopt;
    if (!leaf) {
        thread.last_error = ERROR_RESOURCE_TYPE_NOT_FOUND;
        return 0;
    }
    if (leaf->text) {
        thread.last_error = ERROR_INVALID_DATA;
        return 0;
    }
    const auto offset = leaf->value_length ? align_version_field(leaf->key_end + 2) : leaf->key_end;
    if (offset >= leaf->bytes.size() || leaf->value_length > leaf->bytes.size() - offset) {
        thread.last_error = ERROR_RESOURCE_TYPE_NOT_FOUND;
        return 0;
    }
    const auto address = args[0] + static_cast<std::uint32_t>((leaf->bytes.data() + offset) - block.data());
    return write_version_value(memory, args[2], address, length_output, leaf->value_length, thread);
}

std::uint32_t query_file_version(const X86Memory& memory, std::span<const std::uint32_t> args,
                                 std::span<std::byte> length_output, X86ThreadState& thread,
                                 std::string_view table_key) {
    const auto header = memory.read(args[0], version_key_offset);
    const auto block_length = static_cast<std::uint16_t>(pirates::x86_abi::read32(header));
    if (block_length < version_key_offset + 2) {
        thread.last_error = ERROR_INVALID_DATA;
        return 0;
    }
    const auto block = memory.read(args[0], block_length);
    const auto root = version_node(block);
    const auto strings = root ? version_child(*root, "stringfileinfo") : std::nullopt;
    const auto table = strings ? version_child(*strings, table_key) : std::nullopt;
    const auto leaf = table ? version_child(*table, "fileversion") : std::nullopt;
    if (!leaf) {
        thread.last_error = ERROR_RESOURCE_TYPE_NOT_FOUND;
        return 0;
    }
    const auto offset = align_version_field(leaf->key_end + 2);
    const auto wide_bytes = std::size_t{leaf->value_length} * sizeof(wchar_t);
    if (!leaf->text || !wide_bytes || offset > leaf->bytes.size() || wide_bytes > leaf->bytes.size() - offset) {
        thread.last_error = ERROR_INVALID_DATA;
        return 0;
    }
    const auto marker_end = block.size() + sizeof(std::uint32_t);
    const auto version_with_marker = memory.read(args[0], marker_end);
    if (pirates::x86_abi::read32(version_with_marker, block.size()) != version_ansi_marker) {
        thread.last_error = ERROR_INVALID_DATA;
        return 0;
    }
    std::wstring wide(leaf->value_length, L'\0');
    const auto* wide_value = leaf->bytes.data() + offset;
    std::memcpy(wide.data(), wide_value, wide_bytes);
    const auto terminator = wide.find(L'\0');
    if (terminator == std::wstring::npos) {
        thread.last_error = ERROR_INVALID_DATA;
        return 0;
    }
    const auto ansi = guest_ansi(std::wstring_view(wide).substr(0, terminator));
    const auto wide_offset = static_cast<std::size_t>(wide_value - block.data());
    const auto ansi_length = ansi.size() + 1;
    if (ansi_length > block.size() - wide_offset) {
        thread.last_error = ERROR_INSUFFICIENT_BUFFER;
        return 0;
    }
    // FE2X blocks reserve an ANSI copy at the same relative offset after the marker.
    const auto ansi_offset = marker_end + wide_offset;
    if (std::uint64_t{args[0]} + ansi_offset + ansi_length > pirates::x86_abi::address_limit) {
        throw X86MemoryFault("Version string output crosses the x86 address limit",
                             {X86MemoryAccess::write, args[0], ansi_offset + ansi_length});
    }
    const auto address = args[0] + static_cast<std::uint32_t>(ansi_offset);
    const auto output = memory.write(address, ansi_length);
    std::memcpy(output.data(), ansi.c_str(), output.size());
    return write_version_value(memory, args[2], address, length_output, static_cast<std::uint32_t>(ansi_length), thread);
}

pirates::Win32ResourceIdentifier diagnostic_icon_name(const X86Memory& memory, std::uint32_t value,
                                                      std::wstring& storage) {
    if (value <= UINT16_MAX) {
        return static_cast<std::uint16_t>(value);
    }
    auto name = memory.string(value);
    if (name.starts_with('#')) {
        const auto first = name.find_first_not_of(" \t\r\n\f\v", 1);
        name.remove_prefix(std::min(first, name.size()));
        if (name.starts_with('+')) {
            name.remove_prefix(1);
        }
        std::size_t count = 0;
        std::uint32_t ordinal = 0;
        // The legacy conversion stops at the first non-digit and accumulates in a 32-bit ULONG.
        while (count < name.size() && name[count] >= '0' && name[count] <= '9') {
            ordinal = ordinal * 10u + static_cast<std::uint32_t>(name[count++] - '0');
        }
        if (!count || ordinal > UINT16_MAX) {
            throw pirates::Win32ResourceError{ERROR_INVALID_PARAMETER};
        }
        return static_cast<std::uint16_t>(ordinal);
    }
    storage = diagnostic_ansi_name(name);
    return std::wstring_view(storage);
}

class DiagnosticResources {
public:
    explicit DiagnosticResources(const Pe32Image& image) : image_(image) {}

    std::uint32_t load_icon(std::uint32_t module, std::uint32_t name, const X86Memory& memory) {
        if (!module) {
            throw pirates::Win32ResourceError{ERROR_NOT_SUPPORTED}; // Stock system icons have no diagnostic consumer.
        }
        if (module != image_.base()) {
            throw pirates::Win32ResourceError{ERROR_INVALID_HANDLE};
        }
        auto& view = resources(memory);

        constexpr std::uint16_t group_type = 14;
        constexpr std::uint16_t icon_type = 3;
        std::wstring storage;
        const auto identifier = diagnostic_icon_name(memory, name, storage);
        std::uint32_t group;
        try {
            group = view.find(module, identifier, group_type);
        } catch (const pirates::Win32ResourceError& fault) {
            if (fault.code == ERROR_RESOURCE_NAME_NOT_FOUND) {
                throw pirates::Win32ResourceError{ERROR_RESOURCE_TYPE_NOT_FOUND};
            }
            throw;
        }
        if (const auto existing = handles_.find(group); existing != handles_.end()) {
            return existing->second;
        }
        const auto group_data = view.get(module, group);
        constexpr std::size_t header_size = 6;
        constexpr std::size_t entry_size = 14;
        std::array<std::byte, header_size + entry_size> prefix{};
        if (group_data.size < prefix.size()) {
            throw pirates::Win32ResourceError{ERROR_BAD_EXE_FORMAT};
        }
        read_pages(memory, group_data.address, prefix.size(), prefix);
        const auto word = [&prefix](std::size_t offset) {
            std::uint16_t value;
            std::memcpy(&value, prefix.data() + offset, sizeof(value));
            return value;
        };
        if (word(0) != 0 || word(2) != 1) {
            throw pirates::Win32ResourceError{ERROR_BAD_EXE_FORMAT};
        }
        const auto count = word(4);
        if (!count || count > (group_data.size - header_size) / entry_size) {
            throw pirates::Win32ResourceError{ERROR_BAD_EXE_FORMAT};
        }
        // An opaque shared token needs a valid image reference. It doesn't select or decode native pixels.
        const auto image_size = pirates::x86_abi::read32(prefix, header_size + 8);
        const auto ordinal = word(header_size + 12);
        const auto icon = view.get(module, view.find(module, ordinal, icon_type));
        if (!image_size || icon.size != image_size) {
            throw pirates::Win32ResourceError{ERROR_BAD_EXE_FORMAT};
        }
        read_pages(memory, icon.address, icon.size);
        // Above allocated Win32 handle ranges and below the unresolved-import trap range.
        constexpr std::uint32_t first_icon_token = 0xf2b00000;
        if (handles_.size() == 4096) {
            throw pirates::Win32ResourceError{ERROR_NOT_ENOUGH_MEMORY};
        }
        const auto handle = first_icon_token + static_cast<std::uint32_t>(handles_.size());
        handles_.emplace(group, handle);
        return handle;
    }

    std::span<const std::byte> version_info(const X86Memory& memory) {
        constexpr std::uint16_t version_type = 16;
        constexpr std::uint16_t version_id = 1;
        const auto directory = image_.resource_directory();
        if (!directory.rva && !directory.size) {
            throw pirates::Win32ResourceError{ERROR_RESOURCE_TYPE_NOT_FOUND};
        }
        auto& view = resources(memory);
        const auto resource = view.get(image_.base(), view.find(image_.base(), version_id, version_type));
        if (!resource.size || resource.size > (UINT32_MAX - 4u) / 2u) {
            throw pirates::Win32ResourceError{ERROR_BAD_EXE_FORMAT};
        }
        read_pages(memory, resource.address, resource.size);
        // DiagnosticCpu copies the loaded image into separate backing pages. Version retrieval uses the
        // original backing so a writable guest resource cannot alias the output or change retrieved bytes.
        return std::span<const std::byte>(image_.data() + (resource.address - image_.base()), resource.size);
    }

    void copy_version_info(const X86Memory& memory, std::uint32_t address, std::uint32_t capacity) {
        const auto bytes = version_info(memory);
        constexpr wchar_t expected_key[] = L"VS_VERSION_INFO";
        constexpr std::size_t key_offset = 6;
        if (bytes.size() < version_fixed_end ||
            std::memcmp(bytes.data() + key_offset, expected_key, sizeof(expected_key)) != 0 ||
            pirates::x86_abi::read32(bytes, version_fixed_offset) != VS_FFI_SIGNATURE) {
            throw pirates::Win32ResourceError{ERROR_INVALID_DATA};
        }
        const auto header = pirates::x86_abi::read32(bytes, 0);
        const auto root_length = static_cast<std::uint16_t>(header);
        if (root_length < version_fixed_end || root_length > bytes.size() ||
            (header >> 16) != sizeof(VS_FIXEDFILEINFO)) {
            throw pirates::Win32ResourceError{ERROR_INVALID_DATA};
        }
        // Windows reserves half the buffer for ANSI conversions and aligns the copied prefix to a DWORD.
        const auto prefix = std::min<std::size_t>(root_length, ((capacity - 4u) / 8u) * 4u);
        const bool copy_fixed = capacity >= version_fixed_end + 4 && prefix < version_fixed_end;
        const auto output = memory.write(address, std::max(prefix + 4, copy_fixed ? version_fixed_end : 0));
        std::memcpy(output.data(), bytes.data(), prefix);
        pirates::x86_abi::write32(output, prefix, version_ansi_marker);
        if (copy_fixed) {
            std::memcpy(output.data() + version_fixed_offset, bytes.data() + version_fixed_offset,
                        sizeof(VS_FIXEDFILEINFO));
        }
        pirates::x86_abi::write32(output, 0, (header & 0xffff0000u) | static_cast<std::uint32_t>(prefix));
        if (capacity < version_fixed_end + 4) {
            throw pirates::Win32ResourceError{ERROR_INVALID_DATA};
        }
    }

private:
    pirates::Win32Resources& resources(const X86Memory& memory) {
        if (!resources_) {
            const auto directory = image_.resource_directory();
            if (!directory.rva && !directory.size) {
                throw pirates::Win32ResourceError{ERROR_RESOURCE_DATA_NOT_FOUND};
            }
            if (!directory.rva || directory.size < 16 || directory.rva > image_.size() ||
                directory.size > image_.size() - directory.rva) {
                throw pirates::Win32ResourceError{ERROR_BAD_EXE_FORMAT};
            }
            read_pages(memory, image_.base() + directory.rva, directory.size);
            resources_.emplace(image_.base(), directory.rva, directory.size,
                               std::span<const std::byte>(image_.data(), image_.size()));
        }
        return *resources_;
    }

    static void read_pages(const X86Memory& memory, std::uint32_t address, std::size_t size,
                           std::span<std::byte> prefix = {}) {
        constexpr std::size_t page_size = 4096; // DiagnosticCpu maps PE sections on page boundaries.
        constexpr auto address_limit = std::uint64_t{1} << 32;
        if (size > address_limit - address) {
            throw pirates::X86MemoryFault("PE resource crosses the x86 address limit",
                                          {pirates::X86MemoryAccess::read, address, size});
        }
        for (std::size_t offset = 0; offset < size;) {
            const auto cursor = address + static_cast<std::uint32_t>(offset);
            const auto length = std::min(size - offset, page_size - cursor % page_size);
            const auto bytes = memory.read(cursor, length);
            if (!prefix.empty()) {
                const auto copied = std::min(prefix.size(), length);
                std::memcpy(prefix.data(), bytes.data(), copied);
                prefix = prefix.subspan(copied);
            }
            offset += length;
        }
    }

    const Pe32Image& image_;
    std::optional<pirates::Win32Resources> resources_;
    std::map<std::uint32_t, std::uint32_t> handles_;
};

class DiagnosticModules {
public:
    DiagnosticModules(std::span<const Pe32ImportThunk> exports, bool d3d9,
                      const pirates::DiagnosticGuestModules& guest_modules)
        : exports_(exports), guest_modules_(guest_modules), modules_{{{"wtsapi32.dll", 0xf2e00000, 0xf2e01000, true},
                                      {"d3d9.dll", 0xf2e01000, 0xf2e02000, d3d9}}} {}

    std::uint32_t load(std::string_view filename, X86ThreadState& thread) {
        // The target's loader keeps every guest module referenced, so its handle stays valid.
        if (const auto* guest_module = guest_modules_.find(filename)) {
            return guest_module->image.base();
        }
        const auto name = normalized_module(std::string(filename));
        const auto module = std::ranges::find(modules_, std::string_view(name), &Module::name);
        if (module == modules_.end() || !module->enabled) {
            thread.last_error = ERROR_MOD_NOT_FOUND;
            return 0;
        }
        if (module->references == UINT32_MAX || (!module->references && module->next_handle == module->end_handle)) {
            thread.last_error = ERROR_NOT_ENOUGH_MEMORY;
            return 0;
        }
        if (!module->references) {
            module->handle = module->next_handle++;
        }
        ++module->references;
        return module->handle;
    }

    std::uint32_t lookup(std::uint32_t module, std::uint32_t name, X86ThreadState& thread,
                         const X86Memory& memory) const {
        const auto read_symbol = [&] {
            return name <= UINT16_MAX ? pirates::Pe32ImportSymbol{static_cast<std::uint16_t>(name)}
                                      : pirates::Pe32ImportSymbol{memory.string(name)};
        };
        if (const auto* guest_module = guest_modules_.find(module)) {
            const auto symbol = read_symbol();
            const auto address = pirates::DiagnosticGuestModules::find_export(*guest_module, symbol);
            return address ? *address : missing(guest_module->name, symbol, thread);
        }
        const auto loaded = std::ranges::find(modules_, module, &Module::handle);
        if (loaded == modules_.end() || !loaded->references) {
            thread.last_error = module ? ERROR_MOD_NOT_FOUND : ERROR_PROC_NOT_FOUND;
            return 0;
        }
        const auto symbol = read_symbol();
        const auto entry = std::ranges::find_if(exports_, [&](const Pe32ImportThunk& thunk) {
            return thunk.module == loaded->name && thunk.symbol == symbol;
        });
        if (entry != exports_.end()) {
            return entry->guest_address;
        }
        return missing(loaded->name, symbol, thread);
    }

    std::uint32_t release(std::uint32_t module, X86ThreadState& thread) {
        if (guest_modules_.find(module)) {
            return TRUE;
        }
        const auto loaded = std::ranges::find(modules_, module, &Module::handle);
        if (loaded == modules_.end() || !loaded->references) {
            thread.last_error = ERROR_MOD_NOT_FOUND;
            return FALSE;
        }
        --loaded->references;
        return TRUE;
    }

private:
    static std::uint32_t missing(std::string_view module, const pirates::Pe32ImportSymbol& symbol,
                                 X86ThreadState& thread) {
        Json event{{"event", "missing_dynamic_export"}, {"module", module}};
        if (const auto* ordinal = std::get_if<std::uint16_t>(&symbol)) {
            event["ordinal"] = *ordinal;
            thread.last_error = ERROR_INVALID_ORDINAL;
        } else {
            event["symbol"] = std::get<std::string_view>(symbol);
            thread.last_error = ERROR_PROC_NOT_FOUND;
        }
        print_trace(event);
        return 0;
    }

    struct Module {
        std::string_view name;
        std::uint32_t next_handle;
        std::uint32_t end_handle;
        bool enabled;
        std::uint32_t handle{};
        std::uint32_t references{};
    };

    std::span<const Pe32ImportThunk> exports_;
    const pirates::DiagnosticGuestModules& guest_modules_;
    std::array<Module, 2> modules_;
};

struct Observation {
    std::uint64_t count{};
    std::optional<StubAbi> abi;
};

void attach_com_creation(Json& event, const X86ThreadState& thread, const X86Memory& memory) {
    static_assert(sizeof(GUID) == 16 && offsetof(GUID, Data4) == 8);
    using pirates::x86_abi::read32;
    std::span<const std::byte> frame;
    try {
        event["guest_return"] = hex32(read32(memory.read(thread.esp, sizeof(std::uint32_t))));
        // Read through riid. The result pointer and the aggregation object's contents are irrelevant.
        frame = memory.read(thread.esp, 5 * sizeof(std::uint32_t));
    } catch (const X86MemoryFault&) {
        return;
    }
    Json request{{"class_context", read32(frame, 12)}, {"aggregation_requested", read32(frame, 8) != 0}};
    const std::array identifiers{std::pair{"class_id", read32(frame, 4)},
                                 std::pair{"interface_id", read32(frame, 16)}};
    for (const auto& [field, address] : identifiers) {
        try {
            const auto bytes = memory.read(address, sizeof(GUID));
            GUID guid{};
            std::memcpy(&guid, bytes.data(), sizeof(guid));
            const auto& tail = guid.Data4;
            request[field] = std::format("{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
                                         guid.Data1, guid.Data2, guid.Data3, tail[0], tail[1], tail[2], tail[3],
                                         tail[4], tail[5], tail[6], tail[7]);
        } catch (const X86MemoryFault&) {
            // Omit only the unreadable identifier and preserve the missing-import stop.
        }
    }
    event["com_create_instance"] = std::move(request);
}

class ImportTrace {
public:
    ImportTrace(const DiagnosticCpu& cpu, std::span<const Pe32UnimplementedImport> missing, const AbiTable& abi,
                bool strict) : cpu_(cpu), missing_(missing), abi_(abi), strict_(strict) {}

    bool missing_call(X86ThreadState& thread, const X86Memory& memory);
    std::string cpp_report() const;

private:
    const DiagnosticCpu& cpu_;
    std::span<const Pe32UnimplementedImport> missing_;
    const AbiTable& abi_;
    bool strict_;
    std::map<Symbol, Observation> hits_;
};

bool ImportTrace::missing_call(X86ThreadState& thread, const X86Memory& memory) {
    const auto entry = std::ranges::find(missing_, thread.eip, &Pe32UnimplementedImport::guest_address);
    const auto name = entry == missing_.end() ? Symbol{"", hex32(thread.eip)} :
                      Symbol{normalized_module(entry->module), entry->symbol};
    auto [item, first] = hits_.try_emplace(name);
    auto& hit = item->second;
    if (first) {
        const auto override = abi_.find(name);
        hit.abi = override == abi_.end() ? decorated_abi(name.second) : std::optional(override->second);
    }
    ++hit.count;
    if (first || strict_) {
        Json event{{"event", "unimplemented_iat"}, {"severity", strict_ || !hit.abi ? "fatal" : "warning"},
                   {"module", name.first}, {"symbol", name.second}, {"call_count", hit.count},
                   {"eip", hex32(thread.eip)}, {"eax", hex32(thread.eax)}, {"esp", hex32(thread.esp)},
                   {"reason", strict_ ? "strict_stubs" : hit.abi ? "stubbed" : "missing_abi"}};
        if (strict_) {
            event.update(cpu_.snapshot());
            if (name.first == "ole32.dll" && name.second == "CoCreateInstance") {
                event["stack"].erase("bytes");
                attach_com_creation(event, thread, memory);
            }
        }
        if (hit.abi) {
            event["stack_bytes"] = hit.abi->stack_bytes;
            event["stub_eax"] = hex32(hit.abi->eax);
        }
        print_trace(event);
    }
    if (strict_ || !hit.abi) {
        return false;
    }
    const auto frame_size = 4 + hit.abi->stack_bytes;
    if (std::uint64_t{thread.esp} + frame_size >= pirates::x86_abi::address_limit) {
        throw X86MemoryFault("Stub call frame wraps the guest stack",
                             {X86MemoryAccess::read, thread.esp, frame_size});
    }
    const auto frame = memory.read(thread.esp, frame_size);
    thread.eip = pirates::x86_abi::read32(frame);
    thread.esp += frame_size;
    thread.eax = hit.abi->eax;
    return true;
}

std::string ImportTrace::cpp_report() const {
    using Row = std::map<Symbol, Observation>::value_type;
    std::vector<const Row*> sorted;
    sorted.reserve(hits_.size());
    for (const auto& row : hits_) {
        sorted.push_back(&row);
    }
    std::ranges::sort(sorted, [](const Row* lhs, const Row* rhs) {
        if (lhs->second.count != rhs->second.count) {
            return lhs->second.count > rhs->second.count;
        }
        return lhs->first < rhs->first;
    });

    std::ostringstream report;
    report << "#pragma once\n\n#include <array>\n#include <cstdint>\n#include <optional>\n#include <string_view>\n\n"
              "namespace pirates::diagnostic {\n\n"
              "struct StubAbi { std::uint32_t stack_bytes; std::uint32_t eax; };\n"
              "struct StubHit {\n"
              "    std::string_view module;\n    std::string_view symbol;\n    std::uint64_t calls;\n"
              "    std::optional<StubAbi> abi;\n};\n\n"
              "inline constexpr std::array<StubHit, " << sorted.size() << "> stub_hits{{\n";
    for (const auto* row : sorted) {
        const auto& [name, hit] = *row;
        report << "    StubHit{" << cpp_string(name.first) << ", " << cpp_string(name.second) << ", "
               << hit.count << "ull, ";
        if (hit.abi) {
            report << "StubAbi{" << hit.abi->stack_bytes << "u, " << hex32(hit.abi->eax) << "u}";
        } else {
            report << "std::nullopt";
        }
        report << "},\n";
    }
    report << "}};\n\n} // namespace pirates::diagnostic\n";
    return report.str();
}

void write_report(const fs::path& target, std::string_view report) {
    auto temp = target;
    temp += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    try {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output.write(report.data(), static_cast<std::streamsize>(report.size()));
        output.close();
        if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Replace C++ stub report");
        }
    } catch (...) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw;
    }
}

// Runs guest threads in turn on the diagnostic's one emulated CPU. A blocked thread keeps its import frame
// until the wait completes, and virtual time moves to the next deadline once every thread is blocked.
class DiagnosticCooperativeThreads {
public:
    static constexpr std::uint32_t capacity = 16;
    using ImportHandler = std::function<bool(X86ThreadState&, const X86Memory&)>;

    static std::span<const Pe32ImportThunk> imports() noexcept { return thread_imports; }

    DiagnosticCooperativeThreads(DiagnosticCpu& cpu, Win32Thunks& win32, pirates::ManualWin32Clock& clock,
                                 pirates::GuestExecutor execute, void* context, const ImportHandler& diagnostic_import,
                                 std::span<const Pe32ImportThunk> known, std::span<const Pe32UnimplementedImport> unresolved,
                                 bool trace)
        : cpu_(cpu), win32_(win32), clock_(clock), execute_(execute), context_(context),
          diagnostic_import_(diagnostic_import), known_(known), unresolved_(unresolved), trace_(trace),
          create_(find_import(Win32Thunks::guest_thread_imports(), "CreateThread")),
          resume_(find_import(Win32Thunks::guest_thread_imports(), "ResumeThread")),
          exit_code_(find_import(Win32Thunks::guest_thread_imports(), "GetExitCodeThread")),
          wait_one_(find_import(Win32Thunks::imports(), "WaitForSingleObject")),
          wait_many_(find_import(Win32Thunks::imports(), "WaitForMultipleObjects")),
          sleep_(find_import(Win32Thunks::imports(), "Sleep")),
          enter_section_(find_import(Win32Thunks::imports(), "EnterCriticalSection")),
          get_message_(find_import(Win32Thunks::imports(), "GetMessageA")) {}

    [[nodiscard]] bool failed() const noexcept { return failed_; }

    static pirates::GuestStep step(void* context, X86ThreadState& thread, const X86Memory& memory) {
        auto& self = *static_cast<DiagnosticCooperativeThreads*>(context);
        try {
            self.advance_next_worker(memory);
            const auto next = self.execute_(self.context_, thread, memory);
            if (next.kind != pirates::GuestStepKind::import_call) { return next; }
            if (self.control(thread, memory, 0)) { return {pirates::GuestStepKind::advance}; }
            if (auto wait = self.begin_wait(thread, memory)) {
                self.block_main(*wait, thread, memory);
                return {pirates::GuestStepKind::advance};
            }
            return next;
        } catch (const Failure& error) {
            print_trace(error.event);
            self.failed_ = true;
            return {pirates::GuestStepKind::halt};
        }
    }

private:
    struct Failure {
        Json event;
    };
    struct Wait {
        std::string_view symbol;
        std::size_t arity;
        std::vector<std::uint32_t> handles{};
        bool wait_all{};
        std::uint32_t critical_section{};
        std::optional<std::chrono::nanoseconds> deadline{};
    };
    struct Job {
        DiagnosticCpu::WorkerStart registers{};
        std::unique_ptr<Win32Thunks::GuestThreadContext> scope;
        std::uint32_t suspensions{};
        std::optional<Wait> wait{};
        bool exited{};
        std::uint32_t exit_code{};
    };

    static constexpr Pe32ImportThunk begin_thread{"msvcr71.dll", std::string_view{"_beginthreadex"}, 0xf1f00000};
    static constexpr Pe32ImportThunk exit_thread{"kernel32.dll", std::string_view{"ExitThread"}, 0xf1f00010};
    static constexpr Pe32ImportThunk suspend_thread{"kernel32.dll", std::string_view{"SuspendThread"}, 0xf1f00020};
    static constexpr Pe32ImportThunk thread_priority{"kernel32.dll", std::string_view{"SetThreadPriority"}, 0xf1f00030};
    static constexpr Pe32ImportThunk sleep_ex{"kernel32.dll", std::string_view{"SleepEx"}, 0xf1f00040};
    static constexpr std::array thread_imports{begin_thread, exit_thread, suspend_thread, thread_priority, sleep_ex};

    static std::uint32_t find_import(std::span<const Pe32ImportThunk> imports, std::string_view expected) {
        const auto found = std::ranges::find_if(imports, [&](const auto& import) {
            const auto* symbol = std::get_if<std::string_view>(&import.symbol);
            return symbol && *symbol == expected;
        });
        if (found == imports.end()) { throw std::logic_error("A cooperative thread thunk is missing"); }
        return found->guest_address;
    }

    static Json failure(std::string_view event, const X86ThreadState& thread, std::uint32_t guest_id) {
        return Json{{"event", event}, {"severity", "fatal"}, {"guest_thread_id", guest_id},
                    {"eip", hex32(thread.eip)}, {"esp", hex32(thread.esp)}};
    }

    void name_import(Json& event, std::uint32_t address) const {
        if (const auto known = std::ranges::find(known_, address, &Pe32ImportThunk::guest_address); known != known_.end()) {
            event["module"] = known->module;
            if (const auto* symbol = std::get_if<std::string_view>(&known->symbol)) { event["symbol"] = *symbol; }
        } else if (const auto missing = std::ranges::find(unresolved_, address, &Pe32UnimplementedImport::guest_address);
                   missing != unresolved_.end()) {
            event["module"] = normalized_module(missing->module);
            event["symbol"] = missing->symbol;
        }
    }

    [[noreturn]] void reject_import(std::string_view reason, const X86ThreadState& thread, std::uint32_t guest_id) const {
        auto event = failure("unsupported_cooperative_worker_import", thread, guest_id);
        name_import(event, thread.eip);
        event["reason"] = reason;
        throw Failure{std::move(event)};
    }

    Job* find_job(std::uint32_t handle) {
        const auto found = std::ranges::find_if(jobs_, [&](const auto& job) {
            return win32_.is_guest_thread_handle(*job->scope, handle);
        });
        return found == jobs_.end() ? nullptr : found->get();
    }

    // Thread lifecycle calls never block. Handles, waits and CloseHandle use the ordinary Win32 table.
    bool control(X86ThreadState& thread, const X86Memory& memory, std::uint32_t guest_id) {
        const auto with_job = [&](std::size_t arity, std::uint32_t error_result, auto&& action) {
            pirates::x86_abi::stdcall(thread, memory, arity, [&](auto args) -> std::uint32_t {
                auto* job = find_job(args[0]);
                if (!job) {
                    thread.last_error = ERROR_INVALID_HANDLE;
                    return error_result;
                }
                return action(*job, args);
            });
            return true;
        };
        const auto create = [&](auto args) { return create_thread(args, thread, memory, guest_id); };
        if (thread.eip == begin_thread.guest_address) {
            pirates::x86_abi::cdecl_call(thread, memory, 6, create);
            return true;
        }
        if (thread.eip == create_) {
            pirates::x86_abi::stdcall(thread, memory, 6, create);
            return true;
        }
        if (thread.eip == resume_) {
            return with_job(1, UINT32_MAX, [](Job& job, auto) {
                return job.exited || !job.suspensions ? 0u : job.suspensions--;
            });
        }
        if (thread.eip == suspend_thread.guest_address) {
            return with_job(1, UINT32_MAX, [&](Job& job, auto) {
                if (job.exited) {
                    thread.last_error = ERROR_ACCESS_DENIED;
                    return UINT32_MAX;
                }
                return job.suspensions++;
            });
        }
        if (thread.eip == thread_priority.guest_address) {
            // Cooperative turns ignore priority, which Windows only offers as a scheduling preference.
            return with_job(2, FALSE, [&](Job&, auto args) -> std::uint32_t {
                const auto priority = std::bit_cast<std::int32_t>(args[1]);
                if ((priority < THREAD_PRIORITY_LOWEST || priority > THREAD_PRIORITY_HIGHEST) &&
                    priority != THREAD_PRIORITY_IDLE && priority != THREAD_PRIORITY_TIME_CRITICAL) {
                    thread.last_error = ERROR_INVALID_PARAMETER;
                    return FALSE;
                }
                return TRUE;
            });
        }
        if (thread.eip == exit_code_) {
            return with_job(2, FALSE, [&](Job& job, auto args) -> std::uint32_t {
                pirates::x86_abi::write32(memory.write(args[1], sizeof(std::uint32_t)), 0,
                                          job.exited ? job.exit_code : STILL_ACTIVE);
                return TRUE;
            });
        }
        return false;
    }

    std::uint32_t create_thread(std::span<const std::uint32_t> args, const X86ThreadState& thread,
                                const X86Memory& memory, std::uint32_t guest_id) {
        constexpr std::uint32_t stack_limit = 256 * 1024;
        const auto active = static_cast<std::size_t>(std::ranges::count(jobs_, false, [](const auto& job) { return job->exited; }));
        if (guest_id || args[0] || args[1] > stack_limit || !args[2] ||
            (args[4] & ~static_cast<std::uint32_t>(CREATE_SUSPENDED)) || active == capacity) {
            auto event = failure("unsupported_cooperative_thread", thread, guest_id);
            name_import(event, thread.eip);
            event["security"] = hex32(args[0]);
            event["stack_size"] = args[1];
            event["entry"] = hex32(args[2]);
            event["flags"] = args[4];
            event["active"] = active;
            event["capacity"] = capacity;
            throw Failure{std::move(event)};
        }
        const auto id_output = args[5] ? memory.write(args[5], sizeof(std::uint32_t)) : std::span<std::byte>{};
        auto job = std::make_unique<Job>();
        job->scope = win32_.create_guest_thread_context();
        job->registers = cpu_.create_worker(args[2], args[3], job->scope->id());
        job->suspensions = args[4] ? 1 : 0;
        const auto handle = win32_.create_guest_thread_handle(*job->scope);
        if (!id_output.empty()) { pirates::x86_abi::write32(id_output, 0, job->scope->id()); }
        if (trace_) {
            print_trace(Json{{"event", "cooperative_thread_created"}, {"guest_thread_id", job->scope->id()},
                             {"entry", hex32(args[2])}, {"argument", hex32(args[3])}, {"handle", hex32(handle)},
                             {"suspended", args[4] != 0}});
        }
        jobs_.push_back(std::move(job));
        return handle;
    }

    std::optional<Wait> begin_wait(const X86ThreadState& thread, const X86Memory& memory) const {
        using pirates::x86_abi::read32;
        const auto argument = [&](std::size_t index) {
            return read32(memory.read(thread.esp + static_cast<std::uint32_t>(4 * (index + 1)), 4));
        };
        const auto deadline = [&](std::uint32_t timeout) {
            return timeout == INFINITE ? std::nullopt :
                std::optional(clock_.elapsed() + std::chrono::milliseconds(timeout));
        };
        if (thread.eip == wait_one_) {
            return Wait{.symbol = "WaitForSingleObject", .arity = 2, .handles = {argument(0)}, .deadline = deadline(argument(1))};
        }
        if (thread.eip == wait_many_) {
            const auto count = argument(0);
            if (!count || count > MAXIMUM_WAIT_OBJECTS) { return std::nullopt; }
            Wait wait{.symbol = "WaitForMultipleObjects", .arity = 4, .handles = std::vector<std::uint32_t>(count),
                      .wait_all = argument(2) != 0, .deadline = deadline(argument(3))};
            try {
                const auto input = memory.read(argument(1), count * sizeof(std::uint32_t));
                for (std::size_t index = 0; index < count; ++index) {
                    wait.handles[index] = read32(input, index * sizeof(std::uint32_t));
                }
            } catch (const X86MemoryFault&) {
                return std::nullopt; // The ordinary thunk reports the fault through LastError.
            }
            return wait;
        }
        if (thread.eip == sleep_) {
            return Wait{.symbol = "Sleep", .arity = 1, .deadline = deadline(argument(0))};
        }
        if (thread.eip == sleep_ex.guest_address) {
            return Wait{.symbol = "SleepEx", .arity = 2, .deadline = deadline(argument(0))};
        }
        if (thread.eip == enter_section_) {
            return Wait{.symbol = "EnterCriticalSection", .arity = 1, .critical_section = argument(0)};
        }
        return std::nullopt;
    }

    // Runs inside the waiting thread's Win32 scope. Returns false while the thread must stay blocked.
    bool try_complete(const Wait& wait, X86ThreadState& thread, const X86Memory& memory) {
        if (wait.symbol == "EnterCriticalSection") {
            return !win32_.critical_section_would_block(wait.critical_section) && win32_.invoke(thread, memory);
        }
        auto outcome = Win32Thunks::CooperativeWaitPoll{WAIT_TIMEOUT};
        if (!wait.handles.empty()) {
            outcome = win32_.poll_cooperative_wait(wait.handles, wait.wait_all);
        }
        if (outcome.result == WAIT_TIMEOUT) {
            if (!wait.deadline || clock_.elapsed() < *wait.deadline) { return false; }
            if (wait.handles.empty()) { outcome.result = 0; } // Sleep and SleepEx return zero after the full delay.
        }
        pirates::x86_abi::stdcall(thread, memory, wait.arity, [&](auto) {
            if (outcome.result == WAIT_FAILED) { thread.last_error = outcome.error; }
            return outcome.result;
        });
        return true;
    }

    void block_main(const Wait& wait, X86ThreadState& thread, const X86Memory& memory) {
        while (!try_complete(wait, thread, memory)) {
            if (!jobs_.empty() && !cpu_.worker_slice_available()) {
                auto event = failure("unsupported_cooperative_wait", thread, 0);
                event["symbol"] = wait.symbol;
                event["reason"] = "guest_callback";
                throw Failure{std::move(event)};
            }
            bool progressed = false;
            for (const auto& job : jobs_) { progressed |= advance(*job, memory); }
            if (!progressed) { advance_clock(wait, thread); }
        }
    }

    void advance_clock(const Wait& main_wait, const X86ThreadState& main_thread) {
        auto next = main_wait.deadline;
        for (const auto& job : jobs_) {
            if (!job->exited && !job->suspensions && job->wait && job->wait->deadline) {
                next = next ? std::min(*next, *job->wait->deadline) : *job->wait->deadline;
            }
        }
        if (next) {
            clock_.advance(std::max(*next - clock_.elapsed(), std::chrono::nanoseconds::zero()));
            return;
        }
        const auto describe = [](const Wait& wait, std::uint32_t guest_id) {
            Json entry{{"guest_thread_id", guest_id}, {"symbol", wait.symbol}, {"handles", Json::array()}};
            for (const auto handle : wait.handles) { entry["handles"].push_back(hex32(handle)); }
            if (wait.critical_section) { entry["critical_section"] = hex32(wait.critical_section); }
            return entry;
        };
        auto event = failure("cooperative_deadlock", main_thread, 0);
        event["waits"] = Json::array({describe(main_wait, 0)});
        for (const auto& job : jobs_) {
            if (job->exited) { continue; }
            auto entry = job->wait ? describe(*job->wait, job->scope->id()) : Json{{"guest_thread_id", job->scope->id()}};
            entry["suspended"] = job->suspensions != 0;
            event["waits"].push_back(std::move(entry));
        }
        throw Failure{std::move(event)};
    }

    void advance_next_worker(const X86Memory& memory) {
        if (!cpu_.worker_slice_available()) { return; }
        for (std::size_t remaining = jobs_.size(); remaining; --remaining) {
            if (advance(*jobs_[next_job_++ % jobs_.size()], memory)) { return; }
        }
    }

    // Returns true when the worker ran or its wait completed.
    bool advance(Job& job, const X86Memory& memory) {
        if (job.exited || job.suspensions) { return false; }
        bool progressed = true;
        win32_.with_guest_thread_context(*job.scope, [&] {
            if (job.wait) {
                progressed = try_complete(*job.wait, job.registers.thread, memory);
                if (progressed) { job.wait.reset(); }
            } else {
                run_worker(job);
            }
        });
        return progressed;
    }

    DiagnosticCpu::WorkerImportResult dispatch(Job& job, X86ThreadState& thread, const X86Memory& memory) {
        using Result = DiagnosticCpu::WorkerImportResult;
        const auto guest_id = job.scope->id();
        if (trace_) {
            const auto guest_return = pirates::x86_abi::read32(memory.read(thread.esp, 4));
            lines_.write((std::uint64_t{guest_id} << 32) | thread.eip, guest_return, [&] {
                Json event{{"event", "iat_call_enter"}, {"guest_thread_id", guest_id}, {"eip", hex32(thread.eip)}};
                name_import(event, thread.eip);
                return event;
            });
        }
        if (thread.eip == exit_thread.guest_address) {
            thread.eax = pirates::x86_abi::read32(memory.read(thread.esp, 8), 4);
            return Result::exited;
        }
        if (control(thread, memory, guest_id)) { return Result::completed; }
        if (auto wait = begin_wait(thread, memory)) {
            if (try_complete(*wait, thread, memory)) { return Result::completed; }
            job.wait = std::move(wait);
            return Result::pending;
        }
        if (thread.eip == get_message_) { reject_import("blocking_message_queue", thread, guest_id); }
        if (Win32Media::is_input_enumeration(thread.eip) || Win32Media::is_input_object_enumeration(thread.eip)) {
            reject_import("guest_callback", thread, guest_id);
        }
        if (win32_.invoke(thread, memory) || diagnostic_import_(thread, memory)) { return Result::completed; }
        reject_import("unimplemented", thread, guest_id);
    }

    void run_worker(Job& job) {
        const auto guest_id = job.scope->id();
        const auto& state = job.registers.thread;
        try {
            const auto slice = cpu_.step_worker(job.registers, [&](auto& thread, const auto& memory) {
                return dispatch(job, thread, memory);
            });
            if (slice.stop) {
                auto event = failure("cooperative_worker_execution_stopped", state, guest_id);
                event["reason"] = slice.stop->reason == DiagnosticCpu::ExecutionStop::Reason::instruction_budget
                    ? "instruction_budget" : "slice_timeout";
                event["last_executed_eip"] = hex32(slice.stop->last_executed_eip);
                throw Failure{std::move(event)};
            }
            if (slice.step.kind == pirates::GuestStepKind::halt) {
                job.exited = true;
                job.exit_code = slice.exit_code;
                win32_.complete_guest_thread(*job.scope);
                if (trace_) {
                    print_trace(Json{{"event", "cooperative_thread_exited"}, {"guest_thread_id", guest_id},
                                     {"exit_code", hex32(slice.exit_code)}});
                }
            } else if (slice.step.kind == pirates::GuestStepKind::unsupported_instruction) {
                auto event = failure("unsupported_cooperative_worker_instruction", state, guest_id);
                event["detail"] = slice.step.instruction;
                throw Failure{std::move(event)};
            }
        } catch (const X86MemoryFault& error) {
            auto event = failure("cooperative_worker_memory_fault", state, guest_id);
            event["detail"] = error.what();
            if (const auto& access = error.access()) {
                event["guest_address"] = hex32(access->address);
                event["size"] = access->size;
            }
            throw Failure{std::move(event)};
        } catch (const std::exception& error) {
            auto event = failure("cooperative_worker_runtime_error", state, guest_id);
            name_import(event, state.eip);
            event["detail"] = error.what();
            throw Failure{std::move(event)};
        }
    }

    DiagnosticCpu& cpu_;
    Win32Thunks& win32_;
    pirates::ManualWin32Clock& clock_;
    pirates::GuestExecutor execute_;
    void* context_;
    const ImportHandler& diagnostic_import_;
    const std::span<const Pe32ImportThunk> known_;
    const std::span<const Pe32UnimplementedImport> unresolved_;
    const bool trace_;
    const std::uint32_t create_;
    const std::uint32_t resume_;
    const std::uint32_t exit_code_;
    const std::uint32_t wait_one_;
    const std::uint32_t wait_many_;
    const std::uint32_t sleep_;
    const std::uint32_t enter_section_;
    const std::uint32_t get_message_;
    std::vector<std::unique_ptr<Job>> jobs_;
    std::size_t next_job_{};
    bool failed_{};
    ImportTraceLines lines_;
};

// Loads the requested DLLs and reports what each one is and which of its imports stay unimplemented.
pirates::DiagnosticGuestModules load_guest_modules(const Options& options, const fs::path& target,
                                                   std::span<const Pe32ImportThunk> imports) {
    pirates::DiagnosticGuestModules loaded(options.guest_modules, target.parent_path(), imports);
    for (const auto& module : loaded.modules()) {
        const auto& image = module->image;
        Json event{{"event", "guest_module_loaded"}, {"module", module->name}, {"sha256", module->sha256},
                   {"guest_base", hex32(image.base())}, {"preferred_base", hex32(image.preferred_base())},
                   {"image_size", image.size()},
                   {"entry", hex32(image.entry_rva() ? image.base() + image.entry_rva() : 0)},
                   {"exports", image.exports().size()}, {"unimplemented_imports", Json::array()}};
        for (const auto& missing : image.unimplemented_imports()) {
            event["unimplemented_imports"].push_back(normalized_module(missing.module) + "!" + missing.symbol);
        }
        print_trace(event);
    }
    return loaded;
}

void trace_guest_exports(DiagnosticCpu& cpu, const pirates::DiagnosticGuestModules& modules) {
    std::vector<std::uint32_t> targets;
    for (const auto& module : modules.modules()) {
        for (const auto& entry : module->image.exports()) {
            if (entry.guest_address) { targets.push_back(entry.guest_address); }
        }
    }
    cpu.trace_module_calls(std::move(targets), [&modules](const DiagnosticCpu::ExportCall& call) {
        for (const auto& module : modules.modules()) {
            const auto exports = module->image.exports();
            const auto entry = std::ranges::find(exports, call.target, &pirates::Pe32Export::guest_address);
            if (entry == exports.end()) { continue; }
            Json event{{"event", "guest_export_return"}, {"module", module->name}, {"ordinal", entry->ordinal},
                       {"guest_return", hex32(call.return_address)}, {"result_eax", hex32(call.result)},
                       {"instructions", call.instructions}};
            if (!entry->name.empty()) { event["symbol"] = entry->name; }
            if (const auto abi = decorated_abi(entry->name)) {
                auto& arguments = event["arguments"] = Json::array();
                const auto count = std::min<std::size_t>(abi->stack_bytes / 4, call.arguments.size());
                for (const auto value : std::span(call.arguments).first(count)) { arguments.push_back(hex32(value)); }
            }
            print_trace(event);
            return;
        }
    });
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    TraceBuffer trace_buffer;
    try {
        const auto options = parse_args(argc, argv);
        if (options.help || (options.target.empty() && !options.list_imports)) {
            std::cout << "Usage: PiratesPe32Diagnostic [--strict-stubs] [--stub-abi FILE] [--report FILE]\n"
                         "                            [--data-dir DIR] [--max-instructions N] [--crt-heap-mib 4-64]\n"
                         "                            [--guest-arg TEXT] [--guest-env NAME=VALUE]\n"
                         "                            [--instruction-budget-only] [--vulkan-d3d9]\n"
                         "                            [--cooperative-threads]\n"
                         "                            [--guest-module DLL]... [--trace-guest-exports]\n"
                         "                            [--vulkan-d3d9-headless-fullscreen WIDTH HEIGHT HZ]\n"
                         "                            [--d3d9-full]\n"
                         "                            [--trace-thunk-entry] [--trace-thunk-address ADDRESS]\n"
                         "                            [--trace-d3d9-return]\n"
                         "                            [--input-script FILE] [--stop-after-frames N] [--virtual-mips N]\n"
                         "                            [--capture-frames DIR] [--capture-every N] [--capture-limit M]\n"
                         "                            TARGET\n"
                         "       PiratesPe32Diagnostic --list-imports\n";
            return options.help ? 0 : 2;
        }
        if (!options.list_imports && (options.report.empty() || (fs::exists(options.report) &&
            (fs::equivalent(options.target, options.report) ||
             (!options.abi_file.empty() && fs::equivalent(options.abi_file, options.report)))))) {
            throw std::invalid_argument("Report path must differ from the target and ABI file");
        }
        const auto abi = read_abi(options.abi_file);
        const auto target = fs::absolute(options.target);
        const auto bytes = options.list_imports ? std::vector<std::byte>{} : read_target(target);
        const auto data_directory = options.data_directory.empty() ? target.parent_path() : options.data_directory;
        auto input_events = options.input_script.empty() ? std::vector<pirates::DiagnosticInputEvent>{} :
                                                           pirates::read_input_script(options.input_script);
        if (!options.fullscreen_mode &&
            std::ranges::contains(input_events, true, &pirates::DiagnosticInputEvent::due_frame)) {
            throw std::invalid_argument("Input events timed by frame require --vulkan-d3d9-headless-fullscreen");
        }
        std::optional<pirates::DiagnosticCapture> capture;
        if (!options.capture.directory.empty()) { capture.emplace(options.capture, data_directory); }
        const auto runtime_imports = Win32Thunks::imports();
        std::vector<Pe32ImportThunk> imports(runtime_imports.begin(), runtime_imports.end());
        const auto heap_imports = pirates::Win32ProcessHeap::imports();
        imports.insert(imports.end(), heap_imports.begin(), heap_imports.end());
        const auto module_imports = Win32Thunks::main_module_imports();
        imports.insert(imports.end(), module_imports.begin(), module_imports.end());
        const auto file_mapping_imports = Win32Thunks::file_mapping_imports();
        imports.insert(imports.end(), file_mapping_imports.begin(), file_mapping_imports.end());
        constexpr std::array diagnostic_imports{
            Pe32ImportThunk{"kernel32.dll", std::string_view("ExitProcess"), pirates::diagnostic_exit_thunk},
            set_crt_app_type,
            get_crt_fmode,
            get_crt_commode,
            set_crt_control_fp,
            set_crt_control87,
            run_crt_initializers,
            register_crt_exit,
            run_crt_exit,
            crt_exit,
            get_crt_main_arguments,
            crt_memset,
            get_command_line,
            crt_malloc,
            crt_free,
            crt_msize,
            crt_memmove,
            crt_setlocale,
            crt_string_construct,
            crt_string_construct_cstr,
            crt_string_construct_copy,
            crt_string_destruct,
            crt_delete_array,
            crt_is_mb_lead,
            get_startup_info,
            get_key_state,
            send_input,
            get_crt_argv,
            crt_strchr,
            crt_strrchr,
            crt_strstr,
            load_icon,
            load_library,
            get_proc_address,
            free_library,
            get_module_file_name,
            crt_stricmp,
            get_file_version_info_size,
            get_file_version_info,
            query_version_value,
            crt_atoi,
            crt_isdigit,
            crt_strncmp,
            crt_vsprintf,
            crt_sprintf,
            crt_vsnprintf,
            crt_tolower,
            crt_delete_scalar,
            crt_strlwr,
            crt_strupr,
            crt_isspace,
            crt_atof,
            crt_ci_pow,
            crt_qsort,
            miles_startup,
            miles_shutdown,
            miles_open_driver,
            miles_close_driver,
            miles_driver_config,
            miles_enumerate_providers,
            miles_open_provider,
            miles_close_provider,
            miles_allocate_2d,
            miles_allocate_3d,
            miles_release_2d,
            miles_release_3d,
            miles_init_2d,
            miles_status_2d,
            miles_status_3d,
            miles_rate_2d,
            miles_open_stream,
            miles_close_stream,
            miles_stream_ms,
            miles_open_listener,
            miles_close_listener,
            variant_init,
            variant_clear,
            sys_string_len,
            wide_char_to_multi_byte,
            crt_strncpy,
            message_box,
        };
        imports.insert(imports.end(), diagnostic_imports.begin(), diagnostic_imports.end());
        const auto crt_imports = pirates::DiagnosticCrt::imports();
        imports.insert(imports.end(), crt_imports.begin(), crt_imports.end());
        if (options.vulkan_d3d9) {
            const auto d3d9_imports = Win32D3d9::imports();
            imports.insert(imports.end(), d3d9_imports.begin(), d3d9_imports.end());
        }
        if (options.cooperative_threads) {
            const auto thread_imports = Win32Thunks::guest_thread_imports();
            imports.insert(imports.end(), thread_imports.begin(), thread_imports.end());
            const auto scheduler_imports = DiagnosticCooperativeThreads::imports();
            imports.insert(imports.end(), scheduler_imports.begin(), scheduler_imports.end());
        }
        if (options.list_imports) {
            auto listed = Json::array();
            const auto add = [&](const Pe32ImportThunk& entry, bool partial) {
                Json item{{"module", entry.module}, {"partial", partial}};
                if (const auto* name = std::get_if<std::string_view>(&entry.symbol)) { item["symbol"] = *name; }
                else { item["ordinal"] = std::get<std::uint16_t>(entry.symbol); }
                listed.push_back(std::move(item));
            };
            for (const auto& entry : imports) { add(entry, false); }
            add({"msvcr71.dll", std::string_view("_acmdln"), 0}, false);
            add({"ole32.dll", std::string_view("CoCreateInstance"), 0}, true); // Only the classes the game asks for.
            std::cout << listed.dump() << '\n';
            return 0;
        }
        const auto callable_import_count = imports.size();
        imports.push_back({"msvcr71.dll", std::string_view("_acmdln"), pirates::diagnostic_crt_data_exports});
        const auto guest_modules = load_guest_modules(options, target, imports);
        const auto image = Pe32Image::load(bytes, guest_modules.binding(), Pe32MissingImports::trap);
        std::vector<Pe32UnimplementedImport> unresolved(image.unimplemented_imports().begin(),
                                                        image.unimplemented_imports().end());
        for (const auto& module : guest_modules.modules()) {
            unresolved.append_range(module->image.unimplemented_imports());
        }
        // A DLL allocates from the process heap what the game itself takes from its CRT heap.
        constexpr std::uint32_t module_process_heap = 32 * 1024 * 1024;
        DiagnosticCpu cpu(image, std::span(imports).first(callable_import_count), options.instruction_limit,
                          options.vulkan_d3d9, options.instruction_budget_only, options.crt_heap_capacity,
                          options.cooperative_threads ? DiagnosticCooperativeThreads::capacity : 0,
                          guest_modules.images(),
                          options.guest_modules.empty() ? DiagnosticCpu::heap_size : module_process_heap, options.full_d3d9);
        DiagnosticResources resources(image);
        DiagnosticModules modules(std::span(imports).first(callable_import_count), options.vulkan_d3d9, guest_modules);
        auto thread = cpu.initial_state();
        const auto memory = cpu.memory();
        DiagnosticDxDiag dxdiag(cpu.com_address(), memory);
        const auto create_com_instance = std::ranges::find_if(unresolved, [](const auto& entry) {
            return entry.symbol == "CoCreateInstance" && normalized_module(entry.module) == "ole32.dll";
        });
        const auto main_arguments = prepare_main_arguments(options, target, cpu.crt_arguments_address(), memory);
        pirates::x86_abi::write32(memory.write(pirates::diagnostic_crt_data_exports, 4), 0,
                                 main_arguments.command_line);
        const auto crt_data = cpu.crt_data_address();
        const auto crt_argv = crt_data + crt_argv_offset;
        pirates::x86_abi::write32(memory.write(crt_data + crt_fmode_offset, 4), 0, _O_TEXT);
        pirates::x86_abi::write32(memory.write(crt_argv, 4), 0, 0);
        const auto locale_address = crt_data + crt_locale_offset;
        DiagnosticLocale locale(locale_address, memory.write(locale_address, crt_locale_capacity));
        const auto media = std::make_shared<Win32Media>(Win32MediaConfig{cpu.media_address(),
                                                                       DiagnosticCpu::media_size, true});
        const auto clock = std::make_shared<pirates::ManualWin32Clock>();
        const auto validation = options.vulkan_d3d9 ? std::make_shared<pirates::smoke::VulkanValidationLog>() : nullptr;
        std::uint64_t fullscreen_frames{};
        std::exception_ptr capture_failure;
        std::optional<Win32Thunks> thunks;
        std::shared_ptr<Win32D3d9> d3d9;
        if (const auto mode = options.fullscreen_mode) {
            pirates::Win32D3d9HeadlessFullscreen fullscreen{
                .mode = *mode, .scheduler = std::make_shared<DiagnosticRefreshScheduler>(clock),
                .guest_window_is_live = [&](std::uint32_t window) {
                    return thunks && thunks->owns_live_top_level_window(window);
                }};
            auto count_frame = [&, mode = *mode](const pirates::Win32D3d9Frame& frame) {
                if (frame.width != mode.width || frame.height != mode.height || frame.guest_format != mode.format) {
                    return false;
                }
                ++fullscreen_frames;
                try {
                    if (const auto written = capture ? capture->frame(fullscreen_frames, frame) : std::nullopt) {
                        const auto name = written->file.u8string();
                        print_trace(Json{{"event", "frame_captured"}, {"frame", fullscreen_frames},
                                         {"virtual_elapsed_ns", clock->elapsed().count()}, {"width", frame.width},
                                         {"height", frame.height},
                                         {"fnv1a64", std::format("{:016x}", written->hash)},
                                         {"file", std::string(name.begin(), name.end())}});
                    }
                } catch (...) {
                    // Presentation must not report a host file error to the guest.
                    capture_failure = std::current_exception();
                    cpu.request_halt();
                }
                if (fullscreen_frames == options.stop_after_frames) { cpu.request_halt(); }
                return true;
            };
            if (options.full_d3d9) {
                d3d9 = pirates::smoke::make_vulkan_d3d9_full(
                    cpu.graphics_address(), DiagnosticCpu::full_graphics_size, validation, std::move(fullscreen),
                    std::move(count_frame), [](std::string_view detail) {
                        print_trace(Json{{"event", "d3d9_report"}, {"severity", "error"}, {"detail", detail}});
                    });
            } else {
                d3d9 = pirates::smoke::make_vulkan_d3d9_headless_fullscreen(
                    cpu.graphics_address(), DiagnosticCpu::graphics_size, validation, std::move(fullscreen),
                    std::move(count_frame));
            }
        } else if (validation) {
            d3d9 = pirates::smoke::make_vulkan_d3d9_bridge(cpu.graphics_address(), DiagnosticCpu::graphics_size, validation);
        }
        thunks.emplace(
            data_directory, Win32Thunks::MessageHandler{},
            media, pirates::Win32ThunkOptions{.clock = clock, .headless_diagnostics = true, .d3d9 = std::move(d3d9)});
        thunks->configure_process_heap(cpu.heap_address(), memory.write(cpu.heap_address(), cpu.heap_capacity()));
        thunks->configure_file_mappings(
            [&](std::span<const std::byte> contents) { return cpu.map_read_only_file(contents); },
            [&](std::uint32_t address) { return cpu.unmap_file_view(address); });
        thunks->configure_main_module(image.base(), target.native());
        for (const auto& module : guest_modules.modules()) {
            thunks->add_guest_module(module->image.base(), module->path.filename().native());
        }
        pirates::GuestHeap crt_heap(memory.write(cpu.crt_heap_address(), cpu.crt_heap_capacity()),
                                    cpu.crt_heap_address());
        std::map<std::uint32_t, CrtStringStorage> crt_string_storage;
        pirates::DiagnosticInput input(std::move(input_events), *thunks, *clock, fullscreen_frames);
        pirates::DiagnosticCrt crt(cpu, crt_heap, *thunks,
                                   {[&](auto left, auto right) { return locale.compare_case_insensitive(left, right); },
                                    [&] { return locale.c_ctype(); }},
                                   [](std::string_view text) {
                                       print_trace(Json{{"event", "guest_debug_output"}, {"text", text}});
                                   }, input);
        crt.configure_environment(options.guest_environment);
        DiagnosticMilesLifecycle miles(cpu, *media, *thunks);
        ImportTrace trace(cpu, unresolved, abi, options.strict);
        ThunkEntryTrace thunk_entry{cpu, *thunks, image, std::span(imports).first(callable_import_count),
                                    unresolved, options.trace_thunk_entry, options.trace_d3d9_return,
                                    options.trace_addresses, guest_modules};
        const bool trace_thunks = options.trace_thunk_entry || options.trace_d3d9_return || !options.trace_addresses.empty();
        ClockedStep clocked{cpu, *clock, options.virtual_mips, trace_thunks ? ThunkEntryTrace::step : DiagnosticCpu::step,
                            trace_thunks ? static_cast<void*>(&thunk_entry) : static_cast<void*>(&cpu)};
        const auto executor = options.virtual_mips ? ClockedStep::step : clocked.inner;
        void* context = options.virtual_mips ? static_cast<void*>(&clocked) : clocked.context;
        auto& num_lock_state = input.key_state(VK_NUMLOCK);
        const auto message_imports = [&] {
            std::array<std::uint32_t, 3> addresses{}; // PeekMessageA, GetMessageA and GetCursorPos.
            constexpr std::array<std::string_view, 3> names{"PeekMessageA", "GetMessageA", "GetCursorPos"};
            for (const auto& entry : runtime_imports) {
                const auto* name = std::get_if<std::string_view>(&entry.symbol);
                const auto found = name ? std::ranges::find(names, *name) : names.end();
                if (found != names.end()) {
                    addresses[static_cast<std::size_t>(found - names.begin())] = entry.guest_address;
                }
            }
            return addresses;
        }();
        const GuestTraceOptions harness_options{
            .extra_symbols = diagnostic_imports,
            .unimplemented_imports = unresolved,
            .handle_unimplemented_import = [&](X86ThreadState& current, const X86Memory& guest) {
                if (create_com_instance != unresolved.end() && current.eip == create_com_instance->guest_address &&
                    DiagnosticDxDiag::requests_provider(current, guest)) {
                    dxdiag.create(current, guest, thunks->com_initialized());
                    return true;
                }
                if (create_com_instance != unresolved.end() && current.eip == create_com_instance->guest_address &&
                    DiagnosticDxDiag::requests_shell_link(current, guest)) {
                    dxdiag.refuse_class(current, guest, thunks->com_initialized());
                    return true;
                }
                if (const auto handled = dxdiag.invoke(current, guest)) {
                    return *handled;
                }
                if (current.eip == set_crt_app_type.guest_address) {
                    // This void cdecl setter records guest startup mode without changing the host CRT.
                    const auto saved_eax = current.eax;
                    pirates::x86_abi::cdecl_call(current, guest, 1, [saved_eax](auto args) {
                        print_trace(Json{{"event", "crt_app_type"}, {"value", args[0]}});
                        return saved_eax;
                    });
                    return true;
                }
                if (current.eip == get_crt_fmode.guest_address || current.eip == get_crt_commode.guest_address) {
                    const auto offset = current.eip == get_crt_fmode.guest_address ? crt_fmode_offset : crt_commode_offset;
                    pirates::x86_abi::cdecl_call(current, guest, 0, [address = crt_data + offset](auto) {
                        return address;
                    });
                    return true;
                }
                if (crt.invoke(current, guest)) {
                    return true;
                }
                // Only _control87 can change the denormal mask, and the shared model rejects that request.
                if (current.eip == set_crt_control_fp.guest_address || current.eip == set_crt_control87.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 2, [&](auto args) {
                        return cpu.control_fp(args[0], args[1]);
                    });
                    return true;
                }
                if (current.eip == run_crt_initializers.guest_address) {
                    cpu.begin_initializers(current, guest);
                    return true;
                }
                if (current.eip == register_crt_exit.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 1, [&](auto args) {
                        return cpu.register_exit_callback(args[0]);
                    });
                    return true;
                }
                if (current.eip == run_crt_exit.guest_address || current.eip == crt_exit.guest_address) {
                    cpu.begin_exit_callbacks(current, guest, current.eip == crt_exit.guest_address);
                    return true;
                }
                if (current.eip == get_crt_main_arguments.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 5, [&](auto args) {
                        using pirates::x86_abi::read32;
                        using pirates::x86_abi::write32;
                        if (args[3] != 0 || read32(guest.read(args[4], 4)) != 0) {
                            throw std::runtime_error("Diagnostic __getmainargs requires wildcard expansion and new mode off");
                        }
                        const auto argc_out = guest.write(args[0], 4);
                        const auto argv_out = guest.write(args[1], 4);
                        const auto env_out = guest.write(args[2], 4);
                        // Diagnostic arguments come from explicit launch options, including on repeated calls.
                        const auto argv = copy_argument_vector(main_arguments.argv, crt_heap, guest);
                        if (!argv) {
                            return std::uint32_t{0xffffffff};
                        }
                        write32(guest.write(crt_argv, 4), 0, argv);
                        write32(argc_out, 0, static_cast<std::uint32_t>(main_arguments.argv.size()));
                        write32(argv_out, 0, argv);
                        write32(env_out, 0, main_arguments.environment);
                        return 0u;
                    });
                    return true;
                }
                if (current.eip == get_crt_argv.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 0, [crt_argv](auto) { return crt_argv; });
                    return true;
                }
                if (current.eip == crt_memset.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 3, [&](auto args) {
                        if (args[2]) {
                            std::ranges::fill(guest.write(args[0], args[2]), static_cast<std::byte>(args[1] & 0xffu));
                        }
                        return args[0];
                    });
                    return true;
                }
                if (current.eip == get_command_line.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 0, [&](auto) { return main_arguments.command_line; });
                    return true;
                }
                if (current.eip == crt_malloc.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 1, [&](auto args) {
                        return crt_heap.allocate(args[0]).address;
                    });
                    return true;
                }
                if (current.eip == crt_msize.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 1, [&](auto args) {
                        const auto bytes = crt_heap.allocation_size(args[0]);
                        if (!bytes) {
                            throw X86MemoryFault("Diagnostic CRT _msize requires a live guarded allocation",
                                                 {X86MemoryAccess::read, args[0], 1});
                        }
                        return std::max(1u, *bytes);
                    });
                    return true;
                }
                if (current.eip == crt_free.guest_address || current.eip == crt_delete_array.guest_address ||
                    current.eip == crt_delete_scalar.guest_address) {
                    const auto saved_eax = current.eax;
                    pirates::x86_abi::cdecl_call(current, guest, 1, [&](auto args) {
                        const auto address = args[0];
                        if (address) {
                            const auto status = crt_heap.free(address);
                            if (status != pirates::GuestHeapStatus::ok) {
                                throw pirates::X86MemoryFault(
                                    status == pirates::GuestHeapStatus::corrupted_guard ?
                                        "Diagnostic CRT free found a corrupted allocation guard" :
                                        "Diagnostic CRT free received an invalid allocation pointer",
                                    {pirates::X86MemoryAccess::write, address, 1});
                            }
                            crt_string_storage.erase(address);
                        }
                        return saved_eax;
                    });
                    return true;
                }
                if (current.eip == crt_memmove.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 3, [&](auto args) {
                        if (args[2]) {
                            const auto source = guest.read(args[1], args[2]);
                            const auto destination = guest.write(args[0], args[2]);
                            std::memmove(destination.data(), source.data(), source.size());
                        }
                        return args[0];
                    });
                    return true;
                }
                if (current.eip == crt_strchr.guest_address || current.eip == crt_strrchr.guest_address) {
                    const bool reverse = current.eip == crt_strrchr.guest_address;
                    pirates::x86_abi::cdecl_call(current, guest, 2, [&](auto args) {
                        const auto text = guest.text(args[0]);
                        const auto byte = static_cast<unsigned char>(args[1]);
                        if (!byte) {
                            return args[0] + static_cast<std::uint32_t>(text.size());
                        }
                        const auto character = static_cast<char>(byte);
                        const auto offset = reverse ? text.rfind(character) : text.find(character);
                        return offset == std::string_view::npos ? 0u : args[0] + static_cast<std::uint32_t>(offset);
                    });
                    return true;
                }
                if (current.eip == crt_strstr.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 2, [&](auto args) {
                        const auto text = guest.text(args[0]);
                        const auto needle = guest.text(args[1]);
                        const auto offset = text.find(needle);
                        return offset == std::string_view::npos ? 0u : args[0] + static_cast<std::uint32_t>(offset);
                    });
                    return true;
                }
                if (current.eip == crt_stricmp.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 2, [&](auto args) {
                        const auto left = guest.text(args[0]);
                        const auto right = guest.text(args[1]);
                        return static_cast<std::uint32_t>(locale.compare_case_insensitive(left, right));
                    });
                    return true;
                }
                if (current.eip == crt_strlwr.guest_address || current.eip == crt_strupr.guest_address) {
                    const auto conversion = current.eip == crt_strlwr.guest_address
                        ? DiagnosticLocale::Case::lower : DiagnosticLocale::Case::upper;
                    pirates::x86_abi::cdecl_call(current, guest, 1, [&](auto args) {
                        locale.map_string_case(guest, args[0], conversion);
                        return args[0];
                    });
                    return true;
                }
                if (current.eip == crt_atoi.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 1, [&](auto args) {
                        return locale.parse_decimal_integer(guest.string(args[0]));
                    });
                    return true;
                }
                if (current.eip == crt_qsort.guest_address) {
                    cpu.begin_qsort(current, guest);
                    return true;
                }
                if (current.eip == miles_startup.guest_address) {
                    miles.startup(current, guest);
                    return true;
                }
                if (current.eip == miles_shutdown.guest_address) {
                    miles.shutdown(current, guest);
                    return true;
                }
                if (current.eip == miles_open_driver.guest_address) {
                    miles.open_driver(current, guest);
                    return true;
                }
                if (current.eip == miles_close_driver.guest_address) {
                    miles.close_driver(current, guest);
                    return true;
                }
                if (current.eip == miles_driver_config.guest_address) {
                    miles.driver_config(current, guest);
                    return true;
                }
                if (current.eip == miles_enumerate_providers.guest_address) {
                    miles.enumerate_providers(current, guest);
                    return true;
                }
                if (current.eip == miles_open_provider.guest_address) {
                    miles.open_provider(current, guest);
                    return true;
                }
                if (current.eip == miles_close_provider.guest_address) {
                    miles.close_provider(current, guest);
                    return true;
                }
                if (current.eip == miles_allocate_2d.guest_address || current.eip == miles_allocate_3d.guest_address) {
                    const auto kind = current.eip == miles_allocate_3d.guest_address
                        ? DiagnosticMilesLifecycle::SampleKind::positional : DiagnosticMilesLifecycle::SampleKind::ordinary;
                    miles.allocate_sample(current, guest, kind);
                    return true;
                }
                if (current.eip == miles_release_2d.guest_address || current.eip == miles_release_3d.guest_address) {
                    const auto kind = current.eip == miles_release_3d.guest_address
                        ? DiagnosticMilesLifecycle::SampleKind::positional : DiagnosticMilesLifecycle::SampleKind::ordinary;
                    miles.release_sample(current, guest, kind);
                    return true;
                }
                if (current.eip == miles_init_2d.guest_address) {
                    miles.init_sample(current, guest);
                    return true;
                }
                if (current.eip == miles_status_2d.guest_address || current.eip == miles_status_3d.guest_address ||
                    current.eip == miles_rate_2d.guest_address) {
                    const auto kind = current.eip == miles_status_3d.guest_address
                        ? DiagnosticMilesLifecycle::SampleKind::positional : DiagnosticMilesLifecycle::SampleKind::ordinary;
                    miles.sample_value(current, guest, kind, current.eip == miles_rate_2d.guest_address);
                    return true;
                }
                if (current.eip == miles_open_stream.guest_address) {
                    miles.open_stream(current, guest);
                    return true;
                }
                if (current.eip == miles_close_stream.guest_address) {
                    miles.close_stream(current, guest);
                    return true;
                }
                if (current.eip == miles_stream_ms.guest_address) {
                    miles.stream_milliseconds(current, guest);
                    return true;
                }
                if (current.eip == miles_open_listener.guest_address) {
                    miles.open_listener(current, guest);
                    return true;
                }
                if (current.eip == miles_close_listener.guest_address) {
                    miles.close_listener(current, guest);
                    return true;
                }
                if (current.eip == variant_init.guest_address) {
                    const auto saved_eax = current.eax;
                    pirates::x86_abi::stdcall(current, guest, 1, [&](auto args) {
                        // Native x86 VariantInit clears the full 16-byte wire record.
                        std::ranges::fill(guest.write(args[0], 16), std::byte{});
                        return saved_eax;
                    });
                    return true;
                }
                if (current.eip == variant_clear.guest_address) {
                    auto result = current;
                    std::optional<std::uint16_t> unsupported;
                    pirates::x86_abi::stdcall(result, guest, 1, [&](auto args) {
                        std::uint16_t type{};
                        const auto tag = guest.read(args[0], sizeof(type));
                        std::memcpy(&type, tag.data(), sizeof(type));
                        if (type == VT_UI4) {
                            // Only the type is cleared for this non-owning value.
                            std::ranges::fill(guest.write(args[0], sizeof(type)), std::byte{});
                        } else if (type == VT_BSTR) {
                            return dxdiag.clear_bstr(result, guest, args[0]);
                        } else if (type != VT_EMPTY) {
                            unsupported = type;
                        }
                        return static_cast<std::uint32_t>(S_OK);
                    });
                    if (unsupported) {
                        print_trace(Json{{"event", "unsupported_variant_clear_type"}, {"severity", "fatal"},
                                         {"module", variant_clear.module}, {"symbol", "VariantClear"}, {"ordinal", 9},
                                         {"variant_type", *unsupported}, {"eip", hex32(current.eip)},
                                         {"guest_return", hex32(result.eip)}});
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == sys_string_len.guest_address) {
                    auto result = current;
                    std::optional<std::uint32_t> length;
                    pirates::x86_abi::stdcall(result, guest, 1, [&](auto args) {
                        length = dxdiag.bstr_length(guest, args[0]);
                        return length.value_or(0);
                    });
                    if (!length) {
                        print_trace(Json{{"event", "unsupported_bstr_pointer"}, {"severity", "fatal"},
                                         {"module", sys_string_len.module}, {"symbol", "SysStringLen"}, {"ordinal", 7},
                                         {"eip", hex32(current.eip)}, {"guest_return", hex32(result.eip)}});
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == wide_char_to_multi_byte.guest_address) {
                    auto result = current;
                    bool unsupported = false;
                    pirates::x86_abi::stdcall(result, guest, 8, [&](auto args) {
                        unsupported = (args[0] != CP_ACP && args[0] != GetACP()) || args[1] ||
                                      (args[3] != UINT32_MAX && args[3] > INT32_MAX) || args[6] || args[7];
                        return unsupported ? 0u : convert_guest_acp(result, guest, args);
                    });
                    if (unsupported) {
                        print_trace(Json{{"event", "unsupported_acp_conversion"}, {"severity", "fatal"},
                                         {"module", wide_char_to_multi_byte.module}, {"symbol", "WideCharToMultiByte"},
                                         {"eip", hex32(current.eip)}, {"guest_return", hex32(result.eip)}});
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == message_box.guest_address) {
                    auto result = current;
                    std::uint32_t type{};
                    std::string_view text;
                    std::string_view caption;
                    pirates::x86_abi::stdcall(result, guest, 4, [&](auto args) -> std::uint32_t {
                        type = args[3];
                        if (type != MB_OK) {
                            return 0;
                        }
                        text = args[1] ? guest.string(args[1]) : std::string_view{};
                        caption = args[2] ? guest.string(args[2]) : std::string_view{};
                        return IDOK;
                    });
                    if (type != MB_OK) {
                        print_trace(Json{{"event", "unsupported_message_box"}, {"severity", "fatal"},
                                         {"module", message_box.module}, {"symbol", "MessageBoxA"}, {"type", type},
                                         {"eip", hex32(current.eip)}, {"guest_return", hex32(result.eip)}});
                        return false;
                    }
                    if (options.trace_thunk_entry) {
                        try {
                            Json event{{"event", "headless_message_box"}, {"module", message_box.module},
                                       {"symbol", "MessageBoxA"}, {"guest_return", hex32(result.eip)},
                                       {"text", diagnostic_message_text(text)},
                                       {"caption", diagnostic_message_text(caption)}};
                            if (text.size() > message_trace_limit) {
                                event["text_truncated"] = true;
                            }
                            if (caption.size() > message_trace_limit) {
                                event["caption_truncated"] = true;
                            }
                            print_trace(event);
                        } catch (...) {
                            // A trace sink must not change the headless result.
                        }
                    }
                    current = result;
                    return true;
                }
                if (current.eip == crt_atof.guest_address) {
                    auto result = current;
                    std::string_view unsupported;
                    pirates::x86_abi::cdecl_call(result, guest, 1, [&](auto args) {
                        const auto value = locale.parse_decimal_double(guest.string(args[0]));
                        if (!value) {
                            unsupported = "numeric_profile";
                        } else {
                            switch (cpu.push_x87_return(*value)) {
                            case DiagnosticCpu::X87Return::pushed: break;
                            case DiagnosticCpu::X87Return::stack_full: unsupported = "x87_stack_full"; break;
                            case DiagnosticCpu::X87Return::pending_exception: unsupported = "x87_pending_exception"; break;
                            }
                        }
                        return current.eax;
                    });
                    if (!unsupported.empty()) {
                        print_trace(Json{{"event", "unsupported_crt_atof"}, {"severity", "fatal"},
                                         {"module", crt_atof.module}, {"symbol", "atof"},
                                         {"reason", unsupported}, {"eip", hex32(current.eip)}});
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == crt_ci_pow.guest_address) {
                    auto result = current;
                    using Power = DiagnosticCpu::X87Power;
                    auto outcome = Power::completed;
                    pirates::x86_abi::cdecl_call(result, guest, 0, [&](auto) {
                        outcome = cpu.evaluate_x87_power();
                        return current.eax;
                    });
                    std::string_view reason;
                    switch (outcome) {
                    case Power::completed: break;
                    case Power::stack_underflow: reason = "x87_stack_underflow"; break;
                    case Power::pending_exception: reason = "x87_pending_exception"; break;
                    case Power::control_profile: reason = "x87_control_profile"; break;
                    case Power::numeric_profile: reason = "numeric_profile"; break;
                    }
                    if (!reason.empty()) {
                        Json event{{"event", "unsupported_crt_ci_pow"}, {"severity", "fatal"},
                                   {"module", crt_ci_pow.module}, {"symbol", "_CIpow"}, {"reason", reason},
                                   {"eip", hex32(current.eip)}, {"guest_return", hex32(result.eip)}};
                        if (options.strict) {
                            event["x87"] = cpu.x87_operands();
                        }
                        print_trace(event);
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == crt_strncmp.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 3, [&](auto args) {
                        return compare_guest_prefix(guest, args[0], args[1], args[2]);
                    });
                    return true;
                }
                if (current.eip == crt_strncpy.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 3, [&](auto args) {
                        return copy_guest_prefix(guest, args[0], args[1], args[2]);
                    });
                    return true;
                }
                const bool via_argument_list = current.eip == crt_vsprintf.guest_address;
                if (via_argument_list || current.eip == crt_sprintf.guest_address) {
                    const auto& thunk = via_argument_list ? crt_vsprintf : crt_sprintf;
                    const bool fatal_unsupported = !via_argument_list || options.strict;
                    auto result = current;
                    bool unsupported = false;
                    pirates::x86_abi::cdecl_call(result, guest, via_argument_list ? 3u : 2u, [&](auto args) {
                        const auto format = guest.string(args[1]);
                        // The cdecl frame check covers the return address and both fixed sprintf arguments.
                        const auto first_word = via_argument_list ? args[2] : current.esp + 12;
                        const auto text = pirates::format_legacy_text(format, first_word, guest);
                        if (!text) {
                            unsupported = true;
                            Json event{{"event", "unsupported_crt_format"},
                                       {"severity", fatal_unsupported ? "fatal" : "warning"},
                                       {"module", thunk.module},
                                       {"symbol", std::get<std::string_view>(thunk.symbol)},
                                       {"eip", hex32(current.eip)},
                                       {"format_address", hex32(args[1])}};
                            if (options.strict) {
                                event.update(cpu.snapshot());
                            }
                            print_trace(event);
                            return UINT32_MAX;
                        }
                        const auto output = guest.write(args[0], text->size() + 1);
                        std::memcpy(output.data(), text->c_str(), output.size());
                        return static_cast<std::uint32_t>(text->size());
                    });
                    if (unsupported && fatal_unsupported) {
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == crt_vsnprintf.guest_address) {
                    auto result = current;
                    bool unsupported = false;
                    pirates::x86_abi::cdecl_call(result, guest, 4, [&](auto args) {
                        const auto formatted = pirates::format_legacy_text(guest.string(args[2]), args[3], guest);
                        if (!formatted) {
                            unsupported = true;
                            Json event{{"event", "unsupported_crt_format"},
                                       {"severity", "fatal"},
                                       {"module", crt_vsnprintf.module},
                                       {"symbol", std::get<std::string_view>(crt_vsnprintf.symbol)},
                                       {"eip", hex32(current.eip)},
                                       {"format_address", hex32(args[2])}};
                            if (options.strict) {
                                event.update(cpu.snapshot());
                            }
                            print_trace(event);
                            return UINT32_MAX;
                        }
                        const std::string_view literal = *formatted;
                        const std::size_t capacity = args[1];
                        const auto copied = std::min(literal.size(), capacity);
                        // MSVCR71 includes the NUL only when the text is shorter than the buffer.
                        const auto write_size = copied + (literal.size() < capacity ? 1u : 0u);
                        if (write_size != 0) {
                            const auto output = guest.write(args[0], write_size);
                            std::memmove(output.data(), literal.data(), output.size());
                        }
                        return literal.size() > capacity ? UINT32_MAX : static_cast<std::uint32_t>(literal.size());
                    });
                    if (unsupported) {
                        return false;
                    }
                    current = result;
                    return true;
                }
                const bool lowercasing = current.eip == crt_tolower.guest_address;
                const bool spacing = current.eip == crt_isspace.guest_address;
                if (lowercasing || spacing || current.eip == crt_isdigit.guest_address) {
                    const auto& thunk = lowercasing ? crt_tolower : spacing ? crt_isspace : crt_isdigit;
                    auto result = current;
                    bool unsupported = false;
                    pirates::x86_abi::cdecl_call(result, guest, 1, [&](auto args) {
                        const auto value = args[0];
                        constexpr std::uint32_t first_negative_byte = 0xffffff80;
                        if (value <= UINT8_MAX || value >= first_negative_byte) {
                            if (lowercasing) {
                                return locale.lowercase_int(value);
                            }
                            if (value == UINT32_MAX) {
                                return 0u;
                            }
                            const auto character = static_cast<unsigned char>(value);
                            return spacing ? locale.space_mask(character) : locale.digit_mask(character);
                        }
                        unsupported = true;
                        Json event{{"event", "unsupported_ctype_argument"},
                                   {"severity", options.strict ? "fatal" : "warning"},
                                   {"module", thunk.module},
                                   {"symbol", std::get<std::string_view>(thunk.symbol)},
                                   {"eip", hex32(current.eip)},
                                   {"argument", hex32(value)}};
                        if (options.strict) {
                            event.update(cpu.snapshot());
                        }
                        print_trace(event);
                        return lowercasing ? value : 0u;
                    });
                    if (unsupported && options.strict) {
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == load_icon.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 2, [&](auto args) {
                        try {
                            return resources.load_icon(args[0], args[1], guest);
                        } catch (const pirates::Win32ResourceError& fault) {
                            current.last_error = fault.code;
                            return std::uint32_t{0};
                        }
                    });
                    return true;
                }
                if (current.eip == load_library.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 1, [&](auto args) {
                        return modules.load(guest.string(args[0]), current);
                    });
                    return true;
                }
                if (current.eip == get_proc_address.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 2, [&](auto args) {
                        return modules.lookup(args[0], args[1], current, guest);
                    });
                    return true;
                }
                if (current.eip == free_library.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 1, [&](auto args) {
                        return modules.release(args[0], current);
                    });
                    return true;
                }
                if (current.eip == get_module_file_name.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 3, [&](auto args) {
                        const auto capacity = args[2];
                        if (!capacity) {
                            current.last_error = ERROR_INSUFFICIENT_BUFFER;
                            return std::uint32_t{0};
                        }
                        const auto* module = guest_modules.find(args[0]);
                        if (args[0] && args[0] != image.base() && !module) {
                            current.last_error = ERROR_MOD_NOT_FOUND;
                            return std::uint32_t{0};
                        }
                        const auto& path = module ? module->guest_path : main_arguments.argv.front();
                        const auto length = std::min(path.size(), std::size_t{capacity - 1});
                        const auto output = guest.write(args[1], length + 1);
                        std::memcpy(output.data(), path.data(), length);
                        output.back() = std::byte{};
                        if (length < path.size()) {
                            current.last_error = ERROR_INSUFFICIENT_BUFFER;
                            return capacity;
                        }
                        current.last_error = ERROR_SUCCESS;
                        return static_cast<std::uint32_t>(length);
                    });
                    return true;
                }
                if (current.eip == get_file_version_info_size.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 2, [&](auto args) {
                        if (args[1]) {
                            pirates::x86_abi::write32(guest.write(args[1], sizeof(std::uint32_t)), 0, 0);
                        }
                        try {
                            check_version_filename(guest, args[0], main_arguments.argv.front());
                            // Windows reserves a second copy of the bytes plus a DWORD for ANSI query data.
                            const auto size = resources.version_info(guest).size();
                            current.last_error = ERROR_SUCCESS;
                            return static_cast<std::uint32_t>(size) * 2u + 4u;
                        } catch (const pirates::Win32ResourceError& fault) {
                            current.last_error = fault.code;
                            return 0u;
                        }
                    });
                    return true;
                }
                if (current.eip == get_file_version_info.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 4, [&](auto args) {
                        if (args[2] < version_fixed_end) {
                            current.last_error = ERROR_INSUFFICIENT_BUFFER;
                            return 0u;
                        }
                        try {
                            check_version_filename(guest, args[0], main_arguments.argv.front());
                            resources.copy_version_info(guest, args[3], args[2]);
                            current.last_error = ERROR_SUCCESS;
                            return 1u;
                        } catch (const pirates::Win32ResourceError& fault) {
                            current.last_error = fault.code;
                            return 0u;
                        }
                    });
                    return true;
                }
                if (current.eip == query_version_value.guest_address) {
                    auto result = current;
                    bool unsupported = false;
                    pirates::x86_abi::stdcall(result, guest, 4, [&](auto args) {
                        const auto sub_block = args[1] ? guest.string(args[1]) : std::string_view{};
                        const bool root = sub_block.find_first_not_of('\\') == std::string_view::npos;
                        const bool translation = !root && is_version_translation_path(sub_block);
                        const auto table = root || translation ? std::string{} : file_version_table(sub_block);
                        unsupported = !root && !translation && table.empty();
                        if (unsupported) {
                            Json event{{"event", "unsupported_version_query"},
                                       {"severity", options.strict ? "fatal" : "warning"},
                                       {"module", query_version_value.module},
                                       {"symbol", "VerQueryValueA"},
                                       {"eip", hex32(current.eip)},
                                       {"sub_block_address", hex32(args[1])}};
                            if (options.strict) {
                                event.update(cpu.snapshot());
                            }
                            print_trace(event);
                            if (options.strict) {
                                return 0u;
                            }
                        }
                        auto length_output = args[3] ? guest.write(args[3], sizeof(std::uint32_t))
                                                     : std::span<std::byte>{};
                        if (!length_output.empty()) {
                            pirates::x86_abi::write32(length_output, 0, 0);
                        }
                        if (unsupported) {
                            result.last_error = ERROR_RESOURCE_TYPE_NOT_FOUND;
                            return 0u;
                        }
                        if (root) {
                            return query_root_version_value(guest, args, length_output, result);
                        }
                        if (translation) {
                            return query_version_translation(guest, args, length_output, result);
                        }
                        return query_file_version(guest, args, length_output, result, table);
                    });
                    if (unsupported && options.strict) {
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == crt_setlocale.guest_address) {
                    pirates::x86_abi::cdecl_call(current, guest, 2, [&](auto args) {
                        return locale.set(args[0], args[1], guest);
                    });
                    return true;
                }
                if (current.eip == crt_is_mb_lead.guest_address) {
                    // Model the measured MSVCR71 single-byte startup mode, independent of setlocale.
                    // A guest _setmbcp call still stops at the unresolved import.
                    pirates::x86_abi::cdecl_call(current, guest, 1, [](auto) { return std::uint32_t{0}; });
                    return true;
                }
                if (current.eip == get_startup_info.guest_address) {
                    const auto saved_eax = current.eax;
                    pirates::x86_abi::stdcall(current, guest, 1, [&](auto args) {
                        // Default diagnostic process startup carries no inherited handles or window settings.
                        const auto info = guest.write(args[0], guest_startup_info_size);
                        std::ranges::fill(info, std::byte{});
                        pirates::x86_abi::write32(info, 0, guest_startup_info_size);
                        pirates::x86_abi::write32(info, 4, main_arguments.empty_string);
                        pirates::x86_abi::write32(info, 8, main_arguments.empty_string);
                        pirates::x86_abi::write32(info, 12, main_arguments.executable_path);
                        constexpr auto guest_invalid_handle = 0xffffffffu;
                        pirates::x86_abi::write32(info, 56, guest_invalid_handle);
                        pirates::x86_abi::write32(info, 60, guest_invalid_handle);
                        pirates::x86_abi::write32(info, 64, guest_invalid_handle);
                        return saved_eax;
                    });
                    return true;
                }
                if (current.eip == get_key_state.guest_address) {
                    pirates::x86_abi::stdcall(current, guest, 1, [&](auto args) {
                        if (args[0] > 0xffu) {
                            current.last_error = ERROR_INVALID_PARAMETER;
                        }
                        return args[0] <= 0xffu ? input.key_state(static_cast<std::uint8_t>(args[0])) : 0u;
                    });
                    return true;
                }
                if (current.eip == send_input.guest_address) {
                    auto result = current;
                    std::string_view unsupported;
                    std::optional<std::uint32_t> rejected_record;
                    pirates::x86_abi::stdcall(result, guest, 3, [&](auto args) {
                        constexpr std::size_t input_bytes = 28;
                        constexpr std::uint32_t pressed = 0x8000u;
                        constexpr std::uint32_t toggled = 1u;
                        const auto count = args[0];
                        if (!count || count > 2) {
                            unsupported = "input_count";
                            return 0u;
                        }
                        if (args[2] != input_bytes) {
                            unsupported = "input_size";
                            return 0u;
                        }

                        const auto inputs = guest.read(args[1], count * input_bytes);
                        auto pending_state = num_lock_state;
                        for (std::uint32_t index = 0; index < count; ++index) {
                            const auto record = inputs.subspan(index * input_bytes, input_bytes);
                            const auto kind = pirates::x86_abi::read32(record);
                            // This DWORD contains the virtual key and a zero scan code.
                            const auto key = pirates::x86_abi::read32(record, 4);
                            const auto flags = pirates::x86_abi::read32(record, 8);
                            if (kind != INPUT_KEYBOARD || key != VK_NUMLOCK ||
                                (flags != 0 && flags != KEYEVENTF_KEYUP)) {
                                unsupported = "keyboard_profile";
                                rejected_record = index;
                                return 0u;
                            }
                            if (flags == KEYEVENTF_KEYUP) {
                                pending_state &= ~pressed;
                            } else if (!(pending_state & pressed)) {
                                pending_state = (pending_state ^ toggled) | pressed;
                            }
                        }
                        num_lock_state = pending_state;
                        return count;
                    });
                    if (!unsupported.empty()) {
                        Json event{{"event", "unsupported_send_input"}, {"severity", "fatal"},
                                   {"module", send_input.module}, {"symbol", "SendInput"},
                                   {"reason", unsupported}, {"num_lock_state", num_lock_state},
                                   {"eip", hex32(current.eip)}, {"guest_return", hex32(result.eip)}};
                        if (rejected_record) {
                            event["record_index"] = *rejected_record;
                        }
                        print_trace(event);
                        return false;
                    }
                    current = result;
                    return true;
                }
                const bool construct_from_cstr = current.eip == crt_string_construct_cstr.guest_address;
                const bool construct_copy = current.eip == crt_string_construct_copy.guest_address;
                if (construct_copy || construct_from_cstr || current.eip == crt_string_construct.guest_address) {
                    // MSVCP71 x86 thiscall passes the object address in ECX.
                    const auto address = cpu.guest_ecx();
                    auto result = current;
                    std::string_view unsupported;
                    const auto arity = construct_copy || construct_from_cstr ? 1u : 0u;
                    pirates::x86_abi::stdcall(result, guest, arity, [&](auto args) {
                        const auto object = guest.write(address, crt_string_object_size);
                        std::span<const std::byte> source;
                        if (construct_copy) {
                            const auto source_address = args[0];
                            const auto source_object = guest.read(source_address, crt_string_object_size);
                            const auto size = pirates::x86_abi::read32(source_object, crt_string_size_offset);
                            const auto capacity = pirates::x86_abi::read32(source_object, crt_string_capacity_offset);
                            if (std::uint64_t{address} + crt_string_object_size > source_address &&
                                std::uint64_t{source_address} + crt_string_object_size > address) {
                                unsupported = "overlapping_objects";
                                return current.eax;
                            }
                            if (size > capacity || capacity < crt_string_inline_capacity) {
                                unsupported = "source_layout";
                                return current.eax;
                            }
                            if (capacity == crt_string_inline_capacity) {
                                source = source_object.subspan(crt_string_buffer_offset, size);
                            } else {
                                const auto pointer = pirates::x86_abi::read32(source_object, crt_string_buffer_offset);
                                const auto storage = crt_string_storage.find(pointer);
                                if (storage == crt_string_storage.end() || storage->second.owner != source_address ||
                                    storage->second.capacity != capacity) {
                                    unsupported = "source_external_storage";
                                    return current.eax;
                                }
                                if (std::uint64_t{address} + crt_string_object_size > pointer &&
                                    std::uint64_t{pointer} + capacity + 1 > address) {
                                    unsupported = "overlapping_source_storage";
                                    return current.eax;
                                }
                                source = guest.read(pointer, size);
                            }
                        } else if (construct_from_cstr) {
                            const auto text = guest.string(args[0]);
                            source = std::as_bytes(std::span(text.data(), text.size()));
                        }
                        const auto length = static_cast<std::uint32_t>(source.size());
                        const auto capacity = length | crt_string_inline_capacity;
                        auto buffer = object.subspan(crt_string_buffer_offset);
                        std::uint32_t backing_address = 0;
                        if (capacity > crt_string_inline_capacity) {
                            const auto allocation = crt_heap.allocate(capacity + 1);
                            if (allocation.status != pirates::GuestHeapStatus::ok) {
                                unsupported = "out_of_memory";
                                return current.eax;
                            }
                            try {
                                crt_string_storage.emplace(allocation.address, CrtStringStorage{address, capacity});
                            } catch (const std::bad_alloc&) {
                                static_cast<void>(crt_heap.free(allocation.address));
                                unsupported = "out_of_memory";
                                return current.eax;
                            }
                            backing_address = allocation.address;
                            buffer = guest.write(backing_address, source.size() + 1);
                        }
                        if (!source.empty()) {
                            std::memmove(buffer.data(), source.data(), source.size());
                        }
                        buffer[source.size()] = std::byte{};
                        if (backing_address) {
                            pirates::x86_abi::write32(object, crt_string_buffer_offset, backing_address);
                        }
                        pirates::x86_abi::write32(object, crt_string_size_offset, length);
                        pirates::x86_abi::write32(object, crt_string_capacity_offset, capacity);
                        return address;
                    });
                    if (!unsupported.empty()) {
                        const auto& thunk = construct_copy ? crt_string_construct_copy : crt_string_construct_cstr;
                        print_trace(Json{{"event", "unsupported_crt_string_constructor"}, {"severity", "fatal"},
                                         {"module", thunk.module}, {"symbol", std::get<std::string_view>(thunk.symbol)},
                                         {"reason", unsupported}, {"eip", hex32(current.eip)},
                                         {"guest_return", hex32(result.eip)}});
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (current.eip == crt_string_destruct.guest_address) {
                    auto result = current;
                    std::string_view unsupported;
                    const auto address = cpu.guest_ecx();
                    pirates::x86_abi::stdcall(result, guest, 0, [&](auto) {
                        const auto object = guest.read(address, crt_string_object_size);
                        const auto current_capacity = pirates::x86_abi::read32(object, crt_string_capacity_offset);
                        auto storage = crt_string_storage.end();
                        if (current_capacity > crt_string_inline_capacity) {
                            storage = crt_string_storage.find(pirates::x86_abi::read32(object, crt_string_buffer_offset));
                            if (storage == crt_string_storage.end() || storage->second.owner != address ||
                                storage->second.capacity != current_capacity) {
                                unsupported = "external_storage";
                                return current.eax;
                            }
                        }
                        // Validate every object write before retiring external storage.
                        const auto first = guest.write(address + crt_string_buffer_offset, 1);
                        const auto length = guest.write(address + crt_string_size_offset, sizeof(std::uint32_t));
                        const auto capacity = guest.write(address + crt_string_capacity_offset, sizeof(std::uint32_t));
                        if (storage != crt_string_storage.end()) {
                            if (crt_heap.free(storage->first) != pirates::GuestHeapStatus::ok) {
                                unsupported = "allocation_guard";
                                return current.eax;
                            }
                            crt_string_storage.erase(storage);
                        }
                        first.front() = std::byte{};
                        pirates::x86_abi::write32(length, 0, 0);
                        pirates::x86_abi::write32(capacity, 0, crt_string_inline_capacity);
                        return current.eax;
                    });
                    if (!unsupported.empty()) {
                        print_trace(Json{{"event", "unsupported_crt_string_destructor"}, {"severity", "fatal"},
                                         {"module", crt_string_destruct.module}, {"symbol", crt_string_destructor_name},
                                         {"reason", unsupported}, {"eip", hex32(current.eip)},
                                         {"guest_return", hex32(result.eip)}});
                        return false;
                    }
                    current = result;
                    return true;
                }
                if (options.vulkan_d3d9) {
                    const auto method = options.full_d3d9 ? Win32D3d9::describe_full(current.eip)
                                                          : Win32D3d9::describe(current.eip);
                    if (method && !method->interface_name.empty()) {
                        Json event{{"event", "unsupported_d3d9_method"}, {"severity", "fatal"},
                                   {"module", method->module}, {"interface", method->interface_name},
                                   {"eip", hex32(current.eip)}};
                        const auto* slot = std::get_if<std::uint16_t>(&method->symbol);
                        if (slot) {
                            event["slot"] = *slot;
                        } else {
                            event["symbol"] = std::get<std::string_view>(method->symbol);
                        }
                        if (options.strict) {
                            if (const auto continuation = checked_image_return(image, current, guest)) {
                                event["guest_return"] = hex32(*continuation);
                                if (method->interface_name == "IDirect3DTexture9" &&
                                    slot && *slot == d3d9_get_surface_level_slot) {
                                    try {
                                        event["get_surface_level_inputs"] = d3d9_surface_level_inputs(current, guest);
                                    } catch (const X86MemoryFault&) {
                                        // Preserve the method blocker when the argument frame cannot be read.
                                    }
                                }
                            }
                            event.update(cpu.snapshot());
                        }
                        print_trace(event);
                        return false;
                    }
                }
                return trace.missing_call(current, guest);
            },
            .begin_import_callback = [&](X86ThreadState& current, const X86Memory& guest) {
                if (Win32Media::is_input_enumeration(current.eip)) {
                    return begin_input_enumeration(cpu, current, guest, media->plan_input_enumeration(current, guest));
                }
                if (Win32Media::is_input_object_enumeration(current.eip)) {
                    return begin_input_enumeration(cpu, current, guest,
                                                   media->plan_input_object_enumeration(current, guest));
                }
                if (input.scripted() && std::ranges::contains(message_imports, current.eip)) {
                    const bool wait = current.eip == message_imports[1];
                    input.update();
                    if (current.eip == message_imports[2]) { return false; }
                    const auto frame = guest.read(current.esp, (wait ? 5 : 6) * sizeof(std::uint32_t));
                    const auto record = pirates::x86_abi::read32(frame, 4);
                    const bool remove = wait || (pirates::x86_abi::read32(frame, 20) & PM_REMOVE);
                    if (wait) {
                        if (pirates::x86_abi::read32(frame, 8) || pirates::x86_abi::read32(frame, 12) ||
                            pirates::x86_abi::read32(frame, 16)) {
                            throw std::runtime_error("GetMessageA filters are not supported with an input script");
                        }
                        input.wait_for_message("GetMessageA");
                    }
                    if (!thunks->invoke(current, guest)) { return false; }
                    if (remove && current.eax == TRUE) {
                        const auto message = guest.read(record, 12);
                        input.message_removed(pirates::x86_abi::read32(message, 4),
                                              pirates::x86_abi::read32(message, 8));
                    }
                    return true;
                }
                if (const auto dispatch = thunks->plan_window_dispatch(current, guest)) {
                    const auto& message = dispatch->message;
                    const std::array arguments{message.window, message.message, message.wparam,
                                               std::bit_cast<std::uint32_t>(message.lparam)};
                    cpu.begin_stdcall_callback(current, guest, dispatch->procedure, std::span(arguments),
                        [](X86ThreadState& completed, const X86Memory& completed_guest) {
                            const auto result = completed.eax;
                            pirates::x86_abi::stdcall(completed, completed_guest, 1, [&](auto) { return result; });
                        });
                    return true;
                }
                return false;
            },
        };
        std::optional<DiagnosticCooperativeThreads> workers;
        if (options.cooperative_threads) {
            workers.emplace(cpu, *thunks, *clock, executor, context, harness_options.handle_unimplemented_import,
                            std::span(imports).first(callable_import_count), unresolved,
                            options.trace_thunk_entry);
        }
        if (options.trace_guest_exports) { trace_guest_exports(cpu, guest_modules); }
        cpu.begin_module_startup(thread, memory);
        const auto result = GuestHarness(*thunks, std::cerr, harness_options).run(
            thread, memory, workers ? DiagnosticCooperativeThreads::step : executor,
            workers ? static_cast<void*>(&*workers) : context);
        const bool cooperative_failed = workers && workers->failed();
        workers.reset();
        const auto print_summary = [&] {
            if (!input.scripted() && !capture && !options.stop_after_frames) { return; }
            print_trace(Json{{"event", "run_summary"}, {"frames_delivered", fullscreen_frames},
                             {"frames_captured", capture ? capture->captured() : 0},
                             {"virtual_elapsed_ns", clock->elapsed().count()},
                             {"instructions_executed", cpu.instructions_executed()},
                             {"input_events_delivered", input.delivered()}, {"input_events_total", input.total()}});
        };
        thunks.reset();
        write_report(options.report, trace.cpp_report());
        if (validation) {
            validation->require_clean();
        }
        if (capture_failure) { std::rethrow_exception(capture_failure); }
        if (cooperative_failed) {
            print_summary();
            return static_cast<int>(GuestRunResult::fault);
        }
        if (const auto stop = cpu.execution_stop()) {
            const auto budget = stop->reason == DiagnosticCpu::ExecutionStop::Reason::instruction_budget;
            Json event{{"event", "execution_stopped"}, {"severity", "fatal"},
                       {"reason", budget ? "instruction_budget" : "slice_timeout"},
                       {"detail", budget ? "Guest instruction budget exhausted" : "Guest execution timed out"},
                       {"eip", hex32(thread.eip)}, {"eax", hex32(thread.eax)}, {"esp", hex32(thread.esp)},
                       {"instruction_limit", options.instruction_limit},
                       {"instructions_executed", options.instruction_limit - stop->instructions_remaining}};
            if (stop->last_executed_eip) {
                event["last_executed_eip"] = hex32(stop->last_executed_eip);
            }
            if (options.fullscreen_mode) {
                event["frames_delivered"] = fullscreen_frames;
                event["virtual_elapsed_ns"] = clock->elapsed().count();
            }
            print_trace(event);
            print_summary();
            return static_cast<int>(GuestRunResult::fault);
        }
        if (result == GuestRunResult::completed && cpu.halt_requested()) {
            print_trace(Json{{"event", "execution_stopped"}, {"severity", "info"}, {"reason", "frame_limit"},
                             {"eip", hex32(thread.eip)}, {"frames_delivered", fullscreen_frames},
                             {"virtual_elapsed_ns", clock->elapsed().count()},
                             {"instructions_executed", cpu.instructions_executed()}});
        } else if (result == GuestRunResult::completed) {
            if (options.fullscreen_mode) {
                print_trace(Json{{"event", "headless_fullscreen_complete"}, {"frames_delivered", fullscreen_frames},
                                 {"virtual_elapsed_ns", clock->elapsed().count()}});
            }
            print_trace(Json{{"event", "execution_complete"}, {"guest_exit_code", cpu.exit_code()}});
        }
        print_summary();
        return static_cast<int>(result);
    } catch (const std::exception& error) {
        print_trace(Json{{"event", "diagnostic_error"}, {"severity", "fatal"}, {"detail", error.what()}});
        return 2;
    }
}
