"""Verify self-writes, cross-page invalidation and raw override writes in linked PE32 fixtures."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile


BASE, ENTRY = 0x42000000, 0x1000
VALUE = 0x193867AB


def dword(value):
    return struct.pack("<I", value)


def call(site, target):
    return b"\xe8" + struct.pack("<i", target - site - 5)


def make_pe(path, parts):
    image = bytearray(0x2200)
    nt, optional = 0x80, 0x98
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 1, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<IIIIII", image, optional + 16, ENTRY, ENTRY, 0, BASE, 0x1000, 0x200)
    struct.pack_into("<II", image, optional + 56, 0x3000, 0x200)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    struct.pack_into("<8sIIIIIIHHI", image, optional + 224, b".text", 0x2000, ENTRY, 0x2000,
                     0x200, 0, 0, 0, 0, 0x60000020)
    for rva, code in parts.items():
        raw = 0x200 + rva - ENTRY
        image[raw:raw + len(code)] = code
    path.write_bytes(image)


def verify(tool, folder, scenario, parts, expected, pc, write, precise, manifest=None):
    target, output = folder / (scenario + ".exe"), folder / scenario
    make_pe(target, parts)
    command = [tool, target, "--build-dir", output]
    if manifest:
        command += ["--manifest", manifest]
    subprocess.run(command, check=True, timeout=240)
    report = output / "watch.json"
    result = subprocess.run([output / "recompiled.exe", "--coverage-dump", report], cwd=output,
                            capture_output=True, text=True, timeout=30)
    state = json.loads(report.read_text(encoding="utf-8"))
    matches = [event for event in state["code_writes"] if event["pc"] == BASE + pc and
               event["address"] == BASE + write and event["precise"] is precise]
    assert matches, (scenario, state, result.stderr)
    assert "write at pc=" in result.stderr.lower(), result.stderr
    if expected is None:
        assert result.returncode and state["stop_reason"] == "code_fallback_unsupported", (result, state)
    else:
        assert result.returncode == 0 and f"EAX=0x{expected:08X}" in result.stdout, result
        assert state["code_fallback_steps"] >= 2, state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    options = parser.parse_args()
    tool = options.tool.resolve()
    with tempfile.TemporaryDirectory(prefix="pirates-codewatch-") as temporary:
        root = Path(temporary)
        patch = ENTRY + 11
        verify(tool, root, "same-block", {ENTRY: b"\xc7\x05" + dword(BASE + patch) + dword(VALUE) +
                                           b"\xb8\x01\x00\x00\x00\xc3"}, VALUE, ENTRY, patch, True)

        boundary, patch = 0x1FFF, 0x2000
        driver = b"\xc7\x05" + dword(BASE + patch) + dword(VALUE) + call(ENTRY + 10, boundary) + b"\xc3"
        verify(tool, root, "cross-page", {ENTRY: driver, boundary: b"\xb8\x01\x00\x00\x00\xc3"},
               VALUE, ENTRY, patch, True)

        body = root / "raw-write.inc"
        body.write_text("ctx.memory[0x2001] = std::byte{0x72};\n", encoding="utf-8")
        manifest = root / "replacement.json"
        manifest.write_text(json.dumps({"replacements": {"0x1040": {"body": body.name, "stack_bytes": 0}}}),
                            encoding="utf-8")
        verify(tool, root, "raw-override", {ENTRY: call(ENTRY, 0x1040) + call(ENTRY + 5, 0x2000) + b"\xc3",
                                           0x1040: b"\xc3", 0x2000: b"\xb8\x01\x00\x00\x00\xc3"},
               0x72, 0x1040, 0x2000, False, manifest)

        next_pc = ENTRY + 7
        verify(tool, root, "unsupported", {ENTRY: b"\xc6\x05" + dword(BASE + next_pc) + b"\xcc\x90\xc3"},
               None, ENTRY, next_pc, True)
    print("PASS: executable writes yield immediately, invalidate dispatch, and use bounded fallback")


if __name__ == "__main__":
    main()
