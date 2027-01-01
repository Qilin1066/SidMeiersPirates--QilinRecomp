"""Record and replay an original PE32 guest with input, timer, and RNG imports."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from copy import deepcopy
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


IMAGE_BASE = 0x42000000
TEXT, IDATA, DATA = 0x1000, 0x2000, 0x3000
COUNTER, MESSAGE, ACCUMULATOR = (IMAGE_BASE + DATA + offset for offset in (0x10, 0x20, 0x40))
SEED, MESSAGE_CODE, WPARAM, LPARAM = 311, 0x402, 0xDEAD, 0x3654
GOLDEN_TRACE = Path(__file__).with_name("x86recomp_replay_golden.json")


def dword(value):
    return struct.pack("<I", value)


def make_target(path, *, windowed=False):
    image = bytearray(0xA00)
    nt, optional = 0x80, 0x98
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 3, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<6I", image, optional + 16, TEXT, TEXT, IDATA, IMAGE_BASE, 0x1000, 0x200)
    struct.pack_into("<2I", image, optional + 56, 0x4000, 0x200)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    struct.pack_into("<2I", image, optional + 104, IDATA, 100)
    sections = ((b".text", TEXT, 0x200, 0x200, 0x60000020),
                (b".idata", IDATA, 0x400, 0x400, 0xC0000040),
                (b".data", DATA, 0x800, 0x200, 0xC0000040))
    for index, (name, rva, raw, size, flags) in enumerate(sections):
        struct.pack_into("<8sIIIIIIHHI", image, optional + 224 + 40 * index,
                         name, size, rva, size, raw, 0, 0, 0, 0, flags)

    user32 = ("CreateWindowExA", "GetMessageA") if windowed else ("PostMessageA", "PeekMessageA")
    imports = (("kernel32.dll", ("QueryPerformanceCounter",)), ("winmm.dll", ("timeGetTime",)),
               ("user32.dll", user32), ("msvcrt.dll", ("srand", "rand")))
    iat = {}
    cursor = 0x150
    for index, (module, names) in enumerate(imports):
        lookup, slots = 0x70 + 0x10 * index, 0xB0 + 0x10 * index
        struct.pack_into("<5I", image, 0x400 + 20 * index, IDATA + lookup, 0, 0, IDATA + cursor, IDATA + slots)
        encoded = module.encode("ascii") + b"\0"
        image[0x400 + cursor:0x400 + cursor + len(encoded)] = encoded
        cursor += len(encoded)
        for slot, name in enumerate(names):
            struct.pack_into("<I", image, 0x400 + lookup + 4 * slot, IDATA + cursor)
            iat[name] = IMAGE_BASE + IDATA + slots + 4 * slot
            encoded = b"\0\0" + name.encode("ascii") + b"\0"
            image[0x400 + cursor:0x400 + cursor + len(encoded)] = encoded
            cursor += len(encoded)

    body = bytearray()

    def call(name, *args):
        for arg in reversed(args):
            body.extend(b"\x68" + dword(arg))  # push imm32
        body.extend(b"\xff\x15" + dword(iat[name]))  # call [IAT]

    def xor_eax(address):
        body.extend(b"\x33\x05" + dword(address))

    def store_eax():
        body.extend(b"\xa3" + dword(ACCUMULATOR))

    if windowed:
        call("CreateWindowExA", 0, 1, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0)
        # GetMessageA(..., guest HWND, WM_SIZE, WM_SIZE), then return the host client dimensions.
        body.extend(b"\x6a\x05\x6a\x05\x50\x68" + dword(MESSAGE))
        body.extend(b"\xff\x15" + dword(iat["GetMessageA"]))
        body.extend(b"\xa1" + dword(MESSAGE + 12) + b"\xc3")
    else:
        call("QueryPerformanceCounter", COUNTER)
        body.extend(b"\xa1" + dword(COUNTER))
        xor_eax(COUNTER + 4)
        store_eax()
        call("timeGetTime")
        xor_eax(ACCUMULATOR)
        store_eax()
        call("PostMessageA", 0, MESSAGE_CODE, WPARAM, LPARAM)
        call("PeekMessageA", MESSAGE, 0, 0, 0, 1)
        for address in (MESSAGE + 4, MESSAGE + 8, MESSAGE + 12, MESSAGE + 16, ACCUMULATOR):
            xor_eax(address)
        store_eax()
        call("srand", SEED)
        body.extend(b"\x83\xc4\x04")  # msvcrt uses cdecl and the caller removes its own argument.
        call("rand")
        xor_eax(ACCUMULATOR)
        store_eax()
        call("rand")
        xor_eax(ACCUMULATOR)
        body.extend(b"\xc3")

    assert len(body) <= 0x200
    image[0x200:0x200 + len(body)] = body
    path.write_bytes(image)


def execute(program, root, *arguments, env=None):
    return subprocess.run([program, *map(str, arguments)], cwd=root, capture_output=True,
                          text=True, timeout=45, env=env)


def eax(result):
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    match = re.search(r"\bEAX=(0x[0-9A-F]+)\b", result.stdout, re.IGNORECASE)
    assert match, result.stdout
    return int(match.group(1), 16)


def read_trace(path):
    trace = json.loads(path.read_text(encoding="utf-8"))
    outcome = trace["outcome"]
    assert trace["version"] == 1 and outcome["exit_code"] == 0 and len(outcome["gpr"]) == 8, trace
    return trace


def assert_events(trace):
    expected = [
        ("timer", "kernel32.dll!QueryPerformanceCounter", [COUNTER]),
        ("timer", "winmm.dll!timeGetTime", []),
        ("input", "user32.dll!PostMessageA", [0, MESSAGE_CODE, WPARAM, LPARAM]),
        ("input", "user32.dll!PeekMessageA", [MESSAGE, 0, 0, 0, 1]),
        ("rng", "msvcrt.dll!srand", [SEED]),
        ("rng", "msvcrt.dll!rand", []),
        ("rng", "msvcrt.dll!rand", []),
    ]
    events = trace["events"]
    assert [(event["kind"], event["api"], event["args"]) for event in events] == expected, events
    assert all(isinstance(event["eax"], int) and isinstance(event["last_error"], int) for event in events), events
    counter = next(write for write in events[0]["writes"] if write["address"] == COUNTER)
    assert len(bytes.fromhex(counter["bytes"])) == 8, counter
    assert events[3]["eax"] == 1, events[3]
    message = next(write for write in events[3]["writes"] if write["address"] == MESSAGE)
    assert struct.unpack_from("<4I", bytes.fromhex(message["bytes"])) == (0, MESSAGE_CODE, WPARAM, LPARAM), message
    assert all(0 <= event["eax"] <= 0x7FFF for event in events[-2:]), events


def assert_divergence(program, root, trace, damage, diagnostic):
    mutated = deepcopy(trace)
    damage(mutated)
    path = root / "mutated.json"
    path.write_text(json.dumps(mutated), encoding="utf-8")
    result = execute(program, root, "--play-trace", path)
    assert result.returncode != 0 and re.search(diagnostic, result.stderr, re.IGNORECASE), result


def verify(tool, root, gpu):
    target = root / "replay fixture.exe"
    make_target(target)
    linked = root / "linked"
    subprocess.run([tool, target, "--build-dir", linked], check=True, timeout=240)
    program, trace_path = linked / "recompiled.exe", root / "trace.json"

    # These authored timer/input values and expected semantics stay fixed across builds.
    golden = read_trace(GOLDEN_TRACE)
    assert_events(golden)
    if gpu:
        replayed = execute(program, root, "--play-trace", GOLDEN_TRACE)
        assert eax(replayed) == golden["outcome"]["gpr"][0], replayed
        assert f"FRAME_HASH={golden['frame']['hash']}" in replayed.stdout, replayed
    else:
        del golden["frame"]
        golden_cpu = root / "golden-cpu.json"
        golden_cpu.write_text(json.dumps(golden), encoding="utf-8")
        assert eax(execute(program, root, "--play-trace", golden_cpu)) == golden["outcome"]["gpr"][0]

    original = eax(execute(program, root, "--record-trace", trace_path))
    trace = read_trace(trace_path)
    assert_events(trace)
    assert eax(execute(program, root, "--play-trace", trace_path)) == original

    assert_divergence(program, root, trace, lambda data: data["events"][0].update(api="kernel32.dll!Sleep"),
                      "trace|replay|diverg")
    assert_divergence(program, root, trace, lambda data: data["events"][0]["args"].__setitem__(0, COUNTER + 4),
                      "trace|replay|diverg")
    assert_divergence(program, root, trace, lambda data: data["events"].append(data["events"][-1]),
                      "trace|replay|diverg")

    def change_counter(data):
        write = next(write for write in data["events"][0]["writes"] if write["address"] == COUNTER)
        value = bytearray.fromhex(write["bytes"])
        value[0] ^= 1
        write["bytes"] = value.hex()

    # A structurally valid output edit changes lifted EAX and must fail the outcome comparison.
    assert_divergence(program, root, trace, change_counter, "outcome|eax|diverg|replay|trace")

    if gpu:
        original_ppm, replay_ppm = root / "original.ppm", root / "replay.ppm"
        original = eax(execute(program, root, "--record-trace", trace_path, "--offscreen", original_ppm))
        trace = read_trace(trace_path)
        frame = trace["frame"]
        assert (frame["width"], frame["height"]) == (64, 64) and re.fullmatch(r"[0-9a-f]{16}", frame["hash"]), frame
        assert original_ppm.read_bytes().startswith(b"P6\n")
        assert eax(execute(program, root, "--play-trace", trace_path, "--offscreen", replay_ppm)) == original
        assert replay_ppm.read_bytes() == original_ppm.read_bytes()
        replayed = execute(program, root, "--play-trace", trace_path)
        assert eax(replayed) == original and f"FRAME_HASH={frame['hash']}" in replayed.stdout, replayed

        def change_frame(data):
            value = str(data["frame"]["hash"])
            data["frame"]["hash"] = ("1" if value[0] == "0" else "0") + value[1:]

        assert_divergence(program, root, trace, change_frame, "frame|hash|offscreen|replay")


def verify_desktop(tool, root):
    target = root / "desktop.exe"
    linked = root / "linked-desktop"
    make_target(target, windowed=True)
    subprocess.run([tool, target, "--build-dir", linked], check=True, timeout=240)
    program = linked / "recompiled.exe"
    env = dict(os.environ)
    env.pop("PIRATES_LINKED_PRESENTATION", None)
    result = execute(program, root, "--vulkan", env=env)
    dimensions = eax(result)
    width, height = dimensions & 0xffff, dimensions >> 16
    assert "Vulkan 1.3 frame presented" in result.stdout and width > 64 and height > 64, result
    print(f"PASS: linked guest received live Vulkan presenter WM_SIZE ({width}x{height})")

    launcher = Path(__file__).resolve().parents[1] / "tools" / "recomp_launcher.py"
    manifest = root / "desktop-launch.json"
    subprocess.run([sys.executable, "-B", launcher, "emit", manifest, "--binary", program,
                    "--data-dir", root, "--display-size", "703", "367", "--frame-cap", "24"],
                   check=True, timeout=45, env=env)
    result = execute(sys.executable, root, "-B", launcher, "run", manifest, "--runtime-config", env=env)
    assert "Vulkan 1.3 frame presented" in result.stdout and eax(result) == ((367 << 16) | 703), result
    env["PIRATES_LINKED_PRESENTATION"] = "703x367@1001"
    result = execute(program, root, "--vulkan", env=env)
    assert result.returncode != 0 and "Invalid PIRATES_LINKED_PRESENTATION" in result.stderr, result
    print("PASS: linked Vulkan configured client size and rejected an invalid frame cap")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("--gpu", action="store_true", help="Render and compare a Vulkan offscreen frame")
    parser.add_argument("--desktop", action="store_true", help="Verify linked guest delivery from a real HWND")
    parser.add_argument("--work-dir", type=Path, help="Parent directory for generated builds")
    options = parser.parse_args()
    tool = options.tool.resolve()
    with tempfile.TemporaryDirectory(prefix="pirates-replay-", dir=options.work_dir) as folder:
        root = Path(folder)
        if options.desktop:
            # Separate generated builds share the tool's development SDK.
            with ThreadPoolExecutor(max_workers=2) as fixtures:
                desktop = fixtures.submit(verify_desktop, tool, root)
                replay = fixtures.submit(verify, tool, root, options.gpu)
                desktop.result()
                replay.result()
        else:
            verify(tool, root, options.gpu)
    print("PASS: input, RNG, and timer record/replay" + (" with Vulkan frame comparison" if options.gpu else ""))


if __name__ == "__main__":
    main()
