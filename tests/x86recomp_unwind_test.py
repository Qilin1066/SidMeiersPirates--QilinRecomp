"""Verify targeted RtlUnwind with authored x86 registration handlers."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from x86recomp_seh_test import (
    BASE, ENTRY, IDATA, IAT, INNER, OUTER, MODE, ORDER,
    cmp_absolute, cmp_field, dword, expect, fixture, patch_failures,
)


MIDDLE, TARGET = OUTER, 0x1510
FIRST_FRAME, NEXT_FRAME, TARGET_FRAME, RECORD = (
    BASE + IDATA + offset for offset in (0x120, 0x124, 0x128, 0x140)
)
RETURN_VALUE = 0x12345678
SUPPLIED_CODE, SUPPLIED_ADDRESS = 0xE0427071, 0x6789


def entry():
    body = bytearray(b"\x8b\x4c\x24\x04\x89\x0d" + dword(MODE))
    for routine, frame in ((TARGET, TARGET_FRAME), (MIDDLE, NEXT_FRAME), (INNER, FIRST_FRAME)):
        body.extend(b"\x68" + dword(BASE + routine) + b"\x64\xff\x35\0\0\0\0")  # push handler and FS:[0]
        body.extend(b"\x64\x89\x25\0\0\0\0\x89\x25" + dword(frame))  # link and save ESP
    body.extend(b"\x8b\x15" + dword(TARGET_FRAME))
    body.extend(b"\x83\xf9\x02\x75\x03\x83\xc2\x04")  # invalid target in mode 2
    body.extend(b"\x83\xf9\x03\x75\x02\x31\xd2")      # exit unwind in mode 3
    body.extend(b"\x31\xc0\x83\xf9\x01\x75\x05\xb8" + dword(RECORD))
    body.extend(b"\x68" + dword(RETURN_VALUE) + b"\x50\x68" + dword(BASE + TARGET) + b"\x52")
    body.extend(b"\xff\x15" + dword(IAT))
    continuation = BASE + ENTRY + len(body)

    failures = []
    expect(body, failures, b"\x3d" + dword(RETURN_VALUE))
    expect(body, failures, b"\x3b\x25" + dword(FIRST_FRAME))
    body.extend(b"\x64\x8b\x0d\0\0\0\0")
    expect(body, failures, b"\x3b\x0d" + dword(TARGET_FRAME))
    expect(body, failures, b"\x83\x3d" + dword(ORDER) + b"\x02")
    body.extend(b"\x8b\x09\x64\x89\x0d\0\0\0\0\x83\xc4\x18\xc3")
    patch_failures(body, failures)
    body.extend(b"\xb8\xad\xde\x00\x00\x83\xc4\x18\xc3")
    return body, continuation


def handler(index, continuation):
    body = bytearray(b"\x8b\x4c\x24\x08")  # EstablisherFrame
    failures = []
    expect(body, failures, b"\x3b\x0d" + dword((FIRST_FRAME, NEXT_FRAME)[index]))
    expect(body, failures, cmp_absolute(ORDER, index))
    body.extend(b"\x8b\x54\x24\x0c")  # CONTEXT
    expect(body, failures, cmp_field(2, 176, RETURN_VALUE))
    expect(body, failures, cmp_field(2, 184, continuation))
    body.extend(b"\x8b\x0d" + dword(FIRST_FRAME))
    expect(body, failures, b"\x39\x8a" + dword(196))
    body.extend(b"\x8b\x44\x24\x04")  # EXCEPTION_RECORD
    body.extend(cmp_absolute(MODE, 1) + b"\x0f\x85")
    default_jump = len(body)
    body.extend(bytes(4))
    expect(body, failures, b"\x3d" + dword(RECORD))
    for offset, value in ((0, SUPPLIED_CODE), (4, 3), (12, SUPPLIED_ADDRESS), (16, 1), (20, 0x5E)):
        expect(body, failures, cmp_field(0, offset, value))
    body.extend(b"\xe9")
    join_jump = len(body)
    body.extend(bytes(4))
    struct.pack_into("<i", body, default_jump, len(body) - default_jump - 4)
    for offset, value in ((0, 0xC0000027), (4, 2), (12, continuation), (16, 0)):
        expect(body, failures, cmp_field(0, offset, value))
    struct.pack_into("<i", body, join_jump, len(body) - join_jump - 4)
    body.extend(b"\xc7\x05" + dword(ORDER) + dword(index + 1) + b"\xb8\x01\0\0\0\xc3")
    patch_failures(body, failures)
    body.extend(b"\xb8\xad\xde\x00\x00\xc3")
    return body


def make_fixture(path, module):
    fixture(path, module)
    image = bytearray(path.read_bytes())
    code, continuation = entry()
    routines = ((ENTRY, code), (INNER, handler(0, continuation)),
                (MIDDLE, handler(1, continuation)), (TARGET, b"\x31\xc0\xc3"))
    for (rva, routine), limit in zip(routines, (INNER, MIDDLE, TARGET, ENTRY + 0x600)):
        assert rva + len(routine) <= limit
        raw = 0x200 + rva - ENTRY
        image[raw:raw + len(routine)] = routine
    image[0x882:0x891] = b"RtlUnwind".ljust(0xF, b"\0")
    struct.pack_into("<6I", image, 0x800 + RECORD - BASE - IDATA, SUPPLIED_CODE, 1, 0, SUPPLIED_ADDRESS, 1, 0x5E)
    path.write_bytes(image)


def verify(tool, root):
    for module in ("ntdll.dll", "kernel32.dll"):
        target = root / f"{module}.exe"
        make_fixture(target, module)
        manifest = root / "unwind.json"
        manifest.write_text(json.dumps({"seh_handlers": [INNER, MIDDLE, TARGET]}), encoding="utf-8")
        output = root / Path(module).stem
        subprocess.run([tool, target, "--manifest", manifest, "--build-dir", output], cwd=root, check=True, timeout=240)
        for mode in range(4):
            report = output / f"unwind-{mode}.json"
            result = subprocess.run([output / "recompiled.exe", "--bring-up", report, "--arg", str(mode)],
                                    cwd=output, capture_output=True, text=True, timeout=30)
            state = json.loads(report.read_text(encoding="utf-8"))
            thunk, = state["thunk_calls"]
            assert thunk["symbol"] == "RtlUnwind", state
            calls = [row["address"] for row in state["recent_calls"]]
            if mode in (2, 3):
                assert result.returncode and "target" in result.stderr, (result, state)
                assert state["stop_reason"] == "guest_fault" and calls == [thunk["address"]], state
            else:
                assert result.returncode == 0 and f"EAX=0x{RETURN_VALUE:08X}" in result.stdout, (result, state)
                assert state["stop_reason"] == "returned", state
                assert state["call_chain_unmatched_returns"] == 0 and not state["stop_call_chain"], state
                assert calls == [thunk["address"], BASE + INNER, BASE + MIDDLE], state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pirates-unwind-") as directory:
        verify(args.tool.resolve(), Path(directory))
    print("PASS: targeted x86 unwind order, records, surviving frame, ESP and continuation")


if __name__ == "__main__":
    main()
