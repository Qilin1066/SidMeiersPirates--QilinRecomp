#include "x86_recomp_coverage.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace {

using Json = nlohmann::json;
using pirates::recomp::Coverage;
using pirates::recomp::CoverageThunk;
using pirates::recomp::Program;

constexpr Program program{
    .image_base = 0x400000, .image_size = 0x2000, .entry_va = 0x401000, .is_dll = false,
    .regions = {}, .imports = {}, .step = nullptr,
};
constexpr std::uint32_t entry = program.entry_va;
constexpr std::uint32_t stack = 0x600000;
constexpr std::uint32_t missing_import = 0xf0000000;
constexpr std::uint32_t device_method = 0xf2802390;
constexpr std::uint32_t missing_block = 0x401100;

void check(bool result, const char* message) {
    if (!result) {
        throw std::runtime_error(message);
    }
}

CoverageThunk d3d9_method() {
    return {device_method, "d3d9.dll", "#57", "IDirect3DDevice9", {}, true, true};
}

Json read_report(Coverage& coverage, const std::filesystem::path& path) {
    coverage.dump(2);
    std::ifstream stream(path, std::ios::binary);
    return Json::parse(stream);
}

void verify_d3d9_attribution(const std::filesystem::path& report_path) {
    Coverage coverage(program, report_path, {});
    coverage.start(entry, stack, "entry");
    coverage.enter_block(entry, entry);
    coverage.leave_block(entry + 4, entry);
    check(coverage.begin_thunk({missing_import, "d3d9.dll", "Direct3DCreate9", {}, 0x1100, false, true}),
          "Unresolved import unexpectedly exhausted the trap limit");
    coverage.finish_thunk(true);
    coverage.lookup_miss(missing_block);

    for (const auto caller : {entry + 8, entry + 12}) {
        coverage.leave_block(caller, entry);
        check(coverage.begin_thunk(d3d9_method()), "D3D9 method unexpectedly exhausted the trap limit");
        coverage.lookup_miss(device_method);
    }
    pirates::x86::GuestContext guest{};
    guest.eip = device_method;
    coverage.fault(&guest, "Authored unsupported dispatch");

    const auto report = read_report(coverage, report_path);
    const auto& misses = report.at("recomp_lookup_misses");
    const auto& queue = report.at("bring_up_queue");
    const auto& calls = report.at("thunk_calls");
    const auto& method = queue.at(0);
    check(report.at("stop_reason") == "unsupported_d3d9_method" && misses.size() == 1 &&
              misses.at(0).at("address") == missing_block && misses.at(0).at("hits") == 1 &&
              method.at("kind") == "unsupported_d3d9_method" && method.at("hits") == 2 &&
              method.at("caller_block") == entry + 8 && method.at("interface") == "IDirect3DDevice9" &&
              method.at("symbol") == "#57" && method.at("resolved") == true && !method.contains("iat_rva"),
          "Resolved D3D9 COM slot was not ranked independently with its first caller");
    check(queue.at(1).at("kind") == "lookup_miss" && queue.at(2).at("kind") == "unimplemented_import" &&
              queue.at(2).at("iat_rva") == 0x1100 && !queue.at(2).contains("interface"),
          "Different kinds of blockers lost stable ranking or import metadata");
    check(calls.size() == 3 && calls.at(0).at("unimplemented") == true &&
              calls.at(1).at("blocker_kind") == "unsupported_d3d9_method" &&
              calls.at(2).at("unimplemented") == true && report.at("function_hits").at(0).at("blockers") == 4 &&
              report.at("fault").at("thunk").at("blocker_kind") == "unsupported_d3d9_method",
          "D3D9 blocker attribution was lost in first call or fault details");
}

void verify_trap_limit(const std::filesystem::path& report_path) {
    Coverage coverage(program, report_path, 1);
    std::array<std::byte, 32> bytes{};
    pirates::x86::GuestContext guest{};
    guest.memory = bytes;
    guest.memory_base = stack;
    pirates::x86::configure_stack(guest, stack, stack + static_cast<std::uint32_t>(bytes.size()));
    guest.gpr[static_cast<std::size_t>(pirates::x86::Reg::esp)] = stack;
    guest.eip = device_method;
    pirates::x86::write_stack(guest, stack + 4, 0x200000);
    pirates::x86::write_stack(guest, stack + 8, 7);
    pirates::x86::write_stack(guest, stack + 12, 1);
    coverage.attach(guest);
    coverage.start(entry, stack, "entry");
    check(coverage.begin_thunk(d3d9_method()), "First D3D9 method was denied");
    coverage.finish_thunk(false);
    check(!coverage.begin_thunk(d3d9_method()), "Trap limit allowed a pending D3D9 dispatch");
    const auto report = read_report(coverage, report_path);
    check(report.at("stop_reason") == "trap_limit" && report.at("thunk_call_count") == 1 &&
              report.at("thunk_calls").at(0).at("unimplemented") == false &&
              report.at("bring_up_queue").at(0).at("kind") == "next_thunk" &&
              !report.at("next_thunk").contains("blocker_kind") && !report.at("next_thunk").contains("d3d9_detail") &&
              !report.at("thunk_calls").at(0).contains("d3d9_detail") && report.at("d3d9_state_blockers").empty() &&
              report.at("recomp_lookup_misses").empty(),
          "Trap limit attributed an unobserved D3D9 result");
}

void verify_typed_d3d9_attribution(const std::filesystem::path& report_path) {
    namespace x86 = pirates::x86;
    constexpr std::uint32_t shader = 0x401000;
    constexpr std::uint32_t stack_bottom = 0x402000;
    constexpr std::uint32_t stack_top = 0x402200;
    static constexpr std::array shader_regions{pirates::recomp::Region{0x1000, 0x60, false, {}}};
    auto typed_program = program;
    typed_program.regions = shader_regions;
    Coverage coverage(typed_program, report_path, {});
    std::array<std::byte, stack_top - program.image_base> bytes{};
    x86::GuestContext guest{};
    guest.memory = bytes;
    guest.memory_base = program.image_base;
    x86::configure_stack(guest, stack_bottom, stack_top);
    coverage.attach(guest);
    coverage.start(entry, stack_bottom, "entry");
    coverage.enter_block(entry, entry);

    const auto write = [&](std::uint32_t address, std::uint32_t value) {
        for (std::uint32_t index = 0; index < 4; ++index) {
            bytes.at(address - program.image_base + index) = static_cast<std::byte>((value >> (8 * index)) & 0xff);
        }
    };
    write(shader, 0xfffe0300);     // vs_3_0
    write(shader + 4, 0x0001fffe); // one-word comment
    write(shader + 8, 0xa1b2c3d4);
    write(shader + 12, 0x01000001);
    write(shader + 16, 0x80000000);
    write(shader + 24, 0xffff0200); // ps_2_0
    write(shader + 28, 0x02000002);
    write(shader + 32, 0x80000000);
    write(shader + 36, 0x80000000);
    write(shader + 0x5c, 0xfffe0300); // Version fits, first opcode is outside this image region.
    write(shader - 8, 0xfffe0300);  // In-image gap with valid-looking bytes.
    write(shader - 4, 0x00000001);
    write(stack_top - 8, 0xffff0104); // Stack-resident ps_1_4.
    write(stack_top - 4, 0x00000004);
    write(shader + 40, 0xfffe0300);
    write(shader + 44, 0x7ffffffe); // Comment exceeding the diagnostic word budget.

    const auto call = [&](std::uint32_t slot, std::initializer_list<std::uint32_t> args,
                          std::optional<std::uint32_t> alternate_stack = {}) {
        constexpr auto esp_index = static_cast<std::size_t>(x86::Reg::esp);
        const auto token = 0xf2802000 + slot * 16;
        auto esp = alternate_stack.value_or(stack_bottom);
        guest.eip = token;
        guest.gpr[esp_index] = esp;
        for (const auto arg : args) {
            write(esp, arg);
            esp += 4;
        }
        check(coverage.begin_thunk({token, "d3d9.dll", "#" + std::to_string(slot), "IDirect3DDevice9", {}, true, true}),
              "Typed D3D9 call unexpectedly exhausted the trap limit");
        coverage.lookup_miss(token);
        coverage.lookup_miss(token); // One dispatch can only contribute one observation.
    };
    constexpr std::uint32_t self = 0x200000;
    constexpr std::uint32_t continuation = entry + 4;
    coverage.leave_block(entry + 16, entry);
    call(57, {continuation, self, 7, 0});    // SetRenderState
    call(57, {continuation, self, 7, 42});
    call(57, {continuation, self, 8, 1});
    call(69, {continuation, self, 1, 6, 2}); // SetSamplerState
    call(69, {continuation, self, 1, 6, 3});
    call(69, {continuation, self, 2, 6, 3});
    call(67, {continuation, self, 0, 1, 4}); // SetTextureStageState
    call(23, {continuation, self, 4, 4, 1, 0, 21, 0, 0, 0}); // CreateTexture
    call(25, {continuation, self, 4, 1, 0, 21, 0, 0, 0}); // CreateCubeTexture
    call(24, {continuation, self, 4, 4, 2, 1, 0, 22, 0, 0, 0}); // CreateVolumeTexture
    call(36, {continuation, self, 4, 4, 23, 0, 0, 0}); // CreateOffscreenPlainSurface
    call(91, {continuation, self, shader, 0});
    call(106, {continuation, self, shader + 24, 0});
    call(106, {continuation, self, stack_top - 8, 0});
    call(106, {continuation, self, shader, 0});     // Vertex token in pixel call.
    call(91, {continuation, self, shader + 0x5c, 0}); // Truncated image region.
    call(91, {continuation, self, shader - 8, 0}); // Unmapped image gap.
    call(91, {continuation, self, shader + 40, 0}); // Oversized comment.
    call(91, {continuation, self, 0xfffffffcu, 0}); // Unmapped high pointer.
    call(57, {continuation, self}, stack_top - 8); // Truncated frame.
    call(57, {continuation, 0, 7, 1});            // Null object skips payload attribution.
    call(89, {continuation, self, 0x144}); // SetFVF
    call(83, {continuation, self, 4, 2, 0xfffffffcu, 28}); // Pointer is deliberately outside the guest map.
    call(83, {continuation, self, 4, 3, 0, 28});
    call(83, {continuation, self, 4, 2, 0, 20});
    call(83, {continuation, self, 4, 2, 0}, stack_top - 20); // Missing stride.
    call(91, {continuation, self, shader, 0});
    coverage.fault(&guest, "Authored shader dispatch");

    const auto report = read_report(coverage, report_path);
    const auto& ranked = report.at("d3d9_state_blockers");
    const auto& events = report.at("thunk_calls");
    check(report.at("thunk_call_count") == 27 && report.at("recomp_lookup_misses").empty() &&
              report.at("function_hits").at(0).at("blockers") == 27 && ranked.size() == 15,
          "Typed state observations changed the method-level counts");
    check(ranked.at(0) == Json{{"rank", 1}, {"kind", "render_state"}, {"method", "SetRenderState"}, {"slot", 57},
                              {"state", 7}, {"value", 0}, {"hits", 2}, {"first_sequence", 1},
                              {"caller_block", entry + 16}, {"caller_function", entry}, {"caller_rva", 0x1000}} &&
              ranked.at(1).at("kind") == "sampler_state" && ranked.at(1).at("sampler") == 1 && ranked.at(1).at("hits") == 2 &&
              ranked.at(2).at("kind") == "first_shader_opcode" && ranked.at(2).at("hits") == 2 &&
              ranked.at(4).at("state") == 8 && ranked.at(5).at("sampler") == 2,
          "Typed rows did not rank independently by frequency and stable ties");
    check(events.at(1).at("d3d9_detail").at("value") == 42 &&
              events.at(6).at("d3d9_detail").at("kind") == "texture_stage_state" &&
              events.at(6).at("d3d9_detail").at("stage") == 0 &&
              events.at(7).at("d3d9_detail").at("format") == 21 &&
              events.at(8).at("d3d9_detail").at("method") == "CreateCubeTexture" &&
              events.at(9).at("d3d9_detail").at("format") == 22 && events.at(10).at("d3d9_detail").at("format") == 23,
          "Scalar events did not retain their own payload and resource roles");
    const auto& draw = events.at(22).at("d3d9_detail");
    check(events.at(21).at("d3d9_detail") ==
              Json{{"kind", "vertex_format"}, {"method", "SetFVF"}, {"slot", 89}, {"fvf", 0x144}} &&
          draw == Json{{"kind", "user_primitive"}, {"method", "DrawPrimitiveUP"}, {"slot", 83},
                       {"primitive_type", 4}, {"primitive_count", 2}, {"vertex_stride", 28}} &&
          events.at(23).at("d3d9_detail").at("primitive_count") == 3 &&
          events.at(24).at("d3d9_detail").at("vertex_stride") == 20 &&
          !events.at(25).contains("d3d9_detail") && events.at(25).at("unimplemented") == true &&
          ranked.at(3).at("kind") == "user_primitive" && ranked.at(3).at("hits") == 2,
          "FVF and DrawPrimitiveUP reports lost checked scalar arguments or grouped distinct strides");
    const auto& shader_detail = events.at(11).at("d3d9_detail");
    check(shader_detail == Json{{"kind", "first_shader_opcode"}, {"opcode", 1}, {"shader_stage", "vertex"},
                               {"shader_major", 3}, {"shader_minor", 0}, {"method", "CreateVertexShader"},
                               {"slot", 91}, {"word_offset", 3}} &&
              events.at(12).at("d3d9_detail").at("shader_stage") == "pixel" &&
              events.at(13).at("d3d9_detail").at("shader_minor") == 4 &&
              report.at("fault").at("thunk").at("d3d9_detail") == shader_detail,
          "Checked shader frames lost model information, their observed opcode or offset");
    for (std::size_t index = 14; index <= 20; ++index) {
        check(!events.at(index).contains("d3d9_detail") && events.at(index).at("unimplemented") == true,
              "Malformed arguments changed the actual method-level blocker or produced a payload");
    }
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 2) {
        return 2;
    }
    try {
        const std::filesystem::path report_path(argv[1]);
        verify_d3d9_attribution(report_path);
        verify_trap_limit(report_path);
        verify_typed_d3d9_attribution(report_path);
        std::filesystem::remove(report_path);
        std::puts("PASS: independently ranked D3D9 COM, import and lookup blockers with exact trap ordering");
        std::puts("PASS: checked D3D9 render, sampler, texture-stage, format and observed shader opcode rankings");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
