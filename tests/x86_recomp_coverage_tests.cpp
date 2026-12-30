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
    coverage.start(entry, stack, "entry");
    check(coverage.begin_thunk(d3d9_method()), "First D3D9 method was denied");
    coverage.finish_thunk(false);
    check(!coverage.begin_thunk(d3d9_method()), "Trap limit allowed a pending D3D9 dispatch");
    const auto report = read_report(coverage, report_path);
    check(report.at("stop_reason") == "trap_limit" && report.at("thunk_call_count") == 1 &&
              report.at("thunk_calls").at(0).at("unimplemented") == false &&
              report.at("bring_up_queue").at(0).at("kind") == "next_thunk" &&
              !report.at("next_thunk").contains("blocker_kind") && report.at("recomp_lookup_misses").empty(),
          "Trap limit attributed an unobserved D3D9 result");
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
        std::filesystem::remove(report_path);
        std::puts("PASS: independently ranked D3D9 COM, import and lookup blockers with exact trap ordering");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
