"""Check that a visible main window is activated and that its messages reach the guest window procedure."""

import json
from pathlib import Path
from struct import pack, pack_into
import subprocess
import sys
from tempfile import TemporaryDirectory

from pe32_diagnostic_crt_calls_test import BASE, DATA_RVA, DATA_SIZE, TEXT_RVA, write_image

WS_POPUP, WS_VISIBLE = 0x80000000, 0x10000000
IMPORTS = {
    "user32.dll": ("RegisterClassExA", "CreateWindowExA", "PeekMessageA", "DispatchMessageA", "DefWindowProcA",
                   "PostMessageA"),
    "msvcr71.dll": ("exit",),
}
# The fixture folds each message into a hex digit, and adds every DispatchMessage result above bit 20.
ACTIVATION = 0xC67  # WM_ACTIVATEAPP (0x1c), WM_ACTIVATE (6), then WM_SETFOCUS (7).
ACTIVATE_RESULT = 0x42


def generate(path, style, posted=None):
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
    name, message, digits, results = (place(value) for value in (b"PiratesTest\0", bytes(28), bytes(4), bytes(4)))
    window_class = place(bytes(48))

    code = bytearray()
    # stdcall window procedure: digits = digits * 16 + (message & 15).
    code += b"\x8b\x44\x24\x08\x83\xe0\x0f\xc1\x25" + at(digits) + b"\x04\x01\x05" + at(digits)
    code += bytes.fromhex("837c240806 7508 b8") + pack("<I", ACTIVATE_RESULT) + bytes.fromhex("c21000")
    code += bytes.fromhex("ff742410 ff742410 ff742410 ff742410") + call("DefWindowProcA") + bytes.fromhex("c21000")
    entry = len(code)
    pack_into("<IIIII", data, window_class, 48, 0, BASE + TEXT_RVA, 0, 0)
    data[window_class + 40:window_class + 44] = at(name)
    code += b"\x68" + at(window_class) + call("RegisterClassExA")
    code += bytes.fromhex("6a00 6a00 6a00 6a00 6a40 6a40 6a00 6a00 68") + pack("<I", style)
    code += b"\x6a\x00\x68" + at(name) + b"\x6a\x00" + call("CreateWindowExA")
    if posted is not None:
        code += b"\x6a\x00\x6a\x00\x68" + pack("<I", posted) + b"\x50" + call("PostMessageA")
    loop = len(code)
    code += bytes.fromhex("6a01 6a00 6a00 6a00 68") + at(message) + call("PeekMessageA")
    body = b"\x68" + at(message) + call("DispatchMessageA") + b"\x01\x05" + at(results)
    code += b"\x85\xc0\x74" + bytes((len(body) + 2,)) + body
    code += b"\xeb" + pack("<b", loop - len(code) - 2)
    code += b"\xa1" + at(results) + bytes.fromhex("c1e014 0305") + at(digits) + b"\x50" + call("exit")
    write_image(path, code, data, len(IMPORTS))
    image = bytearray(path.read_bytes())
    pack_into("<I", image, 0x98 + 16, TEXT_RVA + entry)
    path.write_bytes(image)


def run(executable, fixture):
    result = subprocess.run([str(executable), "--strict-stubs", "--report", str(fixture.with_suffix(".hpp")),
                             "--max-instructions", "5000", str(fixture)], capture_output=True, text=True, timeout=15)
    return result.returncode, [json.loads(line) for line in result.stderr.splitlines() if line.strip()]


def main():
    executable = Path(sys.argv[1]).resolve(strict=True)
    with TemporaryDirectory() as temp:
        fixture = Path(temp) / "window.exe"
        for style, posted, expected in (
            (WS_POPUP | WS_VISIBLE, None, ACTIVATE_RESULT << 20 | ACTIVATION),
            (WS_POPUP, None, 0),
            (WS_POPUP, 0x401, 1),
        ):
            generate(fixture, style, posted)
            status, events = run(executable, fixture)
            assert (status, events) == (0, [{"event": "execution_complete", "guest_exit_code": expected}]), (
                hex(style), posted, hex(expected), status, events)
        print("PASS: visible windows are activated and posted messages reach the guest window procedure")
        generate(fixture, WS_POPUP, 0x10)
        status, events = run(executable, fixture)
        assert status != 0 and "DefWindowProcA message 0x0010" in events[-1]["detail"], (status, events)
        print("PASS: an unsupported default window action stops with its message number")


if __name__ == "__main__":
    main()
