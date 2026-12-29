"""Generate the AMD Vulkan host shader table from a verified portable FSR 3.1.6 bundle."""

import argparse
from dataclasses import asdict
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
from tempfile import TemporaryDirectory

from fsr3_compile import SDK_COMMIT, SOURCE_CLOSURE_SHA256, variants
from fsr3_spirv import inspect_portable_spirv


BUNDLE_PROFILE = {
    "schema": 1,
    "effect": "FSR 3.1.6",
    "sdk_version": "2.4.0",
    "sdk_commit": SDK_COMMIT,
    "source_closure_sha256": SOURCE_CLOSURE_SHA256,
    "profile": "vulkan1.3-fp32-lds-forward-depth",
}

# SPIR-V binding numbers are already shifted for Vulkan. The stock backend
# consumes these numbers directly and creates its immutable samplers at 320/321.
BINDINGS = {
    "uniform_buffer": ("cbvCount", "ConstantBuffer", 256, 320),
    "sampled_image": ("srvTextureCount", "SRVTexture", 0, 128),
    "storage_image": ("uavTextureCount", "UAVTexture", 128, 256),
    "sampler": ("samplerCount", "Sampler", 320, 322),
}

PASS_SHADERS = {
    "PREPARE_INPUTS": "prepare_inputs",
    "LUMA_PYRAMID": "luma_pyramid",
    "SHADING_CHANGE_PYRAMID": "shading_change_pyramid",
    "SHADING_CHANGE": "shading_change",
    "PREPARE_REACTIVITY": "prepare_reactivity",
    "LUMA_INSTABILITY": "luma_instability",
    "ACCUMULATE": "accumulate",
    "ACCUMULATE_SHARPEN": "accumulate_sharpen",
    "RCAS": "rcas",
    "DEBUG_VIEW": "debug_view",
    "GENERATE_REACTIVE": "autogen_reactive",
}

# Published with the AMD shader code contained in the generated translation unit.
SHADER_LICENSE = """// Copyright (C) 2026 Advanced Micro Devices, Inc.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE."""


def load_bundle(manifest_path):
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(manifest, dict) or any(manifest.get(key) != value for key, value in BUNDLE_PROFILE.items()):
        raise ValueError("Expected the pinned FSR 3.1.6 portable Vulkan shader manifest")
    expected = {variant.name: asdict(variant) for variant in variants()}
    records = manifest.get("shaders")
    if not isinstance(records, list) or len(records) != len(expected):
        raise ValueError(f"Expected exactly {len(expected)} FSR shader variants")

    shaders = {}
    for entry in records:
        if not isinstance(entry, dict) or not isinstance(entry.get("name"), str):
            raise ValueError("Invalid FSR shader record")
        name = entry["name"]
        if name not in expected or name in shaders or any(
            entry.get(key) != value for key, value in expected[name].items()
        ):
            raise ValueError(f"{name}: unexpected, duplicate or mismatched FSR shader variant")
        digest = entry.get("sha256")
        if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise ValueError(f"{name}: invalid SHA-256")
        filename = f"{name}-{digest}.spv"
        if entry.get("file") != filename:
            raise ValueError(f"{name}: unexpected content-addressed module name")
        shader_path = (manifest_path.parent / filename).resolve(strict=True)
        if shader_path.parent != manifest_path.parent:
            raise ValueError(f"{name}: module path is outside the bundle")
        blob = shader_path.read_bytes()
        if hashlib.sha256(blob).hexdigest() != digest:
            raise ValueError(f"{name}: SHA-256 mismatch")
        info = inspect_portable_spirv(blob)
        if (info.entry_point != "CS" or entry.get("entry_point") != info.entry_point or
                entry.get("workgroup_size") != list(info.workgroup_size) or
                entry.get("descriptors") != [asdict(item) for item in info.descriptors]):
            raise ValueError(f"{name}: SPIR-V reflection does not match the manifest")
        shaders[name] = (blob, info.descriptors)

    # Use the canonical order regardless of the order in the input manifest.
    return {name: shaders[name] for name in expected}


def emit_shader(lines, name, blob, descriptors):
    grouped = {kind: [] for kind in BINDINGS}
    for descriptor in descriptors:
        kind = descriptor.kind
        if kind not in BINDINGS:
            raise ValueError(f"{name}: descriptor type {kind} is not part of the portable FSR host contract")
        _, _, low, high = BINDINGS[kind]
        if (descriptor.set != 0 or descriptor.count != 1 or not low <= descriptor.binding < high or
                not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]{0,62}", descriptor.name)):
            raise ValueError(f"{name}: incompatible Vulkan descriptor {descriptor.name}")
        grouped[kind].append(descriptor)
    # The backend adds both immutable sampler bindings to its 64-entry layout.
    if (len(descriptors) - len(grouped["sampler"]) + 2 > 64 or len(grouped["uniform_buffer"]) > 2 or
            any(len(grouped[kind]) >= 64 for kind in ("sampled_image", "storage_image"))):
        raise ValueError(f"{name}: shader exceeds the stock AMD Vulkan pipeline binding limits")

    words = [f"0x{word[0]:08x}u" for word in struct.iter_unpack("<I", blob)]
    lines.append(f"constexpr uint32_t {name}_words[] = {{")
    for start in range(0, len(words), 8):
        lines.append("    " + ", ".join(words[start:start + 8]) + ",")
    lines.append("};")

    counts = []
    fields = []
    for kind, members in grouped.items():
        if not members:
            continue
        count, tag, _, _ = BINDINGS[kind]
        symbol = f"{name}_{kind}"
        names = ", ".join(f'"{descriptor.name}"' for descriptor in members)
        slots = ", ".join(str(descriptor.binding) for descriptor in members)
        lengths = ", ".join(str(descriptor.count) for descriptor in members)
        spaces = ", ".join(str(descriptor.set) for descriptor in members)
        lines.extend((
            f"const char* {symbol}_names[] = {{{names}}};",
            f"constexpr uint32_t {symbol}_slots[] = {{{slots}}};",
            f"constexpr uint32_t {symbol}_counts[] = {{{lengths}}};",
            f"constexpr uint32_t {symbol}_spaces[] = {{{spaces}}};",
        ))
        counts.append(f"    .{count} = {len(members)},")
        fields.extend((
            f"    .bound{tag}Names = {symbol}_names,",
            f"    .bound{tag}s = {symbol}_slots,",
            f"    .bound{tag}Counts = {symbol}_counts,",
            f"    .bound{tag}Spaces = {symbol}_spaces,",
        ))

    lines.extend((
        f"const FfxShaderBlob {name}_blob{{",
        f"    .data = reinterpret_cast<const uint8_t*>({name}_words),",
        f"    .size = sizeof({name}_words),",
        '    .entryName = "CS",',
        *counts, *fields,
        "};",
        "",
    ))


def generate_source(shaders):
    lines = [
        "// Generated by tools/fsr3_embed.py. Do not edit.",
        "// Shader data from AMD FidelityFX SDK v2.4.0.",
        SHADER_LICENSE,
        "",
        '#include "upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.h"',
        '#include "upscalers/fsr3/internal/ffx_fsr3upscaler_private.h"',
        "#include <bit>",
        "",
        "namespace {",
        "static_assert(std::endian::native == std::endian::little);",
        "",
    ]
    for name, (blob, descriptors) in shaders.items():
        emit_shader(lines, name, blob, descriptors)

    lines.extend((
        "constexpr uint32_t supported_options =",
        "    FSR3UPSCALER_SHADER_PERMUTATION_LOW_RES_MOTION_VECTORS |",
        "    FSR3UPSCALER_SHADER_PERMUTATION_HDR_COLOR_INPUT |",
        "    FSR3UPSCALER_SHADER_PERMUTATION_ENABLE_SHARPENING |",
        "    FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16 |",
        "    FSR3UPSCALER_SHADER_PERMUTATION_FORCE_WAVE64 |",
        "    FSR3UPSCALER_SHADER_PERMUTATION_USE_LANCZOS_TYPE;",
        "} // namespace",
        "",
        "FfxErrorCode fsr3UpscalerGetPermutationBlobByIndex(FfxFsr3UpscalerPass pass, uint32_t options,",
        "                                                   FfxShaderBlob* blob) {",
        "    if (!blob) {",
        "        return FFX_ERROR_INVALID_POINTER;",
        "    }",
        "    *blob = {};",
        "    const bool sharpen = (options & FSR3UPSCALER_SHADER_PERMUTATION_ENABLE_SHARPENING) != 0;",
        "    if ((options & ~supported_options) || !(options & FSR3UPSCALER_SHADER_PERMUTATION_LOW_RES_MOTION_VECTORS) ||",
        "        sharpen != (pass == FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN)) {",
        "        return FFX_ERROR_INVALID_ARGUMENT;",
        "    }",
        "    // All variants use FP32, general LDS reductions and reference Lanczos.",
        "    switch (pass) {",
    ))
    for flag, name in PASS_SHADERS.items():
        lines.append(f"    case FFX_FSR3UPSCALER_PASS_{flag}:")
        if flag.startswith("ACCUMULATE"):
            lines.append("        *blob = (options & FSR3UPSCALER_SHADER_PERMUTATION_HDR_COLOR_INPUT)")
            lines.append(f"            ? {name}_hdr_blob : {name}_blob;")
        else:
            lines.append(f"        *blob = {name}_blob;")
        lines.append("        return FFX_OK;")
    lines.extend((
        "    default:",
        "        return FFX_ERROR_INVALID_ENUM;",
        "    }",
        "}",
        "",
        "FfxErrorCode fsr3UpscalerIsWave64(uint32_t, bool& is_wave64) {",
        "    is_wave64 = false;",
        "    return FFX_OK;",
        "}",
        "",
    ))
    return "\n".join(lines).encode("utf-8")


def write_source(path, contents):
    if path.exists() and path.read_bytes() == contents:
        return

    path.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".fsr3-embed-", dir=path.parent) as work:
        staged = Path(work) / path.name
        staged.write_bytes(contents)
        staged.replace(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, required=True, help="manifest.json from fsr3_compile.py")
    parser.add_argument("--output", type=Path, required=True, help="Generated C++ shader table path")
    args = parser.parse_args()
    try:
        if args.output.suffix.lower() not in (".cpp", ".cc", ".cxx"):
            raise ValueError("The generated shader table requires a C++ source filename")
        shaders = load_bundle(args.manifest.resolve(strict=True))
        write_source(args.output, generate_source(shaders))
    except (OSError, ValueError) as error:
        print(f"fsr3_embed: {error}", file=sys.stderr)
        return 1
    print(f"PASS: embedded {len(shaders)} verified FSR shader variants in {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
