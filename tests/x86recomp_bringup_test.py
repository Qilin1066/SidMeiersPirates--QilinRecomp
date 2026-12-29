"""Exercise TLS callbacks, guest resources, and startup call chains in an authored PE32."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile


BASE = 0x42000000
ENTRY, CRT, CALLBACK1, CALLBACK2, WINMAIN = 0x1000, 0x1020, 0x1050, 0x1070, 0x1080
RESOURCE, TLS = 0x3000, 0x4000
MARKER = 0x00B1600D
SEH_RETURN_MARKER = 0x5E480007


def dword(value):
    return struct.pack("<I", value)


def direct_call(site, target):
    return b"\xe8" + struct.pack("<i", target - site - 5)


def fixture(path, *, leak_tls_registration=False):
    image = bytearray(0xE00)
    nt, optional = 0x80, 0x98
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 4, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<IIIIII", image, optional + 16, ENTRY, ENTRY, 0x2000, BASE, 0x1000, 0x200)
    struct.pack_into("<II", image, optional + 56, 0x5000, 0x400)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    for directory, rva, size in ((1, 0x2000, 80), (2, RESOURCE, 0x1e0), (9, TLS, 24)):
        struct.pack_into("<II", image, optional + 96 + 8 * directory, rva, size)
    sections = ((b".text", ENTRY, 0x60000020), (b".idata", 0x2000, 0xC0000040),
                (b".rsrc", RESOURCE, 0x40000040), (b".tls", TLS, 0xC0000040))
    for index, (name, rva, flags) in enumerate(sections):
        size, raw = (0x400, 0x400) if index == 0 else (0x200, 0x600 + 0x200 * index)
        struct.pack_into("<8sIIIIIIHHI", image, optional + 224 + 40 * index,
                         name, size, rva, size, raw, 0, 0, 0, 0, flags)

    def section(raw, offset, data):
        image[raw + offset:raw + offset + len(data)] = data

    def text(rva, data):
        section(0x400, rva - ENTRY, data)

    acquire_tls = b"\x64\xa1\x2c\x00\x00\x00\x8b\x00"  # mov eax,fs:[2c] / mov eax,[eax]
    text(ENTRY, direct_call(ENTRY, CRT) + b"\xc3")
    text(CRT, direct_call(CRT, WINMAIN) + b"\xc3")
    callback = acquire_tls + b"\x83\x00\x01"
    if leak_tls_registration:
        callback = b"\x68" + dword(BASE + CALLBACK2)  # push handler
        callback += b"\x64\xff\x35\x00\x00\x00\x00"  # push fs:[0]
        callback += b"\x64\x89\x25\x00\x00\x00\x00"  # mov fs:[0],esp
        callback += b"\x83\xc4\x08\xb8" + dword(SEH_RETURN_MARKER)  # discard frame, preserve registration
    callback += b"\xc2\x0c\x00"  # ret 12
    assert CALLBACK1 + len(callback) <= CALLBACK2
    text(CALLBACK1, callback)
    text(CALLBACK2, acquire_tls + b"\x83\x40\x04\x03\xc2\x0c\x00")
    struct.pack_into("<6I", image, 0xC00, BASE + TLS + 0x40, BASE + TLS + 0x44,
                     BASE + TLS + 0x50, BASE + TLS + 0x60, 8, 0x00500000)
    struct.pack_into("<I", image, 0xC40, 7)
    struct.pack_into("<I", image, 0xC50, 0xFFFFFFFF)
    struct.pack_into("<3I", image, 0xC60, BASE + CALLBACK1, BASE + CALLBACK2, 0)

    imports = [("kernel32.dll", ("FindResourceA", "LoadResource", "LockResource", "SizeofResource", "FindResourceW", "GetLastError")),
               ("user32.dll", ("LoadStringA",)), ("fixture.dll", ("NoImplementation",))]
    iat = {}
    string_offset = 0x110
    for index, (module, names) in enumerate(imports):
        lookup, slots = 0x50 + 0x20 * index, 0xB0 + 0x20 * index
        struct.pack_into("<5I", image, 0x800 + index * 20, 0x2000 + lookup, 0, 0,
                         0x2000 + string_offset, 0x2000 + slots)
        encoded = module.encode("ascii") + b"\0"
        section(0x800, string_offset, encoded)
        string_offset += len(encoded)
        for slot, name in enumerate(names):
            struct.pack_into("<I", image, 0x800 + lookup + 4 * slot, 0x2000 + string_offset)
            iat[name] = BASE + 0x2000 + slots + 4 * slot
            encoded = b"\0\0" + name.encode("ascii") + b"\0"
            section(0x800, string_offset, encoded)
            string_offset += len(encoded)

    def resource_directory(offset, named, entries):
        struct.pack_into("<IIHHHH", image, 0xA00 + offset, 0, 0, 0, 0, named, len(entries) - named)
        for i, (name, child) in enumerate(entries):
            struct.pack_into("<II", image, 0xA10 + offset + 8 * i, name, child)

    resource_directory(0, 0, [(6, 0x800001A0), (10, 0x80000020)])
    resource_directory(0x20, 1, [(0x800000E0, 0x80000050), (7, 0x80000070), (8, 0x800001D8)])
    resource_directory(0x50, 0, [(1033, 0xA0)])
    resource_directory(0x70, 0, [(1033, 0xD0), (0, 0xB0)])
    resource_directory(0x1A0, 0, [(1, 0x80000110), (2, 0x800001C0)])
    resource_directory(0x110, 0, [(0, 0xC0)])
    resource_directory(0x1C0, 0, [(0, 0xF0)])
    struct.pack_into("<4I", image, 0xAA0, RESOURCE + 0x104, 4, 0, 0)
    struct.pack_into("<4I", image, 0xAB0, RESOURCE + 0x100, 4, 0, 0)
    section(0xA00, 0x108, dword(0xAABBCCDD))
    struct.pack_into("<4I", image, 0xAD0, RESOURCE + 0x108, 4, 0, 0)
    string_block = b"\0\0\x04\0" + "Test".encode("utf-16le") + bytes(28)
    struct.pack_into("<4I", image, 0xAC0, RESOURCE + 0x140, len(string_block), 0, 0)
    struct.pack_into("<4I", image, 0xAF0, RESOURCE + 0x168, 2, 0, 0)
    section(0xA00, 0x140, string_block)
    section(0xA00, 0x168, b"\xff\xff")  # truncated string resource claims 65,535 UTF-16 units
    section(0xA00, 0x170, "athing\0".encode("utf-16le"))
    section(0xA00, 0x190, "#7\0".encode("utf-16le"))
    section(0xA00, 0xE0, struct.pack("<H", 6) + "AThing".encode("utf-16le"))
    section(0xA00, 0x100, struct.pack("<2I", 0x12345678, 0x10203040))
    section(0xA00, 0x130, b"athing\0")

    body = bytearray(acquire_tls)
    failures = []

    def expect(instruction):
        body.extend(instruction + b"\x0f\x85")
        failures.append(len(body))
        body.extend(bytes(4))

    def call_import(name):
        body.extend(b"\xff\x15" + dword(iat[name]))

    expect(b"\x83\x38\x08")
    expect(b"\x83\x78\x04\x03")
    expect(b"\x83\x3d" + dword(BASE + TLS + 0x50) + b"\x00")
    for name, value in ((7, 0x12345678), (BASE + RESOURCE + 0x130, 0x10203040)):
        body.extend(b"\x6a\x0a\x68" + dword(name) + b"\x6a\x00")
        call_import("FindResourceA")
        body.extend(b"\x89\xc3\x50\x6a\x00")
        call_import("SizeofResource")
        expect(b"\x83\xf8\x04")
        body.extend(b"\x53\x6a\x00")
        call_import("LoadResource")
        body.extend(b"\x50")
        call_import("LockResource")
        expect(b"\x81\x38" + dword(value))
    for offset, expected in ((0x170, 0xA0), (0x190, 0xB0)):
        body.extend(b"\x6a\x0a\x68" + dword(BASE + RESOURCE + offset) + b"\x6a\x00")
        call_import("FindResourceW")
        expect(b"\x3d" + dword(BASE + RESOURCE + expected))

    for resource_id, error in ((5, 1814), (8, 193)):
        body.extend(b"\x6a\x0a\x6a" + bytes((resource_id,)) + b"\x6a\x00")
        call_import("FindResourceW")
        expect(b"\x85\xc0")
        call_import("GetLastError")
        expect(b"\x3d" + dword(error))

    body.extend(b"\x68\xff\xff\xff\xff\x89\xe2")  # allocate four guarded stack bytes
    body.extend(b"\x6a\x03\x52\x6a\x01\x6a\x00")
    call_import("LoadStringA")
    body.extend(b"\x5a")  # recover output and restore the entry stack before branching
    expect(b"\x83\xf8\x02")  # "Te" and terminator only
    expect(b"\x81\xfa" + b"Te\0\xff")

    body.extend(b"\x68\xcd\xab\x34\x12\x89\xe2")
    body.extend(b"\x6a\x04\x52\x6a\x10\x6a\x00")  # ID 16 requests the truncated string table
    call_import("LoadStringA")
    body.extend(b"\x5a")
    expect(b"\x85\xc0")
    expect(b"\x81\xfa" + dword(0x1234ABCD))
    call_import("GetLastError")
    expect(b"\x3d" + dword(193))

    body.extend(b"\x83\x7c\x24\x0c\x00\x74\x06")  # Skip the unresolved import when host arg is zero.
    call_import("NoImplementation")
    body.extend(b"\xb8" + dword(MARKER) + b"\xc3")
    failed = len(body)
    body.extend(b"\xb8\xad\xde\x00\x00\xc3")
    assert WINMAIN - ENTRY + len(body) <= 0x400
    for offset in failures:
        struct.pack_into("<i", body, offset, failed - offset - 4)
    text(WINMAIN, body)
    path.write_bytes(image)


def check_tls_seh_return(tool, root):
    target = root / "tls seh leak.exe"
    fixture(target, leak_tls_registration=True)
    output = root / "seh"
    subprocess.run([tool, target, "--build-dir", output], cwd=root, check=True, timeout=240)
    report_path = root / "tls seh leak.json"
    result = subprocess.run([output / "recompiled.exe", "--bring-up", report_path, "--arg", "0"],
                            cwd=root, capture_output=True, text=True, timeout=30)
    report = json.loads(report_path.read_text(encoding="utf-8"))
    assert result.returncode == report["exit_code"] == 1 and not result.stdout, (result, report)
    assert report["stop_reason"] == "guest_fault", report
    fault = report["fault"]
    assert "active SEH frame" in fault["message"] and fault["message"] in result.stderr, (result, fault)

    startup, = report["startup_call_chains"]
    assert startup["phase"] == "tls_callback" and startup["address"] == BASE + CALLBACK1, startup
    frame, = startup["frames"]
    assert fault["eip"] == frame["return_address"] and fault["eax"] == SEH_RETURN_MARKER, fault
    assert fault["esp"] == frame["esp"] + 16 and report["call_chain_unmatched_returns"] == 0, report
    assert "entry_call_chain" not in report and report["thunk_call_count"] == 0, report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("--work-dir", type=Path, help="Parent directory for generated builds")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pirates-bringup-", dir=options.work_dir) as folder:
        root = Path(folder)
        target, manifest = root / "startup.exe", root / "symbols.json"
        fixture(target)
        manifest.write_text(json.dumps({"symbols": {hex(WINMAIN): "WinMain"}}), encoding="utf-8")
        output = root / "linked"
        subprocess.run([options.tool.resolve(), target, "--manifest", manifest, "--build-dir", output],
                       check=True, timeout=240)
        program, report = output / "recompiled.exe", root / "startup.json"

        def run(argument, *flags):
            result = subprocess.run([program, "--bring-up", report, "--arg", str(argument), *flags],
                                    capture_output=True, text=True, timeout=30)
            return result, json.loads(report.read_text(encoding="utf-8"))

        result, returned = run(0)
        assert result.returncode == 0 and f"EAX=0x{MARKER:08X}" in result.stdout, result
        assert returned["stop_reason"] == "returned", returned
        assert [row["address"] for row in returned["startup_call_chains"]] == [
            BASE + CALLBACK1, BASE + CALLBACK2, BASE + ENTRY], returned
        assert [row["phase"] for row in returned["startup_call_chains"]] == [
            "tls_callback", "tls_callback", "entry"], returned
        result, trapped = run(0, "--trap-limit", "0", "--winmain-rva", hex(WINMAIN))
        assert result.returncode and trapped["stop_reason"] == "trap_limit", trapped
        assert trapped["next_thunk"]["symbol"] == "FindResourceA", trapped
        result, missing = run(1)
        assert result.returncode and missing["stop_reason"] == "unimplemented_import", missing
        assert missing["thunk_calls"][-1]["symbol"] == "NoImplementation", missing
        for run_report in (returned, trapped, missing):
            assert run_report["winmain_address"] == BASE + WINMAIN, run_report
            frames = run_report["winmain_call_chain"]
            assert [row["address"] for row in frames] == [BASE + ENTRY, BASE + CRT, BASE + WINMAIN], frames
            assert [row["call_site"] for row in frames[1:]] == [BASE + ENTRY, BASE + CRT], frames
            assert [row["return_address"] for row in frames[1:]] == [BASE + ENTRY + 5, BASE + CRT + 5], frames
            assert [row["esp"] for row in frames] == [frames[0]["esp"] - 4 * index for index in range(3)], frames
            assert run_report["call_chain_unmatched_returns"] == 0, run_report
        for run_report in (trapped, missing):
            frames = run_report["first_blocker_call_chain"]
            assert [row["address"] for row in frames[:3]] == [BASE + ENTRY, BASE + CRT, BASE + WINMAIN], frames
            assert len(frames) == 4, frames
        check_tls_seh_return(options.tool.resolve(), root)
    print("PASS: static TLS, process attach callbacks, PE resources, WinMain call chains, and TLS SEH return guard")


if __name__ == "__main__":
    main()
