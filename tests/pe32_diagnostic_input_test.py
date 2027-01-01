"""Check scripted keyboard and mouse input, its rejections, and the PNG writer."""

import json
from pathlib import Path
from struct import pack, pack_into, unpack
import subprocess
import sys
from tempfile import TemporaryDirectory
import zlib

from pe32_diagnostic_crt_calls_test import BASE, DATA_RVA, DATA_SIZE, TEXT_RVA, write_image

IMPORTS = {
    "user32.dll": ("RegisterClassExA", "CreateWindowExA", "GetMessageA", "TranslateMessage", "DispatchMessageA",
                   "DefWindowProcA", "DestroyWindow", "GetKeyState", "GetAsyncKeyState", "GetCursorPos",
                   "ShowWindow", "MoveWindow", "WaitMessage"),
    "kernel32.dll": ("OutputDebugStringA",),
    "msvcr71.dll": ("exit", "sprintf"),
}
WS_POPUP = 0x80000000


def generate(path):
    """Log every retrieved message with the key state, asynchronous A and left button, and the cursor."""
    data = bytearray(DATA_SIZE)
    top = 20 * (len(IMPORTS) + 1)

    def place(content):
        nonlocal top
        offset, top = top, (top + len(content) + 3) & -4
        data[offset:offset + len(content)] = content
        return offset

    iat = {}
    for index, (module, names) in enumerate(IMPORTS.items()):
        table = b"".join(pack("<I", DATA_RVA + place(b"\0\0" + name.encode() + b"\0")) for name in names) + bytes(4)
        lookup, addresses, title = place(table), place(table), place(module.encode() + b"\0")
        pack_into("<5I", data, 20 * index, DATA_RVA + lookup, 0, 0, DATA_RVA + title, DATA_RVA + addresses)
        iat.update({name: BASE + DATA_RVA + addresses + 4 * slot for slot, name in enumerate(names)})
    at = lambda offset: pack("<I", BASE + DATA_RVA + offset)
    call = lambda name: b"\xff\x15" + pack("<I", iat[name])
    name, message, point, text = (place(value) for value in (b"PiratesTest\0", bytes(28), bytes(8), bytes(128)))
    log_format = place(b"%x %x %x shift=%x a=%x left=%x at %d,%d\0")
    window_class = place(bytes(48))

    code = bytearray()
    code += bytes.fromhex("837c240810 750f ff742404") + call("DestroyWindow") + bytes.fromhex("31c0 c21000")
    code += bytes.fromhex("ff742410 ff742410 ff742410 ff742410") + call("DefWindowProcA") + bytes.fromhex("c21000")
    entry = len(code)
    pack_into("<IIIII", data, window_class, 48, 0, BASE + TEXT_RVA, 0, 0)
    data[window_class + 40:window_class + 44] = at(name)
    code += b"\x68" + at(window_class) + call("RegisterClassExA")
    code += bytes.fromhex("6a00 6a00 6a00 6a00 6a40 6a40 6a00 6a00 68") + pack("<I", WS_POPUP)
    code += b"\x6a\x00\x68" + at(name) + b"\x6a\x00" + call("CreateWindowExA")
    # Show the hidden window twice, then move it. The exit code adds both earlier visibilities.
    code += bytes.fromhex("89c6 6a05 56") + call("ShowWindow") + bytes.fromhex("89c3 6a05 56") + call("ShowWindow")
    code += bytes.fromhex("01c3 6a01 6858020000 6820030000 6a14 6a0a 56") + call("MoveWindow") + bytes.fromhex("01c3")
    loop = len(code)
    code += call("WaitMessage")
    code += bytes.fromhex("6a00 6a00 6a00 68") + at(message) + call("GetMessageA")
    body = b"\x68" + at(point) + call("GetCursorPos")
    body += b"\xff\x35" + at(point + 4) + b"\xff\x35" + at(point)
    body += bytes.fromhex("6a01") + call("GetAsyncKeyState") + b"\x50"
    body += bytes.fromhex("6a41") + call("GetAsyncKeyState") + b"\x50"
    body += bytes.fromhex("6a10") + call("GetKeyState") + b"\x50"
    for field in (12, 8, 4):
        body += b"\xff\x35" + at(message + field)
    body += b"\x68" + at(log_format) + b"\x68" + at(text) + call("sprintf") + bytes.fromhex("83c428")
    body += b"\x68" + at(text) + call("OutputDebugStringA")
    body += b"\x68" + at(message) + call("TranslateMessage") + b"\x68" + at(message) + call("DispatchMessageA")
    code += b"\x85\xc0\x0f\x84" + pack("<I", len(body) + 5) + body
    code += b"\xe9" + pack("<i", loop - len(code) - 5)
    code += bytes.fromhex("83c305 53") + call("exit")
    write_image(path, code, data, len(IMPORTS))
    image = bytearray(path.read_bytes())
    pack_into("<I", image, 0x98 + 16, TEXT_RVA + entry)
    path.write_bytes(image)


def run(executable, fixture, *options):
    result = subprocess.run([str(executable), "--strict-stubs", "--report", str(fixture.with_suffix(".hpp")),
                             "--max-instructions", "20000", *map(str, options), str(fixture)],
                            capture_output=True, text=True, timeout=15)
    return result.returncode, [json.loads(line) for line in result.stderr.splitlines() if line.strip()]


SCRIPT = [
    {"ms": 5, "type": "mouse_move", "x": 30, "y": 40},
    {"ms": 5, "type": "button_down", "button": "left"},
    {"ms": 20, "type": "button_up", "button": "left"},
    {"ms": 30, "type": "key_down", "key": "Shift"},
    {"ms": 30, "type": "key_down", "key": "A"},
    {"ms": 31, "type": "key_down", "key": 65},
    {"ms": 40, "type": "key_up", "key": "A"},
    {"ms": 40, "type": "key_up", "key": "Shift"},
    {"ms": 50, "type": "key_down", "key": "Left"},
    {"ms": 51, "type": "key_up", "key": "Left"},
    {"ms": 60, "type": "key_down", "key": "F10"},
    {"ms": 61, "type": "key_up", "key": "F10"},
    {"ms": 70, "type": "wheel", "delta": -120},
    {"ms": 80, "type": "char", "char": "z"},
    {"ms": 90, "type": "quit"},
]
# The window's client area starts at 10, 20 on the screen.
EXPECTED = [
    "3 0 14000a shift=0 a=0 left=0 at 0,0",
    "5 0 2580320 shift=0 a=0 left=0 at 0,0",
    "200 0 28001e shift=0 a=0 left=8001 at 40,60",
    "201 1 28001e shift=0 a=0 left=8000 at 40,60",
    "202 0 28001e shift=0 a=0 left=0 at 40,60",
    "100 10 2a0001 shift=8001 a=8001 left=0 at 40,60",
    "100 41 1e0001 shift=8001 a=8000 left=0 at 40,60",
    "102 41 1e0001 shift=8001 a=8000 left=0 at 40,60",
    "100 41 401e0001 shift=8001 a=8000 left=0 at 40,60",
    "102 41 401e0001 shift=8001 a=8000 left=0 at 40,60",
    "101 41 c01e0001 shift=8001 a=0 left=0 at 40,60",
    "101 10 c02a0001 shift=1 a=0 left=0 at 40,60",
    "100 25 14b0001 shift=1 a=0 left=0 at 40,60",
    "101 25 c14b0001 shift=1 a=0 left=0 at 40,60",
    "104 79 440001 shift=1 a=0 left=0 at 40,60",
    "105 79 c0440001 shift=1 a=0 left=0 at 40,60",
    "20a ff880000 3c0028 shift=1 a=0 left=0 at 40,60",
    "102 7a 1 shift=1 a=0 left=0 at 40,60",
    "10 0 0 shift=1 a=0 left=0 at 40,60",
]


def decode_png(data):
    """Return width, height and RGB rows of an 8-bit RGB PNG, checking every CRC."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    chunks, at = [], 8
    while at < len(data):
        size = unpack(">I", data[at:at + 4])[0]
        kind, body = data[at + 4:at + 8], data[at + 8:at + 8 + size]
        assert unpack(">I", data[at + 8 + size:at + 12 + size])[0] == zlib.crc32(kind + body), kind
        chunks.append((kind, body))
        at += 12 + size
    assert [kind for kind, _ in chunks] == [b"IHDR", b"IDAT", b"IEND"]
    width, height, *rest = unpack(">IIBBBBB", chunks[0][1])
    assert rest == [8, 2, 0, 0, 0]
    raw, stride = zlib.decompress(chunks[1][1]), 3 * width
    assert len(raw) == (stride + 1) * height
    rows, above = [], bytes(stride)
    for y in range(height):
        row = raw[y * (stride + 1):(y + 1) * (stride + 1)]
        assert row[0] == 2
        above = bytes((value + up) & 255 for value, up in zip(row[1:], above))
        rows.append(above)
    return width, height, rows


def test_input(executable, root):
    fixture, script = root / "input.exe", root / "input.jsonl"
    generate(fixture)
    for text in ("\n".join(map(json.dumps, SCRIPT)) + "\n\n", json.dumps(SCRIPT)):
        script.write_text(text, encoding="utf-8")
        status, events = run(executable, fixture, "--input-script", script)
        messages = [event["text"] for event in events if event["event"] == "guest_debug_output"]
        assert (status, messages) == (0, EXPECTED), (status, messages, events[-1])
        complete, summary = events[-2:]
        assert complete == {"event": "execution_complete", "guest_exit_code": 7}, events
        assert summary.pop("instructions_executed") > 0
        assert summary == {"event": "run_summary", "frames_captured": 0, "frames_delivered": 0,
                           "input_events_delivered": len(SCRIPT), "input_events_total": len(SCRIPT),
                           "virtual_elapsed_ns": 90_000_000}, summary

    script.write_text(json.dumps(SCRIPT[:1]), encoding="utf-8")
    status, events = run(executable, fixture, "--input-script", script)
    assert status and any("WaitMessage would wait forever" in event.get("detail", "") for event in events), events
    assert events[-1]["event"] == "run_summary" and events[-1]["input_events_delivered"] == 1, events

    key = {"ms": 1, "type": "key_down", "key": "A"}
    for text, detail in (
        ("", "no events"), ("[]", "no events"), ("{", "event 1"), ("[1]", "event 1: expected an object"),
        (json.dumps([key, {"type": "quit"}]), 'event 2: expected one of "ms" and "frame"'),
        (json.dumps([{**key, "frame": 1}]), 'expected one of "ms" and "frame"'),
        (json.dumps([{**key, "extra": 1}]), "unknown field"),
        (json.dumps([{**key, "type": "tap"}]), 'unknown type "tap"'),
        (json.dumps([{**key, "key": "Any"}]), 'unsupported key "Any"'),
        (json.dumps([{**key, "key": 7}]), "unsupported key 7"),
        (json.dumps([{**key, "ms": -1}]), '"ms" must be an integer'),
        (json.dumps([{**key, "ms": 1.5}]), '"ms" must be an integer'),
        (json.dumps([{"ms": 1, "type": "mouse_move", "x": 40000, "y": 0}]), '"x" must be an integer'),
        (json.dumps([{"ms": 1, "type": "button_down", "button": "x1"}]), "left, right or middle"),
        (json.dumps([{"frame": 1, "type": "quit"}]), "timed by frame require"),
    ):
        script.write_text(text, encoding="utf-8")
        status, events = run(executable, fixture, "--input-script", script)
        assert status == 2 and len(events) == 1 and detail in events[0]["detail"], (text, events)
    for options in (("--capture-every", 2), ("--capture-frames", root / "x"), ("--stop-after-frames", 1),
                    ("--stop-after-frames", 0), ("--input-script", root / "missing")):
        status, events = run(executable, fixture, *options)
        assert status == 2 and events[0]["event"] == "diagnostic_error", (options, events)
    assert not (root / "x").exists()
    print(f"PASS: {len(SCRIPT)} scripted events reach the guest in order, and malformed scripts name the event")


def test_png(writer, root):
    subprocess.run([str(writer), str(root)], check=True, timeout=15)
    for name in ("noisy", "flat"):
        width, height, rows = decode_png((root / f"{name}.png").read_bytes())
        pixels = (root / f"{name}.bgra").read_bytes()
        expected = bytearray(3 * width * height)
        for channel in range(3):
            expected[channel::3] = pixels[2 - channel::4]
        assert b"".join(rows) == expected, name
    assert (root / "flat.png").stat().st_size < 4096
    print("PASS: an independent decoder reads back both PNG images")


def main():
    with TemporaryDirectory() as temp:
        test_input(Path(sys.argv[1]).resolve(strict=True), Path(temp))
        test_png(Path(sys.argv[2]).resolve(strict=True), Path(temp))


if __name__ == "__main__":
    main()
