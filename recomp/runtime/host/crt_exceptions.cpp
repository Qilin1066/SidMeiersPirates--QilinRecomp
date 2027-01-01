// C++ exceptions, structured exceptions and setjmp, over the guest's own structures: the chain of registrations at
// fs:[0], the tables the compiler made for each function (FuncInfo, scope tables), and its cleanup and catch code,
// which the lifter has as functions. A frame that takes an exception goes on through rt::GuestUnwind
// (guest_unwind.hpp); everything up to there runs on top of the throwing function's stack, as in the original.
//
// A fault in the game's own code (a null pointer) isn't made an exception of: it stops the game, named.
#include <algorithm>
#include <cstring>
#include <utility>

#include "crt.hpp"
#include "guest_unwind.hpp"
#include "strf.hpp"

namespace qilin::host::win {
namespace {

// EXCEPTION_RECORD
constexpr uint32_t kCode = 0, kFlags = 4, kInformation = 20, kRecordBytes = 80, kContextBytes = 716;
constexpr uint32_t kCppCode = 0xE06D7363u, kCppMagic = 0x19930520u;
constexpr uint32_t kNoncontinuable = 1, kUnwinding = 2, kExitUnwind = 4;
constexpr uint32_t kContinueExecution = 0, kContinueSearch = 1;
constexpr uint32_t kChainEnd = 0xFFFFFFFFu;

// Guest code run in the middle of a native: the registers a function keeps are put back whatever it does to them.
class KeptRegisters {
public:
    explicit KeptRegisters(rt::Context& c) : c_(c), ebx_(c.ebx), esp_(c.esp), ebp_(c.ebp), esi_(c.esi), edi_(c.edi) {}
    ~KeptRegisters() { c_.ebx = ebx_, c_.esp = esp_, c_.ebp = ebp_, c_.esi = esi_, c_.edi = edi_; }
    KeptRegisters(const KeptRegisters&) = delete;
    KeptRegisters& operator=(const KeptRegisters&) = delete;

private:
    rt::Context& c_;
    uint32_t ebx_, esp_, ebp_, esi_, edi_;
};

std::string type_name(const rt::Context& c, uint32_t type) { return type ? guest_string(c, type + 8) : "..."; }
std::string describe_exception(const rt::Context& c, uint32_t record) {
    const uint32_t code = ld32(c, record + kCode);
    if (code != kCppCode) return strf("an exception %08X", code);
    const uint32_t info = ld32(c, record + kInformation + 8), types = info ? ld32(c, info + 12) : 0;
    const uint32_t first = types && ld32(c, types) ? ld32(c, types + 4) : 0;
    return "a C++ exception of the type " + type_name(c, first ? ld32(c, first + 4) : 0);
}

// The guest goes on in the function `frame` is in, at `resume`, with esp and ebp as they are now.
[[noreturn]] void go_on(const rt::Context& c, uint32_t frame, uint32_t resume) {
    const rt::ResumableFrame* f = rt::g_resumable;
    while (f && f->entry_esp <= frame) f = f->outer;
    // (Every function that can be gone on in has ebp for its frame: pushed first, so 4 below the entry's esp.)
    if (!f || f->entry_esp != c.ebp + 4)
        rt::trap(resume,
                 "the function an exception or a longjmp goes on in isn't marked as resumable (guest_unwind.hpp)");
    if (!rt::is_lifted(resume)) rt::trap(resume, "where an exception or a longjmp goes on has no lifted entry");
    throw rt::GuestUnwind{frame, resume};
}

// An exception record and a context on the guest's stack, below what is in use.
uint32_t push_record(rt::Context& c, uint32_t code, uint32_t flags, std::initializer_list<uint32_t> information) {
    c.esp = (c.esp - kRecordBytes) & ~15u;
    const uint32_t record = c.esp;
    std::memset(range(c, record, kRecordBytes), 0, kRecordBytes);
    st32(c, record + kCode, code);
    st32(c, record + kFlags, flags);
    st32(c, record + 16, uint32_t(information.size()));
    uint32_t at = record + kInformation;
    for (const uint32_t word : information) st32(c, at, word), at += 4;
    return record;
}
uint32_t push_context(rt::Context& c) {
    const uint32_t regs[] = {c.edi, c.esi, c.ebx, c.edx, c.ecx, c.eax, c.ebp, 0, 0x1B, 0x202, c.esp, 0x23};
    c.esp = (c.esp - kContextBytes) & ~15u;
    std::memset(range(c, c.esp, kContextBytes), 0, kContextBytes);
    st32(c, c.esp, 0x10007);  // CONTEXT_FULL
    for (uint32_t i = 0; i < 12; ++i) st32(c, c.esp + 0x9C + 4 * i, regs[i]);
    return c.esp;
}

bool is_frame(const rt::Context&, uint32_t frame) { return !(frame & 3) && frame >= kUserLo && frame < kUserHi - 8; }
// Each handler from the newest on is asked. One that takes it doesn't come back.
void dispatch(rt::Context& c, uint32_t record) {
    const KeptRegisters kept(c);
    const uint32_t context = push_context(c);
    c.esp -= 16;
    const uint32_t dispatcher = c.esp;
    for (uint32_t frame = ld32(c, c.fs_base); frame != kChainEnd; frame = ld32(c, frame)) {
        if (!is_frame(c, frame)) break;
        if (call_guest(c, ld32(c, frame + 4), {record, frame, context, dispatcher}) == kContinueExecution) {
            if (ld32(c, record + kFlags) & kNoncontinuable) stop(c, "an exception's handler went on where it can't");
            return;
        }
    }
    stop(c, "nothing in the game takes " + describe_exception(c, record));
}
// The frames newer than `target` are left: each cleans up after itself and is taken off the chain.
void unwind_to(rt::Context& c, uint32_t target, uint32_t record) {
    const KeptRegisters kept(c);
    const uint32_t flags = ld32(c, record + kFlags);
    st32(c, record + kFlags, flags | kUnwinding | (target ? 0 : kExitUnwind));
    const uint32_t context = push_context(c);
    c.esp -= 16;
    const uint32_t dispatcher = c.esp;
    for (uint32_t frame = ld32(c, c.fs_base); frame != target && frame != kChainEnd; frame = ld32(c, c.fs_base)) {
        if (!is_frame(c, frame)) stop(c, strf("the chain of exception handlers is broken at %08X", frame));
        call_guest(c, ld32(c, frame + 4), {record, frame, context, dispatcher});
        st32(c, c.fs_base, ld32(c, frame));
    }
    st32(c, record + kFlags, flags);
}

// ------------------------------------------------------------ C++: FuncInfo {magic, states, unwind map, try blocks,
// their map}; a frame is {next, handler, state} at ebp - 12, with the function's esp at ebp - 16
struct Function {
    uint32_t info, states, unwind_map, tries, try_map;
};
Function function_at(const rt::Context& c, uint32_t info) {
    if ((ld32(c, info) & 0x1FFFFFFF) < kCppMagic || (ld32(c, info) & 0x1FFFFFFF) > kCppMagic + 2)
        stop(c, strf("the exception table at %08X isn't Visual C++'s", info));
    return {info, ld32(c, info + 4), ld32(c, info + 8), ld32(c, info + 12), ld32(c, info + 16)};
}
void unwind_states(rt::Context& c, const Function& f, uint32_t frame, int32_t to) {
    const KeptRegisters kept(c);
    for (int32_t state = int32_t(ld32(c, frame + 8)); state > to;) {
        if (uint32_t(state) >= f.states)
            stop(c, strf("the function of the exception table %08X is in state %d", f.info, state));
        const uint32_t entry = f.unwind_map + 8 * uint32_t(state), action = ld32(c, entry + 4);
        state = int32_t(ld32(c, entry));
        st32(c, frame + 8, uint32_t(state));
        c.ebp = frame + 12;
        if (action) call_guest(c, action, {});
    }
}

// The base of the thrown object a catch of `type` sees: {properties, type, this offset, virtual base offset and its
// place, size, copy constructor}. 0: the catch isn't for it.
uint32_t conversion(const rt::Context& c, uint32_t info, uint32_t adjectives, uint32_t type) {
    constexpr uint32_t kConst = 1, kVolatile = 2, kReference = 8, kOnlyReference = 2;
    const uint32_t attributes = ld32(c, info), types = ld32(c, info + 12), count = ld32(c, types);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t one = ld32(c, types + 4 + 4 * i), its = ld32(c, one + 4);
        if (its != type && type_name(c, its) != type_name(c, type)) continue;
        if ((ld32(c, one) & kOnlyReference) && !(adjectives & kReference)) continue;
        if ((attributes & kConst) && !(adjectives & kConst)) continue;
        if ((attributes & kVolatile) && !(adjectives & kVolatile)) continue;
        return one;
    }
    return 0;
}
uint32_t adjusted(const rt::Context& c, uint32_t object, uint32_t one) {
    const uint32_t member = ld32(c, one + 8), table = ld32(c, one + 12), place = ld32(c, one + 16);
    if (int32_t(table) < 0) return object + member;
    return object + member + table + ld32(c, ld32(c, object + table) + place);
}
void make_catch_object(rt::Context& c, uint32_t object, uint32_t one, uint32_t adjectives, uint32_t to) {
    constexpr uint32_t kSimple = 1, kVirtualBase = 4, kReference = 8;
    const uint32_t properties = ld32(c, one), size = ld32(c, one + 20), copy = ld32(c, one + 24);
    if (adjectives & kReference) return st32(c, to, adjusted(c, object, one));
    if (properties & kSimple) {
        std::memmove(range(c, to, size), range(c, object, size), size);
        // A pointer to a class is one to its base.
        if (size == 4 && ld32(c, to)) st32(c, to, adjusted(c, ld32(c, to), one));
        return;
    }
    const uint32_t from = adjusted(c, object, one);
    if (!copy) {
        std::memmove(range(c, to, size), range(c, from, size), size);
        return;
    }
    const KeptRegisters kept(c);
    if (properties & kVirtualBase) call_guest_this(c, copy, to, {from, 1});
    else call_guest_this(c, copy, to, {from});
}
void destroy_thrown(rt::Context& c, uint32_t object, uint32_t info) {
    if (const uint32_t end = info && object ? ld32(c, info + 4) : 0) {
        const KeptRegisters kept(c);
        call_guest_this(c, end, object, {});
    }
}

// The catch's code runs with its function's ebp, and answers with where the function goes on.
[[noreturn]] void run_catch(rt::Context& c, const Function& f, uint32_t frame, uint32_t record, uint32_t try_at,
                            uint32_t one, uint32_t handler) {
    // (catch (...) takes the others too. Their parameters aren't an object.)
    const bool cpp = ld32(c, record + kCode) == kCppCode;
    const uint32_t object = cpp ? ld32(c, record + kInformation + 4) : 0;
    const uint32_t info = cpp ? ld32(c, record + kInformation + 8) : 0;
    const uint32_t adjectives = ld32(c, handler), place = ld32(c, handler + 8), code = ld32(c, handler + 12);
    if (one && place) make_catch_object(c, object, one, adjectives, frame + 12 + place);
    unwind_to(c, frame, record);
    unwind_states(c, f, frame, int32_t(ld32(c, try_at)));
    st32(c, frame + 8, ld32(c, try_at + 4) + 1);

    ThreadData& thread = thread_data(c);
    const uint32_t outer_object = std::exchange(thread.object, object), outer_info = std::exchange(thread.info, info);
    const bool same = object == outer_object;  // thrown on from inside its own catch, which still holds it
    uint32_t resume = 0;
    try {
        const KeptRegisters kept(c);
        c.ebp = frame + 12;
        resume = call_guest(c, code, {});
    } catch (const rt::GuestUnwind&) {
        // Another exception left the catch, or the same one thrown on (whose catch left ending it to this one).
        if (!same) destroy_thrown(c, object, info);
        thread.object = outer_object;
        thread.info = outer_info;
        throw;
    }
    if (!same) destroy_thrown(c, object, info);
    thread.object = outer_object;
    thread.info = outer_info;
    c.ebp = frame + 12;
    c.esp = ld32(c, frame - 4);
    go_on(c, frame, resume);
}

// __CxxFrameHandler(record, frame, context, dispatcher), its FuncInfo in eax
void cxx_frame_handler(rt::Context& c) {
    const uint32_t record = arg(c, 0), frame = arg(c, 1);
    const Function f = function_at(c, c.eax);
    if (ld32(c, record + kFlags) & (kUnwinding | kExitUnwind)) {
        if (f.states) unwind_states(c, f, frame, -1);
        return ret(c, kContinueSearch, 0);
    }
    const int32_t state = int32_t(ld32(c, frame + 8));
    const bool cpp = ld32(c, record + kCode) == kCppCode;
    for (uint32_t i = 0; i < f.tries; ++i) {
        const uint32_t block = f.try_map + 20 * i;
        if (state < int32_t(ld32(c, block)) || state > int32_t(ld32(c, block + 4))) continue;
        const uint32_t catches = ld32(c, block + 12), list = ld32(c, block + 16);
        for (uint32_t k = 0; k < catches; ++k) {
            const uint32_t handler = list + 16 * k, type = ld32(c, handler + 4);
            if (!type || !ld8(c, type + 8)) run_catch(c, f, frame, record, block, 0, handler);
            if (!cpp) continue;
            const uint32_t one = conversion(c, ld32(c, record + kInformation + 8), ld32(c, handler), type);
            if (one) run_catch(c, f, frame, record, block, one, handler);
        }
    }
    ret(c, kContinueSearch, 0);
}

// _CxxThrowException(object, info); both 0: the one being handled, thrown on
void cxx_throw(rt::Context& c) {
    uint32_t object = arg(c, 0), info = arg(c, 1);
    if (!info) {
        const ThreadData& thread = thread_data(c);
        object = thread.object;
        info = thread.info;
        if (!info) stop(c, "`throw;` with no exception being handled");
    }
    const uint32_t record = push_record(c, kCppCode, kNoncontinuable, {kCppMagic, object, info});
    dispatch(c, record);
}

// ------------------------------------------------------------ __try: a frame is {next, handler, scope table, level} at
// ebp - 16, with the function's esp at ebp - 24; the table has {outer level, filter or 0, handler}
void leave_levels(rt::Context& c, uint32_t frame, uint32_t to) {
    const KeptRegisters kept(c);
    const uint32_t table = ld32(c, frame + 8);
    for (uint32_t level = ld32(c, frame + 12); level != kChainEnd && level != to; level = ld32(c, frame + 12)) {
        const uint32_t scope = table + 12 * level;
        st32(c, frame + 12, ld32(c, scope));
        c.ebp = frame + 16;
        if (!ld32(c, scope + 4)) call_guest(c, ld32(c, scope + 8), {});
    }
}
void except_handler3(rt::Context& c) {
    const uint32_t record = arg(c, 0), frame = arg(c, 1), context = arg(c, 2);
    if (ld32(c, record + kFlags) & (kUnwinding | kExitUnwind)) {
        leave_levels(c, frame, kChainEnd);
        return ret(c, kContinueSearch, 0);
    }
    c.esp -= 8;
    const uint32_t pointers = c.esp;
    st32(c, pointers, record);
    st32(c, pointers + 4, context);
    st32(c, frame - 4, pointers);  // GetExceptionInformation
    const uint32_t table = ld32(c, frame + 8);
    for (uint32_t level = ld32(c, frame + 12); level != kChainEnd; level = ld32(c, table + 12 * level)) {
        const uint32_t scope = table + 12 * level, filter = ld32(c, scope + 4);
        if (!filter) continue;
        int32_t says = 0;
        {
            const KeptRegisters kept(c);
            c.ebp = frame + 16;
            says = int32_t(call_guest(c, filter, {}));
        }
        if (says < 0) {
            c.esp += 8;
            return ret(c, kContinueExecution, 0);
        }
        if (!says) continue;
        unwind_to(c, frame, record);
        leave_levels(c, frame, level);
        st32(c, frame + 12, ld32(c, scope));
        c.ebp = frame + 16;
        c.esp = ld32(c, frame - 8);
        go_on(c, frame, ld32(c, scope + 8));
    }
    c.esp += 8;
    ret(c, kContinueSearch, 0);
}

// ------------------------------------------------------------ kernel32's
void raise_exception(rt::Context& c) {
    const uint32_t code = arg(c, 0), flags = arg(c, 1), count = std::min(arg(c, 2), 15u), list = arg(c, 3);
    const uint32_t esp = c.esp;
    const uint32_t record = push_record(c, code, flags & kNoncontinuable, {});
    st32(c, record + 16, list ? count : 0);
    for (uint32_t i = 0; list && i < count; ++i) st32(c, record + kInformation + 4 * i, ld32(c, list + 4 * i));
    dispatch(c, record);
    c.esp = esp;
    ret(c, c.eax, 16);
}
void rtl_unwind(rt::Context& c) {
    const uint32_t target = arg(c, 0), value = arg(c, 3), esp = c.esp;
    uint32_t record = arg(c, 2);
    if (!record) record = push_record(c, 0xC0000027u, 0, {});
    unwind_to(c, target, record);
    c.esp = esp;
    ret(c, value, 16);
}
void unhandled_exception_filter(rt::Context& c) {
    stop(c, "nothing in the game takes " + describe_exception(c, ld32(c, arg(c, 0))));
}
void set_unhandled_exception_filter(rt::Context& c) { ret(c, 0, 4); }
void crt_xcpt_filter(rt::Context& c) {
    // (code, pointers): asked by the start-up's own __except, when nothing else took the exception.
    stop(c, "nothing in the game takes " + describe_exception(c, ld32(c, arg(c, 1))));
}

// ------------------------------------------------------------ setjmp: jmp_buf {ebp, ebx, edi, esi, esp, eip, frame,
// level, cookie, unwind function, its data}
constexpr uint32_t kCookie = 0x56433230;  // "VC20"
void crt_setjmp3(rt::Context& c) {
    const uint32_t buffer = arg(c, 0), count = arg(c, 1), frame = ld32(c, c.fs_base);
    const uint32_t words[] = {c.ebp, c.ebx, c.edi, c.esi, c.esp, ld32(c, c.esp), frame, kChainEnd, kCookie, 0};
    for (uint32_t i = 0; i < 10; ++i) st32(c, buffer + 4 * i, words[i]);
    if (frame != kChainEnd) {
        if (count >= 1) st32(c, buffer + 36, arg(c, 2));
        st32(c, buffer + 28, count >= 2 ? arg(c, 3) : ld32(c, frame + 12));
        for (uint32_t i = 2; i < count && i < 8; ++i) st32(c, buffer + 40 + 4 * (i - 2), arg(c, int(i) + 2));
    }
    ret(c, 0, 0);
}
void crt_longjmp(rt::Context& c) {
    const uint32_t buffer = arg(c, 0), value = arg(c, 1), frame = ld32(c, buffer + 24);
    if (ld32(c, buffer + 32) != kCookie) stop(c, strf("longjmp to %08X, which no setjmp filled in", buffer));
    if (ld32(c, c.fs_base) != frame) {
        const uint32_t esp = c.esp, record = push_record(c, 0xC0000027u, 0, {});
        unwind_to(c, frame, record);
        c.esp = esp;
    }
    // The frame setjmp was called in may have an unwind function of its own, for its C++ objects or its __finally.
    if (const uint32_t unwind = frame != kChainEnd ? ld32(c, buffer + 36) : 0) {
        const KeptRegisters kept(c);
        call_guest(c, unwind, {buffer});
    } else if (frame != kChainEnd && ld32(c, frame + 4) == import_address("msvcr71.dll", "_except_handler3")) {
        leave_levels(c, frame, ld32(c, buffer + 28));
    }
    c.ebp = ld32(c, buffer);
    c.ebx = ld32(c, buffer + 4);
    c.edi = ld32(c, buffer + 8);
    c.esi = ld32(c, buffer + 12);
    c.esp = ld32(c, buffer + 16) + 4;
    c.eax = value ? value : 1;
    go_on(c, c.esp - 4, ld32(c, buffer + 20));
}

// ------------------------------------------------------------ std::exception: its table, the text, whether the text is
// its own
uint32_t exception_table(rt::Context& c);
void exception_end(rt::Context& c, uint32_t self) {
    st32(c, self, exception_table(c));
    if (ld32(c, self + 8)) heap_free(ld32(c, self + 4));
}
void exception_deleting(rt::Context& c) {
    const uint32_t self = c.ecx, flags = arg(c, 0);
    exception_end(c, self);
    if (flags & 1) heap_free(self);
    ret(c, self, 4);
}
void exception_what(rt::Context& c) {
    static uint32_t unknown = 0;
    if (!unknown) unknown = guest_alloc(20), put_text(c, unknown, "Unknown exception");
    const uint32_t text = ld32(c, c.ecx + 4);
    ret(c, text ? text : unknown, 0);
}
uint32_t exception_table(rt::Context& c) {
    static uint32_t at = 0;
    static constexpr NativeMethod methods[] = {{"std::exception's destructor", exception_deleting},
                                               {"std::exception::what", exception_what}};
    if (!at) at = native_vtable(c, methods, 2);
    return at;
}
void exception_make(rt::Context& c) {
    st32(c, c.ecx, exception_table(c));
    st32(c, c.ecx + 4, 0);
    st32(c, c.ecx + 8, 0);
    ret(c, c.ecx, 0);
}
void exception_copy(rt::Context& c) {
    const uint32_t self = c.ecx, from = arg(c, 0), own = ld32(c, from + 8);
    uint32_t text = ld32(c, from + 4);
    if (own && text) {
        const std::string copy = guest_string(c, text);
        text = heap_alloc(uint32_t(copy.size() + 1));
        if (text) put_text(c, text, copy);
    }
    st32(c, self, exception_table(c));
    st32(c, self + 4, text);
    st32(c, self + 8, own);
    ret(c, self, 4);
}
void exception_destroy(rt::Context& c) {
    exception_end(c, c.ecx);
    ret(c, c.eax, 0);
}
void type_info_destroy(rt::Context& c) { ret(c, c.eax, 0); }

}  // namespace

void register_crt_exceptions() {
    static constexpr Import crt[] = {
        {"_CxxThrowException", cxx_throw},
        {"__CxxFrameHandler", cxx_frame_handler},
        {"_except_handler3", except_handler3},
        {"_XcptFilter", crt_xcpt_filter},
        {"_setjmp3", crt_setjmp3},
        {"longjmp", crt_longjmp},
        {"??0exception@@QAE@XZ", exception_make},
        {"??0exception@@QAE@ABV0@@Z", exception_copy},
        {"??1exception@@UAE@XZ", exception_destroy},
        {"??1type_info@@UAE@XZ", type_info_destroy},
    };
    register_imports("msvcr71.dll", crt);
    static constexpr Import kernel[] = {
        {"RaiseException", raise_exception},
        {"RtlUnwind", rtl_unwind},
        {"UnhandledExceptionFilter", unhandled_exception_filter},
        {"SetUnhandledExceptionFilter", set_unhandled_exception_filter},
    };
    register_imports("kernel32.dll", kernel);
}

}  // namespace qilin::host::win
