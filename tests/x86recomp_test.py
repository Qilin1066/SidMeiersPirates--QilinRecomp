"""Compile the PE32 lifter pilot into a standalone x64 executable and run it."""

import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

from pe32_diagnostic_test import IMAGE_BASE, KERNEL_IAT, TEXT_RAW, TEXT_RVA, fixture
from pe32_cfg_test import SHARED_TAIL_BODY, SHARED_TAIL_TRAP, make_relative_cfg_fixture, make_shared_tail_cfg_fixture
from x86_edge_diff import nested_cdecl_code


def pe_header(image, machine, magic):
    nt_offset, = struct.unpack_from("<I", image, 0x3C)
    signature, actual_machine = struct.unpack_from("<4sH", image, nt_offset)
    optional_header = nt_offset + 24
    actual_magic, = struct.unpack_from("<H", image, optional_header)
    assert (signature, actual_machine, actual_magic) == (b"PE\x00\x00", machine, magic)
    return nt_offset, optional_header


def export_rva(image, symbol):
    nt_offset, optional_header = pe_header(image, 0x014C, 0x010B)
    section_count, = struct.unpack_from("<H", image, nt_offset + 6)
    optional_size, = struct.unpack_from("<H", image, nt_offset + 20)
    sections = [struct.unpack_from("<III", image, optional_header + optional_size + index * 40 + 12)
                for index in range(section_count)]

    def file_offset(rva):
        for section_rva, raw_size, raw_offset in sections:
            if section_rva <= rva < section_rva + raw_size:
                return raw_offset + rva - section_rva
        raise AssertionError(f"RVA {rva:#x} has no raw data in the pilot")

    directory_rva, = struct.unpack_from("<I", image, optional_header + 96)
    name_count, address_rva, names_rva, ordinals_rva = struct.unpack_from(
        "<4I", image, file_offset(directory_rva) + 24)
    addresses = file_offset(address_rva)
    names = file_offset(names_rva)
    ordinals = file_offset(ordinals_rva)
    for index in range(name_count):
        name_rva, = struct.unpack_from("<I", image, names + index * 4)
        name = file_offset(name_rva)
        if image[name:image.index(b"\x00", name)] == symbol.encode("ascii"):
            ordinal, = struct.unpack_from("<H", image, ordinals + index * 2)
            address, = struct.unpack_from("<I", image, addresses + ordinal * 4)
            return address
    raise AssertionError(f"Pilot export {symbol} was not found")


def run_native(build, expected_eax, arguments=(0, 0)):
    executable = build / "recompiled.exe"
    assert executable.is_file(), f"Missing generated executable {executable}"
    pe_header(executable.read_bytes(), 0x8664, 0x020B)
    standalone = build / "standalone"
    standalone.mkdir(exist_ok=True)
    executable = Path(shutil.copy2(executable, standalone))
    command = [executable]
    for value in arguments:
        command += ["--arg", str(value)]
    result = subprocess.run(command, cwd=standalone,
                            capture_output=True, text=True, timeout=30, check=False)
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    eax = re.search(r"\bEAX\s*=\s*0x([0-9a-f]+)\b", result.stdout, re.IGNORECASE)
    assert eax and int(eax.group(1), 16) == expected_eax, (expected_eax, result.stdout, result.stderr)


def make_scale_fixture(path):
    data_rva = 0x3000
    data_size = 256 * 1024
    marker = 0x12340000
    additions = 2304
    before_split = 254  # MOV, these ADDs, and CMP occupy the first 256-instruction helper.
    straight_line = b"\xa1" + struct.pack("<I", IMAGE_BASE + data_rva + data_size - 4)
    straight_line += b"\x83\xc0\x01" * before_split  # add eax,1
    straight_line += b"\x3d" + struct.pack("<I", marker + before_split + 1)  # cmp eax,imm32 sets carry
    straight_line += b"\x83\xd0\x00"  # adc eax,0 consumes carry in the continuation helper
    straight_line += b"\x83\xc0\x01" * (additions - before_split)
    branches = b"\xeb\x00" * 400  # jmp to the next instruction
    code = straight_line + branches + b"\xc3"
    text_size = (len(code) + 0x1FF) & ~0x1FF
    assert TEXT_RVA + text_size <= data_rva

    data_raw = TEXT_RAW + text_size
    image = bytearray(data_raw + data_size)
    nt = 0x80
    optional = nt + 24
    image[:2] = b"MZ"
    struct.pack_into("<I", image, 0x3C, nt)
    struct.pack_into("<4sHHIIIHH", image, nt, b"PE\0\0", 0x14C, 2, 0, 0, 0, 224, 0x0102)
    struct.pack_into("<H", image, optional, 0x10B)
    struct.pack_into("<IIIIII", image, optional + 16,
                     TEXT_RVA, TEXT_RVA, data_rva, IMAGE_BASE, 0x1000, 0x200)
    struct.pack_into("<II", image, optional + 56, data_rva + data_size, TEXT_RAW)
    struct.pack_into("<H", image, optional + 68, 3)
    struct.pack_into("<I", image, optional + 92, 16)
    struct.pack_into("<8sIIIIIIHHI", image, optional + 224,
                     b".text", len(code), TEXT_RVA, text_size, TEXT_RAW, 0, 0, 0, 0, 0x60000020)
    struct.pack_into("<8sIIIIIIHHI", image, optional + 224 + 40,
                     b".rdata", data_size, data_rva, data_size, data_raw, 0, 0, 0, 0, 0x40000040)
    image[TEXT_RAW:TEXT_RAW + len(code)] = code
    struct.pack_into("<I", image, len(image) - 4, marker)
    path.write_bytes(image)
    first_branch_rva = TEXT_RVA + len(straight_line)
    return marker + additions + 1, first_branch_rva


def check_scale(tool, folder):
    target = folder / "scale fixture.exe"
    expected, branch_rva = make_scale_fixture(target)
    map_path = folder / "scale symbols.json"
    map_path.write_text(json.dumps({
        "entry": "class",
        "symbols": {hex(TEXT_RVA): "class", hex(branch_rva): "a-b", hex(branch_rva + 2): "a_b"},
    }), encoding="utf-8")
    build = folder / "scale build"
    command = [tool, target, "--map", map_path, "--build-dir", build, "--shard-size", "65535"]
    subprocess.run(command, check=True, timeout=300)
    generated = build / "generated"
    implementations = sorted(path for path in generated.glob("lift_*.cpp")
                             if re.fullmatch(r"lift_[0-9]+\.cpp", path.name))
    assert len(implementations) >= 4, implementations
    labels = set()
    for path in implementations:
        source = path.read_text(encoding="utf-8")
        bodies = re.findall(r"\bvoid +(\w+)\(GuestContext& ctx\) \{(.*?)\n\}", source, re.DOTALL)
        assert 0 < len(bodies) <= 128, path
        for name, _ in bodies:
            assert re.fullmatch(r"xrc_block_[0-9a-f]{8}", name) and name not in labels, (path, name)
            labels.add(name)
        counts = [len(re.findall(r"^[ \t]+ctx\.eip\s*=", body, re.MULTILINE)) for _, body in bodies]
        # Each instruction records EIP. A split helper can add one fallthrough assignment.
        assert max(counts) <= 257 and sum(counts) <= 2048 + len(bodies), path
    assert len(labels) > 408, "Expected entries for split straight-line helpers and branch targets"

    data_shards = list(generated.glob("lift_data_leaf_*.cpp"))
    assert len(data_shards) >= 8, data_shards
    for path in generated.glob("*.cpp"):
        source = path.read_text(encoding="utf-8")
        start = source.index('#include "lift_warnings_begin.hpp"')
        assert not re.search(r"#include.*(?:runtime\.hpp|lifted_program\.hpp|<)", source[start:]), path
        assert source.rstrip().endswith('#include "lift_warnings_end.hpp"'), path
    begin = (generated / "lift_warnings_begin.hpp").read_text(encoding="utf-8")
    end = (generated / "lift_warnings_end.hpp").read_text(encoding="utf-8")
    assert "#pragma once" not in begin and "#pragma once" not in end
    assert "clang diagnostic push" in begin and "clang diagnostic pop" in end
    assert "warning(push)" in begin and "warning(pop)" in end
    project = (generated / "CMakeLists.txt").read_text(encoding="utf-8")
    assert "DISABLE_PRECOMPILE_HEADERS ON" in project and "UNITY_BUILD OFF" in project
    assert "COMPILE_WARNING_AS_ERROR ON" in project and "/W4" in project
    run_native(build, expected)

    routed = folder / "many dispatch shards"
    subprocess.run([tool, target, "--map", map_path, "--build-dir", routed,
                    "--shard-size", "8", "--emit-only"], check=True, timeout=30)
    routes = list((routed / "generated").glob("lift_route_*.cpp"))
    assert len(routes) >= 2, routes

    for name, content in (
        ("same spelling", '{"symbols":{"0x1000":"first","0x1000":"second"}}'),
        ("same address", '{"symbols":{"0x1000":"first","4096":"second"}}'),
    ):
        map_path.write_text(content, encoding="utf-8")
        output = folder / name
        result = subprocess.run([tool, target, "--map", map_path, "--build-dir", output, "--emit-only"],
                                capture_output=True, text=True, timeout=30, check=False)
        assert result.returncode != 0 and re.search(r"duplicate|conflict|collision", result.stderr, re.IGNORECASE), (
            name, result.returncode, result.stderr)
        assert not (output / "generated").exists(), output


def make_abi_fixture(path):
    fixture(path)
    image = bytearray(path.read_bytes())
    _, optional = pe_header(image, 0x014C, 0x010B)
    struct.pack_into("<II", image, optional + 96 + 5 * 8, 0, 0)  # Clear the base fixture's relocations.
    code = bytearray(b"\x90" * 0x200)
    entry = TEXT_RVA
    cdecl, stdcall, fastcall, thiscall, handler = (entry + offset for offset in (0x120, 0x140, 0x160, 0x180, 0x1A0))
    body = bytearray()
    failure_branches = []

    def call(target):
        body.extend(b"\xe8" + struct.pack("<i", target - (entry + len(body) + 5)))

    def expect_equal(compare):
        body.extend(compare + b"\x0f\x85")  # jne fail
        failure_branches.append(len(body))
        body.extend(bytes(4))

    def expect_call_result(result):
        expect_equal(b"\x39\xdc")  # cmp esp,ebx
        expect_equal(b"\x83\xf8" + bytes([result]))  # cmp eax,imm8

    body.extend(b"\x55\x89\xe5\x53\x56\x89\xe6")  # Save EBP, EBX and ESI, then snapshot ESP in ESI.
    body.extend(b"\x68" + struct.pack("<I", IMAGE_BASE + handler))
    body.extend(b"\x64\xff\x35\x00\x00\x00\x00")  # push dword ptr fs:[0]
    body.extend(b"\x64\x89\x25\x00\x00\x00\x00\x89\xe3")  # mov fs:[0],esp / mov ebx,esp

    body.extend(b"\x6a\x0b")  # push 11
    call(cdecl)
    body.extend(b"\x83\xc4\x04")  # Caller removes the cdecl argument.
    expect_call_result(12)
    body.extend(b"\x6a\x14")  # push 20
    call(stdcall)
    expect_call_result(22)
    body.extend(b"\x6a\x1e\xb9\x0a\x00\x00\x00\xba\x14\x00\x00\x00")  # stack=30, ECX=10, EDX=20
    call(fastcall)
    expect_call_result(60)
    body.extend(b"\x6a\x2f\xb9\x05\x00\x00\x00")  # stack=47, ECX=5
    call(thiscall)
    expect_call_result(52)

    body.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE + KERNEL_IAT))  # call [GetLastError]
    expect_call_result(0)
    expect_equal(b"\x64\x39\x25\x00\x00\x00\x00")  # cmp fs:[0],esp
    body.extend(b"\x8b\x04\x24\x64\xa3\x00\x00\x00\x00\x83\xc4\x08")  # Restore previous FS:[0].
    expect_equal(b"\x39\xf4")  # cmp esp,esi
    expect_equal(b"\x64\x83\x3d\x00\x00\x00\x00\xff")  # cmp dword ptr fs:[0],-1

    expected = 0xAB1C0DE
    body.extend(b"\xb8" + struct.pack("<I", expected) + b"\xeb\x05")  # mov eax,success / jmp done
    failure = len(body)
    body.extend(b"\xb8\xad\x0b\xad\x0b")  # mov eax,failure
    body.extend(b"\x8d\x65\xf8\x5e\x5b\x5d\xc3")  # lea esp,[ebp-8] / pop esi / pop ebx / pop ebp / ret
    for displacement in failure_branches:
        struct.pack_into("<i", body, displacement, failure - (displacement + 4))
    assert len(body) <= cdecl - entry
    routines = {
        entry: body,
        cdecl: b"\x8b\x44\x24\x04\x83\xc0\x01\xc3",  # mov eax,[esp+4] / add eax,1 / ret
        stdcall: b"\x8b\x44\x24\x04\x83\xc0\x02\xc2\x04\x00",  # mov eax,[esp+4] / add eax,2 / ret 4
        fastcall: b"\x89\xc8\x01\xd0\x03\x44\x24\x04\xc2\x04\x00",  # ECX + EDX + [esp+4] / ret 4
        thiscall: b"\x89\xc8\x03\x44\x24\x04\xc2\x04\x00",  # ECX + [esp+4] / ret 4
        handler: b"\xc3",
    }
    for rva, routine in routines.items():
        offset = rva - entry
        code[offset:offset + len(routine)] = routine
    image[TEXT_RAW:TEXT_RAW + len(code)] = code
    path.write_bytes(image)
    abi = {hex(rva): {"convention": convention, "argument_words": words} for rva, convention, words in (
        (entry, "__cdecl", 0), (cdecl, "__cdecl", 1), (stdcall, "__stdcall", 1),
        (fastcall, "__fastcall", 3), (thiscall, "__thiscall", 2),
    )}
    return expected, abi, stdcall, fastcall


def check_abi(tool, folder):
    target = folder / "ABI fixture.exe"
    expected, abi, stdcall, fastcall = make_abi_fixture(target)
    map_path = folder / "ABI functions.json"
    map_path.write_text(json.dumps({"abi": abi}), encoding="utf-8")
    build = folder / "ABI build"
    command = [tool, target, "--map", map_path]
    subprocess.run([*command, "--build-dir", build], check=True, timeout=300)
    run_native(build, expected, arguments=())
    lifted = "\n".join(path.read_text(encoding="utf-8") for path in (build / "generated").glob("lift_[0-9]*.cpp"))
    for convention in ("cdecl_call", "stdcall_call", "fastcall_call", "thiscall_call"):
        assert f"CallConvention::{convention}" in lifted, convention
    for helper in ("call_abi(", "ret_abi(", "Segment::fs"):
        assert helper in lifted, helper

    entry_build = folder / "fastcall entry build"
    subprocess.run([*command, "--entry", hex(fastcall), "--build-dir", entry_build], check=True, timeout=300)
    run_native(entry_build, 60, arguments=(10, 20, 30))
    result = subprocess.run([entry_build / "recompiled.exe", "--arg", "10"],
                            capture_output=True, text=True, timeout=30, check=False)
    assert result.returncode != 0 and re.search(r"arg", result.stderr, re.IGNORECASE), (result.returncode, result.stderr)

    abi[hex(stdcall)]["convention"] = "__cdecl"
    map_path.write_text(json.dumps({"abi": abi}), encoding="utf-8")
    conflict_build = folder / "ABI cleanup conflict"
    result = subprocess.run([*command, "--build-dir", conflict_build, "--emit-only"],
                            capture_output=True, text=True, timeout=30, check=False)
    assert result.returncode != 0 and re.search(r"ret|cleanup|stack", result.stderr, re.IGNORECASE), (
        result.returncode, result.stderr)
    assert not (conflict_build / "generated").exists(), conflict_build


def check_nested_cdecl(tool, folder):
    target = folder / "nested cdecl fixture.exe"
    fixture(target)
    image = bytearray(target.read_bytes())
    _, optional = pe_header(image, 0x014C, 0x010B)
    # This authored fixture neither needs imports nor contains data addresses to relocate.
    for directory in (1, 5):
        struct.pack_into("<II", image, optional + 96 + directory * 8, 0, 0)
    code, fixed, variadic, words, expected_eax = nested_cdecl_code((0x80000000, 0xFFFFFFFF, 0x25))

    # Supply the native/differential fixture's scratch area on the guest stack.
    wrapper = bytearray(b"\x56\x83\xec\x20\x89\xe6\xe8\x00\x00\x00\x00")
    failure_jumps = []
    for index, word in enumerate(words):
        wrapper.extend(b"\x81\x7e" + bytes([index * 4]) + struct.pack("<I", word))  # cmp dword [esi+offset],word
        wrapper.extend(b"\x75\x00")
        failure_jumps.append(len(wrapper) - 1)
    wrapper.extend(b"\xeb\x05")  # Leave the return value untouched when all observations match.
    failure = len(wrapper)
    wrapper.extend(b"\xb8\xad\x0b\xad\x0b\x83\xc4\x20\x5e\xc3")
    for displacement in failure_jumps:
        wrapper[displacement] = failure - displacement - 1
    struct.pack_into("<i", wrapper, 7, len(wrapper) - 11)
    guest = wrapper + code
    assert len(guest) <= 0x200
    struct.pack_into("<I", image, optional + 224 + 8, len(guest))
    image[TEXT_RAW:TEXT_RAW + len(guest)] = guest
    target.write_bytes(image)

    # Guest code pushes/reads the variadic tail. The ABI map describes its single named stack word.
    abi = {hex(rva): {"convention": "__cdecl", "argument_words": count} for rva, count in (
        (TEXT_RVA, 0), (TEXT_RVA + len(wrapper) + fixed, 2), (TEXT_RVA + len(wrapper) + variadic, 1),
    )}
    map_path = folder / "nested cdecl ABI.json"
    map_path.write_text(json.dumps({"abi": abi}), encoding="utf-8")
    build = folder / "nested cdecl build"
    subprocess.run([tool, target, "--map", map_path, "--build-dir", build], check=True, timeout=300)
    run_native(build, expected_eax, arguments=())
    lifted = "\n".join(path.read_text(encoding="utf-8") for path in (build / "generated").glob("lift_[0-9]*.cpp"))
    for count in (1, 2):
        signature = rf"x86::CallSignature\{{x86::CallConvention::cdecl_call, {count}u\}}"
        assert re.search(rf"x86::call_abi\([^\n]+{signature}\);", lifted), count
        assert re.search(rf"x86::ret_abi\(ctx, 0u, {signature}\);", lifted), count


def check_relative_switch(tool, folder):
    target = folder / "relative switch.exe"
    make_relative_cfg_fixture(target)
    build = folder / "relative switch build"
    subprocess.run([tool, target, "--build-dir", build, "--shard-size", "1"], check=True, timeout=300)
    target.unlink()
    for selector, expected in (
        (0, 0x10203040),
        (1, 0xA1B2C3D4),
        (2, 0x10203040),
        (3, 0xDEFA0170),
        (0xFFFFFFFF, 0xDEFA0170),
    ):
        run_native(build, expected, arguments=(selector,))


def check_shared_tail(tool, folder):
    target = folder / "shared tail.exe"
    make_shared_tail_cfg_fixture(target)
    build = folder / "shared tail build"
    subprocess.run([tool, target, "--build-dir", build, "--shard-size", "1"], check=True, timeout=300)
    lifted = "\n".join(path.read_text(encoding="utf-8") for path in (build / "generated").glob("lift_[0-9]*.cpp"))
    trap = f"0x{IMAGE_BASE + SHARED_TAIL_TRAP:08x}u"
    assert f"ctx.eip = {trap};" not in lifted and f"case {trap}:" not in lifted, "Unreachable trap was lifted"
    tail = f"void xrc_block_{SHARED_TAIL_BODY:08x}(GuestContext& ctx) {{"
    assert lifted.count(tail) == 1, "Expected one generated helper for the shared tail"
    target.unlink()
    run_native(build, 9, arguments=())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("reference", type=Path)
    args = parser.parse_args()
    tool = args.tool.resolve()
    reference = args.reference.resolve()
    symbol = "lifter_reference_step"
    rva = export_rva(reference.read_bytes(), symbol)

    with tempfile.TemporaryDirectory(prefix="pirates-x86recomp-") as folder:
        build = Path(folder) / "pilot build"
        command = [tool, reference, "--entry", symbol, "--build-dir", build, "--shard-size", "1"]
        subprocess.run([*command, "--emit-only"], check=True, timeout=30)
        generated = build / "generated"
        for filename in ("lift_0000.cpp", "lift_0001.cpp", "lift_dispatch.cpp", "lifted_program.hpp"):
            assert (generated / filename).is_file(), f"Missing generated source {filename}"
        assert not list(build.rglob("recompiled.exe")), "Emit-only mode built an executable"

        subprocess.run(command, check=True, timeout=300)
        run_native(build, 0x1BBCDCCF)

        map_path = Path(folder) / "overrides.json"
        map_path.write_text(json.dumps({
            "entry": "pilot",
            "symbols": {hex(rva): "pilot"},
            "overrides": {hex(rva): {"stack_bytes": 0, "eax": 42}},
        }), encoding="utf-8")
        override_build = Path(folder) / "override build"
        subprocess.run([tool, reference, "--map", map_path, "--build-dir", override_build],
                       check=True, timeout=300)
        run_native(override_build, 42)

        import_target = Path(folder) / "import fixture.exe"
        fixture(import_target)
        image = bytearray(import_target.read_bytes())
        code = b"\xb8\x2a\x00\x00\x00\xff\x15" + struct.pack("<I", IMAGE_BASE + KERNEL_IAT) + b"\xc3"
        image[TEXT_RAW:TEXT_RAW + len(code)] = code  # mov eax,42 / call [GetLastError] / ret
        import_target.write_bytes(image)
        import_build = Path(folder) / "import build"
        subprocess.run([tool, import_target, "--build-dir", import_build], check=True, timeout=300)
        import_target.unlink()
        run_native(import_build, 0)

        check_scale(tool, Path(folder))
        check_abi(tool, Path(folder))
        check_nested_cdecl(tool, Path(folder))
        check_relative_switch(tool, Path(folder))
        check_shared_tail(tool, Path(folder))

    print("PASS: standalone AMD64 pilot, entry overrides, large-image generation, ABI/SEH, switches, and shared tails")


if __name__ == "__main__":
    main()
