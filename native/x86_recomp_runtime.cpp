#include "x86_recomp_runtime.hpp"
#include "x86_recomp_coverage.hpp"
#include "x86_code_fallback.hpp"
#include "x86_code_watch.hpp"
#include "x86_recomp_replay.hpp"
#include "x86_recomp_seh.hpp"

#include "guest_harness.hpp"
#include "vulkan_replay_capture.hpp"
#include "win32_media.hpp"
#include "win32_presenter.hpp"
#include "win32_resources.hpp"
#include "win32_thunks.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace pirates::recomp {
namespace {

constexpr std::uint32_t stack_size = 1024 * 1024;
constexpr std::uint32_t media_size = 8 * 1024 * 1024;
constexpr std::uint32_t first_thunk = 0xf1000000;
constexpr std::uint32_t exit_thunk = 0xf1100000;
constexpr std::uint32_t missing_thunk_base = 0xf3000000;
constexpr std::uint32_t missing_thunk_end = 0xf4000000;
constexpr std::uint32_t return_address = missing_thunk_end;
constexpr std::uint32_t default_step_limit = 10'000'000;
constexpr x86::CallSignature process_attach_abi{x86::CallConvention::stdcall_call, 3};
constexpr auto eax = static_cast<std::size_t>(x86::Reg::eax);
constexpr auto esp = static_cast<std::size_t>(x86::Reg::esp);

struct LiftedInvocation {
    bool (*step)(x86::GuestContext&);
    x86::GuestContext& guest;
    bool executed{};
};

void run_lifted_step(void* context) {
    auto& invocation = *static_cast<LiftedInvocation*>(context);
    invocation.executed = invocation.step(invocation.guest);
}

struct Options {
    std::filesystem::path data_directory = L".";
    std::vector<std::uint32_t> arguments;
    std::optional<std::filesystem::path> coverage_dump;
    std::optional<std::uint32_t> trap_limit;
    std::optional<std::uint32_t> step_limit;
    std::optional<std::uint32_t> winmain_rva;
    std::filesystem::path record_trace;
    std::filesystem::path play_trace;
    std::filesystem::path offscreen;
    bool vulkan = false;
    bool help = false;
};

std::uint32_t parse_dword(std::wstring_view argument, std::string_view option) {
    int base = 10;
    if (argument.starts_with(L"0x") || argument.starts_with(L"0X")) {
        argument.remove_prefix(2);
        base = 16;
    }
    if (argument.empty() || !std::ranges::all_of(argument, [](wchar_t c) { return c <= 127; })) {
        throw std::invalid_argument(std::string(option) + " requires a decimal or hexadecimal 32-bit unsigned integer");
    }
    std::string digits(argument.size(), '\0');
    std::ranges::transform(argument, digits.begin(), [](wchar_t c) { return static_cast<char>(c); });
    std::uint32_t value{};
    const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
    if (result.ec != std::errc{} || result.ptr != digits.data() + digits.size()) {
        throw std::invalid_argument(std::string(option) + " requires a decimal or hexadecimal 32-bit unsigned integer");
    }
    return value;
}

Options parse_options(int argc, wchar_t** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view option(argv[i]);
        if (option == L"--help") {
            options.help = true;
        } else if (option == L"--vulkan") {
            options.vulkan = true;
        } else if (option == L"--arg" && i + 1 < argc) {
            options.arguments.push_back(parse_dword(argv[++i], "--arg"));
        } else if (option == L"--trap-limit" && i + 1 < argc && !options.trap_limit) {
            options.trap_limit = parse_dword(argv[++i], "--trap-limit");
        } else if (option == L"--step-limit" && i + 1 < argc && !options.step_limit) {
            options.step_limit = parse_dword(argv[++i], "--step-limit");
            if (*options.step_limit == 0) {
                throw std::invalid_argument("--step-limit must be positive");
            }
        } else if (option == L"--winmain-rva" && i + 1 < argc && !options.winmain_rva) {
            options.winmain_rva = parse_dword(argv[++i], "--winmain-rva");
        } else if ((option == L"--record-trace" || option == L"--play-trace" || option == L"--offscreen") &&
                   i + 1 < argc && argv[i + 1][0] && !std::wstring_view(argv[i + 1]).starts_with(L"--")) {
            auto& path = option == L"--record-trace" ? options.record_trace
                        : option == L"--play-trace" ? options.play_trace : options.offscreen;
            path = std::filesystem::absolute(argv[++i]).lexically_normal();
        } else if ((option == L"--coverage-dump" || option == L"--bring-up") && !options.coverage_dump) {
            if (i + 1 < argc && !std::wstring_view(argv[i + 1]).starts_with(L"--")) {
                options.coverage_dump = argv[++i];
            } else {
                options.coverage_dump = option == L"--bring-up" ? L"bring-up.json" : L"coverage.json";
            }
            if (options.coverage_dump->empty()) {
                throw std::invalid_argument("--coverage-dump requires a nonempty path");
            }
        } else if (option == L"--data-dir" && i + 1 < argc) {
            options.data_directory = argv[++i];
        } else {
            throw std::invalid_argument("Unknown runtime option or missing option value. Use --help for usage.");
        }
    }
    if (!options.coverage_dump && (options.trap_limit || options.step_limit || options.winmain_rva)) {
        options.coverage_dump = options.winmain_rva ? L"bring-up.json" : L"coverage.json";
    }
    if (!options.record_trace.empty() && !options.play_trace.empty()) {
        throw std::invalid_argument("Choose either --record-trace or --play-trace");
    }
    const auto same_output = [](const auto& left, const auto& right) {
        return !left.empty() && !right.empty() &&
               (left == right || (std::filesystem::exists(left) && std::filesystem::exists(right) &&
                                  std::filesystem::equivalent(left, right)));
    };
    const auto& trace = options.record_trace.empty() ? options.play_trace : options.record_trace;
    const auto coverage_path = options.coverage_dump ? std::filesystem::absolute(*options.coverage_dump).lexically_normal()
                                                      : std::filesystem::path{};
    if (same_output(trace, options.offscreen) || same_output(trace, coverage_path) ||
        same_output(options.offscreen, coverage_path)) {
        throw std::invalid_argument("Replay, coverage, and offscreen paths must be distinct");
    }
    return options;
}

char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool same_module(std::string_view left, std::string_view right) {
    return std::ranges::equal(left, right, {}, ascii_lower, ascii_lower);
}

bool is_d3d(std::string_view module) {
    return (module.size() >= 3 && same_module(module.substr(0, 3), "d3d")) ||
           same_module(module, "ddraw.dll") || same_module(module, "dxgi.dll");
}

std::string symbol_name(const Pe32ImportSymbol& symbol) {
    if (const auto* ordinal = std::get_if<std::uint16_t>(&symbol)) {
        return "#" + std::to_string(*ordinal);
    }
    return std::string(std::get<std::string_view>(symbol));
}

std::uint32_t stack_probe_alignment(const Import& import) {
    if (import.ordinal || !same_module(import.module, "ntdll.dll")) {
        return 0;
    }
    if (import.name == "_chkstk" || import.name == "_alloca_probe") {
        return 1;
    }
    if (import.name == "_alloca_probe_8") {
        return 8;
    }
    return import.name == "_alloca_probe_16" ? 16u : 0u;
}

bool raises_software_exception(const Import& import) {
    return !import.ordinal && import.name == "RaiseException" &&
           (same_module(import.module, "kernel32.dll") || same_module(import.module, "kernelbase.dll"));
}

bool unwinds_seh(const Import& import) {
    return !import.ordinal && import.name == "RtlUnwind" &&
           (same_module(import.module, "ntdll.dll") || same_module(import.module, "kernel32.dll"));
}

std::uint32_t resolve_import(const Import& import) {
    if (same_module(import.module, "kernel32.dll") && !import.ordinal && import.name == "ExitProcess") {
        return exit_thunk;
    }
    const std::variant<std::string_view, std::uint16_t> symbol = import.ordinal
        ? std::variant<std::string_view, std::uint16_t>(*import.ordinal) : import.name;
    const auto imports = Win32Thunks::imports();
    const auto found = std::ranges::find_if(imports, [&](const Pe32ImportThunk& thunk) {
        return same_module(thunk.module, import.module) && thunk.symbol == symbol;
    });
    return found != imports.end() ? found->guest_address : 0;
}

void store_dword(std::span<std::byte> destination, std::uint32_t value) {
    static_assert(std::endian::native == std::endian::little);
    std::memcpy(destination.data(), &value, sizeof(value));
}

std::uint32_t read_dword(std::span<const std::byte> source) {
    std::uint32_t value{};
    std::memcpy(&value, source.data(), sizeof(value));
    return value;
}

void verify_vulkan_present(smoke::Win32Presenter& presenter) {
    if (!presenter.present({})) {
        presenter.check_failure();
        throw std::runtime_error("Vulkan presenter closed before accepting a frame");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        presenter.check_failure();
        const auto state = presenter.stats();
        if (state.presented > 0) {
            std::printf("Vulkan 1.3 frame presented on %s\n", state.device_name.c_str());
            return;
        }
        if (state.closed) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("Vulkan presenter did not complete a frame");
}

std::string hex(std::uint32_t value) {
    char buffer[11]{};
    std::snprintf(buffer, sizeof(buffer), "0x%08lX", static_cast<unsigned long>(value));
    return buffer;
}

struct TlsLayout {
    std::uint64_t vector_address;
    std::uint64_t block_address;
    std::uint64_t end;
};

TlsLayout layout_tls(const StaticTls& tls, std::uint64_t first_available) {
    if (!std::has_single_bit(tls.alignment)) {
        throw std::invalid_argument("Invalid static TLS alignment");
    }
    const auto vector_address = (first_available + 3u) & ~std::uint64_t{3};
    const auto first_byte = vector_address + sizeof(std::uint32_t);
    const auto mask = std::uint64_t{tls.alignment} - 1u;
    const auto block_address = (first_byte + mask) & ~mask;
    const auto bytes = std::max(std::uint64_t{tls.initial_size} + tls.zero_fill, std::uint64_t{1});
    return {vector_address, block_address, block_address + bytes};
}

int execute(const Program& program, Options options, Coverage* coverage, Win32Trace* trace,
            std::optional<ReplayOutcome>* outcome) {
    const auto arena_end = std::uint64_t{program.image_base} + program.image_size + stack_size + media_size;
    const auto tls = program.static_tls ? std::optional{layout_tls(*program.static_tls, arena_end)} : std::nullopt;
    const auto memory_end = tls ? tls->end : arena_end;
    if (program.image_base == 0 || program.image_size == 0 || program.step == nullptr ||
        memory_end > first_thunk || program.entry_va < program.image_base ||
        program.entry_va - program.image_base >= program.image_size) {
        throw std::invalid_argument("Invalid lifted image or entry point");
    }
    auto signature = program.entry_signature;
    if (program.is_dll) {
        if (!options.arguments.empty()) {
            throw std::invalid_argument("DLL entry points receive the process attach arguments automatically");
        }
        if (signature && *signature != process_attach_abi) {
            throw std::invalid_argument("DLL process attach requires a three-argument stdcall entry");
        }
        signature = process_attach_abi;
        options.arguments = {program.image_base, 1, 0};
    }
    const auto page = CodeWatch::host_page_size();
    const auto image_end = std::uint64_t{program.image_base} + program.image_size;
    const auto guard_address = (image_end + page - 1) & ~std::uint64_t{page - 1};
    const auto stack_bottom = guard_address + page;
    const auto stack_top = image_end + stack_size;
    if (stack_bottom >= stack_top || options.arguments.size() >= (stack_top - stack_bottom) / sizeof(std::uint32_t)) {
        throw std::invalid_argument("Guest arguments exceed the stack capacity");
    }

    CodeWatch watch(program.image_base, static_cast<std::size_t>(memory_end - program.image_base));
    const auto storage = watch.memory();
    const auto image = storage.first(program.image_size);
    const auto stack_offset = static_cast<std::size_t>(stack_bottom - program.image_base);
    const auto stack = storage.subspan(stack_offset, static_cast<std::size_t>(stack_top - stack_bottom));
    const auto arena = storage.subspan(program.image_size + stack_size, media_size);
    const auto stack_address = static_cast<std::uint32_t>(stack_bottom);
    const auto arena_address = static_cast<std::uint32_t>(stack_top);
    watch.protect_guard_page(static_cast<std::uint32_t>(guard_address));
    std::vector<X86MemoryRegion> regions;
    regions.reserve(program.regions.size() + 3);
    bool watches_code = false;
    for (const auto& region : program.regions) {
        if (region.rva > image.size() || region.virtual_size > image.size() - region.rva ||
            region.bytes.size() > region.virtual_size) {
            throw std::invalid_argument("Lifted image region extends outside the image");
        }
        if (region.virtual_size == 0) continue;
        const auto bytes = image.subspan(region.rva, region.virtual_size);
        if (!region.bytes.empty()) {
            std::memcpy(bytes.data(), region.bytes.data(), region.bytes.size());
        }
        const auto address = program.image_base + region.rva;
        if (region.executable) {
            watch.add_executable(address, region.virtual_size);
            watches_code = true;
        }
        regions.push_back({address, bytes, region.writable || region.executable});
    }
    if (watches_code && !program.block_end) {
        throw std::invalid_argument("Executable guest regions require lifted block bounds");
    }
    std::ranges::sort(regions, {}, &X86MemoryRegion::address);
    regions.push_back({stack_address, stack, true});
    regions.push_back({arena_address, arena, true});
    if (tls) {
        regions.push_back({static_cast<std::uint32_t>(tls->vector_address),
                           storage.subspan(static_cast<std::size_t>(tls->vector_address - program.image_base)), true});
    }
    const X86Memory memory(regions);
    if (program.initialize_image) {
        program.initialize_image(image);
    }
    if (tls) {
        const auto& init = *program.static_tls;
        if (init.index_rva > image.size() || sizeof(std::uint32_t) > image.size() - init.index_rva ||
            (init.initial_size && (init.initial_rva > image.size() || init.initial_size > image.size() - init.initial_rva))) {
            throw std::invalid_argument("Static TLS index or template is outside the lifted image");
        }
        store_dword(memory.write(program.image_base + init.index_rva, sizeof(std::uint32_t)), 0);
        store_dword(memory.write(static_cast<std::uint32_t>(tls->vector_address), sizeof(std::uint32_t)),
                    static_cast<std::uint32_t>(tls->block_address));
        if (init.initial_size) {
            const auto source = memory.read(program.image_base + init.initial_rva, init.initial_size);
            const auto destination = memory.write(static_cast<std::uint32_t>(tls->block_address), init.initial_size);
            std::memcpy(destination.data(), source.data(), source.size());
        }
    }

    struct SpecialImport {
        const Import* import;
        std::uint32_t probe_alignment;
        bool raise_exception;
        bool unwind;
    };
    std::map<std::uint32_t, SpecialImport> specials;
    auto next_special = missing_thunk_base;
    for (const auto& import : program.imports) {
        if (import.iat_rva > image.size() || sizeof(std::uint32_t) > image.size() - import.iat_rva) {
            throw std::invalid_argument("Lifted image import slot extends outside the image");
        }
        static_cast<void>(memory.read(program.image_base + import.iat_rva, sizeof(std::uint32_t)));
        auto address = resolve_import(import);
        if (address == 0) {
            if (next_special == missing_thunk_end) {
                throw std::invalid_argument("Too many unresolved imports in lifted image");
            }
            address = next_special++;
            specials.emplace(address, SpecialImport{&import, stack_probe_alignment(import),
                                                      raises_software_exception(import), unwinds_seh(import)});
        }
        store_dword(image.subspan(import.iat_rva, sizeof(address)), address);
    }

    x86::GuestContext guest;
    guest.eip = program.entry_va;
    guest.memory = storage;
    guest.memory_base = program.image_base;
    if (watches_code) {
        watch.reset();
        guest.write_observer = &watch;
        guest.observe_write = [](void* observer, std::uint32_t pc, std::uint32_t address, std::size_t size) {
            return static_cast<CodeWatch*>(observer)->notify_write(pc, address, size);
        };
    }
    guest.gpr[esp] = arena_address;
    x86::configure_stack(guest, stack_address, arena_address, static_cast<std::uint32_t>(guard_address));
    if (tls) {
        guest.tls_vector = static_cast<std::uint32_t>(tls->vector_address);
    }
    if (coverage) {
        coverage->attach(guest);
    }
    auto media = std::make_shared<Win32Media>(Win32MediaConfig{arena_address, media_size, !options.vulkan});
    Win32ThunkOptions thunk_options;
    thunk_options.headless_diagnostics = !options.vulkan;
    thunk_options.trace = trace;
    if (program.resources.size) {
        thunk_options.resources = std::make_shared<Win32Resources>(program.image_base, program.resources.rva,
                                                                   program.resources.size, image);
    }
    Win32Thunks thunks(options.data_directory, {}, media, thunk_options);
    std::optional<smoke::Win32Presenter> presenter;
    if (options.vulkan) {
        presenter.emplace(smoke::PresentationOptions{.input_sink = [&](const HostWindowMessage& event) {
            thunks.post_primary_host_window_message(event);
        }});
        verify_vulkan_present(*presenter);
    }

    std::uint32_t last_error{};
    const auto record_thunk = [&](CoverageThunk thunk) {
        if (!coverage->begin_thunk(std::move(thunk))) {
            throw std::runtime_error("Thunk trap limit reached before dispatch");
        }
    };
    if (coverage) {
        coverage->stop("guest_fault");
    }
    bool fallback_active = false;
    std::uint64_t fallback_steps = 0;
    std::optional<std::uint32_t> unchecked_pc;
    const auto begin_unchecked = [&](std::uint32_t pc) {
        if (watches_code) {
            watch.reset();
            unchecked_pc = pc;
        }
    };
    const auto end_unchecked = [&] {
        if (unchecked_pc) {
            const auto pc = *unchecked_pc;
            unchecked_pc.reset();
            if (watch.poll(pc)) {
                guest.code_write_pending = true;
            }
        }
    };
    const auto result = [&](int code) {
        if (presenter && code == 0) {
            presenter->finish();
        }
        if (coverage) {
            coverage->code_writes(watch.events(), fallback_steps);
        }
        if (outcome) {
            *outcome = ReplayOutcome{guest.eip, guest.gpr, guest.eflags};
        }
        return code;
    };
    const auto callbacks = program.static_tls ? program.static_tls->callbacks : std::span<const std::uint32_t>{};
    std::size_t next_callback = 0;
    bool entry_started = false;
    std::optional<x86::CallSignature> active_signature;
    std::optional<ExceptionDispatch> exception;
    const auto complete_exception = [&] {
        if (!watch.executable(guest.eip)) {
            throw std::runtime_error("Guest SEH continuation is outside executable memory");
        }
        if (coverage) {
            if (const auto thunk_esp = exception->thunk_esp()) {
                coverage->thunk_return(*thunk_esp, exception->continuation());
            }
        }
        exception.reset();
        fallback_active = false;
    };
    const auto dispatch_exception = [&] {
        if (!exception->dispatch_next(guest)) {
            if (exception->is_unwind()) {
                complete_exception();
                return;
            }
            if (coverage) {
                coverage->stop("seh_unhandled");
            }
            throw std::runtime_error("Unhandled guest exception " + hex(exception->code()));
        }
        if (!watch.executable(guest.eip)) {
            throw std::runtime_error("Guest SEH handler is outside executable memory");
        }
        fallback_active = false;
    };
    const auto start_next = [&] {
        guest.gpr[esp] = arena_address;
        guest.last_control_pc = 0;
        guest.tail_dispatch = {};
        fallback_active = false;
        if (next_callback < callbacks.size()) {
            const auto rva = callbacks[next_callback++];
            if (rva >= program.image_size) {
                throw std::invalid_argument("Static TLS callback is outside the lifted image");
            }
            constexpr std::uint32_t process_attach = 1;
            const std::array arguments{program.image_base, process_attach, 0u};
            active_signature = process_attach_abi;
            x86::enter_abi(guest, program.image_base + rva, return_address, *active_signature, arguments);
        } else {
            entry_started = true;
            active_signature = signature;
            if (signature) {
                x86::enter_abi(guest, program.entry_va, return_address, *signature, options.arguments);
            } else {
                const auto size = static_cast<std::uint32_t>((options.arguments.size() + 1) * sizeof(std::uint32_t));
                guest.gpr[esp] -= size;
                auto frame = memory.write(guest.gpr[esp], size);
                store_dword(frame.first(sizeof(return_address)), return_address);
                for (std::size_t i = 0; i < options.arguments.size(); ++i) {
                    const auto offset = (i + 1) * sizeof(std::uint32_t);
                    store_dword(frame.subspan(offset, sizeof(std::uint32_t)), options.arguments[i]);
                }
                guest.eip = program.entry_va;
            }
        }
        if (coverage) {
            coverage->start(guest.eip, guest.gpr[esp], entry_started ? "entry" : "tls_callback", return_address);
        }
    };
    try {
        const NativeGuestFaultGuard native_fault_guard;
        start_next();
        for (std::uint32_t step = 0; step < options.step_limit.value_or(default_step_limit); ++step) {
            if (guest.eip == ExceptionDispatch::handler_return && exception) {
                const auto disposition = exception->handler_returned(guest, memory);
                if (disposition == ExceptionDispatch::Disposition::noncontinuable) {
                    if (coverage) {
                        coverage->stop("seh_noncontinuable");
                    }
                    throw std::runtime_error("Guest handler attempted to resume a noncontinuable exception " +
                                             hex(exception->code()));
                }
                if (disposition == ExceptionDispatch::Disposition::search) {
                    dispatch_exception();
                } else {
                    complete_exception();
                }
                continue;
            }
            if (guest.eip == return_address) {
                if (active_signature) {
                    x86::finish_abi_entry(guest, arena_address, *active_signature);
                }
                if (guest.seh_head != x86::end_of_seh_chain) {
                    throw std::runtime_error("Guest entry returned with an active SEH frame");
                }
                if (!entry_started) {
                    start_next();
                    continue;
                }
                if (coverage) {
                    coverage->stop("returned");
                }
                std::printf("EAX=%s\n", hex(guest.gpr[eax]).c_str());
                return result(program.is_dll && guest.gpr[eax] == 0 ? 1 : 0);
            }
            if (guest.eip == exit_thunk) {
                if (coverage) {
                    record_thunk({guest.eip, "kernel32.dll", "ExitProcess", {}, {}, true, false});
                }
                x86::check_stack(guest, guest.gpr[esp], 2 * sizeof(std::uint32_t));
                const auto exit_frame = memory.read(guest.gpr[esp], 2 * sizeof(std::uint32_t));
                const auto code = read_dword(exit_frame.subspan(sizeof(std::uint32_t)));
                if (coverage) {
                    coverage->finish_thunk(false);
                    coverage->stop("exit_process");
                }
                std::printf("EAX=%s\n", hex(guest.gpr[eax]).c_str());
                return result(std::bit_cast<int>(code));
            }
            if (const auto trap = specials.find(guest.eip); trap != specials.end()) {
                const auto& import = *trap->second.import;
                const auto symbol = import.ordinal ? "#" + std::to_string(*import.ordinal) : std::string(import.name);
                if (coverage) {
                    record_thunk({guest.eip, import.module, symbol, {}, import.iat_rva,
                                  trap->second.probe_alignment != 0 || trap->second.raise_exception || trap->second.unwind,
                                  is_d3d(import.module)});
                }
                if (const auto alignment = trap->second.probe_alignment) {
                    x86::return_stack_probe(guest, alignment);
                    if (coverage) {
                        coverage->finish_thunk(false);
                    }
                    continue;
                }
                if (trap->second.raise_exception || trap->second.unwind) {
                    if (exception) {
                        throw std::runtime_error(trap->second.unwind ? "Nested guest RtlUnwind is unsupported"
                                                                   : "Nested guest RaiseException is unsupported");
                    }
                    if (trap->second.unwind) {
                        exception.emplace(guest, memory, ExceptionDispatch::TargetUnwind{});
                    } else {
                        exception.emplace(guest, memory);
                    }
                    if (coverage) {
                        coverage->finish_thunk(false);
                    }
                    dispatch_exception();
                    continue;
                }
                if (coverage) {
                    coverage->stop("unimplemented_import");
                }
                throw std::runtime_error("Unimplemented import " + std::string(import.module) + "!" + symbol);
            }
            if (guest.eip < first_thunk) {
                const auto address = guest.eip;
                const auto end = watches_code ? program.block_end(address) : 0;
                const bool invalidated = watches_code && watch.invalidated(address, end > address ? end : address + 1);
                const bool interpret = invalidated || (fallback_active && end == 0 && watch.executable(address));
                std::uint32_t function = 0;
                if (coverage) {
                    function = program.function_at ? program.function_at(address)
                                                   : (address == program.entry_va ? address : 0);
                    coverage->enter_block(address, function);
                }
                guest.code_write_pending = false;
                if (interpret) {
                    guest.tail_dispatch = {};
                    const auto bytes = watch.instruction_bytes(address);
                    bool handled = false;
                    if (!bytes.empty()) {
                        if (program.fallback) {
                            begin_unchecked(address);
                            handled = program.fallback(guest);
                            end_unchecked();
                        } else {
                            handled = interpret_modified_code(guest, bytes);
                        }
                    }
                    if (!handled) {
                        if (coverage) {
                            coverage->stop("code_fallback_unsupported");
                        }
                        throw std::runtime_error("Modified guest code requires a fallback at " + hex(address));
                    }
                    ++fallback_steps;
                    fallback_active = true;
                    if (coverage) {
                        coverage->leave_block(address, function);
                    }
                    continue;
                }
                if (watches_code && (!program.is_replacement || program.is_replacement(address))) {
                    begin_unchecked(address);
                }
                LiftedInvocation invocation{program.step, guest};
                std::optional<NativeGuestFault> fault;
                try {
                    fault = native_fault_guard.invoke(run_lifted_step, &invocation);
                } catch (const x86::GuestIllegalInstruction& instruction_fault) {
                    end_unchecked();
                    if (exception) {
                        throw std::runtime_error("Nested guest illegal-instruction exception is unsupported");
                    }
                    exception.emplace(guest, memory, instruction_fault);
                    dispatch_exception();
                    continue;
                }
                if (fault) {
                    if (coverage) {
                        coverage->stop("native_exception");
                    }
                    auto message = std::format("Native guest dispatch exception 0x{:08x} at host IP 0x{:016x}",
                                               fault->code, fault->host_ip);
                    if (fault->memory) {
                        message += std::format(" ({} at host address 0x{:016x})", fault->memory->name(),
                                               fault->memory->address);
                    }
                    throw std::runtime_error(message);
                }
                end_unchecked();
                fallback_active = guest.code_write_pending;
                if (invocation.executed) {
                    if (coverage) {
                        coverage->leave_block(address, function);
                    }
                    continue;
                }
            } else {
                const auto identity = coverage ? thunks.describe(guest.eip) : std::nullopt;
                if (!coverage || identity) {
                    if (coverage) {
                        record_thunk({guest.eip, identity->module, symbol_name(identity->symbol),
                                      identity->interface_name, {}, true, is_d3d(identity->module)});
                    }
                    x86::check_stack(guest, guest.gpr[esp], sizeof(std::uint32_t));
                    X86ThreadState thread{guest.gpr[eax], guest.gpr[esp], guest.eip, last_error};
                    bool unimplemented = false;
                    guest.code_write_pending = false;
                    begin_unchecked(guest.last_control_pc ? guest.last_control_pc : guest.eip);
                    const bool invoked = thunks.invoke(thread, memory, coverage ? &unimplemented : nullptr);
                    end_unchecked();
                    fallback_active = fallback_active || guest.code_write_pending;
                    if (invoked) {
                        if (coverage) {
                            coverage->finish_thunk(unimplemented);
                        }
                        x86::check_stack(guest, thread.esp, 0);
                        if (coverage) {
                            coverage->thunk_return(guest.gpr[esp], thread.eip);
                        }
                        guest.gpr[eax] = thread.eax;
                        guest.gpr[esp] = thread.esp;
                        guest.eip = thread.eip;
                        last_error = thread.last_error;
                        continue;
                    }
                }
            }
            if (coverage) {
                coverage->lookup_miss(guest.eip);
            }
            throw std::runtime_error("No lifted block or import thunk at guest EIP " + hex(guest.eip));
        }
        if (coverage) {
            coverage->stop("step_limit");
        }
        throw std::runtime_error("Guest execution exceeded the dispatch step limit");
    } catch (const std::exception& fault) {
        try {
            end_unchecked();
        } catch (const std::exception& watch_fault) {
            std::fprintf(stderr, "Executable write-watch failed: %s\n", watch_fault.what());
        }
        if (coverage) {
            coverage->fault(&guest, fault.what());
        }
        std::fprintf(stderr, "Guest fault at EIP=%s EAX=%s ESP=%s: %s\n", hex(guest.eip).c_str(),
                     hex(guest.gpr[eax]).c_str(), hex(guest.gpr[esp]).c_str(), fault.what());
        return result(1);
    }
}

} // namespace

int run(const Program& program, int argc, wchar_t** argv) {
    std::optional<Coverage> coverage;
    std::optional<ReplaySession> replay;
    std::optional<ReplayOutcome> outcome;
    std::filesystem::path offscreen;
    int exit_code = 2;
    try {
        auto options = parse_options(argc, argv);
        if (options.help) {
            std::puts("Usage: lifted-program [--arg UINT32]... [--data-dir DIR] [--vulkan]\n"
                      "                      [--coverage-dump [FILE] | --bring-up [FILE]]\n"
                      "                      [--trap-limit UINT32] [--step-limit UINT32] [--winmain-rva RVA]\n"
                      "                      [--record-trace FILE | --play-trace FILE] [--offscreen PPM]");
            return 0;
        }
        if (options.coverage_dump) {
            std::optional<std::uint32_t> winmain;
            if (options.winmain_rva) {
                if (*options.winmain_rva >= program.image_size ||
                    std::uint64_t{program.image_base} + *options.winmain_rva >= first_thunk) {
                    throw std::invalid_argument("--winmain-rva is outside the lifted image");
                }
                winmain = program.image_base + *options.winmain_rva;
            }
            coverage.emplace(program, *options.coverage_dump, options.trap_limit, winmain);
        }
        const bool playback = !options.play_trace.empty();
        if (playback || !options.record_trace.empty()) {
            replay.emplace(playback ? options.play_trace : options.record_trace, playback, program.image_base,
                           program.entry_va, options.arguments);
        }
        offscreen = options.offscreen;
        exit_code = execute(program, std::move(options), coverage ? &*coverage : nullptr, replay ? &*replay : nullptr,
                            replay || !offscreen.empty() ? &outcome : nullptr);
    } catch (const std::exception& fault) {
        std::fprintf(stderr, "Could not start the lifted program: %s\n", fault.what());
        if (coverage) {
            coverage->fault(nullptr, fault.what());
        }
    }
    if (replay || !offscreen.empty()) {
        try {
            const auto frame_state = replay ? replay->check_outcome(exit_code, outcome)
                                            : diagnostic_frame_state(exit_code, outcome);
            if (!offscreen.empty() || (replay && replay->expects_frame())) {
                if (!outcome) {
                    throw std::runtime_error("The guest produced no state for offscreen capture");
                }
                const auto frame = smoke::capture_replay_frame(frame_state);
                if (!offscreen.empty()) {
                    smoke::write_replay_ppm(offscreen, frame);
                }
                const auto hash = smoke::hash_replay_frame(frame);
                if (replay) {
                    replay->check_frame(frame.width, frame.height, hash);
                }
                std::printf("FRAME_HASH=%016llx\n", static_cast<unsigned long long>(hash));
            }
            if (replay) {
                replay->save();
            }
        } catch (const std::exception& fault) {
            std::fprintf(stderr, "Replay or offscreen capture failed: %s\n", fault.what());
            if (coverage) {
                coverage->stop("replay_or_capture_fault");
                coverage->fault(nullptr, fault.what());
            }
            exit_code = 2;
        }
    }
    if (coverage) {
        try {
            coverage->dump(exit_code);
        } catch (const std::exception& fault) {
            std::fprintf(stderr, "Coverage dump failed: %s\n", fault.what());
            return 2;
        }
    }
    return exit_code;
}

} // namespace pirates::recomp
