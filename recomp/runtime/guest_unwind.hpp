// Going on in a guest function from a host function it called: what a caught C++ exception, an SEH __except and
// longjmp do. The lifted function's own host frame is given back by a host exception; the function then goes on at an
// address inside it, which the lifter gives an entry of its own (a catch's continuation, an __except block, what
// follows a setjmp), as a function entered with the registers in the context.
//
// A lifted function such an address belongs to is run through resumable():
//
//     static void body_00401234(Context& c);
//     void fn_00401234(Context& c) { rt::resumable<body_00401234>(c); }
//
// Functions without one cost nothing. Nobody taking the exception stops the game where it was thrown
// (host/crt_exceptions.cpp looks first), so a function the lifter missed is named.
#pragma once

#include <cstdint>

#include "guest.hpp"

namespace qilin::rt {

struct GuestUnwind {
    uint32_t frame;   // an address in the frame: the function is the innermost one entered with esp above this
    uint32_t resume;  // where it goes on
};

// The resumable functions this thread is in, the innermost first.
struct ResumableFrame {
    uint32_t entry_esp;
    ResumableFrame* outer;
};
inline thread_local ResumableFrame* g_resumable = nullptr;

template <void (*Body)(Context&)>
void resumable(Context& c) {
    struct Linked : ResumableFrame {
        explicit Linked(uint32_t esp) : ResumableFrame{esp, g_resumable} { g_resumable = this; }
        ~Linked() { g_resumable = outer; }
        Linked(const Linked&) = delete;
        Linked& operator=(const Linked&) = delete;
    } linked(c.esp);
    const uint32_t ftop = c.ftop, ftag = c.ftag;
    for (uint32_t resume = 0;;) {
        try {
            if (resume) call(c, resume);
            else Body(c);
            return;
        } catch (const GuestUnwind& u) {
            if (u.frame >= linked.entry_esp) throw;
            resume = u.resume;
        }
        // The x87 registers are the callers' again: nothing of an expression lives across a throw.
        c.ftop = ftop;
        c.ftag = ftag;
    }
}

}  // namespace qilin::rt
