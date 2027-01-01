// A small SPIR-V builder: the renderer generates its shaders (the NV2A's
// vertex programs, fixed-function pipeline and register combiners) as
// SPIR-V directly, so no shader compiler is needed at build or run time.
//
// Only what those shaders need: scalar and vector float, int and bool types,
// inputs, outputs, uniform blocks, combined image samplers, arithmetic, the
// GLSL.std.450 instructions, selects, structured if and loop, functions
// without parameters, discard.
#pragma once

#include <cstdint>
#include <initializer_list>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace qilin::gfx::spv {

using Id = uint32_t;

namespace op {
enum : uint16_t {
    Undef = 1, ExtInstImport = 11, ExtInst = 12, MemoryModel = 14, EntryPoint = 15, ExecutionMode = 16, Capability = 17,
    TypeVoid = 19, TypeBool = 20, TypeInt = 21, TypeFloat = 22, TypeVector = 23, TypeImage = 25, TypeSampledImage = 27,
    TypeArray = 28, TypeRuntimeArray = 29, TypeStruct = 30, TypePointer = 32, TypeFunction = 33, ConstantTrue = 41, ConstantFalse = 42,
    Constant = 43, ConstantComposite = 44, Function = 54, FunctionEnd = 56, FunctionCall = 57, Variable = 59, Load = 61, Store = 62,
    AccessChain = 65, Decorate = 71, MemberDecorate = 72, VectorExtractDynamic = 77, VectorShuffle = 79,
    CompositeConstruct = 80, CompositeExtract = 81, CompositeInsert = 82, ImageSampleImplicitLod = 87, ImageSampleExplicitLod = 88,
    ImageSampleProjImplicitLod = 91, ImageFetch = 95, Image = 100, ImageQuerySizeLod = 103, ConvertFToU = 109, ConvertFToS = 110, ConvertSToF = 111, ConvertUToF = 112,
    Bitcast = 124, SNegate = 126, FNegate = 127, IAdd = 128, FAdd = 129, ISub = 130, FSub = 131, IMul = 132, FMul = 133,
    UDiv = 134, FDiv = 136, VectorTimesScalar = 142, Dot = 148, Any = 154, All = 155, LogicalOr = 166, LogicalAnd = 167,
    LogicalNot = 168, Select = 169, IEqual = 170, INotEqual = 171, ULessThan = 176, SLessThan = 177, FOrdEqual = 180,
    FOrdNotEqual = 182, FUnordNotEqual = 183, FOrdLessThan = 184, FOrdGreaterThan = 186, FOrdLessThanEqual = 188, FOrdGreaterThanEqual = 190,
    ShiftRightLogical = 194, ShiftLeftLogical = 196, BitwiseOr = 197, BitwiseAnd = 199, LoopMerge = 246, SelectionMerge = 247,
    DPdx = 207, DPdy = 208, Label = 248, Branch = 249, BranchConditional = 250, Kill = 252, Return = 253,
};
}  // namespace op

namespace glsl {
enum : uint32_t {
    Floor = 8, Fract = 10, FSign = 6, Sin = 13, Cos = 14, Exp = 27, UMin = 38, Cross = 68, NMin = 79, NMax = 80, NClamp = 81, Exp2 = 29, Log2 = 30, Sqrt = 31, InverseSqrt = 32, FAbs = 4, FMin = 37, FMax = 40,
    FClamp = 43, SClamp = 45, FMix = 46, RoundEven = 2, Fma = 50, Pow = 26, Normalize = 69, Length = 66, Reflect = 71,
};
}  // namespace glsl

enum class Storage : uint32_t { UniformConstant = 0, Input = 1, Uniform = 2, Output = 3, Private = 6, Function = 7, PushConstant = 9 };
enum class Stage : uint32_t { Vertex = 0, Fragment = 4, Compute = 5 };

namespace deco {
enum : uint32_t { Block = 2, BufferBlock = 3, ArrayStride = 6, BuiltIn = 11, NoPerspective = 13, Flat = 14, Centroid = 16, Invariant = 18, Location = 30, Binding = 33, DescriptorSet = 34, Offset = 35, NoContraction = 42 };
}
namespace builtin {
enum : uint32_t { Position = 0, PointSize = 1, ClipDistance = 3, FragCoord = 15, PointCoord = 16, FrontFacing = 17, FragDepth = 22, GlobalInvocationId = 28 };
}

class Builder {
public:
    explicit Builder(Stage stage);

    Id id() { return next_++; }

    // Types (each made once).
    Id t_void();
    Id t_bool();
    Id t_float();
    Id t_int();
    Id t_uint();
    Id t_vec(uint32_t n);   // float vector, n 2..4
    Id t_bvec(uint32_t n);  // bool vector
    Id t_uvec(uint32_t n);  // unsigned integer vector
    Id t_ivec(uint32_t n);  // signed integer vector
    Id t_array(Id element, uint32_t count);
    Id t_strided_array(Id element, uint32_t count);  // of 16-byte elements, for a uniform block
    Id t_runtime_array(Id element);
    Id t_struct(std::initializer_list<Id> members) { return t_struct(std::span(members.begin(), members.size())); }
    Id t_struct(std::span<const Id> members);
    Id t_ptr(Storage s, Id type);
    Id t_func(Id ret);
    Id t_image2d();
    Id t_sampler2d();  // a combined image sampler, 2D float
    Id t_sampler3d();
    Id t_sampler_cube();

    // Constants (each made once).
    Id c_float(float v);
    Id c_int(int32_t v);
    Id c_uint(uint32_t v);
    Id c_bool(bool v);
    Id c_vec(std::initializer_list<float> v) { return c_vec(std::span(v.begin(), v.size())); }  // 2..4 components
    Id c_vec(std::span<const float> v);
    Id c_composite(Id type, std::initializer_list<Id> members);

    // Globals and interface.
    Id var(Storage s, Id type);  // a global variable of pointer-to-type
    Id var(Storage s, Id type, Id initializer);
    void var_at(Id reserved, Storage s, Id type);  // one whose id() was used before its type was known
    void capability(uint32_t which);               // beyond Shader
    Id input(Id type, uint32_t location);
    Id output(Id type, uint32_t location);
    Id builtin_var(Storage s, Id type, uint32_t which);
    void depth_replacing();  // a fragment shader that writes FragDepth
    // A uniform block: one member, an array of `count` vec4, at set/binding.
    Id uniform_vec4_array(uint32_t count, uint32_t set, uint32_t binding);
    Id sampler(Id sampler_type, uint32_t set, uint32_t binding);
    void decorate(Id target, uint32_t decoration, std::initializer_list<uint32_t> args = {});
    void member_offset(Id block, uint32_t member, uint32_t offset);

    // The body: instructions go into main() in order.
    // Floating-point arithmetic from here on exactly as written: no fused
    // multiply-adds or reordering (NoContraction), so two programs that
    // compute the same expression get the same bits.
    void exact_arithmetic(bool on) { exact_ = on; }
    Id op(uint16_t opcode, Id result_type, std::initializer_list<Id> operands);
    Id op(uint16_t opcode, Id result_type, const std::vector<Id>& operands);
    void op_void(uint16_t opcode, std::initializer_list<Id> operands);
    Id ext(uint32_t instruction, Id result_type, std::initializer_list<Id> args);
    Id load(Id type, Id pointer) { return op(op::Load, type, {pointer}); }
    void store(Id pointer, Id value) { op_void(op::Store, {pointer, value}); }

    // Helpers on vec4 floats.
    Id vec4(Id x, Id y, Id z, Id w);
    Id splat(Id scalar, uint32_t n = 4);
    Id extract(Id result_type, Id composite, uint32_t index);
    Id shuffle(Id result_type, Id a, Id b, std::initializer_list<uint32_t> components);
    Id uniform_vec4(Id block, Id index);  // block[0][index], index an int Id

    // Structured if: begins a block run only when cond holds.
    void begin_if(Id cond);
    void begin_else();
    void end_if();
    void kill_if(Id cond);  // fragment: discard when cond holds

    // Structured loop: begin_loop, the condition's code, loop_while(cond), the
    // body, loop_next, the step's code, end_loop.
    void begin_loop();
    void loop_while(Id cond);
    void loop_next();
    void end_loop();
    void break_loop();  // leaves the innermost loop; what follows in its block is unreachable
    void leave();       // returns from the function; likewise

    // A void function without parameters beside main(): instructions go into
    // it until end_function. `function` is an id(), which may be called before.
    void begin_function(Id function);
    void end_function();
    void call(Id function) { op(op::FunctionCall, t_void(), {function}); }

    // Finishes main() and returns the module; `interface` are the entry
    // point's input and output variables.
    std::vector<uint32_t> finish(const std::vector<Id>& interface, uint32_t local_x = 1, uint32_t local_y = 1);

private:
    bool exact_ = false;
    void mark_exact(uint16_t opcode, Id r);
    bool depth_replacing_ = false;
    using Words = std::vector<uint32_t>;
    static void emit(Words& w, uint16_t opcode, std::initializer_list<uint32_t> operands);
    static void emit(Words& w, uint16_t opcode, const std::vector<uint32_t>& operands);
    Id type_or_const(uint16_t opcode, const std::vector<uint32_t>& operands);  // dedup in globals_

    Stage stage_;
    Id next_ = 1;
    Id glsl_ = 0, main_ = 0;
    Words annotations_, globals_, code_;
    std::map<std::vector<uint32_t>, Id> made_;  // opcode + operands -> id, for types and constants
    struct If {
        Id merge;
        size_t otherwise;  // where code_ holds the label taken when the condition fails
    };
    struct Loop {
        Id header, merge, next;
    };
    std::vector<If> ifs_;
    std::vector<Loop> loops_;
    std::vector<uint32_t> capabilities_;
    Words functions_, main_code_;  // finished functions; main()'s code while another is open
    Id function_ = 0;
};

}  // namespace qilin::gfx::spv
