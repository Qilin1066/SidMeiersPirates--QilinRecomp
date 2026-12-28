"""Exercise guest software exception dispatch in an authored PE32 image."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile


BASE, ENTRY, INNER, OUTER = 0x43000000, 0x1000, 0x1200, 0x1400
IDATA = 0x2000
IAT = BASE + IDATA + 0x50
MODE, FLAGS, ORDER, INNER_FRAME, OUTER_FRAME, PARAMETERS = (
    BASE + IDATA + offset for offset in (0x100, 0x104, 0x108, 0x10C, 0x110, 0x114)
)
EXCEPTION_CODE = 0xE0427071
ILLEGAL_INSTRUCTION = 0xC000001D
ARGUMENTS = (0x12345678, 0xAABBCCDD)
ORIGINAL_EAX, RESUMED_EAX = 0x5E110001, 0x5E110002
NONCONTINUABLE, ALL_SEARCH, NO_CHAIN, RETRY = 1, 2, 3, 4


def dword(value):
    return struct.pack("<I", value)


def cmp_field(register, offset, value):
    # cmp dword ptr [register + disp32], imm32
    return bytes((0x81, 0xB8 + register)) + dword(offset) + dword(value)


def cmp_absolute(address, value):
    return b"\x81\x3d" + dword(address) + dword(value)


def expect(body, branches, compare, failure_jump=b"\x0f\x85"):
    body.extend(compare + failure_jump)
    branches.append(len(body))
    body.extend(bytes(4))


def patch_failures(body, branches):
    for displacement in branches:
        struct.pack_into("<i", body, displacement, len(body) - displacement - 4)


def entry_code(illegal_instruction):
    body = bytearray(b"\x8b\x4c\x24\x04\x89\x0d" + dword(MODE))  # mov ecx,[esp+4] / save scenario
    if illegal_instruction:
        body.extend(b"\xb8" + dword(ORIGINAL_EAX))
        body.extend(b"\x83\xf9" + bytes((NO_CHAIN,)) + b"\x0f\x84")
        unregistered_jump = len(body)
        body.extend(bytes(4))
    for handler, frame in ((OUTER, OUTER_FRAME), (INNER, INNER_FRAME)):
        body.extend(b"\x68" + dword(BASE + handler))  # push handler
        body.extend(b"\x64\xff\x35\x00\x00\x00\x00")  # push fs:[0]
        body.extend(b"\x64\x89\x25\x00\x00\x00\x00")  # mov fs:[0],esp
        body.extend(b"\x89\x25" + dword(frame))  # record frame address

    body.extend(b"\x89\xe3")  # mov ebx,esp
    if illegal_instruction:
        # Discover the recovery block through a branch that the fixture never takes.
        body.extend(b"\x85\xc9\x78\x02")  # test ecx,ecx / js past ud2
        struct.pack_into("<i", body, unregistered_jump, len(body) - unregistered_jump - 4)
        continuation = ENTRY + len(body)
        body.extend(b"\x0f\x0b")
    else:
        body.extend(b"\x31\xd2\x83\xf9\x01\x75\x03\x83\xc2\x01")  # edx = mode == 1 ? 1 : 0
        body.extend(b"\x89\x15" + dword(FLAGS))
        body.extend(b"\x68" + dword(PARAMETERS) + b"\x6a\x02\x52\x68" + dword(EXCEPTION_CODE))
        body.extend(b"\xb8" + dword(ORIGINAL_EAX) + b"\x85\xc0\xff\x15" + dword(IAT))
        continuation = ENTRY + len(body)
        # Expose the edited continuation to static discovery.
        body.extend(b"\x3d" + dword(0x0BADF00D) + b"\x74\x06\xb8\x01\x00\xad\x0b\xc3")
    edited_continuation = ENTRY + len(body)
    failures = []
    expect(body, failures, b"", b"\x0f\x83")  # jnc failure if CONTEXT.EFlags was ignored
    expect(body, failures, b"\x3d" + dword(RESUMED_EAX))  # cmp eax,resumed marker
    expect(body, failures, b"\x39\xdc")  # cmp esp,ebx
    expect(body, failures, b"\x64\x39\x25\x00\x00\x00\x00")  # cmp fs:[0],esp
    expect(body, failures, cmp_absolute(ORDER, 2))
    body.extend(b"\xeb\x05")  # skip the failure marker
    patch_failures(body, failures)
    body.extend(b"\xb8\x02\x00\xad\x0b")
    body.extend(b"\x8b\x0c\x24\x8b\x09\x64\x89\x0d\x00\x00\x00\x00")
    body.extend(b"\x83\xc4\x10\xc3")  # restore FS:[0], discard both frames, return
    return body, continuation, edited_continuation


def handler_code(inner, continuation, edited_continuation, illegal_instruction):
    body = bytearray(b"\x8b\x4c\x24\x08")  # mov ecx,[esp+8] (EstablisherFrame)
    failures = []
    expect(body, failures, b"\x3b\x0d" + dword(INNER_FRAME if inner else OUTER_FRAME))
    expect(body, failures, cmp_field(1, 4, BASE + (INNER if inner else OUTER)))
    if inner:
        body.extend(b"\xa1" + dword(OUTER_FRAME))
        expect(body, failures, b"\x39\x01")  # cmp [ecx],eax
    else:
        expect(body, failures, cmp_field(1, 0, 0xFFFFFFFF))
    expect(body, failures, b"\x83\x7c\x24\x10\x00")  # cmp [esp+16],0 (DispatcherContext)

    body.extend(b"\x8b\x44\x24\x04\x8b\x0d" + dword(FLAGS))  # eax=ExceptionRecord, ecx=flags
    expect(body, failures, b"\x39\x48\x04")  # cmp [eax+4],ecx
    code = ILLEGAL_INSTRUCTION if illegal_instruction else EXCEPTION_CODE
    parameters = () if illegal_instruction else ARGUMENTS
    fields = [(0, code), (8, 0), (12, BASE + continuation), (16, len(parameters))]
    fields.extend((20 + 4 * index, value) for index, value in enumerate(parameters))
    for offset, value in fields:
        expect(body, failures, cmp_field(0, offset, value))

    body.extend(b"\x8b\x54\x24\x0c")  # mov edx,[esp+12] (CONTEXT)
    for offset, value in ((0, 0x10003), (176, ORIGINAL_EAX), (184, BASE + continuation)):
        expect(body, failures, cmp_field(2, offset, value))
    body.extend(b"\x8b\x0d" + dword(INNER_FRAME))
    expect(body, failures, b"\x39\x8a" + dword(196))  # cmp [edx+196],ecx (CONTEXT.Esp)
    expect(body, failures, cmp_absolute(ORDER, 0 if inner else 1))
    body.extend(b"\xc7\x05" + dword(ORDER) + dword(1 if inner else 2))

    if not inner:
        if illegal_instruction:
            body.extend(cmp_absolute(MODE, RETRY) + b"\x75\x0d")
            body.extend(b"\xc7\x05" + dword(ORDER) + dword(0) + b"\x31\xc0\xc3")  # resume unchanged
        body.extend(cmp_absolute(MODE, ALL_SEARCH) + b"\x74\x1e")  # skip context edits and ContinueExecution
        body.extend(b"\xc7\x82" + dword(176) + dword(RESUMED_EAX))
        body.extend(b"\xc7\x82" + dword(184) + dword(BASE + edited_continuation))
        body.extend(b"\x83\x8a" + dword(192) + b"\x01")  # or dword ptr [edx+EFlags],1
        body.extend(b"\x31\xc0\xc3")  # ContinueExecution
    body.extend(b"\xb8\x01\x00\x00\x00\xc3")  # ContinueSearch
    patch_failures(body, failures)
    body.extend(b"\xb8" + dword(0xBAD10001 if inner else 0xBAD10002) + b"\xc3")
    return body


def fixture(path, module, *, illegal_instruction=False):
    code, continuation, edited_continuation = entry_code(illegal_instruction)
    text_raw, idata_raw = 0x200, 0x800
    image = bytearray(0xA00)
    nt, optional = 0x80, 0x98
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 2, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<IIIIII", image, optional + 16, ENTRY, ENTRY, IDATA, BASE, 0x1000, 0x200)
    struct.pack_into("<II", image, optional + 56, 0x3000, text_raw)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    struct.pack_into("<II", image, optional + 104, IDATA, 40)
    for index, (name, rva, raw, size, flags) in enumerate((
        (b".text", ENTRY, text_raw, idata_raw - text_raw, 0x60000020),
        (b".idata", IDATA, idata_raw, 0x200, 0xC0000040),
    )):
        struct.pack_into("<8sIIIIIIHHI", image, optional + 224 + 40 * index,
                         name, size, rva, size, raw, 0, 0, 0, 0, flags)

    routines = (code, handler_code(True, continuation, edited_continuation, illegal_instruction),
                handler_code(False, continuation, edited_continuation, illegal_instruction))
    for rva, limit, body in zip((ENTRY, INNER, OUTER), (INNER, OUTER, ENTRY + idata_raw - text_raw), routines):
        assert rva + len(body) <= limit, (hex(rva), len(body), hex(limit))
        offset = text_raw + rva - ENTRY
        image[offset:offset + len(body)] = body

    struct.pack_into("<5I", image, idata_raw, IDATA + 0x40, 0, 0, IDATA + 0x60, IDATA + 0x50)
    for offset in (0x40, 0x50):
        struct.pack_into("<II", image, idata_raw + offset, IDATA + 0x80, 0)
    name = module.encode("ascii") + b"\0"
    image[idata_raw + 0x60:idata_raw + 0x60 + len(name)] = name
    image[idata_raw + 0x80:idata_raw + 0x91] = b"\0\0RaiseException\0"
    struct.pack_into("<2I", image, idata_raw + PARAMETERS - BASE - IDATA, *ARGUMENTS)
    path.write_bytes(image)
    return BASE + continuation


def verify(tool, root, module, *, illegal_instruction=False):
    target = root / (module + ".exe")
    original_eip = fixture(target, module, illegal_instruction=illegal_instruction)
    if module == "KernelBase.dll":
        manifest = root / "KernelBase.toml"
        manifest.write_text(f"seh_handlers = [{INNER}, {OUTER}]\n", encoding="utf-8")
    else:
        manifest = root / "kernel32.json"
        manifest.write_text(json.dumps({"seh_handlers": [INNER, OUTER]}), encoding="utf-8")
    output = root / Path(module).stem
    subprocess.run([tool, target, "--manifest", manifest, "--build-dir", output],
                   cwd=root, check=True, timeout=240)

    cases = [(0, "returned", ""), (ALL_SEARCH, "seh_unhandled", "Unhandled guest exception")]
    if illegal_instruction:
        cases.append((NO_CHAIN, "seh_unhandled", "Unhandled guest exception"))
    else:
        cases.append((NONCONTINUABLE, "seh_noncontinuable", "noncontinuable"))
    for mode, reason, message in cases:
        report = output / f"exception-{mode}.json"
        result = subprocess.run([output / "recompiled.exe", "--bring-up", report, "--arg", str(mode)],
                                cwd=output, capture_output=True, text=True, timeout=30)
        state = json.loads(report.read_text(encoding="utf-8"))
        assert state["stop_reason"] == reason, (module, result, state)
        if not mode:
            assert result.returncode == 0, (module, result, state)
            assert f"EAX=0x{RESUMED_EAX:08X}" in result.stdout, (module, result, state)
            assert state["call_chain_unmatched_returns"] == 0 and not state["stop_call_chain"], state
            assert [frame["address"] for frame in state["recent_calls"][-2:]] == [BASE + INNER, BASE + OUTER], state
        else:
            assert result.returncode == 1 and not result.stdout, (module, result, state)
            assert message in state["fault"]["message"] and message in result.stderr, (module, result, state)
        if illegal_instruction:
            assert state["thunk_call_count"] == 0, state
            handlers = state["recent_calls"]
            assert [frame["call_site"] for frame in handlers] == ([] if mode == NO_CHAIN else [original_eip] * 2), state
            if mode:
                fault = state["fault"]
                assert fault["eip"] == original_eip and fault["eax"] == ORIGINAL_EAX, fault
                stack_top = state["startup_call_chains"][0]["frames"][0]["esp"]
                assert fault["esp"] == stack_top - (16 if mode == ALL_SEARCH else 0), fault
                assert "0xC000001D" in fault["message"], fault

    if illegal_instruction:
        report = output / "retry.json"
        result = subprocess.run([output / "recompiled.exe", "--bring-up", report, "--arg", str(RETRY),
                                 "--step-limit", "120"], cwd=output, capture_output=True, text=True, timeout=30)
        state = json.loads(report.read_text(encoding="utf-8"))
        assert result.returncode == 1 and state["stop_reason"] == "step_limit", (result, state)
        sites = [frame["call_site"] for frame in state["recent_calls"]]
        assert len(sites) >= 4 and all(site == original_eip for site in sites), state
        assert state["call_chain_unmatched_returns"] == state["thunk_call_count"] == 0, state


def check_duplicate_handler(tool, root):
    manifest = root / "duplicate.json"
    manifest.write_text(json.dumps({"seh_handlers": [INNER, hex(INNER)]}), encoding="utf-8")
    output = root / "duplicate"
    result = subprocess.run([tool, root / "kernel32.dll.exe", "--manifest", manifest,
                             "--build-dir", output, "--emit-only"], cwd=root,
                            capture_output=True, text=True, timeout=30)
    assert result.returncode == 1 and "Duplicate SEH handler RVA" in result.stderr, result
    assert not (output / "generated").exists(), output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    args = parser.parse_args()
    tool = args.tool.resolve()
    with tempfile.TemporaryDirectory(prefix="pirates-seh-") as directory:
        root = Path(directory)
        for module in ("kernel32.dll", "KernelBase.dll"):
            verify(tool, root, module)
        check_duplicate_handler(tool, root)
        illegal_root = root / "illegal-instruction"
        illegal_root.mkdir()
        verify(tool, illegal_root, "kernel32.dll", illegal_instruction=True)
    print("PASS: guest RaiseException and UD2 dispatch, context resume, and unhandled/noncontinuable faults")


if __name__ == "__main__":
    main()
