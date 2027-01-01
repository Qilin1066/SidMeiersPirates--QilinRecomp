"""Compile AMD FSR 3.1.6 optical-flow and frame-interpolation passes for Vulkan 1.3."""

import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from fsr3_compile import COMMON_HEADERS, DXC_FLAGS, SDK_COMMIT
from fsr3_spirv import inspect_portable_spirv


GPU_ROOT = Path("framegeneration/fsr3/include/gpu")
SHADER_ROOT = Path("framegeneration/fsr3/internal/shaders")
SHARED_SOURCES = (
    *(GPU_ROOT / "opticalflow" / f"ffx_opticalflow_{name}.h" for name in ("callbacks_hlsl", "common")),
    *(Path("api/internal/gpu") / f"{name}.h" for name in COMMON_HEADERS),
)
LUMA_BINDINGS = {("sampled_image", 0, 0, 1), ("storage_image", 0, 128, 1), ("uniform_buffer", 0, 256, 1)}
PYRAMID_BINDINGS = {("storage_image", 0, binding, 1) for binding in range(128, 135)}
INTERPOLATION_SETUP_BINDINGS = {
    ("sampled_image", 0, 0, 1),
    ("storage_image", 0, 132, 1),
    ("storage_buffer", 0, 133, 1),
    ("uniform_buffer", 0, 256, 1),
}
INTERPOLATION_RECONSTRUCT_BINDINGS = {
    ("sampled_image", 0, 0, 1),
    ("sampled_image", 0, 1, 1),
    ("storage_image", 0, 128, 1),
    ("storage_image", 0, 129, 1),
    ("storage_image", 0, 130, 1),
    ("uniform_buffer", 0, 256, 1),
}
INTERPOLATION_PREVIOUS_DEPTH_BINDINGS = {
    ("sampled_image", 0, 0, 1),
    ("sampled_image", 0, 1, 1),
    ("sampled_image", 0, 3, 1),
    ("storage_image", 0, 128, 1),
    ("uniform_buffer", 0, 256, 1),
    ("sampler", 0, 320, 1),
}
INTERPOLATION_GAME_VECTOR_BINDINGS = {
    *(("sampled_image", 0, binding, 1) for binding in range(5)),
    ("storage_image", 0, 128, 1),
    ("storage_image", 0, 129, 1),
    ("uniform_buffer", 0, 256, 1),
    ("sampler", 0, 320, 1),
}
INTERPOLATION_PYRAMID_BINDINGS = {
    ("sampled_image", 0, 0, 1),
    ("sampled_image", 0, 1, 1),
    ("storage_buffer", 0, 128, 1),
    *(("storage_image", 0, binding, 1) for binding in range(129, 141)),
    ("uniform_buffer", 0, 256, 1),
    ("uniform_buffer", 0, 257, 1),
}
INTERPOLATION_FLOW_VECTOR_BINDINGS = {
    ("sampled_image", 0, 0, 1),
    ("sampled_image", 0, 3, 1),
    ("sampled_image", 0, 4, 1),
    ("storage_image", 0, 128, 1),
    ("storage_image", 0, 129, 1),
    ("uniform_buffer", 0, 256, 1),
    ("sampler", 0, 320, 1),
}
INTERPOLATION_DISOCCLUSION_BINDINGS = {
    *(("sampled_image", 0, binding, 1) for binding in range(7)),
    ("storage_image", 0, 128, 1),
    ("uniform_buffer", 0, 256, 1),
    ("sampler", 0, 320, 1),
}
INTERPOLATION_MAIN_BINDINGS = {
    *(("sampled_image", 0, binding, 1) for binding in range(8)),
    ("storage_buffer", 0, 8, 1),
    ("storage_image", 0, 128, 1),  # Three-component write. Use an RGB view, such as B10G11R11.
    ("storage_image", 0, 129, 1),
    ("uniform_buffer", 0, 256, 1),
    ("sampler", 0, 320, 1),
}
INTERPOLATION_FINAL_BINDINGS = {
    *(("sampled_image", 0, binding, 1) for binding in range(4)),
    ("storage_image", 0, 128, 1),  # Read and write the same RGB view as main interpolation.
    ("storage_image", 0, 129, 1),
    ("uniform_buffer", 0, 256, 1),
}
COARSE_BINDINGS = {("sampled_image", 0, 0, 1), ("storage_image", 0, 128, 1), ("uniform_buffer", 0, 256, 1)}


def synchronize_divergence_reductions(data):
    # The stock final reduction steps depend on subgroup lockstep. Synchronize
    # the shared-memory writes before the next step reads them.
    step = (
        rb"^(    if \(iLocalIndex < (?P<lanes>32|16|8|4|2) *\) "
        rb"(?P<buffer>tempBuffer2?)\[iLocalIndex\] \+= "
        rb"(?P=buffer)\[iLocalIndex \+ (?P=lanes)\];)(\r?\n)"
    )
    patched, count = re.subn(step, rb"\1\4    FFX_GROUP_MEMORY_BARRIER;\4", data, flags=re.MULTILINE)
    if count != 10:
        raise ValueError("Expected five final shared-memory reduction steps in each divergence buffer")
    return patched


def fix_inpainting_extents(data):
    # Patch only the pinned AMD header body, retaining its original MIT notice.
    newline = b"\r\n" if b"\r\n" in data else b"\n"
    changes = (
        (b"FfxFloat32x3 ComputeInpainting(FfxInt32x2 iPxPos)",
         b"FfxFloat32x4 ComputeInpainting(FfxInt32x2 iPxPos)"),
        (b"        iTexSize /= 2;",
         b"        if (iTexSize.x <= 1 && iTexSize.y <= 1) {\n"
         b"            break;\n"
         b"        }\n"
         b"        iTexSize = max(iTexSize / 2, FfxInt32x2(1, 1));"),
        (b"    return fColor.rgb / fColor.w;", b"    return fColor;"),
        (b"        fInterpolatedColor.rgb = ffxLerp(fInterpolatedColor.rgb, ComputeInpainting(iPxPos) "
         b"* FfxFloat32(DisplaySize().x > 0), fInPaintingWeight);\n"
         b"        bWriteColor = true;",
         b"        const FfxFloat32x4 fInpainted = ComputeInpainting(iPxPos);\n"
         b"        if (fInpainted.w > 0.0f) {\n"
         b"            fInterpolatedColor.rgb = ffxLerp(fInterpolatedColor.rgb, (fInpainted.rgb / fInpainted.w) "
         b"* FfxFloat32(DisplaySize().x > 0), fInPaintingWeight);\n"
         b"            bWriteColor = true;\n"
         b"        }"),
    )
    for original, replacement in changes:
        original = original.replace(b"\n", newline)
        if data.count(original) != 1:
            raise ValueError("Unexpected source shape in pinned AMD final inpainting shader")
        data = data.replace(original, replacement.replace(b"\n", newline))
    return data


def compile_luma(sdk, dxc, validator, output, *, pyramid=False, histogram=False,
                 divergence=False, portable_divergence=False, flow_v5=False, filter_v5=False, scale_v5=False,
                 interpolation_setup=False, interpolation_reconstruct=False, interpolation_previous_depth=False,
                 interpolation_game_vectors=False, interpolation_game_pyramid=False, interpolation_flow_vectors=False,
                 interpolation_disocclusion=False, interpolation_main=False, interpolation_output_pyramid=False,
                 interpolation_final=False, interpolation_final_portable=False):
    interpolation_final = interpolation_final or interpolation_final_portable
    name = "prepare_luma"
    digest = "07ded8797ccffd039eaea13acbc83ddd2ea1fb790df32ef98de066a9b57b5a6d"
    expected_workgroup = (16, 16, 1)
    expected_bindings = LUMA_BINDINGS
    flags = DXC_FLAGS
    defines = ["-DFFX_GPU=1", "-DFFX_HLSL=1", "-DFFX_HALF=0"]
    extra_sources = ()
    if pyramid:
        name = "compute_luminance_pyramid"
        digest = "b4e60d41681bc7ea1d5b2b2e365b49375b6aa142aec47ba8fae24fc939b7787e"
        expected_workgroup = (256, 1, 1)
        expected_bindings = PYRAMID_BINDINGS
        extra_sources = (GPU_ROOT / "spd/ffx_spd.h",)
        defines.append("-DFFX_SPD_NO_WAVE_OPERATIONS=1")
    interpolation_atomics = (interpolation_reconstruct or interpolation_previous_depth or
                             interpolation_game_vectors or interpolation_flow_vectors)
    interpolation_pyramid = interpolation_game_pyramid or interpolation_output_pyramid
    if histogram or divergence or portable_divergence or interpolation_atomics:
        # Vulkan image atomics require a concrete format. The stock host uses R32_UINT for these.
        flags = tuple(flag for flag in DXC_FLAGS if flag != "-fspv-use-unknown-image-format")
    if histogram:
        name = "generate_scd_histogram"
        digest = "7fb1a950bce6940533e248528df09e68855110d0ef02f207e0ffdb7db339eff9"
        expected_workgroup = (32, 8, 1)
    if divergence or portable_divergence:
        name = "compute_scd_divergence"
        digest = "0e817869b80bcbbfc2d2d9d03cb78ea06d8051b53d2b04b411aad6a44fe3151d"
        expected_workgroup = (256, 1, 1)
        expected_bindings = {("storage_image", 0, binding, 1) for binding in range(128, 132)}
    shader_file = f"ffx_opticalflow_{name}_pass.hlsl"
    if flow_v5:
        name = "compute_optical_flow_v5"
        shader_file = "ffx_opticalflow_compute_optical_flow_advanced_pass_v5.hlsl"
        digest = "fa1c4b1df45cb045f8d98b0815c65eb7273f5ff8ec912186c5f28fb3d60d256d"
        expected_workgroup = (64, 1, 1)
        expected_bindings = LUMA_BINDINGS | {("sampled_image", 0, 1, 1), ("storage_image", 0, 129, 1)}
    if filter_v5:
        name = "filter_optical_flow_v5"
        shader_file = "ffx_opticalflow_filter_optical_flow_pass_v5.hlsl"
        digest = "e43ec8d02fcdc04a7d51f47fc264f34eaaf5c2c9f6b5978f1d44f40c126c096e"
        expected_workgroup = (16, 4, 1)
        expected_bindings = {("sampled_image", 0, 0, 1), ("storage_image", 0, 128, 1)}
    if scale_v5:
        name = "scale_optical_flow_advanced_v5"
        shader_file = "ffx_opticalflow_scale_optical_flow_advanced_pass_v5.hlsl"
        digest = "9108453b19f8cd28ca9a101b8477607521e1344fc2e0815a3d156b3009c892de"
        expected_workgroup = (4, 4, 4)
        expected_bindings = LUMA_BINDINGS | {
            ("sampled_image", 0, 1, 1), ("sampled_image", 0, 2, 1), ("storage_image", 0, 129, 1),
        }
    shader_path = SHADER_ROOT / shader_file
    shader_header = GPU_ROOT / "opticalflow" / f"ffx_opticalflow_{name}.h"
    source_paths = (*SHARED_SOURCES, shader_path, shader_header, *extra_sources)
    if (interpolation_setup or interpolation_atomics or interpolation_pyramid or
            interpolation_disocclusion or interpolation_main or interpolation_final):
        if interpolation_setup:
            name = "frameinterpolation_setup"
            pass_header = "setup"
            digest = "31bf355622d6f56be304989f5d4a36367f8b51c3286e61669050b5e5934d5432"
            expected_bindings = INTERPOLATION_SETUP_BINDINGS
        elif interpolation_reconstruct:
            name = "frameinterpolation_reconstruct_and_dilate"
            pass_header = "reconstruct_dilated_velocity_and_previous_depth"
            digest = "5681ce06446bcb13dc11ef74f1f140a84c3f4d290430a91b77d3a267dbe88684"
            expected_bindings = INTERPOLATION_RECONSTRUCT_BINDINGS
        elif interpolation_previous_depth:
            name = "frameinterpolation_reconstruct_previous_depth"
            pass_header = "reconstruct_previous_depth"
            digest = "d9e706880a4daab547b18f9d43f278e3be65a53a02068117d68d54776a81fbe4"
            expected_bindings = INTERPOLATION_PREVIOUS_DEPTH_BINDINGS
        elif interpolation_game_vectors:
            name = "frameinterpolation_game_motion_vector_field"
            pass_header = "game_motion_vector_field"
            digest = "d81ac16a4270aad379d78a553eae9b53eb8e15d86448c6682b984b43f4c6c786"
            expected_bindings = INTERPOLATION_GAME_VECTOR_BINDINGS
        elif interpolation_pyramid:
            if interpolation_game_pyramid:
                pass_header = "compute_game_vector_field_inpainting_pyramid"
                digest = "c63295ad6aec1119d988f58afd1c2cd9ac707962d5a861ada2809edabc0a8600"
            else:
                # The color pyramid consumes the split RGB output and R8 hole mask from main interpolation.
                pass_header = "compute_inpainting_pyramid"
                digest = "7ac008f7754c1d1ddf7e5506f3d7540bd277c381c69c6b4215c4a15845f3d578"
            name = f"frameinterpolation_{pass_header}"
            expected_bindings = INTERPOLATION_PYRAMID_BINDINGS
            extra_sources = (GPU_ROOT / "spd/ffx_spd.h",)
            # The wave path emits a compute-derivative extension. AMD's shared-memory path keeps the stock sources.
            defines.append("-DFFX_SPD_NO_WAVE_OPERATIONS=1")
        elif interpolation_flow_vectors:
            name = "frameinterpolation_optical_flow_vector_field"
            pass_header = "optical_flow_vector_field"
            digest = "10e82245ea95e90bfd6d2fe3dc127b6e49f9bee7f04139ccc9dc3f785af1912b"
            expected_bindings = INTERPOLATION_FLOW_VECTOR_BINDINGS
        elif interpolation_disocclusion:
            name = "frameinterpolation_disocclusion_mask"
            pass_header = "disocclusion_mask"
            digest = "010533e686a5f38ed5ba52462617dd34597c7d6ce6b5eef6c90e2d595f1ff3e4"
            expected_bindings = INTERPOLATION_DISOCCLUSION_BINDINGS
        elif interpolation_final:
            name = "frameinterpolation_inpainting"
            pass_header = "inpainting"
            digest = "18e3b375a807532bdc3b2a5456540e0f4038f063f746f0870d1543b24788058f"
            expected_bindings = INTERPOLATION_FINAL_BINDINGS
        else:
            name = "frameinterpolation"
            digest = "406e3a80cea88a3c9f3b2cab723e2b9d915965589ca45cdef84a313ef484a2d9"
            expected_bindings = INTERPOLATION_MAIN_BINDINGS
        shader_path = SHADER_ROOT / f"ffx_{name}_pass.hlsl"
        header_name = "ffx_frameinterpolation.h" if interpolation_main else f"ffx_frameinterpolation_{pass_header}.h"
        shader_header = GPU_ROOT / "frameinterpolation" / header_name
        source_paths = (
            shader_path,
            shader_header,
            *(GPU_ROOT / "frameinterpolation" / f"ffx_frameinterpolation_{header}.h"
              for header in ("callbacks_hlsl", "common", "resources")),
            *(Path("api/internal/gpu") / f"{header}.h" for header in COMMON_HEADERS),
            *extra_sources,
        )
        expected_workgroup = (256, 1, 1) if interpolation_pyramid else (8, 8, 1)
    sources = {path: (sdk / path).read_bytes() for path in source_paths}
    closure = hashlib.sha256()
    for path, data in sorted(sources.items(), key=lambda item: item[0].as_posix()):
        closure.update(path.as_posix().encode("ascii") + b"\0" + hashlib.sha256(data).digest())
    if closure.hexdigest() != digest:
        raise ValueError(f"{name} shader sources do not match FidelityFX SDK v2.4.0 ({SDK_COMMIT})")
    if portable_divergence:
        sources[shader_header] = synchronize_divergence_reductions(sources[shader_header])
    if interpolation_final_portable:
        sources[shader_header] = fix_inpainting_extents(sources[shader_header])

    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".fsr3-luma-", dir=output.parent) as work:
        staging = Path(work)
        for path, data in sources.items():
            target = staging / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
        shader = staging / f"{name}.spv"
        subprocess.run([
            str(dxc), *flags, *defines,
            "-I", str(staging / GPU_ROOT), "-Fo", str(shader), str(staging / shader_path),
        ], check=True)
        data = shader.read_bytes()
        info = inspect_portable_spirv(data, subgroup_arithmetic=flow_v5,
                                      extended_storage_formats=interpolation_reconstruct)
        if flow_v5 and not {"GroupNonUniform", "GroupNonUniformArithmetic"} <= set(info.capabilities):
            raise ValueError("Expected subgroup arithmetic in the stock optical-flow V5 shader")
        if interpolation_reconstruct and "StorageImageExtendedFormats" not in info.capabilities:
            raise ValueError("Expected typed RG32F storage in the frame-interpolation reconstruction shader")
        if interpolation_atomics and not interpolation_reconstruct and info.capabilities != ("Shader",):
            raise ValueError(f"Expected only the core Shader capability in the {name} shader")
        if (interpolation_pyramid or interpolation_final) and set(info.capabilities) != {
            "Shader", "StorageImageReadWithoutFormat", "StorageImageWriteWithoutFormat",
        }:
            raise ValueError(f"Expected formatless storage image access in the {name} shader")
        if (interpolation_disocclusion or interpolation_main) and info.capabilities != ("Shader", "StorageImageWriteWithoutFormat"):
            raise ValueError(f"Expected formatless storage image writes in the {name} shader")
        bindings = {(item.kind, item.set, item.binding, item.count) for item in info.descriptors}
        if (info.entry_point != "CS" or info.workgroup_size != expected_workgroup or bindings != expected_bindings):
            raise ValueError(f"Unexpected {name} shader interface")
        subprocess.run([str(validator), "--target-env", "vulkan1.3", str(shader)], check=True)
        shader.replace(output)
    return hashlib.sha256(data).hexdigest()


def compile_coarse(dxc, validator, output):
    source = Path(__file__).resolve().parent / "shaders" / "fsr3_weighted_coarse.hlsl"
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".fsr3-coarse-", dir=output.parent) as work:
        shader = Path(work) / "fsr3_weighted_coarse.spv"
        subprocess.run([str(dxc), *DXC_FLAGS, "-Fo", str(shader), str(source)], check=True)
        data = shader.read_bytes()
        info = inspect_portable_spirv(data)
        bindings = {(item.kind, item.set, item.binding, item.count) for item in info.descriptors}
        if (info.entry_point != "CS" or info.workgroup_size != (8, 8, 1) or bindings != COARSE_BINDINGS or
                info.capabilities != ("Shader", "StorageImageWriteWithoutFormat")):
            raise ValueError("Unexpected portable coarse color reduction shader interface")
        subprocess.run([str(validator), "--target-env", "vulkan1.3", str(shader)], check=True)
        shader.replace(output)
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk-root", type=Path, help="Pinned Kits/FidelityFX directory for stock shader profiles")
    parser.add_argument("--dxc", type=Path, required=True)
    parser.add_argument("--spirv-val", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="Destination for the validated SPIR-V")
    pass_options = parser.add_mutually_exclusive_group()
    pass_options.add_argument("--pyramid", action="store_true", help="Build the six-level luminance pyramid pass")
    pass_options.add_argument("--histogram", action="store_true", help="Build the scene-change histogram pass")
    pass_options.add_argument("--divergence", action="store_true", help="Build the stock scene-change divergence pass")
    pass_options.add_argument("--portable-divergence", action="store_true",
                              help="Build divergence with synchronized shared-memory reductions")
    pass_options.add_argument("--flow-v5", action="store_true", help="Build the stock subgroup optical-flow V5 search pass")
    pass_options.add_argument("--filter-v5", action="store_true", help="Build the stock optical-flow V5 motion filter")
    pass_options.add_argument("--scale-v5", action="store_true", help="Build the stock optical-flow V5 prediction scale pass")
    pass_options.add_argument("--interpolation-setup", action="store_true",
                              help="Build the stock frame-interpolation setup pass")
    pass_options.add_argument("--interpolation-reconstruct", action="store_true",
                              help="Build stock frame-interpolation depth and motion-vector reconstruction")
    pass_options.add_argument("--interpolation-previous-depth", action="store_true",
                              help="Build stock half-motion depth reprojection for frame interpolation")
    pass_options.add_argument("--interpolation-game-vectors", action="store_true",
                              help="Build the stock frame-interpolation game-motion-vector field")
    pass_options.add_argument("--interpolation-game-pyramid", action="store_true",
                              help="Build the no-wave frame-interpolation game-vector inpainting pyramid")
    pass_options.add_argument("--interpolation-flow-vectors", action="store_true",
                              help="Build the stock frame-interpolation optical-flow vector field")
    pass_options.add_argument("--interpolation-disocclusion", action="store_true",
                              help="Build the stock frame-interpolation disocclusion mask")
    pass_options.add_argument("--interpolation-main", action="store_true",
                              help="Build the stock main frame-interpolation pass")
    pass_options.add_argument("--interpolation-output-pyramid", action="store_true",
                              help="Build the no-wave frame-interpolation output color inpainting pyramid")
    pass_options.add_argument("--interpolation-final", action="store_true",
                              help="Build the stock final frame-interpolation inpainting and HUD composition pass")
    pass_options.add_argument("--interpolation-final-portable", action="store_true",
                              help="Build pinned final inpainting with rectangular mip bounds and a zero-weight guard")
    pass_options.add_argument("--interpolation-coarse", action="store_true",
                              help="Build the project-authored coarse color pyramid reducer without the AMD SDK")
    args = parser.parse_args()
    if not args.interpolation_coarse and args.sdk_root is None:
        parser.error("--sdk-root is required for stock shader profiles")
    try:
        dxc = args.dxc.resolve(strict=True)
        validator = args.spirv_val.resolve(strict=True)
        output = args.output.resolve()
        if args.interpolation_coarse:
            digest = compile_coarse(dxc, validator, output)
            print(f"PASS: validated portable FSR coarse reduction shader (SHA-256 {digest})")
            return 0
        digest = compile_luma(args.sdk_root.resolve(strict=True), dxc, validator, output,
                              pyramid=args.pyramid, histogram=args.histogram, divergence=args.divergence,
                              portable_divergence=args.portable_divergence, flow_v5=args.flow_v5, filter_v5=args.filter_v5,
                              scale_v5=args.scale_v5, interpolation_setup=args.interpolation_setup,
                              interpolation_reconstruct=args.interpolation_reconstruct,
                              interpolation_previous_depth=args.interpolation_previous_depth,
                              interpolation_game_vectors=args.interpolation_game_vectors,
                              interpolation_game_pyramid=args.interpolation_game_pyramid,
                              interpolation_flow_vectors=args.interpolation_flow_vectors,
                              interpolation_disocclusion=args.interpolation_disocclusion,
                              interpolation_main=args.interpolation_main,
                              interpolation_output_pyramid=args.interpolation_output_pyramid,
                              interpolation_final=args.interpolation_final,
                              interpolation_final_portable=args.interpolation_final_portable)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"fsr3_framegen_luma: {error}", file=sys.stderr)
        return 1
    name = "luminance pyramid" if args.pyramid else "luma preparation"
    if args.histogram:
        name = "scene-change histogram"
    if args.divergence:
        name = "stock scene-change divergence"
    if args.portable_divergence:
        name = "scene-change divergence with workgroup barriers"
    if args.flow_v5:
        name = "stock V5 search"
    if args.filter_v5:
        name = "stock V5 filter"
    if args.scale_v5:
        name = "stock V5 prediction scale"
    label = f"optical-flow {name}"
    if args.interpolation_setup:
        label = "stock frame-interpolation setup"
    if args.interpolation_reconstruct:
        label = "stock frame-interpolation depth and motion-vector reconstruction"
    if args.interpolation_previous_depth:
        label = "stock frame-interpolation half-motion depth reprojection"
    if args.interpolation_game_vectors:
        label = "stock frame-interpolation game-motion-vector field"
    if args.interpolation_game_pyramid:
        label = "no-wave frame-interpolation game-vector inpainting pyramid"
    if args.interpolation_flow_vectors:
        label = "stock frame-interpolation optical-flow vector field"
    if args.interpolation_disocclusion:
        label = "stock frame-interpolation disocclusion mask"
    if args.interpolation_main:
        label = "stock main frame-interpolation"
    if args.interpolation_output_pyramid:
        label = "no-wave frame-interpolation output color inpainting pyramid"
    if args.interpolation_final:
        label = "stock final frame-interpolation inpainting and HUD composition"
    if args.interpolation_final_portable:
        label = "portable final frame-interpolation inpainting and HUD composition"
    print(f"PASS: validated FSR 3.1.6 {label} shader (SHA-256 {digest})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
