// msvcr71's start and end of a program, its sort and search, and msvcp71's std::string.
#include <algorithm>
#include <cstring>
#include <utility>

#include "crt.hpp"
#include "sched.hpp"
#include "strf.hpp"

namespace qilin::host::win {

void register_crt_exceptions();  // crt_exceptions.cpp

namespace {

// ------------------------------------------------------------ start and end
std::vector<uint32_t> g_at_exit;
void run_at_exit(rt::Context& c) {
    while (!g_at_exit.empty()) {
        const uint32_t fn = g_at_exit.back();
        g_at_exit.pop_back();
        if (fn) call_guest(c, fn, {});
    }
}
void crt_onexit(rt::Context& c) {
    g_at_exit.push_back(arg(c, 0));
    ret(c, arg(c, 0), 0);
}
// A module's own list, in its memory: where it begins and where it ends.
void crt_dllonexit(rt::Context& c) {
    const uint32_t fn = arg(c, 0), begin_at = arg(c, 1), end_at = arg(c, 2);
    const uint32_t begin = ld32(c, begin_at), used = ld32(c, end_at) - begin;
    const auto room = begin ? heap_size(begin) : std::optional(0u);
    if (!room) stop(c, "__dllonexit: the list isn't the C runtime's");
    uint32_t list = begin;
    if (used + 4 > *room) {
        list = heap_realloc(c, begin, used + 128);
        if (!list) return ret(c, 0, 0);
        st32(c, begin_at, list);
    }
    st32(c, list + used, fn);
    st32(c, end_at, list + used + 4);
    ret(c, fn, 0);
}
void crt_exit(rt::Context& c) { leave_process(c, arg(c, 0)); }
void crt_exit_now(rt::Context& c) { end_process(arg(c, 0)); }
void crt_cexit(rt::Context& c) {
    run_at_exit(c);
    ret(c, c.eax, 0);
}
void crt_c_exit(rt::Context& c) { ret(c, c.eax, 0); }
void crt_initterm(rt::Context& c) {
    const uint32_t end = arg(c, 1);
    for (uint32_t at = arg(c, 0); at < end; at += 4)
        if (const uint32_t fn = ld32(c, at)) call_guest(c, fn, {});
    ret(c, 0, 0);
}

// The command line cut into arguments by the C runtime's rules: quotes join words, and backslashes matter only
// before a quote.
std::vector<std::string> arguments(const std::string& line) {
    std::vector<std::string> out;
    size_t i = 0;
    // The program's own name has no escapes.
    std::string first;
    const bool quoted = !line.empty() && line[0] == '"';
    for (i = quoted; i < line.size() && (quoted ? line[i] != '"' : line[i] > ' '); ++i) first += line[i];
    if (quoted) ++i;
    out.push_back(first);
    while (true) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= line.size()) return out;
        std::string one;
        bool in_quotes = false;
        for (; i < line.size() && (in_quotes || (line[i] != ' ' && line[i] != '\t')); ++i) {
            size_t slashes = 0;
            while (i < line.size() && line[i] == '\\') ++slashes, ++i;
            if (i < line.size() && line[i] == '"') {
                one.append(slashes / 2, '\\');
                if (slashes % 2) one += '"';
                else if (in_quotes && i + 1 < line.size() && line[i + 1] == '"') one += '"', ++i;
                else in_quotes = !in_quotes;
                continue;
            }
            one.append(slashes, '\\');
            if (i >= line.size() || (!in_quotes && (line[i] == ' ' || line[i] == '\t'))) break;
            one += line[i];
        }
        out.push_back(one);
    }
}
uint32_t g_argc = 0, g_argv = 0, g_env = 0;
void make_arguments(rt::Context& c) {
    if (g_argv) return;
    const std::vector<std::string> list = arguments(command_line());
    g_argc = uint32_t(list.size());
    g_argv = guest_alloc(4 * (g_argc + 1), 4);
    for (uint32_t i = 0; i < g_argc; ++i) {
        const uint32_t at = guest_alloc(uint32_t(list[i].size() + 1), 4);
        put_text(c, at, list[i]);
        st32(c, g_argv + 4 * i, at);
    }
    g_env = guest_alloc(4, 4);  // an empty environment
}
void crt_getmainargs(rt::Context& c) {
    make_arguments(c);
    st32(c, arg(c, 0), g_argc);
    st32(c, arg(c, 1), g_argv);
    st32(c, arg(c, 2), g_env);
    ret(c, 0, 0);
}
// A variable of the C runtime's, by its address.
template <int Which>
void variable(rt::Context& c) {
    static uint32_t at = 0;
    if (!at) {
        at = guest_alloc(4, 4);
        if constexpr (Which == 2) make_arguments(c), st32(c, at, g_argv);
    }
    ret(c, at, 0);
}
void crt_set_app_type(rt::Context& c) { ret(c, c.eax, 0); }
void crt_amsg_exit(rt::Context& c) { stop(c, strf("the C runtime gave up with its error R60%02u", arg(c, 0))); }
void crt_purecall(rt::Context& c) { stop(c, "a pure virtual function was called (_purecall)"); }
void crt_terminate(rt::Context& c) { stop(c, "the game called terminate()"); }
void crt_security_error(rt::Context& c) { stop(c, "a buffer on the stack was overrun (__security_error_handler)"); }
void crt_errno(rt::Context& c) { ret(c, errno_address(c), 0); }

// _beginthreadex(security, stack, entry, argument, flags, id*)
void crt_beginthreadex(rt::Context& c) {
    const uint32_t stack = arg(c, 1), entry = arg(c, 2), argument = arg(c, 3), flags = arg(c, 4), out = arg(c, 5);
    uint32_t id = 0;
    const uint32_t h = sched::create_thread(c, entry, argument, std::max(stack, 0x100000u), (flags & 4) != 0, &id);
    if (!h) {
        set_errno(c, 11);  // EAGAIN
        return ret(c, 0, 0);
    }
    if (out) st32(c, out, id);
    ret(c, h, 0);
}
void crt_endthreadex(rt::Context& c) { sched::exit_thread(arg(c, 0)); }

// ------------------------------------------------------------ qsort and bsearch. Where elements are equal, which
// comes first depends on the algorithm, and the game's results on that: so this takes MSVCR71's course, a quicksort
// with the middle of three as its pivot, and a selection sort for eight elements or fewer.
struct Sorter {
    rt::Context& c;
    uint32_t width, compare;

    int32_t order(uint32_t a, uint32_t b) const { return int32_t(call_guest(c, compare, {a, b})); }
    void swap(uint32_t a, uint32_t b) const {
        if (a != b) std::swap_ranges(at(c, a), at(c, a) + width, at(c, b));
    }
    void sort(uint32_t lo, uint32_t hi) const {  // both included
        while (true) {
            const uint32_t count = (hi - lo) / width + 1;
            if (count <= 8) {
                for (; hi > lo; hi -= width) {
                    uint32_t most = lo;
                    for (uint32_t p = lo + width; p <= hi; p += width)
                        if (order(p, most) > 0) most = p;
                    swap(most, hi);
                }
                return;
            }
            uint32_t pivot = lo + count / 2 * width;
            if (order(lo, pivot) > 0) swap(lo, pivot);
            if (order(lo, hi) > 0) swap(lo, hi);
            if (order(pivot, hi) > 0) swap(pivot, hi);
            uint32_t up = lo, down = hi;
            while (true) {
                if (pivot > up)
                    do up += width;
                    while (up < pivot && order(up, pivot) <= 0);
                if (pivot <= up)
                    do up += width;
                    while (up <= hi && order(up, pivot) <= 0);
                do down -= width;
                while (down > pivot && order(down, pivot) > 0);
                if (down < up) break;
                swap(up, down);
                if (pivot == down) pivot = up;
            }
            // What equals the pivot is in its place already.
            down += width;
            if (pivot < down)
                do down -= width;
                while (down > pivot && order(down, pivot) == 0);
            if (pivot >= down)
                do down -= width;
                while (down > lo && order(down, pivot) == 0);
            // The longer side after the shorter: no more than 32 deep. (Int arithmetic: `down` may be below `lo`.)
            const bool first_longer = int32_t(down - lo) >= int32_t(hi - up);
            const bool first = lo < down, second = up < hi;
            if (first_longer) {
                if (second) sort(up, hi);
                if (!first) return;
                hi = down;
            } else {
                if (first) sort(lo, down);
                if (!second) return;
                lo = up;
            }
        }
    }
};
void crt_qsort(rt::Context& c) {
    const uint32_t base = arg(c, 0), count = arg(c, 1), width = arg(c, 2);
    if (count >= 2 && width) {
        range(c, base, uint64_t(count) * width);
        Sorter{c, width, arg(c, 3)}.sort(base, base + (count - 1) * width);
    }
    ret(c, c.eax, 0);
}
void crt_bsearch(rt::Context& c) {
    const uint32_t key = arg(c, 0), width = arg(c, 3), compare = arg(c, 4);
    uint32_t count = arg(c, 2), lo = arg(c, 1), found = 0;
    while (count && !found) {
        const uint32_t half = count / 2, before = count % 2 ? half : half - 1;
        const uint32_t middle = lo + before * width;
        const int32_t order = int32_t(call_guest(c, compare, {key, middle}));
        if (!order) {
            found = middle;
        } else if (order < 0) {
            count = before;
        } else {
            lo = middle + width;
            count = half;
        }
    }
    ret(c, found, 0);
}

// ------------------------------------------------------------ msvcp71's std::string: its allocator's word, sixteen
// characters or a pointer, the length, and the room without the NUL
constexpr uint32_t kInside = 15, kText = 4, kLength = 20, kRoom = 24;
void make_string(rt::Context& c, uint32_t self, uint32_t from, uint32_t length) {
    uint32_t to = self + kText, room = kInside;
    if (length > kInside) {
        room = length | 15;
        to = heap_alloc(room + 1);
        if (!to) stop(c, strf("no room for a string of %u characters", length));
        st32(c, self + kText, to);
    }
    st32(c, self + kLength, length);
    st32(c, self + kRoom, room);
    if (length) std::memcpy(range(c, to, length), range(c, from, length), length);
    st8(c, to + length, 0);
}
void string_empty(rt::Context& c) {
    make_string(c, c.ecx, 0, 0);
    ret(c, c.ecx, 0);
}
void string_from_text(rt::Context& c) {
    const uint32_t from = arg(c, 0);
    make_string(c, c.ecx, from, uint32_t(text_at(c, from).size()));
    ret(c, c.ecx, 4);
}
void string_copy(rt::Context& c) {
    const uint32_t from = arg(c, 0), text = ld32(c, from + kRoom) > kInside ? ld32(c, from + kText) : from + kText;
    make_string(c, c.ecx, text, ld32(c, from + kLength));
    ret(c, c.ecx, 4);
}
void string_end(rt::Context& c) {
    const uint32_t self = c.ecx;
    if (ld32(c, self + kRoom) > kInside) heap_free(ld32(c, self + kText));
    st32(c, self + kRoom, kInside);
    st32(c, self + kLength, 0);
    st8(c, self + kText, 0);
    ret(c, c.eax, 0);
}
void no_memory(rt::Context& c) { stop(c, "the game ran out of memory (std::_Nomemory)"); }

}  // namespace

void leave_process(rt::Context& c, uint32_t code) {
    run_at_exit(c);
    end_process(code);
}

void register_crt_runtime() {
    register_crt_exceptions();
    static constexpr Import crt[] = {
        {"_onexit", crt_onexit},
        {"__dllonexit", crt_dllonexit},
        {"exit", crt_exit},
        {"_exit", crt_exit_now},
        {"_cexit", crt_cexit},
        {"_c_exit", crt_c_exit},
        {"_initterm", crt_initterm},
        {"__getmainargs", crt_getmainargs},
        {"__p__fmode", variable<0>},
        {"__p__commode", variable<1>},
        {"__p___argv", variable<2>},
        {"__set_app_type", crt_set_app_type},
        {"_amsg_exit", crt_amsg_exit},
        {"_purecall", crt_purecall},
        {"?terminate@@YAXXZ", crt_terminate},
        {"__security_error_handler", crt_security_error},
        {"_errno", crt_errno},
        {"_beginthreadex", crt_beginthreadex},
        {"_endthreadex", crt_endthreadex},
        {"qsort", crt_qsort},
        {"bsearch", crt_bsearch},
    };
    register_imports("msvcr71.dll", crt);
    register_import_data("msvcr71.dll", "_adjust_fdiv", 4, nullptr);
    register_import_data("msvcr71.dll", "_acmdln", 4, [](rt::Context& c, uint32_t address) {
        const std::string line = command_line();
        const uint32_t at = guest_alloc(uint32_t(line.size() + 1), 4);
        put_text(c, at, line);
        st32(c, address, at);
    });
#define STRING "?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@"
    static constexpr Import cpp[] = {
        {"??0" STRING "XZ", string_empty},
        {"??0" STRING "ABV01@@Z", string_copy},
        {"??0" STRING "PBD@Z", string_from_text},
        {"??1" STRING "XZ", string_end},
        {"?_Nomemory@std@@YAXXZ", no_memory},
    };
#undef STRING
    register_imports("msvcp71.dll", cpp);
}

}  // namespace qilin::host::win
