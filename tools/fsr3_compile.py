"""Build the pinned AMD FSR 3.1.6 portable Vulkan shaders into a local bundle."""

import argparse
from dataclasses import asdict, dataclass
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from fsr3_spirv import inspect_portable_spirv


SDK_COMMIT = "7539ae8b6568ad29ed78a753404351daf3b5cca7"
SHADER_ROOT = Path("upscalers/fsr3/internal/shaders")
INCLUDE_ROOT = Path("upscalers/fsr3/include/gpu")
SHADER_PASSES = (
    "accumulate",
    "autogen_reactive",
    "debug_view",
    "luma_instability",
    "luma_pyramid",
    "prepare_inputs",
    "prepare_reactivity",
    "rcas",
    "shading_change",
    "shading_change_pyramid",
)
UPSCALE_HEADERS = (
    "accumulate",
    "callbacks_hlsl",
    "common",
    "debug_view",
    "luma_instability",
    "luma_pyramid",
    "prepare_inputs",
    "prepare_reactivity",
    "rcas",
    "reproject",
    "resources",
    "sample",
    "shading_change",
    "shading_change_pyramid",
    "upsample",
)
COMMON_HEADERS = (
    "ffx_common_types",
    "ffx_core",
    "ffx_core_cpu",
    "ffx_core_gpu_common",
    "ffx_core_gpu_common_half",
    "ffx_core_hlsl",
    "ffx_core_portability",
)
SOURCE_PATHS = (
    *(SHADER_ROOT / f"ffx_fsr3upscaler_{name}_pass.hlsl" for name in SHADER_PASSES),
    *(INCLUDE_ROOT / "fsr3upscaler" / f"ffx_fsr3upscaler_{name}.h" for name in UPSCALE_HEADERS),
    INCLUDE_ROOT / "fsr1/ffx_fsr1.h",
    INCLUDE_ROOT / "spd/ffx_spd.h",
    *(Path("api/internal/gpu") / f"{name}.h" for name in COMMON_HEADERS),
)
SOURCE_CLOSURE_SHA256 = "3cfbd0b53e73048a8d4060688e08a0254e287a9d8920eb2ebdcc93736301f57a"

DXC_FLAGS = (
    "-spirv", "-fspv-target-env=vulkan1.3", "-T", "cs_6_6", "-E", "CS",
    "-fvk-use-dx-layout", "-fspv-use-unknown-image-format",
    "-fvk-t-shift", "0", "0",
    "-fvk-u-shift", "128", "0",
    "-fvk-b-shift", "256", "0",
    "-fvk-s-shift", "320", "0",
)
BASE_DEFINES = {
    "FFX_GPU": 1,
    "FFX_HLSL": 1,
    "FFX_HALF": 0,
    "FFX_SPD_NO_WAVE_OPERATIONS": 1,
    "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS": 1,
    "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS": 0,
    "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH": 0,
}


@dataclass(frozen=True)
class Shader:
    name: str
    source_pass: str
    hdr: bool = False
    sharpen: bool = False


def variants():
    for name in SHADER_PASSES:
        yield Shader(name, name)
    yield Shader("accumulate_hdr", "accumulate", hdr=True)
    yield Shader("accumulate_sharpen", "accumulate", sharpen=True)
    yield Shader("accumulate_sharpen_hdr", "accumulate", hdr=True, sharpen=True)


def stage_sources(sdk_root, staged_sdk):
    # Include path spelling in the digest so swapping two sources fails the pin.
    closure = hashlib.sha256()
    for relative in sorted(SOURCE_PATHS, key=Path.as_posix):
        data = (sdk_root / relative).read_bytes()
        digest = hashlib.sha256(data).digest()
        closure.update(relative.as_posix().encode("ascii") + b"\0" + digest)
        staged_path = staged_sdk / relative
        staged_path.parent.mkdir(parents=True, exist_ok=True)
        staged_path.write_bytes(data)
    if closure.hexdigest() != SOURCE_CLOSURE_SHA256:
        raise ValueError(f"FSR shader sources do not match FidelityFX SDK v2.4.0 ({SDK_COMMIT})")

    # Vulkan permits formatless ordinary storage access. ImageTexelPointer
    # requires a concrete format, and the stock host creates these as R32_UINT.
    callbacks = staged_sdk / INCLUDE_ROOT / "fsr3upscaler/ffx_fsr3upscaler_callbacks_hlsl.h"
    data = callbacks.read_bytes()
    declarations = (
        b"RWTexture2D<FfxUInt32> rw_reconstructed_previous_nearest_depth ",
        b"globallycoherent RWTexture2D<FfxUInt32>   rw_spd_global_atomic ",
    )
    for declaration in declarations:
        if data.count(declaration) != 1:
            raise ValueError(f"missing unique FSR atomic declaration: {declaration.decode('ascii')}")
        data = data.replace(declaration, b'[[vk::image_format("r32ui")]] ' + declaration, 1)
    callbacks.write_bytes(data)


def build_shader(shader, sdk_root, dxc, validator, staging):
    source = sdk_root / SHADER_ROOT / f"ffx_fsr3upscaler_{shader.source_pass}_pass.hlsl"
    compiled_path = staging / f"{shader.name}.spv"
    defines = dict(BASE_DEFINES)
    defines["FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT"] = int(shader.hdr)
    defines["FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING"] = int(shader.sharpen)
    command = [
        str(dxc), *DXC_FLAGS, "-I", str(sdk_root / INCLUDE_ROOT),
        *(f"-D{key}={value}" for key, value in defines.items()),
        "-Fo", str(compiled_path), str(source),
    ]
    try:
        subprocess.run(command, check=True)
        blob = compiled_path.read_bytes()
        info = inspect_portable_spirv(blob)
        if info.entry_point != "CS":
            raise ValueError("unexpected shader entry point")
        for descriptor in info.descriptors:
            if descriptor.kind == "sampler" and (descriptor.set != 0 or descriptor.binding not in (320, 321)):
                raise ValueError("sampler binding cannot be consumed by the AMD Vulkan backend")
        digest = hashlib.sha256(blob).hexdigest()
        filename = f"{shader.name}-{digest}.spv"
        subprocess.run([str(validator), "--target-env", "vulkan1.3", str(compiled_path)], check=True)
        compiled_path.replace(staging / filename)
    except ValueError as error:
        raise ValueError(f"{shader.name}: {error}") from error
    except subprocess.CalledProcessError as error:
        raise ValueError(f"{shader.name}: {Path(error.cmd[0]).name} exited with {error.returncode}") from error

    return {
        **asdict(shader),
        "file": filename,
        "sha256": digest,
        "entry_point": info.entry_point,
        "workgroup_size": info.workgroup_size,
        "descriptors": [asdict(item) for item in info.descriptors],
    }


def build_bundle(sdk_root, dxc, validator, output_dir):
    output_dir.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".fsr3-", dir=output_dir) as work:
        staging = Path(work)
        staged_sdk = staging / "sdk"
        stage_sources(sdk_root, staged_sdk)
        shaders = [build_shader(shader, staged_sdk, dxc, validator, staging) for shader in variants()]
        manifest = {
            "schema": 1,
            "effect": "FSR 3.1.6",
            "sdk_version": "2.4.0",
            "sdk_commit": SDK_COMMIT,
            "source_closure_sha256": SOURCE_CLOSURE_SHA256,
            "profile": "vulkan1.3-fp32-lds-forward-depth",
            "shaders": shaders,
        }
        manifest_path = staging / "manifest.json"
        manifest_path.write_bytes((json.dumps(manifest, indent=2) + "\n").encode("utf-8"))
        # Existing manifests still refer to their original content-addressed files
        # until every replacement module has been validated and published.
        for shader in shaders:
            filename = shader["file"]
            (staging / filename).replace(output_dir / filename)
        manifest_path.replace(output_dir / manifest_path.name)
    return len(shaders)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk-root", type=Path, required=True, help="Pinned Kits/FidelityFX directory")
    parser.add_argument("--dxc", type=Path, required=True, help="DirectX Shader Compiler executable")
    parser.add_argument("--spirv-val", type=Path, required=True, help="SPIRV-Tools validator executable")
    parser.add_argument("--output-dir", type=Path, required=True, help="Local directory for SPIR-V and manifest.json")
    args = parser.parse_args()
    try:
        output = args.output_dir.resolve()
        count = build_bundle(args.sdk_root.resolve(strict=True), args.dxc.resolve(strict=True),
                             args.spirv_val.resolve(strict=True), output)
    except (OSError, ValueError) as error:
        print(f"fsr3_compile: {error}", file=sys.stderr)
        return 1
    print(f"PASS: validated {count} FSR 3.1.6 Vulkan shaders in {output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
