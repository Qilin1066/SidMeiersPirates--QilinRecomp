#pragma once

#include "d3d9_program_keys.hpp"

// The programs of each state key as GLSL, compiled by glslang. Only the tests use it, as the reference for the SPIR-V
// that recomp/runtime/gfx/d3d9/d3d9_program_spirv.cpp writes. Both lay out their uniform blocks alike. It does not know
// VertexKey::vertex_point_size and VertexKey::absent, and turns blended normals by the matrices themselves.
namespace pirates::d3d9::detail {

[[nodiscard]] BuiltProgram reference_program(const Recipe& recipe);

} // namespace pirates::d3d9::detail
