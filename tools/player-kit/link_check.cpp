// Stands in for the code qilin lift makes from Pirates!.exe (an empty table
// and the one function the start-up calls by name), so the player kit can be
// linked without it: CI builds this to show that libpirates_kit.a and its
// system libraries are complete.
// As in nearly every file of it: guest.hpp then leaves most headers out, and has
// to compile without them (QILIN_SLIM there).
#define QILIN_LIFTED_SCALAR 1
#include "guest.hpp"

namespace qilin::gen {
extern const Entry kFunctions[] = {{0u, nullptr}};
extern const size_t kFunctionCount = 0;
const Entry* lookup(uint32_t) { return nullptr; }
void dispatch_miss(qilin::rt::Context&, uint32_t, DispatchCache&) {}
extern const BuildModule kModules[] = {{"", 0u, ""}};
extern const size_t kModuleCount = 0;
extern const BuildRegion kBuildRegions[] = {{"", 0u, 0u}};
extern const size_t kBuildRegionCount = 0;
extern const char kBuildName[] = "";
}  // namespace qilin::gen
