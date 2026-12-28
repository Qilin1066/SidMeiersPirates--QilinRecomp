"""Exercise imported x86 stack helpers and the linked guest stack guard."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from pe32_diagnostic_test import FIXTURE_IAT, IDATA_RAW, IDATA_RVA, IMAGE_BASE, TEXT_RAW, TEXT_RVA, fixture


PROBES = ("_chkstk", "_alloca_probe_8", "_alloca_probe_16")
SUCCESS = 0x31415926


def probe_code(rva, iat, alignment):
    code = bytearray(b"\x55\x89\xe5\x8b\x45\x0c")  # Enter frame, then load the requested allocation.
    code += b"\xb9\x44\x33\x22\x11\xba\x88\x77\x66\x55"
    code += b"\xff\x15" + struct.pack("<I", IMAGE_BASE + iat)
    continuation = IMAGE_BASE + rva + len(code)
    failures = []

    def expect_equal(instruction):
        code.extend(instruction)
        code.extend(b"\x75\x00")
        failures.append(len(code) - 1)

    expect_equal(b"\x3d" + struct.pack("<I", continuation))
    expect_equal(b"\x81\xf9\x44\x33\x22\x11")
    expect_equal(b"\x81\xfa\x88\x77\x66\x55")
    code += b"\x89\xe8\x2b\x45\x0c"  # ESP must be the caller's frame minus the requested bytes.
    if alignment != 1:
        code += bytes((0x83, 0xE0, 256 - alignment))
    expect_equal(b"\x39\xc4")
    expect_equal(b"\x81\x7c\x24\xfc" + struct.pack("<I", continuation))
    code += b"\x83\x7d\x0c\x08\x72\x00"  # Skip access for allocations smaller than eight bytes.
    skip_access = len(code) - 1
    code += b"\xc7\x44\x24\x01\x1d\x2c\x3b\x4a"
    expect_equal(b"\x81\x7c\x24\x01\x1d\x2c\x3b\x4a")
    struct.pack_into("<b", code, skip_access, len(code) - skip_access - 1)
    code += b"\xb8" + struct.pack("<I", SUCCESS) + b"\xc9\xc3"
    failure = len(code)
    code += b"\x31\xc0\xc9\xc3"
    for displacement in failures:
        struct.pack_into("<b", code, displacement, failure - displacement - 1)
    return code


def make_target(path):
    fixture(path)
    image = bytearray(path.read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3C)
    struct.pack_into("<II", image, nt + 24 + 136, 0, 0)
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBA] = b"NTDLL.dll\x00"
    names = []
    cursor = IDATA_RAW + 0x120
    for probe in PROBES:
        encoded = b"\x00\x00" + probe.encode("ascii") + b"\x00"
        image[cursor:cursor + len(encoded)] = encoded
        names.append(IDATA_RVA + cursor - IDATA_RAW)
        cursor += len(encoded)
    for offset in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + offset, *names, 0)
    image[TEXT_RAW:TEXT_RAW + 0x200] = b"\xcc" * 0x200

    offsets = (0x40, 0xB0, 0x120, 0x1A0, 0x1B0)
    driver = bytearray(b"\x8b\x44\x24\x04")
    for selector, offset in enumerate(offsets):
        driver += bytes((0x83, 0xF8, selector, 0x0F, 0x84)) + struct.pack("<i", offset - len(driver) - 9)
    driver += b"\x31\xc0\xc3"
    image[TEXT_RAW:TEXT_RAW + len(driver)] = driver
    for index, offset in enumerate(offsets[:3]):
        code = probe_code(TEXT_RVA + offset, FIXTURE_IAT + index * 4, (1, 8, 16)[index])
        assert len(code) <= offsets[index + 1] - offset
        image[TEXT_RAW + offset:TEXT_RAW + offset + len(code)] = code
    stack_bottom = b"\x64\xa1\x08\x00\x00\x00"  # FS:[8] is the usable guest stack bottom.
    read_guard = stack_bottom + b"\x8b\x40\xfe\xc3"
    write_guard = stack_bottom + b"\xc7\x40\xfe\x11\x11\x11\x11\xc3"
    image[TEXT_RAW + offsets[3]:TEXT_RAW + offsets[3] + len(read_guard)] = read_guard
    image[TEXT_RAW + offsets[4]:TEXT_RAW + offsets[4] + len(write_guard)] = write_guard
    path.write_bytes(image)


def verify(tool, folder):
    target = folder / "stack probe.exe"
    make_target(target)
    output = folder / "linked"
    subprocess.run([tool, target, "--build-dir", output], check=True, timeout=300)
    target.unlink()
    report = output / "stack-report.json"
    program = output / "recompiled.exe"

    def run(selector, size):
        result = subprocess.run([program, "--arg", str(selector), "--arg", str(size), "--coverage-dump", report],
                                capture_output=True, text=True, timeout=30)
        return result, json.loads(report.read_text(encoding="utf-8"))

    for selector, symbol in enumerate(PROBES):
        for size in (0, 4095, 4096, 65539):
            result, state = run(selector, size)
            assert result.returncode == 0 and f"EAX=0x{SUCCESS:08X}" in result.stdout, (result, state)
            assert state["call_chain_unmatched_returns"] == 0, state
            [thunk] = state["thunk_calls"]
            assert (thunk["symbol"], thunk["resolved"], thunk["unimplemented"]) == (symbol, True, False), thunk

    result, state = run(0, 0x100000)
    assert result.returncode and state["stop_reason"] == "guest_fault", (result, state)
    assert state["fault"]["thunk"]["symbol"] == "_chkstk" and state["fault"]["eax"] == 0x100000, state
    for selector, access in ((3, "read"), (4, "write")):
        result, state = run(selector, 0)
        assert result.returncode and state["stop_reason"] == "guest_fault", (result, state)
        assert f"Guest memory {access} at 0x{IMAGE_BASE + 0x4ffe:08X} (4 bytes)" in state["fault"]["message"], state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pirates-stack-probe-") as folder:
        verify(args.tool.resolve(strict=True), Path(folder))
    print("PASS: imported x86 stack probes preserved call state and rejected guest guard crossings")


if __name__ == "__main__":
    main()
