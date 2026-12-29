"""Compile AMD FSR 3.1.6 optical-flow luminance shaders for Vulkan 1.3."""

import argparse
import hashlib
from pathlib import Path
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


def compile_luma(sdk, dxc, validator, output, pyramid=False):
    name = "compute_luminance_pyramid" if pyramid else "prepare_luma"
    shader_path = SHADER_ROOT / f"ffx_opticalflow_{name}_pass.hlsl"
    shader_header = GPU_ROOT / "opticalflow" / f"ffx_opticalflow_{name}.h"
    source_paths = (*SHARED_SOURCES, shader_path, shader_header)
    digest = "07ded8797ccffd039eaea13acbc83ddd2ea1fb790df32ef98de066a9b57b5a6d"
    defines = ["-DFFX_GPU=1", "-DFFX_HLSL=1", "-DFFX_HALF=0"]
    if pyramid:
        source_paths += (GPU_ROOT / "spd/ffx_spd.h",)
        digest = "b4e60d41681bc7ea1d5b2b2e365b49375b6aa142aec47ba8fae24fc939b7787e"
        defines.append("-DFFX_SPD_NO_WAVE_OPERATIONS=1")
    expected_workgroup = (256, 1, 1) if pyramid else (16, 16, 1)
    expected_bindings = PYRAMID_BINDINGS if pyramid else LUMA_BINDINGS
    sources = {path: (sdk / path).read_bytes() for path in source_paths}
    closure = hashlib.sha256()
    for path, data in sorted(sources.items(), key=lambda item: item[0].as_posix()):
        closure.update(path.as_posix().encode("ascii") + b"\0" + hashlib.sha256(data).digest())
    if closure.hexdigest() != digest:
        raise ValueError(f"Optical-flow shader sources do not match FidelityFX SDK v2.4.0 ({SDK_COMMIT})")

    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".fsr3-luma-", dir=output.parent) as work:
        staging = Path(work)
        for path, data in sources.items():
            target = staging / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
        shader = staging / f"{name}.spv"
        subprocess.run([
            str(dxc), *DXC_FLAGS, *defines,
            "-I", str(staging / GPU_ROOT), "-Fo", str(shader), str(staging / shader_path),
        ], check=True)
        data = shader.read_bytes()
        info = inspect_portable_spirv(data)
        bindings = {(item.kind, item.set, item.binding, item.count) for item in info.descriptors}
        if (info.entry_point != "CS" or info.workgroup_size != expected_workgroup or bindings != expected_bindings):
            raise ValueError("Unexpected optical-flow luma shader interface")
        subprocess.run([str(validator), "--target-env", "vulkan1.3", str(shader)], check=True)
        shader.replace(output)
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk-root", type=Path, required=True, help="Pinned Kits/FidelityFX directory")
    parser.add_argument("--dxc", type=Path, required=True)
    parser.add_argument("--spirv-val", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="Destination for the validated SPIR-V")
    parser.add_argument("--pyramid", action="store_true", help="Build the six-level luminance pyramid pass")
    args = parser.parse_args()
    try:
        digest = compile_luma(args.sdk_root.resolve(strict=True), args.dxc.resolve(strict=True),
                              args.spirv_val.resolve(strict=True), args.output.resolve(), pyramid=args.pyramid)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"fsr3_framegen_luma: {error}", file=sys.stderr)
        return 1
    name = "luminance pyramid" if args.pyramid else "luma preparation"
    print(f"PASS: validated FSR 3.1.6 optical-flow {name} shader (SHA-256 {digest})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
