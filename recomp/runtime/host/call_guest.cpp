// host::call_guest, in its own file: it needs the dispatcher (rt::call), which
// only builds made from lifted code have, so it's linked in only where used.
#include "host.hpp"

namespace qilin::host {

uint32_t call_guest(rt::Context& c, uint32_t fn, std::initializer_list<uint32_t> args) {
    const uint32_t esp = c.esp;
    for (auto it = std::rbegin(args); it != std::rend(args); ++it) {
        c.esp -= 4;
        st32(c, c.esp, *it);
    }
    c.esp -= 4;
    st32(c, c.esp, kReturnSentinel);
    rt::call(c, fn);
    if (c.ret_to != kReturnSentinel) rt::trap(fn, "a guest function called from the runtime returned somewhere else");
    c.esp = esp;
    return c.eax;
}

uint32_t call_guest_this(rt::Context& c, uint32_t fn, uint32_t ecx, std::initializer_list<uint32_t> args) {
    c.ecx = ecx;
    return call_guest(c, fn, args);
}

}  // namespace qilin::host
