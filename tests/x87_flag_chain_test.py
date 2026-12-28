"""Verify linked x87 comparison/status branches against native x86 and a separate expected table."""

import argparse
from dataclasses import dataclass
import math
from pathlib import Path
import struct
import subprocess
from types import SimpleNamespace

from x86_edge_diff import ARITHMETIC, OF, Case, build, snapshots, state_diff, write_fixture
from x86recomp_test import run_native


@dataclass(frozen=True)
class Chain:
    name: str
    operation: str
    register: bool
    top: int
    sahf: bool = True
    status_memory: bool = False
    override_ah: bool = False


CHAINS = (
    Chain("fcomp-status-ax", "fcomp", False, 0, sahf=False),
    Chain("fcomp-status-memory", "fcomp", False, 0, sahf=False, status_memory=True),
    Chain("fcomp-sahf-memory", "fcomp", False, 0),
    Chain("fcomp-sahf-register", "fcomp", True, 7),
    Chain("fcom-sahf-memory", "fcom", False, 7),
    Chain("fcom-sahf-register", "fcom", True, 6),
    Chain("fucom-sahf-register", "fucom", True, 6),
    Chain("fcomp-sahf-overridden-ah", "fcomp", False, 0, override_ah=True),
)
GREATER, LESS, EQUAL, UNORDERED = 0x0101, 0x0202, 0x0303, 0x0404
FAILURE = 0x0BAD0BAD
STATUS_MASK = 0x7F01  # C0–C3, TOP, invalid operation.
PAIRS = (
    ("less", 0x3F800000, 0x40000000),
    ("greater", 0x40000000, 0x3F800000),
    ("equal", 0xC0000000, 0xC0000000),
    ("signed-zero", 0x80000000, 0x00000000),
    ("infinities", 0xFF800000, 0x7F800000),
    ("qnan-left", 0x7FC00001, 0x3F800000),
    ("qnan-right", 0x3F800000, 0xFFC00001),
    ("snan-right", 0x3F800000, 0x7F800001),
)


def imm(value):
    return struct.pack("<I", value)


def compare_chain(chain):
    body = bytearray()
    labels = {}
    links = []

    def label(name):
        labels[name] = len(body)

    def branch(opcode, name):
        body.extend(opcode)
        links.append((len(body), name))
        body.extend(bytes(4))

    def result(marker):
        body.extend(b"\x89\xc8\x25" + imm(STATUS_MASK))  # MOV EAX,ECX / AND EAX,status mask.
        body.extend(b"\xc1\xe0\x10\x0d" + imm(marker) + b"\xc3")

    overflow = b"\xba" + imm(0x7FFFFFFF) + b"\x83\xc2\x01"
    body.extend(overflow)  # Set OF/SF and clear ZF before touching x87 status.
    if chain.register:
        body.extend(b"\xd9\x44\x24\x0c\xd9\x44\x24\x08")  # FLD rhs / FLD lhs.
        body.extend({"fcom": b"\xd8\xd1", "fcomp": b"\xd8\xd9", "fucom": b"\xdd\xe1"}[chain.operation])
    else:
        body.extend(b"\xd9\x44\x24\x08")  # FLD lhs.
        body.extend(b"\xd8\x5c\x24\x0c" if chain.operation == "fcomp" else b"\xd8\x54\x24\x0c")
    branch(b"\x0f\x84", "failure")  # FCOM-family comparisons leave integer ZF/OF untouched.
    branch(b"\x0f\x81", "failure")
    if chain.status_memory:
        body.extend(b"\x50\xdd\x3c\x24\x0f\xb7\x04\x24\x5a")  # FNSTSW [ESP] into a temporary.
    else:
        body.extend(b"\xdf\xe0")  # FNSTSW AX.
    branch(b"\x0f\x84", "failure")
    branch(b"\x0f\x81", "failure")
    body.extend(b"\x0f\xb7\xc8")  # Keep the original status in ECX.
    body.extend(b"\x0f\x90\xc2\x80\xfa\x01")  # SETO DL / CMP DL,1 consume and overwrite flags.
    branch(b"\x0f\x85", "failure")
    branch(b"\xe8", "integer-helper")  # A real call separates FNSTSW from the eventual flag use.

    if chain.sahf:
        if chain.override_ah:
            body.extend(b"\xb4\x40")  # Deliberately supply ZF from AH, independent of the saved x87 status.
        body.extend(b"\x9e")
        branch(b"\x0f\x81", "failure")  # SAHF must preserve OF across the helper and overwrite SF.
        branch(b"\x0f\x88", "failure")
        branch(b"\x0f\x8a", "unordered")
        branch(b"\x0f\x84", "equal")
        branch(b"\x0f\x82", "less")
    else:
        for bit, outcome in ((4, "unordered"), (0x40, "equal"), (1, "less")):
            body.extend(b"\xf6\xc4" + bytes([bit]))  # TEST AH,status bit.
            branch(b"\x0f\x85", outcome)
    result(GREATER)
    label("unordered")
    if chain.sahf:
        branch(b"\x0f\x83", "failure")  # A true unordered transfer sets CF and ZF as well as PF.
        branch(b"\x0f\x85", "failure")
    result(UNORDERED)
    label("equal")
    if chain.sahf:
        branch(b"\x0f\x82", "failure")
    result(EQUAL)
    label("less")
    result(LESS)
    label("failure")
    body.extend(b"\xb8" + imm(FAILURE) + b"\xc3")
    label("integer-helper")
    body.extend(overflow + b"\xc3")
    for offset, name in links:
        struct.pack_into("<i", body, offset, labels[name] - offset - 4)
    return bytes(body)


def expected(chain, left, right):
    lhs, rhs = struct.unpack("<2f", imm(left) + imm(right))
    if math.isnan(lhs) or math.isnan(rhs):
        condition, marker = 0x4500, UNORDERED
    elif lhs == rhs:
        condition, marker = 0x4000, EQUAL
    elif lhs < rhs:
        condition, marker = 0x0100, LESS
    else:
        condition, marker = 0, GREATER
    # The signaling NaN fixture first sets sticky IE when loaded into ST(0)/ST(1).
    invalid = marker == UNORDERED and (chain.operation != "fucom" or right == 0x7F800001)
    status = (chain.top << 11) | condition | int(invalid)
    return (status << 16) | (EQUAL if chain.override_ah else marker)


def make_fixture(path, routines):
    selector = bytearray()
    selector_length = 11 * len(routines) + 6
    target = selector_length
    for index, routine in enumerate(routines):
        selector.extend(b"\x83\x7c\x24\x04" + bytes([index]))  # CMP DWORD [ESP+4], mode.
        selector.extend(b"\x0f\x84" + struct.pack("<i", target - len(selector) - 6))
        target += len(routine)
    selector.extend(b"\xb8" + imm(FAILURE) + b"\xc3")
    text = selector + b"".join(routines)
    raw, raw_size = 0x200, (len(text) + 0x1FF) & ~0x1FF
    image = bytearray(raw + raw_size)
    nt, optional, entry = 0x80, 0x98, 0x1000
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 1, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<IIIIII", image, optional + 16, entry, entry, 0, 0x42000000, 0x1000, raw)
    struct.pack_into("<II", image, optional + 56, (entry + len(text) + 0xFFF) & ~0xFFF, raw)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    struct.pack_into("<8sIIIIIIHHI", image, optional + 224,
                     b".text", len(text), entry, raw_size, raw, 0, 0, 0, 0, 0x60000020)
    image[raw:raw + len(text)] = text
    path.write_bytes(image)


def check_win32_oracle(directory, routines, cases):
    generated = directory / "generated"
    generated.mkdir(parents=True)
    oracle_cases = []
    for name, mode, left, right, _ in cases:
        pushes = b"".join(b"\x68" + imm(argument) for argument in (right, left, mode))
        wrapper = pushes + b"\xe8\x04\x00\x00\x00\x83\xc4\x0c\xc3"
        oracle_cases.append(Case(name, wrapper + routines[mode]))
    write_fixture(oracle_cases, generated)
    options = SimpleNamespace(build_dir=directory, cmake="cmake", config="Release")
    oracle = build(options, generated, "Win32", "pilot-edge-oracle")
    results = snapshots(oracle, {case.name for case in oracle_cases})
    for name, _, _, _, answer in cases:
        assert results[name].get("EAX") == f"0x{answer:08x}", (name, results[name], f"0x{answer:08x}")


def check_sahf_flags(directory, lifter):
    generated = directory / "generated"
    generated.mkdir(parents=True)
    cases = []
    answers = {}
    for overflow in (0, OF):
        for ah in range(256):
            name = f"AH={ah:02x}, OF={bool(overflow)}"
            eax = 0xA5A50080 | (ah << 8)
            cases.append(Case(name, b"\x9e\xc3", registers=(eax, 0, 0, 0),
                              flags=(ARITHMETIC & ~OF) | overflow))
            # The five flags from AH occupy the same bit positions in EFLAGS. OF stays independent.
            answers[name] = (eax, (ah & 0xD5) | overflow)
    target = write_fixture(cases, generated)
    (generated / "lifted_edges.hpp").write_bytes(
        subprocess.run([lifter, target, "--function", "0x1000"], check=True, stdout=subprocess.PIPE).stdout)
    options = SimpleNamespace(build_dir=directory, cmake="cmake", config="Release")
    native = snapshots(build(options, generated, "Win32", "pilot-edge-oracle"), answers.keys())
    lifted = snapshots(build(options, generated, "x64", "pilot-edge-lifted"), answers.keys())
    for name, (eax, flags) in answers.items():
        differences = state_diff(native[name], lifted[name])
        assert not differences, (name, differences)
        assert native[name]["EAX"] == f"0x{eax:08x}" and native[name]["EFLAGS"] == f"0x{flags:08x}", (
            name, native[name], f"0x{eax:08x}", f"0x{flags:08x}")
    print(f"PASS: {len(answers)} SAHF snapshots match native x86 and independent EAX/EFLAGS expectations")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("--lifter", required=True, type=Path)
    parser.add_argument("--build-dir", required=True, type=Path)
    args = parser.parse_args()
    directory = args.build_dir.resolve()
    directory.mkdir(parents=True)
    routines = [compare_chain(chain) for chain in CHAINS]
    cases = [(f"{chain.name}/{name}", mode, left, right, expected(chain, left, right))
             for mode, chain in enumerate(CHAINS) for name, left, right in PAIRS]
    check_win32_oracle(directory / "native", routines, cases)
    target = directory / "x87 flag chains.exe"
    make_fixture(target, routines)
    output = directory / "linked"
    subprocess.run([args.tool.resolve(), target, "--build-dir", output, "--shard-size", "8"], check=True, timeout=300)
    target.unlink()
    for _, mode, left, right, answer in cases:
        run_native(output, answer, arguments=(mode, left, right))
    print(f"PASS: {len(cases)} linked x87 flag chains match native Win32 and independent expectations")
    check_sahf_flags(directory / "sahf", args.lifter.resolve())


if __name__ == "__main__":
    main()
