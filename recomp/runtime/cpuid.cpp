// The processor the runtime says it is (rt::cpuid): a Pentium III (family 6,
// model 8), with the time-stamp counter, cmov, MMX and SSE, which lifted code
// does exactly. In a file of its own: the differential test links it too.
#include "guest.hpp"

namespace qilin::rt {

void cpuid(uint32_t& eax, uint32_t& ebx, uint32_t& ecx, uint32_t& edx) {
    switch (eax) {
        case 0: eax = 2, ebx = 0x756E6547u, edx = 0x49656E69u, ecx = 0x6C65746Eu; break;  // GenuineIntel
        case 1: eax = 0x00000683u, ebx = 0, ecx = 0, edx = 0x0383FBFFu; break;
        case 2: eax = 0x03020101u, ebx = 0, ecx = 0, edx = 0x0C040882u; break;
        default: eax = ebx = ecx = edx = 0; break;
    }
}

}  // namespace qilin::rt
