"""Check small CRT and Win32 imports with one self-checking PE32, in the diagnostic and optionally natively."""

import argparse
import json
from pathlib import Path
import shutil
from struct import pack, pack_into
import subprocess
import sys
from tempfile import TemporaryDirectory

BASE = 0x42000000
TEXT_RVA, DATA_RVA, TEXT_RAW = 0x1000, 0x11000, 0x200
DATA_RAW = TEXT_RAW + DATA_RVA - TEXT_RVA
DATA_SIZE = 0x4000


class Out:
    """A writable guest buffer, with its expected contents after the call."""

    def __init__(self, expected, initial=b""):
        self.expected, self.initial = expected, initial


class At:
    """An expected pointer into one of the call's arguments."""

    def __init__(self, argument, offset=0):
        self.argument, self.offset = argument, offset


ANY = object()
wide = lambda text: text.encode("utf-16le") + b"\0\0"
token = Out(b"one\0two\0\0", b"one, two\0")
CRT, KERNEL, USER = "msvcr71.dll", "kernel32.dll", "user32.dll"
CALLS = [
    *((CRT, "isalpha", (ord(c),), r) for c, r in (("A", 1), ("z", 2), ("5", 0), (" ", 0))),
    *((CRT, "isalnum", (ord(c),), r) for c, r in (("F", 1), ("g", 2), ("5", 4), ("_", 0))),
    *((CRT, "isprint", (ord(c),), r) for c, r in (("A", 1), (" ", 0x40), ("!", 0x10), ("7", 4), ("\t", 0), ("\x7f", 0))),
    *((CRT, "ispunct", (ord(c),), r) for c, r in (("!", 0x10), ("a", 0))),
    *((CRT, "isxdigit", (ord(c),), r) for c, r in (("F", 0x80), ("a", 0x80), ("9", 0x80), ("g", 0))),
    (CRT, "isalpha", (-1,), 0),
    (CRT, "isalpha", (0xE9,), 0),
    *((CRT, "toupper", (v,), r) for v, r in ((ord("q"), ord("Q")), (ord("Q"), ord("Q")), (ord("5"), ord("5")), (0xE9, 0xE9))),
    (CRT, "_strcmpi", (b"Cutlass\0", b"cUTLASS\0"), 0),
    (CRT, "_strcmpi", (b"a\0", b"b\0"), -1),
    (CRT, "_strnicmp", (b"PirateX\0", b"pirateY\0", 6), 0),
    (CRT, "_strnicmp", (b"PirateX\0", b"pirateY\0", 7), -1),
    (CRT, "_strnicmp", (b"b\0", b"A\0", 9), 1),
    (CRT, "_strnicmp", (b"b\0", b"A\0", 0), 0),
    (CRT, "strncat", (Out(b"shipwr\0", b"ship\0zzz"), b"wreck\0", 2), At(0)),
    (CRT, "strncat", (Out(b"ship!\0", b"ship\0zzz"), b"!\0", 9), At(0)),
    (CRT, "_strnset", (Out(b"xxip\0", b"ship\0"), ord("x"), 2), At(0)),
    (CRT, "_strnset", (Out(b"xxxx\0z", b"ship\0z"), ord("x"), 9), At(0)),
    (CRT, "strpbrk", (b"port=42\0", b"#=\0"), At(0, 4)),
    (CRT, "strpbrk", (b"port\0", b"#=\0"), 0),
    (CRT, "strtok", (token, b", \0"), At(0)),
    (CRT, "strtok", (0, b", \0"), At(token, 5)),
    (CRT, "strtok", (0, b", \0"), 0),
    (CRT, "strtok", (0, b", \0"), 0),
    (CRT, "strtok", (Out(b",,\0", b",,\0"), b",\0"), 0),
    *((CRT, "_itoa", (v, Out(r), radix), At(1)) for v, r, radix in (
        (0, b"0\0", 10), (-42, b"-42\0", 10), (-(1 << 31), b"-2147483648\0", 10), (-1, b"ffffffff\0", 16), (5, b"101\0", 2))),
    (CRT, "_splitpath", (rb"C:\dir\sub.x\name.tar.gz" + b"\0", Out(b"C:\0"), Out(b"\\dir\\sub.x\\\0"),
                         Out(b"name.tar\0"), Out(b".gz\0")), ANY),
    (CRT, "_splitpath", (b"plain\0", 0, Out(b"\0", b"z"), Out(b"plain\0"), 0), ANY),
    (CRT, "_makepath", (Out(b"c:dir\\name.ext\0"), b"c\0", b"dir\0", b"name\0", b"ext\0"), ANY),
    (CRT, "_makepath", (Out(b"dir/name.ext\0"), 0, b"dir/\0", b"name\0", b".ext\0"), ANY),
    (CRT, "wcslen", (wide("sloop"),), 5),
    (CRT, "wcslen", (wide(""),), 0),
    (CRT, "wcschr", (wide("a\u20acb"), 0x20AC), At(0, 2)),
    (CRT, "wcschr", (wide("ab"), 0), At(0, 4)),
    (CRT, "wcschr", (wide("ab"), ord("z")), 0),
    (CRT, "wcsncmp", (wide("abcX"), wide("abcY"), 3), 0),
    (CRT, "wcsncmp", (wide("abcX"), wide("abcZ"), 4), -2),
    (CRT, "wcsncmp", (wide("b"), wide("a"), 4), 1),
    (CRT, "_wtoi", (wide(" \t-120x"),), -120),
    (CRT, "_wtoi", (wide("+7"),), 7),
    (CRT, "_wtoi", (wide("x"),), 0),
    *((CRT, "floor", (v,), r) for v, r in ((2.75, 2.0), (-2.25, -3.0), (-0.0, -0.0), (1e300, 1e300))),
    *((CRT, "ceil", (v,), r) for v, r in ((2.25, 3.0), (-2.75, -2.0), (7.0, 7.0))),
    *((CRT, "ldexp", (v, e), r) for v, e, r in ((0.75, 4, 12.0), (-3.0, -1, -1.5), (0.0, 50, 0.0))),
    *((CRT, "modf", (v, Out(pack("<d", w))), r) for v, w, r in ((3.25, 3.0, 0.25), (-3.25, -3.0, -0.25), (5.0, 5.0, 0.0))),
    *((CRT, "_finite", (v,), r) for v, r in ((1.5, 1), (float("inf"), 0), (float("nan"), 0))),
    *((CRT, "_isnan", (v,), r) for v, r in ((1.5, 0), (float("inf"), 0), (float("nan"), 1))),
    *((CRT, "sprintf", (Out(r.encode() + b"\0"), f.encode() + b"\0", *a), len(r)) for f, a, r in (
        ("    Recurse directory %s\n", (b"fx\0",), "    Recurse directory fx\n"),
        ("%d%%|%5d|%-5d|%05d|%+d|% d", (7, -42, -42, -42, 7, 7), "7%|  -42|-42  |-0042|+7| 7"),
        ("%.3d|%5.3d|%05.3d|%.0d|", (7, 7, 7, 0), "007|  007|  007||"),
        ("%u|%i|%hd|%hu", (-1, -1, 0x18000, 0x18000), "4294967295|-1|-32768|32768"),
        ("%x|%X|%08x|%03X|%#x|%#X|%o|%#o", (0xBEEF, 0xBEEF, 0xBEEF, 10, 255, 255, 8, 8),
         "beef|BEEF|0000beef|00A|0xff|0XFF|10|010"),
        ("%p|%c|%3c|%-3c|", (0xBEEF, ord("a"), ord("b"), ord("c")), "0000BEEF|a|  b|c  |"),
        ("%s|%6s|%-6s|%.2s|%.*s|%*d|%*d|", (b"ab\0", b"ab\0", b"ab\0", b"abcd\0", 3, b"abcd\0", 4, 7, -4, 7),
         "ab|    ab|ab    |ab|abc|   7|7   |"),
        ("%s|%.3s|%S|%.2S", (0, 0, wide("wide"), wide("wide")), "(null)|(nu|wide|wi"),
        ("%f|%5.1f|%8.5f|%.0f|%#.0f|%*.*f", (1.5, 2.25, -3.14159265, 2.5, 3.0, 7, 2, 1.005),
         "1.500000|  2.3|-3.14159|3|3.|   1.00"),
        ("%.1f|%.2f|%.3f|%.0f|%.0f|%07.2f|%+.1f", (0.05, 0.125, 9.9995, 0.5, 0.4, -1.5, 0.0),
         "0.1|0.13|9.999|1|0|-001.50|+0.0"),
        ("%.1f|%.1f|%.2f|%.2f", (-0.0, -0.01, 0.004, 0.995), "0.0|-0.0|0.00|1.00"),
        ("%.20f|%.1f", (0.1, 1e22), "0.10000000000000001000|10000000000000000000000.0"),
        ("%g|%g|%g|%g|%g|%#g|%.3g|%G", (100000.0, 1e6, 0.0001, 0.00001, 0.0, 1.5, 1234.5, 1e-10),
         "100000|1e+006|0.0001|1e-005|0|1.50000|1.23e+003|1E-010"),
        ("%e|%.0e|%.2E|%g|%g", (12345.678, 15.0, -0.0, 999999.5, -2.5), "1.234568e+004|2e+001|0.00E+000|1e+006|-2.5"),
    )),
    *((CRT, symbol, arguments, result) for symbol, arguments, result in (
        ("_controlfp", (0x10000, 0x30000), 0x9001F), ("_controlfp", (-1, 0x8001F), 0x9001F),
        ("_controlfp", (0, 0x30000), 0x8001F), ("_controlfp", (0x20000, 0x30000), 0xA001F),
        ("_controlfp", (0x300, 0x300), 0xA031F), ("_controlfp", (0x100, 0x300), 0xA011F),
        ("_control87", (0x200, 0x300), 0xA021F), ("_control87", (0, 0), 0xA021F),
        ("_controlfp", (0x9001F, 0xB001F), 0x9021F), ("_control87", (0x9001F, -1), 0x9001F))),
    *((CRT, "_snprintf", (Out(r, b"\xcc" * 8), n, b"%s\0", b"abcd\0"), v) for r, n, v in (
        (b"abc\xcc", 3, -1), (b"abcd\xcc", 4, 4), (b"abcd\0\xcc", 5, 4))),
    *((CRT, "iswdigit", (v,), r) for v, r in ((ord("7"), 4), (ord("a"), 0), (0xFFFF, 0))),
    *((CRT, "_fpclass", (v,), r) for v, r in ((1.0, 0x100), (-1.0, 8), (0.0, 0x40), (-0.0, 0x20), (float("inf"), 0x200))),
    *((CRT, "sscanf", (text.encode() + b"\0", form.encode() + b"\0", *out), r) for text, form, out, r in (
        ("line = 1.5 , -2 ,3e2, .25x", "line = %f , %f , %f , %f",
         [Out(pack("<f", v)) for v in (1.5, -2, 300, 0.25)], 4),
        ("line = 1.5 ; 2", "line = %f , %f", (Out(pack("<f", 1.5)), Out(b"\xcc" * 4, b"\xcc" * 4)), 1),
        ("0.1 7", "%lf%hd", (Out(pack("<d", 0.1)), Out(b"\7\0\xcc", b"\xcc" * 4)), 2),
        (" -12 0x1F 017 4294967295 ff", "%d%i%i%u%x",
         [Out(pack("<I", v)) for v in (2**32 - 12, 31, 15, 2**32 - 1, 255)], 5),
        ("12345", "%2d%*1d%n%d", (Out(pack("<i", 12)), Out(pack("<i", 3)), Out(pack("<i", 45))), 2),
        ("ab cd]e", "%s %[^]]%c%c", (Out(b"ab\0"), Out(b"cd\0"), Out(b"]"), Out(b"e")), 4),
        ("key=va-l9 x", "%3s=%[a-z-]", (Out(b"key\0"), Out(b"va-l\0")), 2),
        ("", "%d", (0,), -1), ("  ", "%d", (0,), -1), ("x", "%d", (0,), 0), ("", "", (), 0), ("50%", "50%%", (), 0))),
    *((CRT, "swprintf", (Out(wide(r)), wide(f), *a), len(r)) for f, a, r in (
        ("%f|%d", (1.5, -3), "1.500000|-3"),
        ("%s|%S|%5s|%-3d|", (wide("ab"), b"cd\0", wide("xy"), 7), "ab|cd|   xy|7  |"))),
    (CRT, "vswprintf", (Out(wide("7:-1")), wide("%d:%d"), pack("<ii", 7, -1)), 4),
    (CRT, "_callnewh", (16,), 0),
    *((USER, "wsprintfA", (Out(r.encode() + b"\0"), f.encode() + b"\0", *a), len(r)) for f, a, r in (
        ("%s-%d%%|%05u|%lx|%#X|%c", (b"hull\0", -4, 42, 0xBEEF, 0xBEEF, ord("q")), "hull--4%|00042|beef|0XBEEF|q"),
        ("%-4d|%4s|%.2s|%.3d|", (7, b"ab\0", b"xyz\0", 5), "7   |  ab|xy|005|"))),
    *((USER, "MapVirtualKeyA", a, r) for a, r in (
        ((0x1B, 0), 1), ((0x20, 0), 0x39), ((0x0D, 0), 0x1C), ((0x25, 0), 0x4B), ((1, 1), 0x1B), ((0x1C, 1), 0x0D),
        ((0x20, 2), 0x20), ((0x0D, 2), 0x0D), ((0x70, 2), 0))),
    *((USER, "VkKeyScanA", (ord(c),), r) for c, r in ((" ", 0x20), ("\r", 0x0D))),
    ("winmm.dll", "mmioStringToFOURCCA", (b"wave\0", 0), 0x65766177),
    ("winmm.dll", "mmioStringToFOURCCA", (b"ab\0", 0x10), 0x20204241),
    (KERNEL, "lstrcmpiA", (b"Float\0", b"fLOAT\0"), 0),
    (KERNEL, "lstrcmpiA", (b"a\0", b"b\0"), -1),
    (KERNEL, "lstrcmpiA", (b"b\0", 0), 1),
    (KERNEL, "InterlockedIncrement", (Out(pack("<i", 0), pack("<i", -1)),), 0),
    (KERNEL, "InterlockedExchange", (Out(pack("<I", 9), pack("<I", 4)), 9), 4),
    (KERNEL, "InterlockedCompareExchange", (Out(pack("<I", 9), pack("<I", 4)), 9, 4), 4),
    (KERNEL, "InterlockedCompareExchange", (Out(pack("<I", 4), pack("<I", 4)), 9, 5), 4),
    (KERNEL, "CompareFileTime", (pack("<II", 9, 1), pack("<II", 1, 2)), -1),
    (KERNEL, "CompareFileTime", (pack("<II", 9, 2), pack("<II", 1, 2)), 1),
    (KERNEL, "CompareFileTime", (pack("<II", 1, 2), pack("<II", 1, 2)), 0),
    *((KERNEL, "GetFullPathNameA", (p + b"\0", 64, Out(r + b"\0"), 0), len(r)) for p, r in (
        (b"C:/data/./fx\\..\\a.fx", b"C:\\data\\a.fx"), (b"C:\\", b"C:\\"), (b"C:\\..\\a\\\\b", b"C:\\a\\b"))),
    (KERNEL, "GetFullPathNameA", (b"C:\\data\\a.fx\0", 0, 0, 0), 13),
    (KERNEL, "GetFullPathNameA", (b"C:\\data\\a.fx\0", 12, 0, 0), 13),
    (KERNEL, "GetSystemInfo", (Out(pack("<II", 0, 4096), bytes(36)),), ANY),
    (KERNEL, "IsProcessorFeaturePresent", (6,), 1),
    (KERNEL, "IsProcessorFeaturePresent", (7,), 0),
    (KERNEL, "VirtualFree", (1, 0, 0x8000), 0),
    (KERNEL, "GetLastError", (), 487),
    (KERNEL, "VirtualAlloc", (0, 0, 0x2000, 4), 0),
    (KERNEL, "GetLastError", (), 87),
    (KERNEL, "SetLastError", (0x1234,), ANY),
    (KERNEL, "GetLastError", (), 0x1234),
]
# The sandbox's own answers: no desktop, no joystick, no other program's windows and a read-only disk.
keys = bytes(5) + b"\x81\x01\x80" + bytes(248)
SANDBOX_CALLS = [
    (USER, "GetKeyboardState", (Out(bytes(256)),), 1),
    (USER, "SetKeyboardState", (keys,), 1),
    (USER, "GetKeyboardState", (Out(keys),), 1),
    (USER, "GetKeyState", (5,), 0x8001),
    (USER, "FindWindowA", (b"Pirates\0", 0), 0),
    (USER, "IsIconic", (0x1234,), 0),
    (KERNEL, "GetLastError", (), 1400),
    (USER, "ShowWindow", (0x1234, 5), 0),
    (USER, "SetForegroundWindow", (0x1234,), 0),
    (USER, "MoveWindow", (0x1234, 1, 2, 3, 4, 1), 0),
    ("winmm.dll", "joyGetPosEx", (0, pack("<I", 52) + bytes(48)), 167),
    ("ole32.dll", "CoCreateGuid", (Out(pack("<4I", 1, 0x40000000, 0x80, 0)),), 0),
    (KERNEL, "DeleteFileA", (b"stream.txt\0",), 0),
    (KERNEL, "GetLastError", (), 5),
    (KERNEL, "CopyFileA", (b"stream.txt\0", b"copy.txt\0", 0), 0),
    (CRT, "fopen", (b"stream.txt\0", b"w\0"), 0),
]
# Operands load in order, so the last one is ST(0).
X87_CALLS = [
    ("_CIfmod", (5.5, 2.0), 1.5), ("_CIfmod", (-5.5, 2.0), -1.5), ("_CIexp", (0.0,), 1.0),
    ("_CIexp", (1.0,), 2.718281828459045), ("_CIacos", (1.0,), 0.0), ("_CIacos", (0.0,), 1.5707963267948966),
    ("_CIasin", (-1.0,), -1.5707963267948966), ("_CIcosh", (0.0,), 1.0), ("_CIsinh", (0.0,), 0.0),
    ("_CItanh", (100.0,), 1.0), ("_ftol", (2.9,), 2), ("_ftol", (-2.9,), -2), ("_ftol", (5e9,), 5000000000),
    ("_ftol", (-0.5,), 0), ("_ftol", (1e300,), -(1 << 63)),
]


def generate(path, calls):
    """The exit code is zero, or the one-based index of the first failing call."""
    data = bytearray(DATA_SIZE)
    symbols = {}
    for module, symbol, _, _ in calls:
        symbols.setdefault(module, {})[symbol] = None
    symbols[CRT].update(dict.fromkeys(symbol for symbol, _, _ in X87_CALLS))
    # Returning from the entry point leaves the native loader's worker threads alive, so end through the CRT.
    symbols[CRT].update(dict.fromkeys(("exit", "malloc", "__dllonexit", "fopen", "fread", "fseek", "fclose", "fflush")))
    top = 20 * (len(symbols) + 1)

    def place(content, align=4):
        nonlocal top
        top = (top + align - 1) & -align
        offset, top = top, top + len(content)
        assert top <= len(data)
        data[offset:top] = content
        return offset

    iat = {}
    for index, (module, names) in enumerate(symbols.items()):
        table = b"".join(pack("<I", DATA_RVA + place(b"\0\0" + name.encode() + b"\0", 2)) for name in names) + bytes(4)
        lookup, addresses, title = place(table), place(table), place(module.encode() + b"\0")
        pack_into("<5I", data, 20 * index, DATA_RVA + lookup, 0, 0, DATA_RVA + title, DATA_RVA + addresses)
        iat.update({(module, name): BASE + DATA_RVA + addresses + 4 * slot for slot, name in enumerate(names)})

    buffers = {}

    def address(value):
        if isinstance(value, Out):
            if value not in buffers:
                buffers[value] = place(value.initial.ljust(max(len(value.expected), len(value.initial)) + 4, b"\xcc"))
            return BASE + DATA_RVA + buffers[value]
        return BASE + DATA_RVA + place(value)

    scratch = BASE + DATA_RVA + place(bytes(8), 8)
    code = bytearray(b"\x55\x89\xe5")  # push ebp; mov ebp, esp

    def fail_unless_equal(number):
        # je past: push number; call [exit]
        code.extend(b"\x74\x0b\x68" + pack("<I", number) + b"\xff\x15" + pack("<I", iat[CRT, "exit"]))

    for number, (module, symbol, arguments, expected) in enumerate(calls, 1):
        words = []
        pointers = []
        for argument in arguments:
            if isinstance(argument, float):
                words.extend(pack("<d", argument)[i:i + 4] for i in (0, 4))
                pointers.append(None)
            else:
                value = argument if isinstance(argument, int) else address(argument)
                pointers.append(value)
                words.append(pack("<I", value & 0xFFFFFFFF))
        code.extend(b"\x89\xe7")  # mov edi, esp
        for word in reversed(words):
            code.extend(b"\x68" + word)
        code.extend(b"\xff\x15" + pack("<I", iat[module, symbol]))
        if module == CRT or symbol == "wsprintfA":
            code.extend(b"\x81\xc4" + pack("<I", 4 * len(words)))
        code.extend(b"\x39\xfc")  # The stack is balanced for this calling convention.
        fail_unless_equal(number)
        if isinstance(expected, float):
            code.extend(b"\xdd\x1d" + pack("<I", scratch))
            for offset in (0, 4):
                code.extend(b"\x81\x3d" + pack("<I", scratch + offset) + pack("<d", expected)[offset:offset + 4])
                fail_unless_equal(number)
        elif expected is not ANY:
            if isinstance(expected, At):
                owner = expected.argument
                expected = (pointers[owner] if isinstance(owner, int) else address(owner)) + expected.offset
            code.extend(b"\x3d" + pack("<I", expected & 0xFFFFFFFF))
            fail_unless_equal(number)
        if symbol == "strtok":
            continue  # The shared buffer reaches its final contents after the last token.
        for argument in arguments:
            if isinstance(argument, Out):
                for offset, byte in enumerate(argument.expected):
                    code.extend(b"\x80\x3d" + pack("<I", address(argument) + offset) + bytes([byte]))
                    fail_unless_equal(number)
    for number, (symbol, operands, expected) in enumerate(X87_CALLS, len(calls) + 1):
        for operand in (123.0, *operands):  # The first value must survive below the operands.
            code.extend(b"\xdd\x05" + pack("<I", address(pack("<d", operand))))
        code.extend(b"\xff\x15" + pack("<I", iat[CRT, symbol]))
        if isinstance(expected, float):
            code.extend(b"\xdd\x1d" + pack("<I", scratch))
            for offset in (0, 4):
                code.extend(b"\x81\x3d" + pack("<I", scratch + offset) + pack("<d", expected)[offset:offset + 4])
                fail_unless_equal(number)
        else:
            code.extend(b"\x3d" + pack("<q", expected)[:4])
            fail_unless_equal(number)
            code.extend(b"\x81\xfa" + pack("<q", expected)[4:])
            fail_unless_equal(number)
        code.extend(b"\xdd\x1d" + pack("<I", scratch))
        code.extend(b"\x81\x3d" + pack("<I", scratch + 4) + pack("<d", 123.0)[4:])
        fail_unless_equal(number)
    # One region: reserve, commit a page, extend the commit, cross the boundary, then release.
    steps = iter(range(len(calls) + len(X87_CALLS) + 1, len(calls) + len(X87_CALLS) + 90))

    def call(symbol, pushes, comparison, module=KERNEL):
        code.extend(bytes.fromhex(pushes) + b"\xff\x15" + pack("<I", iat[module, symbol]) + bytes.fromhex(comparison))
        fail_unless_equal(next(steps))

    def check(instructions):
        code.extend(bytes.fromhex(instructions))
        fail_unless_equal(next(steps))

    call("VirtualAlloc", "6a04 6800200000 6800000300 6a00", "89c6 85c0 0f94c0 84c0")  # mov esi, eax; eax must be set.
    check("6685f6")  # The region starts on a 64 KiB boundary.
    call("VirtualAlloc", "6a04 6800100000 6800100000 56", "39f0")
    call("VirtualAlloc", "6a04 6800100000 6800100100 8d8600100000 50", "29f0 3d00100000")
    check("83befe0f000000")  # Fresh pages are zero, including across the two commits.
    check("c786fe0f000078563412 81befe0f000078563412")
    check("c686ff1f010007 80beff1f010007")
    call("VirtualFree", "6800800000 6a01 56", "85c0")
    call("GetLastError", "", "83f857")
    call("VirtualFree", "6800800000 6a00 56", "83f801")
    call("VirtualFree", "6800800000 6a00 56", "85c0")
    # The module atexit table starts with one free slot, so the second entry moves it.
    begin, end = (address(Out(b"", bytes(4))) for _ in range(2))
    store = lambda target: b"\xa3" + pack("<I", target)
    hexed = lambda value: pack("<I", value).hex()
    code.extend(b"\x6a\x04\xff\x15" + pack("<I", iat[CRT, "malloc"]) + b"\x59" + store(begin) + store(end))
    for count, function in enumerate((0x1234, 0x5678), 1):
        call("__dllonexit", f"68{hexed(end)} 68{hexed(begin)} 68{hexed(function)}", f"83c40c 3d{hexed(function)}", CRT)
        check(f"a1{hexed(end)} 2b05{hexed(begin)} 83f8{4 * count:02x}")
    check(f"a1{hexed(begin)} 813834120000")
    check("81780478560000")
    # Text streams convert line ends. Binary streams do not.
    name, buffer = address(b"stream.txt\0"), address(Out(b"", bytes(16)))
    for mode, size, tail in ((b"r\0", 5, "a\nbc\n"), (b"rb\0", 7, "a\r\nbc\r\n")):
        code.extend(b"\x68" + pack("<I", address(mode)) + b"\x68" + pack("<I", name) +
                    b"\xff\x15" + pack("<I", iat[CRT, "fopen"]) + bytes.fromhex("83c408 89c6 85c0 0f95c0 3c01"))
        fail_unless_equal(next(steps))
        call("fread", f"56 6a10 6a01 68{hexed(buffer)}", f"83c410 83f8{size:02x}", CRT)
        for offset, character in enumerate(tail):
            check(f"803d{hexed(buffer + offset)}{ord(character):02x}")
        call("fseek", "6a00 6a00 56", "83c40c 85c0", CRT)
        call("fread", f"56 6a01 6a02 68{hexed(buffer)}", "83c410 83f801", CRT)
        call("fclose", "56", "59 85c0", CRT)
    call("fopen", f"68{hexed(address(bytes([114, 0])))} 68{hexed(address(bytes([113, 0])))}", "83c408 85c0", CRT)
    code.extend(b"\x6a\x00\xff\x15" + pack("<I", iat[CRT, "exit"]))
    write_image(path, code, data, len(symbols))


def write_image(path, code, data, module_count):
    """Write a relocation-free PE32 whose import directory starts its data section."""
    assert len(code) <= DATA_RVA - TEXT_RVA and len(data) == DATA_SIZE

    image = bytearray(DATA_RAW + DATA_SIZE)
    image[:2] = b"MZ"
    pack_into("<I", image, 0x3C, 0x80)
    pack_into("<4sHHIIIHH", image, 0x80, b"PE\0\0", 0x14C, 2, 0, 0, 0, 224, 0x0103)
    opt = 0x98
    pack_into("<H", image, opt, 0x10B)
    pack_into("<IIIIII", image, opt + 16, TEXT_RVA, TEXT_RVA, DATA_RVA, BASE, 0x1000, 0x200)
    pack_into("<HHHHHH", image, opt + 40, 4, 0, 0, 0, 4, 0)
    pack_into("<II", image, opt + 56, DATA_RVA + DATA_SIZE, TEXT_RAW)
    pack_into("<H", image, opt + 68, 3)
    pack_into("<IIII", image, opt + 72, 0x100000, 0x1000, 0x100000, 0x1000)
    pack_into("<I", image, opt + 92, 16)
    pack_into("<II", image, opt + 104, DATA_RVA, 20 * (module_count + 1))
    for index, (name, size, rva, raw, flags) in enumerate((
        (b".text", DATA_RVA - TEXT_RVA, TEXT_RVA, TEXT_RAW, 0x60000020),
        (b".data", DATA_SIZE, DATA_RVA, DATA_RAW, 0xC0000040),
    )):
        pack_into("<8sIIIIIIHHI", image, opt + 224 + 40 * index, name, size, rva, size, raw, 0, 0, 0, 0, flags)
    image[TEXT_RAW:TEXT_RAW + len(code)] = code
    image[DATA_RAW:] = data
    path.write_bytes(image)


def describe(code, tested):
    calls = [call[1:] for call in tested] + X87_CALLS
    return calls[code - 1] if 0 < code <= len(calls) else hex(code)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("diagnostic", type=Path)
    parser.add_argument("--native-crt", type=Path)
    # CTest passes an empty argument when no native CRT is configured.
    args = parser.parse_args([value for value in sys.argv[1:] if value])
    with TemporaryDirectory() as temp:
        fixture = Path(temp) / "crt-calls.exe"
        (Path(temp) / "stream.txt").write_bytes(b"a\r\nbc\r\n")
        if args.native_crt:
            generate(fixture, CALLS)
            shutil.copy(args.native_crt, Path(temp) / CRT)
            code = subprocess.run([str(fixture)], cwd=temp, timeout=15).returncode
            assert code == 0, ("native", describe(code, CALLS))
            print(f"PASS: original x86 CRT agrees with all {len(CALLS) + len(X87_CALLS)} expected calls")
        calls = CALLS + SANDBOX_CALLS
        generate(fixture, calls)
        result = subprocess.run([str(args.diagnostic), "--strict-stubs", "--report", str(Path(temp) / "stubs.hpp"),
                                 str(fixture)], capture_output=True, text=True, timeout=30)
        events = [json.loads(line) for line in result.stderr.splitlines() if line.strip()]
        assert [path.name for path in Path(temp).glob("*.txt")] == ["stream.txt"]
        code = events[-1].get("guest_exit_code") if events else None
        assert result.returncode == 0 and code == 0, (describe(code, calls) if code else code, events)
        print(f"PASS: diagnostic matches all {len(calls) + len(X87_CALLS)} CRT and Win32 calls")


if __name__ == "__main__":
    main()
