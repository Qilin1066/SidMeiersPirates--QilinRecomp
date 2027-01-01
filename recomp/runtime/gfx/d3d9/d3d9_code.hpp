// SPIR-V of D3D9 programs: float vectors that know their width, and the
// uniform block. Internal to the program builder.
#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <utility>
#include <vector>

#include "d3d9_program_keys.hpp"
#include "spirv.hpp"

namespace pirates::d3d9::detail {

namespace spv = qilin::gfx::spv;
using spv::Id;

struct Val { // A float or a vector of two to four.
    Id id{};
    std::uint32_t n{1};
};

inline constexpr std::uint32_t identity_swizzle = 0xe4; // Two bits per component, x in the lowest.
inline constexpr float float_max = 3.40282346638528859812e+38f;

class Code {
public:
    explicit Code(ProgramStage stage);

    spv::Builder b;
    Id f, v2, v3, v4, i32, u32, boolean;

    [[nodiscard]] Id type(std::uint32_t n) const { return n == 1 ? f : n == 2 ? v2 : n == 3 ? v3 : v4; }
    Id bools(std::uint32_t n) { return n == 1 ? boolean : b.t_bvec(n); }

    Val num(float value, std::uint32_t n = 1); // The value in every component.
    Val vec(std::initializer_list<float> values);
    Val join(std::initializer_list<Val> parts); // A vector from scalars and vectors.
    Val splat(Val scalar, std::uint32_t n);
    Val pick(Val v, std::uint32_t swizzle, std::uint32_t n);
    Val lane(Val v, std::uint32_t index);
    Val xy(Val v) { return pick(v, identity_swizzle, 2); }
    Val xyz(Val v) { return pick(v, identity_swizzle, 3); }
    Val w(Val v) { return lane(v, 3); }

    // A scalar operand is widened to the other operand's vector.
    Val add(Val x, Val y) { return binary(spv::op::FAdd, x, y); }
    Val sub(Val x, Val y) { return binary(spv::op::FSub, x, y); }
    Val mul(Val x, Val y);
    Val div(Val x, Val y) { return binary(spv::op::FDiv, x, y); }
    Val neg(Val x) { return {b.op(spv::op::FNegate, type(x.n), {x.id}), x.n}; }
    Val dot(Val x, Val y);
    // D3D9 rule: zero times anything, infinity included, is zero.
    Val mul_zero(Val x, Val y);
    Val dot_zero(Val x, Val y);

    Val call(std::uint32_t instruction, Val x) { return {b.ext(instruction, type(x.n), {x.id}), x.n}; }
    Val call(std::uint32_t instruction, Val x, Val y);
    Val call(std::uint32_t instruction, Val x, Val y, Val z);
    // NaN becomes zero, as by D3D9 saturation.
    Val saturate(Val x) { return clamp(x, 0, 1); }
    Val clamp(Val x, float low, float high) { return call(spv::glsl::NClamp, x, num(low, x.n), num(high, x.n)); }
    Val max(Val x, float low) { return call(spv::glsl::FMax, x, num(low, x.n)); }
    Val mix(Val x, Val y, Val t) { return call(spv::glsl::FMix, x, y, t); }
    Val length(Val v) { return {b.ext(spv::glsl::Length, f, {v.id}), 1}; }
    Val inverse_sqrt(Val x) { return call(spv::glsl::InverseSqrt, x); }
    // Zero stays zero.
    Val normalize(Val v) { return mul(v, inverse_sqrt(max(dot(v, v), 1e-30f))); }

    Id compare(std::uint16_t opcode, Val x, Val y); // A bool per component.
    Val select(Id condition, Val yes, Val no);      // A scalar condition chooses whole vectors.

    Val load(Id pointer, std::uint32_t n) { return {b.load(type(n), pointer), n}; }
    void store(Id pointer, Val value) { b.store(pointer, value.id); }
    Id variable(std::uint32_t n, Id initializer) { return b.var(spv::Storage::Private, type(n), initializer); }

    // A flat texture at `at`, from its loaded sampler. Where it is shown larger than it is, a bicubic filter in place of
    // the sampler's, and edges of its alpha no wider than they are in a texture of the picture's own size.
    Val sample_fine(Id sampler, Val at);

    // Variables of the stage interface, each made once.
    Id builtin(spv::Storage storage, Id type, std::uint32_t which);
    Id input(std::uint32_t location);
    Id output(std::uint32_t location);
    [[nodiscard]] std::vector<std::uint32_t> finish() { return b.finish(interface_); }

private:
    Val binary(std::uint16_t opcode, Val x, Val y);
    void widen(Val& x, Val& y);

    std::array<std::pair<float, Id>, 8> recent_{}; // Constants used last, by position in a ring.
    std::uint32_t next_recent_{};
    std::vector<Id> interface_;
    std::map<std::uint32_t, Id> builtins_;
    std::array<Id, 16> inputs_{};
    std::array<Id, 16> outputs_{};
};

// The program's uniform block: arrays of registers, and the packing steps that fill them.
class Uniforms {
public:
    enum class Kind : std::uint8_t { floats, ints, uints };

    Uniforms(Code& code, std::uint32_t binding) : code_(code), binding_(binding), block_(code.b.id()) {}
    // The member's index, for load.
    std::uint32_t add(Slot slot, std::uint32_t count, std::uint32_t first = 0, Kind kind = Kind::floats);
    Val load(std::uint32_t member, std::uint32_t index = 0) { return load_at(member, code_.b.c_int(int(index))); }
    Val load_at(std::uint32_t member, Id index);
    Id load_int(std::uint32_t member, std::uint32_t index, std::uint32_t lane); // Of an ints member.
    Id load_bits(std::uint32_t member);                                         // The first word of a uints member.
    // Declares the block. Nothing can be added afterwards.
    void finish(BuiltProgram& result);

private:
    struct Member {
        Kind kind;
        std::uint32_t count;
        std::uint32_t offset;
    };
    Id word(std::uint32_t member, std::uint32_t index, std::uint32_t lane, Id type);

    Code& code_;
    std::uint32_t binding_;
    Id block_;
    std::vector<Member> members_;
    std::vector<Segment> segments_;
    std::uint32_t bytes_{};
};

} // namespace pirates::d3d9::detail
