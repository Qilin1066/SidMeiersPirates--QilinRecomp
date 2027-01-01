#include "guest_harness.hpp"
#include "win32_media.hpp"

#include <windows.h>

#include <algorithm>
#include <format>
#include <locale>
#include <optional>
#include <ostream>
#include <sstream>
#include <system_error>

namespace pirates {
namespace {

struct FaultCapture {
    const EXCEPTION_RECORD* record{};
    NativeGuestFault fault;
};

thread_local FaultCapture* active_fault = nullptr;
thread_local GuestHarness* active_trace = nullptr;

LONG CALLBACK capture_exception(EXCEPTION_POINTERS* pointers) noexcept {
    if (!active_fault) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const auto* record = pointers->ExceptionRecord;
    switch (record->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }

    active_fault->record = record;
    auto& fault = active_fault->fault;
    fault.code = record->ExceptionCode;
    fault.host_ip = reinterpret_cast<std::uintptr_t>(record->ExceptionAddress);
    fault.memory.reset();
    if ((fault.code == EXCEPTION_ACCESS_VIOLATION || fault.code == EXCEPTION_IN_PAGE_ERROR) &&
        record->NumberParameters >= 2) {
        fault.memory = NativeGuestFault::MemoryAccess{record->ExceptionInformation[1], record->ExceptionInformation[0]};
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

template<class T>
class ThreadLocalScope {
public:
    ThreadLocalScope(T*& slot, T* value) noexcept : slot_(slot), previous_(slot) { slot_ = value; }
    ~ThreadLocalScope() { slot_ = previous_; }
    ThreadLocalScope(const ThreadLocalScope&) = delete;
    ThreadLocalScope& operator=(const ThreadLocalScope&) = delete;

private:
    T*& slot_;
    T* previous_;
};

int filter_exception(const EXCEPTION_POINTERS* pointers, const FaultCapture& capture) noexcept {
    return pointers->ExceptionRecord == capture.record && capture.fault.code != 0 &&
           pointers->ExceptionRecord->ExceptionCode == capture.fault.code ?
           EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

__declspec(noinline) bool invoke_leaf(void (*leaf)(void*), void* context, const FaultCapture& capture) {
    // This frame has no C++ objects requiring unwind. The caller owns all diagnostic scopes.
    __try {
        leaf(context);
        return true;
    } __except (filter_exception(GetExceptionInformation(), capture)) {
        return false;
    }
}

struct GuestInvocation {
    GuestExecutor executor;
    void* context;
    X86ThreadState& thread;
    const X86Memory& memory;
    GuestStep result{};
};

void run_guest_step(void* context) {
    auto& invocation = *static_cast<GuestInvocation*>(context);
    invocation.result = invocation.executor(invocation.context, invocation.thread, invocation.memory);
}

std::string_view guest_access(X86MemoryAccess access) noexcept {
    switch (access) {
    case X86MemoryAccess::read: return "read";
    case X86MemoryAccess::write: return "write";
    case X86MemoryAccess::execute: return "execute";
    case X86MemoryAccess::string: return "read_string";
    }
    return "unknown";
}

void json_string(std::ostream& out, std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    out.put('"');
    for (const unsigned char byte : value) {
        if (byte == '"' || byte == '\\') {
            out.put('\\');
            out.put(static_cast<char>(byte));
        } else if (byte < 0x20 || byte > 0x7e) {
            out << "\\u00" << hex[byte >> 4] << hex[byte & 0xf];
        } else {
            out.put(static_cast<char>(byte));
        }
    }
    out.put('"');
}

void field(std::ostream& out, std::string_view name, std::string_view value) {
    out << ",\"" << name << "\":";
    json_string(out, value);
}

std::string hex32(std::uint32_t value) { return std::format("0x{:08x}", value); }
std::string hex64(std::uint64_t value) { return std::format("0x{:016x}", value); }

bool attach_symbol(std::ostream& out, std::span<const Pe32ImportThunk> entries, std::uint32_t address) {
    const auto match = std::ranges::find(entries, address, &Pe32ImportThunk::guest_address);
    if (match == entries.end()) {
        return false;
    }
    field(out, "module", match->module);
    if (const auto* name = std::get_if<std::string_view>(&match->symbol)) {
        field(out, "symbol", *name);
    } else {
        field(out, "symbol", std::format("#{}", std::get<std::uint16_t>(match->symbol)));
    }
    return true;
}

} // namespace

std::string_view NativeGuestFault::MemoryAccess::name() const noexcept {
    switch (operation) {
    case 0: return "read";
    case 1: return "write";
    case 8: return "execute";
    default: return "unknown";
    }
}

NativeGuestFaultGuard::NativeGuestFaultGuard() : handle_(AddVectoredExceptionHandler(1, capture_exception)) {
    if (!handle_) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "AddVectoredExceptionHandler");
    }
}

NativeGuestFaultGuard::~NativeGuestFaultGuard() { RemoveVectoredExceptionHandler(handle_); }

std::optional<NativeGuestFault> NativeGuestFaultGuard::invoke(void (*leaf)(void*), void* context) const {
    if (!leaf) {
        throw std::invalid_argument("Native guest leaf is required");
    }
    FaultCapture capture{};
    const ThreadLocalScope fault_scope(active_fault, &capture);
    return invoke_leaf(leaf, context, capture) ? std::nullopt : std::optional{capture.fault};
}

struct GuestHarness::Event {
    std::string_view kind;
    std::string_view severity;
    std::string_view source;
    std::string_view detail{};
    const X86MemoryFault* guest_memory{};
    const NativeGuestFault* native_fault{};
    std::optional<std::uint32_t> target{};
    std::optional<std::uint32_t> result_eax{};
};

GuestHarness::GuestHarness(Win32Thunks& thunks, std::ostream& output, GuestTraceOptions options)
    : thunks_(thunks), output_(output), options_(options) {}

void GuestHarness::emit(const X86ThreadState& thread, const Event& event) noexcept {
    try {
        std::ostringstream line;
        line.imbue(std::locale::classic());
        line << "{\"event\":";
        json_string(line, event.kind);
        field(line, "severity", event.severity);
        field(line, "source", event.source);
        field(line, "eip", hex32(thread.eip));
        field(line, "eax", hex32(thread.eax));
        field(line, "esp", hex32(thread.esp));
        line << ",\"host_thread\":" << GetCurrentThreadId();
        const auto target = event.target.value_or(thread.eip);
        if (event.target) {
            field(line, "target", hex32(target));
        }
        const auto missing = std::ranges::find(options_.unimplemented_imports, target,
                                               &Pe32UnimplementedImport::guest_address);
        if (missing != options_.unimplemented_imports.end()) {
            field(line, "module", missing->module);
            field(line, "symbol", missing->symbol);
        } else if (!attach_symbol(line, options_.extra_symbols, target) &&
                   !attach_symbol(line, Win32Thunks::imports(), target)) {
            if (const auto name = Win32Media::thunk_name(target); !name.empty()) {
                field(line, "symbol", name);
            }
        }
        if (!event.detail.empty()) {
            field(line, "detail", event.detail);
        }
        if (event.result_eax) {
            field(line, "result_eax", hex32(*event.result_eax));
        }
        if (event.guest_memory && event.guest_memory->access()) {
            const auto& fault = *event.guest_memory->access();
            field(line, "access", guest_access(fault.operation));
            field(line, "guest_address", hex32(fault.address));
            line << ",\"size\":" << fault.size;
        }
        if (event.native_fault) {
            const auto& fault = *event.native_fault;
            field(line, "exception_code", hex32(fault.code));
            field(line, "host_ip", hex64(fault.host_ip));
            if (fault.memory) {
                field(line, "access", fault.memory->name());
                field(line, "host_address", hex64(fault.memory->address));
            }
        }
        line << "}\n";
        const std::lock_guard lock(output_mutex_);
        output_ << line.str() << std::flush;
    } catch (...) {
        // An unavailable trace sink must not interfere with controlled fault termination.
    }
}

GuestRunResult GuestHarness::run(X86ThreadState& thread, const X86Memory& memory,
                                GuestExecutor executor, void* context) {
    try {
        if (!executor) {
            throw std::invalid_argument("Guest executor is required");
        }
        const NativeGuestFaultGuard guard;
        const ThreadLocalScope trace_scope(active_trace, this);
        for (;;) {
            GuestInvocation invocation{executor, context, thread, memory};
            if (const auto fault = guard.invoke(run_guest_step, &invocation)) {
                const auto kind = fault->memory ? "invalid_guest_memory" :
                                  fault->code == EXCEPTION_ILLEGAL_INSTRUCTION ||
                                  fault->code == EXCEPTION_PRIV_INSTRUCTION ? "unhandled_instruction" :
                                  "native_execution_fault";
                emit(thread, Event{.kind = kind, .severity = "fatal", .source = "windows", .native_fault = &*fault});
                return GuestRunResult::fault;
            }

            switch (invocation.result.kind) {
            case GuestStepKind::advance:
                continue;
            case GuestStepKind::halt:
                return GuestRunResult::completed;
            case GuestStepKind::unsupported_instruction:
                emit(thread, Event{.kind = "unhandled_instruction", .severity = "fatal",
                                   .source = "executor", .detail = invocation.result.instruction});
                return GuestRunResult::fault;
            case GuestStepKind::import_call: {
                if (options_.begin_import_callback && options_.begin_import_callback(thread, memory)) {
                    continue;
                }
                const auto before = thread;
                if (!thunks_.invoke(thread, memory)) {
                    if (options_.handle_unimplemented_import) {
                        if (options_.handle_unimplemented_import(thread, memory)) {
                            continue;
                        }
                        return GuestRunResult::fault;
                    }
                    emit(before, Event{.kind = "unimplemented_iat", .severity = "fatal", .source = "dispatcher",
                                       .target = before.eip});
                    return GuestRunResult::fault;
                }
                if (options_.trace_import_calls) {
                    emit(before, Event{.kind = "iat_call", .severity = "trace", .source = "dispatcher",
                                       .target = before.eip, .result_eax = thread.eax});
                }
                continue;
            }
            }
        }
    } catch (const X86MemoryFault& error) {
        emit(thread, Event{.kind = "invalid_guest_memory", .severity = "fatal", .source = "guest",
                           .detail = error.what(), .guest_memory = &error});
    } catch (const std::exception& error) {
        emit(thread, Event{.kind = "runtime_error", .severity = "fatal", .source = "harness",
                           .detail = error.what()});
    }
    return GuestRunResult::fault;
}

void trace_guest_memory_fault(const X86ThreadState& thread, const X86MemoryFault& fault) noexcept {
    if (active_trace) {
        active_trace->emit(thread, GuestHarness::Event{.kind = "invalid_guest_memory", .severity = "warning",
                            .source = "thunk", .detail = fault.what(), .guest_memory = &fault});
    }
}

void trace_unimplemented_thunk(const X86ThreadState& thread) noexcept {
    if (active_trace) {
        active_trace->emit(thread, GuestHarness::Event{.kind = "unimplemented_iat", .severity = "warning",
                            .source = "thunk", .target = thread.eip});
    }
}

} // namespace pirates
