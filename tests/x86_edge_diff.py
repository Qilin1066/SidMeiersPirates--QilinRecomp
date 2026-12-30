"""Build identical x86 and lifted C++23 edge fixtures and report changed state fields."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from fnmatch import fnmatchcase
import json
from pathlib import Path
import struct
import subprocess
import sys

from pe32_cfg_test import SHARED_TAIL_FIRST, SHARED_TAIL_SECOND, shared_tail_code


IMAGE_BASE = 0x42000000
TEXT_RVA = 0x1000
CF, PF, AF, ZF, SF, OF = (0x001, 0x004, 0x010, 0x040, 0x080, 0x800)
ARITHMETIC = CF | PF | AF | ZF | SF | OF
FLAG_FIELDS = (("CF", CF), ("PF", PF), ("AF", AF), ("ZF", ZF), ("SF", SF), ("OF", OF))
X87_STACK_STATUS = 0x3AFF  # TOP, C1 and exception status
X87_COMPARE_STATUS = X87_STACK_STATUS | 0x4500  # Also C0, C2 and C3.
SCRATCH = bytes(range(0xA0, 0xC0))


@dataclass(frozen=True)
class Case:
    name: str
    code: bytes
    registers: tuple[int, int, int, int] = (0xA5AA1234, 0, 0x76543210, 0x11223344)
    flags: int = ARITHMETIC | 2
    flags_mask: int = ARITHMETIC
    status_mask: int = X87_COMPARE_STATUS
    data: bytes = SCRATCH
    expected: tuple[tuple[str, str], ...] = ()


def with_data(*fields):
    data = bytearray(SCRATCH)
    for offset, encoding, value in fields:
        struct.pack_into(encoding, data, offset, value)
    return bytes(data)


def x87_cases():
    fld32, fld64 = b"\xd9\x06", b"\xdd\x46\x08"  # [ESI] and [ESI+8]
    fld1, fldz, pop = b"\xd9\xe8", b"\xd9\xee", b"\xdd\xd8"
    status = b"\xdf\xe0\xdd\x7e\x18\xc3"  # FNSTSW AX / FNSTSW [ESI+24] / RET
    yield Case("x87/wait/ready", fld1 + b"\x9b" + status, status_mask=X87_STACK_STATUS)

    for pushes in range(10):
        code = (fld1 + fldz) * (pushes // 2) + fld1 * (pushes % 2)
        yield Case(f"x87/push/{pushes}", code + status, status_mask=X87_STACK_STATUS)
    for pops in (1, 2, 7, 8, 9):
        yield Case(f"x87/pop/{pops}", (fld1 + fldz) * 4 + pop * pops + status,
                   status_mask=X87_STACK_STATUS)
    yield Case("x87/wrap-reuse", (fld1 + fldz) * 4 + pop * 3 + fld64 + fld1 + fldz + status,
               status_mask=X87_STACK_STATUS, data=with_data((8, "<d", -2.25)))
    yield Case("x87/register-copy", fld32 + fld64 + b"\xd9\xc1\xdd\xda" + status,
               status_mask=X87_STACK_STATUS, data=with_data((0, "<f", -3.5), (8, "<d", 2.25)))
    yield Case("x87/load-empty-register", b"\xd9\xc0" + status, status_mask=X87_STACK_STATUS)
    for label, bits32, bits64 in (("subnormal", 0x00000001, 0x0000000000000001),
                                  ("signaling-nan", 0x7F800123, 0x7FF0000000000123)):
        data = with_data((0, "<I", bits32), (8, "<Q", bits64))
        yield Case(f"x87/load-m32/{label}", fld32 + status, status_mask=X87_STACK_STATUS, data=data)
        yield Case(f"x87/load-m64/{label}", fld64 + status, status_mask=X87_STACK_STATUS, data=data)

    pairs = (("less", -2.0, 1.0), ("equal", 1.5, 1.5), ("greater", 3.5, -1.0),
             ("signed-zero", -0.0, 0.0), ("infinity", float("inf"), 5.0),
             ("unordered", float("nan"), 1.0))
    for label, left, right in pairs:
        data = with_data((0, "<f", left), (8, "<d", right))
        yield Case(f"x87/fcomp/st1/{label}", fld64 + fld32 + b"\xd8\xd9" + status, data=data)
        yield Case(f"x87/fcomp/m64/{label}", fld32 + b"\xdc\x5e\x08" + status, data=data)
        data = with_data((0, "<f", right), (8, "<d", left))
        yield Case(f"x87/fcomp/m32/{label}", fld64 + b"\xd8\x1e" + status, data=data)
    yield Case("x87/fcomp/empty", b"\xd8\xd9" + status)

    rounding = ("nearest-even", "down", "up", "truncate")
    for mode, label in enumerate(rounding):
        for value in (0.25, -0.25, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5, 3.75, -3.75, -0.0, 2.0**53):
            data = with_data((8, "<d", value), (16, "<H", 0x037F | (mode << 10)))
            code = b"\xd9\x6e\x10" + fld64 + b"\xd9\xfc" + status  # FLDCW / FLD / FRNDINT
            yield Case(f"x87/round/{label}/{value.hex()}", code, status_mask=X87_STACK_STATUS, data=data)

    load_control = b"\xd9\x6e\x10"  # FLDCW [ESI+16].
    pending_status_mask = X87_STACK_STATUS | 0x8000
    # Processor manuals differ on comparison condition codes when an unmasked FCOMP faults.
    # Retain the pending exception and stack flags in the snapshots from AX and memory.
    compare_status = (b"\xdf\xe0\x66\x25" + struct.pack("<H", pending_status_mask)
                      + b"\x66\x89\x46\x18\xc3")
    # FNSTSW observes a pending exception without delivering it. Record the native destination,
    # tags, and status before any subsequent waiting instruction could raise the fault.
    for name, mask, setup, instruction, operands in (
        ("empty-store", 1, b"", pop, ()),
        ("empty-compare", 1, b"", b"\xd8\xd9", ()),
        ("stack-overflow", 1, fld1 * 8, fld1, ()),
        ("signaling-nan-load", 1, b"", fld32, ((0, "<I", 0x7F800123),)),
        ("quiet-nan-compare", 1, fld1 * 2 + b"\xd8\xd9", b"\xdc\x5e\x08", ((8, "<Q", 0x7FF8000000000001),)),
        ("denormal-load", 2, b"", fld64, ((8, "<Q", 1),)),
        ("denormal-compare", 2, fldz, b"\xdc\x5e\x08", ((8, "<Q", 1),)),
        ("rounded-inexact", 0x20, fld64, b"\xd9\xfc", ((8, "<d", 1.75),)),
    ):
        data = with_data((16, "<H", 0x037F & ~mask), *operands)
        compare = name.endswith("-compare")
        snapshot = compare_status if compare else status
        yield Case(f"x87/deferred/{name}", setup + load_control + instruction + snapshot,
                   flags_mask=ARITHMETIC & ~AF if compare else ARITHMETIC, status_mask=pending_status_mask, data=data)


def extended_x87_cases():
    fld80 = b"\xdb\x2e"  # FLD TBYTE [ESI].
    load_control, round_integer = b"\xd9\x6e\x10", b"\xd9\xfc"
    status = b"\xdf\xe0\xdd\x7e\x18\xc3"
    integer, quiet = 1 << 63, 1 << 62
    encodings = (
        ("positive-zero", 0, 0),
        ("negative-zero", 0, 0x8000),
        ("below-half", 2**64 - 1, 0x3FFD),
        ("above-half", integer | 1, 0x3FFE),
        ("negative-above-half", integer | 1, 0xBFFE),
        ("wide-integer", integer | 1, 0x403E),
        ("positive-subnormal", 1, 0),
        ("negative-subnormal", integer - 1, 0x8000),
        ("pseudo-denormal", integer | 7, 0),
        ("negative-pseudo-denormal", integer | 9, 0x8000),
        ("unnormal", quiet, 0x3FFF),
        ("pseudo-infinity", 0, 0x7FFF),
        ("pseudo-nan", quiet | 3, 0x7FFF),
        ("negative-infinity", integer, 0xFFFF),
        ("quiet-nan", integer | quiet | 5, 0xFFFF),
        ("signaling-nan", integer | 9, 0x7FFF),
    )
    modes = ("nearest-even", "down", "up", "truncate")
    for label, significand, exponent in encodings:
        source = ((0, "<Q", significand), (8, "<H", exponent))
        yield Case(f"x87/extended/load/{label}", fld80 + status, status_mask=X87_STACK_STATUS,
                   data=with_data(*source))
        for mode, rounding in enumerate(modes):
            control = (16, "<H", 0x037F | (mode << 10))
            yield Case(f"x87/extended/round/{rounding}/{label}", load_control + fld80 + round_integer + status,
                       status_mask=X87_STACK_STATUS, data=with_data(*source, control))

    # FRNDINT uses the full extended value even when PC selects a narrower arithmetic precision.
    for precision, control_bits in ((24, 0x0000), (53, 0x0200), (64, 0x0300)):
        for mode, rounding in enumerate(modes):
            data = with_data((0, "<Q", integer | 1), (8, "<H", 0x3FFE),
                             (16, "<H", 0x007F | control_bits | (mode << 10)))
            yield Case(f"x87/extended/precision/{precision}/{rounding}", load_control + fld80 + round_integer + status,
                       status_mask=X87_STACK_STATUS, data=data)

    load_rhs = b"\xdb\x6e\x0c"  # FLD TBYTE [ESI+12].
    for label, left, left_exponent, right, right_exponent in (
        ("pseudo-denormal-equal", integer | 7, 0, integer | 7, 1),
        ("negative-pseudo-denormal-equal", integer | 9, 0x8000, integer | 9, 0x8001),
        ("subnormal-less", integer - 1, 0, integer, 1),
        ("pseudo-denormal-greater", integer | 7, 0, integer, 1),
    ):
        data = with_data((0, "<Q", left), (8, "<H", left_exponent),
                         (12, "<Q", right), (20, "<H", right_exponent))
        yield Case(f"x87/extended/compare/{label}", load_rhs + fld80 + b"\xd8\xd9" + status, data=data)

    for label, significand, exponent, mask in (
        ("invalid", integer | 9, 0x7FFF, 1),
        ("denormal", 1, 0, 2),
        ("pseudo-denormal", integer | 7, 0, 2),
    ):
        data = with_data((0, "<Q", significand), (8, "<H", exponent), (16, "<H", 0x037F & ~mask))
        yield Case(f"x87/extended/deferred/{label}", load_control + fld80 + round_integer + status,
                   status_mask=X87_STACK_STATUS | 0x8000, data=data)


def x87_add_cases():
    integer, quiet = 1 << 63, 1 << 62
    infinity = (integer, 0x7FFF)
    maximum = (2**64 - 1, 0x7FFE)
    one, minus_one = (integer, 0x3FFF), (integer, 0xBFFF)
    zero, minus_zero = (0, 0), (0, 0x8000)
    minimum, minus_minimum = (integer, 1), (integer, 0x8001)
    modes = ("nearest-even", "down", "up", "truncate")
    status_mask = X87_STACK_STATUS | 0x8000
    status = b"\xdf\xe0\x66\x25" + struct.pack("<H", status_mask) + b"\x66\x89\x46\x1c\xc3"
    fld_operands = b"\xdb\x6e\x0c\xdb\x2e"  # FLD TBYTE [ESI+12] / FLD TBYTE [ESI].
    default = b"\xd9\x6e\x16" + fld_operands + b"\xd8\xc1" + status

    def inputs(left, right, control):
        return with_data((0, "<Q", left[0]), (8, "<H", left[1]),
                         (12, "<Q", right[0]), (20, "<H", right[1]), (22, "<H", control))

    for precision, control_bits in ((24, 0x0000), (53, 0x0200), (64, 0x0300)):
        halfway = 0x3FFF - precision
        for mode, rounding in enumerate(modes):
            for label, left, right in (
                ("below-half", one, (2**64 - 1, halfway - 1)),
                ("at-half-even", one, (integer, halfway)),
                ("at-half-odd", (integer | (1 << (64 - precision)), 0x3FFF), (integer, halfway)),
                ("above-half", one, (integer | 1, halfway)),
                ("subtract-tiny", one, (integer, halfway | 0x8000)),
                ("negative-add", minus_one, (integer | 1, halfway | 0x8000)),
                ("carry", (2**64 - 1, 0x3FFF), (integer, 0x3FC0)),
                ("sticky", one, minimum),
                ("cancellation", one, minus_one),
                ("negative-zero", minus_zero, minus_zero),
                ("zero-plus-extended", zero, (integer | 1, 0x3FFF)),
                ("crossing-tiny-exact", (integer | 1, 1), minus_minimum),
                ("crossing-tiny-inexact", (integer | 0x123456789, 1), minus_minimum),
                ("overflow", maximum, maximum),
                ("negative-overflow", (maximum[0], 0xFFFE), (maximum[0], 0xFFFE)),
            ):
                data = inputs(left, right, 0x007F | control_bits | (mode << 10))
                yield Case(f"x87/add/{precision}/{rounding}/{label}", default,
                           flags_mask=ARITHMETIC & ~AF, status_mask=status_mask, data=data)

    for label, left, right, mask in (
        ("infinity", one, infinity, 0),
        ("opposite-infinities", infinity, (integer, 0xFFFF), 0),
        ("qnan", one, (integer | quiet | 9, 0x7FFF), 0),
        ("snan", (integer | 1, 0x7FFF), one, 0),
        ("nan-priority", (integer | quiet | 1, 0xFFFF), (integer | 9, 0x7FFF), 0),
        ("unsupported", (quiet, 0x3FFF), one, 0),
        ("exact-subnormal", (1, 0), (1, 0), 0),
        ("pseudo-denormal", (integer | 1, 0), minimum, 0),
        ("deferred-invalid", infinity, (integer, 0xFFFF), 1),
        ("deferred-denormal", (1, 0), one, 2),
        ("deferred-overflow", maximum, maximum, 8),
        ("deferred-underflow", (integer | 1, 1), minus_minimum, 0x10),
        ("deferred-inexact", one, (integer, 0x3FBF), 0x20),
    ):
        yield Case(f"x87/add/exception/{label}", default, flags_mask=ARITHMETIC & ~AF,
                   status_mask=status_mask, data=inputs(left, right, 0x037F & ~mask))

    yield Case("x87/add/reverse-destination", fld_operands + b"\xdc\xc1" + status,
               flags_mask=ARITHMETIC & ~AF, status_mask=status_mask, data=inputs(one, one, 0x037F))
    yield Case("x87/add/empty-source", b"\xd9\xe8\xd8\xc1" + status,
               flags_mask=ARITHMETIC & ~AF, status_mask=status_mask)


def condition_cases():
    names = ("o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g")
    for index, name in enumerate(names):
        for combo in range(32):
            flags = 2 | AF | sum(bit for position, bit in enumerate((CF, PF, ZF, SF, OF)) if combo & (1 << position))
            code = bytes((0x0F, 0x40 + index, 0xC2, 0x0F, 0x90 + index, 0xC3, 0xC3))  # CMOV EAX,EDX / SET BL
            yield Case(f"cc/{name}/flags-{combo:02d}", code, flags=flags)
        code = bytes((0x66, 0x0F, 0x40 + index, 0x46, 0x02, 0x0F, 0x90 + index, 0x46, 0x07, 0xC3))
        for flags in (2, 2 | ARITHMETIC):
            yield Case(f"cc/{name}/memory-{flags:04x}", code, flags=flags)


def shift_cases():
    ops = (("rol", 0), ("ror", 1), ("rcl", 2), ("rcr", 3), ("shl", 4), ("shr", 5), ("sar", 7))
    for width, prefix, opcode in ((8, b"", 0xD2), (16, b"\x66", 0xD3), (32, b"", 0xD3)):
        counts = sorted({0, 1, 2, width - 1, width, width + 1, width + 2, 31, 32, 33, 63, 255})
        for name, extension in ops:
            for count in counts:
                masked = count & 31
                if masked == 0:
                    flags_mask = ARITHMETIC
                elif extension < 4:
                    # Even a full carry-ring rotation has undefined OF when its masked count exceeds one.
                    flags_mask = ARITHMETIC & ~OF
                    if masked == 1:
                        flags_mask |= OF
                else:
                    flags_mask = PF | ZF | SF
                    if masked < width:
                        flags_mask |= CF
                    if masked == 1:
                        flags_mask |= OF
                for sample, (value, flags) in enumerate(((0x80018081, 2), (0x7FFF7FFE, 2 | ARITHMETIC),
                                                         (0x80008080, 2 | CF), (0x00000000, 2 | OF))):
                    code = prefix + bytes((opcode, 0xC0 | (extension << 3), 0xC3))
                    yield Case(f"shift/{name}/{width}/{count}/input-{sample}", code,
                               registers=(value, 0xABCDEF00 | count, 0x76543210, 0x11223344),
                               flags=flags, flags_mask=flags_mask)


def tail_transfer_cases():
    shared = shared_tail_code()
    yield Case("tail/shared-block", shared, flags_mask=ARITHMETIC & ~AF)
    known = bytearray(shared)
    # Retarget the first JMP to the second function, which is also a direct CALL target.
    known[SHARED_TAIL_FIRST - TEXT_RVA + 1] = SHARED_TAIL_SECOND - SHARED_TAIL_FIRST - 2
    yield Case("tail/known-function", bytes(known), flags_mask=ARITHMETIC & ~AF)


def nested_cdecl_code(varargs):
    left, right = 0xFEDCBA98, 0x11223344
    incoming_ecx, incoming_edx = 0x13579BDF, 0x2468ACE0
    code = bytearray()

    def call():
        offset = len(code)
        code.extend(b"\xe8\x00\x00\x00\x00")
        return offset

    def resolve(site, target):
        struct.pack_into("<i", code, site + 1, target - site - 5)

    def push(value):
        code.extend(b"\x68" + struct.pack("<I", value))

    code.extend(b"\x53\x57\x89\xe3")  # push ebx / push edi / mov ebx,esp (caller baseline).
    code.extend(b"\xb9" + struct.pack("<I", incoming_ecx) + b"\xba" + struct.pack("<I", incoming_edx))
    push(right)
    push(left)
    fixed_call = call()
    code.extend(b"\x89\xe7\x29\xdf\x89\x7e\x18")  # Scratch[24] = ESP - EBX after the CALL returns.
    code.extend(b"\x83\xc4\x08")  # The caller discards the two fixed argument words.
    code.extend(b"\x89\xe7\x29\xdf\x89\x7e\x1c\x5f\x5b\xc3")  # Scratch[28], then restore EDI/EBX and return.

    fixed = len(code)
    resolve(fixed_call, fixed)
    code.extend(b"\x89\xe0\x29\xd8\x89\x06")  # Scratch[0] = fixed entry ESP - EBX.
    code.extend(b"\x89\x4e\x04\x89\x56\x08")  # Scratch[4,8] = incoming ECX, EDX.
    code.extend(b"\x8b\x44\x24\x04\x2b\x44\x24\x08\x50")  # Preserve fixed arg0 - arg1 across the nested call.
    for value in reversed(varargs):
        push(value)
    push(len(varargs))
    variadic_call = call()
    code.extend(b"\x89\xe1\x29\xd9\x89\x4e\x10")  # Scratch[16] = nested post-CALL ESP - EBX.
    code.extend(b"\x81\xc4" + struct.pack("<I", 4 * (len(varargs) + 1)))  # Discard count and variadic words.
    code.extend(b"\x5a\x01\xd0")  # Add the fixed result to the variadic digest.
    code.extend(b"\x89\xe2\x29\xda\x89\x56\x14\xc3")  # Scratch[20] = fixed pre-RET ESP - EBX.

    variadic = len(code)
    resolve(variadic_call, variadic)
    code.extend(b"\x89\xe0\x29\xd8\x89\x46\x0c")  # Scratch[12] = variadic entry ESP - EBX.
    code.extend(b"\x8b\x4c\x24\x04\x8d\x54\x24\x08\x31\xc0")  # Load count, address the first extra, clear EAX.
    loop = b"\x01\xc0\x03\x02\x83\xc2\x04\x49"  # EAX = EAX * 2 + [EDX], advance EDX, decrement ECX.
    code.extend(b"\x85\xc9\x74" + bytes([len(loop) + 2]) + loop)
    code.extend(b"\x75" + (-len(loop) - 2).to_bytes(1, "little", signed=True) + b"\xc3")

    words = (-12, incoming_ecx, incoming_edx, -24 - 4 * len(varargs), -20 - 4 * len(varargs), -12, -8, 0)
    digest = 0
    for value in varargs:
        digest = digest * 2 + value
    result = (left - right + digest) & 0xFFFFFFFF
    return bytes(code), fixed, variadic, tuple(word & 0xFFFFFFFF for word in words), result


def abi_snapshot(words, eax, ecx, edx):
    return (
        ("EAX", f"0x{eax:08x}"),
        ("ECX", f"0x{ecx:08x}"),
        ("EDX", f"0x{edx:08x}"),
        ("ESP_delta", "0x00000000"),
        *((f"memory[0x{index:02x}]", f"0x{value:02x}") for index, value in enumerate(struct.pack("<8I", *words))),
    )


def nested_cdecl_cases():
    for varargs in ((), (0x89ABCDEF,), (0x80000000, 0xFFFFFFFF, 0x25)):
        code, _, _, words, result = nested_cdecl_code(varargs)
        yield Case(f"abi/nested-cdecl/{len(varargs)}-extras", code,
                   expected=abi_snapshot(words, result, words[4], words[5]))


def callee_cleanup_cases():
    stack_first, stack_second = 0x54547676, 0x22223333
    incoming_ecx, incoming_edx = 0x13579BDF, 0x2468ACE0
    this_offset, this_value = 28, 0xCAFEBABE
    for convention in ("stdcall", "fastcall", "thiscall"):
        caller = bytearray(b"\x53\x89\xe3")  # push ebx / mov ebx,esp
        if convention == "thiscall":
            caller.extend(b"\x8d\x4e" + bytes([this_offset]))  # ECX points to the scratch object.
        else:
            caller.extend(b"\xb9" + struct.pack("<I", incoming_ecx))
        caller.extend(b"\xba" + struct.pack("<I", incoming_edx))
        caller.extend(b"\x68" + struct.pack("<I", stack_second) + b"\x68" + struct.pack("<I", stack_first))
        after_call = b"\x89\xe2\x29\xda\x89\x56\x18\x5b\xc3"  # Record ESP - EBX, restore EBX, return.
        caller.extend(b"\xe8" + struct.pack("<i", len(after_call)) + after_call)

        callee = bytearray(b"\x89\xe0\x29\xd8\x89\x06\x89\xc8")  # Scratch[0] = callee ESP - EBX, then copy ECX.
        if convention == "thiscall":
            callee.extend(b"\x29\xf0")  # Normalize the native and guest object addresses relative to scratch.
        callee.extend(b"\x89\x46\x04\x89\x56\x08")  # Scratch[4,8] = incoming ECX, EDX.
        callee.extend(b"\x8b\x44\x24\x04\x8b\x54\x24\x08\x89\x46\x0c\x89\x56\x10\x29\xd0")
        result = stack_first - stack_second
        ecx = incoming_ecx
        if convention == "fastcall":
            callee.extend(b"\x01\xc8\x2b\x46\x08")  # Mix both register arguments with both stack arguments.
            result += incoming_ecx - incoming_edx
        if convention == "thiscall":
            callee.extend(b"\x03\x01\x29\xf1")  # Add this->value and normalize ECX for the snapshot.
            result += this_value
            ecx = this_offset
        callee.extend(b"\x89\x46\x14\xc2\x08\x00")  # Record result, discard two stack words on RET.
        callee.append(0xC3)  # The native fixture wrapper requires the buffer to end in a plain RET.
        result &= 0xFFFFFFFF
        words = (0xFFFFFFF4, ecx, incoming_edx, stack_first, stack_second, result, 0, this_value)
        yield Case(f"abi/callee-cleanup/{convention}", bytes(caller + callee), data=with_data((28, "<I", this_value)),
                   expected=abi_snapshot(words, result, ecx, 0))


def aligned(value, alignment):
    return (value + alignment - 1) & -alignment


def write_fixture(cases, directory):
    # The discovery entry calls every unique test body. Both runners enter each body directly.
    programs = dict.fromkeys(case.code for case in cases)
    calls_size = 5 * len(programs) + 1
    bodies = bytearray()
    calls = bytearray()
    for code in programs:
        rva = TEXT_RVA + calls_size + len(bodies)
        programs[code] = rva
        calls.extend(b"\xe8" + struct.pack("<i", rva - TEXT_RVA - len(calls) - 5))
        bodies.extend(code)
    text = calls + b"\xc3" + bodies
    raw = 0x200
    raw_size = aligned(len(text), raw)
    image = bytearray(raw + raw_size)
    nt = 0x80
    optional = nt + 24
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 1, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<IIIIII", image, optional + 16, TEXT_RVA, TEXT_RVA, 0, IMAGE_BASE, 0x1000, raw)
    struct.pack_into("<II", image, optional + 56, aligned(TEXT_RVA + len(text), 0x1000), raw)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    struct.pack_into("<8sIIIIIIHHI", image, optional + 224,
                     b".text", len(text), TEXT_RVA, raw_size, raw, 0, 0, 0, 0, 0x60000020)
    image[raw:raw + len(text)] = text
    fixture = directory / "edge-fixture.exe"
    fixture.write_bytes(image)

    def integers(values):
        return ", ".join(f"0x{value:x}" for value in values)

    with (directory / "edge_cases.hpp").open("w", encoding="utf-8") as header:
        header.write("""#pragma once
#include <array>
#include <cstdint>
#include <span>
struct EdgeCase {
    const char* name;
    std::uint32_t rva;
    std::span<const std::uint8_t> code;
    std::array<std::uint32_t, 4> input;
    std::uint32_t flags;
    std::uint32_t flags_mask;
    std::uint16_t status_mask;
    std::array<std::uint8_t, 32> data;
};
""")
        header.write(f"inline constexpr std::uint32_t edge_image_base = 0x{IMAGE_BASE:x};\n")
        for code, rva in programs.items():
            header.write(f"inline constexpr std::uint8_t code_{rva:x}[] = {{{integers(code)}}};\n")
        header.write("inline constexpr EdgeCase edge_cases[] = {\n")
        for case in cases:
            rva = programs[case.code]
            header.write(f"    {{{json.dumps(case.name)}, 0x{rva:x}, code_{rva:x}, {{{integers(case.registers)}}}, "
                         f"0x{case.flags:x}, 0x{case.flags_mask:x}, 0x{case.status_mask:x}, "
                         f"{{{integers(case.data)}}}}},\n")
        header.write("};\n")
    return fixture


def build(options, fixture_dir, architecture, target):
    project = Path(__file__).resolve().with_name("parity")
    build_dir = options.build_dir / architecture
    subprocess.run([options.cmake, "-S", project, "-B", build_dir, "-G", "Visual Studio 17 2022",
                    "-A", architecture, f"-DPIRATES_EDGE_CASES_DIR={fixture_dir}"], check=True, stdout=sys.stderr)
    subprocess.run([options.cmake, "--build", build_dir, "--config", options.config, "--target", target],
                   check=True, stdout=sys.stderr)
    return build_dir / options.config / (target + ".exe")


def snapshots(executable, case_names):
    result = subprocess.run([executable], check=True, stdout=subprocess.PIPE, text=True, timeout=60)
    rows = {}
    for line in result.stdout.splitlines():
        row = json.loads(line)
        name = row.pop("case")
        if name in rows:
            raise RuntimeError(f"Duplicate snapshot for {name} from {executable.name}")
        rows[name] = row
    if rows.keys() != case_names:
        raise RuntimeError(f"Unexpected case set from {executable.name}: {sorted(rows.keys() ^ case_names)}")
    return rows


def state_diff(expected, actual):
    if "error" in expected or "error" in actual:
        return {"execution": {"x86": expected.get("error", "returned"), "lifted": actual.get("error", "returned")}}
    changed = {}
    for field in expected.keys() | actual.keys():
        native, lifted = expected.get(field), actual.get(field)
        if native == lifted:
            continue
        if field == "EFLAGS" and native is not None and lifted is not None:
            native_bits, lifted_bits = int(native, 16), int(lifted, 16)
            if (native_bits ^ lifted_bits) & ~ARITHMETIC:
                changed[field] = {"x86": native, "lifted": lifted}
            for name, mask in FLAG_FIELDS:
                if (native_bits ^ lifted_bits) & mask:
                    changed[f"EFLAGS.{name}"] = {
                        "x86": int(bool(native_bits & mask)), "lifted": int(bool(lifted_bits & mask)),
                    }
        else:
            changed[field] = {"x86": native, "lifted": lifted}
    return changed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lifter", required=True, type=Path)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--config", default="Release")
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--case", action="append", help="Case name or glob. Can be repeated.")
    parser.add_argument("--max-failures", type=int, default=10)
    options = parser.parse_args()
    if options.max_failures < 1:
        parser.error("--max-failures must be positive")
    options.build_dir = options.build_dir.resolve()
    groups = (x87_cases(), extended_x87_cases(), x87_add_cases(), condition_cases(), shift_cases(), tail_transfer_cases(), nested_cdecl_cases(),
              callee_cleanup_cases())
    cases = [case for group in groups
             for case in group
             if not options.case or any(fnmatchcase(case.name, pattern) for pattern in options.case)]
    if not cases:
        parser.error("No cases matched")
    case_names = {case.name for case in cases}
    if len(case_names) != len(cases):
        raise RuntimeError("Duplicate edge-case fixture names")

    fixture_dir = options.build_dir / "generated"
    fixture_dir.mkdir(parents=True, exist_ok=True)
    fixture = write_fixture(cases, fixture_dir)
    lifted_header = fixture_dir / "lifted_edges.hpp"
    lifted_header.write_bytes(subprocess.run([options.lifter.resolve(), fixture, "--function", hex(TEXT_RVA)],
                                             check=True, stdout=subprocess.PIPE).stdout)

    with ThreadPoolExecutor(max_workers=2) as pool:
        oracle_build = pool.submit(build, options, fixture_dir, "Win32", "pilot-edge-oracle")
        lifted_build = pool.submit(build, options, fixture_dir, "x64", "pilot-edge-lifted")
        oracle = snapshots(oracle_build.result(), case_names)
        lifted = snapshots(lifted_build.result(), case_names)

    failures = 0
    for case in cases:
        differences = state_diff(oracle[case.name], lifted[case.name])
        incorrect_oracle = {field: {"expected": expected, "x86": oracle[case.name].get(field)}
                            for field, expected in case.expected if oracle[case.name].get(field) != expected}
        if incorrect_oracle:
            differences["fixture"] = incorrect_oracle
        if differences:
            failures += 1
            if failures <= options.max_failures:
                print(json.dumps({"case": case.name, "diff": differences}, sort_keys=True))
    if failures:
        raise SystemExit(f"FAIL: {failures:,} of {len(cases):,} x86 edge cases differ")
    print(f"PASS: {len(cases):,} lifted edge cases matched native x86 state")


if __name__ == "__main__":
    main()
