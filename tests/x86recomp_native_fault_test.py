"""Verify a linked replacement's native fault preserves guest state and the original stop reason."""

import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from pe32_diagnostic_test import IMAGE_BASE, KERNEL_IAT, TEXT_RAW, TEXT_RVA, fixture


WORKER = TEXT_RVA + 0x60
FAULT = TEXT_RVA + 0x80
CALLS = 40
IMAGE_SIZE = 0x4000
REGISTERS = {
    "eax": 0xA1B2C3D4, "ecx": 0x10203040, "edx": 0x20304050, "ebx": 0x30405060,
    "ebp": 0x40506070, "esi": 0x50607080, "edi": 0x60708090,
}


def make_target(path):
    fixture(path)
    image = bytearray(path.read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3C)
    struct.pack_into("<II", image, nt + 24 + 96 + 5 * 8, 0, 0)
    image[TEXT_RAW:TEXT_RAW + 0x200] = b"\xcc" * 0x200

    def call(site, destination):
        return b"\xe8" + struct.pack("<i", destination - site - 5)

    def write(rva, code):
        offset = TEXT_RAW + rva - TEXT_RVA
        image[offset:offset + len(code)] = code

    entry = b"\xb9" + struct.pack("<I", CALLS)
    entry += call(TEXT_RVA + len(entry), WORKER) + b"\x49\x75\xf8"  # Dec ECX / JNE back to the worker call.
    entry += call(TEXT_RVA + len(entry), FAULT) + b"\xc3"
    write(TEXT_RVA, entry)
    write(WORKER, b"\xff\x15" + struct.pack("<I", IMAGE_BASE + KERNEL_IAT) + b"\xc3")
    write(FAULT, b"\xc3")
    path.write_bytes(image)


def make_manifest(root):
    body = root / "native fault replacement.inc"
    registers = ["volatile std::uint32_t* const registers = ctx.gpr.data();"]
    for name, value in REGISTERS.items():
        registers.append(f"registers[static_cast<std::size_t>(Reg::{name})] = {value:#x}u;")
    # Access the runtime's no-access stack guard from the host replacement after publishing the guest registers.
    registers.extend((
        "*static_cast<volatile std::uint32_t*>(&ctx.eflags) = 0x803u;",
        f"const auto* page = static_cast<const volatile std::byte*>(ctx.memory.data()) + {IMAGE_SIZE:#x}u;",
        "registers[0] = std::to_integer<std::uint32_t>(*page);",
    ))
    body.write_text("\n".join(registers) + "\n", encoding="utf-8")
    manifest = root / "native fault manifest.json"
    manifest.write_text(json.dumps({
        "symbols": {hex(TEXT_RVA): "fault_driver", hex(WORKER): "worker", hex(FAULT): "native_fault_worker"},
        "replacements": {hex(FAULT): {"body": body.name, "stack_bytes": 0}},
    }), encoding="utf-8")
    return manifest


def verify(tool, root):
    target = root / "native-fault fixture.exe"
    make_target(target)
    manifest = make_manifest(root)
    output = root / "linked"
    subprocess.run([tool, target, "--manifest", manifest, "--build-dir", output],
                   check=True, timeout=240)
    target.unlink()
    program = output / "recompiled.exe"
    report_path = root / "coverage.json"
    message = r"Native guest dispatch exception 0xc0000005 at host IP 0x[\da-f]{16} \(read at host address 0x[\da-f]{16}\)"

    def run(*options):
        result = subprocess.run([program, *options], cwd=root, capture_output=True,
                                text=True, timeout=30, check=False)
        assert result.returncode == 1 and re.search(message, result.stderr), (result.returncode, result.stderr)
        return result

    run()
    assert not report_path.exists()
    result = run("--coverage-dump", report_path)
    assert "Coverage dump failed" not in result.stderr, result.stderr
    report = json.loads(report_path.read_text(encoding="utf-8"))
    assert (report["stop_reason"], report["exit_code"]) == ("native_exception", 1), report
    fault = report["fault"]
    assert re.fullmatch(message, fault["message"]), fault
    assert (fault["eip"], fault["function"]["name"], fault["eflags"]) == (
        IMAGE_BASE + FAULT, "native_fault_worker", 0x803,
    ), fault
    # The entry's return address and the call into the replacement each occupy one guest stack word.
    assert fault["gpr"] == {**REGISTERS, "esp": IMAGE_BASE + IMAGE_SIZE + 0x100000 - 8}, fault
    recent = report["recent_calls"]
    assert len(recent) == 32 and all(row["kind"] == "call" for row in recent), recent
    assert (recent[-1]["address"], recent[-1]["name"], recent[-1]["esp"]) == (
        fault["eip"], "native_fault_worker", fault["esp"],
    ), recent[-1]
    thunk_calls = report["thunk_calls"]
    assert [row["symbol"] for row in thunk_calls] == ["GetLastError"] * CALLS, report
    thunk_address = thunk_calls[0]["address"]
    expected_history = [thunk_address] + [IMAGE_BASE + WORKER, thunk_address] * 15 + [IMAGE_BASE + FAULT]
    assert [row["address"] for row in recent] == expected_history, recent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pirates-native-fault-") as directory:
        verify(args.tool.resolve(), Path(directory))
    print("PASS: linked native fault, complete guest registers, bounded history, and original exit status")


if __name__ == "__main__":
    main()
