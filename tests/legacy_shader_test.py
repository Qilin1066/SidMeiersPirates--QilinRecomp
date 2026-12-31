"""Check the offline D3D9 translator with authored bytecode and texture states."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile


def register(kind, index=0, *, source=False, mask=0xF, swizzle=0xE4):
    field = swizzle if source else mask
    return 0x80000000 | ((kind & 7) << 28) | ((kind & 0x18) << 8) | (field << 16) | index


def instruction(opcode, *args):
    return (opcode | (len(args) << 24), *args)


def binary(path, words):
    path.write_bytes(struct.pack(f"<{len(words)}I", *words))


def spirv(path):
    words = [word for word, in struct.iter_unpack("<I", path.read_bytes())]
    assert words[0] == 0x07230203 and words[1] <= 0x00010600
    result = []
    offset = 5
    while offset < len(words):
        count, opcode = words[offset] >> 16, words[offset] & 0xFFFF
        assert count > 0 and offset + count <= len(words)
        result.append((opcode, words[offset + 1:offset + count]))
        offset += count
    return result


def run(tool, *args, succeeds=True):
    result = subprocess.run([tool, *args], capture_output=True, text=True, timeout=30)
    assert (result.returncode == 0) == succeeds, (result.stdout, result.stderr)
    if not succeeds:
        assert result.stderr.strip(), args
    return result


def check_stage(instructions, model):
    assert [operands[0] for opcode, operands in instructions if opcode == 15] == [model]


def check_depth_output(tool, root):
    shader = root / "depth-output.bin"
    output = shader.with_suffix(".spv")
    depth = register(9)
    color = register(8)
    scalar = register(2, source=True, swizzle=0x55)
    vector = register(2, source=True)
    mov_depth = instruction(1, depth, scalar)
    mov_color = instruction(1, color, vector)
    for model, writes in ((2, mov_depth), (3, mov_depth + instruction(2, depth, scalar, scalar))):
        binary(shader, (0xFFFF0000 | (model << 8), *writes, *mov_color, 0xFFFF))
        run(tool, "d3d", shader, output)
        module = spirv(output)
        check_stage(module, 4)
        assert any(opcode == 16 and args[1] == 12 for opcode, args in module), "Missing DepthReplacing mode"
        assert any(opcode == 71 and args[1:] == [11, 22] for opcode, args in module), "Missing FragDepth built-in"
        output.unlink()

    for model, writes, offset, reason in (
        (2, instruction(2, depth, scalar, scalar), 1, "single unmodified MOV"),
        (2, instruction(1, depth | (1 << 20), scalar), 1, "single unmodified MOV"),
        (2, instruction(1, depth, scalar | (1 << 24)), 1, "single unmodified MOV"),
        (2, mov_depth + mov_depth, 4, "single unmodified MOV"),
        (2, instruction(1, register(9, mask=1), scalar), 1, "default write mask"),
        (3, instruction(1, depth, vector), 1, "source replicate swizzle"),
    ):
        binary(shader, (0xFFFF0000 | (model << 8), *writes, *mov_color, 0xFFFF))
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert f"D3D9 DWORD {offset}:" in result.stderr and reason in result.stderr, result.stderr
        assert not output.exists()


def check_sign(tool, root):
    shader = root / "sign.bin"
    output = shader.with_suffix(".spv")
    r0 = register(0)
    scratch = register(0, 2, source=True)
    input_value = register(1, source=True, swizzle=0x1B) | (1 << 24)
    sign = instruction(34, r0, input_value, register(0, source=True), scratch)
    for model in (2, 3):
        declaration = instruction(31, 0x80000000, register(1))
        if model == 3:
            declaration += instruction(31, 0x80000000, register(6))
        mov_position = instruction(1, register(4 if model == 2 else 6), register(0, source=True))
        binary(shader, (0xFFFE0000 | (model << 8), *declaration, *sign, *mov_position, 0xFFFF))
        run(tool, "d3d", shader, output)
        module = spirv(output)
        check_stage(module, 0)
        assert any(opcode == 12 and args[3] == 6 for opcode, args in module), "Missing GLSL.std.450 FSign"
        output.unlink()

    for version, operation, reason in (
        (0xFFFE0101, (34, *sign[1:]), "vertex shader model 2 or 3"),
        (0xFFFF0300, sign, "vertex shader model 2 or 3"),
        (0xFFFE0300, instruction(34, r0, input_value), "incorrect instruction length"),
        (0xFFFE0200, instruction(34, r0, input_value, scratch, scratch), "temporary registers for scratch"),
        (0xFFFE0200, instruction(34, r0, input_value, register(2, source=True), scratch), "temporary registers for scratch"),
        (0xFFFE0300, instruction(34, r0, input_value, register(0, source=True, swizzle=0x55), scratch),
         "temporary registers for scratch"),
    ):
        binary(shader, (version, *operation, 0xFFFF))
        bad = run(tool, "d3d", shader, output, succeeds=False)
        assert "D3D9 DWORD 1:" in bad.stderr and reason in bad.stderr, bad.stderr
        assert not output.exists()


def locations(instructions, storage_class):
    variables = {args[1] for opcode, args in instructions if opcode == 59 and args[2] == storage_class}
    return {args[2] for opcode, args in instructions if opcode == 71 and args[1] == 30 and args[0] in variables}


def check_sample_w(instructions, sample):
    vector, = [args[2] for opcode, args in instructions
               if opcode == 79 and args[1] == sample[3] and args[4:] == [0, 1]]
    loads = {args[1]: args[2] for opcode, args in instructions if opcode == 61}
    lane_constants = {args[1] for opcode, args in instructions if opcode == 43 and args[2] == 3}
    assert any(opcode == 65 and args[1] == loads[sample[5]] and args[2] == loads[vector]
               and args[3] in lane_constants for opcode, args in instructions), "Sampling must use the coordinate's .w"


def check_legacy_dependent_sampling(tool, root, texreg_opcode, channels, profiles):
    shader = root / f"legacy-texreg-{texreg_opcode}.bin"
    output = shader.with_suffix(".spv")
    t0 = register(3)
    t1 = register(3, 1)
    src0 = register(3, source=True)
    src1 = register(3, 1, source=True)
    texreg = (texreg_opcode, t1, src0)
    mov = (1, register(0), src1)
    for model, initializer in profiles:
        binary(shader, (0xFFFF0100 | model, initializer, t0, *texreg, *mov, 0xFFFF))
        run(tool, "d3d", shader, output)
        module = spirv(output)
        check_stage(module, 4)
        assert locations(module, 1) == {2}, "Dependent sample should not interpolate destination coordinates"
        loads = {args[1]: args[2] for opcode, args in module if opcode == 61}
        bindings = {args[0]: args[2] for opcode, args in module if opcode == 71 and args[1] == 33}
        samples = [args for opcode, args in module if opcode == 87]
        assert [bindings[loads[sample[2]]] for sample in samples] == ([0, 1] if initializer == 66 else [1])
        coordinates, = [args for opcode, args in module if opcode == 79 and args[1] == samples[-1][3]]
        assert coordinates[2] == coordinates[3] and coordinates[4:] == channels, "Incorrect dependent coordinates"
        if initializer == 66:
            assert any(opcode == 62 and args == [loads[coordinates[2]], samples[0][1]] for opcode, args in module), (
                "Dependent sample did not consume the first sample result"
            )
        output.unlink()

    invalid = [
        (0xFFFF0102, (*texreg, *mov), 1, "earlier initialized"),
        (0xFFFF0103, (66, t1, texreg_opcode, t0, src1, *mov), 3, "earlier initialized"),
        (0xFFFF0102, (66, t0, texreg_opcode, t1, register(3, source=True, swizzle=0xff), *mov), 3, "unmodified"),
        (0xFFFF0103, (66, t0, texreg_opcode, t1, src0 | (4 << 24), *mov), 3, "unmodified"),
        (0xFFFF0103, (66, t0, texreg_opcode, register(3, 1, mask=3), src0, *mov), 3, "unmodified t0"),
        (0xFFFF0200, instruction(texreg_opcode, t1, src0), 1, "legacy texture instruction"),
    ]
    if texreg_opcode == 70:
        invalid.append((0xFFFF0101, (66, t0, *texreg, *mov), 3, "requires pixel shader model 1.2 or 1.3"))
    for model, code, offset, reason in invalid:
        binary(shader, (model, *code, 0xFFFF))
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert f"D3D9 DWORD {offset}:" in result.stderr and reason in result.stderr, result.stderr
        assert not output.exists()


def check_legacy_texture_dot(tool, root, dot_opcode, sample_dot):
    shader = root / f"legacy-texdp3-{dot_opcode}.bin"
    output = shader.with_suffix(".spv")
    t0 = register(3)
    t1 = register(3, 1)
    src0 = register(3, source=True)
    tail = (1, register(0), register(3, 1, source=True), 0xFFFF)
    for model, initializer, source in ((2, 66, src0), (3, 64, src0), (3, 66, src0 | (4 << 24))):
        binary(shader, (0xFFFF0100 | model, initializer, t0, dot_opcode, t1, source, *tail))
        run(tool, "d3d", shader, output)
        module = spirv(output)
        check_stage(module, 4)
        assert locations(module, 1) == {2, 3}, "TEXDP3 did not read both coordinates"
        samples = [args for opcode, args in module if opcode == 87]
        assert len(samples) == (initializer == 66) + sample_dot, "Incorrect legacy dot texture count"
        dot, = [args[1] for opcode, args in module if opcode == 148]
        if sample_dot:
            loads = {args[1]: args[2] for opcode, args in module if opcode == 61}
            bindings = {args[0]: args[2] for opcode, args in module if opcode == 71 and args[1] == 33}
            zeroes = {args[1] for opcode, args in module if opcode == 43 and args[2:] == [0]}
            sample = samples[-1]
            assert bindings[loads[sample[2]]] == 1, "TEXDP3TEX did not sample the destination stage"
            assert any(opcode == 80 and len(args) == 4 and args[1:3] == [sample[3], dot] and args[3] in zeroes
                       for opcode, args in module), "TEXDP3TEX did not use (dot,0) coordinates"
        else:
            assert any(opcode == 80 and args[2:] == [dot] * 4 for opcode, args in module), "TEXDP3 did not replicate the dot"
        output.unlink()

    for model, code, offset, reason in (
        (0xFFFF0101, (64, t0, dot_opcode, t1, src0), 3, "requires pixel shader model 1.2 or 1.3"),
        (0xFFFF0102, (dot_opcode, t1, src0), 1, "earlier initialized"),
        (0xFFFF0103, (64, t1, dot_opcode, t0, register(3, 1, source=True)), 3, "earlier initialized"),
        (0xFFFF0103, (64, t0, dot_opcode, t1, src0 | (2 << 24)), 3, "unmodified or _bx2"),
        (0xFFFF0103, (64, t0, dot_opcode, t1, register(3, source=True, swizzle=0xff)), 3, "unswizzled"),
        (0xFFFF0200, instruction(dot_opcode, t1, src0), 1, "legacy texture instruction"),
    ):
        binary(shader, (model, *code, *tail))
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert f"D3D9 DWORD {offset}:" in result.stderr and reason in result.stderr, result.stderr
        assert not output.exists()


def check_legacy_texture_matrix(tool, root):
    shader = root / "legacy-texm3x2.bin"
    output = shader.with_suffix(".spv")
    t0, t1, t2, t3 = (register(3, stage) for stage in range(4))
    src0, src1, src2 = (register(3, stage, source=True) for stage in range(3))
    tail = (1, register(0), src2, 0xFFFF)
    pad = (71, t1, src0)
    sample = (72, t2, src0)
    for minor, initializer, second_source in ((1, 66, src0), (2, 64, src0), (3, 66, src0 | (4 << 24))):
        binary(shader, (0xFFFF0100 | minor, initializer, t0, *pad, 72, t2, second_source, *tail))
        run(tool, "d3d", shader, output)
        module = spirv(output)
        check_stage(module, 4)
        assert locations(module, 1) == {2, 3, 4}
        samples = [args for opcode, args in module if opcode == 87]
        assert len(samples) == (2 if initializer == 66 else 1), "Matrix padding consumed a sampler"
        loads = {args[1]: args[2] for opcode, args in module if opcode == 61}
        bindings = {args[0]: args[2] for opcode, args in module if opcode == 71 and args[1] == 33}
        assert bindings[loads[samples[-1][2]]] == 2
        dots = [args[1] for opcode, args in module if opcode == 148]
        assert len(dots) == 2
        coordinates, = [args[2:] for opcode, args in module if opcode == 80 and args[1] == samples[-1][3]]
        assert all(component == dot or loads.get(component) in
                   {args[0] for opcode, args in module if opcode == 62 and args[1] == dot}
                   for component, dot in zip(coordinates, dots, strict=True)), "Matrix row order changed"
        output.unlink()

    for code, offset, reason in (
        ((66, t0, *sample, *tail), 3, "preceding TEXM3X2PAD"),
        ((66, t0, *pad, 0xFFFF), 6, "incomplete TEXM3X2PAD"),
        ((66, t0, *pad, 0, *sample, *tail), 6, "must be followed"),
        ((66, t0, *pad, 72, t3, src0, *tail), 6, "adjacent destination"),
        ((66, t0, 66, t1, 71, t2, src0, 72, t3, src1, *tail), 8, "matching source"),
        ((66, t0, 71, t1, src0 | (2 << 24), *sample, *tail), 3, "unmodified or _bx2"),
        ((66, t0, *pad, *sample, 1, register(0), src1, 0xFFFF), 9, "undeclared register"),
    ):
        binary(shader, (0xFFFF0103, *code))
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert f"D3D9 DWORD {offset}:" in result.stderr and reason in result.stderr, result.stderr
        assert not output.exists()


def check_legacy_texture_matrix_depth(tool, root):
    shader = root / "legacy-texm3x2depth.bin"
    output = shader.with_suffix(".spv")
    t0, t1, t2, t3 = (register(3, stage) for stage in range(4))
    src0, src1, src2 = (register(3, stage, source=True) for stage in range(3))
    head = (64, t0)
    pad = (71, t1, src0)
    depth = (84, t2, src0)
    tail = (1, register(0), src0, 0xFFFF)
    for source in (src0, src0 | (4 << 24)):
        binary(shader, (0xFFFF0103, *head, *pad, 84, t2, source, *tail))
        run(tool, "d3d", shader, output)
        module = spirv(output)
        check_stage(module, 4)
        assert locations(module, 1) == {2, 3, 4}
        assert any(opcode == 16 and args[1] == 12 for opcode, args in module), "Missing DepthReplacing mode"
        assert any(opcode == 71 and args[1:] == [11, 22] for opcode, args in module), "Missing FragDepth built-in"
        assert sum(opcode == 148 for opcode, _ in module) == 2, "Missing matrix row dot product"
        assert sum(opcode == 136 for opcode, _ in module) == 1, "Missing depth quotient"
        assert all(opcode != 87 for opcode, _ in module), "Matrix depth consumed a sampler"
        output.unlink()

    for minor, code, offset, reason in (
        (2, (*head, *pad, *depth, *tail), 6, "requires pixel shader model 1.3"),
        (3, (*head, *depth, *tail), 3, "preceding TEXM3X2PAD"),
        (3, (*head, *pad, 84, t3, src0, *tail), 6, "adjacent destination"),
        (3, (*head, *pad, 84, t2, src0 | (2 << 24), *tail), 6, "unmodified or _bx2"),
        (3, (*head, *pad, *depth, 1, register(0), src2, 0xFFFF), 9, "undeclared register"),
        (3, (*head, 64, t1, 71, t2, src0, 84, t3, src1, *tail), 8, "matching source"),
        (3, (*head, *pad, *depth, 65, t2, *tail), 9, "repeated texture instruction"),
        (3, (*head, 65, t2, *pad, *depth, *tail), 8, "repeated texture instruction"),
    ):
        binary(shader, (0xFFFF0100 | minor, *code))
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert f"D3D9 DWORD {offset}:" in result.stderr and reason in result.stderr, result.stderr
        assert not output.exists()


def check_legacy_texture_matrix_3x3(tool, root):
    shader = root / "legacy-texm3x3.bin"
    output = shader.with_suffix(".spv")
    t0, t1, t2, t3 = (register(3, stage) for stage in range(4))
    src0, src1, _, src3 = (register(3, stage, source=True) for stage in range(4))
    head = (64, t0)
    first = (73, t1, src0)
    second = (73, t2, src0)
    matrix = (86, t3, src0)
    tail = (1, register(0), src3, 0xFFFF)
    for minor, last_source in ((2, src0), (3, src0 | (4 << 24))):
        binary(shader, (0xFFFF0100 | minor, *head, *first, *second, 86, t3, last_source, *tail))
        run(tool, "d3d", shader, output)
        module = spirv(output)
        check_stage(module, 4)
        assert locations(module, 1) == {2, 3, 4, 5}
        assert sum(opcode == 148 for opcode, _ in module) == 3, "Missing 3×3 matrix row dot product"
        assert all(opcode != 87 for opcode, _ in module), "TEXM3X3 consumed a sampler"
        output.unlink()

    for minor, code, offset, reason in (
        (1, (*head, *first, *second, *matrix, *tail), 9, "requires pixel shader model 1.2 or 1.3"),
        (3, (*head, *matrix, *tail), 3, "requires two preceding TEXM3X3PAD"),
        (3, (*head, *first, *matrix, *tail), 6, "requires two consecutive TEXM3X3PAD"),
        (3, (*head, *first, 0, *second, *matrix, *tail), 6, "requires two consecutive TEXM3X3PAD"),
        (3, (*head, *first, 73, t3, src0, *matrix, *tail), 6, "adjacent destination"),
        (3, (*head, *first, *second, 0xFFFF), 9, "incomplete TEXM3X3PAD"),
        (3, (*head, 73, t1, src0 | (2 << 24), *second, *matrix, *tail), 3, "unmodified or _bx2"),
        (3, (*head, *first, *second, *matrix, 1, register(0), src1, 0xFFFF), 12, "undeclared register"),
    ):
        binary(shader, (0xFFFF0100 | minor, *code))
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert f"D3D9 DWORD {offset}:" in result.stderr and reason in result.stderr, result.stderr
        assert not output.exists()


def check_texture_controls(tool, root):
    shader = root / "texture-control.bin"
    output = shader.with_suffix(".spv")
    project = 0x10000
    bias = 0x20000
    sampler_declaration = instruction(31, 0x90000000, register(10, 1))
    sampler = register(10, 1, source=True)
    destination = register(0)
    move_color = instruction(1, register(8), register(0, source=True))
    for version, declaration, coordinate in (
        (0xFFFF0200, instruction(31, 0x80000000, register(3, 2)), register(3, 2, source=True)),
        (0xFFFF0300, instruction(31, 0x80020005, register(1, 3)), register(1, 3, source=True)),
    ):
        for control, sample_opcode in ((project, 91), (bias, 87)):
            binary(shader, (version, *declaration, *sampler_declaration,
                            *instruction(66 | control, destination, coordinate, sampler), *move_color, 0xFFFF))
            run(tool, "d3d", shader, output)
            instructions = spirv(output)
            check_stage(instructions, 4)
            sample, = [args for opcode, args in instructions if opcode == sample_opcode]
            if control == project:
                coordinates = sample[3]
                assert any(opcode == 79 and args[1] == coordinates and args[4:] == [0, 1, 3]
                           for opcode, args in instructions), "Projection must use .xyw"
            else:
                assert sample[4] == 1, "Expected the SPIR-V Bias image operand"
                check_sample_w(instructions, sample)
            output.unlink()

    sm2_coordinate = register(3, 2, source=True)
    for words, message in (
        ((0xFFFF0200, *instruction(66 | project | bias, destination, sm2_coordinate, sampler), 0xFFFF),
         "opcode control"),
        ((0xFFFF0200, *instruction(1 | project, destination, sm2_coordinate), 0xFFFF), "opcode control"),
        ((0xFFFE0300, *instruction(66 | bias, destination, register(0, source=True), sampler), 0xFFFF),
         "opcode control"),
        ((0xFFFF0103, 66 | project, register(3), 0xFFFF), "opcode control"),
        ((0xFFFF0200, *instruction(66 | bias, register(0, mask=1), sm2_coordinate, sampler),
          0xFFFF), "full temporary destination"),
        ((0xFFFF0200, *instruction(66 | project, destination, register(3, 2, source=True, swizzle=0), sampler),
          0xFFFF), "unmodified t# or r# coordinates"),
    ):
        binary(shader, words)
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and message in result.stderr, result.stderr
        assert not output.exists()


def check_explicit_sampling(tool, root):
    shader = root / "explicit-sampling.bin"
    output = shader.with_suffix(".spv")
    destination = register(0)
    coordinate = register(1, source=True)
    sampler = register(10, 1, source=True)
    sampler_declaration = instruction(31, 0x90000000, register(10, 1))
    move_color = instruction(1, register(8), register(0, source=True))
    binary(shader, (
        0xFFFF0300,
        *instruction(31, 0x80000005, register(1)),  # TEXCOORD0 v0
        *instruction(31, 0x80010005, register(1, 1)),  # TEXCOORD1 v1
        *instruction(31, 0x80020005, register(1, 2)),  # TEXCOORD2 v2
        *sampler_declaration,
        *instruction(93, destination, coordinate, register(10, 1, source=True, swizzle=0x1B),
                     register(1, 1, source=True, swizzle=0xC6),
                     register(1, 2, source=True, swizzle=0x93)),  # Gradient swizzles start with .zy and .wx.
        *move_color, 0xFFFF,
    ))
    run(tool, "d3d", shader, output)
    instructions = spirv(output)
    check_stage(instructions, 4)
    sample, = [args for opcode, args in instructions if opcode == 88]
    assert len(sample) == 7 and sample[4] == 4, "Expected two explicit gradients"
    swizzles = {args[1]: args[4:] for opcode, args in instructions if opcode == 79}
    assert swizzles[sample[3]] == [0, 1]
    assert swizzles[sample[5]] == [2, 1] and swizzles[sample[6]] == [3, 0]
    assert any(opcode == 79 and args[2] == sample[1] and args[4:] == [3, 2, 1, 0]
               for opcode, args in instructions), "Sampler swizzle must apply to the sampled color"
    output.unlink()

    for version, stage, declarations, stores, sampler_binding in (
        (0xFFFF0300, 4, (), move_color, 1),
        (0xFFFE0300, 0, (
            *instruction(31, 0x80000000, register(6)),  # POSITION0 o0
            *instruction(31, 0x8000000A, register(6, 1)),  # COLOR0 o1
        ), (*instruction(1, register(6), coordinate),
            *instruction(1, register(6, 1), register(0, source=True))), 17),
    ):
        binary(shader, (version, *instruction(31, 0x80000005, register(1)), *declarations, *sampler_declaration,
                        *instruction(95, destination, coordinate, sampler), *stores, 0xFFFF))
        run(tool, "d3d", shader, output)
        instructions = spirv(output)
        check_stage(instructions, stage)
        sample, = [args for opcode, args in instructions if opcode == 88]
        assert len(sample) == 6 and sample[4] == 2, "Expected a single explicit LOD operand"
        check_sample_w(instructions, sample)
        assert any(opcode == 71 and args[1:] == [33, sampler_binding] for opcode, args in instructions)
        output.unlink()

    gradient = instruction(93, destination, coordinate, sampler, coordinate, coordinate)
    for words, message in (
        ((0xFFFF0200, *gradient, 0xFFFF), "requires pixel shader model 3"),
        ((0xFFFE0300, *gradient, 0xFFFF), "requires pixel shader model 3"),
        ((0xFFFF0300, *gradient[:-1]), "truncated instruction"),
        ((0xFFFF0300, *gradient, 0xFFFF), "requires a declared 2D sampler"),
        ((0xFFFF0200, *instruction(95, destination, coordinate, sampler), 0xFFFF), "stage or model"),
        ((0xFFFF0300, *instruction(93 | 0x10000, *gradient[1:]), 0xFFFF), "opcode control"),
    ):
        binary(shader, words)
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and message in result.stderr, result.stderr
        assert not output.exists()


def check_dp2add(tool, root):
    vertex = root / "packed-vs30.bin"
    vertex_spv = vertex.with_suffix(".spv")
    binary(vertex, (
        0xFFFE0300,
        *instruction(31, 0x80000000, register(1)),  # POSITION0 v0
        *instruction(31, 0x80020005, register(1, 1)),  # TEXCOORD2 v1
        *instruction(31, 0x80000000, register(6)),  # POSITION0 o0
        *instruction(31, 0x80020005, register(6, 1, mask=3)),  # TEXCOORD2 o1.xy
        *instruction(31, 0x8000000A, register(6, 1, mask=12)),  # COLOR0 o1.zw
        *instruction(1, register(6), register(1, source=True)),
        *instruction(1, register(6, 1), register(1, 1, source=True)),
        0xFFFF,
    ))
    run(tool, "d3d", vertex, vertex_spv)
    vertex_instructions = spirv(vertex_spv)
    check_stage(vertex_instructions, 0)
    vertex_outputs = locations(vertex_instructions, 3)  # Output storage class
    assert vertex_outputs == {0, 4}

    pixel = root / "dp2add.bin"
    pixel_spv = pixel.with_suffix(".spv")
    for version, declarations, coordinate, bias in (
        (0xFFFF0200, instruction(31, 0x80000000, register(3, 2)),
         register(3, 2, source=True), register(2, source=True, swizzle=0xAA)),  # c0.z
        (0xFFFF0300, (
            *instruction(31, 0x80020005, register(1, 3, mask=3)),  # TEXCOORD2 v3.xy
            *instruction(31, 0x8000000A, register(1, 3, mask=12)),  # COLOR0 v3.zw
        ), register(1, 3, source=True), register(1, 3, source=True, swizzle=0xAA)),  # v3.z
    ):
        binary(pixel, (version, *declarations,
                       *instruction(90, register(0), coordinate, register(2, source=True), bias),
                       *instruction(1, register(8), register(0, source=True)), 0xFFFF))
        run(tool, "d3d", pixel, pixel_spv)
        instructions = spirv(pixel_spv)
        check_stage(instructions, 4)
        assert locations(instructions, 1) == (vertex_outputs if version == 0xFFFF0300 else {4})
        dot, = [args[1] for opcode, args in instructions if opcode == 148]
        scalar_sum, = [args[1] for opcode, args in instructions if opcode == 129 and dot in args[2:]]
        assert any(opcode == 80 and args[2:] == [scalar_sum] * 4 for opcode, args in instructions)

    operands = (register(0), register(2, source=True), register(2, source=True))
    invalid = root / "invalid-dp2add.bin"
    output = invalid.with_suffix(".spv")
    for words, diagnostic in (
        ((0xFFFF0200, *instruction(90, *operands, register(2, source=True)), 0xFFFF), "replicate swizzle"),
        ((0xFFFE0300, *instruction(90, *operands, register(2, source=True, swizzle=0)), 0xFFFF), "pixel shader"),
        ((0xFFFF0103, 90, *operands, register(2, source=True, swizzle=0), 0xFFFF), "pixel shader"),
    ):
        binary(invalid, words)
        result = run(tool, "d3d", invalid, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and diagnostic in result.stderr, result.stderr
        assert not output.exists()


def check_vector_math(tool, root):
    shader = root / "vector-math.bin"
    output = shader.with_suffix(".spv")
    crs, nrm = 33, 36
    v0 = register(1, source=True)
    c0 = register(2, source=True)
    r0 = register(0, source=True)
    cross = instruction(crs, register(0, mask=7), v0, c0)
    normalize = instruction(nrm, register(0, 1), r0)
    for version, stage, declarations, destination in (
        (0xFFFE0200, 0, instruction(31, 0x80000000, register(1)), register(4)),
        (0xFFFE0300, 0, (*instruction(31, 0x80000000, register(1)),
                         *instruction(31, 0x80000000, register(6))), register(6)),
        (0xFFFF0200, 4, instruction(31, 0x80000000, register(1)), register(8)),
        (0xFFFF0300, 4, instruction(31, 0x8000000A, register(1)), register(8)),
    ):
        binary(shader, (version, *declarations, *instruction(1, register(0, mask=8), c0), *cross, *normalize,
                        *instruction(1, destination, register(0, 1, source=True)), 0xFFFF))
        run(tool, "d3d", shader, output)
        instructions = spirv(output)
        check_stage(instructions, stage)
        ext_ops = {args[3] for opcode, args in instructions if opcode == 12}  # GLSL.std.450
        assert {32, 68} <= ext_ops, "Expected InverseSqrt and Cross"
        assert any(opcode == 148 for opcode, _ in instructions), "Expected a squared vector length"
        assert any(opcode == 43 and args[2] == 0x7F7FFFFF for opcode, args in instructions), "Expected FLT_MAX"
        assert any(opcode == 142 for opcode, _ in instructions), "Normalization must scale all four lanes"
        output.unlink()

    for words, error in (
        ((0xFFFE0101, crs, *cross[1:], 0xFFFF), "shader model 2 or 3"),
        ((0xFFFF0103, nrm, *normalize[1:], 0xFFFF), "shader model 2 or 3"),
        ((0xFFFF0300, *instruction(crs, register(0), v0, c0), 0xFFFF), "XYZ write mask"),
        ((0xFFFF0300, *instruction(crs, register(0, mask=7), register(1, source=True, swizzle=0), c0), 0xFFFF),
         "identity source swizzles"),
        ((0xFFFF0300, *instruction(crs, register(0, mask=7), v0, r0), 0xFFFF), "distinct from its sources"),
        ((0xFFFE0300, *instruction(nrm, register(0), r0), 0xFFFF), "distinct from its sources"),
        ((0xFFFF0300, *instruction(nrm, register(8), c0), 0xFFFF), "temporary destination"),
    ):
        binary(shader, words)
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and error in result.stderr, result.stderr
        assert not output.exists()


def check_exp_log(tool, root):
    source = root / "exp-log.bin"
    output = source.with_suffix(".spv")
    for version, stage, destination in (
        (0xFFFE0101, 0, register(4)), (0xFFFE0200, 0, register(4)), (0xFFFE0300, 0, register(6)),
        (0xFFFF0200, 4, register(8)), (0xFFFF0300, 4, register(8)),
    ):
        words = [version]
        if version == 0xFFFE0300:
            words.extend(instruction(31, 0x80000000, destination))  # POSITION0 o0.
        for opcode, args in (
            (14, (register(0), register(2, source=True, swizzle=0x55))),  # EXP r0, c0.y.
            (15, (register(0, 1), register(0, source=True, swizzle=0xAA))),  # LOG r1, r0.z.
            (1, (destination, register(0, 1, source=True))),
        ):
            words.extend((opcode, *args) if version == 0xFFFE0101 else instruction(opcode, *args))
        binary(source, (*words, 0xFFFF))
        run(tool, "d3d", source, output)
        instructions = spirv(output)
        check_stage(instructions, stage)
        ext_ops = {args[3]: args[1] for opcode, args in instructions if opcode == 12}
        assert {4, 29, 30} <= ext_ops.keys(), "Expected FAbs, Exp2 and Log2"
        assert any(opcode == 80 and args[2:] == [ext_ops[29]] * 4 for opcode, args in instructions)
        assert any(opcode == 43 and args[2] == 0xFF7FFFFF for opcode, args in instructions), "Expected -FLT_MAX"
        output.unlink()

    for words, diagnostic in (
        ((0xFFFF0103, 14, register(0), register(2, source=True, swizzle=0), 0xFFFF), "pixel shader model 2 or 3"),
        ((0xFFFF0200, *instruction(14, register(0), register(2, source=True)), 0xFFFF), "replicate swizzle"),
        ((0xFFFE0300, *instruction(15, register(0), register(2, source=True)), 0xFFFF), "replicate swizzle"),
    ):
        binary(source, words)
        result = run(tool, "d3d", source, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and diagnostic in result.stderr, result.stderr
        assert not output.exists()


def check_distance_lighting(tool, root):
    source = root / "distance-lighting.bin"
    output = source.with_suffix(".spv")
    lit, dst = 16, 17
    distance = (register(0), register(2, source=True), register(0, 2, source=True))
    lighting = (register(0, 1), register(0, source=True))
    for version in (0xFFFE0101, 0xFFFE0200, 0xFFFE0300):
        words = [version]
        position = register(6) if version == 0xFFFE0300 else register(4)
        if version == 0xFFFE0300:
            words.extend(instruction(31, 0x80000000, position))  # POSITION0 o0.
        for opcode, args in (
            (1, (register(0, 2), register(2, 1, source=True))),
            (dst, distance), (lit, lighting), (1, (position, register(0, 1, source=True))),
        ):
            words.extend((opcode, *args) if version == 0xFFFE0101 else instruction(opcode, *args))
        binary(source, (*words, 0xFFFF))
        run(tool, "d3d", source, output)
        instructions = spirv(output)
        check_stage(instructions, 0)
        products = {args[1] for opcode, args in instructions if opcode == 133}  # OpFMul
        assert any(opcode == 80 and args[3] in products for opcode, args in instructions), "DST must put the product in y"
        ext_ops = {args[3] for opcode, args in instructions if opcode == 12}  # GLSL.std.450
        assert {26, 43} <= ext_ops, "LIT must use Pow and clamp its exponent"
        constants = {args[2] for opcode, args in instructions if opcode == 43}
        assert {0x42FFFE00, 0xC2FFFE00} <= constants, "Expected the signed 8.8 exponent limits"
        output.unlink()

    for words in (
        (0xFFFF0200, *instruction(dst, *distance), 0xFFFF),
        (0xFFFF0300, *instruction(lit, *lighting), 0xFFFF),
        (0xFFFF0103, lit, *lighting, 0xFFFF),
    ):
        binary(source, words)
        result = run(tool, "d3d", source, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and "vertex shader" in result.stderr, result.stderr
        assert not output.exists()


def check_derivatives(tool, root):
    source = root / "derivatives.bin"
    output = source.with_suffix(".spv")
    dx, dy = 91, 92
    coordinate = register(1, source=True)
    binary(source, (
        0xFFFF0300, *instruction(31, 0x80000005, register(1)),
        *instruction(dx, register(0, mask=3), register(1, source=True, swizzle=0x1B)),  # DSX r0.xy, v0.wzyx.
        *instruction(dy, register(0, mask=12), coordinate | 0x01000000),  # DSY r0.zw, -v0.
        *instruction(1, register(8), register(0, source=True)), 0xFFFF,
    ))
    run(tool, "d3d", source, output)
    instructions = spirv(output)
    check_stage(instructions, 4)
    derivative_x, = [args for opcode, args in instructions if opcode == 207]
    derivative_y, = [args for opcode, args in instructions if opcode == 208]
    assert any(opcode == 79 and args[1] == derivative_x[2] and args[4:] == [3, 2, 1, 0]
               for opcode, args in instructions), "DSX must apply the source swizzle"
    assert any(opcode == 127 and args[1] == derivative_y[2] for opcode, args in instructions), "DSY must negate its source"
    output.unlink()

    for words in (
        (0xFFFF0200, *instruction(dx, register(0), coordinate), 0xFFFF),
        (0xFFFF0200, *instruction(dy, register(0), coordinate), 0xFFFF),
        (0xFFFE0300, *instruction(dy, register(0), coordinate), 0xFFFF),
        (0xFFFF0103, dx, register(0), coordinate, 0xFFFF),
    ):
        binary(source, words)
        result = run(tool, "d3d", source, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and "require pixel shader model 3" in result.stderr, result.stderr
        assert not output.exists()


def check_power_trigonometry(tool, root):
    source = root / "power-trigonometry.bin"
    output = source.with_suffix(".spv")
    power, sincos = 32, 37
    base = register(2, source=True, swizzle=0x55) | 0x01000000
    exponent = register(0, 2, source=True, swizzle=0xAA)
    angle = register(2, source=True, swizzle=0xFF)
    raise_power = instruction(power, register(0), base, exponent)
    sine_cosine = instruction(sincos, register(0, mask=3), angle)
    for version, stage, destination in (
        (0xFFFE0200, 0, register(4)), (0xFFFE0300, 0, register(6)),
        (0xFFFF0200, 4, register(8)), (0xFFFF0300, 4, register(8)),
    ):
        shader_model_3 = (version & 0xFF00) == 0x0300
        declarations = instruction(31, 0x80000000, destination) if version == 0xFFFE0300 else ()
        binary(source, (version, *declarations, *instruction(1, register(0, 2), register(2, 1, source=True)),
                        *raise_power, *(sine_cosine if shader_model_3 else ()),
                        *instruction(1, destination, register(0, source=True)), 0xFFFF))
        run(tool, "d3d", source, output)
        instructions = spirv(output)
        check_stage(instructions, stage)
        ext_ops = {args[3]: args for opcode, args in instructions if opcode == 12}
        assert ext_ops[26][4] == ext_ops[4][1], "POW must use the magnitude of the base"
        assert any(opcode == 80 and args[2:] == [ext_ops[26][1]] * 4 for opcode, args in instructions)
        if shader_model_3:
            loads = {args[1]: args[2] for opcode, args in instructions if opcode == 61}
            sine_angle, cosine_angle = ext_ops[13][4], ext_ops[14][4]
            assert loads.get(sine_angle, sine_angle) == loads.get(cosine_angle, cosine_angle), (
                "Sine and cosine must share the selected angle"
            )
            assert any(opcode == 80 and args[2:4] == [ext_ops[14][1], ext_ops[13][1]]
                       for opcode, args in instructions), "Cosine and sine must be the first two lanes"
        output.unlink()

    for words, diagnostic in (
        ((0xFFFE0101, power, *raise_power[1:], 0xFFFF), "shader model 2 or 3"),
        ((0xFFFF0300, *instruction(power, register(0), register(2, source=True), exponent), 0xFFFF), "replicate swizzles"),
        ((0xFFFF0300, *instruction(power, register(0, 2), base, exponent), 0xFFFF), "distinct from the exponent"),
        ((0xFFFF0300, *instruction(sincos, register(0), angle), 0xFFFF), ".x, .y or .xy"),
        ((0xFFFE0300, *instruction(sincos, register(0, mask=1), register(2, source=True)), 0xFFFF), "replicate swizzle"),
    ):
        binary(source, words)
        result = run(tool, "d3d", source, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and diagnostic in result.stderr, result.stderr
        assert not output.exists()


def check_partial_exponent_logarithm(tool, root):
    source = root / "partial-exponent-logarithm.bin"
    output = source.with_suffix(".spv")
    expp, logp = 78, 79
    for version, position in ((0xFFFE0101, register(4)), (0xFFFE0200, register(4)), (0xFFFE0300, register(6))):
        words = [version]
        legacy = version == 0xFFFE0101
        if version == 0xFFFE0300:
            words.extend(instruction(31, 0x80000000, position))  # POSITION0 o0.
        for opcode, args in (
            (expp, (register(0), register(2, source=True, swizzle=0xAA))),
            (logp, (register(0, 1), register(0, source=True, swizzle=0))),
            (2, (position, register(0, source=True), register(0, 1, source=True))),
        ):
            words.extend((opcode, *args) if legacy else instruction(opcode, *args))
        binary(source, (*words, 0xFFFF))
        run(tool, "d3d", source, output)
        instructions = spirv(output)
        check_stage(instructions, 0)
        ext_ops = {args[3] for opcode, args in instructions if opcode == 12}
        constants = {args[2] for opcode, args in instructions if opcode == 43}
        assert {29, 30} <= ext_ops and 0xFF7FFFFF in constants, "Expected Exp2, Log2 and the finite zero sentinel"
        if legacy:
            assert {8, 10} <= ext_ops, "Expected Floor and Fract in VS1 EXPP"
            assert {0x7FFFFF, 0x3F800000} <= constants, "Expected VS1 LOGP significand extraction"
        else:
            assert not {8, 10} & ext_ops and 0x7FFFFF not in constants, "Expected scalar VS2/VS3 results"
        output.unlink()

    for words, diagnostic in (
        ((0xFFFF0103, expp, register(0), register(2, source=True, swizzle=0), 0xFFFF), "require a vertex shader"),
        ((0xFFFF0300, *instruction(logp, register(0), register(2, source=True, swizzle=0)), 0xFFFF),
         "require a vertex shader"),
        ((0xFFFE0200, *instruction(expp, register(0), register(2, source=True)), 0xFFFF), "replicate swizzle"),
        ((0xFFFE0101, logp, register(0), register(2, source=True), 0xFFFF), "replicate swizzle"),
    ):
        binary(source, words)
        result = run(tool, "d3d", source, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and diagnostic in result.stderr, result.stderr
        assert not output.exists()


def check_shader_model_two_sincos(tool, root):
    shader = root / "sm2-sincos.bin"
    output = shader.with_suffix(".spv")
    sincos = 37
    angle = register(2, 2, source=True, swizzle=0)
    first = register(2, source=True)
    second = register(2, 1, source=True)
    coefficients = (
        *instruction(81, register(2), 0xB5D00D01, 0xB7B60B61, 0x3B2AAAAB, 0x39888889),
        *instruction(81, register(2, 1), 0xBCAAAAAB, 0xBE000000, 0x3F800000, 0x3F000000),
    )
    for version, stage, output_register in ((0xFFFE0200, 0, register(4)), (0xFFFF0200, 4, register(8))):
        # Exercise inline DEF in VS2 and the runtime constant bank in PS2.
        binary(shader, (version, *(coefficients if stage == 0 else ()),
                        *instruction(1, register(0), register(2, 2, source=True)),
                        *instruction(sincos, register(0, mask=3), angle, first, second),
                        *instruction(1, register(0, mask=4), angle),
                        *instruction(1, output_register, register(0, source=True)), 0xFFFF))
        run(tool, "d3d", shader, output)
        instructions = spirv(output)
        check_stage(instructions, stage)
        assert sum(opcode == 12 and args[3] == 50 for opcode, args in instructions) == 3, (
            "Expected the three coefficient-driven Fma operations"
        )
        assert not any(opcode == 12 and args[3] in (13, 14) for opcode, args in instructions)
        output.unlink()

    for operands, diagnostic in (
        ((register(0, mask=1), angle, first, first), "different unmodified constant registers"),
        ((register(0, mask=1), angle, first, register(0, 1, source=True)), "different unmodified constant registers"),
        ((register(0, mask=1), angle, first, register(2, 1, source=True, swizzle=0)),
         "different unmodified constant registers"),
        ((register(0, mask=1), register(0, source=True, swizzle=0), first, second), "distinct from the angle"),
    ):
        binary(shader, (0xFFFF0200, *instruction(sincos, *operands), 0xFFFF))
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and diagnostic in result.stderr, result.stderr
        assert not output.exists()


def check_texkill(tool, root):
    shader = root / "texkill.bin"
    output = shader.with_suffix(".spv")
    kill = 65
    constant = register(2, source=True)
    legacy = tuple((version, (kill, register(3), 1, register(0), constant), (3,))
                   for version in (0xFFFF0101, 0xFFFF0102, 0xFFFF0103))
    for version, instructions, comparison_widths in (
        *legacy,
        (0xFFFF0200, (*instruction(31, 0x80000000, register(3)), *instruction(kill, register(3)),
                      *instruction(1, register(8), constant)), (4,)),
        (0xFFFF0300, (*instruction(31, 0x80000005, register(1)),
                      *instruction(1, register(0, mask=7), register(1, source=True)),
                      *instruction(kill, register(0, mask=7)), *instruction(kill, register(1, mask=8)),
                      *instruction(1, register(8), constant)), (3, 1)),
    ):
        binary(shader, (version, *instructions, 0xFFFF))
        run(tool, "d3d", shader, output)
        compiled = spirv(output)
        check_stage(compiled, 4)
        vector_widths = {args[0]: args[2] for opcode, args in compiled if opcode == 23}
        assert tuple(vector_widths.get(args[0], 1) for opcode, args in compiled if opcode == 184) == comparison_widths
        assert sum(opcode in (252, 4416) for opcode, _ in compiled) == len(comparison_widths)
        assert locations(compiled, 1) == {2}  # TEXCOORD0, including the implicit legacy declaration.
        assert not any(opcode == 87 for opcode, _ in compiled), "TEXKILL must not sample a texture"
        output.unlink()

    for words, diagnostic in (
        ((0xFFFE0300, *instruction(kill, register(0)), 0xFFFF), "requires a pixel shader"),
        ((0xFFFF0103, kill, register(0), 0xFFFF), "texture coordinate register"),
        ((0xFFFF0200, *instruction(kill, register(3, mask=1)), 0xFFFF), "full write mask"),
        ((0xFFFF0300, *instruction(kill, register(0)), 0xFFFF), "uninitialized temporary"),
        ((0xFFFF0300, *instruction(kill, register(1)), 0xFFFF), "undeclared input"),
        ((0xFFFF0300, *instruction(kill, register(2)), 0xFFFF), "temporary or input register"),
        ((0xFFFF0300, *instruction(kill, register(0, mask=0)), 0xFFFF), "nonzero mask"),
    ):
        binary(shader, words)
        result = run(tool, "d3d", shader, output, succeeds=False)
        assert "D3D9 DWORD 1:" in result.stderr and diagnostic in result.stderr, result.stderr
        assert not output.exists()


def check_sampling(tool, root):
    check_texture_controls(tool, root)
    check_legacy_dependent_sampling(tool, root, 69, [3, 0], ((1, 66), (2, 66), (3, 66), (3, 64)))
    check_legacy_dependent_sampling(tool, root, 70, [1, 2], ((2, 66), (3, 66), (2, 64), (3, 64)))
    check_legacy_texture_dot(tool, root, 85, False)
    check_legacy_texture_dot(tool, root, 83, True)
    check_legacy_texture_matrix(tool, root)
    check_legacy_texture_matrix_depth(tool, root)
    check_legacy_texture_matrix_3x3(tool, root)
    check_explicit_sampling(tool, root)


def check_math(tool, root):
    check_dp2add(tool, root)
    check_vector_math(tool, root)
    check_exp_log(tool, root)
    check_distance_lighting(tool, root)
    check_derivatives(tool, root)
    check_power_trigonometry(tool, root)
    check_partial_exponent_logarithm(tool, root)
    check_shader_model_two_sincos(tool, root)
    check_texkill(tool, root)
    check_depth_output(tool, root)
    check_sign(tool, root)


def check_pixel_position(tool, root):
    shader = root / "pixel-position.bin"
    output = root / "pixel-position.spv"
    declaration = (0x0200001F, 0x80000000, register(17, mask=3))
    xyxx = register(17, source=True, swizzle=4)
    copy = instruction(1, register(8), xyxx)
    for mask, swizzle in ((1, 0), (2, 0x55), (3, 4)):
        binary(shader, (0xFFFF0300, *declaration[:2], register(17, mask=mask),
                        *instruction(1, register(8), register(17, source=True, swizzle=swizzle)), 0xFFFF))
        run(tool, "d3d", shader, output)
        instructions = spirv(output)
        check_stage(instructions, 4)
        assert any(opcode == 71 and args[1:] == [11, 15] for opcode, args in instructions), "Missing FragCoord"
        run(tool, "validate", output)
        output.unlink()

    invalid = (
        (0xFFFF0200, *declaration, *copy),
        (0xFFFE0300, *declaration, *copy),
        (0xFFFF0300, *copy),
        (0xFFFF0300, *declaration, *declaration, *copy),
        (0xFFFF0300, *declaration[:2], register(17, mask=4), *copy),
        (0xFFFF0300, *declaration[:2], register(17, mask=1), *copy),
        (0xFFFF0300, *declaration, *instruction(1, register(8), register(17, source=True))),
    )
    for code in invalid:
        binary(shader, (*code, 0xFFFF))
        run(tool, "d3d", shader, output, succeeds=False)
        assert not output.exists()


def check(tool, root, *, full=True):
    vertex = root / "vertex.bin"
    vertex_words = (
        0xFFFE0200,
        *instruction(31, 0x80000000, register(1)),  # DCL POSITION, v0
        *instruction(31, 0x8000000A, register(1, 1)),  # DCL COLOR, v1
        *instruction(2, register(4), register(1, source=True), register(2, 3, source=True)),  # ADD oPos, v0, c3
        *instruction(1, register(5), register(1, 1, source=True)),  # MOV oD0, v1
        0xFFFF,
    )
    binary(vertex, vertex_words)
    vertex_spv = root / "vertex.spv"
    run(tool, "d3d", vertex, vertex_spv)
    check_stage(spirv(vertex_spv), 0)
    run(tool, "validate", vertex_spv)

    pixel = root / "pixel.bin"
    binary(pixel, (
        0xFFFF0300,
        *instruction(31, 0x80000005, register(1)),  # DCL TEXCOORD0, v0
        *instruction(31, 0x90000000, register(10, 1)),  # DCL 2D, s1
        *instruction(66, register(0), register(1, source=True), register(10, 1, source=True)),
        *instruction(1, register(8), register(0, source=True)),  # MOV oC0, r0
        0xFFFF,
    ))
    pixel_spv = root / "pixel.spv"
    run(tool, "d3d", pixel, pixel_spv)
    instructions = spirv(pixel_spv)
    check_stage(instructions, 4)
    assert any(opcode == 87 for opcode, _ in instructions), "Missing texture sample"
    assert any(opcode == 71 and args[1:] == [33, 1] for opcode, args in instructions), "Missing sampler s1"
    if full:
        check_sampling(tool, root)
        check_math(tool, root)

    binary(vertex, (0xFFFE0101, 1, register(4), register(1, source=True), 0xFFFF))
    run(tool, "d3d", vertex, vertex_spv)
    check_stage(spirv(vertex_spv), 0)
    for version in (0xFFFF0101, 0xFFFF0102, 0xFFFF0103):
        binary(pixel, (version, 66, register(3), 1, register(0), register(3, source=True), 0xFFFF))
        run(tool, "d3d", pixel, pixel_spv)
        instructions = spirv(pixel_spv)
        check_stage(instructions, 4)
        assert any(opcode == 87 for opcode, _ in instructions), "Missing legacy TEX sample"

    fixed = root / "fixed.json"
    state = {"stages": [
        {"color_op": "modulate", "color_args": ["texture", "diffuse"],
         "alpha_op": "select1", "alpha_args": ["diffuse"], "texcoord": 0},
        {"color_op": "add", "color_args": ["current", {"source": "texture", "complement": True}],
         "alpha_op": "select1", "alpha_args": ["current"], "texcoord": 1},
    ]}
    fixed.write_text(json.dumps(state), encoding="utf-8")
    fixed_spv = root / "fixed.spv"
    run(tool, "fixed", fixed, fixed_spv)
    fixed_instructions = spirv(fixed_spv)
    check_stage(fixed_instructions, 4)
    assert sum(opcode == 87 for opcode, _ in fixed_instructions) == 2
    run(tool, "validate", fixed_spv)

    check_pixel_position(tool, root)

    invalid = root / "invalid.bin"
    output = root / "invalid.spv"
    for words in (vertex_words[:-1], (0xFFFF0104, 0xFFFF), (0xFFFE0200, 0x02000001, 0xFFFF)):
        binary(invalid, words)
        run(tool, "d3d", invalid, output, succeeds=False)
        assert not output.exists()
    binary(invalid, (0x07230203, 0x00010600, 0, 1, 0))
    run(tool, "validate", invalid, succeeds=False)
    state["stages"][0]["color_op"] = "unsupported"
    fixed.write_text(json.dumps(state), encoding="utf-8")
    run(tool, "fixed", fixed, output, succeeds=False)
    assert not output.exists()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("--suite", choices=("basic", "sampling", "math"))
    options = parser.parse_args()
    tool = options.tool.resolve()
    with tempfile.TemporaryDirectory(prefix="pirates-shader-") as folder:
        root = Path(folder)
        if options.suite == "sampling":
            check_sampling(tool, root)
        elif options.suite == "math":
            check_math(tool, root)
        else:
            check(tool, root, full=options.suite is None)
    print(f"PASS: legacy D3D9 shader translation checks ({options.suite or 'all'})")


if __name__ == "__main__":
    main()
