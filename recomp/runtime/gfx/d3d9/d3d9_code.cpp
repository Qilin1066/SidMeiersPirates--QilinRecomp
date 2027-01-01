#include "d3d9_code.hpp"

#include <bit>
#include <utility>

namespace pirates::d3d9::detail {

namespace op = spv::op;

Code::Code(ProgramStage stage)
    : b(stage == ProgramStage::vertex ? spv::Stage::Vertex : spv::Stage::Fragment), f(b.t_float()), v2(b.t_vec(2)),
      v3(b.t_vec(3)), v4(b.t_vec(4)), i32(b.t_int()), u32(b.t_uint()), boolean(b.t_bool()) {
    // Positions of passes that differ only in state must agree to the bit.
    b.exact_arithmetic(stage == ProgramStage::vertex);
}

Val Code::num(float value, std::uint32_t n) {
    Id scalar = 0;
    for (const auto& [known, id] : recent_) {
        if (id && std::bit_cast<std::uint32_t>(known) == std::bit_cast<std::uint32_t>(value)) scalar = id;
    }
    if (!scalar) {
        scalar = b.c_float(value);
        recent_[next_recent_++ % recent_.size()] = {value, scalar};
    }
    switch (n) {
    case 1: return {scalar, 1};
    case 2: return {b.c_composite(v2, {scalar, scalar}), 2};
    case 3: return {b.c_composite(v3, {scalar, scalar, scalar}), 3};
    default: return {b.c_composite(v4, {scalar, scalar, scalar, scalar}), 4};
    }
}
Val Code::vec(std::initializer_list<float> values) { return {b.c_vec(values), std::uint32_t(values.size())}; }

Val Code::join(std::initializer_list<Val> parts) {
    std::vector<Id> ids;
    std::uint32_t n = 0;
    for (const auto& part : parts) {
        ids.push_back(part.id);
        n += part.n;
    }
    return {b.op(op::CompositeConstruct, type(n), ids), n};
}
Val Code::splat(Val scalar, std::uint32_t n) { return n == 1 ? scalar : Val{b.splat(scalar.id, n), n}; }

Val Code::pick(Val v, std::uint32_t swizzle, std::uint32_t n) {
    if (v.n == 1) return splat(v, n);
    if (n == 1) return lane(v, swizzle & 3u);
    const auto kept = (1u << (2u * n)) - 1u;
    if (n == v.n && ((swizzle ^ identity_swizzle) & kept) == 0) return v;
    const auto at = [&](std::uint32_t index) { return (swizzle >> (2u * index)) & 3u; };
    switch (n) {
    case 2: return {b.shuffle(v2, v.id, v.id, {at(0), at(1)}), 2};
    case 3: return {b.shuffle(v3, v.id, v.id, {at(0), at(1), at(2)}), 3};
    default: return {b.shuffle(v4, v.id, v.id, {at(0), at(1), at(2), at(3)}), 4};
    }
}
Val Code::lane(Val v, std::uint32_t index) { return v.n == 1 ? v : Val{b.extract(f, v.id, index), 1}; }

void Code::widen(Val& x, Val& y) {
    if (x.n < y.n) x = splat(x, y.n);
    else if (y.n < x.n) y = splat(y, x.n);
}
Val Code::binary(std::uint16_t opcode, Val x, Val y) {
    widen(x, y);
    return {b.op(opcode, type(x.n), {x.id, y.id}), x.n};
}
Val Code::mul(Val x, Val y) {
    if (x.n == y.n) return {b.op(op::FMul, type(x.n), {x.id, y.id}), x.n};
    if (x.n == 1) std::swap(x, y);
    return {b.op(op::VectorTimesScalar, type(x.n), {x.id, y.id}), x.n};
}
Val Code::dot(Val x, Val y) { return {b.op(op::Dot, f, {x.id, y.id}), 1}; }

Val Code::mul_zero(Val x, Val y) {
    widen(x, y);
    const auto zero = num(0, x.n);
    const Id none = b.op(op::LogicalOr, bools(x.n),
                         {compare(op::FOrdEqual, x, zero), compare(op::FOrdEqual, y, zero)});
    return {b.op(op::Select, type(x.n), {none, zero.id, mul(x, y).id}), x.n};
}
Val Code::dot_zero(Val x, Val y) {
    const auto products = mul_zero(x, y);
    auto sum = lane(products, 0);
    for (std::uint32_t index = 1; index < products.n; ++index) sum = add(sum, lane(products, index));
    return sum;
}

Val Code::call(std::uint32_t instruction, Val x, Val y) {
    widen(x, y);
    return {b.ext(instruction, type(x.n), {x.id, y.id}), x.n};
}
Val Code::call(std::uint32_t instruction, Val x, Val y, Val z) {
    widen(x, y);
    widen(x, z);
    widen(x, y);
    return {b.ext(instruction, type(x.n), {x.id, y.id, z.id}), x.n};
}

Id Code::compare(std::uint16_t opcode, Val x, Val y) {
    widen(x, y);
    return b.op(opcode, bools(x.n), {x.id, y.id});
}
Val Code::select(Id condition, Val yes, Val no) {
    widen(yes, no);
    if (yes.n > 1) condition = b.op(op::CompositeConstruct, bools(yes.n), std::vector<Id>(yes.n, condition));
    return {b.op(op::Select, type(yes.n), {condition, yes.id, no.id}), yes.n};
}

Id Code::builtin(spv::Storage storage, Id type, std::uint32_t which) {
    auto& id = builtins_[which];
    if (!id) {
        id = b.builtin_var(storage, type, which);
        interface_.push_back(id);
    }
    return id;
}
Id Code::input(std::uint32_t location) {
    auto& id = inputs_[location];
    if (!id) {
        id = b.input(v4, location);
        interface_.push_back(id);
    }
    return id;
}
Id Code::output(std::uint32_t location) {
    auto& id = outputs_[location];
    if (!id) {
        id = b.output(v4, location);
        interface_.push_back(id);
    }
    return id;
}

std::uint32_t Uniforms::add(Slot slot, std::uint32_t count, std::uint32_t first, Kind kind) {
    segments_.push_back({slot, std::uint16_t(first), std::uint16_t(count), bytes_});
    members_.push_back({kind, count, bytes_});
    bytes_ += count * 16;
    return std::uint32_t(members_.size() - 1);
}
Val Uniforms::load_at(std::uint32_t member, Id index) {
    auto& b = code_.b;
    const Id pointer = b.op(op::AccessChain, b.t_ptr(spv::Storage::Uniform, code_.v4),
                            {block_, b.c_int(int(member)), index});
    return code_.load(pointer, 4);
}
Id Uniforms::word(std::uint32_t member, std::uint32_t index, std::uint32_t lane, Id type) {
    auto& b = code_.b;
    const Id pointer = b.op(op::AccessChain, b.t_ptr(spv::Storage::Uniform, type),
                            {block_, b.c_int(int(member)), b.c_int(int(index)), b.c_int(int(lane))});
    return b.load(type, pointer);
}
Id Uniforms::load_int(std::uint32_t member, std::uint32_t index, std::uint32_t lane) {
    return word(member, index, lane, code_.i32);
}
Id Uniforms::load_bits(std::uint32_t member) { return word(member, 0, 0, code_.u32); }

void Uniforms::finish(BuiltProgram& result) {
    auto& b = code_.b;
    if (!members_.empty()) {
        std::vector<Id> types;
        for (const auto& member : members_) {
            types.push_back(b.t_strided_array(member.kind == Kind::floats ? code_.v4
                                              : member.kind == Kind::ints ? b.t_ivec(4) : b.t_uvec(4),
                                              member.count));
        }
        const Id block = b.t_struct(types);
        b.decorate(block, spv::deco::Block);
        for (std::uint32_t index = 0; index < members_.size(); ++index) {
            b.member_offset(block, index, members_[index].offset);
        }
        b.var_at(block_, spv::Storage::Uniform, block);
        b.decorate(block_, spv::deco::DescriptorSet, {0});
        b.decorate(block_, spv::deco::Binding, {binding_});
    }
    result.program->constant_bytes = bytes_;
    for (const auto& segment : segments_) {
        result.program->layout.push_back(
            {static_cast<std::uint8_t>(segment.slot), segment.first, segment.count, segment.offset});
    }
    result.segments = std::move(segments_);
}

} // namespace pirates::d3d9::detail
