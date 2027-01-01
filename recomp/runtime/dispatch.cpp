// Indirect-call dispatch for the runtime's own calls into guest code: rt::call
// looks the target up in the generated hash table (gen::lookup in table.cpp,
// about 1.3 probes a lookup) and falls back to rt::call_unlifted, which the
// host provides (HLE in the runtime, Unicorn in the differential test).
// Lifted code's indirect calls go through gen::dispatch (guest.hpp), with a
// cache at each call site. Compiled together with the generated code.
#include "guest.hpp"
#include "search_starts.hpp"

namespace qilin::rt {

void call(Context& c, uint32_t target) {
    if (const gen::Entry* e = gen::lookup(target)) {
        e->fn(c);
        return;
    }
    call_unlifted(c, target);
}

bool is_lifted(uint32_t target) { return gen::lookup(target) != nullptr; }

// (In virtual time, which counts the walk's rounds, from the first; nor under the tests.)
void skip_cheaper([[maybe_unused]] const Mem& m, [[maybe_unused]] uint32_t& at, [[maybe_unused]] uint32_t list,
                  [[maybe_unused]] uint32_t place, [[maybe_unused]] uint32_t cost) {
#if !defined(QILIN_TEST_HOOKS) && !defined(QILIN_CHECKED_MEMORY)
    static SearchStarts starts;
    const uint32_t from = starts.start(m, list, at, place, cost);
    if (!g_preempt.load()) at = from;
#endif
}

}  // namespace qilin::rt
