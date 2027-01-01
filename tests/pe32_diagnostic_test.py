"""Exercise diagnostic IAT tracing with an original synthetic x86 PE32 image."""

import argparse
import ctypes
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

from pe32_diagnostic_input_test import decode_png


IMAGE_BASE = 0x42000000
TEXT_RVA = 0x1000
IDATA_RVA = 0x2000
RELOC_RVA = 0x3000
TEXT_RAW = 0x200
IDATA_RAW = 0x400
RELOC_RAW = 0x600
FIXTURE_IAT = IDATA_RVA + 0x80
KERNEL_IAT = IDATA_RVA + 0xA0
REGISTER_MARKER = 0x12345678
STUB_RETURN = 0x2468ACE0


def fixture(path):
    image = bytearray(0x800)
    nt = 0x80
    optional = nt + 24
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 3, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<IIIIII", image, optional + 16, TEXT_RVA, TEXT_RVA, IDATA_RVA,
                     IMAGE_BASE, 0x1000, 0x200)
    struct.pack_into("<II", image, optional + 56, 0x4000, TEXT_RAW)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    struct.pack_into("<II", image, optional + 104, IDATA_RVA, 60)

    sections = (
        (b".text", TEXT_RVA, TEXT_RAW, 0x60000020),
        (b".idata", IDATA_RVA, IDATA_RAW, 0x40000040),
        (b".reloc", RELOC_RVA, RELOC_RAW, 0x40000040),
    )
    for i, (name, rva, raw, flags) in enumerate(sections):
        struct.pack_into("<8sIIIIIIHHI", image, optional + 224 + 40 * i,
                         name, 0x200, rva, 0x200, raw, 0, 0, 0, 0, flags)

    def idata_string(offset, value):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        return IDATA_RVA + offset

    fixture_name = idata_string(0xB0, b"fixture.dll\0")
    kernel_name = idata_string(0xC0, b"kernel32.dll\0")
    other_name = idata_string(0xD0, b"\0\0Other\0")
    repeated_name = idata_string(0xE0, b"\0\0Repeated\0")
    known_name = idata_string(0xF0, b"\0\0GetLastError\0")
    struct.pack_into("<5I", image, IDATA_RAW, IDATA_RVA + 0x40, 0, 0, fixture_name, FIXTURE_IAT)
    struct.pack_into("<5I", image, IDATA_RAW + 20, IDATA_RVA + 0x60, 0, 0, kernel_name, KERNEL_IAT)
    # Two IAT slots name the same function. The report should aggregate both.
    for offset in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + offset, other_name, repeated_name, repeated_name, 0)
    for offset in (0x60, 0xA0):
        struct.pack_into("<2I", image, IDATA_RAW + offset, known_name, 0)

    code = bytearray(b"\x89\xe5\xb8" + struct.pack("<I", REGISTER_MARKER))  # mov ebp,esp / mov eax,marker
    relocations = []

    def call(slot):
        relocations.append(0x3000 | (len(code) + 2))
        code.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE + slot))

    call(FIXTURE_IAT)
    first_return_rva = TEXT_RVA + len(code)
    for slot in (FIXTURE_IAT + 4, FIXTURE_IAT + 8, FIXTURE_IAT + 4):
        code.extend(b"\x6a\x07")  # push 7
        call(slot)
        code.extend(b"\x3d" + struct.pack("<I", STUB_RETURN))  # cmp eax, configured return value
        code.extend(b"\x74\x02\x0f\x0b")  # je next / ud2
    call(KERNEL_IAT)
    code.extend(b"\x39\xec\x74\x02\x0f\x0b\x31\xc0\xc3")  # cmp esp,ebp / je / ud2 / xor eax,eax / ret
    image[TEXT_RAW:TEXT_RAW + len(code)] = code

    if len(relocations) % 2:
        relocations.append(0)
    block_size = 8 + 2 * len(relocations)
    struct.pack_into("<II", image, optional + 136, RELOC_RVA, block_size)
    struct.pack_into("<II", image, RELOC_RAW, TEXT_RVA, block_size)
    struct.pack_into(f"<{len(relocations)}H", image, RELOC_RAW + 8, *relocations)
    path.write_bytes(image)
    return first_return_rva


def single_module_fixture(path, names, module=b"kernel32.dll"):
    fixture(path)
    image = bytearray(path.read_bytes())
    optional = 0x80 + 24
    struct.pack_into("<I", image, optional + 108, 40)
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)
    image[IDATA_RAW + 0xC0:IDATA_RAW + 0xC1 + len(module)] = module + b"\0"
    struct.pack_into("<5I", image, IDATA_RAW, IDATA_RVA + 0x50, 0, 0, IDATA_RVA + 0xC0, KERNEL_IAT)
    for index, name in enumerate(names):
        offset = 0xE0 + 0x18 * index
        entry = b"\0\0" + name.encode("ascii") + b"\0"
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(entry)] = entry
        for table in (0x50, 0xA0):
            struct.pack_into("<I", image, IDATA_RAW + table + 4 * index, IDATA_RVA + offset)
    return image


def write_kernel_fixture(path, image, code, relocations):
    optional = 0x80 + 24
    image[TEXT_RAW:IDATA_RAW] = bytes(IDATA_RAW - TEXT_RAW)
    image[TEXT_RAW:TEXT_RAW + len(code)] = code
    if len(relocations) % 2:
        relocations.append(0)
    image[RELOC_RAW:] = bytes(len(image) - RELOC_RAW)
    block_size = 8 + 2 * len(relocations)
    struct.pack_into("<II", image, optional + 136, RELOC_RVA, block_size)
    struct.pack_into("<II", image, RELOC_RAW, TEXT_RVA, block_size)
    struct.pack_into(f"<{len(relocations)}H", image, RELOC_RAW + 8, *relocations)
    path.write_bytes(image)


def process_heap_fixture(path):
    names = ("GetProcessHeap", "HeapAlloc", "HeapReAlloc", "HeapFree", "GetLastError")
    image = single_module_fixture(path, names)

    code = bytearray()
    relocations = []

    def call(index):
        relocations.append(0x3000 | (len(code) + 2))
        code.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))

    def expect(condition):
        code.extend(bytes((condition, 2, 0x0F, 0x0B)))  # conditional skip over UD2

    call(0)                                # GetProcessHeap()
    code.extend(b"\x85\xc0")                # test eax,eax
    expect(0x75)
    code.extend(b"\x89\xc6")                # mov esi,eax
    code.extend(b"\x6a\x04\x6a\x08\x56")    # HeapAlloc(heap, HEAP_ZERO_MEMORY, 4)
    call(1)
    code.extend(b"\x85\xc0")
    expect(0x75)
    code.extend(b"\x89\xc3\x83\x3b\x00")    # mov ebx,eax / cmp dword [ebx],0
    expect(0x74)
    code.extend(b"\xc7\x03" + struct.pack("<I", REGISTER_MARKER))
    code.extend(b"\x6a\x08\x53\x6a\x08\x56")  # HeapReAlloc(heap, HEAP_ZERO_MEMORY, block, 8)
    call(2)
    code.extend(b"\x85\xc0")
    expect(0x75)
    code.extend(b"\x89\xc3\x81\x3b" + struct.pack("<I", REGISTER_MARKER))
    expect(0x74)
    code.extend(b"\x83\x7b\x04\x00")        # cmp dword [ebx+4],0
    expect(0x74)
    code.extend(b"\x53\x6a\x00\x56")        # HeapFree(heap, 0, block)
    call(3)
    code.extend(b"\x85\xc0")
    expect(0x75)
    code.extend(b"\x53\x6a\x00\x56")        # The second free must fail.
    call(3)
    code.extend(b"\x85\xc0")
    expect(0x74)
    call(4)
    code.extend(b"\x3d" + struct.pack("<I", 487))  # ERROR_INVALID_ADDRESS
    expect(0x74)

    code.extend(b"\x6a\x04\x6a\x00\x56")    # Allocate another four-byte block.
    call(1)
    code.extend(b"\x85\xc0")
    expect(0x75)
    code.extend(b"\xc6\x40\x04\x00")        # Overwrite the first trailing guard byte.
    code.extend(b"\x50\x6a\x00\x56")        # HeapFree(heap, 0, block)
    call(3)
    code.extend(b"\x85\xc0")
    expect(0x74)
    call(4)
    code.extend(b"\x3d" + struct.pack("<I", 13))  # ERROR_INVALID_DATA
    expect(0x74)
    code.extend(b"\x31\xc0\xc3")

    write_kernel_fixture(path, image, code, relocations)


def main_module_fixture(path):
    image = single_module_fixture(path, ("GetModuleHandleA", "GetLastError"))
    relocations = []
    code = bytearray(b"\x89\xe5\xe8\x00\x00\x00\x00")  # mov ebp,esp / call next
    # Obtain the mapped base independently of GetModuleHandleA, even if relocated.
    code.extend(b"\x5e\x81\xee" + struct.pack("<I", TEXT_RVA + len(code)))  # pop esi / sub esi,RVA
    strings = {
        "module-main": b"mOdUlE-MaIn.ExE\0",
        "kernel32": b"kernel32.dll\0",
        "path": b"subdir\\module-main.exe\0",
    }
    offsets = {}
    cursor = 0x140
    for name, value in strings.items():
        offsets[name] = IDATA_RVA + cursor
        image[IDATA_RAW + cursor:IDATA_RAW + cursor + len(value)] = value
        cursor += len(value)

    def absolute(encoding, rva):
        relocations.append(0x3000 | (len(code) + len(encoding)))
        code.extend(encoding + struct.pack("<I", IMAGE_BASE + rva))

    def expect_equal():
        code.extend(b"\x74\x02\x0f\x0b")  # je next / ud2

    def check_lookup(name, error=None):
        if name is None:
            code.extend(b"\x6a\x00")
        elif name == "invalid-address":
            code.extend(b"\x6a\x01")
        else:
            absolute(b"\x68", offsets[name])  # push offset string
        absolute(b"\xff\x15", KERNEL_IAT)
        code.extend(b"\x39\xf0" if error is None else b"\x85\xc0")  # cmp eax,esi / test eax,eax
        expect_equal()
        if error is not None:
            absolute(b"\xff\x15", KERNEL_IAT + 4)
            code.extend(b"\x3d" + struct.pack("<I", error))
            expect_equal()

    check_lookup(None)
    check_lookup("module-main")
    check_lookup("kernel32", 126)  # ERROR_MOD_NOT_FOUND
    check_lookup("path", 126)
    check_lookup("invalid-address", 998)  # ERROR_NOACCESS
    check_lookup("module-main")
    absolute(b"\xff\x15", KERNEL_IAT + 4)
    code.extend(b"\x3d" + struct.pack("<I", 998))  # Success leaves LastError alone.
    expect_equal()
    code.extend(b"\x39\xec")  # cmp esp,ebp
    expect_equal()
    code.extend(b"\x31\xc0\xc3")  # xor eax,eax / ret
    write_kernel_fixture(path, image, code, relocations)


def crt_app_type_fixture(path, *, invalid_control=False):
    names = ("__set_app_type", "__p__fmode", "__p__commode", "_controlfp")
    image = single_module_fixture(path, names, b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e583ec04"))  # mov ebp,esp / sub esp,4
    code.extend(bytes.fromhex("d93c2466813c247f0374020f0b"))  # fnstcw [esp] / expect 0x037f
    code.extend(bytes.fromhex("0fae1c24813c24801f000074020f0b"))  # stmxcsr [esp] / expect 0x1f80
    code.extend(bytes.fromhex("83c404"))  # add esp,4
    relocations = []
    def call(index):
        code.extend(bytes.fromhex("ff15"))  # call dword ptr [IAT]
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))

    for mode in (1, 2):
        code.extend(bytes.fromhex("b8") + struct.pack("<I", REGISTER_MARKER))
        code.extend(bytes((0x6A, mode)))  # push mode
        call(0)
        code.extend(bytes.fromhex("833c24") + bytes((mode,)))  # cmp dword ptr [esp],mode
        code.extend(bytes.fromhex("74020f0b"))  # je next / ud2
        code.extend(bytes.fromhex("83c40439ec74020f0b"))  # add esp,4 / cmp esp,ebp / je next / ud2
        code.extend(bytes.fromhex("3d") + struct.pack("<I", REGISTER_MARKER))
        code.extend(bytes.fromhex("74020f0b"))  # je next / ud2
    call(1)
    code.extend(bytes.fromhex("81380040000074020f0b"))  # cmp [eax],_O_TEXT / je next / ud2
    code.extend(bytes.fromhex("89c6c70000800000"))  # mov esi,eax / mov [eax],_O_BINARY
    call(2)
    code.extend(bytes.fromhex("39f075020f0b"))  # cmp eax,esi / jne next / ud2
    code.extend(bytes.fromhex("83380074020f0b"))  # cmp [eax],0 / je next / ud2
    code.extend(bytes.fromhex("89c7c70001000000"))  # mov edi,eax / mov [eax],1
    call(1)
    code.extend(bytes.fromhex("39f074020f0b81380080000074020f0b"))  # unchanged address and written mode
    call(2)
    code.extend(bytes.fromhex("39f874020f0b83380174020f0b"))  # unchanged address and written commit mode
    def control_fp(value, mask, expected):
        code.extend(b"\x68" + struct.pack("<I", mask))
        code.extend(b"\x68" + struct.pack("<I", value))
        call(3)
        code.extend(bytes.fromhex("83c4083d") + struct.pack("<I", expected))  # add esp,8 / cmp eax,expected
        code.extend(bytes.fromhex("74020f0b"))

    control_fp(0, 0, 0x0008001F)
    control_fp(0x00010000, 0x00030000 if not invalid_control else 0x0003001F, 0x0009001F)
    control_fp(0, 0, 0x0009001F)
    code.extend(bytes.fromhex("83ec04d93c2466813c247f0274020f0b"))  # sub esp,4 / fnstcw / expect 0x027f
    code.extend(bytes.fromhex("0fae1c24813c24801f000074020f0b"))  # stmxcsr [esp] / expect 0x1f80
    code.extend(bytes.fromhex("83c40439ec74020f0b31c0c3"))  # restore and check esp / xor eax,eax / ret
    write_kernel_fixture(path, image, code, relocations)


def initializer_fixture(path, failure=None):
    image = single_module_fixture(path, ("_initterm", "FixtureStop"), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e583ec1889e6c745fc00000000"))  # ebp=entry esp / reserve table and counter
    relocations = []
    fixups = []
    callbacks = {}

    def set_slot(displacement, label=None):
        code.extend(bytes((0xC7, 0x45, displacement & 0xFF)))  # mov [ebp+disp8],imm32
        if label:
            fixups.append((len(code), label))
        code.extend(b"\0" * 4)

    def run_table(begin, end):
        for displacement in (end, begin):
            code.extend(bytes((0x8D, 0x45, displacement & 0xFF, 0x50)))  # lea eax,[ebp+disp8] / push eax
        code.extend(b"\xff\x15")
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        code.extend(b"\x83\xc4\x08")  # caller cleans two arguments

    def append_digit(digit):
        code.extend(bytes.fromhex("6b45fc0a83c0") + bytes((digit,)) + bytes.fromhex("8945fc"))

    set_slot(-0x18, "invalid" if failure == "target" else "first")
    set_slot(-0x14)
    set_slot(-0x10, "second")
    set_slot(-0x0C, "nested")
    set_slot(-0x08)
    run_table(-0x0C, -0x0C)  # Empty range.
    code.extend(bytes.fromhex("837dfc0074020f0b"))  # empty range did not run an initializer
    run_table(-0x18, -0x1C if failure == "range" else -0x0C)
    code.extend(bytes.fromhex("39f474020f0b837dfc7b74020f0b89ec31c0c3"))  # esp check, counter=123, return
    callbacks["first"] = TEXT_RVA + len(code)
    append_digit(1)
    run_table(-0x0C, -0x04)
    code.append(0xC3)
    callbacks["nested"] = TEXT_RVA + len(code)
    append_digit(2)
    if failure == "import":
        code.extend(b"\xff\x15")
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4))
    if failure == "entry-return":
        code.extend(bytes.fromhex("ff6500"))  # jmp to the saved entry return, bypassing callback continuation
    code.append(0xC3)
    callbacks["second"] = TEXT_RVA + len(code)
    append_digit(3)
    code.append(0xC3)
    callbacks["invalid"] = IDATA_RVA + 0x180
    for offset, label in fixups:
        relocations.append(0x3000 | offset)
        struct.pack_into("<I", code, offset, IMAGE_BASE + callbacks[label])
    write_kernel_fixture(path, image, code, relocations)


def exit_callbacks_fixture(path, mode="cexit"):
    imports = ("_onexit", "_cexit", "exit", "FixtureStop")
    image = single_module_fixture(path, imports, b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e583ec0489e6c745fc00000000"))  # reserve and zero the callback counter
    relocations = []
    fixups = []
    callbacks = {}

    def call(index):
        code.extend(b"\xff\x15")
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))

    def register(label):
        code.append(0xB8)  # mov eax,callback
        fixups.append((len(code), label))
        code.extend(b"\0" * 4)
        code.append(0x50)  # push eax
        call(0)
        code.extend(bytes.fromhex("39042474020f0b83c404"))  # returned pointer matches argument, then caller cleanup

    def append_digit(digit):
        code.extend(bytes.fromhex("6b45fc0a83c0") + bytes((digit,)) + bytes.fromhex("8945fc"))

    if mode == "cexit":
        register("a")
        register("a")
        register("b")
        call(1)
        code.extend(bytes.fromhex("39f474020f0b817dfc0709000074020f0b"))  # same esp, counter=2311
        call(1)
        code.extend(bytes.fromhex("817dfc0709000074020f0b"))  # second drain leaves counter unchanged
        register("a")
        call(1)
        code.extend(bytes.fromhex("817dfc0709000074020f0b89ec31c0c3"))  # registration succeeds after the one drain
    else:
        if mode != "empty":
            register("a")
            register("b")
        if mode == "drained":
            call(1)
            code.extend(bytes.fromhex("817dfce700000074020f0b"))  # counter=231
            register("unexpected")
        status = {"empty": 0, "drained": -9}.get(mode, 100)
        code.extend(b"\x68" + struct.pack("<i", status))
        call(2)
        code.extend(b"\x0f\x0b")  # exit must never resume the cdecl caller
    callbacks["a"] = TEXT_RVA + len(code)
    append_digit(1)
    if mode in ("live", "fault"):
        code.extend(bytes.fromhex("817dfce700000074020f0b"))  # nested C ran before final A
        code.extend(bytes.fromhex("8d46f439c474020f0b"))  # cdecl argument and both return slots remain stacked
        code.extend(bytes.fromhex("c746fc11000000"))  # altering the original argument must not change the exit status
    if mode == "fault":
        call(3)
    code.append(0xC3)
    callbacks["b"] = TEXT_RVA + len(code)
    append_digit(2)
    register("c")
    code.append(0xC3)
    callbacks["c"] = TEXT_RVA + len(code)
    append_digit(3)
    code.append(0xC3)
    callbacks["unexpected"] = TEXT_RVA + len(code)
    code.extend(b"\x0f\x0b")
    for offset, label in fixups:
        relocations.append(0x3000 | offset)
        struct.pack_into("<I", code, offset, IMAGE_BASE + callbacks[label])
    write_kernel_fixture(path, image, code, relocations)


def main_arguments_fixture(path, arguments=(), environment=(), failure=None):
    image = single_module_fixture(path, ("__getmainargs",), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e583ec10c745f0"))  # frame with argc, argv, envp and startupinfo DWORDs
    code.extend(struct.pack("<I", failure == "mode"))
    code.extend(bytes.fromhex("8d4df0516a") + bytes((failure == "wildcard",)))  # startinfo and wildcard
    code.extend(bytes.fromhex("6a01" if failure == "output" else "8d4df451"))  # envp output address
    code.extend(bytes.fromhex("8d4df8518d4dfc51ff15"))  # argv, argc, call through IAT
    relocation = 0x3000 | len(code)
    code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
    code.extend(bytes.fromhex("83c41485c074020f0b8d4df039cc74020f0b"))  # result and cdecl ESP check
    code.extend(bytes.fromhex("837dfc") + bytes((len(arguments) + 1,)) + bytes.fromhex("74020f0b"))
    code.extend(bytes.fromhex("8b75f88b7df48b0680380075020f0b"))  # esi=argv, edi=envp; argv[0] is nonempty

    def check_vector(register, values, offset):
        if register == "argv":
            load, compare = 0x46, 0x7E
        else:
            load, compare = 0x47, 0x7F
        for index, value in enumerate(values, start=offset):
            code.extend(bytes((0x8B, load, index * 4)))  # load EAX from vector[index]
            terminated = value + b"\0"
            tail = 0
            for byte_index in range(0, len(terminated) // 4 * 4, 4):
                code.extend(bytes((0x81, 0x78, byte_index)) + terminated[byte_index:byte_index + 4])
                code.extend(bytes.fromhex("74020f0b"))
                tail = byte_index + 4
            for byte_index in range(tail, len(terminated)):
                code.extend(bytes((0x80, 0x78, byte_index, terminated[byte_index], 0x74, 2, 0x0F, 0x0B)))
        code.extend(bytes((0x83, compare, (offset + len(values)) * 4, 0, 0x74, 2, 0x0F, 0x0B)))

    check_vector("argv", arguments, 1)
    check_vector("envp", environment, 0)
    code.extend(bytes.fromhex("89ec31c0c3"))  # free locals and return zero
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, [relocation])


def argv_accessor_fixture(path):
    image = single_module_fixture(path, ("__p___argv", "__getmainargs"), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e583ec14c745f000000000"))  # reserve CRT output slots, zero startup mode
    relocations = []

    def call(index):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))

    def getmainargs():
        code.extend(bytes.fromhex("8d45f0506a008d45f4508d45f8508d45fc50"))
        call(1)
        code.extend(bytes.fromhex("83c41485c074020f0b"))  # cdecl cleanup and success
        code.extend(bytes.fromhex("837dfc0274020f0b"))  # argc == 2
        code.extend(bytes.fromhex("8b55f8391774020f0b"))  # argv out equals *cell

    call(0)
    code.extend(bytes.fromhex("89c7833f0074020f0b893f"))  # stable cell initially null, then writable
    call(0)
    code.extend(bytes.fromhex("39f874020f0b393874020f0b"))
    getmainargs()
    code.extend(bytes.fromhex("89d68b5e04803b6f74020f0bc60358"))  # retain and change old argv[1]
    code.extend(bytes.fromhex("8b45f48945ec"))  # save envp
    getmainargs()
    code.extend(bytes.fromhex("39f275020f0b8b420439d875020f0b80386f74020f0b803b5874020f0b"))
    code.extend(bytes.fromhex("8b45f43945ec74020f0b8d45ec39c474020f0b89ec31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def memset_fixture(path, *, invalid=False):
    image = single_module_fixture(path, ("memset",), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e56811223344"))  # guest local DWORD with guard bytes
    relocations = []

    def call():
        code.extend(b"\xff\x15")
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))

    code.extend(bytes.fromhex("6a026834120000"))  # fill two bytes with the low byte of 0x1234
    code.extend(bytes.fromhex("6a01" if invalid else "8d4dfd51"))  # null-page probe or unaligned guest address
    call()
    code.extend(bytes.fromhex("83c40c8d4dfd39c874020f0b"))  # returned pointer and caller cleanup
    code.extend(bytes.fromhex("817dfc1134344474020f0b"))  # touched only the two requested bytes
    code.extend(bytes.fromhex("6a006aff6a01"))  # zero count, no guest memory access
    call()
    code.extend(bytes.fromhex("83c40c83f80174020f0b"))  # return the untouched pointer
    code.extend(bytes.fromhex("8d4dfc39cc74020f0b89ec31c0c3"))  # verify cdecl ESP and return
    write_kernel_fixture(path, image, code, relocations)


def command_line_fixture(path, arguments):
    image = single_module_fixture(path, ("GetCommandLineA",))
    expected = subprocess.list2cmdline([str(path.absolute()), *arguments]).encode("mbcs", errors="replace") + b"\0"
    code = bytearray(bytes.fromhex("89e5"))  # preserve the original ESP for a zero-argument stdcall check
    relocations = []

    def call():
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))

    call()
    code.extend(bytes.fromhex("89c389c6bf"))  # EBX = stable pointer, ESI = actual, EDI = expected
    expected_offset = len(code)
    relocations.append(0x3000 | expected_offset)
    code.extend(bytes(4))
    code.extend(bytes.fromhex("b9") + struct.pack("<I", len(expected)))
    code.extend(bytes.fromhex("fcf3a674020f0b"))  # CLD / REPE CMPSB / assert equal
    call()
    code.extend(bytes.fromhex("39d874020f0b39ec74020f0b31c0c3"))  # pointer lifetime, ESP, successful return
    struct.pack_into("<I", code, expected_offset, IMAGE_BASE + TEXT_RVA + len(code))
    code.extend(expected)
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def crt_msize_fixture(path, failure=None):
    image = single_module_fixture(path, ("malloc", "free", "_msize"), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e6"))  # Save entry ESP.
    relocations = []

    def call(slot, argument):
        code.extend(argument + b"\xff\x15")
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + slot * 4))
        code.extend(bytes.fromhex("83c404"))

    def expect_equal():
        code.extend(bytes.fromhex("74020f0b"))

    cases = (13,) if failure else (0, 1, 7, 17, 40, 128)
    for size in cases:
        call(0, b"\x68" + struct.pack("<I", size))
        code.extend(bytes.fromhex("85c075020f0b89c3"))  # Verify EAX, then keep the pointer in EBX.
        if failure == "released":
            call(1, b"\x53")
        elif failure == "guard":
            code.extend(bytes.fromhex("c6430d00"))
        elif size:
            code.extend(bytes.fromhex("c60392"))
        argument = bytes.fromhex("8d430150") if failure == "interior" else b"\x53"
        call(2, argument)
        if failure:
            code.extend(bytes.fromhex("0f0b"))
            break
        code.extend(b"\x3d" + struct.pack("<I", max(1, size)))
        expect_equal()
        if size:
            code.extend(bytes.fromhex("803b92"))
            expect_equal()
        call(1, b"\x53")
    code.extend(bytes.fromhex("39f4"))
    expect_equal()
    code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def crt_heap_fixture(path, failure=None, *, arena_mib=4):
    image = single_module_fixture(path, ("malloc", "free"), b"MSVCR71.dll")
    kernel_lookup, kernel_iat = 0x60, 0xB0
    kernel_name = b"kernel32.dll\0"
    image[IDATA_RAW + 0x140:IDATA_RAW + 0x140 + len(kernel_name)] = kernel_name
    struct.pack_into("<I", image, 0x80 + 24 + 108, 60)  # two descriptors and the terminator
    struct.pack_into("<5I", image, IDATA_RAW + 20, IDATA_RVA + kernel_lookup, 0, 0,
                     IDATA_RVA + 0x140, IDATA_RVA + kernel_iat)
    for index, name in enumerate((b"GetProcessHeap", b"HeapAlloc", b"HeapFree")):
        offset = 0x160 + 0x18 * index
        entry = b"\0\0" + name + b"\0"
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(entry)] = entry
        for table in (kernel_lookup, kernel_iat):
            struct.pack_into("<I", image, IDATA_RAW + table + 4 * index, IDATA_RVA + offset)

    code = bytearray(b"\x89\xe6")  # save entry ESP in ESI
    relocations = []

    def call(slot, arguments=b"", cdecl=False):
        code.extend(arguments + b"\xff\x15")
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))
        if cdecl:
            code.extend(b"\x83\xc4\x04")

    def expect(jump):
        code.extend(bytes((jump, 2, 0x0F, 0x0B)))  # skip UD2 on the expected flags

    def nonzero():
        code.extend(b"\x85\xc0")  # test eax,eax
        expect(0x75)

    def malloc(arguments):
        call(KERNEL_IAT, arguments, cdecl=True)

    def free(arguments):
        call(KERNEL_IAT + 4, arguments, cdecl=True)

    def process_alloc():
        call(IDATA_RVA + kernel_iat)
        nonzero()
        code.extend(b"\x89\xc5")  # save process heap handle in EBP
        call(IDATA_RVA + kernel_iat + 4, b"\x6a\x28\x6a\x00\x55")  # HeapAlloc(ebp,0,40)
        nonzero()
        code.extend(b"\x89\xc7")  # save the Win32 allocation in EDI

    if failure == "foreign":
        process_alloc()
        free(b"\x57")
    elif failure in ("double", "guard"):
        malloc(b"\x6a\x28")
        nonzero()
        code.extend(b"\x89\xc3")  # save the CRT allocation in EBX
        if failure == "guard":
            code.extend(b"\xc6\x43\x28\x00")  # overwrite the first trailing guard byte
        free(b"\x53")
        if failure == "double":
            free(b"\x53")
    else:
        free(b"\x6a\x00")
        malloc(b"\x6a\x00")
        nonzero()
        code.extend(b"\x89\xc3")  # first live zero-sized allocation
        malloc(b"\x6a\x00")
        nonzero()
        code.extend(b"\x39\xd8")  # compare against the first pointer
        expect(0x75)
        free(b"\x50")
        free(b"\x53")

        malloc(b"\x6a\x28")
        nonzero()
        code.extend(b"\x89\xc3\xa8\x07")  # 8-byte alignment
        expect(0x74)
        code.extend(b"\xc6\x03\x34\xc6\x43\x27\x92")  # write first and last payload bytes
        malloc(b"\x6a\xff")  # SIZE_MAX must fail without altering a live allocation
        code.extend(b"\x85\xc0")
        expect(0x74)
        process_alloc()
        code.extend(b"\x39\xdf")  # the Win32 and CRT allocations use disjoint arenas
        expect(0x75)
        call(IDATA_RVA + kernel_iat + 8, b"\x53\x6a\x00\x55")  # HeapFree(ebp,0,ebx) rejects the CRT block
        code.extend(b"\x85\xc0")
        expect(0x74)
        call(IDATA_RVA + kernel_iat + 8, b"\x57\x6a\x00\x55")  # HeapFree(ebp,0,edi) succeeds
        nonzero()
        for check_byte in (b"\x80\x3b\x34", b"\x80\x7b\x27\x92"):
            code.extend(check_byte)
            expect(0x74)
        free(b"\x53")
        malloc(b"\x6a\x28")
        code.extend(b"\x39\xd8")
        expect(0x74)  # the freed CRT block was reclaimed
        free(b"\x50")
        if arena_mib > 4:
            # Enlarging the CRT arena does not increase the separate Win32 heap.
            call(IDATA_RVA + kernel_iat + 4, b"\x68" + struct.pack("<I", 5 * 1024 * 1024) + b"\x6a\x00\x55")
            code.extend(b"\x85\xc0")
            expect(0x74)
        payload_bytes = arena_mib * 1024 * 1024 - 16
        malloc(b"\x68" + struct.pack("<I", payload_bytes))  # fill the CRT arena between both guards
        nonzero()
        code.extend(b"\x89\xc3")
        code.extend(b"\xc6\x83" + struct.pack("<I", payload_bytes - 1) + b"\x92")
        malloc(b"\x6a\x01")
        code.extend(b"\x85\xc0")
        expect(0x74)
        free(b"\x53")

    code.extend(b"\x39\xf4")  # compare current ESP with saved entry ESP
    expect(0x74)
    code.extend(b"\x31\xc0\xc3")
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def memmove_fixture(path, *, invalid=False):
    image = single_module_fixture(path, ("memmove",), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e568050607086801020304"))  # save ESP; local bytes 01 through 08
    relocations = []

    def call_move():
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        code.extend(bytes.fromhex("83c40c"))  # cdecl cleanup

    code.extend(bytes.fromhex("6a05"))
    code.extend(bytes.fromhex("6a01" if invalid else "8d4df851"))  # invalid or lower source
    code.extend(bytes.fromhex("8d4dfa51"))  # overlapping higher destination
    call_move()
    code.extend(bytes.fromhex("8d4dfa39c874020f0b817df80102010274020f0b817dfc0304050874020f0b"))
    code.extend(bytes.fromhex("6a058d4dfa518d4df851"))  # reverse the overlap direction
    call_move()
    code.extend(bytes.fromhex("8d4df839c874020f0b817df80102030474020f0b817dfc0504050874020f0b"))
    code.extend(bytes.fromhex("6a006a016a02"))  # zero length with two inaccessible pointers
    call_move()
    code.extend(bytes.fromhex("83f80274020f0b8d4df839cc74020f0b89ec31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def byte_search_fixture(path, symbol, *, invalid=False):
    image = single_module_fixture(path, (symbol,), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e5687a0000006841804180"))
    relocations = []
    # The stack string is 41 80 41 80 7a 00, so duplicates and the terminator have distinct positions.
    ascii_offset = 2 if symbol == "strrchr" else 0
    high_offset = ascii_offset + 1
    cases = ((0x41, ascii_offset), (0x80, high_offset), (0x180, high_offset), (0xFFFFFF80, high_offset),
             (0x100, 5), (0x42, None))
    for value, offset in cases:
        code.append(0x68)
        code.extend(struct.pack("<I", value))
        code.extend(bytes.fromhex("6a01" if invalid else "8d4df851"))
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        code.extend(bytes.fromhex("83c408"))
        if offset is None:
            code.extend(bytes.fromhex("85c0"))
        else:
            code.extend(bytes((0x8D, 0x4D, (offset - 8) & 0xff)) + bytes.fromhex("39c8"))
        code.extend(bytes.fromhex("74020f0b"))
    code.extend(bytes.fromhex("8d4df839cc74020f0b89ec31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def substring_search_fixture(path, *, invalid=None):
    image = single_module_fixture(path, ("strstr",), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e583ec24"))  # Set up 36 bytes of stack strings.
    relocations = []
    for location, word in (
        (-12, b"Zab\x80"), (-8, b"!ab\x80"), (-4, b"?\0\0\0"),
        (-16, b"ab\0\0"), (-20, b"\0\0\0\0"), (-24, b"ac\0\0"), (-28, b"\x80?\0\0"),
    ):
        code.extend(bytes((0xC7, 0x45, location & 0xff)) + word)
    for haystack, needle, expected in ((-12, -16, 1), (-12, -20, 0), (-12, -24, None),
                                      (-12, -28, 7), (-3, -16, None), (-3, -20, 0)):
        code.extend(bytes.fromhex("6a01") if invalid == "needle" else bytes((0x8D, 0x4D, needle & 0xff, 0x51)))
        code.extend(bytes.fromhex("6a01") if invalid == "haystack" else bytes((0x8D, 0x4D, haystack & 0xff, 0x51)))
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        code.extend(bytes.fromhex("83c408"))
        if expected is None:
            code.extend(bytes.fromhex("85c0"))
        else:
            code.extend(bytes((0x8D, 0x4D, (haystack + expected) & 0xff)) + bytes.fromhex("39c8"))
        code.extend(bytes.fromhex("74020f0b"))
    code.extend(bytes.fromhex("8d4ddc39cc74020f0b89ec31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def stricmp_fixture(path, *, invalid=None):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBC] = b"MSVCR71.dll\0"
    for offset, value in ((0xD0, b"\0\0_stricmp\0"), (0xE0, b"\0\0setlocale\0"),
                          (0x110, b"\0\0CloseHandle\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, IDATA_RVA + 0xE0, 0, 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xF0, IDATA_RVA + 0x110, 0)
    code = bytearray(bytes.fromhex("89e5"))  # Save ESP.
    relocations = []
    strings = {}
    cursor = 0x140

    def push_text(value):
        nonlocal cursor
        code.append(0x68)
        if isinstance(value, int):
            code.extend(struct.pack("<I", value))
            return
        if value not in strings:
            text = value + b"\0"
            assert IDATA_RAW + cursor + len(text) <= RELOC_RAW
            image[IDATA_RAW + cursor:IDATA_RAW + cursor + len(text)] = text
            strings[value] = cursor
            cursor += len(text)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + strings[value]))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect_eax(value):
        code.extend(b"\x3d" + struct.pack("<i", value) + bytes.fromhex("74020f0b"))

    def compare(left, right, value):
        push_text(right)
        push_text(left)
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c408"))  # cdecl argument cleanup
        expect_eax(value)

    def select_locale(text):
        push_text(text)
        code.extend(bytes.fromhex("6a02"))  # LC_CTYPE
        call(FIXTURE_IAT + 4)
        code.extend(bytes.fromhex("83c40885c075020f0b"))  # cdecl cleanup and non-null locale result

    if invalid == "left":
        compare(1, b"valid", 0)
    elif invalid == "right":
        compare(b"valid", 0x10000, 0)
    else:
        kernel = ctypes.windll.kernel32
        locale_code_page = ctypes.create_unicode_buffer(16)
        cp1252 = (kernel.GetACP() == 1252 and
                  kernel.GetLocaleInfoW(kernel.GetUserDefaultLCID(), 0x1004, locale_code_page,
                                        len(locale_code_page)) and locale_code_page.value == "1252")
        code.extend(bytes.fromhex("6a00"))
        call(KERNEL_IAT + 4)  # CloseHandle(NULL) seeds guest LastError with ERROR_INVALID_HANDLE.
        expect_eax(0)
        compare(b"Alpha", b"aLPHa", 0)
        compare(b"a", b"z", -1)
        compare(b"z", b"a", 1)
        compare(b"Z", b"[", 1)
        if cp1252:
            compare(b"\xc9", b"\xe9", -1)
            compare(b"\xff", b"\x80", 1)
        select_locale(b"")
        compare(b"a", b"z", -25)
        compare(b"z", b"a", 25)
        compare(b"Z", b"[", 31)
        compare(b"a", b"az", -122)
        if cp1252:
            compare(b"\xc9", b"\xe9", 0)
            compare(b"\x9f", b"\xff", 0)
            compare(b"\x80", b"\xff", -127)
        select_locale(b"C")
        compare(b"a", b"z", -1)
        call(KERNEL_IAT)
        expect_eax(6)
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # Check cdecl stack and return.
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def dynamic_library_fixture(path, *, mode="lifecycle"):
    image = single_module_fixture(path, ("LoadLibraryA", "GetProcAddress", "FreeLibrary", "GetLastError"))
    code = bytearray(bytes.fromhex("89e5"))  # Save ESP to check stdcall cleanup.
    relocations = []
    strings = {}
    cursor = 0x140
    if mode == "registered_exports":
        # Add one USER32 import so the diagnostic can create its own virtual HWND.
        struct.pack_into("<I", image, 0x80 + 24 + 108, 60)
        struct.pack_into("<5I", image, IDATA_RAW + 20, IDATA_RVA + 0x70, 0, 0, IDATA_RVA + 0xD0, FIXTURE_IAT)
        for table in (0x70, 0x80):
            struct.pack_into("<2I", image, IDATA_RAW + table, IDATA_RVA + 0x140, 0)
        for offset, value in ((0xD0, b"user32.dll\0"), (0x140, b"\0\0CreateWindowExA\0")):
            image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        cursor = 0x160

    def push_text(value):
        nonlocal cursor
        if value not in strings:
            text = value.encode("ascii") + b"\0"
            assert IDATA_RAW + cursor + len(text) <= RELOC_RAW
            image[IDATA_RAW + cursor:IDATA_RAW + cursor + len(text)] = text
            strings[value] = cursor
            cursor += len(text)
        code.append(0x68)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + strings[value]))

    def call(index, iat=KERNEL_IAT):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + iat + 4 * index))

    def expect(comparison, *, equal=True):
        code.extend(comparison)
        code.extend(bytes((0x74 if equal else 0x75, 2, 0x0F, 0x0B)))

    def last_error(value):
        call(3)
        expect(b"\x3d" + struct.pack("<I", value))

    def get_proc(identifier):
        if isinstance(identifier, str):
            push_text(identifier)
        else:
            code.append(0x68)
            code.extend(struct.pack("<I", identifier))
        code.append(0x53)  # EBX holds the initial module token.
        call(1)

    def free(module_register, *, succeeds):
        code.append(module_register)
        call(2)
        expect(bytes.fromhex("85c0"), equal=not succeeds)

    missing = "QilinAuthoredMissingExport"
    if mode == "denied":
        for name in (r"C:\Windows\System32\Wtsapi32.dll", "../wtsapi32.dll", "kernel32.dll"):
            push_text(name)
            call(0)
            expect(bytes.fromhex("85c0"))
            last_error(126)  # ERROR_MOD_NOT_FOUND
    elif mode == "d3d9-disabled":
        push_text("d3d9.dll")
        call(0)
        expect(bytes.fromhex("85c0"))
        last_error(126)
    elif mode == "d3d9-enabled":
        push_text("./d3d9.dll")
        call(0)
        expect(bytes.fromhex("85c0"))
        last_error(126)
        push_text("D3D9.DLL")
        call(0)
        expect(bytes.fromhex("85c0"), equal=False)
        code.extend(bytes.fromhex("89c3"))  # EBX holds the virtual module handle.
        push_text("d3d9.dll")
        call(0)
        expect(bytes.fromhex("39d8"))
        push_text("wtsapi32.dll")
        call(0)
        expect(bytes.fromhex("85c0"), equal=False)
        expect(bytes.fromhex("39d8"), equal=False)
        code.extend(bytes.fromhex("89c7"))
        free(0x57, succeeds=True)  # WTS uses its own handle and reference count.
        get_proc("direct3dcreate9")
        expect(bytes.fromhex("85c0"))
        last_error(127)
        get_proc(65535)
        expect(bytes.fromhex("85c0"))
        last_error(182)
        get_proc("Direct3DCreate9")
        expect(bytes.fromhex("85c0"), equal=False)
        code.extend(bytes.fromhex("89c6"))  # ESI holds the callable factory token.
        free(0x53, succeeds=True)
        get_proc("Direct3DCreate9")
        expect(bytes.fromhex("39f0"))  # The first unload keeps one live reference.

        code.extend(bytes.fromhex("6a1fffd6"))  # Direct3DCreate9(31) rejects the unsupported SDK.
        expect(bytes.fromhex("85c0"))
        code.extend(bytes.fromhex("6a20ffd6"))  # Direct3DCreate9(32) returns a usable guest factory.
        expect(bytes.fromhex("85c0"), equal=False)
        code.extend(bytes.fromhex("89c78b1757ff5210"))  # EDI holds the COM object. Call GetAdapterCount(this).
        expect(bytes.fromhex("83f801"))
        code.extend(bytes.fromhex("8b1757ff5208"))  # Call Release(this) through the guest vtable.
        expect(bytes.fromhex("85c0"))

        free(0x53, succeeds=True)
        get_proc("Direct3DCreate9")
        expect(bytes.fromhex("85c0"))
        last_error(126)  # The final unload invalidates the original module handle.
        push_text("d3d9.dll")
        call(0)
        expect(bytes.fromhex("85c0"), equal=False)
        expect(bytes.fromhex("39d8"), equal=False)  # A reload provides a fresh handle.
        code.extend(bytes.fromhex("89c7"))
        free(0x57, succeeds=True)
    elif mode == "bad_library_pointer":
        code.extend(bytes.fromhex("6a01"))
        call(0)
    elif mode == "bad_export_pointer":
        push_text("wtsapi32.dll")
        call(0)
        expect(bytes.fromhex("85c0"), equal=False)
        code.extend(bytes.fromhex("89c3"))  # mov ebx,eax
        get_proc(0x10000)
    elif mode == "registered_exports":
        push_text("wtsapi32.dll")
        call(0)
        expect(bytes.fromhex("85c0"), equal=False)
        code.extend(bytes.fromhex("89c3"))  # EBX holds the module token.
        register = "WTSRegisterSessionNotification"
        get_proc(register)
        expect(bytes.fromhex("85c0"), equal=False)
        code.extend(bytes.fromhex("89c6"))  # ESI holds the registration procedure.
        get_proc(register)
        expect(bytes.fromhex("39f0"))  # The callable token is stable.
        get_proc("WTSUnRegisterSessionNotification")
        expect(bytes.fromhex("85c0"), equal=False)
        expect(bytes.fromhex("39f0"), equal=False)
        code.extend(bytes.fromhex("89c7"))  # EDI holds the unregistration procedure.

        # CreateWindowExA(0, MAKEINTATOM(1), NULL, 0, 0, 0, 100, 100, NULL, NULL, NULL, NULL).
        code.extend(bytes.fromhex("6a00") * 4 + bytes.fromhex("6a64") * 2 +
                    bytes.fromhex("6a00") * 4 + bytes.fromhex("6a016a00"))
        call(0, FIXTURE_IAT)
        expect(bytes.fromhex("85c0"), equal=False)
        code.append(0x50)  # Keep the guest HWND at [EBP-4].

        def register_for(flags, *, succeeds, valid_window=True):
            code.extend(bytes((0x6A, flags)))
            code.extend(bytes.fromhex("ff75fc" if valid_window else "6a00"))
            code.extend(bytes.fromhex("ffd6"))  # call esi
            expect(bytes.fromhex("85c0"), equal=not succeeds)

        def unregister(*, succeeds):
            code.extend(bytes.fromhex("ff75fcffd7"))  # push [ebp-4]; call edi
            expect(bytes.fromhex("85c0"), equal=not succeeds)

        register_for(2, succeeds=False)
        last_error(87)  # ERROR_INVALID_PARAMETER
        register_for(0, succeeds=False, valid_window=False)
        last_error(87)
        register_for(0, succeeds=True)
        last_error(0)
        register_for(1, succeeds=True)
        unregister(succeeds=True)
        unregister(succeeds=True)
        last_error(0)
        unregister(succeeds=False)
        last_error(2)  # ERROR_FILE_NOT_FOUND
        free(0x53, succeeds=True)
        last_error(2)  # The final module release leaves LastError alone.
        code.extend(bytes.fromhex("83c404"))  # Release the saved HWND slot.
    else:
        for invalid_module, proc_error in ((0, 127), (0x12345678, 126)):
            code.extend(b"\xbb" + struct.pack("<I", invalid_module))  # mov ebx,imm32
            free(0x53, succeeds=False)
            last_error(126)  # ERROR_MOD_NOT_FOUND for null or bogus FreeLibrary handles.
            get_proc(missing)
            expect(bytes.fromhex("85c0"))
            last_error(proc_error)  # Null GetProcAddress uses ERROR_PROC_NOT_FOUND.
        push_text("WTSAPI32.DLL")
        call(0)
        expect(bytes.fromhex("85c0"), equal=False)
        code.extend(bytes.fromhex("89c3"))  # mov ebx,eax
        push_text("wtsapi32.dll")
        call(0)
        expect(bytes.fromhex("39d8"))  # cmp eax,ebx
        last_error(126)  # Loading the recognized DLL preserves the prior LastError.

        get_proc(missing)
        expect(bytes.fromhex("85c0"))
        last_error(127)  # ERROR_PROC_NOT_FOUND
        get_proc(65535)
        expect(bytes.fromhex("85c0"))
        last_error(182)  # ERROR_INVALID_ORDINAL
        free(0x53, succeeds=True)
        last_error(182)
        get_proc(missing)
        expect(bytes.fromhex("85c0"))
        last_error(127)  # The first release leaves one live reference.
        free(0x53, succeeds=True)
        last_error(127)
        get_proc(missing)
        expect(bytes.fromhex("85c0"))
        last_error(126)
        free(0x53, succeeds=False)
        last_error(126)

        push_text("wtsapi32.dll")
        call(0)
        expect(bytes.fromhex("85c0"), equal=False)
        expect(bytes.fromhex("39d8"), equal=False)  # A reload cannot revive the stale handle.
        code.extend(bytes.fromhex("89c6"))  # mov esi,eax
        get_proc(missing)
        expect(bytes.fromhex("85c0"))
        last_error(126)
        free(0x56, succeeds=True)

    expect(bytes.fromhex("39ec"))  # cmp esp,ebp
    code.extend(bytes.fromhex("31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def strncmp_fixture(path, mode):
    stricmp_fixture(path, invalid="left")
    image = bytearray(path.read_bytes())
    for offset, value in ((0xD0, b"\0\0strncmp\0"), (0x140, b"\0"), (0x144, b"abc\0"),
                          (0x148, b"abd\0"), (0x14C, b"z\0"), (0x150, b"\x80\0"),
                          (0x154, b"\xff\0"), (0x158, b"\xc9\0"), (0x15C, b"\xe9\0"),
                          (0x160, b"\x80x\0"), (0x164, b"\x80y\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    # Use the last byte of the mapped image. Inter-section alignment padding remains readable.
    edge = RELOC_RVA - IDATA_RVA + 0xFFF
    image.extend(bytes(RELOC_RAW + 0x1000 - len(image)))
    reloc_header = 0x80 + 24 + 224 + 2 * 40
    struct.pack_into("<I", image, reloc_header + 8, 0x1000)
    struct.pack_into("<I", image, reloc_header + 16, 0x1000)
    code = bytearray(bytes.fromhex("89e56a00"))
    relocations = []

    def push(value, *, relocated=False):
        code.append(0x68)
        if relocated:
            relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", value))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect_eax(result):
        code.extend(b"\x3d" + struct.pack("<i", result) + bytes.fromhex("74020f0b"))

    def compare(left, right, count, result):
        push(count)
        for offset in (right, left):
            if offset >= 0x10000:
                push(offset)
            else:
                push(IMAGE_BASE + IDATA_RVA + offset, relocated=True)
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c40c"))
        expect_eax(result)

    call(KERNEL_IAT + 4)  # Seed LastError without depending on host state.
    expect_eax(0)
    if mode == "ordinary":
        compare(0x10000, 0x10004, 0, 0)
        compare(0x144, 0x148, 2, 0)
        compare(0x144, 0x148, 3, -1)
        compare(0x14C, 0x144, 2, 1)
        compare(0x140, 0x14C, 1, -1)
        compare(0x150, 0x14C, 1, 1)
        compare(0x154, 0x150, 1, 1)
        compare(0x158, 0x15C, 2, -1)
        compare(0x160, 0x164, 1, 0)
        compare(0x160, 0x164, 2, -1)
        push(IMAGE_BASE + IDATA_RVA + 0x140, relocated=True)
        code.extend(bytes.fromhex("6a02"))  # Switch LC_CTYPE to compare native-locale behavior.
        call(FIXTURE_IAT + 4)
        code.extend(bytes.fromhex("83c40885c075020f0b"))
        compare(0x158, 0x15C, 2, -1)
        compare(0x154, 0x150, 1, 1)
    elif mode == "guard-nul":
        compare(edge, edge, 32, 0)
        compare(edge, 0x14C, 32, -1)
    elif mode == "guard-mismatch":
        compare(edge, 0x14C, 32, -1)
        compare(edge, edge, 1, 0)
    elif mode == "guard-equal":
        compare(edge, edge, 2, 0)
    elif mode == "bad-left":
        compare(0x10000, 0x140, 1, 0)
    else:
        assert mode == "bad-right"
        compare(0x140, 0x10004, 1, 0)
    call(KERNEL_IAT)
    expect_eax(6)
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # Verify cdecl stack ownership.
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    image[-1] = 0 if mode == "guard-nul" else ord("a")
    path.write_bytes(image)


def strncpy_fixture(path, mode):
    atoi_fixture(path, invalid=0)
    image = bytearray(path.read_bytes())
    symbol = b"\0\0strncpy\0"
    image[IDATA_RAW + 0xD0:IDATA_RAW + 0xD0 + len(symbol)] = symbol
    for table in (0x40, 0x80):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, 0, 0)
    # The source ends at the last mapped image bytes with no trailing readable padding.
    reloc_header = 0x80 + 24 + 224 + 2 * 40
    image.extend(bytes(RELOC_RAW + 0x1000 - len(image)))
    struct.pack_into("<I", image, reloc_header + 8, 0x1000)
    struct.pack_into("<I", image, reloc_header + 16, 0x1000)
    code = bytearray(bytes.fromhex("89e581ec2010000089e3"))  # mov ebp,esp / sub esp,4128 / mov ebx,esp
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def imm(opcode, value):
        code.extend(opcode + struct.pack("<I", value))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    imm(b"\x68", 0)
    address(bytes.fromhex("ff15"), KERNEL_IAT + 4)  # CloseHandle(NULL) sets guest LastError=6.
    count = {"padding": 4095, "zero": 0, "short-source": 3, "limit": 65537}.get(mode, 2)
    if mode in ("padding", "truncation", "overlap"):
        code.extend(bytes.fromhex("89dfb0a5fc"))  # mov edi,ebx / mov al,0xa5 / cld
        imm(b"\xb9", count + 2)
        code.extend(bytes.fromhex("f3aa"))  # Fill destination and both guards.
    imm(b"\x68", count)
    if mode in ("zero", "unmapped-source"):
        imm(b"\x68", 0x10000)
    elif mode == "overlap":
        code.extend(bytes.fromhex("8d430250"))  # Source starts inside the destination.
    else:
        address(b"\x68", RELOC_RVA + 0xFFE)
    if mode == "readonly-dest":
        address(b"\x68", IDATA_RVA + 0x170)
    elif mode in ("zero", "wrapped-dest"):
        imm(b"\x68", 0x10004 if mode == "zero" else 0xFFFFFFFF)
    else:
        code.extend(bytes.fromhex("8d430150"))  # Destination starts one byte after the first guard.
    address(bytes.fromhex("ff15"), FIXTURE_IAT)
    if mode == "zero":
        expect(b"\x3d" + struct.pack("<I", 0x10004))
    else:
        expect(bytes.fromhex("8d530139d0"))  # cmp eax,ebx+1
    expect(bytes.fromhex("8d54240c39da"))  # cdecl leaves the three original arguments on stack.
    code.extend(bytes.fromhex("83c40c"))
    if mode in ("padding", "truncation"):
        expect(bytes.fromhex("803ba5"))
        expect(bytes.fromhex("80bb") + struct.pack("<IB", count + 1, 0xA5))
        if mode == "padding":
            expect(bytes.fromhex("807b0178"))  # Copied leading 'x'.
            code.extend(bytes.fromhex("8d7b0231c0"))
            imm(b"\xb9", count - 1)
            expect(bytes.fromhex("f3ae"))  # All remaining 4094 bytes are zero.
        else:
            expect(bytes.fromhex("66817b01415a"))  # Exact 'AZ', no NUL or extra write.
    address(bytes.fromhex("ff15"), KERNEL_IAT)
    expect(bytes.fromhex("83f806"))
    expect(bytes.fromhex("39dc"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    image[-2:] = b"x\0" if mode == "padding" else b"AZ"
    path.write_bytes(image)


def file_mapping_fixture(path, mode):
    names = ("CreateFileA", "CreateFileMappingA", "MapViewOfFile", "UnmapViewOfFile", "CloseHandle",
             "GetLastError", "ReadFile")
    image = single_module_fixture(path, names)
    filename = b"mapping-data.bin\0"
    image[IDATA_RAW + 0x180:IDATA_RAW + 0x180 + len(filename)] = filename
    code = bytearray(bytes.fromhex("89e5"))
    relocations = []

    def push(value, *, relocated=False):
        code.append(0x68)
        if relocated:
            relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", value))

    def call(index):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))

    def expect(comparison, *, equal=True):
        code.extend(comparison + bytes((0x74 if equal else 0x75, 2, 0x0F, 0x0B)))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<I", value))

    def seed_error():
        code.extend(bytes.fromhex("6a00"))
        call(4)  # CloseHandle(NULL) seeds ERROR_INVALID_HANDLE.
        expect_eax(0)

    def expect_error(value):
        call(5)
        expect_eax(value)

    def map_view(offset, length, *, succeeds=True):
        push(length)
        push(offset)
        code.extend(bytes.fromhex("6a006a0453"))  # High offset zero, FILE_MAP_READ, EBX mapping handle.
        call(2)
        expect(bytes.fromhex("85c0"), equal=not succeeds)
        if succeeds:
            expect(bytes.fromhex("a9ffff0000"))  # A mapped guest view starts at an allocation-granularity boundary.

    code.extend(bytes.fromhex("6a0068800000006a036a006a01"))
    push(0x80000000)  # GENERIC_READ.
    push(IMAGE_BASE + IDATA_RVA + 0x180, relocated=True)
    call(0)
    expect(bytes.fromhex("83f8ff"), equal=False)
    code.extend(bytes.fromhex("89c3"))  # EBX holds the file handle until it is closed.
    seed_error()
    code.extend(bytes.fromhex("6a006a006a006a026a0053"))  # Anonymous PAGE_READONLY mapping over the whole file.
    call(1)
    expect(bytes.fromhex("85c0"), equal=False)
    code.extend(bytes.fromhex("89c6"))
    expect_error(0)
    if mode == "thunk-write":
        code.extend(bytes.fromhex("89df"))  # Retain the source handle in EDI for the ReadFile check.
    else:
        code.append(0x53)
        call(4)
        expect_eax(1)
    code.extend(bytes.fromhex("89f3"))  # The mapping remains usable after its file handle closes.

    seed_error()
    map_view(0, 4)
    code.extend(bytes.fromhex("89c6"))  # ESI holds the first guest view.
    expect(bytes.fromhex("813e48454144"))
    expect(bytes.fromhex("837e0400"))  # The backing page exposes no file bytes after the requested view.
    expect_error(6)
    if mode == "readonly-write":
        code.extend(bytes.fromhex("c60641"))
    elif mode == "nonexecutable":
        code.extend(bytes.fromhex("ffd6"))
    elif mode == "unmapped-read":
        code.append(0x56)
        call(3)
        expect_eax(1)
        code.extend(bytes.fromhex("8b06"))
    elif mode == "thunk-write":
        code.extend(bytes.fromhex("6a0089e06a00506a015657"))  # ReadFile(EDI, ESI, 1, count, NULL).
        call(6)
        expect_eax(0)
        expect(bytes.fromhex("833c2400"))
        code.extend(bytes.fromhex("83c404"))
        expect_error(998)
        expect(bytes.fromhex("813e48454144"))
        for handle in (0x57, 0x53):
            code.append(handle)
            call(4)
            expect_eax(1)
        code.append(0x56)
        call(3)
        expect_eax(1)
    else:
        assert mode == "valid"
        map_view(0x10000, 0)
        code.extend(bytes.fromhex("89c7"))  # EDI holds the view of the aligned file tail.
        expect(bytes.fromhex("39f7"), equal=False)
        expect(bytes.fromhex("813f5441494c"))
        expect(bytes.fromhex("817f042d454e44"))
        code.append(0x53)
        call(4)
        expect_eax(1)
        expect(bytes.fromhex("813e48454144"))
        expect(bytes.fromhex("817f042d454e44"))
        map_view(0, 4, succeeds=False)
        expect_error(6)
        seed_error()
        for register in (0x56, 0x57):
            code.append(register)
            call(3)
            expect_eax(1)
            expect_error(6)
        code.append(0x57)
        call(3)
        expect_eax(0)
        expect_error(487)
    expect(bytes.fromhex("39ec"))
    code.extend(bytes.fromhex("31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def atoi_fixture(path, *, invalid=None):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBC] = b"MSVCR71.dll\0"
    for offset, value in ((0xD0, b"\0\0atoi\0"), (0xE0, b"\0\0setlocale\0"), (0x110, b"\0\0CloseHandle\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, IDATA_RVA + 0xE0, 0, 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xF0, IDATA_RVA + 0x110, 0)
    code = bytearray(bytes.fromhex("89e5"))
    relocations = []
    cursor = 0x140

    def push_text(value):
        nonlocal cursor
        code.append(0x68)
        if isinstance(value, int):
            code.extend(struct.pack("<I", value))
            return
        text = value + b"\0"
        assert IDATA_RAW + cursor + len(text) <= RELOC_RAW
        image[IDATA_RAW + cursor:IDATA_RAW + cursor + len(text)] = text
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + cursor))
        cursor += len(text)

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect_eax(value):
        code.extend(b"\x3d" + struct.pack("<I", value) + bytes.fromhex("74020f0b"))

    def parse(text, value):
        push_text(text)
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c404"))
        expect_eax(value)

    if invalid is not None:
        parse(invalid, 0)
    else:
        code.extend(bytes.fromhex("6a00"))
        call(KERNEL_IAT + 4)  # Seeds guest LastError with ERROR_INVALID_HANDLE.
        expect_eax(0)
        for text, value in ((b"", 0), (b" \t\n\v\f\r+0042trailing", 42), (b"-27", 0xFFFFFFE5),
                            (b"--3", 0), (b"+ 3", 0), (b"0x42", 0), (b"letters", 0),
                            (b"2147483647", 0x7FFFFFFF), (b"2147483648", 0x80000000),
                            (b"-2147483649", 0x7FFFFFFF), (b"4294967295", 0xFFFFFFFF),
                            (b"4294967296", 0), (b"9223372036854775809x", 1),
                            (b"\xa0+42", 0), (b"\x85+42", 0)):
            parse(text, value)
        kernel = ctypes.windll.kernel32
        locale_code_page = ctypes.create_unicode_buffer(16)
        if (kernel.GetACP() == 1252 and
                kernel.GetLocaleInfoW(kernel.GetUserDefaultLCID(), 0x1004, locale_code_page,
                                      len(locale_code_page)) and locale_code_page.value == "1252"):
            push_text(b"")
            code.extend(bytes.fromhex("6a02"))  # LC_CTYPE.
            call(FIXTURE_IAT + 4)
            code.extend(bytes.fromhex("83c40885c075020f0b"))
            parse(b"\xa0+42", 42)
            parse(b"\x85+42", 0)
        call(KERNEL_IAT)
        expect_eax(6)
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # Cdecl stack remains caller-owned.
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def atof_fixture(path, mode):
    atoi_fixture(path, invalid=0)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xD0:IDATA_RAW + 0xD7] = b"\0\0atof\0"
    code = bytearray(bytes.fromhex("89e583ec20"))  # mov ebp,esp / sub esp,32
    relocations = []
    cursor = 0x140

    def push_text(text):
        nonlocal cursor
        code.append(0x68)
        if isinstance(text, int):
            code.extend(struct.pack("<I", text))
            return
        value = text + b"\0"
        assert IDATA_RAW + cursor + len(value) <= RELOC_RAW
        image[IDATA_RAW + cursor:IDATA_RAW + cursor + len(value)] = value
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + cursor))
        cursor += len(value)

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))  # je next / ud2

    def expect_word(offset, value):
        expect(bytes.fromhex("66817c24") + struct.pack("<BH", offset, value))

    def expect_dword(offset, value):
        expect(bytes.fromhex("817c24") + struct.pack("<BI", offset, value))

    def parse(text, *, check_call=False):
        push_text(text)
        if check_call:
            code.extend(b"\xb8" + struct.pack("<I", REGISTER_MARKER))
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c404"))
        if check_call:
            expect(b"\x3d" + struct.pack("<I", REGISTER_MARKER))
            expect(bytes.fromhex("8d54242039ea"))  # lea edx,[esp+32] / cmp edx,ebp

    def expect_value(text, value):
        parse(text)
        code.extend(bytes.fromhex("dd1c24"))  # fstp qword [esp]
        expect_dword(0, value & 0xFFFFFFFF)
        expect_dword(4, value >> 32)

    def set_native_locale(category):
        push_text(b"")
        code.extend(bytes((0x6A, category)))
        call(FIXTURE_IAT + 4)
        code.extend(bytes.fromhex("83c40885c075020f0b"))  # caller cleanup / assert non-null

    if mode == "ordinary":
        code.extend(bytes.fromhex("6a00"))
        call(KERNEL_IAT + 4)  # CloseHandle(NULL) sets guest LastError to 6.
        for text, value in (
            (b" \r\n\v\f\t+0042.125tail", 0x4045100000000000),
            (b"-123.45xyz", 0xC05EDCCCCCCCCCCD),
            (b"-.125", 0xBFC0000000000000),
            (b"-1.25E-3rest", 0xBF547AE147AE147B),
            (b"1.25d+3rest", 0x4093880000000000),
            (b"4.5e-x", 0x4012000000000000),
            (b"-0.0e+6", 0x8000000000000000),
            (b"-0x1.8p4", 0x8000000000000000),
            (b"-.", 0),
            (b"nan(145)", 0),
            (b"1.7976931348623157e308", 0x7FEFFFFFFFFFFFFF),
        ):
            expect_value(text, value)
        call(KERNEL_IAT)
        expect(b"\x3d" + struct.pack("<I", 6))
    elif mode == "locale":
        kernel = ctypes.windll.kernel32
        locale_id = kernel.GetUserDefaultLCID()
        decimal = ctypes.create_unicode_buffer(8)
        code_page = ctypes.create_unicode_buffer(16)
        expect_value(b"1,5", 0x3FF0000000000000)
        expect_value(b"1.5", 0x3FF8000000000000)
        if kernel.GetLocaleInfoW(locale_id, 0x0E, decimal, len(decimal)) and decimal.value in (".", ","):
            set_native_locale(4)  # LC_NUMERIC.
            separator = decimal.value.encode("ascii")
            expect_value(b"1" + separator + b"5tail", 0x3FF8000000000000)
            expect_value(b"1" + (b"," if separator == b"." else b".") + b"5tail", 0x3FF0000000000000)
            expect_value(b"\xa0" + b"1" + separator + b"5", 0)
            if kernel.GetACP() == 1252 and (
                kernel.GetLocaleInfoW(locale_id, 0x1004, code_page, len(code_page)) and code_page.value == "1252"
            ):
                set_native_locale(2)  # LC_CTYPE independently enables NBSP.
                expect_value(b"\xa0" + b"1" + separator + b"5", 0x3FF8000000000000)
    elif mode == "x87-state":
        code.extend(bytes.fromhex("dbe366c704247f07d92c24"))  # fninit / alternate rounding mode / fldcw
        code.extend(bytes.fromhex("d9e8d9e8d9e0d9e5d93424"))  # fld1 / fld1 / fchs / fxam / fnstenv
        expect_word(4, 0x3600)  # TOP=6, C1 and C2 set by FXAM on negative normal.
        expect_word(8, 0x0FFF)
        parse(b"0.1", check_call=True)
        code.extend(bytes.fromhex("d93424"))  # fnstenv records physical tags and FSW.
        expect_word(0, 0x077F)
        expect_word(4, 0x2C00)  # TOP=5, C1 clear, C2 preserved.
        expect_word(8, 0x03FF)
        code.extend(bytes.fromhex("db3c24"))  # fstp tbyte [esp]
        expect_dword(0, 0xCCCCD000)
        expect_dword(4, 0xCCCCCCCC)
        expect_word(8, 0x3FFB)
        for sentinel in (0xBFF00000, 0x3FF00000):
            code.extend(bytes.fromhex("dd1c24"))
            expect_dword(0, 0)
            expect_dword(4, sentinel)
        parse(b"-0", check_call=True)
        code.extend(bytes.fromhex("d93424"))
        expect_word(8, 0x7FFF)  # Only physical slot seven holds a zero value.
        code.extend(bytes.fromhex("ddd8d93424"))  # fstp st(0) / fnstenv
        expect_word(8, 0xFFFF)
    else:
        if mode == "stack-full":
            code.extend(bytes.fromhex("d9e8") * 8)
        elif mode == "pending-exception":
            code.extend(bytes.fromhex("dbe3d93424"))  # fninit / fnstenv [esp]
            code.extend(bytes.fromhex("668124247e0366c74424048180d92424"))
            # and control,0x037e / set status IE|ES|B / fldenv [esp].
        parse({
            "stack-full": b"1",
            "pending-exception": b"1",
            "overflow": b"1e309",
            "underflow": b"-1e-325",
            "subnormal": b"5e-324",
            "invalid": 0x10000,
        }[mode], check_call=True)
    code.extend(bytes.fromhex("83c420"))
    expect(bytes.fromhex("39ec"))
    code.extend(bytes.fromhex("31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def ci_pow_fixture(path, mode):
    imports = ("_CIpow", "_controlfp") if mode == "normalized-byte" else ("_CIpow",)
    image = single_module_fixture(path, imports, b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e583ec20dbe3"))  # mov ebp,esp / sub esp,32 / fninit
    relocations = []
    data_offset = 0x120

    def absolute(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def load_float(value, *, extended=False):
        nonlocal data_offset
        data = value if extended else struct.pack("<d", value)
        start = IDATA_RAW + data_offset
        image[start:start + len(data)] = data
        absolute(bytes.fromhex("db2d" if extended else "dd05"), IDATA_RVA + data_offset)  # fld tbyte/qword
        data_offset += len(data)

    def expect(instruction):
        code.extend(instruction + bytes.fromhex("74020f0b"))  # je next / ud2

    def expect_word(offset, value):
        expect(bytes.fromhex("66817c24") + struct.pack("<BH", offset, value))

    def expect_dword(offset, value):
        expect(bytes.fromhex("817c24") + struct.pack("<BI", offset, value))

    controls = {"wrap": 0x037F, "normalized-sticky": 0x037F, "control": 0x067F}
    control = controls.get(mode, 0x027F)
    mxcsr = {"sentinels": 0x1FA0, "normalized-sticky": 0x1F84, "mxcsr-control": 0x3F80}.get(mode, 0x1F80)
    code.extend(bytes.fromhex("66c70424") + struct.pack("<H", control) + bytes.fromhex("d92c24"))  # fldcw
    code.extend(bytes.fromhex("c70424") + struct.pack("<I", mxcsr) + bytes.fromhex("0fae1424"))  # ldmxcsr

    sentinels = ()
    if mode == "sentinels":
        sentinels = (16.25, -7.5)
    elif mode == "wrap":
        code.extend(bytes.fromhex("d9f7d9f7"))  # Start at TOP=2 so the exponent is in physical slot seven.
        sentinels = (16.25,)
    for sentinel in sentinels:
        load_float(sentinel)

    operands = {
        "observed": (0.0, 1.0),
        "normalized-byte": (float.fromhex("0x1.010102p-8"), 1.0),
        "normalized-sticky": (float.fromhex("0x1.010102p-1"), 1.0),
        "reciprocal-byte": (float.fromhex("0x1.818183p-7"), 1.0),
        "reciprocal-rounded": (float.fromhex("0x1.818184p-7"), 1.0),
        "reciprocal-endpoint": (float.fromhex("0x1.000000fep+0"), 1.0),
        "signed-zero": (-0.0, 3.0),
        "zero-exponent": (1.5, 0.0),
        "exact-square-root": (4.0, 0.5),
        "wrap": (2.0, -3.0),
        "negative-power": (-2.0, 3.0),
        "inexact-square-root": (2.0, 0.5),
        "nonpower-base": (1.5, 1.0),
        "normalized-other-exponent": (float.fromhex("0x1.010102p-8"), 2.0),
        "negative-fraction": (-2.0, 0.5),
        "overflow": (2.0, 1024.0),
        "underflow": (2.0, -1023.0),
    }
    base, exponent = operands.get(mode, (2.0, 3.0))
    if mode == "wide-operand":
        load_float(struct.pack("<QH", 0x8000000000000001, 0x3FFF), extended=True)
    elif mode not in ("missing-base", "empty"):
        load_float(base)
    if mode != "empty":
        load_float(exponent)
    if mode == "missing-exponent":
        code.extend(bytes.fromhex("ddc0"))  # ffree st(0), leaving the physical base occupied
    if mode in ("sentinels", "pending"):
        code.extend(bytes.fromhex("d93424"))  # fnstenv [esp]
        flags = 0x6704 if mode == "sentinels" else 0xB081
        if mode == "pending":
            code.extend(bytes.fromhex("66c704247e02"))  # Unmask invalid operation.
        code.extend(bytes.fromhex("66c7442404") + struct.pack("<H", flags) + bytes.fromhex("d92424"))
    code.extend(b"\xb8" + struct.pack("<I", REGISTER_MARKER))
    absolute(bytes.fromhex("ff15"), KERNEL_IAT)

    # Native 32-bit MSVCR71 x87 results, with its separately observed sticky-bit behavior.
    results = {
        "observed": ("00000000000000000000", 0x3800, 0x7FFF),
        "normalized-byte": ("0000000000818080f73f", 0x3800, 0x3FFF),
        "normalized-sticky": ("0000000000818080fe3f", 0x3800, 0x3FFF),
        "reciprocal-byte": ("0000000080c1c0c0f83f", 0x3800, 0x3FFF),
        "reciprocal-rounded": ("0000000000c2c0c0f83f", 0x3800, 0x3FFF),
        "reciprocal-endpoint": ("000000007f000080ff3f", 0x3800, 0x3FFF),
        "sentinels": ("00000000000000800240", 0x6D04, 0x03FF),
        "signed-zero": ("00000000000000000080", 0x3800, 0x7FFF),
        "zero-exponent": ("0000000000000080ff3f", 0x3800, 0x3FFF),
        "exact-square-root": ("00000000000000800040", 0x3800, 0x3FFF),
        "wrap": ("0000000000000080fc3f", 0x0000, 0xFFF0),
        "negative-power": ("000000000000008002c0", 0x3800, 0x3FFF),
    }
    if mode in results:
        raw, status, tags = results[mode]
        expect(b"\x3d" + struct.pack("<I", REGISTER_MARKER))
        expect(bytes.fromhex("8d54242039ea"))  # Check cdecl ESP without caller arguments.
        code.extend(bytes.fromhex("d934240fae5c241c"))  # fnstenv [esp] / stmxcsr [esp+28]
        expect_word(0, control)
        expect_word(4, status)
        expect_word(8, tags)
        precision = mode.startswith(("normalized-", "reciprocal-"))
        expect_dword(28, mxcsr | (0x20 if precision else 0))
        if mode == "normalized-byte":
            code.extend(bytes.fromhex("6a006a00"))  # Query _controlfp with the native PE flag set.
            absolute(bytes.fromhex("ff15"), KERNEL_IAT + 4)
            code.extend(bytes.fromhex("83c408"))
            expect(b"\x3d" + struct.pack("<I", 0x0009001F))
            code.extend(bytes.fromhex("0fae5c241c"))
            expect_dword(28, 0x1FA0)
        code.extend(bytes.fromhex("db3c24"))  # fstp tbyte [esp]
        lo, hi, sign_and_exponent = struct.unpack("<IIH", bytes.fromhex(raw))
        expect_dword(0, lo)
        expect_dword(4, hi)
        expect_word(8, sign_and_exponent)
        for sentinel in reversed(sentinels):
            code.extend(bytes.fromhex("dd1c24"))  # fstp qword [esp]
            lo, hi = struct.unpack("<II", struct.pack("<d", sentinel))
            expect_dword(0, lo)
            expect_dword(4, hi)
        code.extend(bytes.fromhex("d93424"))
        expect_word(8, 0xFFFF)
    code.extend(bytes.fromhex("83c42031c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW and IDATA_RAW + data_offset <= RELOC_RAW
    write_kernel_fixture(path, image, code, relocations)


def qsort_fixture(path, mode):
    fixture(path)
    image = bytearray(path.read_bytes())
    module = b"MSVCR71.dll\0"
    name = b"\0\0qsort\0"
    close = b"\0\0CloseHandle\0"
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xB0 + len(module)] = module
    image[IDATA_RAW + 0xD0:IDATA_RAW + 0xD0 + len(name)] = name
    image[IDATA_RAW + 0x110:IDATA_RAW + 0x110 + len(close)] = close
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, 0, 0, 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xF0, IDATA_RVA + 0x110, 0)
    sections = 0x80 + 24 + 224
    struct.pack_into("<I", image, sections + 40 + 36, 0xC0000040)  # Writable call counter in .idata.

    source = RELOC_RVA + 0x100
    counter = IDATA_RVA + 0x140
    width = 3 if mode == "odd-width" else 4
    count = 9 if mode == "odd-width" else 72
    records = [
        bytes(((row * 23 + 7) % 13, row, row ^ 0x55, row ^ 0xA3))[:width]
        for row in range(count)
    ]
    records[-1] = records[0]  # Exact repeated record exercises a true equal comparison.
    original = b"".join(records)
    expected = b"".join(sorted(records))
    size = len(original)
    positive = mode in ("ordinary", "odd-width")
    noop = mode in ("empty", "singleton", "zero-width")
    code = bytearray(bytes.fromhex("89e581ec8001000089e3"))  # mov ebp,esp / sub esp,384 / mov ebx,esp
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def immediate(opcode, value):
        code.extend(opcode + struct.pack("<I", value))

    def expect(comparison, branch=b"\x74"):
        code.extend(comparison + branch + b"\x02\x0f\x0b")

    if positive or noop:
        code.extend(bytes.fromhex("6a00"))
        address(bytes.fromhex("ff15"), KERNEL_IAT + 4)  # CloseHandle(NULL), sets LastError=6.
    if positive:
        code.extend(bytes.fromhex("8d4301"))  # lea eax,[ebx+1]
        address(b"\xa3", counter + 4)  # mov [record_begin],eax
        immediate(b"\x05", size)  # add eax,byte_count
        address(b"\xa3", counter + 8)  # mov [record_end],eax
        code.extend(bytes.fromhex("c603a5"))
        code.extend(bytes.fromhex("c683") + struct.pack("<IB", 1 + size, 0x5A))
        address(b"\xbe", source)  # mov esi,source
        code.extend(bytes.fromhex("8d7b01fc"))  # lea edi,[ebx+1] / cld
        immediate(b"\xb9", size)
        code.extend(bytes.fromhex("f3a4"))  # rep movsb

    # qsort's comparator pointer must refer to code in this image.
    comparator_fixup = None
    if noop:
        immediate(b"\x68", 0)
        count = {"empty": 0, "singleton": 1, "zero-width": 2}[mode]
    elif mode == "nx-comparator":
        address(b"\x68", counter)
        count = 2
    else:
        comparator_fixup = len(code) + 1
        address(b"\x68", TEXT_RVA)
        if mode not in ("ordinary", "odd-width"):
            count = {"overflow-count": 1025}.get(mode, 2)
    if mode == "zero-width":
        width = 0
    elif mode == "overflow-size":
        width = 0x80001
    immediate(b"\x68", width)
    immediate(b"\x68", count)
    if mode == "read-only":
        address(b"\x68", source)
    elif mode == "wrapped":
        immediate(b"\x68", 0xFFFFFFFC)
    elif noop:
        immediate(b"\x68", 0)
    else:
        code.extend(bytes.fromhex("8d430150"))  # lea eax,[ebx+1] / push eax
    immediate(b"\xb8", REGISTER_MARKER)
    address(bytes.fromhex("ff15"), FIXTURE_IAT)
    expect(b"\x3d" + struct.pack("<I", REGISTER_MARKER))
    expect(bytes.fromhex("8d54241039da"))  # lea edx,[esp+16] / cmp edx,ebx
    code.extend(bytes.fromhex("83c410"))
    expect(bytes.fromhex("39dc"))  # cmp esp,ebx
    if positive:
        expect(bytes.fromhex("803ba5"))
        expect(bytes.fromhex("80bb") + struct.pack("<IB", 1 + size, 0x5A))
        address(bytes.fromhex("833d"), counter)  # cmp dword [counter],0 / jne
        code.extend(bytes.fromhex("0075020f0b"))
        address(b"\xbe", source + size)  # mov esi,expected
        code.extend(bytes.fromhex("8d7b01fc"))
        immediate(b"\xb9", size)
        expect(bytes.fromhex("f3a6"))  # repe cmpsb
    if positive or noop:
        address(bytes.fromhex("ff15"), KERNEL_IAT)
        expect(b"\x3d" + struct.pack("<I", 6))
    code.extend(bytes.fromhex("89ec31c0c3"))

    if comparator_fixup is not None:
        struct.pack_into("<I", code, comparator_fixup, IMAGE_BASE + TEXT_RVA + len(code))
        if mode == "wrong-cleanup":
            code.extend(bytes.fromhex("31c0c20800"))  # Wrong stdcall-style ret 8.
        else:
            address(bytes.fromhex("ff15"), KERNEL_IAT)  # Nested import while the comparator is active.
            if positive:
                expect(b"\x3d" + struct.pack("<I", 6))
            address(bytes.fromhex("ff05"), counter)  # inc dword [counter]
            code.extend(bytes.fromhex("8b4c24048b542408"))  # mov ecx,[esp+4] / mov edx,[esp+8]
            if positive:
                for comparison in (bytes.fromhex("3b0d"), bytes.fromhex("3b15")):
                    address(comparison, counter + 4)
                    code.extend(bytes.fromhex("73020f0b"))  # jae lower bound / ud2
                    address(comparison, counter + 8)
                    code.extend(bytes.fromhex("72020f0b"))  # jb upper bound / ud2
            code.extend(bytes.fromhex("0fb6013a0275070fb641013a4201"))
            # Compare key and then row byte, return sign in EAX while preserving nonvolatile registers.
            code.extend(bytes.fromhex("0f97c10f92c20fb6c10fb6d229d0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    image.extend(bytes(RELOC_RAW + 0x400 - len(image)))
    struct.pack_into("<I", image, sections + 80 + 8, 0x400)
    struct.pack_into("<I", image, sections + 80 + 16, 0x400)
    image[RELOC_RAW + 0x100:RELOC_RAW + 0x100 + 2 * size] = original + expected
    path.write_bytes(image)


def ctype_fixture(path, symbol, *, outside_domain=None):
    atoi_fixture(path, invalid=0)
    image = bytearray(path.read_bytes())
    for offset, value in ((0xD0, b"\0\0" + symbol.encode("ascii") + b"\0"), (0x140, b"\0"), (0x144, b"C\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    code = bytearray(bytes.fromhex("89e56a00"))
    relocations = []

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def classify(character, result):
        code.append(0x68)
        code.extend(struct.pack("<i", character))
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c404"))
        expect(bytes((0x83, 0xF8, result)))

    def select_locale(offset):
        code.append(0x68)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + offset))
        code.extend(bytes.fromhex("6a02"))
        call(FIXTURE_IAT + 4)
        code.extend(bytes.fromhex("83c40885c075020f0b"))

    call(KERNEL_IAT + 4)  # CloseHandle(NULL) sets guest LastError to 6.
    expect(bytes.fromhex("83f800"))
    if outside_domain is not None:
        classify(outside_domain, 0)
    else:
        code.extend(bytes.fromhex("31db"))
        loop = len(code)
        code.append(0x53)  # Classify all 256 unsigned bytes in the C locale.
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c404"))
        if symbol == "isdigit":
            code.extend(bytes.fromhex("89da83ea3083fa090f96c20fb6d2c1e202"))  # 4 * ('0' <= character <= '9')
        else:
            # 8 * (9 <= character <= 13 or character == 32)
            code.extend(bytes.fromhex("89da83ea0983fa040f96c283fb200f94c108ca0fb6d2c1e203"))
        expect(bytes.fromhex("39d0"))
        code.extend(bytes.fromhex("4381fb0001000075"))
        code.extend(struct.pack("<b", loop - len(code) - 1))
        for character in (-1, -128, -96, -2):
            classify(character, 0)

        kernel = ctypes.windll.kernel32
        locale_code_page = ctypes.create_unicode_buffer(16)
        if (kernel.GetACP() == 1252 and
                kernel.GetLocaleInfoW(kernel.GetUserDefaultLCID(), 0x1004, locale_code_page,
                                      len(locale_code_page)) and locale_code_page.value == "1252"):
            select_locale(0x140)
            if symbol == "isdigit":
                cases = ((-1, 0), (-78, 4), (0x2F, 0), (0x30, 4), (0x39, 4), (0x3A, 0),
                         (0xA0, 0), (0xB2, 4), (0xB3, 4), (0xB9, 4), (0xFF, 0))
                ansi_only = 0xB2
            else:
                cases = ((-1, 0), (-96, 8), (8, 0), (9, 8), (13, 8), (14, 0), (32, 8), (0x3B, 0),
                         (0x85, 0), (0xA0, 8), (0xFF, 0))
                ansi_only = 0xA0
            for character, result in cases:
                classify(character, result)
            select_locale(0x144)
            classify(ansi_only, 0)
    call(KERNEL_IAT)
    expect(bytes.fromhex("83f806"))
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # Verify cdecl cleanup and return.
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def tolower_fixture(path):
    atoi_fixture(path, invalid=0)
    image = bytearray(path.read_bytes())
    for offset, value in ((0xD0, b"\0\0tolower\0"), (0x140, b"\0"), (0x144, b"C\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    code = bytearray(bytes.fromhex("89e56a00"))
    relocations = []

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<i", value))

    def convert(character, result):
        code.extend(b"\x68" + struct.pack("<i", character))
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c404"))
        expect_eax(result)

    def select_locale(offset):
        code.append(0x68)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + offset))
        code.extend(bytes.fromhex("6a02"))
        call(FIXTURE_IAT + 4)
        code.extend(bytes.fromhex("83c40885c075020f0b"))

    call(KERNEL_IAT + 4)  # CloseHandle(NULL) seeds LastError.
    expect_eax(0)
    code.extend(bytes.fromhex("31db"))
    loop = len(code)
    code.append(0x53)  # Compare all unsigned C-locale bytes, including the observed lowercase 'v'.
    call(FIXTURE_IAT)
    code.extend(bytes.fromhex("83c40489da83fb41720883fb5a770383c220"))  # ASCII A–Z gain 32.
    expect(bytes.fromhex("39d0"))
    code.extend(bytes.fromhex("4381fb0001000075"))
    code.extend(struct.pack("<b", loop - len(code) - 1))
    for character in (-128, -55, -2, -1):
        convert(character, character)

    kernel = ctypes.windll.kernel32
    locale_code_page = ctypes.create_unicode_buffer(16)
    if (kernel.GetACP() == 1252 and
            kernel.GetLocaleInfoW(kernel.GetUserDefaultLCID(), 0x1004, locale_code_page,
                                  len(locale_code_page)) and locale_code_page.value == "1252"):
        select_locale(0x140)
        for character, result in ((0, 0), (0x76, 0x76), (0x8A, 0x9A), (0x9F, 0xFF), (0xC9, 0xE9),
                                  (0xFF, 0xFF), (-128, 128), (-55, 233), (-2, 254), (-1, 255)):
            convert(character, result)
        select_locale(0x144)
        convert(-1, -1)
        convert(0xC9, 0xC9)
    call(KERNEL_IAT)
    expect_eax(6)
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # Verify the caller kept control of the cdecl frame.
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def crt_case_fixture(path, symbol, mode, *, native_cp1252=False):
    stricmp_fixture(path, invalid="left")
    image = bytearray(path.read_bytes())
    uppercase = symbol == "_strupr"
    readonly_unchanged = b"ABC-9\0" if uppercase else b"abc-9\0"
    readonly_changed = b"a\0" if uppercase else b"A\0"
    for offset, value in ((0xD0, b"\0\0" + symbol.encode("ascii") + b"\0"), (0x140, b"\0"),
                          (0x148, readonly_unchanged), (0x150, readonly_changed)):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    code = bytearray(bytes.fromhex("89e583ec208d742404"))
    relocations = []

    def push_image_string(offset):
        code.append(0x68)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + offset))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def select_native_locale():
        push_image_string(0x140)
        code.extend(bytes.fromhex("6a02"))  # LC_CTYPE.
        call(FIXTURE_IAT + 4)
        code.extend(bytes.fromhex("83c40885c075020f0b"))

    def convert_readonly(offset):
        push_image_string(offset)
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c4043d"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + offset))
        code.extend(bytes.fromhex("74020f0b"))

    def convert_writable(before, after):
        assert len(before) == len(after) and len(before) % 4 == 0
        code.extend(bytes.fromhex("c746fca5a5a5a5"))
        for offset in range(0, len(before), 4):
            code.extend(bytes((0xC7, 0x46, offset)) + before[offset:offset + 4])
        code.append(0x56)
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c404"))
        expect(bytes.fromhex("39f0"))
        expect(bytes.fromhex("817efca5a5a5a5"))
        for offset in range(0, len(after), 4):
            expect(bytes((0x81, 0x7E, offset)) + after[offset:offset + 4])

    if mode == "valid":
        code.extend(bytes.fromhex("6a00"))
        call(KERNEL_IAT + 4)  # CloseHandle(NULL) seeds guest LastError.
        expect(bytes.fromhex("83f800"))
        convert_readonly(0x140)
        convert_readonly(0x148)
        if uppercase:
            convert_writable(b"Az-B9\0q\xa5", b"AZ-B9\0q\xa5")
            high_bytes = b"\x9a\xff\xe9\xdf\x8ao\0q"
            c_result = b"\x9a\xff\xe9\xdf\x8aO\0q"
            native_result = b"\x8a\x9f\xc9\xdf\x8aO\0q"
            empty = b"\0q\xa5\xa5"
        else:
            convert_writable(b"Az-B9\0Q\xa5", b"az-b9\0Q\xa5")
            high_bytes = b"\x8a\x9f\xc9\xe9\xffO\0Q"
            c_result = b"\x8a\x9f\xc9\xe9\xffo\0Q"
            native_result = b"\x9a\xff\xe9\xe9\xffo\0Q"
            empty = b"\0Q\xa5\xa5"
        convert_writable(high_bytes, c_result)
        if native_cp1252:
            select_native_locale()
            convert_writable(high_bytes, native_result)
            convert_writable(empty, empty)
        call(KERNEL_IAT)
        expect(bytes.fromhex("83f806"))
    elif mode == "unmapped":
        code.extend(bytes.fromhex("6800000100"))
        call(FIXTURE_IAT)
    else:
        if mode.startswith("native-"):
            select_native_locale()
        convert_readonly({"readonly-changed": 0x150, "native-empty": 0x140, "native-unchanged": 0x148}[mode])
    expect(bytes.fromhex("8d45e039c4"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def crt_format_fixture(path, mode, *, via_argument_list=True, zero_ansi=None):
    stricmp_fixture(path, invalid="left")
    image = bytearray(path.read_bytes())
    version_path = mode == "version-path"
    script_record = not via_argument_list and not version_path and mode != "dotted" and zero_ansi is None
    script_suffix = b" Type" if mode == "script-type" else b" ID"
    expected_success = mode in ("valid", "version-path", "dotted", "script-type")
    format_text = (
        b"\\StringFileInfo\\%04x%04x\\FileVersion\0" if version_path
        else b"-%03d%s\0" if zero_ansi is not None
        else b"Script%d" + script_suffix + b"\0" if script_record else b"%d.%d.%d.%d\0"
    )
    symbol = b"vsprintf" if via_argument_list else b"sprintf"
    for offset, value in ((0xD0, b"\0\0" + symbol + b"\0"), (0x140, format_text)):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    if mode == "unsupported":
        image[IDATA_RAW + 0x150:IDATA_RAW + 0x153] = b"%n\0"
    for table in (0x40, 0x80):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, 0, 0)
    if version_path:
        cases = (
            ((0x0409, 1252), b"\\StringFileInfo\\040904e4\\FileVersion"),
            ((0x10000, 0xFFFFFFFF), b"\\StringFileInfo\\10000ffffffff\\FileVersion"),
            ((0, 0), b"\\StringFileInfo\\00000000\\FileVersion"),
        )
    elif zero_ansi is not None:
        operand, suffix, expected = zero_ansi
        cases = (((operand,), expected),)
    elif script_record:
        cases = (
            ((1,), b"Script1" + script_suffix),
            ((-42,), b"Script-42" + script_suffix),
            ((-0x80000000,), b"Script-2147483648" + script_suffix),
            ((0x7FFFFFFF,), b"Script2147483647" + script_suffix),
        )
    else:
        cases = (
            ((1, 0, 2, 0), b"1.0.2.0"),
            ((-1, 0, 20, -300), b"-1.0.20.-300"),
            ((-0x80000000,) * 4, b"-2147483648.-2147483648.-2147483648.-2147483648"),
        )
    code = bytearray(bytes.fromhex("89e583ec408d7424046a00"))
    relocations = []
    data_offset = 0x168 if version_path else 0x154

    def absolute(data_offset):
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + data_offset))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def expect_eax(result):
        expect(b"\x3d" + struct.pack("<i", result))

    def format_case(values, expected):
        nonlocal data_offset
        code.extend(bytes.fromhex("89e7b910000000b8a5a5a5a5fcf3ab"))
        if via_argument_list:
            arguments = struct.pack(f"<{len(values)}I", *(value & 0xFFFFFFFF for value in values))
            image[IDATA_RAW + data_offset:IDATA_RAW + data_offset + len(arguments)] = arguments
            code.append(0x68)
            if mode in ("bad-args", "unsupported"):
                code.extend(struct.pack("<I", 0x10000))
            else:
                absolute(data_offset)
            data_offset += len(arguments)
            cleanup = 12
        elif mode in ("bad-args", "unsupported", "truncated-suffix"):
            # Set ESP one byte past the stack. Keep only the integer word for the truncated two-word case.
            code.extend(bytes.fromhex("8d6504"))
            cleanup = 8
            if mode == "truncated-suffix":
                code.extend(b"\x68" + struct.pack("<i", values[0]))
                cleanup += 4
        elif zero_ansi is not None:
            # cdecl pushes the ANSI pointer before the signed decimal argument.
            code.append(0x68)
            if mode == "bad-suffix" or suffix is None:
                code.extend(struct.pack("<I", 0x1000C if mode == "bad-suffix" else 0))
            else:
                assert IDATA_RAW + data_offset + len(suffix) + 1 <= RELOC_RAW
                image[IDATA_RAW + data_offset:IDATA_RAW + data_offset + len(suffix) + 1] = suffix + b"\0"
                absolute(data_offset)
                data_offset += len(suffix) + 1
            code.extend(b"\x68" + struct.pack("<i", values[0]))
            cleanup = 16
        else:
            for value in reversed(values):
                code.extend(b"\x68" + struct.pack("<I", value & 0xFFFFFFFF))
            cleanup = 8 + 4 * len(values)
        code.append(0x68)
        if mode == "bad-format":
            code.extend(struct.pack("<I", 0x10004))
        else:
            absolute(0x150 if mode == "unsupported" else 0x140)
        if mode == "short-output":
            code.extend(bytes.fromhex("8d45fa50"))
        elif mode == "bad-output" or (mode == "unsupported" and not via_argument_list):
            code.extend(bytes.fromhex("6808000100"))
        else:
            code.append(0x56)
        call(FIXTURE_IAT)
        if not via_argument_list and expected_success:
            expect(bytes.fromhex("817c2408") + struct.pack("<I", values[0] & 0xFFFFFFFF))
        code.extend(b"\x83\xc4" + bytes([cleanup]))
        if mode == "unsupported":
            expect_eax(-1)
            expect(bytes.fromhex("813ea5a5a5a5"))
        elif expected_success:
            expect_eax(len(expected))
            assert IDATA_RAW + data_offset + len(expected) + 1 <= RELOC_RAW
            image[IDATA_RAW + data_offset:IDATA_RAW + data_offset + len(expected) + 1] = expected + b"\0"
            code.extend(bytes.fromhex("89f2bf"))
            absolute(data_offset)
            data_offset += len(expected) + 1
            code.extend(b"\xb9" + struct.pack("<I", len(expected) + 1))
            code.extend(bytes.fromhex("8a023a0774020f0b4247e2f4"))
            expect(bytes.fromhex("807effa5"))
            expect(bytes.fromhex("803aa5"))

    call(KERNEL_IAT + 4)  # Seed LastError via CloseHandle(NULL).
    expect_eax(0)
    for values, expected in (cases if expected_success else cases[:1]):
        format_case(values, expected)
    call(KERNEL_IAT)
    expect_eax(6)
    expect(bytes.fromhex("8d45c039c4"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def vsnprintf_fixture(path, literal, capacity, expected_return=None, expected_output=b"", *, mode="valid"):
    stricmp_fixture(path, invalid="left")
    image = bytearray(path.read_bytes())
    for offset, value in ((0xD0, b"\0\0_vsnprintf\0"), (0x140, literal + b"\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    for table in (0x40, 0x80):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, 0, 0)

    code = bytearray(bytes.fromhex("89e583ec408d7424046a00"))
    relocations = []

    def reloc32(rva):
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        reloc32(slot)

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    call(KERNEL_IAT + 4)  # Seed LastError via CloseHandle(NULL).
    expect(bytes.fromhex("3d00000000"))
    code.extend(bytes.fromhex("89e7b910000000b8a5a5a5a5fcf3ab"))
    if mode in ("end-with-room", "end-exact", "short-output"):
        # The entry return address occupies the final four bytes of the stack region.
        code.extend(bytes.fromhex("8b5d008d75ff" if mode == "end-with-room" else "8b5d0089ee"))
    code.extend(bytes.fromhex("680000010068"))  # Unmapped va_list, followed by format address.
    if mode == "bad-format":
        code.extend(struct.pack("<I", 0x10004))
    else:
        reloc32(IDATA_RVA + 0x140)
    code.extend(b"\x68" + struct.pack("<I", capacity))
    if mode in ("bad-output", "no-output", "unsupported"):
        code.extend(bytes.fromhex("6808000100"))
    else:
        code.append(0x56)
    call(FIXTURE_IAT)
    code.extend(bytes.fromhex("83c410"))  # cdecl argument cleanup
    if expected_return is not None:
        expect(b"\x3d" + struct.pack("<i", expected_return))
        for offset, value in enumerate(expected_output):
            expect(bytes((0x80, 0x7E, offset, value)))
        if mode in ("end-with-room", "end-exact"):
            code.extend(bytes.fromhex("895d00"))  # Restore the entry return address.
        else:
            expect(bytes.fromhex("807effa5"))
            expect(bytes((0x80, 0x7E, len(expected_output), 0xA5)))
        call(KERNEL_IAT)
        expect(bytes.fromhex("3d06000000"))
        expect(bytes.fromhex("8d45c039c4"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def module_filename_fixture(path, *, invalid_output=None):
    image = single_module_fixture(path, ("GetModuleFileNameA", "GetLastError"))
    expected = str(path.absolute()).encode("mbcs", errors="replace")
    assert 4 < len(expected) < 260
    code = bytearray(bytes.fromhex("89e581ec200100008d742408bb"))
    # Reserve 288 stack bytes, point ESI eight bytes into the reservation, and bind EBX to the image base.
    relocations = [0x3000 | len(code)]
    path_checks = []
    code.extend(struct.pack("<I", IMAGE_BASE))

    def call(index):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<I", value))

    def last_error(value):
        call(1)
        expect_eax(value)

    def get_filename(capacity, *, module=None, output=None):
        code.append(0x68)
        code.extend(struct.pack("<I", capacity))
        for argument, register in ((output, 0x56), (module, 0x53)):  # ESI then EBX.
            if argument is None:
                code.append(register)
            else:
                code.append(0x68)
                code.extend(struct.pack("<I", argument))
        call(0)

    def canary_prepare():
        code.extend(bytes.fromhex("89e7b948000000b8a5a5a5a5fc"))  # EDI=ESP, ECX=72 DWORDs, EAX=a5 fill.

    def reset_output():
        canary_prepare()
        code.extend(bytes.fromhex("f3ab"))  # rep stosd

    def check_output_untouched():
        canary_prepare()
        expect(bytes.fromhex("f3af"))  # repe scasd

    def check_path(length):
        # FNV-1a verifies all returned ANSI bytes without embedding the filesystem path in the image.
        digest = 2166136261
        for value in expected[:length]:
            digest = ((digest ^ value) * 16777619) & 0xffffffff
        code.extend(b"\xb9" + struct.pack("<I", length) + b"\xba" + struct.pack("<I", digest) + b"\xe8")
        path_checks.append(len(code))
        code.extend(bytes(4))

    if invalid_output is not None:
        get_filename(260, output=invalid_output)
    else:
        reset_output()
        get_filename(0, module=0x12345678, output=0)  # Size validation precedes module or output lookup.
        expect_eax(0)
        last_error(122)
        get_filename(260, module=0x12345678)
        expect_eax(0)
        last_error(126)
        check_output_untouched()

        get_filename(260)  # The explicit image base returns the entire ANSI path.
        expect_eax(len(expected))
        last_error(0)
        check_path(len(expected))
        reset_output()
        get_filename(len(expected) + 1, module=0)  # NULL instance returns the same executable.
        expect_eax(len(expected))
        last_error(0)
        check_path(len(expected))
        reset_output()
        get_filename(len(expected))  # No room for NUL after all path bytes.
        expect_eax(len(expected))
        last_error(122)
        check_path(len(expected) - 1)
        reset_output()
        get_filename(1)
        expect_eax(1)
        last_error(122)
        expect(bytes.fromhex("66813e00a5"))  # NUL at ESI, first trailing byte still canary.

    expect(bytes.fromhex("8d85e0feffff39c4"))  # Check the stack after the stdcall imports.
    code.extend(bytes.fromhex("89ec31c0c3"))
    if path_checks:
        for offset in path_checks:
            struct.pack_into("<i", code, offset, len(code) - offset - 4)
        code.extend(bytes.fromhex("89f7b8") + struct.pack("<I", 2166136261))
        code.extend(bytes.fromhex("320769c09301000147e2f5"))  # xor al,[edi]; imul eax; inc edi; loop
        expect(bytes.fromhex("39d0"))  # EDX holds the expected hash.
        expect(bytes.fromhex("807effa5"))  # Canary before the path.
        expect(bytes.fromhex("803f00"))  # EDI points to the terminator after the loop.
        expect(bytes.fromhex("807f01a5"))  # Canary after the written NUL.
        code.append(0xc3)
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def file_version_size_fixture(path, *, mode="versioned"):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBC] = b"version.dll\0"
    for offset, value in ((0xD0, b"\0\0GetFileVersionInfoSizeA\0"), (0x110, b"\0\0GetModuleFileNameA\0"),
                          (0x140, b"\0"), (0x150, b".\\qilin-authored-missing-version.exe\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, 0, 0, 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0x110, IDATA_RVA + 0xF0, 0)

    version = bytearray(struct.pack("<HHH", 0, 52, 0) + "VS_VERSION_INFO\0".encode("utf-16le"))
    version.extend(bytes((-len(version)) % 4))
    version.extend(struct.pack("<13I", 0xFEEF04BD, 0x10000, 0x10002, 0x30004, 0x10002, 0x30004,
                               0x3f, 0, 0x40004, 1, 0, 0, 0))
    struct.pack_into("<H", version, 0, len(version))

    # Keep 260 filename bytes at [ESP+8], plus a guarded optional DWORD at [ESP+272].
    code = bytearray(bytes.fromhex("89e581ec200100008d74240889e7b948000000b8a5a5a5a5fcf3ab8dbc2410010000"))
    relocations = []

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<I", value))

    def push_filename(filename):
        if filename == "main":
            code.append(0x56)
        elif filename == "null":
            code.extend(bytes.fromhex("6a00"))
        else:
            code.append(0x68)
            relocations.append(0x3000 | len(code))
            code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + (0x140 if filename == "empty" else 0x150)))

    def version_size(filename, result, error, *, optional=False):
        code.extend(bytes.fromhex("6a00" if optional else "c707a5a5a5a557"))
        push_filename(filename)
        call(FIXTURE_IAT)
        expect_eax(result)
        call(KERNEL_IAT + 4)
        expect_eax(error)
        if not optional:
            expect(bytes.fromhex("833f00"))  # Optional handle DWORD was set to zero.
            expect(bytes.fromhex("807fffa5"))
            expect(bytes.fromhex("807f04a5"))

    code.extend(bytes.fromhex("6804010000566a00"))  # GetModuleFileNameA(NULL, ESI, 260).
    call(KERNEL_IAT)
    code.extend(bytes.fromhex("85c075020f0b"))
    if mode == "bad_output":
        code.extend(bytes.fromhex("680000010056"))  # Optional DWORD points to unmapped 0x10000.
        call(FIXTURE_IAT)
    elif mode == "no_version":
        version_size("main", 0, 1813)
        version_size("main", 0, 1813, optional=True)
    else:
        version_size("null", 0, 1812)
        version_size("empty", 0, 1812)
        version_size("unknown", 0, 2)
        version_size("main", 2 * len(version) + 4, 0)
        version_size("main", 2 * len(version) + 4, 0, optional=True)
    expect(bytes.fromhex("8d85e0feffff39c4"))  # Verify stdcall cleanup.
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)

    image = bytearray(path.read_bytes())
    resource_raw = RELOC_RAW + 0x80
    resource_rva = RELOC_RVA + 0x80
    directory = bytearray(0x60 + len(version))
    # A single language-neutral resource, type 16 (or unrelated type 24) and name ID 1.
    for offset, identifier, child in ((0, 24 if mode == "no_version" else 16, 0x80000018),
                                     (0x18, 1, 0x80000030), (0x30, 0, 0x48)):
        struct.pack_into("<HII", directory, offset + 14, 1, identifier, child)
    struct.pack_into("<II", directory, 0x48, resource_rva + 0x60, len(version))
    directory[0x60:] = version
    image[resource_raw:resource_raw + len(directory)] = directory
    struct.pack_into("<II", image, 0x80 + 24 + 112, resource_rva, len(directory))
    path.write_bytes(image)


def file_version_data_fixture(path, mode):
    file_version_size_fixture(path, mode="no_version" if mode == "no_version" else "versioned")
    image = bytearray(path.read_bytes())
    resource = image[RELOC_RAW + 0x80:]
    image[IDATA_RAW + 0xD0:IDATA_RAW + 0xD0 + 22] = b"\0\0GetFileVersionInfoA\0"

    # Reserve 196 guarded output bytes at [ESP+4] and 260 path bytes at [ESP+208].
    code = bytearray(bytes.fromhex("89e581ece00100008d5c24048db424d0000000"))
    relocations = []

    def immediate(value, *, relocated=False):
        if relocated:
            relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", value))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        immediate(IMAGE_BASE + slot, relocated=True)

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<I", value))

    def expect_output(offset, value):
        expect(bytes((0x81, 0x7B, offset & 0xFF)) + struct.pack("<I", value))

    def fetch(capacity, result, error, *, filename="main", output="mapped"):
        code.extend(bytes.fromhex("8d7bfcb932000000b8a5a5a5a5fcf3ab"))  # Reset output and guards.
        if output == "mapped":
            code.append(0x53)
        else:
            code.append(0x68)
            immediate(0x10000)
        code.append(0x68)
        immediate(capacity)
        code.extend(bytes.fromhex("6aff"))  # Native ignores the obsolete DWORD handle argument.
        if filename == "main":
            code.append(0x56)
        elif filename == "null":
            code.extend(bytes.fromhex("6a00"))
        else:
            code.append(0x68)
            immediate(IMAGE_BASE + IDATA_RVA + (0x140 if filename == "empty" else 0x150), relocated=True)
        call(FIXTURE_IAT)
        if result is not None:
            expect_eax(result)
            call(KERNEL_IAT + 4)
            expect_eax(error)
            expect_output(-4, 0xA5A5A5A5)

    code.extend(bytes.fromhex("6804010000566a00"))  # GetModuleFileNameA(NULL, ESI, 260).
    call(KERNEL_IAT)
    code.extend(bytes.fromhex("85c075020f0b"))
    if mode == "full":
        fetch(196, 1, 0)
        code.extend(bytes.fromhex("5653be"))  # Compare the full authored raw payload against the output.
        immediate(IMAGE_BASE + RELOC_RVA + 0xE0, relocated=True)
        code.extend(bytes.fromhex("89dfb917000000"))
        code.extend(bytes.fromhex("8b063b0774020f0b83c60483c7044975ef5b5e"))
        expect_output(92, 0x58324546)  # FE2X marks the start of native ANSI conversion scratch.
        expect_output(96, 0xA5A5A5A5)
        expect(bytes.fromhex("81bb c0000000 a5a5a5a5"))
    elif mode == "truncated":
        fetch(91, 0, 122)
        expect_output(0, 0xA5A5A5A5)
        fetch(92, 0, 13)
        expect_output(0, 0x0034002C)  # Root wLength is the copied prefix size, 44.
        expect_output(44, 0x58324546)
        expect_output(48, 0xA5A5A5A5)
        fetch(96, 1, 0)
        expect_output(0, 0x0034002C)
        expect_output(44, 0x00010000)  # Full VS_FIXEDFILEINFO overwrites the early marker.
        expect_output(92, 0xA5A5A5A5)
    elif mode == "errors":
        fetch(0, 0, 122, output="unmapped")
        fetch(188, 0, 1812, filename="null")
        fetch(188, 0, 1812, filename="empty")
        fetch(188, 0, 2, filename="unknown")
        expect_output(0, 0xA5A5A5A5)
    elif mode == "no_version":
        fetch(188, 0, 1813)
        expect_output(0, 0xA5A5A5A5)
    else:
        assert mode == "bad_output"
        fetch(188, None, None, output="unmapped")
    expect(bytes.fromhex("8d8520feffff39c4"))  # Verify stdcall cleanup.
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    image[RELOC_RAW + 0x80:] = resource
    path.write_bytes(image)


def file_version_query_fixture(path, mode):
    file_version_data_fixture(path, "full")
    image = bytearray(path.read_bytes())
    resource = image[RELOC_RAW + 0x80:]
    for offset, value in ((0x128, b"\0\0VerQueryValueA\0"), (0x160, b"\\\\\0"), (0x170, b"\\Missing\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    for table in (0x40, 0x80):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, IDATA_RVA + 0x128, 0)

    translation_paths = {
        "translation": (0x180, b"\\VarFileInfo\\Translation\0"),
        "mixed_case": (0x1A0, b"vArFiLeInFo\\tRaNsLaTiOn\0"),
        "repeated_separator": (0x1C0, b"\\\\VarFileInfo\\\\Translation\\\0"),
    }
    string_paths = {
        "file_version": (0x140, b"\\StringFileInfo\\040904E4\\FileVersion\0"),
        "file_version_mixed": (0x168, b"sTrInGfIlEiNfO\\\\040904e4\\fIlEvErSiOn\\\0"),
        "alternate_version": (0x190, b"\\StringFileInfo\\041103A4\\FileVersion\0"),
        "absent_version": (0x1B8, b"\\StringFileInfo\\00000000\\FileVersion\0"),
    }
    string_query = mode in ("file-version", "file-version-alternate")
    version_capacity = 96 if mode == "truncated" else 188

    def version_node(name, value=b"", *, children=b"", value_type=0):
        value_length = len(value) // 2 if value_type else len(value)
        node = bytearray(struct.pack("<HHH", 0, value_length, value_type) + (name + "\0").encode("utf-16le"))
        node.extend(bytes((-len(node)) % 4))
        node.extend(value + children)
        struct.pack_into("<H", node, 0, len(node))
        return node

    if mode == "translation" or string_query:
        query_paths = translation_paths if mode == "translation" else string_paths
        for offset, text in query_paths.values():
            image[IDATA_RAW + offset:IDATA_RAW + offset + len(text)] = text
        close_handle = b"\0\0CloseHandle\0"
        image[IDATA_RAW + 0x1E0:IDATA_RAW + 0x1E0 + len(close_handle)] = close_handle
        for table in (0x60, 0xA0):
            struct.pack_into("<4I", image, IDATA_RAW + table,
                             IDATA_RVA + 0x110, IDATA_RVA + 0xF0, IDATA_RVA + 0x1E0, 0)
        root_size, = struct.unpack_from("<H", resource, 0x60)
        if mode == "translation":
            pairs = struct.pack("<4H", 0x0409, 1252, 0x0411, 932)
            translation = version_node("Translation", pairs)
            child = version_node("VarFileInfo", children=translation, value_type=1)
            translation_value = root_size + len(child) - len(pairs)
        else:
            first_value = "1.2.3.4\0".encode("utf-16le")
            second_value = "5.6.7.8.9\0".encode("utf-16le")
            first_leaf = version_node("FileVersion", first_value, value_type=1)
            second_leaf = version_node("FileVersion", second_value, value_type=1)
            first_table = version_node("040904E4", children=first_leaf, value_type=1)
            second_table = version_node("041103A4", children=second_leaf, value_type=1)
            child = version_node("StringFileInfo", children=first_table + second_table, value_type=1)
            first_wide_at = root_size + len(child) - len(second_table) - len(first_value)
            second_wide_at = root_size + len(child) - len(second_value)
        resource[0x60 + root_size:0x60 + root_size + len(child)] = child
        root_size += len(child)
        struct.pack_into("<H", resource, 0x60, root_size)
        struct.pack_into("<I", resource, 0x4C, root_size)
        struct.pack_into("<I", image, 0x80 + 24 + 116, 0x60 + root_size)
        version_capacity = 2 * root_size + 4

    # EBX points to the version block, EDI to the two output cells, ESI to the launch path.
    if string_query:
        code = bytearray(bytes.fromhex("89e581ec500300008d5c24048dbc24380200008db42440020000"))
        # Fill the output block before GetFileVersionInfoA so ANSI conversion's exact writes are visible.
        code.extend(bytes.fromhex("578d7c2404b98c000000b8a5a5a5a5fcf3ab5f"))
    elif mode == "translation":
        code = bytearray(bytes.fromhex("89e581ec800200008d5c24048dbc24700100008db42478010000"))
    else:
        code = bytearray(bytes.fromhex("89e581ece00100008d5c24048dbc24c80000008db424d0000000"))
    relocations = []

    def push(value, *, relocated=False):
        code.append(0x68)
        if relocated:
            relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", value))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<I", value))

    def query(alias, result, error, *, pointer=None, length=True, fault=None, value_len=52, shared_output=False):
        code.extend(bytes.fromhex("c70768245713c7470478563412"))
        if fault == "length":
            push(0x10000)
        elif shared_output:
            code.append(0x57)
        else:
            code.extend(bytes.fromhex("8d470450" if length else "6a00"))
        if fault == "pointer":
            push(0x10000)
        else:
            code.append(0x57)
        if alias == "null":
            code.extend(bytes.fromhex("6a00"))
        elif fault == "path":
            push(0x10000)
        else:
            if alias in translation_paths:
                offset = translation_paths[alias][0]
            elif alias in string_paths:
                offset = string_paths[alias][0]
            else:
                offset = {"root": 0x161, "double": 0x160, "empty": 0x140, "missing": 0x170}[alias]
            push(IMAGE_BASE + IDATA_RVA + offset, relocated=True)
        if fault == "block":
            push(0x10000)
        else:
            code.append(0x53)
        call(FIXTURE_IAT + 4)
        if fault is not None:
            return
        expect_eax(result)
        call(KERNEL_IAT + 4)
        expect_eax(error)
        if shared_output:
            expect(bytes.fromhex("833f34"))  # Native writes the result pointer before the final byte length.
            expect(bytes.fromhex("817f0478563412"))
            return
        if pointer is None:
            expect(bytes.fromhex("813f68245713"))
        else:
            expect(bytes.fromhex("8d83") + struct.pack("<I", pointer) + bytes.fromhex("3907"))
        expected_length = ((value_len if result else 0) if length else 0x12345678)
        expect(bytes.fromhex("817f04") + struct.pack("<I", expected_length))

    def seed_error():
        code.extend(bytes.fromhex("6a00"))
        call(KERNEL_IAT + 8)  # CloseHandle(NULL) leaves a nonzero LastError for the query to replace.
        expect_eax(0)

    def check_ansi_text(alias, wide_at, text, *, length=True):
        seed_error()
        query(alias, 1, 0, pointer=root_size + 4 + wide_at, value_len=len(text), length=length)
        code.extend(bytes.fromhex("8b07"))
        for offset in range(0, len(text), 4):
            chunk = text[offset:offset + 4]
            comparison = bytes((0x81, 0x78, offset)) if len(chunk) == 4 else bytes((0x66, 0x81, 0x78, offset))
            expect(comparison + chunk)
        expect(bytes.fromhex("8078ffa5"))
        expect(bytes((0x80, 0x78, len(text), 0xA5)))

    push(260)
    code.extend(bytes.fromhex("566a00"))
    call(KERNEL_IAT)
    code.extend(bytes.fromhex("85c075020f0b53"))
    push(version_capacity)
    code.extend(bytes.fromhex("6a0056"))
    call(FIXTURE_IAT)
    expect_eax(1)
    if mode == "root":
        query("root", 1, 0, pointer=40)
        expect(bytes.fromhex("8b078138bd04effe"))  # Guest-owned pointer exposes VS_FIXEDFILEINFO.
        query("double", 1, 0, pointer=40)
        query("empty", 1, 0, pointer=40)
        query("null", 1, 0, pointer=40, length=False)
        query("root", 1, 0, shared_output=True)
    elif mode == "malformed":
        code.extend(bytes.fromhex("66c7030000"))  # Invalid zero root wLength.
        query("root", 0, 13)
        code.extend(bytes.fromhex("66c7035c0066c743020100"))  # Valid block with one value byte.
        query("root", 1, 0, pointer=40, value_len=1)
        code.extend(bytes.fromhex("66c743020000"))  # Zero length points to the end of the unaligned key.
        query("root", 1, 0, pointer=36, value_len=0)
    elif mode == "truncated":
        query("root", 0, 1813)
    elif mode == "unsupported":
        query("missing", 0, 1813)
    elif mode == "translation":
        for alias in translation_paths:
            seed_error()
            query(alias, 1, 0, pointer=translation_value, value_len=len(pairs), length=alias != "mixed_case")
            expect(bytes.fromhex("8b0781380904e404"))
            expect(bytes.fromhex("8178041104a403"))
    elif mode == "file-version":
        check_ansi_text("file_version", first_wide_at, b"1.2.3.4\0")
        check_ansi_text("file_version_mixed", first_wide_at, b"1.2.3.4\0", length=False)
        expect(bytes.fromhex("81bb") + struct.pack("<I", first_wide_at) + first_value[:4])
    elif mode == "file-version-alternate":
        check_ansi_text("alternate_version", second_wide_at, b"5.6.7.8.9\0")
        seed_error()
        query("absent_version", 0, 1813)
    else:
        query("root", None, None, fault=mode)
    if string_query:
        expect(bytes.fromhex("8d85b0fcffff39c4"))
    else:
        expect(bytes.fromhex("8d8580fdffff39c4" if mode == "translation" else "8d8520feffff39c4"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    image[RELOC_RAW + 0x80:] = resource
    path.write_bytes(image)


def icon_resource_fixture(path, *, mode="valid", split_offset=None):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBC] = b"user32.dll\0\0"
    image[IDATA_RAW + 0xD0:IDATA_RAW + 0xDD] = b"\0\0LoadIconA\0\0"
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, 0, 0, 0)
    for offset, value in ((0x120, b"Original_Icon\0"), (0x140, b"original_icon\0"),
                          (0x160, b"#7\0"), (0x170, b"Missing_Icon\0"),
                          (0x180, b"#7x\0"), (0x190, b"#+7\0"), (0x1a0, b"# 7\0"),
                          (0x1b0, b"#4294967303\0"), (0x1c0, b"#65543\0"),
                          (0x1d0, b"#\0"), (0x1e0, b"#-65529\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value

    code = bytearray(bytes.fromhex("89e5bb"))  # Save ESP and load the remapped module base into EBX.
    relocations = [0x3000 | len(code)]
    code.extend(struct.pack("<I", IMAGE_BASE))

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def load(name, *, pointer=False, bad_module=False):
        code.append(0x68)
        if pointer:
            relocations.append(0x3000 | len(code))
            name += IMAGE_BASE + IDATA_RVA
        code.extend(struct.pack("<I", name))
        code.extend(bytes.fromhex("6a01" if bad_module else "53"))
        call(FIXTURE_IAT)

    def expect_error(error):
        code.extend(bytes.fromhex("85c074020f0b"))
        call(KERNEL_IAT)
        code.extend(b"\x3d" + struct.pack("<I", error) + bytes.fromhex("74020f0b"))

    if mode == "bad_pointer":
        load(0x10000)
    elif mode == "broken_group":
        load(0x120, pointer=True)
        expect_error(193)
    else:
        load(0x120, pointer=True)
        code.extend(bytes.fromhex("3d0000b0f274020f0b89c6"))  # Save the first diagnostic icon token in ESI.
        load(0x140, pointer=True)
        code.extend(bytes.fromhex("39f074020f0b"))  # Lookup is insensitive to the spelling's case.
        load(7)
        code.extend(bytes.fromhex("3d0100b0f274020f0b89c7"))  # Ordinal identity is distinct.
        for decimal in (0x160, 0x180, 0x190, 0x1a0, 0x1b0):
            load(decimal, pointer=True)
            code.extend(bytes.fromhex("39f874020f0b"))  # The decimal string aliases ordinal 7.
        for malformed in (0x1c0, 0x1d0, 0x1e0):
            load(malformed, pointer=True)
            expect_error(87)
        load(0x170, pointer=True)
        expect_error(1813)
        load(7, bad_module=True)
        expect_error(6)
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))
    write_kernel_fixture(path, image, code, relocations)

    # Author two icon groups referencing one 1×1 solid-color bitmap. Keep the
    # resource tree in unused read-only bytes after the fixture's relocations.
    image = bytearray(path.read_bytes())
    resource_raw = RELOC_RAW + 0x80
    resource_rva = RELOC_RVA + 0x80
    optional = 0x80 + 24
    if split_offset is not None:
        # Split the directory at a readable RW/RO boundary and retain the relocation block.
        reloc_raw = IDATA_RAW + 0x1000
        expanded = bytearray(reloc_raw + 0x400)
        expanded[:RELOC_RAW] = image[:RELOC_RAW]
        expanded[reloc_raw + 0x200:reloc_raw + 0x280] = image[RELOC_RAW:RELOC_RAW + 0x80]
        idata_header = optional + 224 + 40
        reloc_header = idata_header + 40
        struct.pack_into("<I", expanded, idata_header + 8, 0x1000)
        struct.pack_into("<I", expanded, idata_header + 16, 0x1000)
        struct.pack_into("<I", expanded, idata_header + 36, 0xC0000040)
        struct.pack_into("<I", expanded, reloc_header + 8, 0x400)
        struct.pack_into("<II", expanded, reloc_header + 16, 0x400, reloc_raw)
        struct.pack_into("<I", expanded, optional + 136, RELOC_RVA + 0x200)
        image = expanded
        resource_raw = reloc_raw - split_offset
        resource_rva = RELOC_RVA - split_offset
    directory = bytearray(0x160)
    subtree = 0x80000000

    def node(offset, named, *children):
        struct.pack_into("<HH", directory, offset + 12, named, len(children) - named)
        for index, entry in enumerate(children):
            struct.pack_into("<II", directory, offset + 16 + index * 8, *entry)

    node(0, 0, (3, subtree | 0x20), (14, subtree | 0x38))
    node(0x20, 0, (1, subtree | 0x58))
    node(0x38, 1, (subtree | 0xD0, subtree | 0x70), (7, subtree | 0x88))
    node(0x58, 0, (0x409, 0xA0))
    node(0x70, 0, (0x409, 0xB0))
    node(0x88, 0, (0x409, 0xC0))
    name = "ORIGINAL_ICON"
    struct.pack_into("<H", directory, 0xD0, len(name))
    directory[0xD2:0xD2 + len(name) * 2] = name.encode("utf-16le")
    dib = struct.pack("<IiiHHIIiiII", 40, 1, 2, 1, 32, 0, 4, 0, 0, 0, 0) + b"\x20\x80\xe0\xff" + bytes(4)
    directory[0x130:0x130 + len(dib)] = dib
    struct.pack_into("<II", directory, 0xA0, resource_rva + 0x130, len(dib))
    for leaf, payload in ((0xB0, 0xF0), (0xC0, 0x110)):
        count = 50 if mode == "broken_group" and leaf == 0xB0 else 1
        struct.pack_into("<HHHBBBBHHIH", directory, payload, 0, 1, count, 1, 1, 0, 0, 1, 32, len(dib), 1)
        struct.pack_into("<II", directory, leaf, resource_rva + payload, 20)
    image[resource_raw:resource_raw + len(directory)] = directory
    struct.pack_into("<II", image, optional + 112, resource_rva, len(directory))
    path.write_bytes(image)


def locale_fixture(path):
    image = single_module_fixture(path, ("setlocale",), b"MSVCR71.dll")
    kernel = ctypes.windll.kernel32
    locale_id = kernel.GetUserDefaultLCID()

    def nls_part(kind):
        buffer = ctypes.create_unicode_buffer(128)
        assert kernel.GetLocaleInfoW(locale_id, kind, buffer, len(buffer)) > 1
        return buffer.value

    code_page = nls_part(0x1004)
    if code_page == "0":
        code_page = str(kernel.GetACP())
    default = f"{nls_part(0x1001)}_{nls_part(0x1002)}.{code_page}".encode("mbcs", errors="replace")
    mixed = b"LC_COLLATE=C;LC_CTYPE=" + default + b";LC_MONETARY=C;LC_NUMERIC=C;LC_TIME=C"
    code = bytearray(bytes.fromhex("89e5"))  # mov ebp,esp
    relocations = []
    strings = {}
    cursor = IDATA_RAW + 0x120

    def address(value):
        nonlocal cursor
        if value not in strings:
            data = value + bytes(1)
            assert cursor + len(data) <= RELOC_RAW
            strings[value] = IDATA_RVA + cursor - IDATA_RAW
            image[cursor:cursor + len(data)] = data
            cursor += len(data)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + strings[value]))

    def query(category, requested, expected):
        if requested is None:
            code.extend(bytes.fromhex("6a00"))
        else:
            code.append(0x68)  # push guest string pointer
            address(requested)
        code.extend(bytes((0x6A, category & 0xff)))
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        code.extend(bytes.fromhex("83c408"))  # cdecl cleanup
        if expected is None:
            code.extend(bytes.fromhex("85c074020f0b"))  # require NULL
        else:
            code.extend(bytes.fromhex("89c6bf"))  # compare guest result and expected string
            address(expected)
            code.append(0xB9)
            code.extend(struct.pack("<I", len(expected) + 1))
            code.extend(bytes.fromhex("fcf3a674020f0b"))

    query(0, None, b"C")
    query(2, b"", default)
    query(5, None, b"C")
    query(0, None, mixed)
    query(2, b"fictional", None)
    query(-1, None, None)
    query(2, None, default)
    query(0, b"C", b"C")
    query(2, None, b"C")
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # verify original esp and return
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def dynamic_tls_fixture(path):
    names = ("TlsAlloc", "TlsSetValue", "TlsGetValue", "TlsFree", "GetLastError")
    image = single_module_fixture(path, names)
    code = bytearray(bytes.fromhex("89e5"))  # mov ebp,esp
    relocations = []
    marker = 0x195AD392

    def call(name):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * names.index(name)))

    def expect_eax(value):
        code.extend(b"\x3d" + struct.pack("<I", value) + bytes.fromhex("74020f0b"))

    call("TlsAlloc")
    code.extend(bytes.fromhex("83f8ff75020f0b89c6"))  # require a valid index and save it
    code.extend(b"\x68" + struct.pack("<I", marker) + b"\x56")
    call("TlsSetValue")
    expect_eax(1)
    code.append(0x56)
    call("TlsGetValue")
    expect_eax(marker)
    call("GetLastError")
    expect_eax(0)
    code.append(0x56)
    call("TlsFree")
    expect_eax(1)
    call("TlsAlloc")
    code.extend(bytes.fromhex("39f074020f0b56"))  # recycled index, then query its value
    call("TlsGetValue")
    expect_eax(0)
    code.append(0x56)
    call("TlsFree")
    expect_eax(1)
    code.extend(b"\x68" + struct.pack("<I", 1088))
    call("TlsGetValue")
    expect_eax(0)
    call("GetLastError")
    expect_eax(87)  # ERROR_INVALID_PARAMETER
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # verify original ESP and return
    write_kernel_fixture(path, image, code, relocations)


def legacy_string_fixture(path, *, invalid=False):
    symbol = "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ"
    image = single_module_fixture(path, (symbol,), b"MSVCP71.dll")
    code = bytearray(bytes.fromhex("89e583ec2089e6"))  # save ESP, then reserve 32 canary bytes
    relocations = []
    for canary in (0xA5, 0x5A):
        code.extend(bytes.fromhex("89f7b908000000b8"))
        code.extend(bytes((canary,)) * 4)
        code.extend(bytes.fromhex("fcf3ab"))  # cld; rep stosd
        code.extend(bytes.fromhex("b901000000" if invalid else "89f1"))  # ECX = this
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        code.extend(bytes.fromhex("39f074020f0b39f474020f0b"))  # returned this and unchanged ESP
        expected = bytearray((canary,) * 32)
        expected[4] = 0
        struct.pack_into("<II", expected, 20, 0, 15)
        for offset in range(0, len(expected), 4):
            code.extend(bytes((0x81, 0x7E, offset)) + expected[offset:offset + 4])
            code.extend(bytes.fromhex("74020f0b"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


LEGACY_STRING_DESTRUCTOR = "??1?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@XZ"
LEGACY_STRING_CSTR = "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@PBD@Z"
LEGACY_STRING_COPY = "??0?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@QAE@ABV01@@Z"


def miles_lifecycle_fixture(path, mode="valid"):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)

    def data(offset, value):
        assert IDATA_RAW + offset + len(value) <= RELOC_RAW
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        return IDATA_RVA + offset

    for index, (module, module_offset, lookup, iat, entries) in enumerate((
        (b"mss32.dll", 0xB0, 0x40, 0x80, (
            (b"_AIL_mem_use_malloc@4", 0xD0), (b"_AIL_mem_use_free@4", 0xF0),
            (b"_AIL_startup@0", 0x110), (b"_AIL_shutdown@0", 0x130),
        )),
        (b"msvcr71.dll", 0xC0, 0x60, 0xA0, ((b"malloc", 0x150), (b"free", 0x160))),
    )):
        struct.pack_into("<5I", image, IDATA_RAW + index * 20, IDATA_RVA + lookup, 0, 0,
                         data(module_offset, module + b"\0"), IDATA_RVA + iat)
        for entry, (name, offset) in enumerate(entries):
            name_rva = data(offset, b"\0\0" + name + b"\0")
            for table in (lookup, iat):
                struct.pack_into("<I", image, IDATA_RAW + table + 4 * entry, name_rva)

    # EBX points to two call counters followed by the addresses returned by the guest allocator.
    code = bytearray(bytes.fromhex("89e583ec2089e331c0890389430489430889430c"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        address(b"\xff\x15", slot)

    def expect(comparison, condition=0x74):
        code.extend(comparison + bytes((condition, 2, 0x0F, 0x0B)))

    def lifecycle_call(slot, expected_result):
        call(FIXTURE_IAT + slot)
        expect(bytes((0x83, 0xF8, expected_result)))
        expect(bytes.fromhex("39dc"))  # The Miles call restores the original ESP.

    code.append(0x68)
    allocate_relocation = len(code)
    relocations.append(0x3000 | allocate_relocation)
    code.extend(bytes(4))
    call(FIXTURE_IAT)
    code.append(0x68)
    release_relocation = len(code)
    relocations.append(0x3000 | release_relocation)
    code.extend(bytes(4))
    call(FIXTURE_IAT + 4)
    lifecycle_call(12, 0)
    lifecycle_call(8, 1)
    expect(bytes.fromhex("833b02"))
    expect(bytes.fromhex("837b0400"))
    expect(bytes.fromhex("8b430885c0"), condition=0x75)
    expect(bytes.fromhex("8b530c85d2"), condition=0x75)
    expect(bytes.fromhex("39d0"), condition=0x75)
    lifecycle_call(8, 0)
    expect(bytes.fromhex("833b02"))
    expect(bytes.fromhex("837b0400"))
    lifecycle_call(12, 1)
    expect(bytes.fromhex("833b02"))
    expect(bytes.fromhex("837b0402"))
    lifecycle_call(12, 0)
    expect(bytes.fromhex("837b0402"))
    code.extend(bytes.fromhex("89ec31c0c3"))

    if mode == "bad-target":
        relocations.remove(0x3000 | allocate_relocation)
        struct.pack_into("<I", code, allocate_relocation, 0x10000)
    else:
        struct.pack_into("<I", code, allocate_relocation, IMAGE_BASE + TEXT_RVA + len(code))
    code.extend(bytes.fromhex("8b0b"))  # ECX = allocation counter.
    expect(bytes.fromhex("83f902"), condition=0x72)
    code.extend(b"\xb8" + struct.pack("<I", 37888) + bytes.fromhex("85c97405"))
    code.extend(b"\xb8" + struct.pack("<I", 19200))
    expect(bytes.fromhex("39442404"))
    if mode in ("null-first", "null-second"):
        failed_index = int(mode == "null-second")
        code.extend(bytes((0x83, 0xF9, failed_index, 0x75, 5)))
        code.extend(bytes.fromhex("31c0c20400"))
    elif mode == "overlapping-pools":
        code.extend(bytes.fromhex("83f90175068b4308c20400"))
    code.extend(bytes.fromhex("51ff742408"))  # Save the counter and push the original size for cdecl malloc.
    call(KERNEL_IAT)
    code.extend(bytes.fromhex("83c4045989448b08ff03"))
    code.extend(b"\xc3" if mode == "allocator-cdecl" else bytes.fromhex("c20400"))

    struct.pack_into("<I", code, release_relocation, IMAGE_BASE + TEXT_RVA + len(code))
    code.extend(bytes.fromhex("8b4b04"))  # ECX = free counter.
    expect(bytes.fromhex("83f902"), condition=0x72)
    expect(bytes.fromhex("8b448b0839442404"))
    code.append(0x50)
    call(KERNEL_IAT + 4)
    code.extend(bytes.fromhex("83c404ff4304"))
    code.extend(b"\xc3" if mode == "free-cdecl" else bytes.fromhex("c20400"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def test_miles_lifecycle(exe, root):
    target, report = root / "miles-lifecycle.exe", root / "miles-lifecycle-stubs.hpp"
    miles_lifecycle_fixture(target)
    result = invoke(exe, target, report, "--strict-stubs")
    assert result.returncode == 0 and report_rows(report) == [], result.stderr

    for mode, address, access, size, detail in (
        ("null-first", 0, "write", 37888, "Miles startup allocator returned null"),
        ("null-second", 0, "write", 19200, "Miles startup allocator returned null"),
        ("bad-target", 0x10000, "execute", 1, "outside executable image memory"),
        ("overlapping-pools", None, "write", 19200, "Miles startup allocator returned overlapping pools"),
    ):
        miles_lifecycle_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert (event["event"], event["access"], event["size"]) == ("invalid_guest_memory", access, size), event
        assert detail in event["detail"], event
        if address is not None:
            assert int(event["guest_address"], 16) == address, event
        else:
            assert int(event["guest_address"], 16) != 0, event

    for mode in ("allocator-cdecl", "free-cdecl"):
        miles_lifecycle_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert (event["event"], event["detail"]) == (
            "runtime_error", "Diagnostic stdcall callback did not return with callee stack balance"), event
    print("PASS: Miles startup/shutdown stdcall memory hooks, allocation sizes, FIFO release and checked callback failures")


def miles_digital_driver_fixture(path, output_mask):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)
    cursor = 0xD0

    def data(offset, value):
        assert IDATA_RAW + offset + len(value) <= RELOC_RAW
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        return IDATA_RVA + offset

    for index, (module, module_offset, lookup, iat, names) in enumerate((
        (b"mss32.dll", 0xB0, 0x40, 0x80, (
            b"_AIL_mem_use_malloc@4", b"_AIL_mem_use_free@4", b"_AIL_startup@0", b"_AIL_shutdown@0",
            b"_AIL_open_digital_driver@16", b"_AIL_close_digital_driver@4", b"_AIL_digital_configuration@16",
        )),
        (b"msvcr71.dll", 0xC0, 0x60, 0xA0, (b"malloc", b"free")),
    )):
        struct.pack_into("<5I", image, IDATA_RAW + index * 20, IDATA_RVA + lookup, 0, 0,
                         data(module_offset, module + b"\0"), IDATA_RVA + iat)
        for entry, name in enumerate(names):
            symbol = b"\0\0" + name + b"\0"
            name_rva = data(cursor, symbol)
            cursor += len(symbol)
            for table in (lookup, iat):
                struct.pack_into("<I", image, IDATA_RAW + table + 4 * entry, name_rva)

    sizes = (37888, 19200, 884, 1440, 58640, 43520, 448, 884, 1440, 58640, 43520)
    release_indices = (5, 3, 4, 2, 10, 8, 9, 7, 0, 1, 6)
    sizes_offset = (cursor + 3) & ~3
    sizes_rva = data(sizes_offset, struct.pack(f"<{len(sizes)}I", *sizes))
    releases_rva = data(sizes_offset + 4 * len(sizes), bytes(release_indices))

    # EBX points to two counters, saved guest allocation addresses, and canary-filled query storage.
    code = bytearray(bytes.fromhex("89e581ec8000000089e389e7b920000000b8a5a5a5a5fcf3ab31c08903894304"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        address(b"\xff\x15", slot)

    def expect(comparison, condition=0x74):
        code.extend(comparison + bytes((condition, 2, 0x0F, 0x0B)))

    def expect_field(offset, value):
        expect(bytes((0x81, 0x7B, offset)) + struct.pack("<I", value))

    def set_callback(slot):
        code.append(0x68)
        relocation = len(code)
        relocations.append(0x3000 | relocation)
        code.extend(bytes(4))
        call(FIXTURE_IAT + slot)
        return relocation

    def open_driver(allocation_index):
        code.extend(bytes.fromhex("6a006a026a106822560000"))
        call(FIXTURE_IAT + 16)
        expect(bytes((0x3B, 0x43, 8 + 4 * allocation_index)))
        code.extend(bytes.fromhex("89c6"))
        expect(bytes.fromhex("39dc"))

    alloc_callback = set_callback(0)
    free_callback = set_callback(4)
    call(FIXTURE_IAT + 8)
    expect(bytes.fromhex("83f801"))
    open_driver(2)
    expect_field(0, 7)
    for bit, offset in ((4, 0x50), (2, 0x48), (1, 0x40)):
        code.extend(bytes((0x8D, 0x43, offset, 0x50)) if output_mask & bit else b"\x6a\0")
    code.append(0x56)
    call(FIXTURE_IAT + 24)
    expect(bytes.fromhex("83f801"))
    expect(bytes.fromhex("39dc"))
    expect_field(0x40, 22050 if output_mask & 1 else 0xA5A5A5A5)
    expect_field(0x44, 0xA5A5A5A5)
    expect_field(0x48, 3 if output_mask & 2 else 0xA5A5A5A5)
    expect_field(0x4C, 0xA5A5A5A5)
    description = b"DirectSound - MSS Mixer\0"
    if not output_mask & 4:
        description = b"\xa5" * len(description)
    for index, (word,) in enumerate(struct.iter_unpack("<I", description)):
        expect_field(0x50 + index * 4, word)
    expect_field(0x68, 0xA5A5A5A5)

    code.append(0x56)
    call(FIXTURE_IAT + 20)
    expect(bytes.fromhex("85c0"))
    expect_field(4, 4)
    open_driver(7)
    expect_field(0, 11)
    call(FIXTURE_IAT + 12)  # Shutdown retires the reopened driver before releasing startup pools and cache.
    expect(bytes.fromhex("83f801"))
    expect_field(4, 11)
    expect(bytes.fromhex("39dc"))
    code.extend(bytes.fromhex("89ec31c0c3"))

    struct.pack_into("<I", code, alloc_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes.fromhex("8b0b83f90b"), condition=0x72)
    address(b"\xba", sizes_rva)
    expect(bytes.fromhex("8b048a39442404"))
    code.extend(bytes.fromhex("51ff742408"))
    call(KERNEL_IAT)
    code.extend(bytes.fromhex("83c4045989448b08ff03c20400"))

    struct.pack_into("<I", code, free_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes.fromhex("8b4b0483f90b"), condition=0x72)
    address(b"\xba", releases_rva)
    expect(bytes.fromhex("0fb60c0a8b448b0839442404"))
    code.append(0x50)
    call(KERNEL_IAT + 4)
    code.extend(bytes.fromhex("83c404ff4304c20400"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def test_miles_digital_driver(exe, root):
    target, report = root / "miles-digital-driver.exe", root / "miles-digital-driver-stubs.hpp"
    for output_mask in range(8):
        miles_digital_driver_fixture(target, output_mask)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (output_mask, result.stderr)
    print("PASS: Miles digital open/reopen, optional PCM configuration, ordered close and shutdown callbacks")


def miles_provider_fixture(path, mode):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)
    cursor = 0xE8

    def data(offset, value):
        assert IDATA_RAW + offset + len(value) <= RELOC_RAW
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        return IDATA_RVA + offset

    for index, (module, module_offset, lookup, iat, names) in enumerate((
        (b"mss32.dll", 0xC0, 0x50, 0x80, (
            b"_AIL_mem_use_malloc@4", b"_AIL_mem_use_free@4", b"_AIL_startup@0", b"_AIL_shutdown@0",
            b"_AIL_open_digital_driver@16", b"_AIL_close_digital_driver@4", b"_AIL_enumerate_3D_providers@12",
            b"_AIL_open_3D_provider@4", b"_AIL_close_3D_provider@4",
        )),
        (b"msvcr71.dll", 0xCC, 0xD8, 0xB0, (b"malloc", b"free")),
    )):
        struct.pack_into("<5I", image, IDATA_RAW + index * 20, IDATA_RVA + lookup, 0, 0,
                         data(module_offset, module + b"\0"), IDATA_RVA + iat)
        for entry, name in enumerate(names):
            symbol = b"\0\0" + name + b"\0"
            name_rva = data(cursor, symbol)
            cursor += len(symbol)
            for table in (lookup, iat):
                struct.pack_into("<I", image, IDATA_RAW + table + 4 * entry, name_rva)

    sizes = [37888, 19200, 884, 1440, 58640, 43520, 448]
    driver_releases = [5, 3, 4, 2, 0, 1, 6]
    if mode == "ownership":
        sizes += [252, 252]
        releases = [7, 8, *driver_releases]
    else:
        releases = driver_releases
    sizes_rva = RELOC_RVA + 0x100
    frees_rva = sizes_rva + 4 * len(sizes)
    provider_name = b"Miles Fast 2D Positional Audio\0"
    name_rva = frees_rva + len(releases)

    # EBX points to the counters, allocator return values and two independent enumeration records.
    code = bytearray(bytes.fromhex("89e583ec6089e389e7b918000000b8a5a5a5a5fcf3ab31c0890389430489434089434c"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        address(b"\xff\x15", slot)

    def expect(comparison, condition=0x74):
        code.extend(comparison + bytes((condition, 2, 0x0F, 0x0B)))

    def expect_byte_value(offset, value):
        expect(bytes((0x83, 0x7B, offset, value)))

    def set_callback(slot):
        code.append(0x68)
        relocation = len(code)
        relocations.append(0x3000 | relocation)
        code.extend(bytes(4))
        call(FIXTURE_IAT + slot)
        return relocation

    def enumerate_at(offset, result, invalid_field=None):
        for field in (8, 4, 0):
            if field == invalid_field:
                code.extend(b"\x68\0\0\x01\0")
            else:
                code.extend(bytes((0x8D, 0x43, offset + field, 0x50)))
        call(FIXTURE_IAT + 24)
        expect(bytes((0x83, 0xF8, result)))
        expect(bytes.fromhex("39dc"))

    def provider_call(slot, identifier, result):
        code.extend(bytes((0x6A, identifier)))
        call(FIXTURE_IAT + slot)
        expect(bytes((0x83, 0xF8, result)))

    alloc_callback = set_callback(0)
    free_callback = set_callback(4)
    call(FIXTURE_IAT + 8)
    expect(bytes.fromhex("83f801"))
    code.extend(bytes.fromhex("6a006a026a106822560000"))
    call(FIXTURE_IAT + 16)
    expect(bytes.fromhex("3b4310"))
    expect_byte_value(0, 7)
    if mode == "enumerate":
        enumerate_at(0x40, 1)
        expect_byte_value(0x40, 21)
        expect_byte_value(0x44, 21)
        code.extend(bytes.fromhex("8b734889f2"))  # ESI owns the stable name pointer for later comparisons.
        address(b"\xbf", name_rva)
        code.extend(b"\xb9" + struct.pack("<I", len(provider_name)))
        code.extend(bytes.fromhex("8a023a0774020f0b4247e2f4"))
        enumerate_at(0x4C, 1)
        expect_byte_value(0x4C, 21)
        expect_byte_value(0x50, 21)
        expect(bytes.fromhex("397354"))
        enumerate_at(0x40, 0, invalid_field=8)  # The end path must not access the unused name output.
        expect_byte_value(0x40, 0)
        expect_byte_value(0x44, 0)
        expect(bytes.fromhex("397348"))
        expect_byte_value(0x4C, 21)
        enumerate_at(0x40, 1)
        expect_byte_value(0x40, 21)
        expect_byte_value(0x44, 21)
        expect(bytes.fromhex("397348"))
    elif mode == "ownership":
        provider_call(28, 0, 4)
        provider_call(32, 21, 1)
        provider_call(28, 21, 0)
        expect_byte_value(0, 8)
        provider_call(28, 21, 2)
        expect_byte_value(0, 8)
        provider_call(32, 0, 1)
        expect_byte_value(4, 0)
        provider_call(32, 21, 1)
        provider_call(32, 21, 1)
        expect_byte_value(4, 1)
        provider_call(28, 21, 0)
        expect_byte_value(0, 9)
    else:
        enumerate_at(0x40, 1, invalid_field={"bad-cursor": 0, "bad-provider": 4, "bad-name": 8}[mode])

    call(FIXTURE_IAT + 12)
    expect(bytes.fromhex("83f801"))
    expect_byte_value(4, len(releases))
    expect(bytes.fromhex("39dc"))
    code.extend(bytes.fromhex("89ec31c0c3"))

    struct.pack_into("<I", code, alloc_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes((0x8B, 0x0B, 0x83, 0xF9, len(sizes))), condition=0x72)
    address(b"\xba", sizes_rva)
    expect(bytes.fromhex("8b048a39442404"))
    code.extend(bytes.fromhex("51ff742408"))
    call(IDATA_RVA + 0xB0)
    code.extend(bytes.fromhex("83c4045989448b08ff03c20400"))

    struct.pack_into("<I", code, free_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes((0x8B, 0x4B, 0x04, 0x83, 0xF9, len(releases))), condition=0x72)
    address(b"\xba", frees_rva)
    expect(bytes.fromhex("0fb60c0a8b448b0839442404"))
    code.append(0x50)
    call(IDATA_RVA + 0xB4)
    code.extend(bytes.fromhex("83c404ff4304c20400"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    constants = struct.pack(f"<{len(sizes)}I", *sizes) + bytes(releases) + provider_name
    image[RELOC_RAW + 0x100:RELOC_RAW + 0x100 + len(constants)] = constants
    path.write_bytes(image)


def test_miles_provider(exe, root):
    target, report = root / "miles-provider.exe", root / "miles-provider-stubs.hpp"
    for mode in ("enumerate", "ownership"):
        miles_provider_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, result.stderr)
    for mode in ("bad-cursor", "bad-provider", "bad-name"):
        miles_provider_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert (event["event"], event["access"], event["size"], event["guest_address"]) == (
            "invalid_guest_memory", "write", 4, "0x00010000"), event
    print("PASS: Miles Fast 2D provider enumeration, stable name, checked outputs and owned open/close callbacks")


def miles_voice_fixture(path, *, unmapped_allocation=False):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)
    idata = IDATA_RVA
    symbols = bytearray()
    names_offset = 0x70

    def data(offset, value):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        return idata + offset

    for index, (module, offset, lookup, iat, names) in enumerate((
        (b"mss32.dll", 0xE0, 0x40, 0x80, (
            b"_AIL_mem_use_malloc@4", b"_AIL_mem_use_free@4", b"_AIL_startup@0", b"_AIL_shutdown@0",
            b"_AIL_open_digital_driver@16", b"_AIL_open_3D_provider@4", b"_AIL_allocate_3D_sample_handle@4",
            b"_AIL_allocate_sample_handle@4", b"_AIL_release_3D_sample_handle@4", b"_AIL_release_sample_handle@4",
            b"_AIL_3D_sample_status@4", b"_AIL_sample_status@4", b"_AIL_sample_playback_rate@4", b"_AIL_init_sample@4",
        )),
        (b"msvcr71.dll", 0xEC, 0xC0, 0xD0, (b"malloc", b"free")),
    )):
        struct.pack_into("<5I", image, IDATA_RAW + index * 20, idata + lookup, 0, 0,
                         data(offset, module + b"\0"), idata + iat)
        for entry, name in enumerate(names):
            symbol_rva = RELOC_RVA + names_offset + len(symbols)
            symbols.extend(b"\0\0" + name + b"\0")
            for table in (lookup, iat):
                struct.pack_into("<I", image, IDATA_RAW + table + 4 * entry, symbol_rva)

    sizes = data(0x110, struct.pack("<8I", 37888, 19200, 884, 1440, 58640, 43520, 448, 252))
    owner_releases = data(0x130, bytes((7, 5, 3, 4, 2, 0, 1, 6)))
    # EBX holds callback counters and exact guest heap addresses. ESI holds the digital driver.
    code = bytearray(bytes.fromhex("89e581ec6001000089e331c08903894304"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(index):
        address(b"\xff\x15", FIXTURE_IAT + index * 4)

    def expect(comparison, condition=0x74):
        code.extend(comparison + bytes((condition, 2, 0x0F, 0x0B)))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<I", value))

    def set_callback(index):
        code.append(0x68)
        offset = len(code)
        relocations.append(0x3000 | offset)
        code.extend(bytes(4))
        call(index)
        return offset

    def callback_location(operand):
        struct.pack_into("<I", code, operand, IMAGE_BASE + TEXT_RVA + len(code))

    def jump(condition):
        code.extend(bytes((condition, 0)))
        return len(code) - 1

    def connect_jmp(operand, target=None):
        if target is None:
            target = len(code)
        struct.pack_into("<b", code, operand, target - operand - 1)

    alloc_callback = set_callback(0)
    free_callback = set_callback(1)
    call(2)
    expect_eax(1)
    code.extend(bytes.fromhex("6a006a026a106822560000"))
    call(4)
    expect(bytes.fromhex("3b4310"))
    code.extend(bytes.fromhex("89c66a15"))
    call(5)
    expect_eax(0)
    code.extend(bytes.fromhex("31ff"))
    allocation_loop = len(code)
    code.extend(bytes.fromhex("6a15"))
    call(6)
    expect(bytes.fromhex("3b44bb28"))  # Each handle equals its exact 40-byte callback address.
    code.extend(bytes.fromhex("4783ff40"))
    connect_jmp(jump(0x72), allocation_loop)
    expect(bytes.fromhex("833b48"))
    code.append(0x56)
    call(7)
    expect_eax(0)
    expect(bytes.fromhex("833b48"))
    code.extend(bytes.fromhex("6a15"))
    call(6)
    expect_eax(0)
    expect(bytes.fromhex("833b49"))
    expect(bytes.fromhex("837b0401"))

    code.extend(bytes.fromhex("ff7328"))
    call(10)
    expect_eax(2)
    code.extend(bytes.fromhex("ff7328"))
    call(8)
    expect_eax(1)
    code.append(0x56)
    call(7)
    expect(bytes.fromhex("3b431c"))  # Ordinary allocation reuses slot zero inside the owned driver output pool.
    code.extend(bytes.fromhex("89c757"))
    call(11)
    expect_eax(2)
    code.append(0x57)
    call(13)
    expect_eax(1)
    code.append(0x57)
    call(12)
    expect_eax(11025)
    code.append(0x57)
    call(9)
    expect_eax(1)
    expect(bytes.fromhex("837b0402"))
    call(3)
    expect_eax(1)
    expect(bytes.fromhex("837b0449"))
    expect(bytes.fromhex("39dc"))
    code.extend(bytes.fromhex("89ec31c0c3"))

    callback_location(alloc_callback)
    code.extend(bytes.fromhex("8b0b"))
    expect(bytes.fromhex("83f949"), condition=0x72)
    code.extend(bytes.fromhex("b82800000083f908"))
    skip_table = jump(0x73)
    address(b"\xba", sizes)
    code.extend(bytes.fromhex("8b048a"))
    connect_jmp(skip_table)
    expect(bytes.fromhex("39442404"))
    if unmapped_allocation:
        code.extend(bytes.fromhex("83f9087508b800000100c20400"))  # First 3D callback returns unmapped 0x10000.
    code.extend(bytes.fromhex("51ff742408"))
    address(b"\xff\x15", idata + 0xD0)
    code.extend(bytes.fromhex("83c4045989448b08ff03c20400"))

    callback_location(free_callback)
    code.extend(bytes.fromhex("8b4b04"))
    expect(bytes.fromhex("83f949"), condition=0x72)
    code.extend(bytes.fromhex("b84800000085c9"))
    transient = jump(0x74)
    code.extend(bytes.fromhex("8d410783f941"))
    positional = jump(0x72)
    code.extend(bytes.fromhex("83e941"))
    address(b"\xba", owner_releases)
    code.extend(bytes.fromhex("0fb6040a"))
    connect_jmp(transient)
    connect_jmp(positional)
    expect(bytes.fromhex("8b44830839442404"))
    code.append(0x50)
    address(b"\xff\x15", idata + 0xD4)
    code.extend(bytes.fromhex("83c404ff4304c20400"))

    assert len(code) <= IDATA_RAW - TEXT_RAW
    assert 8 + 2 * (len(relocations) + len(relocations) % 2) <= names_offset
    assert names_offset + len(symbols) <= 0x200
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    first = RELOC_RAW + names_offset
    image[first:first + len(symbols)] = symbols
    path.write_bytes(image)



def test_miles_shared_voice_pool(exe, root):
    target, report = root / "miles-shared-voices.exe", root / "miles-shared-voices-stubs.hpp"
    miles_voice_fixture(target)
    result = invoke(exe, target, report, "--strict-stubs")
    assert result.returncode == 0 and report_rows(report) == [], result.stderr
    miles_voice_fixture(target, unmapped_allocation=True)
    result = invoke(exe, target, report, "--strict-stubs")
    event, = map(json.loads, result.stderr.splitlines())
    assert result.returncode == 1 and report_rows(report) == [], event
    assert (event["event"], event["access"], event["size"], event["guest_address"]) == (
        "invalid_guest_memory", "write", 40, "0x00010000"), event
    print("PASS: Miles shared sample capacity, checked guest ownership, ordinary reuse and shutdown cleanup")


def miles_stream_fixture(path, mode, position_mask=3):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)
    struct.pack_into("<I", image, 0x80 + 24 + 108, 80)
    imported_strings = bytearray()
    strings_offset = 0x80

    def imported(value):
        rva = RELOC_RVA + strings_offset + len(imported_strings)
        imported_strings.extend(value + b"\0")
        return rva

    for index, (module, lookup, iat, names) in enumerate((
        (b"mss32.dll", 0x50, 0x80, (
            b"_AIL_mem_use_malloc@4", b"_AIL_mem_use_free@4", b"_AIL_startup@0", b"_AIL_shutdown@0",
            b"_AIL_open_digital_driver@16", b"_AIL_open_stream@12", b"_AIL_close_stream@4",
            b"_AIL_stream_ms_position@12", b"_AIL_allocate_sample_handle@4",
        )),
        (b"msvcr71.dll", 0xD0, 0xB0, (b"malloc", b"free")),
        (b"kernel32.dll", 0xE0, 0xC0, (b"GetLastError", b"CloseHandle")),
    )):
        struct.pack_into("<5I", image, IDATA_RAW + index * 20, IDATA_RVA + lookup, 0, 0, imported(module),
                         IDATA_RVA + iat)
        for entry, name in enumerate(names):
            name_rva = imported(b"\0\0" + name)
            for table in (lookup, iat):
                struct.pack_into("<I", image, IDATA_RAW + table + 4 * entry, name_rva)

    def data(offset, value):
        assert IDATA_RAW + offset + len(value) <= RELOC_RAW
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        return IDATA_RVA + offset

    short_path = data(0xF0, b"STREAM-SHORT.WAV\0")
    threshold_path = data(0x108, b"STREAM-THRESHOLD.WAV\0")
    long_path = data(0x120, b"STREAM-LONG.WAV\0")
    missing_path = data(0x138, b"STREAM-MISSING.WAV\0")
    sizes = [37888, 19200, 884, 1440, 58640, 43520, 448]
    owner_releases = [5, 3, 4, 2, 0, 1, 6]
    if mode == "missing":
        sizes += [272]
        releases = [7, *owner_releases]
    elif mode == "full":
        sizes += [272, 16]
        releases = [8, 7, *owner_releases]
    elif mode == "long":
        sizes += [272, 16, 16384, 16384, 16384]
        releases = [9, 10, 11, 8, 7, *owner_releases]
    elif mode == "implicit":
        sizes += [272, 16, 61438, 272, 16, 16384, 16384, 16384]
        releases = [12, 13, 14, 11, 10, 9, 8, 7, *owner_releases]
    else:
        sizes += [272, 16, 61438]
        releases = [9, 8, 7, *owner_releases]
    sizes_rva = data(0x160, struct.pack(f"<{len(sizes)}I", *sizes))
    frees_rva = data(0x1A0, bytes(releases))

    # EBX holds allocation counters, callback addresses, and guarded position outputs.
    code = bytearray(bytes.fromhex("89e583ec7089e389e7b91c000000b8a5a5a5a5fcf3ab31c08903894304"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        address(b"\xff\x15", FIXTURE_IAT + slot)

    def expect(comparison, condition=0x74):
        code.extend(comparison + bytes((condition, 2, 0x0F, 0x0B)))

    def expect_eax(value):
        expect(b"\x3d" + struct.pack("<I", value))

    def expect_field(offset, value):
        expect(bytes((0x81, 0x7B, offset)) + struct.pack("<I", value))

    def set_callback(slot):
        code.append(0x68)
        offset = len(code)
        relocations.append(0x3000 | offset)
        code.extend(bytes(4))
        call(slot)
        return offset

    def open_stream(filename, index):
        code.extend(b"\x6a\0")
        address(b"\x68", filename)
        code.append(0x56)
        call(20)
        if index is None:
            expect_eax(0)
        else:
            expect(bytes((0x3B, 0x43, 8 + 4 * index)))
            code.extend(bytes.fromhex("89c7"))
        expect(bytes.fromhex("39dc"))

    def position(duration):
        if mode == "bad-position":
            code.extend(bytes.fromhex("6800000100"))
        else:
            code.extend(bytes.fromhex("8d435850") if position_mask & 2 else b"\x6a\0")
        code.extend(bytes.fromhex("8d435050") if position_mask & 1 else b"\x6a\0")
        code.append(0x57)
        call(28)
        expect_eax(0)
        expect_field(0x50, duration if position_mask & 1 else 0xA5A5A5A5)
        expect_field(0x54, 0xA5A5A5A5)
        expect_field(0x58, 0 if position_mask & 2 else 0xA5A5A5A5)
        expect_field(0x5C, 0xA5A5A5A5)

    alloc_callback = set_callback(0)
    free_callback = set_callback(4)
    call(8)
    expect_eax(1)
    code.extend(bytes.fromhex("6a006a026a106822560000"))
    call(16)
    expect(bytes.fromhex("3b431089c6"))  # HDIGDRIVER is the 884-byte callback allocation.
    if mode == "full":
        code.extend(bytes.fromhex("31ff"))
        loop = len(code)
        code.append(0x56)
        call(32)
        expect(bytes.fromhex("69cfa8020000034b1c39c8"))
        code.extend(bytes.fromhex("4783ff4072"))
        code.extend(struct.pack("<b", loop - len(code) - 1))
    if mode in ("missing", "full"):
        code.extend(b"\x6a\0")
        address(b"\xff\x15", IDATA_RVA + 0xC4)  # Seed LastError with CloseHandle(NULL).
        open_stream(missing_path if mode == "missing" else short_path, None)
        address(b"\xff\x15", IDATA_RVA + 0xC0)
        expect_eax(2 if mode == "missing" else 0)
        expect_field(0, len(sizes))
        expect_field(4, 1 if mode == "missing" else 2)
    else:
        open_stream(long_path if mode == "long" else short_path, 7)
        position(3183 if mode == "long" else 1393)
        if mode == "implicit":
            open_stream(threshold_path, 10)
            expect_field(4, 0)
        else:
            code.append(0x57)
            call(24)
            expect_eax(1)
            expect_field(4, 5 if mode == "long" else 3)
            code.append(0x56)
            call(32)
            expect(bytes.fromhex("3b431c"))  # The closed stream returned ordinary slot zero.
        expect_field(0, len(sizes))
    call(12)
    expect_eax(1)
    expect_field(4, len(releases))
    expect(bytes.fromhex("39dc"))
    code.extend(bytes.fromhex("89ec31c0c3"))

    struct.pack_into("<I", code, alloc_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes((0x8B, 0x0B, 0x83, 0xF9, len(sizes))), condition=0x72)
    address(b"\xba", sizes_rva)
    expect(bytes.fromhex("8b048a39442404"))
    code.extend(bytes.fromhex("51ff742408"))
    address(b"\xff\x15", IDATA_RVA + 0xB0)
    code.extend(bytes.fromhex("83c4045989448b08ff03c20400"))

    struct.pack_into("<I", code, free_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes((0x8B, 0x4B, 0x04, 0x83, 0xF9, len(releases))), condition=0x72)
    address(b"\xba", frees_rva)
    expect(bytes.fromhex("0fb60c0a8b448b0839442404"))
    code.append(0x50)
    address(b"\xff\x15", IDATA_RVA + 0xB4)
    code.extend(bytes.fromhex("83c404ff4304c20400"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    assert 8 + 2 * (len(relocations) + len(relocations) % 2) <= strings_offset
    assert strings_offset + len(imported_strings) <= 0x200
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    start = RELOC_RAW + strings_offset
    image[start:start + len(imported_strings)] = imported_strings
    path.write_bytes(image)


def test_miles_pcm_streams(exe, root):
    for name, length in (("short", 61438), ("threshold", 61440), ("long", 140352)):
        header = struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", length + 36, b"WAVE", b"fmt ", 16, 1, 1,
                             22050, 44100, 2, 16, b"data", length)
        (root / f"stream-{name}.wav").write_bytes(header + bytes(length))

    target, report = root / "miles-stream.exe", root / "miles-stream-stubs.hpp"
    cases = [("short", mask) for mask in range(4)]
    cases.extend((mode, 3) for mode in ("long", "implicit", "missing", "full"))
    for mode, mask in cases:
        miles_stream_fixture(target, mode, mask)
        result = invoke(exe, target, report, "--strict-stubs", "--data-dir", root)
        assert result.returncode == 0 and report_rows(report) == [], (mode, mask, result.stderr)

    miles_stream_fixture(target, "bad-position")
    result = invoke(exe, target, report, "--strict-stubs", "--data-dir", root)
    event, = map(json.loads, result.stderr.splitlines())
    assert result.returncode == 1 and report_rows(report) == [], event
    assert (event["event"], event["access"], event["size"], event["guest_address"]) == (
        "invalid_guest_memory", "write", 4, "0x00010000"), event
    print("PASS: Miles PCM stream callbacks, threshold, isolated close, sandbox failure and checked millisecond outputs")


def miles_listener_fixture(path, *, explicit_close):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)
    struct.pack_into("<I", image, 0x80 + 24 + 108, 80)
    imported_strings = bytearray()
    strings_offset = 0x80

    def imported(value):
        rva = RELOC_RVA + strings_offset + len(imported_strings)
        imported_strings.extend(value + b"\0")
        return rva

    for index, (module, lookup, iat, names) in enumerate((
        (b"mss32.dll", 0x50, 0x80, (
            b"_AIL_mem_use_malloc@4", b"_AIL_mem_use_free@4", b"_AIL_startup@0", b"_AIL_shutdown@0",
            b"_AIL_open_digital_driver@16", b"_AIL_open_3D_provider@4", b"_AIL_open_3D_listener@4",
            b"_AIL_close_3D_listener@4", b"_AIL_allocate_sample_handle@4",
        )),
        (b"msvcr71.dll", 0xD0, 0xB0, (b"malloc", b"free")),
        (b"kernel32.dll", 0xE0, 0xC0, (b"GetLastError", b"CloseHandle")),
    )):
        struct.pack_into("<5I", image, IDATA_RAW + index * 20, IDATA_RVA + lookup, 0, 0, imported(module),
                         IDATA_RVA + iat)
        for entry, name in enumerate(names):
            name_rva = imported(b"\0\0" + name)
            for table in (lookup, iat):
                struct.pack_into("<I", image, IDATA_RAW + table + 4 * entry, name_rva)

    sizes = [37888, 19200, 884, 1440, 58640, 43520, 448, 252, 40, 40]
    releases = [7, 5, 3, 4, 2, 0, 1, 6]
    if explicit_close:
        sizes.append(40)
        releases[:0] = [9, 8, 10]
    else:
        releases[:0] = [8, 9]
    sizes_offset = 0x110
    struct.pack_into(f"<{len(sizes)}I", image, IDATA_RAW + sizes_offset, *sizes)
    frees_offset = 0x150
    image[IDATA_RAW + frees_offset:IDATA_RAW + frees_offset + len(releases)] = bytes(releases)

    # EBX holds two callback counters, followed by the addresses returned by the guest allocator.
    code = bytearray(bytes.fromhex("89e583ec4889e331c08903894304"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        address(b"\xff\x15", FIXTURE_IAT + slot)

    def expect(comparison, condition=0x74):
        code.extend(comparison + bytes((condition, 2, 0x0F, 0x0B)))

    def expect_eax(result):
        expect(bytes((0x83, 0xF8, result)))

    def expect_counter(offset, result):
        expect(bytes((0x83, 0x7B, offset, result)))

    def set_callback(slot):
        code.append(0x68)
        offset = len(code)
        relocations.append(0x3000 | offset)
        code.extend(bytes(4))
        call(slot)
        return offset

    def open_listener(index):
        code.extend(bytes.fromhex("6a15"))
        call(24)
        expect(bytes((0x3B, 0x43, 8 + index * 4)))
        expect(bytes.fromhex("39dc"))

    def close_listener(index):
        code.extend(bytes((0xFF, 0x73, 8 + index * 4)))
        call(28)
        expect_eax(1)
        expect(bytes.fromhex("39dc"))

    alloc_callback = set_callback(0)
    free_callback = set_callback(4)
    call(8)
    expect_eax(1)
    code.extend(bytes.fromhex("6a006a026a106822560000"))
    call(16)
    expect(bytes.fromhex("3b4310"))
    code.extend(bytes.fromhex("6a15"))
    call(20)
    expect_eax(0)
    code.extend(b"\x6a\0")
    address(b"\xff\x15", IDATA_RVA + 0xC4)  # CloseHandle(NULL) seeds guest LastError with 6.
    code.extend(b"\x6a\0")
    call(24)
    expect_eax(0)
    code.extend(b"\x6a\0")
    call(28)
    expect_eax(1)
    expect_counter(0, 8)
    expect_counter(4, 0)
    open_listener(8)
    open_listener(9)
    expect(bytes.fromhex("3b4328"), condition=0x75)
    expect_counter(0, 10)
    code.extend(bytes.fromhex("ff7310"))
    call(32)
    expect(bytes.fromhex("3b431c"))  # Neither listener consumed ordinary voice slot zero.
    if explicit_close:
        close_listener(9)
        close_listener(9)
        expect_counter(4, 1)
        close_listener(8)
        open_listener(10)
        close_listener(10)
        expect_counter(0, 11)
        expect_counter(4, 3)
    address(b"\xff\x15", IDATA_RVA + 0xC0)
    expect_eax(6)
    call(12)
    expect_eax(1)
    expect_counter(4, len(releases))
    expect(bytes.fromhex("39dc"))
    code.extend(bytes.fromhex("89ec31c0c3"))

    struct.pack_into("<I", code, alloc_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes((0x8B, 0x0B, 0x83, 0xF9, len(sizes))), condition=0x72)
    address(b"\xba", IDATA_RVA + sizes_offset)
    expect(bytes.fromhex("8b048a39442404"))
    code.extend(bytes.fromhex("51ff742408"))
    address(b"\xff\x15", IDATA_RVA + 0xB0)
    code.extend(bytes.fromhex("83c4045989448b08ff03c20400"))

    struct.pack_into("<I", code, free_callback, IMAGE_BASE + TEXT_RVA + len(code))
    expect(bytes((0x8B, 0x4B, 0x04, 0x83, 0xF9, len(releases))), condition=0x72)
    address(b"\xba", IDATA_RVA + frees_offset)
    expect(bytes.fromhex("0fb60c0a8b448b0839442404"))
    code.append(0x50)
    address(b"\xff\x15", IDATA_RVA + 0xB4)
    code.extend(bytes.fromhex("83c404ff4304c20400"))

    assert len(code) <= IDATA_RAW - TEXT_RAW
    assert 8 + 2 * (len(relocations) + len(relocations) % 2) <= strings_offset
    assert strings_offset + len(imported_strings) <= 0x200
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    start = RELOC_RAW + strings_offset
    image[start:start + len(imported_strings)] = imported_strings
    path.write_bytes(image)


def test_miles_listeners(exe, root):
    target, report = root / "miles-listener.exe", root / "miles-listener-stubs.hpp"
    for explicit_close in (True, False):
        miles_listener_fixture(target, explicit_close=explicit_close)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (explicit_close, result.stderr)
    print("PASS: Miles listener identity, 40-byte guest ownership, close/reopen and shutdown cleanup")


def legacy_string_import_fixture(path, length):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:RELOC_RAW] = bytes(RELOC_RAW - IDATA_RAW)
    struct.pack_into("<I", image, 0x80 + 24 + 108, 80)

    def data(offset, value):
        assert IDATA_RAW + offset + len(value) <= RELOC_RAW
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
        return IDATA_RVA + offset

    for index, (module, module_offset, lookup, iat, entries) in enumerate((
        (b"MSVCP71.dll", 0xB0, 0x50, 0x80, ((LEGACY_STRING_CSTR, 0xD8), (LEGACY_STRING_DESTRUCTOR, 0x128))),
        (b"kernel32.dll", 0xBC, 0x60, 0xA0, (("GetLastError", 0x174), ("CloseHandle", 0x184))),
        (b"MSVCR71.dll", 0xCC, 0x70, 0x90, (("malloc", 0x194), ("free", 0x1A0))),
    )):
        struct.pack_into("<5I", image, IDATA_RAW + index * 20, IDATA_RVA + lookup, 0, 0,
                         data(module_offset, module + b"\0"), IDATA_RVA + iat)
        for entry, (name, offset) in enumerate(entries):
            name_rva = data(offset, b"\0\0" + name.encode("ascii") + b"\0")
            for table in (lookup, iat):
                struct.pack_into("<I", image, IDATA_RAW + table + 4 * entry, name_rva)

    text = bytes(65 + index % 26 for index in range(length)) + b"\0"
    return image, data(0x1A8, text), text


def legacy_string_cstr_fixture(path, length, mode="valid"):
    image, text_rva, _ = legacy_string_import_fixture(path, length)
    capacity = length | 15
    code = bytearray(bytes.fromhex("89e583ec488d7424046a00"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(iat):
        address(b"\xff\x15", iat)

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def expect_field(offset, value):
        expect(bytes((0x81, 0x7E, offset & 0xFF)) + struct.pack("<I", value))

    call(KERNEL_IAT + 4)
    expect(bytes.fromhex("85c0"))
    code.extend(bytes.fromhex("89e7b912000000b8a5a5a5a5fcf3ab"))
    if mode == "bad-source":
        code.extend(bytes.fromhex("6800000100"))
    else:
        address(b"\x68", text_rva)
    if mode == "bad-object":
        code.extend(bytes.fromhex("8d4df8"))
    elif mode == "readonly-object":
        address(b"\xb9", text_rva)
    else:
        code.extend(bytes.fromhex("89f1"))
    call(FIXTURE_IAT)
    expect(bytes.fromhex("39f0"))  # EAX=this
    expect(bytes.fromhex("8d45b839c4"))  # One callee-cleaned argument.
    expect_field(-4, 0xA5A5A5A5)
    expect_field(0, 0xA5A5A5A5)
    expect_field(20, length)
    expect_field(24, capacity)
    expect_field(28, 0xA5A5A5A5)
    if capacity > 15:
        code.extend(bytes.fromhex("8b5e0489da"))  # EBX = allocation, EDX = comparison cursor.
        for offset in (8, 12, 16):
            expect_field(offset, 0xA5A5A5A5)
    else:
        code.extend(bytes.fromhex("8d5604"))
        for offset in range(5 + length, 20):
            expect(bytes((0x80, 0x7E, offset, 0xA5)))
    address(b"\xbf", text_rva)
    code.extend(b"\xb9" + struct.pack("<I", length + 1))
    code.extend(bytes.fromhex("8a023a0774020f0b4247e2f4"))  # Compare the characters and NUL.
    if mode == "forged-owner":
        code.extend(bytes.fromhex("895e24c746341c000000c746381f0000008d4e20"))
    else:
        if mode == "corrupt-guard":
            code.extend(bytes.fromhex("80732001"))  # Toggle the first trailing guard byte.
        elif mode == "freed-reused":
            code.append(0x53)
            call(IDATA_RVA + 0x94)
            code.extend(bytes.fromhex("83c4046a20"))
            call(IDATA_RVA + 0x90)
            code.extend(bytes.fromhex("83c404"))
            expect(bytes.fromhex("39d8"))
        code.extend(bytes.fromhex("89f1"))
    call(FIXTURE_IAT + 4)
    expect(bytes.fromhex("807e0400"))
    expect_field(20, 0)
    expect_field(24, 15)
    expect_field(28, 0xA5A5A5A5)
    if capacity > 15:
        code.extend(b"\x68" + struct.pack("<I", capacity + 1))
        call(IDATA_RVA + 0x90)
        code.extend(bytes.fromhex("83c404"))
        expect(bytes.fromhex("39d8"))  # Released backing is reusable at the same address.
        code.append(0x50)
        call(IDATA_RVA + 0x94)
        code.extend(bytes.fromhex("83c404"))
    call(KERNEL_IAT)
    expect(bytes.fromhex("83f806"))
    expect(bytes.fromhex("8d45b839c4"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def legacy_string_copy_fixture(path, length, copied_length, mode="valid"):
    image, text_rva, text = legacy_string_import_fixture(path, length)
    copy_name_offset = 0x100
    for table in (0x58, 0x88):
        struct.pack_into("<I", image, IDATA_RAW + table, RELOC_RVA + copy_name_offset)
    expected = bytearray(text[:copied_length] + b"\0")
    if mode == "embedded":
        expected[1] = 0
    expected_offset = 0x1D0
    image[IDATA_RAW + expected_offset:IDATA_RAW + expected_offset + len(expected)] = expected

    code = bytearray(bytes.fromhex("89e583ec5089e7b914000000b8a5a5a5a5fcf3ab8d7424048d7c2424"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        address(b"\xff\x15", slot)

    def expect(comparison, condition=0x74):
        code.extend(comparison + bytes((condition, 2, 0x0F, 0x0B)))

    def expect_field(obj, offset, value):
        expect(bytes((0x81, obj, offset & 0xFF)) + struct.pack("<I", value))

    def expect_contents(obj, capacity):
        expect_field(obj, 0, 0xA5A5A5A5)
        expect_field(obj, 20, copied_length)
        expect_field(obj, 24, capacity)
        if obj == 0x7F:
            expect_field(obj, 28, 0xA5A5A5A5)
        opcode = 0x8B if capacity > 15 else 0x8D
        code.extend(bytes((opcode, 0x56 if obj == 0x7E else 0x57, 4)))  # EDX = bytes.
        address(b"\xbb", IDATA_RVA + expected_offset)
        code.extend(b"\xb9" + struct.pack("<I", len(expected)))
        code.extend(bytes.fromhex("8a023a0374020f0b4243e2f4"))

    address(b"\x68", text_rva)
    code.extend(bytes.fromhex("89f1"))
    call(FIXTURE_IAT)  # Construct the source through the real const-char thunk.
    if copied_length != length:
        code.extend(b"\xc7\x46\x14" + struct.pack("<I", copied_length))
        code.extend(bytes((0x8B, 0x5E, 4, 0xC6, 0x43, copied_length, 0)))
    if mode == "embedded":
        code.extend(bytes.fromhex("8d5e04c6430100"))
    elif mode == "bad-layout":
        code.extend(bytes.fromhex("c7461420000000"))
    elif mode == "bad-ownership":
        code.extend(bytes.fromhex("c746182f000000"))

    code.extend(bytes.fromhex("6800000100") if mode == "bad-source" else b"\x56")
    if mode == "overlap-object":
        code.extend(bytes.fromhex("8d4e04"))
    elif mode == "overlap-backing":
        code.extend(bytes.fromhex("8b4e04"))
    else:
        code.extend(bytes.fromhex("89f9"))
    call(FIXTURE_IAT + 8)
    expect(bytes.fromhex("39f8"))  # EAX=this
    expect(bytes.fromhex("8d45b039c4"))  # One callee-cleaned argument.
    expect_contents(0x7E, length | 15)
    expect_contents(0x7F, copied_length | 15)
    if copied_length > 15:
        expect(bytes.fromhex("8b46043b4704"), condition=0x75)

    if mode == "reverse":
        code.extend(bytes.fromhex("89f9"))
        call(FIXTURE_IAT + 4)
        expect_contents(0x7E, length | 15)
        code.extend(bytes.fromhex("89f1"))
    else:
        code.extend(bytes.fromhex("89f1"))
        call(FIXTURE_IAT + 4)
        expect_contents(0x7F, copied_length | 15)
        code.extend(bytes.fromhex("89f9"))
    call(FIXTURE_IAT + 4)
    for obj in (0x7E, 0x7F):
        expect_field(obj, 20, 0)
        expect_field(obj, 24, 15)
    expect(bytes.fromhex("8d45b039c4"))
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    name = b"\0\0" + LEGACY_STRING_COPY.encode("ascii") + b"\0"
    image[RELOC_RAW + copy_name_offset:RELOC_RAW + copy_name_offset + len(name)] = name
    path.write_bytes(image)


def test_legacy_string_cstr(exe, root):
    target, report = root / "legacy-string-cstr.exe", root / "legacy-string-cstr-stubs.hpp"
    for length in (0, 15, 16, 28, 31, 32, 48):
        legacy_string_cstr_fixture(target, length)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (length, result.stderr)
    for mode, access, address, size in (
        ("bad-source", "read_string", 0x10000, 1), ("bad-object", "write", 0x7003FFF4, 28),
        ("readonly-object", "write", IMAGE_BASE + IDATA_RVA + 0x1A8, 28),
    ):
        legacy_string_cstr_fixture(target, 28, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], event
        assert (event["event"], event["guest_address"], event["access"], event["size"]) == (
            "invalid_guest_memory", f"0x{address:08x}", access, size), event
    for mode, reason in (("forged-owner", "external_storage"), ("freed-reused", "external_storage"),
                         ("corrupt-guard", "allocation_guard")):
        legacy_string_cstr_fixture(target, 28, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], event
        assert (event["event"], event["reason"], event["symbol"]) == (
            "unsupported_crt_string_destructor", reason, LEGACY_STRING_DESTRUCTOR), event
    print("PASS: legacy x86 thiscall C-string constructor, exact inline/external layout and guarded owned cleanup")


def test_legacy_string_copy(exe, root):
    target, report = root / "legacy-string-copy.exe", root / "legacy-string-copy-stubs.hpp"
    for length, copied_length, mode in (
        (0, 0, "valid"), (15, 15, "valid"), (16, 16, "valid"), (28, 28, "valid"),
        (28, 28, "reverse"), (28, 5, "valid"), (32, 28, "valid"), (5, 5, "embedded"),
    ):
        legacy_string_copy_fixture(target, length, copied_length, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (length, copied_length, mode, result.stderr)
    for mode, reason in (
        ("bad-layout", "source_layout"), ("bad-ownership", "source_external_storage"),
        ("overlap-object", "overlapping_objects"), ("overlap-backing", "overlapping_source_storage"),
    ):
        legacy_string_copy_fixture(target, 28, 28, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], event
        assert (event["event"], event["reason"], event["symbol"]) == (
            "unsupported_crt_string_constructor", reason, LEGACY_STRING_COPY), event
    legacy_string_copy_fixture(target, 28, 28, "bad-source")
    result = invoke(exe, target, report, "--strict-stubs")
    event, = map(json.loads, result.stderr.splitlines())
    assert result.returncode == 1 and report_rows(report) == [], event
    assert (event["event"], event["guest_address"], event["access"], event["size"]) == (
        "invalid_guest_memory", "0x00010000", "read", 28), event
    print("PASS: legacy x86 thiscall string copy, counted bytes, independent ownership and source bounds")


def legacy_string_destructor_fixture(path, mode):
    atoi_fixture(path, invalid=0)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBC] = b"MSVCP71.dll\0"
    name_rva = IDATA_RVA + 0x140
    name = b"\0\0" + LEGACY_STRING_DESTRUCTOR.encode("ascii") + b"\0"
    image[IDATA_RAW + 0x140:IDATA_RAW + 0x140 + len(name)] = name
    for table in (0x40, 0x80):
        struct.pack_into("<3I", image, IDATA_RAW + table, name_rva, 0, 0)

    text = {"inline": b"abc", "max-inline": b"123456789abcdef", "embedded": b"A\0B"}.get(mode, b"")
    value = bytearray(b"\xa5" * 28)
    value[4:4 + len(text) + 1] = text + b"\0"
    size = 16 if mode in ("external", "invalid-size") else len(text)
    capacity = {"external": 31, "invalid-capacity": 14, "zero-object": 0}.get(mode, 15)
    struct.pack_into("<II", value, 20, size, capacity)
    if mode == "zero-object":
        value = bytearray(28)
    elif mode == "external":
        struct.pack_into("<I", value, 4, 0x10000)
    elif mode == "unterminated":
        value[4] = ord("Z")
    readonly = IDATA_RVA + 0x1B0
    image[IDATA_RAW + 0x1B0:IDATA_RAW + 0x1B0 + len(value)] = value

    def guarded(object_bytes):
        return b"\xdf\x9b\x57\x13" + object_bytes + b"\xe0\xac\x68\x24"

    code = bytearray(bytes.fromhex("89e583ec286a00"))  # mov ebp,esp / sub esp,40 / push 0
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    address(bytes.fromhex("ff15"), KERNEL_IAT + 4)  # CloseHandle(NULL) sets guest LastError=6.
    if mode == "readonly":
        address(b"\xb9", readonly)
    elif mode == "null":
        code.extend(bytes.fromhex("31c9"))
    elif mode == "truncated":
        code.extend(bytes.fromhex("8d4df8"))  # Only 12 bytes remain mapped at EBP-8.
    else:
        for index, (word,) in enumerate(struct.iter_unpack("<I", guarded(value))):
            code.extend(bytes.fromhex("c74424") + struct.pack("<BI", index * 4, word))
        code.extend(bytes.fromhex("8d4c2404"))  # ECX holds the x86 thiscall object.
    address(bytes.fromhex("ff15"), FIXTURE_IAT)
    continuation = IMAGE_BASE + TEXT_RVA + len(code)
    if mode in ("empty", "inline", "max-inline", "embedded", "zero-object",
                "invalid-capacity", "invalid-size", "unterminated"):
        value[4] = 0
        struct.pack_into("<II", value, 20, 0, 15)
        for index, (word,) in enumerate(struct.iter_unpack("<I", guarded(value))):
            expect(bytes.fromhex("817c24") + struct.pack("<BI", index * 4, word))
    address(bytes.fromhex("ff15"), KERNEL_IAT)
    expect(bytes.fromhex("83f806"))
    code.extend(bytes.fromhex("83c428"))
    expect(bytes.fromhex("39ec"))  # The destructor consumes only its return address.
    code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)
    return continuation


def test_legacy_string_destructor(exe, root):
    target = root / "legacy-string-dtor.exe"
    report = root / "legacy-string-dtor-stubs.hpp"
    for mode in ("empty", "inline", "max-inline", "embedded", "zero-object",
                 "invalid-capacity", "invalid-size", "unterminated"):
        legacy_string_destructor_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, result.stderr)
    for mode, access, address, size in (("null", "read", 0, 28),
                                         ("truncated", "read", None, 28),
                                         ("readonly", "write", IMAGE_BASE + IDATA_RVA + 0x1B4, 1)):
        legacy_string_destructor_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert event["event"] == "invalid_guest_memory" and event["access"] == access and event["size"] == size, event
        if address is None:
            address = int(event["esp"], 16) + 36
        assert int(event["guest_address"], 16) == address, event
    for mode in ("external",):
        continuation = legacy_string_destructor_fixture(target, mode)
        for options in (("--strict-stubs",), ()):
            result = invoke(exe, target, report, *options)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(report) == [], (mode, event)
            assert event["event"] == "unsupported_crt_string_destructor" and event["severity"] == "fatal", event
            assert (event["module"], event["symbol"]) == ("msvcp71.dll", LEGACY_STRING_DESTRUCTOR), event
            assert event["reason"] == "external_storage", event
            assert int(event["guest_return"], 16) == continuation, event
    print("PASS: legacy x86 thiscall string destructor, exact inline normalization and guarded external storage")


def legacy_delete_fixture(path, *, invalid=None):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBC] = b"MSVCR71.dll\0"
    for offset, value in ((0xD0, b"\0\0malloc\0"), (0x110, b"\0\0CloseHandle\0"),
                          (0x120, b"\0\0??3@YAXPAX@Z\0"), (0x140, b"\0\0??_V@YAXPAX@Z\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, IDATA_RVA + 0x120, IDATA_RVA + 0x140, 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xF0, IDATA_RVA + 0x110, 0)
    code = bytearray(bytes.fromhex("89e5"))
    relocations = []

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def allocate(size):
        code.extend(bytes((0x6A, size)))
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("83c40485c075020f0b"))

    def release(slot, argument):
        code.extend(b"\xb8" + struct.pack("<I", REGISTER_MARKER) + argument)
        call(slot)
        code.extend(bytes.fromhex("83c404"))
        expect(b"\x3d" + struct.pack("<I", REGISTER_MARKER))  # Void thunk preserves the guest's EAX.

    scalar_delete = FIXTURE_IAT + 4
    array_delete = FIXTURE_IAT + 8
    if invalid is not None:
        release({"scalar": scalar_delete, "array": array_delete}[invalid], b"\x6a\x01")
    else:
        code.extend(bytes.fromhex("6a00"))
        call(KERNEL_IAT + 4)  # CloseHandle(NULL) seeds LastError.
        expect(bytes.fromhex("83f800"))
        release(scalar_delete, b"\x6a\x00")
        release(array_delete, b"\x6a\x00")
        allocate(16)
        code.extend(bytes.fromhex("89c6"))  # ESI retains the scalar allocation.
        allocate(32)
        code.extend(bytes.fromhex("89c739fe75020f0bc707a5a5a5a5"))  # EDI holds a distinct live array allocation.
        release(scalar_delete, b"\x56")
        expect(bytes.fromhex("813fa5a5a5a5"))
        allocate(16)
        expect(bytes.fromhex("39f0"))  # Scalar delete returned the first region to the guest heap.
        release(array_delete, b"\x57")
        allocate(32)
        expect(bytes.fromhex("39f8"))  # Array delete returned the second region to the guest heap.
        release(array_delete, b"\x57")
        release(scalar_delete, b"\x56")
        call(KERNEL_IAT)
        expect(bytes.fromhex("83f806"))
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def reopen_main_image_fixture(path, *, outside_root=False):
    image = single_module_fixture(path, ("CreateFileA", "GetFileTime", "CloseHandle"))
    code = bytearray(bytes.fromhex("89e56a0068800000006a036a006a01680000008068"))
    relocations = [0x3000 | len(code)]
    name_offset = 0x140
    name = str(path.absolute()).encode("mbcs", errors="replace") + b"\0"
    assert IDATA_RAW + name_offset + len(name) <= RELOC_RAW
    image[IDATA_RAW + name_offset:IDATA_RAW + name_offset + len(name)] = name
    code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + name_offset))

    def call(index):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + index * 4))

    call(0)
    if outside_root:
        code.extend(bytes.fromhex("83f8ff74020f0b"))
    else:
        code.extend(bytes.fromhex("83f8ff75020f0b89c66a006a006a0056"))
        call(1)
        code.extend(bytes.fromhex("85c075020f0b56"))
        call(2)
        code.extend(bytes.fromhex("85c075020f0b"))
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def invalid_file_time_fixture(path):
    image = single_module_fixture(path, ("GetFileTime", "GetLastError"))
    code = bytearray(bytes.fromhex("89e56a006a006a006aff"))  # invalid handle, all outputs omitted
    relocations = []
    for index, expected in enumerate((0, 6)):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + index * 4))
        code.extend(bytes((0x83, 0xF8, expected)) + bytes.fromhex("74020f0b"))
    code.extend(bytes.fromhex("39ec74020f0b31c0c3"))  # check stdcall frame and return
    write_kernel_fixture(path, image, code, relocations)


def headless_key_state_fixture(path):
    fixture(path)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xBC] = b"USER32.dll\0\0"
    image[IDATA_RAW + 0xD0:IDATA_RAW + 0xDE] = b"\0\0GetKeyState\0"
    for offset in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + offset, IDATA_RVA + 0xD0, 0, 0, 0)
    code = bytearray(bytes.fromhex("89e5"))  # save ESP
    relocations = []

    def call(slot):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + slot))

    def query(key, last_error):
        code.append(0x68)
        code.extend(struct.pack("<I", key))
        call(FIXTURE_IAT)
        code.extend(bytes.fromhex("6685c074020f0b39ec74020f0b"))  # AX == 0, callee popped argument
        call(KERNEL_IAT)
        code.extend(bytes((0x83, 0xF8, last_error)) + bytes.fromhex("74020f0b"))

    query(0x90, 0)
    query(0x100, 87)
    for key in (0x91, 0x14, 0x41, 0xFFFFFFFF):  # Scroll Lock, Caps Lock, A, invalid negative key
        query(key, 87)
    code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def input_enumeration_fixture(path, mode):
    image = single_module_fixture(path, ("DirectInput8Create",), b"dinput8.dll")
    iid_rva = IDATA_RVA + 0x110
    iid = bytes.fromhex("308079bf3a48a24daa995d64ed369700")
    image[IDATA_RAW + 0x110:IDATA_RAW + 0x110 + len(iid)] = iid
    code = bytearray()
    relocations = []

    def emit(instructions):
        code.extend(bytes.fromhex(instructions))

    def absolute(opcode, rva):
        emit(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def expect(comparison):
        emit(comparison)
        emit("74020f0b")  # je next / ud2

    # EBX keeps the interface, callback count, stop flag, cookie and expected device type.
    cookie = 0x051a7e29
    emit("5589e553565783ec1489e331c08903894304894308894310c7430c")
    code.extend(struct.pack("<I", cookie))
    emit("6a0053")
    absolute("68", iid_rva)
    emit("68000800006a00")
    absolute("ff15", KERNEL_IAT)
    expect("85c0")
    expect("39dc")  # The factory consumed all five arguments.
    callbacks = []

    def enumerate_devices(selector, count, device_type=0, stop=False, failure=None):
        emit("83630400c64308")
        code.append(int(stop))
        emit("c64310")
        code.append(device_type)
        code.extend((0x6a, 0x80 if failure == "invalid-flags" else 1, 0x53, 0x68))
        if failure in ("invalid-callback", "unmapped-callback"):
            code.extend(struct.pack("<I", 0 if failure == "invalid-callback" else 0x10000))
        else:
            callbacks.append(len(code))
            relocations.append(0x3000 | len(code))
            code.extend(bytes(4))
        code.extend((0x6a, 0x7f if failure == "invalid-type" else selector))
        emit("ff338b038b00ff5010")  # IDirectInput8A slot 4
        if failure and failure.startswith("invalid-"):
            expect("3d57000780")  # DIERR_INVALIDPARAM
            count = 0
        else:
            expect("85c0")
        expect("39dc")
        expect(f"837b04{count:02x}")

    enumerate_devices(3, 1, 0x13, failure=mode)
    enumerate_devices(2, 1, 0x12)
    enumerate_devices(0, 2)
    enumerate_devices(0, 1, stop=True)
    enumerate_devices(4, 0)
    emit("ff338b038b00ff5008")  # Release the input object.
    expect("85c0")
    emit("83c4145f5e5b5d31c0c3")
    for location in callbacks:
        struct.pack_into("<I", code, location, IMAGE_BASE + TEXT_RVA + len(code))

    # Receive a 580-byte instance plus pvRef, reenter CreateDevice/GetDeviceInfo,
    # compare every byte of the published record, and release the nested device.
    emit("5589e553565781ec500200008b75088b5d0c")
    expect("817b0c" + struct.pack("<I", cookie).hex())
    expect("813e44020000")
    emit("8b431085c0740a0fb65624")
    expect("39d0")
    emit("8d560489e06a005052ff338b038b00ff500c")
    expect("85c0")
    emit("8b3c248d542404c7024402000052578b07ff503c")
    expect("85c0")
    emit("8d7c2404b991000000fcf3a7")
    expect("")
    emit("8b3c24578b07ff5008")
    expect("85c0")
    emit("ff430431c0837b08000f94c081c4500200005f5e5b5d")
    emit("c3" if mode == "wrong-cleanup" else "c20800")
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def test_input_enumeration(exe, root):
    target, report = root / "input-enumeration.exe", root / "input-enumeration-stubs.hpp"
    for mode in (None, "invalid-flags", "invalid-type", "invalid-callback"):
        input_enumeration_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, result.stderr)
    for mode, event_type, detail in (
        ("unmapped-callback", "invalid_guest_memory", "outside executable image memory"),
        ("wrong-cleanup", "runtime_error", "did not return with callee stack balance"),
    ):
        input_enumeration_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, result.stderr)
        assert event["event"] == event_type and detail in event["detail"], (mode, event)
    print("PASS: DirectInput enumeration filters, callback stop, reentrant device info and stdcall stack balance")


def mouse_object_enumeration_fixture(path, mode, flags, count, first=0):
    image = single_module_fixture(path, ("DirectInput8Create",), b"dinput8.dll")
    for offset, guid in ((0x110, "308079bf3a48a24daa995d64ed369700"),
                         (0x130, "602b1d6fa0d5cf11bfc7444553540000")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + 16] = bytes.fromhex(guid)
    for index, offset in enumerate((0, 4, 8, 12, 13, 14, 15, 16)):
        kind = 1 if index < 3 else 4
        struct.pack_into("<2I", image, IDATA_RAW + 0x150 + index * 8, offset, (index << 8) | kind)

    code = bytearray()
    relocations = []
    cookie = 0x05316e29

    def emit(instructions):
        code.extend(bytes.fromhex(instructions))

    def dword(value):
        code.extend(struct.pack("<I", value))

    def absolute(opcode, rva):
        emit(opcode)
        relocations.append(0x3000 | len(code))
        dword(IMAGE_BASE + rva)

    def expect(comparison):
        emit(comparison + "74020f0b")

    # Interface, mouse, callback count, reference cookie, and stop flag.
    emit("5589e553565783ec1489e383630800c7430c")
    dword(cookie)
    emit("c64310")
    code.append(int(mode in ("stop", "dx3", "bad-size")))
    emit("6a0053")
    absolute("68", IDATA_RVA + 0x110)
    emit("68000800006a00")
    absolute("ff15", KERNEL_IAT)
    expect("85c0")
    emit("8d43046a0050")
    absolute("68", IDATA_RVA + 0x130)
    emit("ff338b038b00ff500c")
    expect("85c0")
    expect("39dc")

    emit("68")
    dword(flags)
    emit("5368")
    callback_word = len(code)
    if mode not in ("null", "unmapped"):
        relocations.append(0x3000 | callback_word)
    dword(0x10000 if mode == "unmapped" else 0)
    emit("ff73048b43048b00ff5010")
    expect("3d57000780" if mode == "null" or mode.startswith("invalid-flags") else "85c0")
    expect("39dc")
    expect(f"837b08{count:02x}")
    emit("ff73048b43048b00ff5008")
    expect("85c0")
    emit("ff338b038b00ff5008")
    expect("85c0")
    emit("83c4145f5e5b5d31c0c3")

    if mode not in ("null", "unmapped"):
        struct.pack_into("<I", code, callback_word, IMAGE_BASE + TEXT_RVA + len(code))
    # Validate the two callback arguments and independent raw offset/type table.
    emit("5589e553565781ec400100008b75088b5d0c")
    expect("817b0c" + struct.pack("<I", cookie).hex())
    expect("813e3c010000")
    emit("8b430883c0")
    code.append(first)
    absolute("ba", IDATA_RVA + 0x150)
    emit("8b0cc2")
    expect("394e14")
    emit("8b4cc204")
    expect("394e18")

    # Query the record reentrantly by native object ID, including legacy and rejected output lengths.
    size = 292 if mode == "dx3" else 312 if mode == "bad-size" else 316
    emit("c70424")
    dword(size)
    emit("c78424")
    dword(size)
    emit("efbeadde89e16a02ff761851ff73048b43048b00ff5038")
    expect("3d57000780" if mode == "bad-size" else "85c0")
    expect("813c24" + struct.pack("<I", size).hex())
    expect("81bc24" + struct.pack("<I", size).hex() + "efbeadde")
    if mode != "bad-size":
        emit("8d7c240483c604b9")
        dword((size - 4) // 4)
        emit("fcf3a7")
        expect("")
    emit("ff430831c0837b10000f94c081c4400100005f5e5b5d")
    emit("c3" if mode == "wrong-cleanup" else "c20800")
    assert len(code) <= IDATA_RAW - TEXT_RAW
    write_kernel_fixture(path, image, code, relocations)


def test_mouse_object_enumeration(exe, root):
    target, report = root / "mouse-objects.exe", root / "mouse-objects-stubs.hpp"
    for mode, flags, count, first in (
        ("all", 0, 8, 0), ("axes", 3, 3, 0), ("buttons", 12, 5, 3),
        ("stop", 0, 1, 0), ("absolute", 2, 0, 0), ("force", 0x03000000, 0, 0),
        ("null", 0, 0, 0), ("invalid-flags", 0x80000000, 0, 0),
        ("no-collection", 0x00FFFF00, 0, 0), ("no-collection-axes", 0x00FFFF03, 3, 0),
        ("no-collection-buttons", 0x00FFFF0C, 5, 3), ("collection-1-axes", 0x00000103, 0, 0),
        ("collection-8000-axes", 0x00800003, 0, 0), ("invalid-flags-axes", 0x40000003, 0, 0),
        ("vendor", 0x04000000, 8, 0), ("vendor-axes", 0x04000003, 3, 0),
        ("alias", 0x08000000, 8, 0), ("alias-axes", 0x08000003, 3, 0),
        ("output", 0x10000000, 0, 0), ("output-axes", 0x10000003, 0, 0),
        ("force-axes", 0x01000003, 0, 0), ("kind-collection", 0x40, 0, 0),
        ("kind-collection-axes", 0x43, 3, 0), ("no-data", 0x80, 0, 0), ("no-data-axes", 0x83, 3, 0),
        ("dx3", 0, 1, 0), ("bad-size", 0, 1, 0),
    ):
        mouse_object_enumeration_fixture(target, mode, flags, count, first)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, result.stderr)
    for mode, event_type, detail in (
        ("unmapped", "invalid_guest_memory", "outside executable image memory"),
        ("wrong-cleanup", "runtime_error", "did not return with callee stack balance"),
    ):
        mouse_object_enumeration_fixture(target, mode, 0, 8)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, result.stderr)
        assert event["event"] == event_type and detail in event["detail"], (mode, event)
    print("PASS: DirectInput mouse object enumeration, native IDs, reentrant 316-byte info, STOP and stdcall")


def headless_send_input_fixture(path, mode):
    fixture(path)
    image = bytearray(path.read_bytes())
    for offset, text in ((0xB0, b"user32.dll\0"), (0xD0, b"\0\0SendInput\0"),
                         (0x110, b"\0\0CloseHandle\0"), (0x180, b"\0\0GetKeyState\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(text)] = text
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, IDATA_RVA + 0x180, 0, 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xF0, IDATA_RVA + 0x110, 0)

    record_offset = 0x80
    code = bytearray(bytes.fromhex("89e5"))
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def push(value):
        code.extend(b"\x68" + struct.pack("<I", value))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    def query(key, state):
        push(key)
        address(bytes.fromhex("ff15"), FIXTURE_IAT + 4)
        expect(bytes.fromhex("663d") + struct.pack("<H", state))

    def send(count, offset, expected):
        push(40 if mode == "input-size" else 28)
        if mode == "null":
            push(0)
        elif mode == "unmapped":
            push(0x10000)
        elif mode == "truncated":
            code.extend(bytes.fromhex("8d45e850"))  # Only one complete record remains mapped at EBP-24.
        else:
            address(b"\x68", RELOC_RVA + offset)
        push(count)
        address(bytes.fromhex("ff15"), FIXTURE_IAT)
        continuation = IMAGE_BASE + TEXT_RVA + len(code)
        expect(b"\x3d" + struct.pack("<I", expected))
        return continuation

    push(0)
    address(bytes.fromhex("ff15"), KERNEL_IAT + 4)  # Guest LastError=6.
    if mode == "ordinary":
        query(0x90, 0)
        send(2, record_offset, 2)
        query(0x90, 1)
        send(1, record_offset, 1)
        query(0x90, 0x8000)
        send(1, record_offset, 1)
        query(0x90, 0x8000)  # Repeated key-down does not toggle the key again.
        send(1, record_offset + 28, 1)
        query(0x90, 0)
        query(0x14, 0)
        continuation = None
    else:
        continuation = send({"zero-count": 0, "high-count": 3}.get(mode, 2), record_offset, 2)
    address(bytes.fromhex("ff15"), KERNEL_IAT)
    expect(bytes.fromhex("83f806"))
    expect(bytes.fromhex("39ec"))
    code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)

    image = bytearray(path.read_bytes())
    first = (1, 0x90, 0, 0, 0x13579BDF, 0x2468ACE0)
    second = {
        "mouse": (0, 0x90, 0, 2),
        "other-key": (1, 0x41, 0, 2),
        "scan": (1, 0x90, 0x45, 2),
        "flags": (1, 0x90, 0, 3),
    }.get(mode, (1, 0x90, 0, 2))
    offset = RELOC_RAW + record_offset
    struct.pack_into("<IHHIIIII", image, offset, *first, 0xA5A5A5A5, 0x5A5A5A5A)
    struct.pack_into("<IHHIIIII", image, offset + 28, *second, 1, 7, 0x11223344, 0x55667788)
    path.write_bytes(image)
    return continuation


def test_headless_send_input(exe, root):
    target = root / "headless-send-input.exe"
    report = root / "headless-send-input-stubs.hpp"
    headless_send_input_fixture(target, "ordinary")
    result = invoke(exe, target, report, "--strict-stubs")
    event, = map(json.loads, result.stderr.splitlines())
    assert result.returncode == 0 and report_rows(report) == [], event
    assert event == {"event": "execution_complete", "guest_exit_code": 0}, event
    for mode, address in (("null", 0), ("unmapped", 0x10000), ("truncated", None)):
        headless_send_input_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert event["event"] == "invalid_guest_memory" and event["access"] == "read" and event["size"] == 56, event
        if address is None:
            address = int(event["esp"], 16) - 8
        assert int(event["guest_address"], 16) == address, event
    for mode in ("mouse", "other-key", "scan", "flags", "zero-count", "high-count", "input-size"):
        continuation = headless_send_input_fixture(target, mode)
        for options in (("--strict-stubs",), ()):
            result = invoke(exe, target, report, *options)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(report) == [], (mode, event)
            assert event["event"] == "unsupported_send_input" and event["severity"] == "fatal", event
            assert (event["module"], event["symbol"]) == ("user32.dll", "SendInput"), event
            assert int(event["guest_return"], 16) == continuation and event["num_lock_state"] == 0, event
            if mode in ("mouse", "other-key", "scan", "flags"):
                assert event["reason"] == "keyboard_profile" and event["record_index"] == 1, event
            else:
                expected = "input_size" if mode == "input-size" else "input_count"
                assert event["reason"] == expected and "record_index" not in event, event
    print("PASS: diagnostic SendInput virtual Num Lock, checked x86 batches and atomic strict stops")


def startup_info_fixture(path, *, invalid=False):
    image = single_module_fixture(path, ("GetStartupInfoA",))
    code = bytearray(bytes.fromhex("89e583ec4889e7b912000000b8a5a5a5a5fcf3ab"))
    # Prefill 72 bytes, then place the 68-byte output at an unaligned address.
    code.extend(bytes.fromhex("6a01" if invalid else "8d74240256"))
    code.extend(bytes.fromhex("ff15"))
    relocations = [0x3000 | len(code)]
    code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
    code.extend(bytes.fromhex("8d44240239c674020f0b"))  # output is two bytes above restored ESP
    code.extend(bytes.fromhex("66817efea5a574020f0b"))  # prefix canary
    code.extend(bytes.fromhex("833e4474020f0b"))  # cb == sizeof(STARTUPINFOA) on x86
    for offset in (4, 8):
        code.extend(bytes((0x8B, 0x46, offset)) + bytes.fromhex("80380074020f0b"))  # empty guest string
    code.extend(bytes.fromhex("8d7e1031c0b90a000000f3af74020f0b"))  # window fields are zero
    code.extend(bytes.fromhex("b8ffffffffb903000000f3af74020f0b"))  # invalid standard handles
    code.extend(bytes.fromhex("66817e44a5a574020f0b"))  # suffix canary
    title = str(path.absolute()).encode("mbcs", errors="replace") + b"\0"  # (as given: %TEMP% may hold a short name)
    title_offset = 0x100
    assert IDATA_RAW + title_offset + len(title) <= RELOC_RAW
    image[IDATA_RAW + title_offset:IDATA_RAW + title_offset + len(title)] = title
    code.extend(bytes.fromhex("8b760cbf"))  # compare guest title to the executable path
    relocations.append(0x3000 | len(code))
    code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + title_offset))
    code.extend(b"\xb9" + struct.pack("<I", len(title)))
    code.extend(bytes.fromhex("f3a674020f0b89ec31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def legacy_mb_lead_fixture(path):
    image = single_module_fixture(path, ("_ismbblead", "setlocale", "_setmbcp"), b"MSVCR71.dll")
    code = bytearray(bytes.fromhex("89e5"))  # save ESP
    relocations = []

    def call(index, argument_bytes):
        code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))
        code.extend(bytes((0x83, 0xC4, argument_bytes)))

    def require_non_lead(value):
        code.append(0x68)  # push the full unsigned input
        code.extend(struct.pack("<I", value))
        call(0, 4)
        code.extend(bytes.fromhex("85c074020f0b"))

    require_non_lead(0x43)
    require_non_lead(0x81)
    # setlocale(LC_CTYPE, "") must leave the separate CRT multibyte mode intact.
    code.append(0x68)
    relocations.append(0x3000 | len(code))
    code.extend(struct.pack("<I", IMAGE_BASE + IDATA_RVA + 0x180))
    code.extend(bytes.fromhex("6a02"))
    call(1, 8)
    code.extend(bytes.fromhex("85c075020f0b"))
    require_non_lead(0xE0)
    require_non_lead(0xFFFFFF81)
    code.extend(bytes.fromhex("39ec74020f0b"))
    code.extend(bytes.fromhex("68a4030000"))  # an explicit _setmbcp(932) must still trap
    call(2, 4)
    code.extend(bytes.fromhex("0f0b"))
    write_kernel_fixture(path, image, code, relocations)


def null_function_fixture(path):
    image = single_module_fixture(path, ("GetLastError",))
    # A normal indirect call through EAX pushes a return address before the null instruction fetch.
    code = bytes.fromhex("89e531c0ffd00f0b")
    write_kernel_fixture(path, image, code, [])


def legacy_crt_data_fixture(path, *, execute=False):
    image = single_module_fixture(path, ("_acmdln",), b"MSVCR71.dll")
    code = bytearray(b"\xa1" + struct.pack("<I", IMAGE_BASE + KERNEL_IAT))  # mov eax, [IAT]
    if execute:
        code.extend(bytes.fromhex("ffe0"))  # jmp eax
    else:
        code.extend(bytes.fromhex("8b10803a2274020f0b"))  # pointer to a quoted executable path
        code.extend(bytes.fromhex("c7000000000083380074020f0b31c0c3"))  # writable pointer cell
    write_kernel_fixture(path, image, code, [0x3001])


def invoke(exe, target, report, *options, timed_slices=False):
    timing = () if timed_slices else ("--instruction-budget-only",)
    return subprocess.run([str(exe), *timing, *map(str, options), "--report", str(report), str(target)],
                          cwd=target.parent, capture_output=True, text=True, timeout=25, check=False)


def import_records(result):
    return [record for line in result.stderr.splitlines() if line.startswith("{")
            if (record := json.loads(line)).get("event") == "unimplemented_iat"]


def report_rows(path):
    return [(module.lower(), symbol, int(count)) for module, symbol, count in re.findall(
        r'StubHit\s*\{\s*"([^"]+)",\s*"([^"]+)",\s*(\d+)', path.read_text(encoding="utf-8"))]


def test_com_creation_metadata(exe, root):
    target = root / "com-creation.exe"
    report = root / "com-creation.hpp"
    class_id = "12345678-9abc-def0-1122-334455667788"
    interface_id = "0badf00d-cafe-1234-9988-776655443322"
    class_rva = IDATA_RVA + 0x140
    interface_rva = IDATA_RVA + 0x160

    def write_fixture(mode):
        image = single_module_fixture(target, ("CoCreateInstance",), b"ole32.dll")
        struct.pack_into("<IHH8B", image, IDATA_RAW + 0x140, 0x12345678, 0x9ABC, 0xDEF0,
                         0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88)
        struct.pack_into("<IHH8B", image, IDATA_RAW + 0x160, 0x0BADF00D, 0xCAFE, 0x1234,
                         0x99, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22)
        code = bytearray()
        relocations = []

        def push(value, *, relocated=False):
            code.append(0x68)
            if relocated:
                relocations.append(0x3000 | len(code))
            code.extend(struct.pack("<I", value))

        if mode == "shell-link":
            struct.pack_into("<IHH8B", image, IDATA_RAW + 0x140, 0x00021401, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46)
            code.extend(bytes.fromhex("6aff89e050"))  # Push a canary and pass its address as ppv.
            push(IMAGE_BASE + interface_rva, relocated=True)
            push(1)
            push(0)
            push(IMAGE_BASE + class_rva, relocated=True)
            code.extend(bytes.fromhex("ff15"))
        elif mode in ("short-frame", "unmapped-frame"):
            if mode == "unmapped-frame":
                code.extend(bytes.fromhex("bc00000100"))  # Put ESP at an unmapped guest address.
            code.extend(bytes.fromhex("ff25"))  # Jump without pushing a new return slot.
        else:
            push(0x10000)  # An invalid ppv does not affect diagnostics.
            iid_rva = RELOC_RVA + 0xFF8 if mode == "split-interface" else interface_rva
            push(IMAGE_BASE + iid_rva, relocated=True)
            push(0x15)
            push(0x10000 if mode == "bad-class" else 0)  # Presence, never dereference, indicates aggregation.
            if mode == "bad-class":
                push(0)
            else:
                push(IMAGE_BASE + class_rva, relocated=True)
            code.extend(bytes.fromhex("ff15"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        continuation = len(code)
        if mode == "shell-link":  # Expect CO_E_NOTINITIALIZED and a cleared result pointer.
            code.extend(bytes.fromhex("3df001048074020f0b5985c974020f0b"))
        code.extend(bytes.fromhex("31c0c3"))
        write_kernel_fixture(target, image, code, relocations)
        return continuation

    write_fixture("shell-link")
    result = invoke(exe, target, report, "--strict-stubs")
    assert result.returncode == 0 and report_rows(report) == [], result.stderr

    for mode in ("valid", "bad-class", "split-interface", "short-frame", "unmapped-frame"):
        continuation = write_fixture(mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [("ole32.dll", "CoCreateInstance", 1)], event
        assert event["event"] == "unimplemented_iat" and event["reason"] == "strict_stubs", event
        assert "bytes" not in event["stack"], event
        if mode in ("short-frame", "unmapped-frame"):
            assert "com_create_instance" not in event, event
            assert event.get("guest_return") == ("0xf1100010" if mode == "short-frame" else None), event
            continue
        assert (int(event["guest_return"], 16) & 0xFFF) == continuation, event
        expected = {"class_context": 0x15, "aggregation_requested": mode == "bad-class"}
        if mode != "bad-class":
            expected["class_id"] = class_id
        if mode != "split-interface":
            expected["interface_id"] = interface_id
        assert event["com_create_instance"] == expected, event

    write_fixture("valid")
    abi = target.with_suffix(".json")
    abi.write_text(json.dumps({"ole32.dll": {"CoCreateInstance": {"stack_bytes": 20}}}), encoding="utf-8")
    result = invoke(exe, target, report, "--stub-abi", abi)
    stubbed, complete = map(json.loads, result.stderr.splitlines())
    assert result.returncode == 0 and report_rows(report) == [("ole32.dll", "CoCreateInstance", 1)], result.stderr
    assert stubbed["reason"] == "stubbed" and "com_create_instance" not in stubbed, stubbed
    assert complete == {"event": "execution_complete", "guest_exit_code": 0}, complete
    print("PASS: diagnostic COM creation GUIDs, context, aggregation and safe missing-import metadata")


def dxdiag_fixture(path, mode, *, unsupported_slot=None, request_name="DxDiag_DisplayDevices",
                   expected_versions=None):
    fixture(path)
    image = bytearray(path.read_bytes())
    letter_query = mode.startswith("system-letter")
    length_query = mode.startswith("system-letter-length")
    oleaut_iat = IDATA_RVA + 0x90
    oleaut_name_offset = 0x80
    if letter_query:
        struct.pack_into("<I", image, 0x80 + 24 + 108, 80)
        struct.pack_into("<I", image, IDATA_RAW, IDATA_RVA + 0x50)
        image[IDATA_RAW + 60:IDATA_RAW + 80] = bytes(20)
        struct.pack_into("<5I", image, IDATA_RAW + 40, IDATA_RVA + 0x70, 0, 0,
                         RELOC_RVA + oleaut_name_offset, oleaut_iat)
        for table in (0x70, 0x90):
            struct.pack_into("<3I", image, IDATA_RAW + table, 0x80000009, 0x80000007 if length_query else 0, 0)
    names = {
        0xB0: b"ole32.dll\0",
        0xD0: b"\0\0CoInitialize\0",
        0xE8: b"\0\0CoUninitialize\0",
        0x100: b"\0\0CoCreateInstance\0",
        0x120: b"\0\0GetLastError\0",
        0x140: b"\0\0CloseHandle\0",
    }
    for offset, name in names.items():
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(name)] = name
    for table in (0x50 if letter_query else 0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, *(IDATA_RVA + value for value in (0xD0, 0xE8, 0x100)), 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0x120, IDATA_RVA + 0x140, 0)
    class_id, provider_id, unknown_id, container_id, params, child_name = (
        IDATA_RVA + offset for offset in (0x160, 0x170, 0x180, 0x190, 0x1A0, 0x1B0)
    )
    for rva, value in (
        (class_id, "71805ba6fe3b13429a5b491da4461ca7"),
        (provider_id, "b04c6b9cf823cc49a3ed45a55000a6d2"),
        (unknown_id, "0000000000000000c000000000000046"),
        (container_id, "2f460f7d64406248bc7f933e5058c10f"),
        (params, "100000006f0000000000000000000100"),
    ):
        offset = IDATA_RAW + rva - IDATA_RVA
        image[offset:offset + 16] = bytes.fromhex(value)
    wrong_child_name = IDATA_RVA + 0x1D8
    for rva, text in ((child_name, "DxDiag_SystemInfo"), (wrong_child_name, "dxdiag_systeminfo")):
        name = (text + "\0").encode("utf-16le")
        offset = IDATA_RAW + rva - IDATA_RVA
        image[offset:offset + len(name)] = name
    request_offset = 0xF0
    version_query = mode.startswith("system-version")
    request_names = request_name if isinstance(request_name, tuple) else (request_name,)
    request_data = tuple((value + "\0").encode("utf-16le") if isinstance(value, str) else value
                         for value in request_names)

    # Hold interface pointers and out slots in a guest stack frame independent of stdcall cleanup.
    frame_size = 80 if letter_query else 64
    code = bytearray(bytes.fromhex("89e583ec") + bytes((frame_size,)) + bytes.fromhex("89e3"))
    relocations = []
    provider, first_root, second_root, query, local_params = 0, 4, 8, 12, 32
    marker = REGISTER_MARKER
    unsupported_return = None
    expected_last_error = 6

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def push(value):
        assert 0 <= value <= 127
        code.extend(bytes((0x6A, value)))

    def local(offset):
        code.extend(bytes.fromhex("8d43") + bytes((offset, 0x50)))  # lea eax,[ebx+offset] / push eax

    def set_local(offset, value):
        code.extend(bytes.fromhex("c743") + struct.pack("<BI", offset, value))

    def call(slot):
        address(bytes.fromhex("ff15"), slot)

    def method(receiver, slot):
        code.extend(bytes.fromhex("8b43") + bytes((receiver,)))
        code.extend(bytes.fromhex("8b1050ff52") + bytes((slot * 4,)))  # this via its guest vtable

    def expect(comparison, *, equal=True):
        code.extend(comparison + bytes((0x74 if equal else 0x75, 2, 0x0F, 0x0B)))

    def expect_eax(value):
        expect(bytes((0x83, 0xF8, value)) if value <= 127 else b"\x3d" + struct.pack("<I", value))

    def expect_local(offset, value, *, equal=True):
        expect(bytes.fromhex("817b") + struct.pack("<BI", offset, value), equal=equal)

    def activate(iid, result, *, context=1, outer=0, null_output=False):
        set_local(provider, marker)
        if null_output:
            push(0)
        else:
            local(provider)
        address(b"\x68", iid)
        push(context)
        push(outer)
        address(b"\x68", class_id)
        call(FIXTURE_IAT + 8)
        expect_eax(result)
        expect_local(provider, marker if null_output else 0, equal=bool(result))

    def initialize():
        address(b"\x68", params)
        method(provider, 3)
        expect_eax(0)

    def get_root(destination):
        local(destination)
        method(provider, 4)
        expect_eax(0)
        expect_local(destination, 0, equal=False)

    def query_interface(receiver, iid, result):
        set_local(query, marker)
        local(query)
        address(b"\x68", iid)
        method(receiver, 0)
        expect_eax(result)
        if result == 0:
            code.extend(bytes.fromhex("8b43") + bytes((receiver,)))
            expect(bytes.fromhex("3943") + bytes((query,)))
        else:
            expect_local(query, 0)

    def get_child(receiver, destination, name, result):
        set_local(destination, marker)
        local(destination)
        address(b"\x68", name)
        method(receiver, 5)
        expect_eax(result)
        expect_local(destination, 0, equal=bool(result))

    def push_request(index=0):
        value = request_data[index]
        if isinstance(value, int):
            code.extend(b"\x68" + struct.pack("<I", value))
        else:
            address(b"\x68", RELOC_RVA + request_offset + sum(map(len, request_data[:index])))

    def letter_variant(destination, *, full_layout=False):
        values = (0xA5A50000, 0xA5A5A5A5, 0x5A5A5A5A, 0x5A5A5A5A)
        for index, value in enumerate(values if full_layout else values[:1]):
            set_local(destination + 4 * index, value)
        local(destination)
        push_request()
        method(second_root, 8)
        status, text = expected_versions[request_name]
        expect_eax(status)
        if text is not None:
            present, _ = text
            expect_local(destination, 8)
            if full_layout:
                expect_local(destination + 4, 0)
                expect_local(destination + 8, 0, equal=not present)
                expect_local(destination + 12, 0)
        elif full_layout:
            for index, value in enumerate(values):
                expect_local(destination + 4 * index, value)

    def clear_variant(destination, status=0):
        local(destination)
        call(oleaut_iat)
        expect_eax(status)

    push(0)
    call(KERNEL_IAT + 4)  # CloseHandle(NULL) sets guest LastError=6.
    if mode == "activation":
        activate(provider_id, 0x800401F0)
    push(0)
    call(FIXTURE_IAT)
    expect_eax(0)
    if mode == "activation":
        activate(provider_id, 0x80040154, context=0)
        activate(provider_id, 0x80040154, context=4)
        activate(provider_id, 0x80040110, outer=1)
        activate(container_id, 0x80004002)
        activate(provider_id, 0x80070057, null_output=True)
        activate(unknown_id, 0)
        method(provider, 2)
        expect_eax(0)
    else:
        activate(provider_id, 0)
        if mode == "provider":
            set_local(first_root, marker)
            local(first_root)
            method(provider, 4)
            expect_eax(0x800401F0)
            expect_local(first_root, marker)
            push(0)
            method(provider, 3)
            expect_eax(0x80004003)
            for size, version in ((15, 111), (16, 110)):
                set_local(local_params, size)
                set_local(local_params + 4, version)
                set_local(local_params + 8, 0)
                set_local(local_params + 12, 0)
                local(local_params)
                method(provider, 3)
                expect_eax(0x80070057)
            initialize()
            initialize()  # Native accepts repeated initialization and a non-null reserved pointer.
            push(0)
            method(provider, 4)
            expect_eax(0x80004003)
            method(provider, 2)
            expect_eax(0)
        elif mode == "provider-interface":
            query_interface(provider, provider_id, 0)
            query_interface(provider, unknown_id, 0)
            query_interface(provider, container_id, 0x80004002)
            for references in (2, 1, 0):
                method(provider, 2)
                expect_eax(references)
        else:
            initialize()
            get_root(first_root)
            if mode == "lifetime":
                get_root(second_root)
                code.extend(bytes.fromhex("8b4304"))
                expect(bytes.fromhex("394308"), equal=False)
                method(provider, 2)
                expect_eax(0)
                code.extend(bytes.fromhex("8b4300"))
                expect(bytes.fromhex("833800"))  # Retired provider vptr was cleared.
                query_interface(first_root, unknown_id, 0)
                query_interface(first_root, container_id, 0)
                query_interface(first_root, provider_id, 0x80004002)
                for references in (2, 1, 0):
                    method(first_root, 2)
                    expect_eax(references)
                method(second_root, 1)
                expect_eax(2)
                method(second_root, 2)
                expect_eax(1)
                code.extend(bytes.fromhex("8b43088b108b7208"))  # Cache the live Release token.
                method(second_root, 2)
                expect_eax(0)
                code.extend(bytes.fromhex("8b4308"))
                expect(bytes.fromhex("833800"))  # Retired root vptr was cleared.
                code.extend(bytes.fromhex("50ffd6"))  # A cached Release on retired this is safe.
                expect_eax(0x80070057)
            elif mode in ("system-info", "system-property") or version_query or letter_query:
                if not version_query and not letter_query:
                    get_child(first_root, second_root, wrong_child_name, 0x80070057)
                get_child(first_root, second_root, child_name, 0)
                if not version_query and not letter_query:
                    code.extend(bytes.fromhex("8b4304"))
                    expect(bytes.fromhex("394308"), equal=False)
                for receiver in (provider, first_root):
                    method(receiver, 2)
                    expect_eax(0)
                if mode == "system-info":
                    get_child(second_root, first_root, child_name, 0x80070057)
                    query_interface(second_root, container_id, 0)
                    for references in (1, 0):
                        method(second_root, 2)
                        expect_eax(references)
                elif version_query:
                    guards = {local_params - 4: 0x13579BDF, local_params + 16: 0x2468ACE0}
                    for offset, value in guards.items():
                        set_local(offset, value)
                    for query_index, name in enumerate(request_names):
                        values = (0xA5A50013 if mode == "system-version-occupied" else 0xA5A50000,
                                  0xA5A5A5A5, 0x5A5A5A5A, 0x5A5A5A5A)
                        for index, value in enumerate(values):
                            set_local(local_params + 4 * index, value)
                        if mode == "system-version-null":
                            push(0)
                        elif mode == "system-version-readonly":
                            address(b"\x68", params)
                        else:
                            local(local_params)
                        push_request(query_index)
                        method(second_root, 8)
                        if mode == "system-version":
                            status, scalar = expected_versions[name]
                            expect_eax(status)
                            if scalar is not None:
                                values = (19, 0, scalar, 0)
                        elif mode != "system-version-readonly":
                            expect_eax(0x80070057)
                        for index, value in enumerate(values):
                            expect_local(local_params + 4 * index, value)
                        for offset, value in guards.items():
                            expect_local(offset, value)
                    method(second_root, 2)
                    expect_eax(0)
                elif length_query:
                    _, response = expected_versions[request_name]
                    length_iat = oleaut_iat + 4
                    push(0)
                    call(length_iat)
                    expect_eax(0)
                    letter_variant(local_params)
                    if response is not None and response[0]:
                        byte_count = len(response[1])
                        code.extend(bytes.fromhex("8b73") + bytes((local_params + 8,)))
                        if mode == "system-letter-length":
                            expected_length = byte_count // 2
                            code.extend(b"\x56")
                            call(length_iat)
                            expect_eax(expected_length)
                            expect(bytes.fromhex("817efc") + struct.pack("<I", byte_count))
                            if byte_count:
                                code.extend(bytes.fromhex("66c7060000"))  # Blank first unit; the length is prefixed.
                                code.extend(b"\x56")
                                call(length_iat)
                                expect_eax(expected_length)
                                expect(bytes.fromhex("66833e00"))
                            expect(bytes.fromhex("817efc") + struct.pack("<I", byte_count))
                            expect(bytes.fromhex("3973") + bytes((local_params + 8,)))
                            call(KERNEL_IAT)
                            expect_eax(6)
                            clear_variant(local_params)
                            expected_last_error = 0
                        else:
                            if mode == "system-letter-length-stale":
                                clear_variant(local_params)
                            elif mode == "system-letter-length-interior":
                                code.extend(bytes.fromhex("83c602"))
                            else:
                                assert mode == "system-letter-length-prefix"
                                code.extend(bytes.fromhex("c746fc") + struct.pack("<I", byte_count + 2))
                            code.extend(b"\x56")
                            call(length_iat)
                            unsupported_return = IMAGE_BASE + TEXT_RVA + len(code)
                            code.extend(bytes.fromhex("0f0b"))
                    method(second_root, 2)
                    expect_eax(0)
                elif mode == "system-letter-readonly":
                    address(b"\x68", params)
                    push_request()
                    method(second_root, 8)
                    code.extend(bytes.fromhex("0f0b"))
                elif letter_query:
                    first_variant, second_variant = local_params, local_params + 16
                    _, response = expected_versions[request_name]
                    layout = mode == "system-letter-layout"
                    if layout:
                        set_local(first_variant - 4, 0x13579BDF)
                        set_local(first_variant + 16, 0x2468ACE0)
                    letter_variant(first_variant, full_layout=layout)
                    if response is not None and response[0]:
                        _, text = response
                        code.extend(bytes.fromhex("8b73") + bytes((first_variant + 8,)))  # ESI = first BSTR.
                        if layout:
                            expect(bytes.fromhex("817efc") + struct.pack("<I", len(text)))
                            for index, (unit,) in enumerate(struct.iter_unpack("<H", text + b"\0\0")):
                                expect(bytes.fromhex("66817e") + struct.pack("<BH", index * 2, unit))
                            clear_variant(first_variant)
                            expect_local(first_variant, 0)
                        else:
                            letter_variant(second_variant)
                            expect(bytes.fromhex("3973") + bytes((second_variant + 8,)), equal=False)
                            set_local(first_variant, 0xA5A50008)
                            set_local(first_variant + 4, 0xA5A5A5A5)
                            set_local(first_variant + 12, 0x5A5A5A5A)
                            clear_variant(first_variant)
                            expect_local(first_variant, 0xA5A50000)
                            expect_local(first_variant + 4, 0xA5A5A5A5)
                            expect(bytes.fromhex("3973") + bytes((first_variant + 8,)))
                            expect_local(first_variant + 12, 0x5A5A5A5A)
                            set_local(first_variant, 0xA5A50008)
                            clear_variant(first_variant, 0x80070057)
                            expect_local(first_variant, 0xA5A50008)
                            clear_variant(second_variant)
                            expect_local(second_variant, 0)
                        expected_last_error = 0
                    elif response is not None:
                        clear_variant(first_variant)
                        expect_local(first_variant, 0)
                    if layout:
                        expect_local(first_variant - 4, 0x13579BDF)
                        expect_local(first_variant + 16, 0x2468ACE0)
                    method(second_root, 2)
                    expect_eax(0)
                else:
                    local(local_params)
                    push_request()
                    method(second_root, 8)
                    unsupported_return = IMAGE_BASE + TEXT_RVA + len(code)
                    code.extend(bytes.fromhex("0f0b"))
            else:
                assert mode == "unsupported" and unsupported_slot in range(3, 9)
                if unsupported_slot in (4, 7):
                    push(16)
                local(local_params)
                if unsupported_slot in (4, 7):
                    push(0)
                elif unsupported_slot in (5, 8):
                    push_request()
                method(first_root, unsupported_slot)
                unsupported_return = IMAGE_BASE + TEXT_RVA + len(code)
                code.extend(bytes.fromhex("0f0b"))  # No successful continuation for unsupported queries.
    call(FIXTURE_IAT + 4)
    call(KERNEL_IAT)
    expect_eax(expected_last_error)
    expect(bytes.fromhex("39dc"))  # All COM calls left stdcall stack balance.
    code.extend(bytes.fromhex("89ec31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW, len(code)
    write_kernel_fixture(path, image, code, relocations)
    if (mode in ("unsupported", "system-property") or version_query or letter_query) and not isinstance(request_name, int):
        data = b"".join(request_data)
        image = bytearray(path.read_bytes())
        offset = RELOC_RAW + request_offset
        assert offset + len(data) <= len(image)
        image[offset:offset + len(data)] = data
        if letter_query:
            name = b"oleaut32.dll\0"
            offset = RELOC_RAW + oleaut_name_offset
            image[offset:offset + len(name)] = name
        path.write_bytes(image)
    return unsupported_return


def test_dxdiag(exe, root):
    target = root / "dxdiag.exe"
    report = root / "dxdiag-stubs.hpp"
    for mode in ("activation", "provider", "provider-interface", "lifetime", "system-info"):
        dxdiag_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, result.stderr)
    for slot, symbol in enumerate(("GetNumberOfChildContainers", "EnumChildContainerNames", "GetChildContainer",
                                   "GetNumberOfProps", "EnumPropNames", "GetProp"), start=3):
        continuation = dxdiag_fixture(target, "unsupported", unsupported_slot=slot)
        for options in (("--strict-stubs",), ()):
            result = invoke(exe, target, report, *options)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(report) == [], (symbol, event)
            assert event["event"] == "unsupported_dxdiag_method" and event["severity"] == "fatal", event
            assert (event["module"], event["interface"], event["symbol"]) == ("dxdiagn.dll", "IDxDiagContainer", symbol), event
            assert int(event["guest_return"], 16) == continuation, event
            if slot in (5, 8):
                assert event["requested_name"] == "DxDiag_DisplayDevices", event
            else:
                assert "requested_name" not in event, event
    for name, expected in (("", ""), ("D\u00e9fini", "D\u00e9fini"), ("B" * 128, "B" * 128),
                           ("B" * 129, None), (0, None), (0x10000, None), (b"\x00\xd8\x00\x00", None)):
        for slot in (5, 8):
            continuation = dxdiag_fixture(target, "unsupported", unsupported_slot=slot, request_name=name)
            result = invoke(exe, target, report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(report) == [], event
            assert event["event"] == "unsupported_dxdiag_method" and int(event["guest_return"], 16) == continuation, event
            if expected is None:
                assert "requested_name" not in event, event
            else:
                assert event["requested_name"] == expected, event
    continuation = dxdiag_fixture(target, "system-property", request_name="szDirectXVersionEnglish")
    for options in (("--strict-stubs",), ()):
        result = invoke(exe, target, report, *options)
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], event
        assert event["event"] == "unsupported_dxdiag_method" and event["symbol"] == "GetProp", event
        assert int(event["guest_return"], 16) == continuation, event
        assert (event["container_name"], event["requested_name"]) == ("DxDiag_SystemInfo", "szDirectXVersionEnglish"), event
    print("PASS: diagnostic DxDiag COM lifetime, exact SystemInfo child and bounded named-query stops")



def native_dxdiag_versions(properties):
    class InitParams(ctypes.Structure):
        _fields_ = [("size", ctypes.c_uint32), ("version", ctypes.c_uint32),
                    ("whql", ctypes.c_int32), ("reserved", ctypes.c_void_p)]

    ole32 = ctypes.WinDLL("ole32", winmode=0x800)
    oleaut32 = ctypes.WinDLL("oleaut32", winmode=0x800)
    ptr = ctypes.c_void_p
    hresult = ctypes.c_int32
    ole32.CoInitializeEx.argtypes = [ptr, ctypes.c_uint32]
    ole32.CoInitializeEx.restype = hresult
    ole32.CoCreateInstance.argtypes = [ptr, ptr, ctypes.c_uint32, ptr, ctypes.POINTER(ptr)]
    ole32.CoCreateInstance.restype = hresult
    oleaut32.VariantClear.argtypes = [ptr]
    oleaut32.SysStringByteLen.argtypes = [ptr]
    oleaut32.SysStringByteLen.restype = ctypes.c_uint32
    provider_id = (ctypes.c_ubyte * 16).from_buffer_copy(bytes.fromhex("b04c6b9cf823cc49a3ed45a55000a6d2"))
    class_id = (ctypes.c_ubyte * 16).from_buffer_copy(bytes.fromhex("71805ba6fe3b13429a5b491da4461ca7"))

    def method(instance, slot, result_type, argument_types, *arguments):
        vtable = ctypes.cast(instance, ctypes.POINTER(ctypes.POINTER(ptr))).contents
        entry = ctypes.WINFUNCTYPE(result_type, ptr, *argument_types)(vtable[slot])
        return entry(instance, *arguments)

    def failed(status):
        return dict.fromkeys(properties, (status & 0xFFFFFFFF, None))

    status = ole32.CoInitializeEx(None, 2)
    if status < 0:
        return failed(status)
    provider, root, system = ptr(), ptr(), ptr()
    value = (ctypes.c_uint64 * 3)()  # Native aligned VARIANT storage for x86 or x64.
    try:
        status = ole32.CoCreateInstance(class_id, None, 0x401, provider_id, ctypes.byref(provider))
        if status < 0 or not provider:
            return failed(status if status < 0 else 0x8000FFFF)
        params = InitParams(ctypes.sizeof(InitParams), 111, 0, None)
        status = method(provider, 3, hresult, (ptr,), ctypes.byref(params))
        if status < 0:
            return failed(status)
        status = method(provider, 4, hresult, (ptr,), ctypes.byref(root))
        if status < 0 or not root:
            return failed(status if status < 0 else 0x8000FFFF)
        status = method(root, 5, hresult, (ctypes.c_wchar_p, ptr), "DxDiag_SystemInfo", ctypes.byref(system))
        if status < 0 or not system:
            return failed(status if status < 0 else 0x8000FFFF)
        results = {}
        for property_name in properties:
            status = method(system, 8, hresult, (ctypes.c_wchar_p, ptr), property_name, value)
            tag, scalar = struct.unpack_from("<H6xI", value)
            if status < 0:
                results[property_name] = status & 0xFFFFFFFF, None
            elif property_name == "szDirectXVersionLetter":
                if tag == 8:
                    pointer = struct.unpack_from("P", value, 8)[0]
                    text = ctypes.string_at(pointer, oleaut32.SysStringByteLen(pointer)) if pointer else b""
                    results[property_name] = status, (bool(pointer), text)
                else:
                    results[property_name] = 0x80020005, None
            else:
                results[property_name] = (status, scalar) if tag == 19 else (0x80020005, None)
            oleaut32.VariantClear(value)
        return results
    finally:
        oleaut32.VariantClear(value)
        for instance in (system, root, provider):
            if instance:
                method(instance, 2, ctypes.c_uint32, ())
        ole32.CoUninitialize()


def test_dxdiag_versions(exe, root):
    target = root / "dxdiag-versions.exe"
    report = root / "dxdiag-versions-stubs.hpp"
    properties = ("dwDirectXVersionMajor", "dwDirectXVersionMinor")
    expected = native_dxdiag_versions(properties)
    for mode in ("system-version", "system-version-occupied", "system-version-null", "system-version-readonly"):
        requests = properties if mode == "system-version" else properties[1]
        dxdiag_fixture(target, mode, request_name=requests, expected_versions=expected)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == int(mode == "system-version-readonly") and report_rows(report) == [], (mode, event)
        if mode == "system-version-readonly":
            assert event["event"] == "invalid_guest_memory" and event["access"] == "write" and event["size"] == 16, event
        else:
            assert event == {"event": "execution_complete", "guest_exit_code": 0}, event
    print(f"PASS: diagnostic DxDiag DirectX major and minor variants match native HRESULT and values {expected}")



def test_dxdiag_letter(exe, root):
    target = root / "dxdiag-letter.exe"
    report = root / "dxdiag-letter-stubs.hpp"
    request = "szDirectXVersionLetter"
    expected = native_dxdiag_versions((request,))
    for mode in ("system-letter-layout", "system-letter-lifetime"):
        dxdiag_fixture(target, mode, request_name=request, expected_versions=expected)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, result.stderr)
    dxdiag_fixture(target, "system-letter-readonly", request_name=request, expected_versions=expected)
    result = invoke(exe, target, report, "--strict-stubs")
    event, = map(json.loads, result.stderr.splitlines())
    assert result.returncode == 1 and report_rows(report) == [], event
    assert event["event"] == "invalid_guest_memory" and event["access"] == "write" and event["size"] == 16, event
    print(f"PASS: diagnostic DxDiag version letter BSTR wire, native text and owned lifetime {expected}")


def variant_init_fixture(path, mode):
    fixture(path)
    image = bytearray(path.read_bytes())
    for offset, data in ((0xB0, b"oleaut32.dll\0"), (0x110, b"\0\0CloseHandle\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(data)] = data
    ordinal = 10 if mode == "adjacent-ordinal" else 8
    for table in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + table, 0x80000000 | ordinal, 0, 0, 0)
    for table in (0x60, 0xA0):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xF0, IDATA_RVA + 0x110, 0)
    code = bytearray(bytes.fromhex("89e583ec20"))  # mov ebp,esp / sub esp,32
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def call(slot):
        address(bytes.fromhex("ff15"), slot)

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    code.extend(bytes.fromhex("6a00"))
    call(KERNEL_IAT + 4)  # CloseHandle(NULL) sets LastError=6.
    if mode == "ordinary":
        guards = {1: 0x13579BDF, 21: 0x2468ACE0}
        fills = {offset: 0xA5A55A5A for offset in (5, 9, 13, 17)}
        for offset, value in (guards | fills).items():
            code.extend(bytes.fromhex("c74424") + struct.pack("<BI", offset, value))
        code.extend(bytes.fromhex("8d44240550"))  # lea eax,[esp+5] / push eax (unaligned).
    elif mode == "read-only":
        address(b"\x68", IDATA_RVA + 0x140)
    elif mode == "truncated":
        code.extend(b"\x55")  # Only the last four bytes of the stack map are available at EBP.
    elif mode == "null":
        code.extend(bytes.fromhex("6a00"))
    else:
        assert mode == "adjacent-ordinal"
        code.extend(b"\x54")  # pass a valid writable scratch pointer
    code.extend(b"\xb8" + struct.pack("<I", REGISTER_MARKER))
    call(FIXTURE_IAT)
    expect(b"\x3d" + struct.pack("<I", REGISTER_MARKER))  # void thunk preserves EAX.
    if mode == "ordinary":
        for offset, expected in (guards | dict.fromkeys(fills, 0)).items():
            expect(bytes.fromhex("817c24") + struct.pack("<BI", offset, expected))
    call(KERNEL_IAT)
    expect(bytes.fromhex("83f806"))
    code.extend(bytes.fromhex("83c420"))
    expect(bytes.fromhex("39ec"))  # stdcall must reclaim the VariantInit pointer.
    code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def test_variant_init(exe, root):
    target = root / "variant-init.exe"
    report = root / "variant-init-stubs.hpp"
    variant_init_fixture(target, "ordinary")
    result = invoke(exe, target, report, "--strict-stubs")
    assert result.returncode == 0 and report_rows(report) == [], result.stderr
    for mode, expected in (("read-only", IMAGE_BASE + IDATA_RVA + 0x140), ("truncated", None), ("null", 0)):
        variant_init_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert event["event"] == "invalid_guest_memory" and event["access"] == "write" and event["size"] == 16, event
        if expected is None:
            expected = int(event["esp"], 16) + 40  # faulting ESP is below 32 locals, argument and return.
        assert int(event["guest_address"], 16) == expected and int(event["eax"], 16) == REGISTER_MARKER, event
    variant_init_fixture(target, "adjacent-ordinal")
    result = invoke(exe, target, report, "--strict-stubs")
    event, = map(json.loads, result.stderr.splitlines())
    assert result.returncode == 1 and report_rows(report) == [("oleaut32.dll", "#10", 1)], event
    assert (event["event"], event["module"], event["symbol"]) == ("unimplemented_iat", "oleaut32.dll", "#10"), event
    print("PASS: diagnostic OleAut32 VariantInit ordinal, exact 16-byte write, guards and stdcall")



def variant_clear_fixture(path, mode, tag, *, bstr_pointer=None, expected_status=0):
    variant_init_fixture(path, "ordinary")
    image = bytearray(path.read_bytes())
    for table in (0x40, 0x80):
        struct.pack_into("<I", image, IDATA_RAW + table, 0x80000009)
    readonly_address = IDATA_RVA + 0x150
    struct.pack_into("<H", image, IDATA_RAW + 0x150, tag)
    code = bytearray(bytes.fromhex("89e583ec20"))  # mov ebp,esp / sub esp,32
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    code.extend(bytes.fromhex("6a00"))
    address(bytes.fromhex("ff15"), KERNEL_IAT + 4)  # Set LastError only in the guest.
    if mode == "ordinary":
        guards = {1: 0x13579BDF, 21: 0x2468ACE0}
        pointer = 0xBB223344 if bstr_pointer is None else bstr_pointer
        fills = {5: 0xA5A50000 | tag, 9: 0x5A5A5A5A, 13: pointer, 17: 0xCCDDFF11}
        for offset, value in (guards | fills).items():
            code.extend(bytes.fromhex("c74424") + struct.pack("<BI", offset, value))
        code.extend(bytes.fromhex("8d44240550"))  # Unaligned destination at [esp+5].
    elif mode == "read-only":
        address(b"\x68", readonly_address)
    elif mode == "boundary":
        code.extend(bytes.fromhex("8b7d008d450266c700") + struct.pack("<H", tag) + b"\x50")
        # Save entry return address in EDI; the tag occupies the final two bytes of the mapped stack.
    elif mode == "truncated":
        code.extend(bytes.fromhex("8d450350"))  # Only one byte remains mapped.
    else:
        assert mode == "null"
        code.extend(bytes.fromhex("6a00"))
    address(bytes.fromhex("ff15"), FIXTURE_IAT)
    continuation = IMAGE_BASE + TEXT_RVA + len(code)
    expect(b"\x3d" + struct.pack("<I", expected_status))
    if mode == "ordinary":
        if expected_status == 0:
            fills[5] = 0xA5A50000
        for offset, value in (guards | fills).items():
            expect(bytes.fromhex("817c24") + struct.pack("<BI", offset, value))
    elif mode == "boundary":
        expect(bytes.fromhex("66837d0200"))
        code.extend(bytes.fromhex("897d00"))  # Restore the entry return address.
    address(bytes.fromhex("ff15"), KERNEL_IAT)
    expect(bytes.fromhex("83f806"))
    code.extend(bytes.fromhex("83c420"))
    expect(bytes.fromhex("39ec"))
    code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)
    return continuation


def test_variant_clear(exe, root):
    target = root / "variant-clear.exe"
    report = root / "variant-clear-stubs.hpp"
    for mode, tag in (("ordinary", 0), ("ordinary", 19), ("read-only", 0), ("boundary", 0), ("boundary", 19)):
        variant_clear_fixture(target, mode, tag)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, tag, result.stderr)
    for mode, tag, access, address in (("read-only", 19, "write", IMAGE_BASE + IDATA_RVA + 0x150),
                                       ("null", 0, "read", 0), ("truncated", 19, "read", None)):
        variant_clear_fixture(target, mode, tag)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert event["event"] == "invalid_guest_memory" and event["access"] == access and event["size"] == 2, event
        if address is None:
            address = int(event["esp"], 16) + 43  # 32 locals + argument and return + 3 bytes.
        assert int(event["guest_address"], 16) == address, event
    for pointer, status in ((0, 0), (IMAGE_BASE + IDATA_RVA + 0x160, 0x80070057), (0x10000, 0x80070057)):
        variant_clear_fixture(target, "ordinary", 8, bstr_pointer=pointer, expected_status=status)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (pointer, result.stderr)
    for tag in (13, 0x4013):
        continuation = variant_clear_fixture(target, "ordinary", tag)
        for options in (("--strict-stubs",), ()):
            result = invoke(exe, target, report, *options)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(report) == [], event
            assert event["event"] == "unsupported_variant_clear_type" and event["severity"] == "fatal", event
            assert (event["module"], event["symbol"], event["ordinal"]) == ("oleaut32.dll", "VariantClear", 9), event
            assert event["variant_type"] == tag and int(event["guest_return"], 16) == continuation, event
    print("PASS: diagnostic OleAut32 VariantClear scalar tag, read-only EMPTY, exact boundaries and typed ownership stops")


def sys_string_len_fixture(path, *, foreign=None):
    variant_init_fixture(path, "ordinary")
    image = bytearray(path.read_bytes())
    for table in (0x40, 0x80):
        struct.pack_into("<I", image, IDATA_RAW + table, 0x80000007)
    code = bytearray(bytes.fromhex("89e56a00ff15"))  # mov ebp,esp / CloseHandle(NULL)
    relocations = [0x3000 | len(code)]
    code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4))
    code.extend(b"\x68" + struct.pack("<I", foreign or 0) + bytes.fromhex("ff15"))
    relocations.append(0x3000 | len(code))
    code.extend(struct.pack("<I", IMAGE_BASE + FIXTURE_IAT))
    continuation = IMAGE_BASE + TEXT_RVA + len(code)
    code.extend(bytes.fromhex("85c074020f0bff15"))  # SysStringLen(NULL) == 0 / GetLastError()
    relocations.append(0x3000 | len(code))
    code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
    code.extend(bytes.fromhex("83f80674020f0b39ec74020f0b31c0c3"))
    write_kernel_fixture(path, image, code, relocations)
    return continuation


def test_sys_string_len(exe, root):
    target = root / "sys-string-len.exe"
    report = root / "sys-string-len-stubs.hpp"
    request = "szDirectXVersionLetter"
    expected = native_dxdiag_versions((request,))
    sys_string_len_fixture(target)
    result = invoke(exe, target, report, "--strict-stubs")
    assert result.returncode == 0 and report_rows(report) == [], result.stderr
    dxdiag_fixture(target, "system-letter-length", request_name=request, expected_versions=expected)
    result = invoke(exe, target, report, "--strict-stubs")
    assert result.returncode == 0 and report_rows(report) == [], result.stderr

    def expect_rejected(continuation):
        for options in (("--strict-stubs",), ()):
            result = invoke(exe, target, report, *options)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(report) == [], event
            assert event["event"] == "unsupported_bstr_pointer" and event["severity"] == "fatal", event
            assert (event["module"], event["symbol"], event["ordinal"]) == ("oleaut32.dll", "SysStringLen", 7), event
            assert int(event["guest_return"], 16) == continuation, event

    for pointer in (IMAGE_BASE + IDATA_RVA + 0x160, 0x10000):
        expect_rejected(sys_string_len_fixture(target, foreign=pointer))
    if expected[request][1] is not None and expected[request][1][0]:
        for failure in ("stale", "interior", "prefix"):
            continuation = dxdiag_fixture(target, f"system-letter-length-{failure}",
                                           request_name=request, expected_versions=expected)
            expect_rejected(continuation)
    print("PASS: diagnostic OleAut32 SysStringLen ordinal, native length, stable bytes and checked ownership")


def widechar_acp_fixture(path, mode):
    image = single_module_fixture(path, ("WideCharToMultiByte", "GetLastError", "CloseHandle"))
    input_rva = IDATA_RVA + 0x141
    text = "A\u00e9Z" if mode == "accent" else " "
    wide = (text + "\0").encode("utf-16le")
    image[IDATA_RAW + 0x141:IDATA_RAW + 0x141 + len(wide)] = wide
    code = bytearray(bytes.fromhex("89e583ec20"))  # mov ebp,esp / sub esp,32
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def push(value):
        code.extend(b"\x68" + struct.pack("<I", value & 0xFFFFFFFF))

    def expect(comparison):
        code.extend(comparison + bytes.fromhex("74020f0b"))

    push(0)
    address(bytes.fromhex("ff15"), KERNEL_IAT + 8)  # CloseHandle(NULL): guest LastError=6.
    canaries = bytearray(b"\xa5" * 16)
    for offset in range(1, 17, 4):
        code.extend(bytes.fromhex("c74424") + struct.pack("<BI", offset, 0xA5A5A5A5))
    if mode == "boundary":
        code.extend(bytes.fromhex("8b7d0066c74502a5a5"))  # Save return address and fill last two stack bytes.

    push(0x10000 if mode == "used-default" else 0)
    push(0x10000 if mode == "default-char" else 0)
    push({"short": 1, "sizing": 0, "negative-capacity": -1}.get(mode, 10))
    if mode == "sizing":
        push(0x10000)  # A size query ignores this inaccessible output.
    elif mode == "null-out":
        push(0)
    elif mode == "in-place":
        address(b"\x68", input_rva)
    elif mode == "readonly-out":
        address(b"\x68", IDATA_RVA + 0x160)
    elif mode in ("boundary", "truncated-out"):
        code.extend(bytes.fromhex("8d45") + bytes((2 if mode == "boundary" else 3, 0x50)))
    else:
        code.extend(bytes.fromhex("8d44241150"))  # Unaligned [local+5], accounting for three pushes.
    push({"zero-count": 0, "fixed-count": 1, "other-negative-count": -2}.get(mode, -1))
    if mode in ("null-in", "unmapped-in"):
        push(0 if mode == "null-in" else 0x10000)
    elif mode == "unterminated-in":
        code.extend(bytes.fromhex("66c7450241008d450250"))  # Last WCHAR is 'A', with no NUL in the map.
    else:
        address(b"\x68", input_rva)
    push(0x80 if mode == "flags" else 0)
    push(65001 if mode == "code-page" else 0)
    address(bytes.fromhex("ff15"), KERNEL_IAT)
    continuation = IMAGE_BASE + TEXT_RVA + len(code)

    result = 0
    error = 87
    if mode in ("ordinary", "boundary", "short", "accent", "sizing", "fixed-count"):
        result, error = {"ordinary": (2, 6), "fixed-count": (1, 6), "boundary": (2, 6), "short": (0, 122),
                         "accent": (4, 6), "sizing": (2, 6)}[mode]
        if mode == "ordinary":
            canaries[4:6] = b" \0"
        elif mode in ("short", "fixed-count"):
            canaries[4] = 32
        elif mode == "accent":
            canaries[4:8] = b"A\xe9Z\0"
        elif mode == "boundary":
            expect(bytes.fromhex("66817d022000"))
            code.extend(bytes.fromhex("897d00"))  # Restore the entry return address.
    expect(b"\x3d" + struct.pack("<I", result))
    address(bytes.fromhex("ff15"), KERNEL_IAT + 4)
    expect(b"\x3d" + struct.pack("<I", error))
    for index in range(0, len(canaries), 4):
        expect(bytes.fromhex("817c24") + bytes((index + 1,)) + canaries[index:index + 4])
    code.extend(bytes.fromhex("83c420"))
    expect(bytes.fromhex("39ec"))  # stdcall cleans all eight arguments.
    code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)
    return continuation


def test_widechar_acp(exe, root):
    target = root / "widechar-acp.exe"
    report = root / "widechar-acp-stubs.hpp"
    modes = ["ordinary", "short", "sizing", "boundary", "null-in", "null-out",
             "zero-count", "negative-capacity", "in-place", "fixed-count"]
    if ctypes.windll.kernel32.GetACP() == 1252:
        modes.append("accent")
    for mode in modes:
        widechar_acp_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(report) == [], (mode, result.stderr)
    for mode, access, address in (("unmapped-in", "read_string", 0x10000), ("unterminated-in", "read_string", None),
                                  ("readonly-out", "write", IMAGE_BASE + IDATA_RVA + 0x160), ("truncated-out", "write", None)):
        widechar_acp_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert event["event"] == "invalid_guest_memory" and event["access"] == access and event["size"] == 2, event
        if address is None:
            address = int(event["esp"], 16) + 68 + (2 if mode == "unterminated-in" else 3)
        assert int(event["guest_address"], 16) == address, event
    for mode in ("code-page", "flags", "other-negative-count", "default-char", "used-default"):
        continuation = widechar_acp_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], (mode, event)
        assert event["event"] == "unsupported_acp_conversion" and event["severity"] == "fatal", event
        assert (event["module"], event["symbol"]) == ("kernel32.dll", "WideCharToMultiByte"), event
        assert int(event["guest_return"], 16) == continuation, event
    print("PASS: diagnostic WideCharToMultiByte ACP sizing, short/output bounds, native bytes and stdcall")


def message_box_fixture(path, mode):
    atoi_fixture(path, invalid=0)
    image = bytearray(path.read_bytes())
    for offset, value in ((0xB0, b"user32.dll\0"), (0xD0, b"\0\0MessageBoxA\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(value)] = value
    for table in (0x40, 0x80):
        struct.pack_into("<3I", image, IDATA_RAW + table, IDATA_RVA + 0xD0, 0, 0)
    edge_offset = 0xFFF
    text_offset, caption_offset = 0x100, 0x380
    text = b'Authored "diagnostic"\\message\nsecond line'
    if mode == "long":
        text += b"X" * 512
    caption = b'Authored caption\t\r"end"'
    code = bytearray(bytes.fromhex("89e5"))  # mov ebp,esp
    relocations = []

    def address(opcode, rva):
        code.extend(opcode)
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + rva))

    def push(value):
        code.extend(b"\x68" + struct.pack("<I", value))

    def push_string(role, offset):
        if mode == "nulls":
            push(0)
        elif mode in (f"bad-{role}", "unsupported"):
            push(0x10000)
        else:
            rva = RELOC_RVA + (edge_offset if mode == f"unterminated-{role}" else offset)
            address(b"\x68", rva)

    push(0)
    address(bytes.fromhex("ff15"), KERNEL_IAT + 4)  # CloseHandle(NULL) sets guest LastError=6.
    push(4 if mode == "unsupported" else 0)  # MB_YESNO versus the observed MB_OK.
    push_string("caption", caption_offset)
    push_string("text", text_offset)
    push(0 if mode == "nulls" else 9)
    address(bytes.fromhex("ff15"), FIXTURE_IAT)
    continuation = IMAGE_BASE + TEXT_RVA + len(code)
    code.extend(bytes.fromhex("83f80174020f0b"))  # IDOK.
    address(bytes.fromhex("ff15"), KERNEL_IAT)
    code.extend(bytes.fromhex("83f80674020f0b39ec74020f0b31c0c3"))  # LastError and stdcall stack.
    write_kernel_fixture(path, image, code, relocations)
    image = bytearray(path.read_bytes())
    image.extend(bytes(RELOC_RAW + 0x1000 - len(image)))
    reloc_header = 0x80 + 24 + 224 + 2 * 40
    struct.pack_into("<I", image, reloc_header + 8, 0x1000)
    struct.pack_into("<I", image, reloc_header + 16, 0x1000)
    image[RELOC_RAW + text_offset:RELOC_RAW + text_offset + len(text) + 1] = text + b"\0"
    image[RELOC_RAW + caption_offset:RELOC_RAW + caption_offset + len(caption) + 1] = caption + b"\0"
    image[-1] = ord("Z")  # Last mapped byte has no terminator.
    path.write_bytes(image)
    return continuation, text.decode("ascii"), caption.decode("ascii")


def test_headless_message_box(exe, root):
    target = root / "headless-message-box.exe"
    report = root / "headless-message-box-stubs.hpp"
    for mode in ("ordinary", "nulls"):
        message_box_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 0 and report_rows(report) == [], (mode, event)
        assert event == {"event": "execution_complete", "guest_exit_code": 0}, event
        assert "Authored" not in result.stderr and "Authored" not in result.stdout, result.stderr

    for mode in ("ordinary", "long", "nulls"):
        continuation, text, caption = message_box_fixture(target, mode)
        result = invoke(exe, target, report, "--strict-stubs", "--trace-thunk-entry")
        events = list(map(json.loads, result.stderr.splitlines()))
        dialog, = (event for event in events if event["event"] == "headless_message_box")
        assert result.returncode == 0 and report_rows(report) == [], (mode, events)
        assert events[-1] == {"event": "execution_complete", "guest_exit_code": 0}, events
        assert dialog["text"] == ("" if mode == "nulls" else text[:512]), dialog
        assert dialog["caption"] == ("" if mode == "nulls" else caption), dialog
        assert (dialog["module"], dialog["symbol"]) == ("user32.dll", "MessageBoxA"), dialog
        assert int(dialog["guest_return"], 16) == continuation, dialog
        assert dialog.get("text_truncated", False) == (mode == "long") and "caption_truncated" not in dialog, dialog

    for role in ("text", "caption"):
        for kind, pointer in (("bad", 0x10000), ("unterminated", IMAGE_BASE + RELOC_RVA + 0xFFF)):
            message_box_fixture(target, f"{kind}-{role}")
            result = invoke(exe, target, report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(report) == [], (kind, role, event)
            assert event["event"] == "invalid_guest_memory" and event["access"] == "read_string", event
            assert int(event["guest_address"], 16) == pointer and event["size"] == 1, event
            assert "Authored" not in result.stderr, event

    continuation, _, _ = message_box_fixture(target, "unsupported")
    for options in (("--strict-stubs",), ()):
        result = invoke(exe, target, report, *options)
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(report) == [], event
        assert event["event"] == "unsupported_message_box" and event["severity"] == "fatal", event
        assert (event["module"], event["symbol"], event["type"]) == ("user32.dll", "MessageBoxA", 4), event
        assert int(event["guest_return"], 16) == continuation and "Authored" not in result.stderr, event
    print("PASS: diagnostic headless MessageBoxA IDOK, checked strings, trace escaping and unsupported flags")


def test_thunk_entry_trace(exe, root):
    target = root / "trace-message.exe"
    report = root / "trace-message.hpp"

    def write_fixture(*, queue_quit):
        image = single_module_fixture(target, ("GetMessageA", "PostQuitMessage"), b"user32.dll")
        code = bytearray(bytes.fromhex("83ec1c89e7"))  # Reserve a guest MSG at EDI.
        relocations = []
        returns = []

        def call(index):
            relocations.append(0x3000 | (len(code) + 2))
            code.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE + KERNEL_IAT + 4 * index))
            returns.append(len(code))

        if queue_quit:
            code.extend(b"\x6a\x09")
            call(1)
        code.extend(bytes.fromhex("6a006a006a0057"))  # GetMessageA(MSG, NULL, 0, 0).
        call(0)
        code.extend(bytes.fromhex("83c41cc3"))
        write_kernel_fixture(target, image, code, relocations)
        return returns

    returns = write_fixture(queue_quit=True)
    result = invoke(exe, target, report, "--strict-stubs", "--trace-thunk-entry")
    assert result.returncode == 0 and report_rows(report) == [], result.stderr
    posted, received, complete = map(json.loads, result.stderr.splitlines())
    assert complete == {"event": "execution_complete", "guest_exit_code": 0}, complete

    def check_entry(event, name, continuation):
        assert set(event) == {"event", "eip", "module", "symbol", "guest_return"}, event
        assert event["event"] == "iat_call_enter" and event["module"] == "user32.dll" and event["symbol"] == name, event
        assert int(event["eip"], 16) != 0 and (int(event["guest_return"], 16) & 0xFFF) == continuation, event

    check_entry(posted, "PostQuitMessage", returns[0])
    check_entry(received, "GetMessageA", returns[1])

    result = invoke(exe, target, report, "--strict-stubs", "--trace-thunk-address", posted["eip"])
    assert result.returncode == 0 and report_rows(report) == [], result.stderr
    assert [json.loads(line) for line in result.stderr.splitlines()] == [posted, complete]

    decimal = str(int(received["eip"], 16))
    result = invoke(exe, target, report, "--strict-stubs", "--trace-thunk-address", decimal,
                    "--trace-thunk-address", posted["eip"], "--trace-thunk-address", decimal)
    assert result.returncode == 0 and report_rows(report) == [], result.stderr
    assert [json.loads(line) for line in result.stderr.splitlines()] == [posted, received, complete]

    for invalid in ("0x100000000", "4294967296", "-1", "0x", "0x123z"):
        result = invoke(exe, target, report, "--trace-thunk-address", invalid)
        assert result.returncode == 2 and "Invalid 32-bit thunk trace address" in result.stderr, result.stderr

    continuation, = write_fixture(queue_quit=False)
    try:
        subprocess.run([str(exe), "--instruction-budget-only", "--strict-stubs", "--trace-thunk-entry",
                        "--report", str(report), str(target)],
                       cwd=root, capture_output=True, timeout=2, check=False)
    except subprocess.TimeoutExpired as blocked:
        assert blocked.stderr, "GetMessageA entry was not flushed before timeout"
        entry, = map(json.loads, blocked.stderr.splitlines())
        check_entry(entry, "GetMessageA", continuation)
    else:
        raise AssertionError("GetMessageA unexpectedly returned from an empty queue")
    print("PASS: diagnostic thunk entries are flushed before dispatch, including a blocked GetMessageA")


def d3d9_create_device_fixture(path, mode):
    image = single_module_fixture(path, ("Direct3DCreate9",), b"d3d9.dll")
    # Save initial ESP, reserve the 56-byte x86 presentation record and two pointers, and clear the record.
    code = bytearray(bytes.fromhex("89e583ec4089e731c0b910000000fcf3ab89e66a20ff15"))
    relocations = [0x3000 | len(code)]
    code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))

    def expect(comparison, *, equal=True):
        code.extend(comparison)
        code.extend(bytes((0x74 if equal else 0x75, 2, 0x0F, 0x0B)))

    expect(bytes.fromhex("85c0"), equal=False)
    code.extend(bytes.fromhex("89c38d7e38"))  # EBX holds the factory and EDI points to the returned device pointer.
    returns = []

    def parameter(offset, value):
        code.extend(bytes((0xC7, 0x46, offset)) + struct.pack("<I", value))

    def create_device(*, focus_window=0, invalid_parameters=False):
        code.extend(bytes.fromhex("576a01" if invalid_parameters else "5756"))  # Output and parameters.
        code.extend(bytes.fromhex("6a2068") + struct.pack("<I", focus_window))
        code.extend(bytes.fromhex("6a016a00538b13ff5240"))  # Other inputs and IDirect3D9 slot 16.
        returns.append(TEXT_RVA + len(code))

    parameter(0, 709)
    parameter(4, 363)
    parameter(40, 75)  # D3DFMT_D24S8.
    simple_trace = mode in ("texture_trace", "stream_trace", "texture_level_trace", "transform_trace", "viewport_trace")
    for windowed in ((1,) if simple_trace else (1, 0)):
        parameter(8, 21 if windowed else 22)  # A8R8G8B8 or X8R8G8B8.
        parameter(16, 0 if windowed else 2)
        parameter(20, 0 if windowed else 3)
        parameter(32, windowed)
        attached_viewport = windowed and mode == "viewport_trace"
        parameter(36, int(not windowed or attached_viewport))
        if attached_viewport:
            parameter(12, 1)
            parameter(24, 1)  # D3DSWAPEFFECT_DISCARD.
        if not windowed:
            parameter(12, 3)
            parameter(24, 1)
            parameter(44, 2)
            parameter(48, 60)
            parameter(52, 0x80000000)
        create_device(focus_window=0 if windowed else 0x12345678)
        expected = 0 if windowed else 0x8876086C
        expect(b"\x3d" + struct.pack("<I", expected))
        expect(bytes.fromhex("833f00"), equal=not windowed)
        if windowed:
            code.extend(bytes.fromhex("8b0789463c"))  # Keep the accepted device across the rejected call.

    unsupported_return = None
    if mode.startswith("unsupported"):
        # IDirect3DDevice9::Present slot 17 is unsupported without a frame sink.
        code.extend(bytes.fromhex("8b463c8b10"))
        if mode == "unsupported":
            code.extend(bytes.fromhex("6a006a006a006a0050ff5244"))
            unsupported_return = TEXT_RVA + len(code)
            code.extend(bytes.fromhex("0f0b"))
        elif mode == "unsupported_nonexec":
            code.append(0x68)
            relocations.append(0x3000 | len(code))
            code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
            code.extend(bytes.fromhex("ff6244"))
        else:
            assert mode == "unsupported_missing"
            code.extend(bytes.fromhex("bc00000100ff6244"))  # ESP = unmapped 0x10000.
    elif mode == "caps_trace":
        for argument in (21, 3, 0, 22, 1, 0):  # A8R8G8B8 texture, no usage flags, X8 HAL adapter zero.
            code.extend(bytes((0x6A, argument)))
        code.extend(bytes.fromhex("538b13ff5228"))
        code.extend(bytes.fromhex("81ec30010000"))  # Reserve a writable x86 D3DCAPS9 (304 bytes).

        def factory_caps(adapter, device_type, result, *, null_output=False):
            code.extend(bytes.fromhex("6a00" if null_output else "54"))
            code.extend(bytes((0x6A, device_type, 0x6A, adapter)))
            code.extend(bytes.fromhex("538b13ff5238"))
            expect(b"\x3d" + struct.pack("<I", result))

        factory_caps(0, 1, 0)
        code.extend(bytes.fromhex("c7042488776655"))
        factory_caps(7, 1, 0x8876086C)
        expect(bytes.fromhex("813c2488776655"))  # An invalid adapter leaves the sentinel untouched.
        factory_caps(0, 2, 0x8876086A)
        factory_caps(0, 1, 0x80004003, null_output=True)
        for null_output in (False, True):
            code.extend(bytes.fromhex("6a00" if null_output else "54"))
            code.extend(bytes.fromhex("8b463c8b1050ff521c"))
            expect(b"\x3d" + struct.pack("<I", 0x80004003 if null_output else 0))
        code.extend(bytes.fromhex("81c4300100008b463c8b1050ff52088b1353ff520883c440"))
        expect(bytes.fromhex("39ec"))
        code.extend(bytes.fromhex("31c0c3"))
        assert len(code) <= IDATA_RAW - TEXT_RAW
    elif simple_trace:
        # A backend can supply surfaces without the opt-in texture profile.
        for argument in (21, 3, 0, 22, 1, 0):
            code.extend(bytes((0x6A, argument)))
        code.extend(bytes.fromhex("538b13ff5228"))
        code.extend(b"\x3d" + struct.pack("<I", 0x8876086A) + bytes.fromhex("0f84"))
        skip_texture = len(code)
        code.extend(bytes(4))
        expect(bytes.fromhex("85c0"))

        def device_call(slot, arguments, result):
            for value in reversed(arguments):
                if value is None:
                    code.extend(b"\x57")  # Writable result slot at EDI.
                elif value <= 0x7F:
                    code.extend(bytes((0x6A, value)))
                else:
                    code.extend(b"\x68" + struct.pack("<I", value))
            code.extend(bytes.fromhex("8b463c8b1050ff92") + struct.pack("<I", slot * 4))
            expect(b"\x3d" + struct.pack("<I", result))

        if mode == "texture_trace":
            device_call(23, (2, 2, 2, 0, 21, 1, None, 0), 0x8876086C)
            device_call(65, (1, 0xFFFFFFFF), 0x8876086C)
            device_call(67, (0, 1, 2), 0)
            device_call(69, (0, 5, 2), 0x8876086C)
            device_call(89, (0x144,), 0)
            device_call(83, (4, 2, 0xFFFFFFFF, 29), 0x8876086C)
        elif mode == "stream_trace":
            device_call(26, (0, 8, 0x144, 1, None, 0), 0x8876086C)
            device_call(100, (1, 0xFFFFFFFF, 12, 32), 0x8876086C)
            device_call(81, (4, 7, 2), 0x8876086C)
        elif mode == "texture_level_trace":
            device_call(23, (2, 1, 1, 0, 21, 1, None, 0), 0)
            parameter(12, 0xFFFFFFFF)
            for level, hresult in ((1, 0x8876086C), (0, 0)):
                code.extend(bytes.fromhex("8d4e0c51") + bytes((0x6A, level)))
                code.extend(bytes.fromhex("8b078b1050ff5248"))  # IDirect3DTexture9::GetSurfaceLevel.
                expect(b"\x3d" + struct.pack("<I", hresult))
                expect(bytes.fromhex("837e0c00"), equal=level != 0)
            code.extend(bytes.fromhex("8b460c8b1050ff52088b078b1050ff5208"))
        elif mode == "transform_trace":
            code.extend(bytes.fromhex("83ec4089e731c0b910000000fcf3ab89e7c7070000803f"))
            device_call(44, (2, None), 0)
            code.extend(bytes.fromhex("c70700000000"))
            device_call(45, (2, None), 0)
            expect(bytes.fromhex("813f0000803f"))
            device_call(57, (7, 2), 0x8876086C)
            device_call(57, (14, 0), 0)  # D3DRS_ZWRITEENABLE = FALSE.
            device_call(57, (23, 8), 0)  # D3DRS_ZFUNC = D3DCMP_ALWAYS.
            code.extend(bytes.fromhex("83c440"))
        else:
            viewport = (2, 1, 4, 5, 0x3E800000, 0x3F400000)
            code.extend(bytes.fromhex("83ec1889e7"))  # D3DVIEWPORT9 at EDI.
            for index, word in enumerate(viewport):
                code.extend(b"\xc7\x47" + bytes((index * 4,)) + struct.pack("<I", word))
            device_call(47, (None,), 0)
            code.extend(bytes.fromhex("c7470800000000"))
            device_call(48, (None,), 0)
            for index, word in enumerate(viewport):
                expect(b"\x81\x7f" + bytes((index * 4,)) + struct.pack("<I", word))
            code.extend(bytes.fromhex("83c418"))
        struct.pack_into("<i", code, skip_texture, len(code) - skip_texture - 4)
        code.extend(bytes.fromhex("8b463c8b1050ff52088b1353ff520883c440"))
        expect(bytes.fromhex("39ec"))
        code.extend(bytes.fromhex("31c0c3"))
        assert len(code) <= IDATA_RAW - TEXT_RAW
    elif mode == "invalid_return":
        # Set up a normally supported GetAdapterCount with its return in the mapped, non-executable IAT.
        code.extend(bytes.fromhex("538b1368"))
        relocations.append(0x3000 | len(code))
        code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
        code.extend(bytes.fromhex("ff6210"))
    else:
        parameter(28, 0x12345678)
        for focus_window in (0, 0x12345678, 0x23456789):
            create_device(focus_window=focus_window)
            expect(bytes.fromhex("3d6c087688"))  # Fullscreen remains unsupported for these window relationships.
            expect(bytes.fromhex("833f00"))
        create_device(invalid_parameters=True)
        expect(bytes.fromhex("3d03400080"))  # E_POINTER without a trace of the invalid record.
        expect(bytes.fromhex("833f00"))
        code.extend(bytes.fromhex("8b463c8b1050ff5208"))  # Release the device reference and its factory retention.
        expect(bytes.fromhex("85c0"))
        code.extend(bytes.fromhex("8b1353ff5208"))  # Release the remaining factory reference.
        expect(bytes.fromhex("85c0"))
        code.extend(bytes.fromhex("83c440"))
        expect(bytes.fromhex("39ec"))
        code.extend(bytes.fromhex("31c0c3"))
    write_kernel_fixture(path, image, code, relocations)
    return returns, unsupported_return


def d3d9_factory_query_fixture(path, unreadable=None, *, mode_catalog=False):
    image = single_module_fixture(path, ("Direct3DCreate9",), b"d3d9.dll")
    code = bytearray(bytes.fromhex("89e56a20ff15"))
    relocations = [0x3000 | len(code)]
    code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))
    code.extend(bytes.fromhex("85c075020f0b89c3"))  # EBX holds the factory.
    if unreadable is not None:
        slot, argument_count = {
            "CheckDeviceFormat": (10, 6), "CheckDepthStencilMatch": (12, 5),
            "GetAdapterModeCount": (6, 2), "EnumAdapterModes": (7, 4),
        }[unreadable]
        # The initial stack ends just after EBP. Leave only the last dword outside the mapped stack.
        code.extend(bytes.fromhex("8d65") + struct.pack("<b", -4 * argument_count))
        code.extend(bytes.fromhex("c70424"))
        offset = len(code)
        relocations.append(0x3000 | offset)
        code.extend(bytes(4))
        code.extend(bytes.fromhex("8b13ff62") + bytes((slot * 4,)))
        struct.pack_into("<I", code, offset, IMAGE_BASE + TEXT_RVA + len(code))
        code.extend(bytes.fromhex("0f0b"))
    elif mode_catalog:
        code.extend(bytes.fromhex("83ec10"))   # Guest D3DDISPLAYMODE output.
        for format_selector, count in ((22, 1), (23, 0)):
            code.extend(bytes((0x6A, format_selector)) + bytes.fromhex("6a00538b13ff5218"))
            code.extend(bytes.fromhex("83f8") + bytes((count,)) + bytes.fromhex("74020f0b"))
        for mode_index, hresult in ((0, 0), (1, 0x8876086C)):
            code.extend(bytes.fromhex("8d45f050") + bytes((0x6A, mode_index)) + bytes.fromhex("6a166a00538b13ff521c"))
            code.extend(bytes((0x3D,)) + struct.pack("<I", hresult) + bytes.fromhex("74020f0b"))
        code.extend(bytes.fromhex("89ec"))
    else:
        for slot, arguments in ((10, (3, 2, 22, 1, 4, 20)), (12, (7, 3, 21, 22, 75))):
            for value in reversed(arguments):
                code.extend(bytes((0x6A, value)))
            code.extend(bytes.fromhex("538b13ff52") + bytes((slot * 4,)))
            code.extend(bytes.fromhex("3d6c08768874020f0b"))  # Both use an unsupported adapter ordinal.
    if unreadable is None:
        code.extend(bytes.fromhex("8b1353ff520839ec74020f0b31c0c3"))
    write_kernel_fixture(path, image, code, relocations)


def d3d9_lockable_backbuffer_fixture(path):
    image = single_module_fixture(path, ("Direct3DCreate9",), b"d3d9.dll")
    width, height = 800, 600
    pitch = width * 4
    last_pixel = pitch * height - 4
    code = bytearray(bytes.fromhex("89e583ec5089e731c0b914000000fcf3ab6a20ff15"))
    relocations = [0x3000 | len(code)]
    code.extend(struct.pack("<I", IMAGE_BASE + KERNEL_IAT))

    def expect(comparison, branch=0x74):
        code.extend(comparison + bytes((branch, 2, 0x0F, 0x0B)))

    def set_local(displacement, value):
        code.extend(bytes.fromhex("c745") + struct.pack("<bI", displacement, value))

    def expect_local(displacement, value):
        expect(bytes.fromhex("817d") + struct.pack("<bI", displacement, value))

    def create_device():
        code.extend(bytes.fromhex("8d45e8508d45b0506a206a006a016a00538b13ff5240"))

    def lock(flags):
        code.extend(bytes((0x6A, flags)))
        code.extend(bytes.fromhex("6a008d45f4508b1757ff5234"))
        expect(bytes.fromhex("85c0"))
        expect_local(-12, pitch)
        code.extend(bytes.fromhex("8b75f8"))
        expect(bytes.fromhex("39fe"), branch=0x77)  # The pixel buffer lies above the COM object.

    def unlock():
        code.extend(bytes.fromhex("8b1757ff5238"))
        expect(bytes.fromhex("85c0"))

    def pixel(offset, value):
        expect(bytes.fromhex("81be") + struct.pack("<II", offset, value))

    expect(bytes.fromhex("85c0"), branch=0x75)
    code.extend(bytes.fromhex("89c3"))  # EBX is IDirect3D9.
    for field, value in ((0, width), (4, height), (8, 22), (12, 1), (24, 1),
                         (36, 1), (40, 75), (44, 1)):
        set_local(-80 + field, value)
    create_device()
    expect(bytes.fromhex("3d6c087688"))  # The same profile is rejected in fullscreen.
    expect_local(-24, 0)

    set_local(-80 + 32, 1)
    create_device()
    expect(bytes.fromhex("85c0"))
    code.extend(bytes.fromhex("8d45ec506a006a006a008b45e88b1050ff5248"))  # GetBackBuffer(0, 0, MONO).
    expect(bytes.fromhex("85c0"))
    code.extend(bytes.fromhex("8b7dec"))  # EDI is IDirect3DSurface9.
    set_local(-16, 0x13579BDF)
    set_local(-4, 0x2468ACE0)

    lock(0)
    pixel(0, 0xFF000000)
    pixel(last_pixel, 0xFF000000)
    pixels = ((0, 0x10563412), (pitch, 0x704C2A18), (last_pixel, 0x7F443322))
    for offset, value in pixels:
        code.extend(bytes.fromhex("c786") + struct.pack("<II", offset, value))
    unlock()

    # Destroy the first staging pixel before readback so a stale pointer cannot satisfy the test.
    code.extend(bytes.fromhex("c706efbeadde"))
    lock(0x10)  # D3DLOCK_READONLY.
    for offset, value in pixels:
        pixel(offset, value | 0xFF000000)
    pixel(pitch - 4, 0xFF000000)
    unlock()
    expect_local(-16, 0x13579BDF)
    expect_local(-4, 0x2468ACE0)

    for release in ("8b1757ff5208", "8b45e88b1050ff5208", "8b1353ff5208"):
        code.extend(bytes.fromhex(release))
        expect(bytes.fromhex("85c0"))
    code.extend(bytes.fromhex("83c450"))
    expect(bytes.fromhex("39ec"))
    code.extend(bytes.fromhex("31c0c3"))
    assert len(code) <= IDATA_RAW - TEXT_RAW, len(code)
    write_kernel_fixture(path, image, code, relocations)


def d3d9_headless_fullscreen_fixture(path, mode):
    image = single_module_fixture(path, ("Direct3DCreate9",), b"d3d9.dll")
    struct.pack_into("<I", image, 0x80 + 24 + 108, 80)
    for descriptor, lookup, table, module, entries in (
        (20, 0x60, 0x80, 0x160, (0x100, 0x120)),
        (40, 0x70, 0x90, 0x170, (0x140,)),
    ):
        struct.pack_into("<5I", image, IDATA_RAW + descriptor, IDATA_RVA + lookup, 0, 0,
                         IDATA_RVA + module, IDATA_RVA + table)
        for offset in (lookup, table):
            struct.pack_into(f"<{len(entries)}I", image, IDATA_RAW + offset,
                             *(IDATA_RVA + entry for entry in entries))
    for offset, text in ((0x100, b"\0\0CreateWindowExA\0"), (0x120, b"\0\0DestroyWindow\0"),
                         (0x140, b"\0\0QueryPerformanceCounter\0"), (0x160, b"user32.dll\0"),
                         (0x170, b"kernel32.dll\0")):
        image[IDATA_RAW + offset:IDATA_RAW + offset + len(text)] = text

    params, hwnd, device, front, back, lock, ticks, factory, other = -116, -4, -8, -12, -16, -24, -40, -44, -48
    code = bytearray(bytes.fromhex("89e583ec7489e731c0b91d000000fcf3ab"))
    relocations = []

    def expect(comparison, branch=0x74):
        code.extend(comparison + bytes((branch, 2, 0x0F, 0x0B)))

    def expect_result(value=0):
        expect(b"\x3d" + struct.pack("<I", value))

    def assign(local, value):
        code.extend(b"\xc7\x45" + struct.pack("<bI", local, value))

    def expect_local(local, value):
        expect(b"\x81\x7d" + struct.pack("<bI", local, value))

    def load(opcode, local):
        code.extend(bytes.fromhex(opcode) + struct.pack("<b", local))

    def push_address(local):
        load("8d45", local)
        code.append(0x50)

    def push(*values):
        for value in values:
            code.extend(bytes((0x6A, value)))

    def call(slot):
        relocations.append(0x3000 | (len(code) + 2))
        code.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE + slot))

    def method(local, slot):
        load("8b45", local)
        code.extend(bytes.fromhex("8b1050ff52") + bytes((4 * slot,)))

    def create_window(local, parent=None):
        push(0, 0, 0)
        if parent is None:
            push(0)
        else:
            load("ff75", parent)
        push(64, 64, 0, 0, 0, 0, 1, 0)
        call(FIXTURE_IAT)
        expect(bytes.fromhex("85c0"), branch=0x75)
        load("8945", local)

    def destroy_window():
        load("ff75", hwnd)
        call(FIXTURE_IAT + 4)
        expect_result(1)

    def query_clock(expected):
        push_address(ticks)
        call(IDATA_RVA + 0x90)
        expect_result(1)
        expect_local(ticks, expected)
        expect_local(ticks + 4, 0)

    def present(expected=0):
        push(0, 0, 0, 0)
        method(device, 17)
        expect_result(expected)

    def get_backbuffer(surface, index):
        push_address(surface)
        push(0, index, 0)
        method(device, 18)
        expect_result()

    def lock_backbuffer(surface, flags):
        push(flags, 0)
        push_address(lock)
        method(surface, 13)
        expect_result()
        expect_local(lock, 3200)
        load("8b75", lock + 4)

    push(32)
    call(KERNEL_IAT)
    expect(bytes.fromhex("85c0"), branch=0x75)
    load("8945", factory)
    if mode == "live":
        push(22, 0)
        method(factory, 6)
        expect_result(1)
        push_address(ticks)
        push(0)
        method(factory, 8)
        expect_result()
        for offset, value in ((0, 800), (4, 600), (8, 60), (12, 22)):
            expect_local(ticks + offset, value)
    if mode == "foreign":
        assign(hwnd, 0x12345678)
    else:
        create_window(hwnd)
    if mode == "child":
        create_window(other, hwnd)
        load("8b45", other)
        load("8945", hwnd)
    elif mode == "mismatched":
        create_window(other)
    elif mode == "destroyed":
        destroy_window()
    for offset, value in ((0, 800), (4, 600), (8, 22), (12, 2), (24, 1),
                          (36, 1), (40, 75), (44, 1), (52, 1)):
        assign(params + offset, value)
    load("8b45", other if mode == "mismatched" else hwnd)
    load("8945", params + 28)
    push_address(device)
    push_address(params)
    push(0x24)
    load("ff75", hwnd)
    push(1, 0)
    method(factory, 16)

    if mode == "live":
        expect_result()
        get_backbuffer(front, 0)
        get_backbuffer(back, 1)
        for surface, color in ((front, 0x112233), (back, 0x445566)):
            lock_backbuffer(surface, 0)
            code.extend(b"\xc7\x06" + struct.pack("<I", color))
        for surface in (front, back):
            method(surface, 14)
            expect_result()
        present()
        query_clock(16_666_667)
        lock_backbuffer(front, 0x10)
        expect(b"\x81\x3e" + struct.pack("<I", 0xFF445566))
        method(front, 14)
        expect_result()
        present()
        query_clock(33_333_334)
        for surface in (front, back, device):
            method(surface, 2)
        destroy_window()
    elif mode == "stale-present":
        expect_result()
        method(device, 3)  # TestCooperativeLevel while the virtual window is live.
        expect_result()
        destroy_window()
        method(device, 3)
        expect_result(0x88760868)  # D3DERR_DEVICELOST for the revoked guest window.
        present(0x8876086C)
        query_clock(0)
        method(device, 2)
    elif mode == "gamma":
        expect_result()
        # Allocate and fill 3 x 256 WORDs on the guest stack, using DWORD stores.
        code.extend(bytes.fromhex("81ec0006000089e7b878563412b980010000fcf3ab89e7"))
        code.append(0x57)
        push(1, 0)  # Calibrated flag and implicit swapchain zero.
        method(device, 21)
        code.extend(bytes.fromhex("c70700000000c787fc05000000000000"))
        code.append(0x57)
        push(0)
        method(device, 22)
        expect(bytes.fromhex("813f78563412"))
        expect(bytes.fromhex("81bffc05000078563412"))
        code.extend(bytes.fromhex("81c400060000"))
        method(device, 2)
        destroy_window()
    else:
        expect_result(0x8876086C)
        expect_local(device, 0)
    method(factory, 2)
    code.extend(bytes.fromhex("83c474"))
    expect(bytes.fromhex("39ec"))
    code.extend(bytes.fromhex("31c0c3"))

    assert len(code) <= 0x400, len(code)
    write_kernel_fixture(path, image, code[:0x200], relocations)
    image = bytearray(path.read_bytes())
    image[IDATA_RAW:IDATA_RAW] = code[0x200:].ljust(0x200, b"\0")
    header = 0x80 + 24 + 224
    struct.pack_into("<I", image, header + 8, 0x400)
    struct.pack_into("<I", image, header + 16, 0x400)
    struct.pack_into("<I", image, header + 40 + 20, IDATA_RAW + 0x200)
    struct.pack_into("<I", image, header + 80 + 20, RELOC_RAW + 0x200)
    path.write_bytes(image)


def no_vulkan_d3d9_adapter(result, events):
    return (result.returncode == 2 and len(events) == 1 and events[0]["event"] == "diagnostic_error" and
            events[0]["detail"] == "No Vulkan 1.3 graphics device supports D3D9 color surface transfers")


def check_frame_capture(exe, target, report, profile, captures):
    def run(*options):
        result = invoke(exe, target, report, "--strict-stubs", *profile, *options)
        return result.returncode, list(map(json.loads, result.stderr.splitlines()))

    status, events = run("--capture-frames", captures)
    frames, summary = [event for event in events if event["event"] == "frame_captured"], events[-1]
    assert status == 0 and [event["frame"] for event in frames] == [1, 2], events
    assert [event["virtual_elapsed_ns"] for event in frames] == sorted(event["virtual_elapsed_ns"] for event in frames)
    assert summary["event"] == "run_summary" and summary["frames_captured"] == summary["frames_delivered"] == 2, events
    for event, color in zip(frames, (0x112233, 0x445566)):
        width, height, rows = decode_png(Path(event["file"]).read_bytes())
        assert (width, height) == (event["width"], event["height"]) == (800, 600), event
        assert rows[0][:3] == color.to_bytes(3, "big"), (event, rows[0][:3].hex())
    assert frames[0]["fnv1a64"] != frames[1]["fnv1a64"], frames

    status, events = run("--capture-frames", captures, "--capture-every", 2)
    repeated, = [event for event in events if event["event"] == "frame_captured"]
    assert status == 0 and repeated == frames[0], (repeated, frames)
    status, events = run("--capture-frames", captures, "--capture-limit", 1, "--stop-after-frames", 2)
    assert status == 0 and [event["event"] for event in events] == [
        "frame_captured", "execution_stopped", "run_summary"], events
    assert events[1]["reason"] == "frame_limit" and events[1]["frames_delivered"] == 2, events
    status, events = run("--stop-after-frames", 1)
    assert status == 0 and events[-1]["frames_delivered"] == 1, events

    for inside in (target.parent, target.parent / "new" / "frames"):
        status, events = run("--capture-frames", inside)
        assert status == 2 and "outside the guest data directory" in events[0]["detail"], events
    assert not (target.parent / "new").exists()


def test_vulkan_d3d9_headless_fullscreen(exe):
    with tempfile.TemporaryDirectory(prefix="pirates-pe32-diagnostic-vulkan-fullscreen-") as folder:
        root = Path(folder)
        target = root / "fullscreen.exe"
        report = root / "stubs.hpp"
        option = "--vulkan-d3d9-headless-fullscreen"
        profile = (option, "800", "600", "60")
        for args in ((option, "800", "600"), (option, "-1", "600", "60"), (option, "800", "600", "0"),
                     (option, "4294967296", "600", "60"), (option, "3840", "2160", "60"),
                     (*profile, *profile)):
            result = invoke(exe, target, report, *args)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 2 and event["event"] == "diagnostic_error", (args, event)
            detail = event["detail"]
            assert detail == "Missing option value" or "fullscreen" in detail, (args, event)

        for mode in ("disabled", "foreign", "mismatched", "child", "destroyed", "stale-present", "live", "gamma"):
            d3d9_headless_fullscreen_fixture(target, mode)
            flags = ("--vulkan-d3d9",) if mode == "disabled" else profile
            trace = ("--trace-d3d9-return",) if mode == "gamma" else ()
            result = invoke(exe, target, report, "--strict-stubs", *flags, *trace)
            events = list(map(json.loads, result.stderr.splitlines()))
            if mode == "disabled" and no_vulkan_d3d9_adapter(result, events):
                print(f"SKIP: {events[0]['detail']}")
                return 77
            assert result.returncode == 0 and report_rows(report) == [], (mode, events)
            if mode == "gamma":
                set_gamma, get_gamma = [event for event in events if event.get("symbol") in
                                        ("SetGammaRamp", "GetGammaRamp")]
                assert set_gamma["symbol"] == "SetGammaRamp" and set_gamma["set_gamma_ramp_inputs"] == {
                    "swap_chain": 0, "flags": 1, "ramp_present": True}, events
                assert get_gamma["symbol"] == "GetGammaRamp" and get_gamma["get_gamma_ramp_inputs"] == {
                    "swap_chain": 0, "ramp_present": True}, events
                events = [event for event in events if event["event"] != "d3d9_call_return"]
            expected = [{"event": "execution_complete", "guest_exit_code": 0}]
            if mode != "disabled":
                expected.insert(0, {"event": "headless_fullscreen_complete", "frames_delivered": 2 if mode == "live" else 0,
                                    "virtual_elapsed_ns": 33_333_334 if mode == "live" else 0})
            assert events == expected, (mode, events)
            if mode == "live":
                captures = root.parent / f"{root.name}-frames"
                try:
                    check_frame_capture(exe, target, report, profile, captures)
                finally:
                    shutil.rmtree(captures, ignore_errors=True)
        print("PASS: virtual fullscreen, guest HWND lifecycle and cooperative level, two lockable buffers, paced frames and shared QPC")
        return 0


def test_vulkan_d3d9_base(exe):
    with tempfile.TemporaryDirectory(prefix="pirates-pe32-diagnostic-vulkan-d3d9-") as folder:
        root = Path(folder)
        target = root / "dynamic-d3d9.exe"
        report = root / "stubs.hpp"
        dynamic_library_fixture(target, mode="d3d9-enabled")
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9")
        events = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
        if no_vulkan_d3d9_adapter(result, events):
            print(f"SKIP: {events[0]['detail']}")
            return 77
        assert result.returncode == 0 and report_rows(report) == [], result.stderr
        assert [event["event"] for event in events] == [
            "missing_dynamic_export", "missing_dynamic_export", "execution_complete",
        ], events
        assert [(event["module"], event.get("symbol"), event.get("ordinal"))
                for event in events if event["event"] == "missing_dynamic_export"] == [
            ("d3d9.dll", "direct3dcreate9", None), ("d3d9.dll", None, 65535),
        ], events
        assert events[-1] == {"event": "execution_complete", "guest_exit_code": 0}, events
        print("PASS: diagnostic Vulkan D3D9 opt-in, module references, exact exports and callable COM factory")

        for mode in ("complete", "unsupported", "unsupported_nonexec", "unsupported_missing", "invalid_return"):
            returns, unsupported_return = d3d9_create_device_fixture(target, mode)
            failed = mode != "complete"
            trace_flags = ["--trace-d3d9-return"]
            if failed:
                trace_flags.append("--trace-thunk-entry")
            result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", *trace_flags)
            assert result.returncode == int(failed) and report_rows(report) == [], result.stderr
            events = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
            returned = [event for event in events if event["event"] == "d3d9_call_return"]
            assert [event["symbol"] for event in returned] == (
                ["Direct3DCreate9"] + ["CreateDevice"] * len(returns) + ([] if failed else ["Release", "Release"])
            ), events
            windows = [
                (False, False, False, "none"),
                (True, False, False, "focus_window"),
                (False, True, False, "device_window"),
                (True, True, True, "device_window"),
                (True, True, False, "device_window"),
            ]
            expected_results = ["0x00000000"] + ["0x8876086c"] * (len(windows) - 1) + ["0x80004003"]
            for index, (event, offset, eax) in enumerate(zip(returned[1:], returns, expected_results)):
                assert event["module"] == "d3d9.dll" and event["interface"] == "IDirect3D9", event
                assert (int(event["guest_return"], 16) & 0xFFF) == offset - TEXT_RVA, event
                assert event["result_eax"] == eax, event
                if index < len(windows):
                    windowed = index == 0
                    focus_present, device_present, windows_match, window_source = windows[index]
                    assert event["create_device_inputs"] == {
                        "adapter": 0, "device_type": 1, "behavior_flags": 32,
                        "focus_window_present": focus_present, "device_window_present": device_present,
                        "windows_match": windows_match, "effective_window_source": window_source,
                        "back_buffer_width": 709, "back_buffer_height": 363,
                        "back_buffer_format": 21 if windowed else 22, "back_buffer_count": 0 if windowed else 3,
                        "swap_effect": 0 if windowed else 1,
                        "multisample_type": 0 if windowed else 2, "multisample_quality": 0 if windowed else 3,
                        "windowed": windowed, "auto_depth_stencil": not windowed, "auto_depth_stencil_format": 75,
                        "flags": 0 if windowed else 2, "fullscreen_refresh_rate_hz": 0 if windowed else 60,
                        "presentation_interval": 0 if windowed else 0x80000000,
                    }, event
                else:
                    assert "create_device_inputs" not in event, event
                if failed:
                    entry = events[events.index(event) - 1]
                    assert entry["event"] == "iat_call_enter" and entry["symbol"] == "CreateDevice", events
                    assert (entry["eip"], entry["guest_return"]) == (event["eip"], event["guest_return"]), events
            if mode.startswith("unsupported"):
                entry, failure = events[-2:]
                assert entry["event"] == "iat_call_enter" and failure["event"] == "unsupported_d3d9_method", events
                assert entry["slot"] == failure["slot"] == 17, events
                assert entry["interface"] == failure["interface"] == "IDirect3DDevice9", events
                assert failure["severity"] == "fatal" and failure["eip"] == entry["eip"], events
                if unsupported_return is not None:
                    assert failure["guest_return"] == entry["guest_return"], events
                    assert (int(failure["guest_return"], 16) & 0xFFF) == unsupported_return - TEXT_RVA, events
                    result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9")
                    untraced, = map(json.loads, result.stderr.splitlines())
                    assert result.returncode == 1 and report_rows(report) == [], untraced
                    assert untraced["event"] == failure["event"], untraced
                    assert (int(untraced["guest_return"], 16) & 0xFFF) == unsupported_return - TEXT_RVA, untraced
                else:
                    assert "guest_return" not in failure, events
                    if mode == "unsupported_nonexec":
                        assert failure["stack"]["mapped"], failure
                        assert (int(entry["guest_return"], 16) & 0xFFF) == KERNEL_IAT - IDATA_RVA, entry
                    else:
                        assert "guest_return" not in entry and failure["stack"] == {
                            "address": "0x00010000", "mapped": False,
                        }, events
            elif mode == "invalid_return":
                entry, failure = events[-2:]
                assert entry["event"] == "iat_call_enter" and entry["symbol"] == "GetAdapterCount", events
                assert failure["event"] == "invalid_guest_memory" and failure["access"] == "execute", events
                assert failure["guest_address"] == entry["guest_return"], events
            else:
                assert events[:-1] == returned and events[-1] == {
                    "event": "execution_complete", "guest_exit_code": 0,
                }, events
        print("PASS: exact CreateDevice HRESULTs and checked return addresses for strict unsupported D3D9 slots")
        print("PASS: exact scalar CreateDevice inputs, with fields omitted for an unreadable presentation record")

        d3d9_factory_query_fixture(target)
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        assert result.returncode == 0 and report_rows(report) == [], events
        factory, format_check, depth_check, release, completion = events
        assert factory["symbol"] == "Direct3DCreate9" and release["symbol"] == "Release", events
        assert completion == {"event": "execution_complete", "guest_exit_code": 0}, events
        common = {"event": "d3d9_call_return", "module": "d3d9.dll", "interface": "IDirect3D9",
                  "result_eax": "0x8876086c"}
        for event, method, key, inputs in (
            (format_check, "CheckDeviceFormat", "check_device_format_inputs",
             {"adapter": 3, "device_type": 2, "adapter_format": 22, "usage": 1, "resource_type": 4, "check_format": 20}),
            (depth_check, "CheckDepthStencilMatch", "check_depth_stencil_match_inputs",
             {"adapter": 7, "device_type": 3, "adapter_format": 21, "render_target_format": 22, "depth_stencil_format": 75}),
        ):
            assert event == {**common, "symbol": method, "eip": event["eip"], "guest_return": event["guest_return"],
                             key: inputs}, event
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9")
        assert result.returncode == 0 and report_rows(report) == [], result.stderr
        assert list(map(json.loads, result.stderr.splitlines())) == [completion], result.stderr
        for method, size in (("CheckDeviceFormat", 32), ("CheckDepthStencilMatch", 28),
                             ("GetAdapterModeCount", 16), ("EnumAdapterModes", 24)):
            d3d9_factory_query_fixture(target, unreadable=method)
            result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return",
                            "--trace-thunk-entry")
            events = list(map(json.loads, result.stderr.splitlines()))
            assert result.returncode == 1 and report_rows(report) == [], events
            entry, failure = events[-2:]
            assert entry["event"] == "iat_call_enter" and entry["symbol"] == method, events
            assert failure["event"] == "invalid_guest_memory" and failure["access"] == "read", events
            assert failure["size"] == size and failure["eip"] == entry["eip"], events
            assert [event["symbol"] for event in events if event["event"] == "d3d9_call_return"] == [
                "Direct3DCreate9",
            ], events
        print("PASS: exact scalar D3D9 capability selectors, tracing opt-in and unreturned short frames")

        d3d9_factory_query_fixture(target, mode_catalog=True)
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9-headless-fullscreen",
                        "800", "600", "60", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        assert result.returncode == 0 and report_rows(report) == [], events
        factory, first_count, second_count, first_mode, missing_mode, release, fullscreen_done, completion = events
        assert factory["symbol"] == "Direct3DCreate9" and release["symbol"] == "Release", events
        assert fullscreen_done == {"event": "headless_fullscreen_complete", "frames_delivered": 0,
                                   "virtual_elapsed_ns": 0}, events
        assert completion == {"event": "execution_complete", "guest_exit_code": 0}, events
        for event, method, key, selectors, eax in (
            (first_count, "GetAdapterModeCount", "get_adapter_mode_count_inputs",
             {"adapter": 0, "format": 22}, "0x00000001"),
            (second_count, "GetAdapterModeCount", "get_adapter_mode_count_inputs",
             {"adapter": 0, "format": 23}, "0x00000000"),
            (first_mode, "EnumAdapterModes", "enum_adapter_modes_inputs",
             {"adapter": 0, "format": 22, "index": 0}, "0x00000000"),
            (missing_mode, "EnumAdapterModes", "enum_adapter_modes_inputs",
             {"adapter": 0, "format": 22, "index": 1}, "0x8876086c"),
        ):
            assert event == {"event": "d3d9_call_return", "module": "d3d9.dll", "interface": "IDirect3D9",
                             "symbol": method, "eip": event["eip"], "guest_return": event["guest_return"],
                             "result_eax": eax, key: selectors}, event
        print("PASS: exact D3D9 adapter and format selectors for mode counts and indexed enumeration")

        d3d9_lockable_backbuffer_fixture(target)
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        assert result.returncode == 0 and report_rows(report) == [], events
        assert events[-1] == {"event": "execution_complete", "guest_exit_code": 0}, events
        assert all(event["event"] == "d3d9_call_return" for event in events[:-1]), events
        assert events[0]["symbol"] == "Direct3DCreate9" and int(events[0]["result_eax"], 16), events[0]
        assert [(event["symbol"], event["result_eax"]) for event in events[1:-1]] == [
            ("CreateDevice", "0x8876086c"),
            ("CreateDevice", "0x00000000"), ("GetBackBuffer", "0x00000000"),
            ("LockRect", "0x00000000"), ("UnlockRect", "0x00000000"),
            ("LockRect", "0x00000000"), ("UnlockRect", "0x00000000"),
            ("Release", "0x00000000"), ("Release", "0x00000000"), ("Release", "0x00000000"),
        ], events
        print("PASS: 800x600 Vulkan X8/D24S8 backbuffer upload, exact 3200-byte pitch and read-only replay")

        return 0


def test_vulkan_d3d9_state(exe):
    with tempfile.TemporaryDirectory(prefix="pirates-pe32-diagnostic-vulkan-state-") as folder:
        root = Path(folder)
        target = root / "state-d3d9.exe"
        report = root / "stubs.hpp"
        d3d9_create_device_fixture(target, "texture_trace")
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        if no_vulkan_d3d9_adapter(result, events):
            print(f"SKIP: {events[0]['detail']}")
            return 77
        assert result.returncode == 0 and report_rows(report) == [], events
        capability, = [event for event in events if event.get("symbol") == "CheckDeviceFormat"]
        expected_texture = (
            ("CreateTexture", "0x8876086c", "create_texture_inputs",
             {"width": 2, "height": 2, "levels": 2, "usage": 0, "format": 21, "pool": 1,
              "output_present": True, "shared_handle_present": False}),
            ("SetTexture", "0x8876086c", "set_texture_inputs", {"stage": 1, "texture_present": True}),
            ("SetTextureStageState", "0x00000000", "set_texture_stage_state_inputs",
             {"stage": 0, "state": 1, "value": 2}),
            ("SetSamplerState", "0x8876086c", "set_sampler_state_inputs", {"sampler": 0, "state": 5, "value": 2}),
            ("SetFVF", "0x00000000", "set_fvf_inputs", {"fvf": 0x144}),
            ("DrawPrimitiveUP", "0x8876086c", "draw_primitive_up_inputs",
             {"primitive_type": 4, "primitive_count": 2, "vertices_present": True, "vertex_stride": 29}),
        )
        methods = {expected[0] for expected in expected_texture}
        texture_calls = [event for event in events if event.get("symbol") in methods]
        if capability["result_eax"] == "0x00000000":
            assert len(texture_calls) == len(expected_texture), events
            for event, (method, eax, field, inputs) in zip(texture_calls, expected_texture):
                assert event == {"event": "d3d9_call_return", "module": "d3d9.dll", "interface": "IDirect3DDevice9",
                                 "symbol": method, "eip": event["eip"], "guest_return": event["guest_return"],
                                 "result_eax": eax, field: inputs}, event
            print("PASS: exact scalar texture, sampler and user draw returns through optional D3D9 slots")
        else:
            assert capability["result_eax"] == "0x8876086a" and not texture_calls, events
            print("SKIP: Vulkan device does not expose the optional guest texture profile")

        d3d9_create_device_fixture(target, "stream_trace")
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        assert result.returncode == 0 and report_rows(report) == [], events
        capability, = [event for event in events if event.get("symbol") == "CheckDeviceFormat"]
        expected_stream = {
            "CreateVertexBuffer": ("create_vertex_buffer_inputs",
                                   {"length": 0, "usage": 8, "fvf": 0x144, "pool": 1,
                                    "output_present": True, "shared_handle_present": False}),
            "SetStreamSource": ("set_stream_source_inputs",
                                {"stream": 1, "buffer_present": True, "offset": 12, "stride": 32}),
            "DrawPrimitive": ("draw_primitive_inputs",
                              {"primitive_type": 4, "start_vertex": 7, "primitive_count": 2}),
        }
        stream_calls = [event for event in events if event.get("symbol") in expected_stream]
        if capability["result_eax"] == "0x00000000":
            assert [event["symbol"] for event in stream_calls] == list(expected_stream), events
            for event in stream_calls:
                field, inputs = expected_stream[event["symbol"]]
                assert event == {"event": "d3d9_call_return", "module": "d3d9.dll", "interface": "IDirect3DDevice9",
                                 "symbol": event["symbol"], "eip": event["eip"], "guest_return": event["guest_return"],
                                 "result_eax": "0x8876086c", field: inputs}, event
            print("PASS: exact scalar vertex buffer, stream binding and non-indexed draw return trace")
        else:
            assert capability["result_eax"] == "0x8876086a" and not stream_calls, events
            print("SKIP: Vulkan device does not expose the optional guest stream profile")

        d3d9_create_device_fixture(target, "texture_level_trace")
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        assert result.returncode == 0 and report_rows(report) == [], events
        capability, = [event for event in events if event.get("symbol") == "CheckDeviceFormat"]
        levels = [event for event in events if event.get("symbol") == "GetSurfaceLevel"]
        if capability["result_eax"] == "0x00000000":
            assert len(levels) == 2, events
            for event, (level, eax) in zip(levels, ((1, "0x8876086c"), (0, "0x00000000"))):
                assert event == {"event": "d3d9_call_return", "module": "d3d9.dll",
                                 "interface": "IDirect3DTexture9", "symbol": "GetSurfaceLevel",
                                 "eip": event["eip"], "guest_return": event["guest_return"], "result_eax": eax,
                                 "get_surface_level_inputs": {"level": level, "output_present": True}}, event
            print("PASS: checked level and output flag on rejected and successful texture surface views")
        else:
            assert capability["result_eax"] == "0x8876086a" and not levels, events
            print("SKIP: Vulkan device does not expose the optional guest texture level profile")

        d3d9_create_device_fixture(target, "transform_trace")
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        assert result.returncode == 0 and report_rows(report) == [], events
        capability, = [event for event in events if event.get("symbol") == "CheckDeviceFormat"]
        expected_state_calls = (
            ("SetTransform", "0x00000000", "set_transform_inputs", {"state": 2, "matrix_present": True}),
            ("GetTransform", "0x00000000", "get_transform_inputs", {"state": 2, "matrix_present": True}),
            ("SetRenderState", "0x8876086c", "set_render_state_inputs", {"state": 7, "value": 2}),
            ("SetRenderState", "0x00000000", "set_render_state_inputs", {"state": 14, "value": 0}),
            ("SetRenderState", "0x00000000", "set_render_state_inputs", {"state": 23, "value": 8}),
        )
        methods = {expected[0] for expected in expected_state_calls}
        state_calls = [event for event in events if event.get("symbol") in methods]
        if capability["result_eax"] == "0x00000000":
            assert len(state_calls) == len(expected_state_calls), events
            for event, (symbol, eax, field, inputs) in zip(state_calls, expected_state_calls):
                assert event == {"event": "d3d9_call_return", "module": "d3d9.dll", "interface": "IDirect3DDevice9",
                                 "symbol": symbol, "eip": event["eip"], "guest_return": event["guest_return"],
                                 "result_eax": eax, field: inputs}, event
            print("PASS: checked transform and render-state selectors without exposing matrix contents")
        else:
            assert capability["result_eax"] == "0x8876086a" and not state_calls, events
            print("SKIP: Vulkan device does not expose the optional guest draw profile")

        d3d9_create_device_fixture(target, "viewport_trace")
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9", "--trace-d3d9-return")
        events = list(map(json.loads, result.stderr.splitlines()))
        assert result.returncode == 0 and report_rows(report) == [], events
        capability, = [event for event in events if event.get("symbol") == "CheckDeviceFormat"]
        viewport_calls = [event for event in events if event.get("symbol") in ("SetViewport", "GetViewport")]
        if capability["result_eax"] == "0x00000000":
            expected_viewport = (
                ("SetViewport", "set_viewport_inputs",
                 {"viewport_present": True, "viewport": {"x": 2, "y": 1, "width": 4, "height": 5,
                                                        "min_z_bits": 0x3E800000, "max_z_bits": 0x3F400000}}),
                ("GetViewport", "get_viewport_inputs", {"viewport_present": True}),
            )
            assert len(viewport_calls) == len(expected_viewport), events
            for event, (symbol, field, inputs) in zip(viewport_calls, expected_viewport):
                assert event == {"event": "d3d9_call_return", "module": "d3d9.dll", "interface": "IDirect3DDevice9",
                                 "symbol": symbol, "eip": event["eip"], "guest_return": event["guest_return"],
                                 "result_eax": "0x00000000", field: inputs}, event
            print("PASS: checked viewport input rectangle, depth bits and output pointer")
        else:
            assert capability["result_eax"] == "0x8876086a" and not viewport_calls, events
            print("SKIP: Vulkan device does not expose the optional guest draw profile")

        d3d9_create_device_fixture(target, "caps_trace")
        for profile in (("--vulkan-d3d9",), ("--vulkan-d3d9-headless-fullscreen", "800", "600", "60")):
            result = invoke(exe, target, report, "--strict-stubs", *profile, "--trace-d3d9-return")
            events = list(map(json.loads, result.stderr.splitlines()))
            assert result.returncode == 0 and report_rows(report) == [], events
            texture_query, = [event for event in events if event.get("symbol") == "CheckDeviceFormat"]
            assert texture_query["result_eax"] in ("0x00000000", "0x8876086a"), texture_query
            texture_supported = texture_query["result_eax"] == "0x00000000"
            extent = 2048 if texture_supported else 0
            # The Vulkan production backend pairs this sampled format with dual-stage support
            # in both the ordinary and the virtual fullscreen device profiles.
            stage_count = 2 if texture_supported else 0
            caps = [event for event in events if event.get("symbol") == "GetDeviceCaps"]
            expected = [("IDirect3D9", "0x00000000", (0, 1, True)),
                        ("IDirect3D9", "0x8876086c", (7, 1, True)),
                        ("IDirect3D9", "0x8876086a", (0, 2, True)),
                        ("IDirect3D9", "0x80004003", (0, 1, False)),
                        ("IDirect3DDevice9", "0x00000000", None), ("IDirect3DDevice9", "0x80004003", None)]
            assert len(caps) == len(expected), events
            for event, (interface, hresult, selectors) in zip(caps, expected):
                assert (event["interface"], event["result_eax"]) == (interface, hresult), event
                if selectors:
                    assert event["get_device_caps_inputs"] == dict(zip(
                        ("adapter", "device_type", "output_present"), selectors)), event
                else:
                    assert "get_device_caps_inputs" not in event, event
                if hresult == "0x00000000":
                    assert event["get_device_caps_outputs"] == {
                        "device_type": 1, "adapter_ordinal": 0,
                        "presentation_intervals": 0 if len(profile) == 1 else 0x80000001,
                        "device_caps": 0, "primitive_misc_caps": 0, "raster_caps": 0,
                        "texture_caps": 0x4 if texture_supported else 0,
                        "texture_filter_caps": 0x01000100 if texture_supported else 0,
                        "texture_address_caps": 0x4 if texture_supported else 0,
                        "max_texture_width": extent, "max_texture_height": extent,
                        "max_texture_blend_stages": stage_count, "max_simultaneous_textures": stage_count,
                        "vertex_shader_version": 0, "pixel_shader_version": 0,
                    }, event
                else:
                    assert "get_device_caps_outputs" not in event, event
        result = invoke(exe, target, report, "--strict-stubs", "--vulkan-d3d9")
        assert result.returncode == 0 and report_rows(report) == [], result.stderr
        assert list(map(json.loads, result.stderr.splitlines())) == [
            {"event": "execution_complete", "guest_exit_code": 0},
        ], result.stderr
        print("PASS: factory and device caps expose only selected successful output scalars under opt-in tracing")

        return 0


def test_diagnostic_startup(exe):
    with tempfile.TemporaryDirectory(prefix="pirates-pe32-diagnostic-startup-") as folder:
        root = Path(folder)
        target = root / "fixture.exe"
        first_return_rva = fixture(target)
        abi = root / "abi.json"
        abi.write_text(json.dumps({"fixture.dll": {
            "Repeated": {"stack_bytes": 4, "eax": STUB_RETURN},
            "Other": {"stack_bytes": 0},
        }}), encoding="utf-8")
        report = root / "stubs.hpp"
        result = invoke(exe, target, report, "--stub-abi", abi)
        assert result.returncode == 0, result.stderr
        hits = import_records(result)
        assert [(hit["module"].lower(), hit["symbol"], hit["call_count"]) for hit in hits] == [
            ("fixture.dll", "Other", 1), ("fixture.dll", "Repeated", 1)
        ], result.stderr
        assert report_rows(report) == [("fixture.dll", "Repeated", 3), ("fixture.dll", "Other", 1)], report.read_text()
        assert [json.loads(line)["event"] for line in result.stderr.splitlines()] == [
            "unimplemented_iat", "unimplemented_iat", "execution_complete",
        ], result.stderr

        strict_report = root / "strict.hpp"
        result = invoke(exe, target, strict_report, "--strict-stubs", "--stub-abi", abi, "--max-instructions", 3,
                        timed_slices=True)
        assert result.returncode == 1, result.stderr
        assert [json.loads(line)["event"] for line in result.stderr.splitlines()] == ["unimplemented_iat"], result.stderr
        hits = import_records(result)
        assert len(hits) == 1, result.stderr
        hit = hits[0]
        assert hit["symbol"] == "Other" and hit["call_count"] == 1 and hit["reason"] == "strict_stubs", hit
        registers = hit["registers"]
        assert {"eax", "ebx", "ecx", "edx", "esi", "edi", "esp", "ebp", "eip", "eflags"} <= registers.keys(), hit
        assert int(registers["eax"], 16) == REGISTER_MARKER, hit
        stack = hit["stack"]
        assert stack["mapped"] and stack["size"] >= 8 and int(stack["address"], 16) == int(registers["esp"], 16), hit
        return_address = struct.unpack_from("<I", bytes.fromhex(stack["bytes"]))[0]
        # The loader may relocate the image, but the return address keeps its page offset.
        assert (return_address & 0xFFF) == (first_return_rva & 0xFFF), hit
        assert report_rows(strict_report) == [("fixture.dll", "Other", 1)], strict_report.read_text()

        missing_report = root / "missing.hpp"
        result = invoke(exe, target, missing_report)
        assert result.returncode == 1, result.stderr
        hits = import_records(result)
        assert [(hit["symbol"], hit["call_count"]) for hit in hits] == [("Other", 1)], result.stderr
        assert report_rows(missing_report) == [("fixture.dll", "Other", 1)], missing_report.read_text()

        budget_report = root / "budget.hpp"
        result = invoke(exe, target, budget_report, "--stub-abi", abi, "--max-instructions", 3)
        observed, stopped = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and observed["event"] == "unimplemented_iat", result.stderr
        assert stopped["event"] == "execution_stopped" and stopped["reason"] == "instruction_budget", stopped
        assert stopped["instructions_executed"] == stopped["instruction_limit"] == 3, stopped
        assert int(stopped["eip"], 16) - int(stopped["last_executed_eip"], 16) == 6, stopped
        assert report_rows(budget_report) == [("fixture.dll", "Other", 1)], budget_report.read_text()

        loop_target = root / "budget-loop.exe"
        image = single_module_fixture(loop_target, ("GetLastError",))
        write_kernel_fixture(loop_target, image, b"\x90\xeb\xfd", [])  # nop / jmp back to nop
        for timed_slices in (True, False):
            result = invoke(exe, loop_target, budget_report, "--strict-stubs", "--max-instructions", 3,
                            timed_slices=timed_slices)
            stopped, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(budget_report) == [], result.stderr
            assert stopped["event"] == "execution_stopped" and stopped["reason"] == "instruction_budget", stopped
            assert stopped["severity"] == "fatal" and stopped["instructions_executed"] == stopped["instruction_limit"] == 3, stopped
            assert int(stopped["eip"], 16) - int(stopped["last_executed_eip"], 16) == 1, stopped
        result = invoke(exe, loop_target, budget_report, "--max-instructions", 0)
        rejected, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 2 and rejected["event"] == "diagnostic_error", result.stderr
        assert rejected["detail"] == "Instruction budget must be positive", rejected
        result = invoke(exe, target, strict_report, "--strict-stubs", "--max-instructions", 3)
        missing, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and missing["event"] == "unimplemented_iat" and missing["symbol"] == "Other", result.stderr
        assert report_rows(strict_report) == [("fixture.dll", "Other", 1)], strict_report.read_text()

        limit = 1 << 40
        result = invoke(exe, loop_target, budget_report, "--strict-stubs", "--max-instructions", limit,
                        timed_slices=True)
        stopped, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(budget_report) == [], result.stderr
        assert stopped["event"] == "execution_stopped" and stopped["reason"] == "slice_timeout", stopped
        assert stopped["instruction_limit"] == limit and 0 < stopped["instructions_executed"] < limit, stopped
        print("PASS: diagnostic budget and slice timeout remain distinct from strict imports and completion")

        test_thunk_entry_trace(exe, root)
        test_com_creation_metadata(exe, root)
        test_dxdiag(exe, root)
        test_dxdiag_versions(exe, root)
        test_dxdiag_letter(exe, root)
        test_variant_init(exe, root)
        test_variant_clear(exe, root)
        test_sys_string_len(exe, root)
        test_widechar_acp(exe, root)
        test_headless_message_box(exe, root)


def test_diagnostic_crt(exe):
    with tempfile.TemporaryDirectory(prefix="pirates-pe32-diagnostic-crt-") as folder:
        root = Path(folder)
        heap_target = root / "process-heap.exe"
        process_heap_fixture(heap_target)
        heap_report = root / "heap-stubs.hpp"
        result = invoke(exe, heap_target, heap_report, "--strict-stubs")
        assert result.returncode == 0, result.stderr
        assert not import_records(result), result.stderr
        assert report_rows(heap_report) == []
        print("PASS: diagnostic guest process heap allocates, grows, preserves data and rejects double frees and guard corruption")

        module_target = root / "module-main.exe"
        main_module_fixture(module_target)
        module_report = root / "module-stubs.hpp"
        result = invoke(exe, module_target, module_report, "--strict-stubs")
        assert result.returncode == 0, result.stderr
        assert not import_records(result), result.stderr
        assert report_rows(module_report) == []
        print("PASS: diagnostic main module resolves NULL and mixed-case basename, rejects foreign names and bad pointers")

        crt_target = root / "crt-app-type.exe"
        crt_app_type_fixture(crt_target)
        crt_report = root / "crt-stubs.hpp"
        result = invoke(exe, crt_target, crt_report, "--strict-stubs")
        assert result.returncode == 0, result.stderr
        assert not import_records(result) and report_rows(crt_report) == [], result.stderr
        events = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
        assert [event["value"] for event in events if event["event"] == "crt_app_type"] == [1, 2], events
        print("PASS: CRT startup modes, cdecl frames, writable file modes and x87 precision control")

        invalid_crt_target = root / "crt-invalid-control.exe"
        crt_app_type_fixture(invalid_crt_target, invalid_control=True)
        result = invoke(exe, invalid_crt_target, crt_report, "--strict-stubs")
        assert result.returncode == 1 and "Unsupported diagnostic _controlfp mask or precision" in result.stderr, result.stderr

        initializer_target = root / "crt-initializers.exe"
        initializer_report = root / "initializer-stubs.hpp"
        initializer_fixture(initializer_target)
        result = invoke(exe, initializer_target, initializer_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(initializer_report) == [], result.stderr
        for case, message in (("range", "Invalid diagnostic _initterm initializer table"),
                              ("target", "Diagnostic CRT callback is outside executable image memory"),
                              ("entry-return", "Guest entry returned with pending diagnostic CRT callbacks")):
            initializer_fixture(initializer_target, failure=case)
            result = invoke(exe, initializer_target, initializer_report, "--strict-stubs")
            assert result.returncode == 1 and message in result.stderr, result.stderr
        initializer_fixture(initializer_target, failure="import")
        result = invoke(exe, initializer_target, initializer_report, "--strict-stubs")
        assert result.returncode == 1, result.stderr
        hits = import_records(result)
        assert len(hits) == 1 and hits[0]["symbol"] == "FixtureStop", hits
        chain = hits[0]["crt_initializers"]
        assert len(chain) == 2 and int(chain[0]["target"], 16) < int(chain[1]["target"], 16), chain
        assert all(int(frame["caller_return"], 16) < int(chain[1]["target"], 16) for frame in chain), chain
        print("PASS: CRT initializer order, skipped nulls, nested callbacks, strict call chain and invalid ranges")

        exit_target = root / "crt-exit-callbacks.exe"
        exit_callbacks_fixture(exit_target)
        result = invoke(exe, exit_target, initializer_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(initializer_report) == [], result.stderr
        print("PASS: CRT exit callbacks preserve duplicate and nested registrations and run in reverse order")

        for mode, status in (("live", 100), ("empty", 0), ("drained", 0xFFFFFFF7)):
            exit_callbacks_fixture(exit_target, mode)
            result = invoke(exe, exit_target, initializer_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 0 and report_rows(initializer_report) == [], (mode, event)
            assert event == {"event": "execution_complete", "guest_exit_code": status}, (mode, event)
        exit_callbacks_fixture(exit_target, "fault")
        result = invoke(exe, exit_target, initializer_report, "--strict-stubs")
        fault, = import_records(result)
        assert result.returncode == 1 and fault["symbol"] == "FixtureStop", result.stderr
        assert len(fault["crt_exit_callbacks"]) == 1, fault
        assert all(event["event"] != "execution_complete" for event in map(json.loads, result.stderr.splitlines()))
        print("PASS: CRT exit drains guest callbacks once, preserves the full exit code and propagates callback failures")

        args_target = root / "crt arguments.exe"
        args_report = root / "arguments-stubs.hpp"
        main_arguments_fixture(args_target)
        result = invoke(exe, args_target, args_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(args_report) == [], result.stderr
        guest_args = ("two words", 'quote"and\\slash', "")
        guest_env = ("GUEST_KEY=fixture", "EMPTY=")
        main_arguments_fixture(args_target, tuple(x.encode("ascii") for x in guest_args),
                               tuple(x.encode("ascii") for x in guest_env))
        options = [argument for value in guest_args for argument in ("--guest-arg", value)]
        options.extend(argument for value in guest_env for argument in ("--guest-env", value))
        result = invoke(exe, args_target, args_report, "--strict-stubs", *options)
        assert result.returncode == 0 and report_rows(args_report) == [], result.stderr
        for case, message in (("wildcard", "requires wildcard expansion and new mode off"),
                              ("mode", "requires wildcard expansion and new mode off"),
                              ("output", "invalid_guest_memory")):
            main_arguments_fixture(args_target, failure=case)
            result = invoke(exe, args_target, args_report, "--strict-stubs")
            assert result.returncode == 1 and message in result.stderr, result.stderr
        print("PASS: CRT argument and environment vectors, empty defaults, cdecl frame and invalid setup")

        argv_target = root / "crt-argv-cell.exe"
        argv_report = root / "argv-cell-stubs.hpp"
        argv_accessor_fixture(argv_target)
        result = invoke(exe, argv_target, argv_report, "--strict-stubs", "--guest-arg", "original")
        assert result.returncode == 0 and report_rows(argv_report) == [], result.stderr
        print("PASS: legacy CRT writable argv cell, fresh allocations and stable environment")

        memset_target = root / "crt-memset.exe"
        memset_report = root / "memset-stubs.hpp"
        memset_fixture(memset_target)
        result = invoke(exe, memset_target, memset_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(memset_report) == [], result.stderr
        memset_fixture(memset_target, invalid=True)
        result = invoke(exe, memset_target, memset_report, "--strict-stubs")
        assert result.returncode == 1 and "invalid_guest_memory" in result.stderr, result.stderr
        print("PASS: diagnostic CRT memset pointer, low byte, untouched guards and zero size")

        memmove_target = root / "crt-memmove.exe"
        memmove_report = root / "memmove-stubs.hpp"
        memmove_fixture(memmove_target)
        result = invoke(exe, memmove_target, memmove_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(memmove_report) == [], result.stderr
        memmove_fixture(memmove_target, invalid=True)
        result = invoke(exe, memmove_target, memmove_report, "--strict-stubs")
        assert result.returncode == 1 and "invalid_guest_memory" in result.stderr, result.stderr
        print("PASS: diagnostic CRT memmove overlapping ranges, invalid source and zero size")

        size_target, size_report = root / "crt-msize.exe", root / "crt-msize-stubs.hpp"
        crt_msize_fixture(size_target)
        size_result = invoke(exe, size_target, size_report, "--strict-stubs")
        assert size_result.returncode == 0 and report_rows(size_report) == [], size_result.stderr
        for failure in ("released", "interior", "guard"):
            crt_msize_fixture(size_target, failure)
            size_result = invoke(exe, size_target, size_report, "--strict-stubs")
            event, = map(json.loads, size_result.stderr.splitlines())
            assert size_result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["symbol"] == "_msize" and event["access"] == "read", event
        print("PASS: diagnostic CRT _msize reports the native extent of live guarded allocations")

        for symbol in ("strchr", "strrchr"):
            search_target = root / f"crt-{symbol}.exe"
            search_report = root / f"{symbol}-stubs.hpp"
            byte_search_fixture(search_target, symbol)
            result = invoke(exe, search_target, search_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(search_report) == [], result.stderr
            byte_search_fixture(search_target, symbol, invalid=True)
            result = invoke(exe, search_target, search_report, "--strict-stubs")
            assert result.returncode == 1 and "invalid_guest_memory" in result.stderr, result.stderr
        print("PASS: diagnostic CRT strchr/strrchr first and last match, terminator, byte truncation and invalid source")

        substring_target = root / "crt-strstr.exe"
        substring_report = root / "strstr-stubs.hpp"
        substring_search_fixture(substring_target)
        result = invoke(exe, substring_target, substring_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(substring_report) == [], result.stderr
        for invalid in ("haystack", "needle"):
            substring_search_fixture(substring_target, invalid=invalid)
            result = invoke(exe, substring_target, substring_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == "0x00000001" and event["access"] == "read_string", event
        print("PASS: diagnostic CRT strstr first match, empty strings, high byte, invalid pointers and cdecl stack")

        compare_target = root / "crt-stricmp.exe"
        compare_report = root / "stricmp-stubs.hpp"
        stricmp_fixture(compare_target)
        result = invoke(exe, compare_target, compare_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(compare_report) == [], result.stderr
        for invalid, address in (("left", "0x00000001"), ("right", "0x00010000")):
            stricmp_fixture(compare_target, invalid=invalid)
            result = invoke(exe, compare_target, compare_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == address and event["access"] == "read_string", event
        print("PASS: diagnostic CRT _stricmp byte ordering, LC_CTYPE modes, LastError, checked inputs and cdecl stack")

        strncmp_target = root / "strncmp.exe"
        strncmp_report = root / "strncmp-stubs.hpp"
        for mode in ("ordinary", "guard-nul", "guard-mismatch"):
            strncmp_fixture(strncmp_target, mode)
            result = invoke(exe, strncmp_target, strncmp_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(strncmp_report) == [], (mode, result.stderr)
        for mode, address in (("bad-left", 0x10000), ("bad-right", 0x10004),
                              ("guard-equal", IMAGE_BASE + RELOC_RVA + 0x1000)):
            strncmp_fixture(strncmp_target, mode)
            result = invoke(exe, strncmp_target, strncmp_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == f"0x{address:08x}" and event["access"] == "read", event
        print("PASS: diagnostic CRT strncmp normalized unsigned ordering, bounded reads, locale and cdecl stack")

        strncpy_target = root / "strncpy.exe"
        strncpy_report = root / "strncpy-stubs.hpp"
        for mode in ("padding", "truncation", "zero"):
            strncpy_fixture(strncpy_target, mode)
            result = invoke(exe, strncpy_target, strncpy_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(strncpy_report) == [], (mode, result.stderr)
        for mode, access, address, size in (("short-source", "read", IMAGE_BASE + RELOC_RVA + 0x1000, 1),
                                             ("unmapped-source", "read", 0x10000, 1),
                                             ("readonly-dest", "write", IMAGE_BASE + IDATA_RVA + 0x170, 2),
                                             ("wrapped-dest", "write", 0xFFFFFFFF, 2)):
            strncpy_fixture(strncpy_target, mode)
            result = invoke(exe, strncpy_target, strncpy_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(strncpy_report) == [], (mode, event)
            assert event["event"] == "invalid_guest_memory" and event["access"] == access, event
            assert int(event["guest_address"], 16) == address and event["size"] == size, event
        for mode, detail in (("limit", "Diagnostic strncpy exceeds the checked byte limit"),
                             ("overlap", "Diagnostic strncpy requires nonoverlapping buffers")):
            strncpy_fixture(strncpy_target, mode)
            result = invoke(exe, strncpy_target, strncpy_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(strncpy_report) == [], (mode, event)
            assert event["event"] == "runtime_error" and event["detail"] == detail, event
        print("PASS: diagnostic CRT strncpy guarded source, 4095-byte padding, truncation and cdecl")

        atoi_target = root / "atoi.exe"
        atoi_report = root / "atoi-stubs.hpp"
        atoi_fixture(atoi_target)
        result = invoke(exe, atoi_target, atoi_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(atoi_report) == [], result.stderr
        for address in (0, 0x10000):
            atoi_fixture(atoi_target, invalid=address)
            result = invoke(exe, atoi_target, atoi_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == f"0x{address:08x}" and event["access"] == "read_string", event
        print("PASS: diagnostic CRT atoi decimal prefix, modulo overflow, LC_CTYPE, LastError and guest bounds")

        atof_target = root / "atof.exe"
        atof_report = root / "atof-stubs.hpp"
        for mode in ("ordinary", "locale", "x87-state"):
            atof_fixture(atof_target, mode)
            result = invoke(exe, atof_target, atof_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(atof_report) == [], (mode, result.stderr)
        for mode, reason in (("overflow", "numeric_profile"), ("underflow", "numeric_profile"),
                             ("subnormal", "numeric_profile"), ("stack-full", "x87_stack_full"),
                             ("pending-exception", "x87_pending_exception")):
            atof_fixture(atof_target, mode)
            for options in (("--strict-stubs",), ()):
                result = invoke(exe, atof_target, atof_report, *options)
                event, = map(json.loads, result.stderr.splitlines())
                assert result.returncode == 1 and report_rows(atof_report) == [], (mode, event)
                assert event["event"] == "unsupported_crt_atof" and event["severity"] == "fatal", event
                assert (event["module"], event["symbol"], event["reason"]) == ("msvcr71.dll", "atof", reason), event
                assert event["eip"] == "0xf11002c0", event
        atof_fixture(atof_target, "invalid")
        result = invoke(exe, atof_target, atof_report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
        assert event["guest_address"] == "0x00010000" and event["access"] == "read_string", event
        print("PASS: diagnostic CRT atof decimal/locale parsing, x87 return/state, cdecl and typed guards")

        ci_pow_target = root / "ci-pow.exe"
        ci_pow_report = root / "ci-pow-stubs.hpp"
        for mode in ("observed", "normalized-byte", "normalized-sticky", "reciprocal-byte", "reciprocal-rounded",
                     "reciprocal-endpoint", "sentinels", "signed-zero", "zero-exponent", "exact-square-root", "wrap",
                     "negative-power"):
            ci_pow_fixture(ci_pow_target, mode)
            result = invoke(exe, ci_pow_target, ci_pow_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(ci_pow_report) == [], (mode, result.stderr)
        for mode, reason in (("empty", "x87_stack_underflow"), ("missing-base", "x87_stack_underflow"),
                             ("missing-exponent", "x87_stack_underflow"), ("pending", "x87_pending_exception"),
                             ("control", "x87_control_profile"), ("mxcsr-control", "x87_control_profile"),
                             ("wide-operand", "numeric_profile"), ("negative-fraction", "numeric_profile"),
                             ("inexact-square-root", "numeric_profile"), ("nonpower-base", "numeric_profile"),
                             ("normalized-other-exponent", "numeric_profile"), ("overflow", "numeric_profile"),
                             ("underflow", "numeric_profile")):
            ci_pow_fixture(ci_pow_target, mode)
            for options in (("--strict-stubs",), ()):
                result = invoke(exe, ci_pow_target, ci_pow_report, *options)
                event, = map(json.loads, result.stderr.splitlines())
                assert result.returncode == 1 and report_rows(ci_pow_report) == [], (mode, event)
                assert event["event"] == "unsupported_crt_ci_pow" and event["severity"] == "fatal", event
                assert (event["module"], event["symbol"], event["reason"]) == ("msvcr71.dll", "_CIpow", reason), event
                assert event["eip"] == "0xf1100370" and event["guest_return"].startswith("0x420010"), event
                if options:
                    assert set(event["x87"]) == {"fpcw", "fpsw", "fptag", "st0", "st1"}, event
                    if mode == "nonpower-base":
                        assert event["x87"] == {
                            "fpcw": "0x0000027f", "fpsw": "0x00003000", "fptag": "0x00000fff",
                            "st0": "0000000000000080ff3f", "st1": "00000000000000c0ff3f",
                        }, event
                else:
                    assert "x87" not in event, event
        print("PASS: diagnostic CRT _CIpow exact native x87 results, stack and SSE state, and typed profile guards")

        qsort_target = root / "qsort.exe"
        qsort_report = root / "qsort-stubs.hpp"
        for mode in ("ordinary", "odd-width", "empty", "singleton", "zero-width"):
            qsort_fixture(qsort_target, mode)
            result = invoke(exe, qsort_target, qsort_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(qsort_report) == [], (mode, result.stderr)
        for mode, access, address in (("read-only", "write", IMAGE_BASE + RELOC_RVA + 0x100),
                                      ("wrapped", "write", 0xFFFFFFFC),
                                      ("nx-comparator", "execute", IMAGE_BASE + IDATA_RVA + 0x140)):
            qsort_fixture(qsort_target, mode)
            result = invoke(exe, qsort_target, qsort_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(qsort_report) == [], (mode, event)
            assert event["event"] == "invalid_guest_memory" and event["access"] == access, event
            assert event["guest_address"] == f"0x{address:08x}" and event["size"] == (1 if access == "execute" else 8), event
            assert event["symbol"] == "qsort" and int(event["eax"], 16) == REGISTER_MARKER, event
        for mode, detail in (("overflow-count", "Diagnostic qsort exceeds record count or byte limit"),
                             ("overflow-size", "Diagnostic qsort exceeds record count or byte limit"),
                             ("wrong-cleanup", "Diagnostic qsort comparator did not return with cdecl stack balance")):
            qsort_fixture(qsort_target, mode)
            result = invoke(exe, qsort_target, qsort_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(qsort_report) == [], (mode, event)
            assert event["event"] == "runtime_error" and event["detail"] == detail, event
        print("PASS: diagnostic CRT qsort complete records, guest comparators with nested imports, cdecl and bounds")
        test_miles_lifecycle(exe, root)
        test_miles_digital_driver(exe, root)
        test_miles_provider(exe, root)
        test_miles_shared_voice_pool(exe, root)
        test_miles_pcm_streams(exe, root)
        test_miles_listeners(exe, root)

        for symbol in ("isdigit", "isspace"):
            ctype_target = root / f"{symbol}.exe"
            ctype_report = root / f"{symbol}-stubs.hpp"
            ctype_fixture(ctype_target, symbol)
            result = invoke(exe, ctype_target, ctype_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(ctype_report) == [], result.stderr
            for character in (-129, 256, 0x130):
                ctype_fixture(ctype_target, symbol, outside_domain=character)
                for strict in (True, False):
                    result = invoke(exe, ctype_target, ctype_report, *(("--strict-stubs",) if strict else ()))
                    events = list(map(json.loads, result.stderr.splitlines()))
                    expected = ["unsupported_ctype_argument"] if strict else ["unsupported_ctype_argument", "execution_complete"]
                    assert result.returncode == int(strict) and report_rows(ctype_report) == [], (symbol, character, events)
                    assert [event["event"] for event in events] == expected, (symbol, character, events)
                    event = events[0]
                    assert event["module"] == "msvcr71.dll" and event["symbol"] == symbol, event
                    assert event["argument"] == f"0x{character & 0xffffffff:08x}", event
                    assert event["severity"] == ("fatal" if strict else "warning"), event
                    if strict:
                        assert struct.unpack_from("<i", bytes.fromhex(event["stack"]["bytes"]), 4) == (character,), event
            print(f"PASS: diagnostic CRT {symbol} classification masks, LC_CTYPE, integer boundaries and cdecl stack")

        tolower_target = root / "tolower.exe"
        tolower_report = root / "tolower-stubs.hpp"
        tolower_fixture(tolower_target)
        result = invoke(exe, tolower_target, tolower_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(tolower_report) == [], result.stderr
        print("PASS: diagnostic CRT tolower unsigned bytes, signed inputs, EOF, LC_CTYPE and cdecl stack")

        kernel = ctypes.windll.kernel32
        locale_code_page = ctypes.create_unicode_buffer(16)
        native_cp1252 = (kernel.GetACP() == 1252 and
                         kernel.GetLocaleInfoW(kernel.GetUserDefaultLCID(), 0x1004, locale_code_page,
                                               len(locale_code_page)) and locale_code_page.value == "1252")
        case_faults = [
            ("unmapped", 0x10000, "read_string"),
            ("readonly-changed", IMAGE_BASE + IDATA_RVA + 0x150, "write"),
        ]
        if native_cp1252:
            case_faults.extend((("native-empty", IMAGE_BASE + IDATA_RVA + 0x140, "write"),
                                ("native-unchanged", IMAGE_BASE + IDATA_RVA + 0x148, "write")))
        for symbol in ("_strlwr", "_strupr"):
            case_target = root / f"{symbol}.exe"
            case_report = root / f"{symbol}-stubs.hpp"
            crt_case_fixture(case_target, symbol, "valid", native_cp1252=native_cp1252)
            result = invoke(exe, case_target, case_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(case_report) == [], (symbol, result.stderr)
            for mode, address, access in case_faults:
                crt_case_fixture(case_target, symbol, mode)
                result = invoke(exe, case_target, case_report, "--strict-stubs")
                event, = map(json.loads, result.stderr.splitlines())
                assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
                assert event["guest_address"] == f"0x{address:08x}" and event["access"] == access, event
            print(f"PASS: diagnostic CRT {symbol} in-place casing, LC_CTYPE, read-only behavior and cdecl stack")

        vsprintf_target = root / "vsprintf.exe"
        vsprintf_report = root / "vsprintf-stubs.hpp"
        for mode in ("valid", "version-path"):
            crt_format_fixture(vsprintf_target, mode)
            result = invoke(exe, vsprintf_target, vsprintf_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(vsprintf_report) == [], (mode, result.stderr)
        crt_format_fixture(vsprintf_target, "unsupported")
        for strict in (True, False):
            result = invoke(exe, vsprintf_target, vsprintf_report, *(("--strict-stubs",) if strict else ()))
            events = list(map(json.loads, result.stderr.splitlines()))
            expected = ["unsupported_crt_format"] if strict else ["unsupported_crt_format", "execution_complete"]
            assert result.returncode == int(strict) and report_rows(vsprintf_report) == [], events
            assert [event["event"] for event in events] == expected, events
            event = events[0]
            assert event["module"] == "msvcr71.dll" and event["symbol"] == "vsprintf", event
            assert event["format_address"] == f"0x{IMAGE_BASE + IDATA_RVA + 0x150:08x}", event
        for mode, address, access in (("bad-args", 0x10000, "read"), ("bad-format", 0x10004, "read_string"),
                                      ("bad-output", 0x10008, "write")):
            crt_format_fixture(vsprintf_target, mode)
            result = invoke(exe, vsprintf_target, vsprintf_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == f"0x{address:08x}" and event["access"] == access, event
        print("PASS: diagnostic CRT vsprintf decimal and hexadecimal formats, guest memory and cdecl stack")

        sprintf_target = root / "sprintf.exe"
        sprintf_report = root / "sprintf-stubs.hpp"
        for mode in ("valid", "script-type", "dotted", "version-path"):
            crt_format_fixture(sprintf_target, mode, via_argument_list=False)
            result = invoke(exe, sprintf_target, sprintf_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(sprintf_report) == [], (mode, result.stderr)
        crt_format_fixture(sprintf_target, "unsupported", via_argument_list=False)
        for options in (("--strict-stubs",), ()):
            result = invoke(exe, sprintf_target, sprintf_report, *options)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(sprintf_report) == [], event
            assert (event["event"], event["severity"], event["module"], event["symbol"]) == (
                "unsupported_crt_format", "fatal", "msvcr71.dll", "sprintf"), event
        for mode, address, access, size in (
            ("bad-args", 0x70040000, "read", 4), ("bad-format", 0x10004, "read_string", None),
            ("bad-output", 0x10008, "write", 11), ("short-output", 0x7003FFF6, "write", 11),
        ):
            crt_format_fixture(sprintf_target, mode, via_argument_list=False)
            result = invoke(exe, sprintf_target, sprintf_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == f"0x{address:08x}" and event["access"] == access, event
            if size is not None:
                assert event["size"] == size, event
        print("PASS: diagnostic CRT sprintf script ID/type, checked formatted output, variadic words and cdecl stack")

        for case in (
            (0, b"", b"-000"),
            (9, b"x%\xe9y", b"-009x%\xe9y"),
            (8, None, b"-008(null)"),
            (-1, b"x", b"--01x"),
            (-42, b".bin", b"--42.bin"),
            (-0x80000000, b"min", b"--2147483648min"),
            (0x7FFFFFFF, b"max", b"-2147483647max"),
        ):
            crt_format_fixture(sprintf_target, "valid", via_argument_list=False, zero_ansi=case)
            result = invoke(exe, sprintf_target, sprintf_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(sprintf_report) == [], (case, result.stderr)
        for mode, address, access, size in (
            ("bad-suffix", 0x1000C, "read_string", None),
            ("bad-output", 0x10008, "write", 11),
            ("short-output", 0x7003FFF6, "write", 11),
            ("truncated-suffix", 0x70040000, "read", 4),
        ):
            crt_format_fixture(sprintf_target, mode, via_argument_list=False, zero_ansi=(9, b"suffix", b"-009suffix"))
            result = invoke(exe, sprintf_target, sprintf_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == f"0x{address:08x}" and event["access"] == access, event
            if size is not None:
                assert event["size"] == size, event
        print("PASS: diagnostic CRT sprintf signed width, ANSI suffix and checked cdecl bounds")

        vsnprintf_target = root / "vsnprintf.exe"
        vsnprintf_report = root / "vsnprintf-stubs.hpp"
        for literal, capacity, expected_return, output, mode in (
            (b"ahoy", 0, -1, b"", "no-output"), (b"ahoy", 1, -1, b"a", "valid"),
            (b"ahoy", 3, -1, b"aho", "valid"), (b"ahoy", 4, 4, b"ahoy", "valid"),
            (b"ahoy", 5, 4, b"ahoy\0", "valid"), (b"ahoy", 512, 4, b"ahoy\0", "valid"),
            (b"", 0, 0, b"", "no-output"), (b"", 1, 0, b"\0", "valid"),
            (b"", 512, 0, b"\0", "valid"),
            (b"ahoy", 512, 4, b"ahoy\0", "end-with-room"), (b"ahoy", 4, 4, b"ahoy", "end-exact"),
        ):
            vsnprintf_fixture(vsnprintf_target, literal, capacity, expected_return, output, mode=mode)
            result = invoke(exe, vsnprintf_target, vsnprintf_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(vsnprintf_report) == [], (literal, capacity, mode, result.stderr)
        vsnprintf_fixture(vsnprintf_target, b"%n", 8, mode="unsupported")
        for options in (("--strict-stubs",), ()):
            result = invoke(exe, vsnprintf_target, vsnprintf_report, *options)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and report_rows(vsnprintf_report) == [], event
            assert (event["event"], event["severity"], event["module"], event["symbol"]) == (
                "unsupported_crt_format", "fatal", "msvcr71.dll", "_vsnprintf"), event
            assert event["format_address"] == f"0x{IMAGE_BASE + IDATA_RVA + 0x140:08x}", event
        for mode, address, access, size in (
            ("bad-format", 0x10004, "read_string", 1), ("bad-output", 0x10008, "write", 5),
            ("short-output", 0x7003FFFC, "write", 5),
        ):
            vsnprintf_fixture(vsnprintf_target, b"ahoy", 512, mode=mode)
            result = invoke(exe, vsnprintf_target, vsnprintf_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert (event["guest_address"], event["access"], event["size"]) == (f"0x{address:08x}", access, size), event
        print("PASS: diagnostic CRT _vsnprintf literal truncation, exact fit, bounded writes and cdecl stack")


def test_diagnostic_win32(exe):
    with tempfile.TemporaryDirectory(prefix="pirates-pe32-diagnostic-win32-") as folder:
        root = Path(folder)
        library_target = root / "dynamic-library.exe"
        library_report = root / "dynamic-library-stubs.hpp"
        dynamic_library_fixture(library_target)
        result = invoke(exe, library_target, library_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(library_report) == [], result.stderr
        events = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
        misses = [event for event in events if event["event"] == "missing_dynamic_export"]
        assert [(event["module"], event.get("symbol"), event.get("ordinal")) for event in misses] == [
            ("wtsapi32.dll", "QilinAuthoredMissingExport", None),
            ("wtsapi32.dll", None, 65535),
            ("wtsapi32.dll", "QilinAuthoredMissingExport", None),
        ], misses
        dynamic_library_fixture(library_target, mode="denied")
        result = invoke(exe, library_target, library_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(library_report) == [], result.stderr
        dynamic_library_fixture(library_target, mode="registered_exports")
        result = invoke(exe, library_target, library_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(library_report) == [], result.stderr
        events = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
        assert not any(event["event"] == "missing_dynamic_export" for event in events), events
        for mode, address in (("bad_library_pointer", "0x00000001"), ("bad_export_pointer", "0x00010000")):
            dynamic_library_fixture(library_target, mode=mode)
            result = invoke(exe, library_target, library_report, "--strict-stubs")
            events = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
            assert result.returncode == 1 and events[-1]["event"] == "invalid_guest_memory", result.stderr
            assert events[-1]["guest_address"] == address and events[-1]["access"] == "read_string", events[-1]
        print("PASS: diagnostic dynamic-library identity, reference counts, callable WTS exports, denied paths and pointer bounds")

        dynamic_library_fixture(library_target, mode="d3d9-disabled")
        result = invoke(exe, library_target, library_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(library_report) == [], result.stderr
        assert [json.loads(line) for line in result.stderr.splitlines()] == [
            {"event": "execution_complete", "guest_exit_code": 0},
        ], result.stderr
        print("PASS: diagnostic D3D9 dynamic module stays disabled by default")

        # The ordinary diagnostic retains the same stack placement and leaves the optional arena unmapped.
        arena_target = root / "graphics-arena-default.exe"
        arena_report = root / "graphics-arena-default-stubs.hpp"
        image = single_module_fixture(arena_target, ("GetLastError",))
        graphics_base = 0x71200000
        code = bytes.fromhex("64a1040000003d0000047074020f0b")  # FS:[4] remains the ordinary stack top.
        code += b"\xa1" + struct.pack("<I", graphics_base) + bytes.fromhex("31c0c3")
        write_kernel_fixture(arena_target, image, code, [])
        result = invoke(exe, arena_target, arena_report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(arena_report) == [], event
        assert event["event"] == "invalid_guest_memory" and event["access"] == "read", event
        assert int(event["guest_address"], 16) == graphics_base and event["size"] == 4, event
        print("PASS: default PE32 stack placement and unmapped opt-in D3D9 arena")

        filename_target = root / "module filename.exe"
        filename_report = root / "module-filename-stubs.hpp"
        module_filename_fixture(filename_target)
        result = invoke(exe, filename_target, filename_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(filename_report) == [], result.stderr
        for pointer in (0, 0x10000):
            module_filename_fixture(filename_target, invalid_output=pointer)
            result = invoke(exe, filename_target, filename_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == f"0x{pointer:08x}" and event["access"] == "write", event
        print("PASS: diagnostic GetModuleFileNameA path, native sizes and errors, guest output bounds and stdcall stack")

        version_target = root / "file-version.exe"
        version_report = root / "file-version-stubs.hpp"
        for mode in ("versioned", "no_version"):
            file_version_size_fixture(version_target, mode=mode)
            result = invoke(exe, version_target, version_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(version_report) == [], result.stderr
        file_version_size_fixture(version_target, mode="bad_output")
        result = invoke(exe, version_target, version_report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
        assert event["guest_address"] == "0x00010000" and event["access"] == "write", event
        print("PASS: diagnostic GetFileVersionInfoSizeA resource sizing, native errors, optional handle and guest bounds")

        for mode in ("full", "truncated", "errors", "no_version"):
            file_version_data_fixture(version_target, mode)
            result = invoke(exe, version_target, version_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(version_report) == [], (mode, result.stderr)
        file_version_data_fixture(version_target, "bad_output")
        result = invoke(exe, version_target, version_report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
        assert event["guest_address"] == "0x00010000" and event["access"] == "write", event
        print("PASS: diagnostic GetFileVersionInfoA payload, truncation, native errors and guest bounds")

        mapping_target = root / "file-mapping.exe"
        mapping_report = root / "file-mapping-stubs.hpp"
        (root / "mapping-data.bin").write_bytes(b"HEADNEXT" + bytes(0x10000 - 8) + b"TAIL-END")
        file_mapping_fixture(mapping_target, "valid")
        result = invoke(exe, mapping_target, mapping_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(mapping_report) == [], result.stderr
        for mode, access in (("readonly-write", "write"), ("unmapped-read", "read"), ("nonexecutable", "execute")):
            file_mapping_fixture(mapping_target, mode)
            result = invoke(exe, mapping_target, mapping_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["access"] == access and int(event["guest_address"], 16) % 0x10000 == 0, event
        file_mapping_fixture(mapping_target, "thunk-write")
        result = invoke(exe, mapping_target, mapping_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(mapping_report) == [], result.stderr
        event, completed = map(json.loads, result.stderr.splitlines())
        assert event["event"] == "invalid_guest_memory" and event["severity"] == "warning", event
        assert event["access"] == "write" and int(event["guest_address"], 16) % 0x10000 == 0, event
        assert completed == {"event": "execution_complete", "guest_exit_code": 0}, completed
        print("PASS: diagnostic file mapping view bytes, aligned offsets, read-only permissions and lifetime")

        for mode in ("root", "malformed", "truncated"):
            file_version_query_fixture(version_target, mode)
            result = invoke(exe, version_target, version_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(version_report) == [], (mode, result.stderr)
        file_version_query_fixture(version_target, "unsupported")
        result = invoke(exe, version_target, version_report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and event["event"] == "unsupported_version_query", event
        assert event["module"] == "version.dll" and event["symbol"] == "VerQueryValueA", event
        result = invoke(exe, version_target, version_report)
        assert result.returncode == 0 and report_rows(version_report) == [], result.stderr
        events = list(map(json.loads, result.stderr.splitlines()))
        assert [event["event"] for event in events] == ["unsupported_version_query", "execution_complete"], events
        for mode in ("block", "path", "pointer", "length"):
            file_version_query_fixture(version_target, mode)
            result = invoke(exe, version_target, version_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["guest_address"] == "0x00010000", event
        print("PASS: diagnostic VerQueryValueA root aliases, value extents, unsupported paths and guest bounds")

        file_version_query_fixture(version_target, "translation")
        result = invoke(exe, version_target, version_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(version_report) == [], result.stderr
        print("PASS: diagnostic VerQueryValueA translation aliases, language and code-page pairs and LastError")

        for mode in ("file-version", "file-version-alternate"):
            file_version_query_fixture(version_target, mode)
            result = invoke(exe, version_target, version_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(version_report) == [], (mode, result.stderr)
        print("PASS: diagnostic VerQueryValueA FileVersion ANSI conversion, language tables and exact output extent")

        icon_target = root / "load-icon.exe"
        icon_report = root / "load-icon-stubs.hpp"
        for mode in ("valid", "broken_group"):
            icon_resource_fixture(icon_target, mode=mode)
            result = invoke(exe, icon_target, icon_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(icon_report) == [], result.stderr
        for split_offset in (0x80, 0xFA, 0x148):  # Split the directory, first group, or bitmap, respectively.
            icon_resource_fixture(icon_target, split_offset=split_offset)
            result = invoke(exe, icon_target, icon_report, "--strict-stubs")
            assert result.returncode == 0 and report_rows(icon_report) == [], result.stderr
        icon_resource_fixture(icon_target, mode="bad_pointer")
        result = invoke(exe, icon_target, icon_report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
        assert event["guest_address"] == "0x00010000" and event["access"] == "read_string", event
        print("PASS: diagnostic LoadIconA named and ordinal identity, split resources, malformed group and invalid pointer")

        locale_target = root / "crt-locale.exe"
        locale_report = root / "locale-stubs.hpp"
        locale_fixture(locale_target)
        result = invoke(exe, locale_target, locale_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(locale_report) == [], result.stderr
        print("PASS: diagnostic CRT locale defaults, mixed categories, invalid requests and cdecl return")

        tls_target = root / "tls-dynamic.exe"
        tls_report = root / "tls-dynamic-stubs.hpp"
        dynamic_tls_fixture(tls_target)
        result = invoke(exe, tls_target, tls_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(tls_report) == [], result.stderr
        print("PASS: PE32 dynamic TLS import binding, slot reuse, values, LastError and stdcall return")

        string_target = root / "crt-string.exe"
        string_report = root / "string-stubs.hpp"
        legacy_string_fixture(string_target)
        result = invoke(exe, string_target, string_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(string_report) == [], result.stderr
        legacy_string_fixture(string_target, invalid=True)
        result = invoke(exe, string_target, string_report, "--strict-stubs")
        assert result.returncode == 1 and "invalid_guest_memory" in result.stderr, result.stderr
        print("PASS: legacy x86 thiscall string construction, exact write footprint and invalid object rejection")
        test_legacy_string_destructor(exe, root)
        test_legacy_string_cstr(exe, root)
        test_legacy_string_copy(exe, root)

        delete_target = root / "crt-delete.exe"
        delete_report = root / "delete-stubs.hpp"
        legacy_delete_fixture(delete_target)
        result = invoke(exe, delete_target, delete_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(delete_report) == [], result.stderr
        for kind, symbol in (("scalar", "??3@YAXPAX@Z"), ("array", "??_V@YAXPAX@Z")):
            legacy_delete_fixture(delete_target, invalid=kind)
            result = invoke(exe, delete_target, delete_report, "--strict-stubs")
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 1 and event["event"] == "invalid_guest_memory", event
            assert event["symbol"] == symbol and event["guest_address"] == "0x00000001", event
            assert event["access"] == "write" and "invalid allocation pointer" in event["detail"], event
        print("PASS: legacy x86 scalar and array delete null, guarded release, LastError and cdecl stack")

        data_target = root / "legacy CRT data.exe"
        data_report = root / "crt-data-stubs.hpp"
        legacy_crt_data_fixture(data_target)
        result = invoke(exe, data_target, data_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(data_report) == [], result.stderr
        legacy_crt_data_fixture(data_target, execute=True)
        result = invoke(exe, data_target, data_report, "--strict-stubs")
        fault = json.loads(result.stderr)
        assert result.returncode == 1 and fault["event"] == "invalid_guest_memory", result.stderr
        assert fault["access"] == "execute" and fault["guest_address"] == "0xf1400000", result.stderr
        print("PASS: legacy CRT command-line export resolves to writable, non-executable guest data")

        null_target = root / "null-function.exe"
        null_report = root / "null-function-stubs.hpp"
        null_function_fixture(null_target)
        result = invoke(exe, null_target, null_report, "--strict-stubs")
        event, = map(json.loads, result.stderr.splitlines())
        assert result.returncode == 1 and report_rows(null_report) == [], result.stderr
        assert event["event"] == "invalid_guest_memory" and event["severity"] == "fatal", event
        assert event["source"] == "guest" and event["access"] == "execute", event
        assert event["guest_address"] == "0x00000000" and event["eip"] == "0x00000000", event
        call_pc = f"0x{IMAGE_BASE + TEXT_RVA + 4:08x}"
        assert event["size"] == 1 and event["detail"].endswith(f"from guest PC {call_pc}"), event
        print("PASS: diagnostic indirect null function call reports a guest execute fault")

        mb_target = root / "crt-mb-lead.exe"
        mb_report = root / "mb-lead-stubs.hpp"
        legacy_mb_lead_fixture(mb_target)
        result = invoke(exe, mb_target, mb_report, "--strict-stubs")
        assert result.returncode == 1, result.stderr
        assert report_rows(mb_report) == [("msvcr71.dll", "_setmbcp", 1)], result.stderr
        print("PASS: legacy CRT default multibyte classification, locale independence and cdecl stack")

        startup_target = root / "startup-info.exe"
        startup_report = root / "startup-info-stubs.hpp"
        startup_info_fixture(startup_target)
        result = invoke(exe, startup_target, startup_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(startup_report) == [], result.stderr
        startup_info_fixture(startup_target, invalid=True)
        result = invoke(exe, startup_target, startup_report, "--strict-stubs")
        assert result.returncode == 1 and "invalid_guest_memory" in result.stderr, result.stderr
        print("PASS: default x86 STARTUPINFOA bytes, stdcall cleanup, canaries and invalid buffer")

        file_time_target = root / "invalid-file-time.exe"
        file_time_report = root / "file-time-stubs.hpp"
        invalid_file_time_fixture(file_time_target)
        result = invoke(exe, file_time_target, file_time_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(file_time_report) == [], result.stderr
        print("PASS: GetFileTime binding, invalid handle error and x86 stdcall cleanup")

        reopen_target = root / "reopen-main.exe"
        reopen_report = root / "reopen-main-stubs.hpp"
        reopen_main_image_fixture(reopen_target)
        result = invoke(exe, reopen_target, reopen_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(reopen_report) == [], result.stderr
        isolated_data = root / "isolated-data"
        isolated_data.mkdir()
        reopen_main_image_fixture(reopen_target, outside_root=True)
        result = invoke(exe, reopen_target, reopen_report, "--strict-stubs", "--data-dir", isolated_data)
        assert result.returncode == 0 and report_rows(reopen_report) == [], result.stderr
        print("PASS: diagnostic reopens the absolute launch image inside the data root and denies outside access")

        keys_target = root / "headless-key-state.exe"
        keys_report = root / "headless-key-state-stubs.hpp"
        headless_key_state_fixture(keys_target)
        result = invoke(exe, keys_target, keys_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(keys_report) == [], result.stderr
        print("PASS: deterministic headless GetKeyState for toggle and ordinary keys")
        test_headless_send_input(exe, root)
        test_input_enumeration(exe, root)
        test_mouse_object_enumeration(exe, root)

        command_target = root / "x86 command line.exe"
        command_report = root / "command-line-stubs.hpp"
        for arguments in ((), ("space here", 'quote"inside', "", "path with trailing" + "\\")):
            command_line_fixture(command_target, arguments)
            explicit = [argument for value in arguments for argument in ("--guest-arg", value)]
            result = invoke(exe, command_target, command_report, "--strict-stubs", *explicit)
            assert result.returncode == 0 and report_rows(command_report) == [], result.stderr
        print("PASS: guest command-line quoting, stable storage and x86 stdcall return")

        malloc_target = root / "crt-malloc.exe"
        malloc_report = root / "malloc-stubs.hpp"
        crt_heap_fixture(malloc_target)
        result = invoke(exe, malloc_target, malloc_report, "--strict-stubs")
        assert result.returncode == 0 and report_rows(malloc_report) == [], result.stderr
        crt_heap_fixture(malloc_target, arena_mib=8)
        result = invoke(exe, malloc_target, malloc_report, "--strict-stubs", "--crt-heap-mib", "8")
        assert result.returncode == 0 and report_rows(malloc_report) == [], result.stderr
        for invalid in ("-1", "0", "3", "65", "8.5"):
            result = invoke(exe, malloc_target, malloc_report, "--crt-heap-mib", invalid)
            event, = map(json.loads, result.stderr.splitlines())
            assert result.returncode == 2 and event["event"] == "diagnostic_error", result.stderr
            assert "CRT heap size" in event["detail"], result.stderr
        print("PASS: diagnostic opt-in CRT heap capacity, fixed Win32 heap and checked option bounds")
        for case, detail in (("foreign", "invalid allocation pointer"), ("double", "invalid allocation pointer"),
                             ("guard", "corrupted allocation guard")):
            crt_heap_fixture(malloc_target, failure=case)
            result = invoke(exe, malloc_target, malloc_report, "--strict-stubs")
            assert result.returncode == 1 and report_rows(malloc_report) == [], result.stderr
            events = [json.loads(line) for line in result.stderr.splitlines() if line.startswith("{")]
            assert len(events) == 1 and events[0]["event"] == "invalid_guest_memory", events
            assert events[0]["symbol"] == "free" and detail in events[0]["detail"], events
        print("PASS: diagnostic CRT allocation, zero size, exhaustion, separate heaps, cdecl and guarded free")





def main():
    suites = {
        "startup": test_diagnostic_startup,
        "crt": test_diagnostic_crt,
        "win32": test_diagnostic_win32,
    }
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("diagnostic", type=Path)
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--suite", choices=suites)
    selection.add_argument("--vulkan-d3d9", action="store_true")
    selection.add_argument("--vulkan-d3d9-base", action="store_true")
    selection.add_argument("--vulkan-d3d9-state", action="store_true")
    selection.add_argument("--vulkan-d3d9-headless-fullscreen", action="store_true")
    options = parser.parse_args()
    exe = options.diagnostic.resolve()
    if options.vulkan_d3d9:
        return test_vulkan_d3d9_base(exe) or test_vulkan_d3d9_state(exe)
    if options.vulkan_d3d9_base:
        return test_vulkan_d3d9_base(exe)
    if options.vulkan_d3d9_state:
        return test_vulkan_d3d9_state(exe)
    if options.vulkan_d3d9_headless_fullscreen:
        return test_vulkan_d3d9_headless_fullscreen(exe)
    selected_suites = (suites[options.suite],) if options.suite else suites.values()
    for run in selected_suites:
        run(exe)


if __name__ == "__main__":
    sys.exit(main())
