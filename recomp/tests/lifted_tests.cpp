// What `qilin lift` writes, compiled and run: tests.cpp's synthetic program is
// lifted while this is built (CMakeLists.txt), linked with the differential
// test's harness, and its functions are called. So every compiler CI has
// compiles lifted code, the harness and the generated tables, and runs them;
// without a disc nothing else does. Bounds-checked memory, as in the
// differential test.
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "guest.hpp"
#include "game_file.hpp"
#include "image.hpp"

// tools/difftest/harness.cpp
extern "C" int qd_context_size();
extern "C" int qd_function_count();
extern "C" uint32_t qd_function_addr(int i);
extern "C" int qd_call(uint32_t addr, qilin::rt::Context* c, char* err, int errlen);

namespace {

int failures = 0;
#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                                  \
        }                                                                                \
    } while (0)

constexpr uint32_t kStack = 0x8000, kTib = 0x5000, kReturn = 0x11223344, kEax = 0xAABBCC00;

struct Guest {
    std::vector<uint8_t> memory = std::vector<uint8_t>(0x20000, 0);
    qilin::rt::Context c{};
    char error[200] = "";

    explicit Guest(const qilin::Image& program) {
        std::memcpy(memory.data() + program.base, program.image().data(), program.image().size());
        c.mem = memory.data();
        c.mem_size = memory.size();
        c.fs_base = kTib;
        c.fpcw = 0x27F;
        c.esp = kStack;
        c.eax = kEax;
    }
    uint32_t load(uint32_t a) const {
        uint32_t v;
        std::memcpy(&v, memory.data() + a, 4);
        return v;
    }
    void store(uint32_t a, uint32_t v) { std::memcpy(memory.data() + a, &v, 4); }
    // As a guest call: the arguments above the return address.
    int call(uint32_t fn, std::initializer_list<uint32_t> args = {}) {
        store(c.esp, kReturn);
        uint32_t at = c.esp;
        for (uint32_t v : args) store(at += 4, v);
        return qd_call(fn, &c, error, sizeof error);
    }
    // Back where it was called from, with only its return address popped.
    bool returned() const { return c.ret_to == kReturn && c.esp == kStack + 4; }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: qilin_lifted_tests <the synthetic program it was built from>\n");
        return 2;
    }
    const auto bytes = qilin::read_module_file(argv[1]);
    const auto program = qilin::Image::parse(bytes ? *bytes : std::vector<uint8_t>());
    if (!program) {
        std::fprintf(stderr, "%s: %s\n", argv[1], program.error().c_str());
        return 1;
    }

    // The tables: every function found by its address, nothing else.
    CHECK(qd_context_size() == int(sizeof(qilin::rt::Context)));
    CHECK(qd_function_count() >= 12);
    for (int i = 0; i < qd_function_count(); ++i) {
        const uint32_t a = qd_function_addr(i);
        const qilin::gen::Entry* e = qilin::gen::lookup(a);
        CHECK(e && e->addr == a && e->fn == qilin::gen::kFunctions[i].fn);
        CHECK(!i || qd_function_addr(i - 1) < a);
    }
    CHECK(!qilin::gen::lookup(0) && !qilin::gen::lookup(0x11001) && !qilin::gen::lookup(0xFFFFFFFF));
    {
        Guest g(*program);
        CHECK(g.call(0x11001) == 1);
    }

    // Jump tables: by a dword index, through a byte table, with its bound in a register, and below its base.
    struct Case {
        uint32_t fn, argument, eax;
    };
    for (const auto& [fn, argument, eax] : std::initializer_list<Case>{
             {0x11010, 0, 0}, {0x11010, 1, 1}, {0x11010, 2, 0xFFFFFFFF}, {0x11010, 3, 0xFFFFFFFF}, {0x11010, 0x80000000, 0xFFFFFFFF},
             {0x11100, 0, 0}, {0x11100, 1, 1}, {0x11100, 0x82, 0}, {0x11100, 0x83, 1}, {0x11100, 0x84, 0xFFFFFFFF}, {0x11100, 0x102, 0},
             {0x11300, 0, 1}, {0x11300, 1, 0xFFFFFFFF}, {0x11300, 2, 0}, {0x11300, 3, 0}, {0x11300, 4, kEax},
             {0x11340, 0, kEax + 1}, {0x11340, 1, kEax + 2}, {0x11340, 3, kEax + 4}, {0x11340, 4, 0}, {0x11340, 0xFFFFFFFF, 0}}) {
        Guest g(*program);
        const int code = g.call(fn, {argument});
        if (code != 0 || g.c.eax != eax || !g.returned()) {
            std::fprintf(stderr, "%08X(%X): %d %s, eax %08X, not %08X\n", fn, argument, code, g.error, g.c.eax, eax);
            CHECK(!"a jump table's case");
        }
    }

    // A loop, and a call through the table (the indirect calls' way).
    {
        Guest g(*program);
        g.c.ecx = 5;
        CHECK(g.call(0x112A0) == 0 && g.c.eax == 1 && g.c.ecx == 0 && g.returned());
        Guest h(*program);
        h.store(kStack, kReturn);
        h.store(kStack + 4, 1);
        CHECK(qilin::rt::is_lifted(0x11010));
        qilin::rt::call(h.c, 0x11010);
        CHECK(h.c.eax == 1 && h.returned());
    }

    // rep movsd backwards over itself, then a comparison of no bytes.
    {
        Guest g(*program);
        for (uint32_t k = 0; k < 4; ++k) g.store(0x6000 + 4 * k, 100 + k);
        g.c.esi = 0x6000 + 8;
        g.c.edi = 0x6000 + 12;
        g.c.ecx = 3;
        CHECK(g.call(0x11360) == 0 && g.c.eax == 1 && g.returned());
        CHECK(g.load(0x6000) == 100 && g.load(0x6004) == 100 && g.load(0x6008) == 101 && g.load(0x600C) == 102);
        CHECK(g.c.esi == 0x6000 - 4 && g.c.edi == 0x6000 && g.c.ecx == 0);
    }

    // x87: twice the product, its sign changed below 1.
    struct Product {
        float a, b;
        double result;
    };
    for (const auto& [a, b, result] : std::initializer_list<Product>{{2, 3, 12}, {0.25f, 0.5f, -0.25}, {1, 0.5f, 1}}) {
        Guest g(*program);
        CHECK(g.call(0x11370, {std::bit_cast<uint32_t>(a), std::bit_cast<uint32_t>(b)}) == 0 && g.returned());
        CHECK((g.c.ftag & 0xFF) == 1 && g.c.st[g.c.ftop & 7] == result);
    }

    // A sum whose loop leaves TOP one lower each round, past the stack's eight
    // registers: every one holds what the CPU's would, and only the last is valid.
    for (const uint32_t rounds : {1u, 3u, 8u, 21u}) {
        Guest g(*program);
        const uint32_t top = g.c.ftop = 5;
        g.c.ftag = 1;
        double want[8];
        for (uint32_t k = 0; k < 8; ++k) want[k] = g.c.st[k] = 1000.0 + k;
        for (uint32_t k = 1; k <= rounds; ++k) want[(top - k) & 7] = 0.5 + want[(top - k + 1) & 7];
        g.c.ecx = rounds;
        CHECK(g.call(0x112C0, {std::bit_cast<uint32_t>(0.5f)}) == 0 && g.returned() && g.c.ecx == 0);
        CHECK(g.c.ftop == ((top - rounds) & 7) && g.c.ftag == 1);
        for (uint32_t k = 0; k < 8; ++k) CHECK(g.c.st[k] == want[k]);
    }

    // An exception frame linked into the thread's chain and taken out again.
    {
        Guest g(*program);
        g.store(kTib, 0x7F00);           // the chain's head
        g.store(kTib + 0x7F00 + 0x18, 0x1234);
        CHECK(g.call(0x11390) == 0 && g.c.eax == 0x1234 && g.c.ecx == 0x7F00 && g.load(kTib) == 0x7F00 && g.returned());
    }

    // Forms the game has and the differential test did not reach by itself (tests.cpp, add_forms).
    for (const uint32_t cw : {0x007Fu, 0x027Fu}) {
        Guest g(*program);
        const auto put = [&](uint32_t a, auto v) { std::memcpy(g.memory.data() + 0x6000 + a, &v, sizeof v); };
        const auto get = [&]<class T>(uint32_t a, T v) {
            std::memcpy(&v, g.memory.data() + 0x6000 + a, sizeof v);
            return v;
        };
        put(0x00, 1.0), put(0x08, 4.0), put(0x10, 3.0), put(0x18, 0.5f);
        put(0x28, uint8_t(0x5A)), put(0x2C, 0x80000010u), put(0x30, uint8_t(0x41));
        put(0x38, 0x1122334455667788ull), put(0x40, 0x8800000000000011ull);
        g.c.esi = 0x6000;
        g.c.eax = 0xAABB00FF;
        g.c.ecx = 0xFF23;  // (a count of 3, modulo 32)
        g.c.edx = 0x12345684;
        g.c.fpcw = cw;
        // ln 1 = 0; 0 / 4; 3 / 0 = infinity; / 0.5; doubled
        CHECK(g.call(0x13000) == 0 && g.returned() && (g.c.ftag & 0xFF) == 0);
        CHECK(get(0x20, 0.0) == HUGE_VAL);
        CHECK(get(0x28, uint8_t()) == 0xA5 && get(0x2C, 0u) == 0xF0000002u && get(0x30, uint8_t()) == 0xC5);
        CHECK(g.c.eax == 0xAABB0084 && get(0x48, uint64_t()) == 0x9922334455667799ull);
        // ln 2 = 0x1.62e42fefa39efp-1, to 24 bits 0x1.62e43p-1 (each of these is exact after it)
        put(0x00, 2.0), put(0x08, 0.5), put(0x10, 0.0);
        g.c.esp = kStack;
        CHECK(g.call(0x13000) == 0 && get(0x20, 1.0) == 0.0);
        put(0x10, 1.0);
        put(0x18, 2.0f);
        g.c.esp = kStack;
        // 1 / (2 ln 2), to the nearest of the precision in force
        const double ln2 = 0x1.62e42fefa39efp-1, twice = cw == 0x007F ? double(float(ln2)) * 2 : ln2 * 2;
        CHECK(g.call(0x13000) == 0);
        CHECK(get(0x20, 0.0) == (cw == 0x007F ? double(float(1 / twice)) : 1 / twice));
    }

    // What can't go on stops with its address: code that isn't lifted, memory outside the guest's.
    {
        Guest g(*program);
        CHECK(g.call(0x11000, {0}) == 2 && std::strstr(g.error, "00011130"));
        Guest h(*program);
        h.c.esi = h.c.edi = 0x30000;
        h.c.ecx = 1;
        CHECK(h.call(0x11360) == 2 && std::strstr(h.error, "out of bounds"));
    }

    if (failures) std::fprintf(stderr, "%d check(s) failed\n", failures);
    else std::puts("lifted code: all tests passed");
    return failures != 0;
}
