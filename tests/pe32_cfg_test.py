"""Verify the PE32 CFG analyzer against the x86 reference pilot and an exact CFG fixture."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from pe32_diagnostic_test import IDATA_RVA, IMAGE_BASE, RELOC_RAW, RELOC_RVA, TEXT_RAW, TEXT_RVA
from pe32_diagnostic_test import fixture as import_fixture


ENTRY = TEXT_RVA
DIRECT_FUNCTION = TEXT_RVA + 0x50
EXPORTED_FUNCTION = TEXT_RVA + 0x60
PROLOGUE_FUNCTION = TEXT_RVA + 0x70
ORDINAL_FUNCTION = TEXT_RVA + 0x80
DETACHED_SIGNATURE = TEXT_RVA + 0x90
DETACHED_EPILOGUE = TEXT_RVA + 0xA0
BRANCHED_PROLOGUE = TEXT_RVA + 0xB0
FRAMED_TAIL = TEXT_RVA + 0xC0
LOOP_SIGNATURE = TEXT_RVA + 0xD0
TAIL_TARGET = TEXT_RVA + 0xE0
CASES = [TEXT_RVA + 0x30, TEXT_RVA + 0x38]
DEFAULT = TEXT_RVA + 0x40
IAT_SITE = TEXT_RVA + 8
IAT_RVA = IDATA_RVA + 0x80
TABLE_RVA = RELOC_RVA
JUMP_SITE = TEXT_RVA + 0x13
RELATIVE_LOAD = ENTRY + 9
RELATIVE_ADD = RELATIVE_LOAD + 7
RELATIVE_JUMP = RELATIVE_ADD + 5
RELATIVE_BASE = TEXT_RVA + 0x40
RELATIVE_NEGATIVE = TEXT_RVA + 0x30
RELATIVE_POSITIVE = TEXT_RVA + 0x50
RELATIVE_DEFAULT = TEXT_RVA + 0x58
RELATIVE_TARGETS = [RELATIVE_NEGATIVE, RELATIVE_POSITIVE, RELATIVE_NEGATIVE]
SHARED_TAIL_FIRST = ENTRY + 23
SHARED_TAIL_TRAP = SHARED_TAIL_FIRST + 2
SHARED_TAIL_SECOND = SHARED_TAIL_TRAP + 2
SHARED_TAIL_BODY = SHARED_TAIL_SECOND + 2


def make_cfg_fixture(path):
    import_fixture(path)
    image = bytearray(path.read_bytes())
    nt = struct.unpack_from("<I", image, 0x3C)[0]
    optional = nt + 24
    image[TEXT_RAW:TEXT_RAW + 0x200] = b"\xcc" * 0x200
    image[RELOC_RAW:RELOC_RAW + 0x200] = bytes(0x200)

    def text(rva, data):
        raw = TEXT_RAW + rva - TEXT_RVA
        image[raw:raw + len(data)] = data

    def jump(source, target, opcode):
        width = 1 if opcode == b"\xeb" else 4
        displacement = target - source - len(opcode) - width
        return opcode + displacement.to_bytes(width, "little", signed=True)

    text(ENTRY, b"\x55\x8b\xec" + jump(ENTRY + 3, DIRECT_FUNCTION, b"\xe8"))
    text(IAT_SITE, b"\xff\x15" + struct.pack("<I", IMAGE_BASE + IAT_RVA))
    conditional = JUMP_SITE - 2
    text(IAT_SITE + 6, b"\x83\xf8\x01\x77" + bytes([DEFAULT - conditional - 2]))
    text(JUMP_SITE, b"\xff\x24\x85" + struct.pack("<I", IMAGE_BASE + TABLE_RVA))
    text(CASES[0], jump(CASES[0], DEFAULT, b"\xeb"))
    text(CASES[1], jump(CASES[1], DEFAULT, b"\xe9"))
    text(DEFAULT, b"\x5d\xc3")
    text(DIRECT_FUNCTION, b"\xb8\x55\x89\xe5\xc9\xc3")  # MOV EAX, imm32, followed by RET.
    text(EXPORTED_FUNCTION, jump(EXPORTED_FUNCTION, TAIL_TARGET, b"\xe9"))
    # The MOV immediate looks like another complete prologue with a reachable epilogue.
    text(PROLOGUE_FUNCTION, b"\x55\x89\xe5\xb8\x55\x8b\xec\xc9\x5d\xc3")
    text(ORDINAL_FUNCTION, b"\x31\xc0\xc3")
    text(DETACHED_SIGNATURE, b"\x55\x8b\xec\x90\xc3")  # No frame restoration.
    text(DETACHED_EPILOGUE, b"\x55\x89\xe5\xcc\xc9\xc3")  # LEAVE/RET after a trap is unreachable.
    text(BRANCHED_PROLOGUE, b"\x55\x8b\xec\x31\xc0\x74\x01\xcc\xc9\xc2\x04\x00")
    text(FRAMED_TAIL, b"\x55\x89\xe5\xc9" + jump(FRAMED_TAIL + 4, DIRECT_FUNCTION, b"\xe9"))
    text(LOOP_SIGNATURE, b"\x55\x89\xe5\xeb\xfe")  # A speculative path without a reachable exit.
    text(TAIL_TARGET, b"\x55\x89\xe5\xc9\xc3")
    struct.pack_into("<2I", image, RELOC_RAW, *(IMAGE_BASE + rva for rva in CASES))

    # Put exports and the dispatch table in a read-only data section.
    section_headers = optional + 224
    struct.pack_into("<8s", image, section_headers + 80, b".rdata")
    struct.pack_into("<II", image, optional + 136, 0, 0)
    exports_rva = RELOC_RVA + 0x40
    struct.pack_into("<II", image, optional + 96, exports_rva, 0x90)
    struct.pack_into("<IIHHIIIIIII", image, RELOC_RAW + 0x40,
                     0, 0, 0, 0, RELOC_RVA + 0xA0, 1, 3, 1,
                     RELOC_RVA + 0x70, RELOC_RVA + 0x7C, RELOC_RVA + 0x80)
    struct.pack_into("<3I", image, RELOC_RAW + 0x70,
                     EXPORTED_FUNCTION, ORDINAL_FUNCTION, RELOC_RVA + 0xB0)
    struct.pack_into("<I", image, RELOC_RAW + 0x7C, RELOC_RVA + 0x90)
    struct.pack_into("<H", image, RELOC_RAW + 0x80, 0)
    for offset, string in [(0x90, b"Exported\x00"), (0xA0, b"cfg.exe\x00"), (0xB0, b"fixture.Other\x00")]:
        image[RELOC_RAW + offset:RELOC_RAW + offset + len(string)] = string
    path.write_bytes(image)


def make_relative_cfg_fixture(path, *, use_jae=False, table_rva=TABLE_RVA):
    """Author a callable switch that reads its first x86 argument at [esp+4]."""
    make_cfg_fixture(path)
    image = bytearray(path.read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3C)
    struct.pack_into("<II", image, nt + 24 + 96, 0, 0)
    image[TEXT_RAW:TEXT_RAW + 0x200] = b"\xcc" * 0x200
    image[RELOC_RAW:RELOC_RAW + 0x200] = bytes(0x200)

    def write_text(rva, data):
        raw = TEXT_RAW + rva - TEXT_RVA
        image[raw:raw + len(data)] = data

    write_text(ENTRY, b"\x8b\x4c\x24\x04\x83\xf9" + bytes([3 if use_jae else 2]))
    write_text(ENTRY + 7, bytes([0x73 if use_jae else 0x77, RELATIVE_DEFAULT - RELATIVE_LOAD]))
    write_text(RELATIVE_LOAD, b"\x8b\x04\x8d" + struct.pack("<I", IMAGE_BASE + table_rva))
    write_text(RELATIVE_ADD, b"\x05" + struct.pack("<I", IMAGE_BASE + RELATIVE_BASE))
    write_text(RELATIVE_JUMP, b"\xff\xe0")
    for rva, result in ((RELATIVE_NEGATIVE, 0x10203040), (RELATIVE_POSITIVE, 0xA1B2C3D4),
                        (RELATIVE_DEFAULT, 0xDEFA0170)):
        write_text(rva, b"\xb8" + struct.pack("<I", result) + b"\xc3")

    table_raw = RELOC_RAW + table_rva - TABLE_RVA
    available = (RELOC_RAW + 0x200 - table_raw) // 4
    for index, target in enumerate(RELATIVE_TARGETS[:available]):
        struct.pack_into("<i", image, table_raw + index * 4, target - RELATIVE_BASE)
    path.write_bytes(image)


def shared_tail_code():
    # Return the difference between the two saved return addresses in EAX.
    # ECX and EDX preserve the respective ESP deltas observed inside the shared tail.
    code = bytearray(b"\x89\xe3")  # mov ebx,esp
    code.extend(b"\xe8" + struct.pack("<i", SHARED_TAIL_FIRST - (ENTRY + len(code) + 5)))
    code.extend(b"\x89\xc7\x89\xd1")  # mov edi,eax / mov ecx,edx
    code.extend(b"\xe8" + struct.pack("<i", SHARED_TAIL_SECOND - (ENTRY + len(code) + 5)))
    code.extend(b"\x29\xf8\x31\xff\x31\xdb\xc3")  # sub eax,edi / xor edi,edi / xor ebx,ebx / ret
    assert ENTRY + len(code) == SHARED_TAIL_FIRST
    code.extend(b"\xeb" + bytes([SHARED_TAIL_BODY - SHARED_TAIL_FIRST - 2]))
    code.extend(b"\x0f\x0b")  # Unreachable UD2.
    code.extend(b"\xeb" + bytes([SHARED_TAIL_BODY - SHARED_TAIL_SECOND - 2]))
    assert ENTRY + len(code) == SHARED_TAIL_BODY
    code.extend(b"\x8b\x04\x24\x89\xe2\x29\xda\xc3")  # mov eax,[esp] / mov edx,esp / sub edx,ebx / ret
    return bytes(code)


def make_shared_tail_cfg_fixture(path):
    make_cfg_fixture(path)
    image = bytearray(path.read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3C)
    optional = nt + 24
    struct.pack_into("<II", image, optional + 96, 0, 0)  # Remove the unrelated export roots.
    code = shared_tail_code()
    struct.pack_into("<I", image, optional + 224 + 8, len(code))
    image[TEXT_RAW:TEXT_RAW + len(code)] = code
    path.write_bytes(image)


def analyze(tool, input_file):
    result = subprocess.run([str(tool), str(input_file)], capture_output=True, text=True, timeout=30, check=False)
    assert result.returncode == 0, (input_file, result.returncode, result.stderr)
    return json.loads(result.stdout)


def check_reference_pilot(tool, path):
    image = path.read_bytes()
    nt = struct.unpack_from("<I", image, 0x3C)[0]
    assert image[nt:nt + 4] == b"PE\x00\x00", path
    machine, count = struct.unpack_from("<HH", image, nt + 4)
    optional_size = struct.unpack_from("<H", image, nt + 20)[0]
    optional = nt + 24
    assert machine == 0x14C and struct.unpack_from("<H", image, optional)[0] == 0x10B, path
    entry = struct.unpack_from("<I", image, optional + 16)[0]
    image_base = struct.unpack_from("<I", image, optional + 28)[0]
    text_ranges = []
    for i in range(count):
        section = optional + optional_size + 40 * i
        name, virtual_size, rva, raw_size = struct.unpack_from("<8sIII", image, section)
        if name.rstrip(b"\x00") == b".text":
            text_ranges.append((rva, rva + min(virtual_size or raw_size, raw_size)))
    assert text_ranges, path

    cfg = analyze(tool, path)
    assert cfg["entry_rva"] == entry and cfg["image_base"] == image_base, cfg.keys()
    assert any(function["rva"] == entry and "entry" in function["origins"] for function in cfg["functions"])
    blocks = [block for function in cfg["functions"] for block in function["blocks"]]
    assert blocks and any(block["rva"] == entry for block in blocks), path
    for block in blocks:
        assert any(start <= block["rva"] < block["end_rva"] <= end for start, end in text_ranges), block


def check_exact_cfg(tool, path):
    make_cfg_fixture(path)
    cfg = analyze(tool, path)
    assert cfg["image_base"] == IMAGE_BASE and cfg["entry_rva"] == ENTRY, cfg
    functions = {function["rva"]: function for function in cfg["functions"]}
    assert {rva: function["origins"] for rva, function in functions.items()} == {
        ENTRY: ["entry", "prologue"],
        DIRECT_FUNCTION: ["direct_call"],
        EXPORTED_FUNCTION: ["export"],
        PROLOGUE_FUNCTION: ["prologue"],
        ORDINAL_FUNCTION: ["export"],
        BRANCHED_PROLOGUE: ["prologue"],
        FRAMED_TAIL: ["prologue"],
        TAIL_TARGET: ["prologue"],
    }, {hex(rva): function["origins"] for rva, function in functions.items()}

    def expect_blocks(function, expected):
        blocks = {block["rva"]: (block["end_rva"], block["instruction_rvas"], block["successors"])
                  for block in functions[function]["blocks"]}
        assert blocks == expected, (hex(function), blocks, expected)

    expect_blocks(ENTRY, {
        ENTRY: (JUMP_SITE, [ENTRY, ENTRY + 1, ENTRY + 3, IAT_SITE, IAT_SITE + 6, JUMP_SITE - 2], [JUMP_SITE, DEFAULT]),
        JUMP_SITE: (JUMP_SITE + 7, [JUMP_SITE], CASES),
        CASES[0]: (CASES[0] + 2, [CASES[0]], [DEFAULT]),
        CASES[1]: (CASES[1] + 5, [CASES[1]], [DEFAULT]),
        DEFAULT: (DEFAULT + 2, [DEFAULT, DEFAULT + 1], []),
    })
    expect_blocks(DIRECT_FUNCTION, {DIRECT_FUNCTION: (DIRECT_FUNCTION + 6, [DIRECT_FUNCTION, DIRECT_FUNCTION + 5], [])})
    expect_blocks(EXPORTED_FUNCTION, {EXPORTED_FUNCTION: (EXPORTED_FUNCTION + 5, [EXPORTED_FUNCTION], [TAIL_TARGET])})
    expect_blocks(ORDINAL_FUNCTION, {ORDINAL_FUNCTION: (ORDINAL_FUNCTION + 3, [ORDINAL_FUNCTION, ORDINAL_FUNCTION + 2], [])})
    expect_blocks(PROLOGUE_FUNCTION, {
        PROLOGUE_FUNCTION: (PROLOGUE_FUNCTION + 10, [PROLOGUE_FUNCTION + n for n in (0, 1, 3, 8, 9)], []),
    })
    expect_blocks(BRANCHED_PROLOGUE, {
        BRANCHED_PROLOGUE: (BRANCHED_PROLOGUE + 7, [BRANCHED_PROLOGUE + n for n in (0, 1, 3, 5)],
                           [BRANCHED_PROLOGUE + 7, BRANCHED_PROLOGUE + 8]),
        BRANCHED_PROLOGUE + 7: (BRANCHED_PROLOGUE + 8, [BRANCHED_PROLOGUE + 7], []),
        BRANCHED_PROLOGUE + 8: (BRANCHED_PROLOGUE + 12, [BRANCHED_PROLOGUE + 8, BRANCHED_PROLOGUE + 9], []),
    })
    expect_blocks(FRAMED_TAIL, {FRAMED_TAIL: (FRAMED_TAIL + 9, [FRAMED_TAIL + n for n in (0, 1, 3, 4)], [DIRECT_FUNCTION])})
    expect_blocks(TAIL_TARGET, {TAIL_TARGET: (TAIL_TARGET + 5, [TAIL_TARGET + n for n in (0, 1, 3, 4)], [])})
    assert cfg["direct_calls"] == [{"site_rva": ENTRY + 3, "target_rva": DIRECT_FUNCTION}], cfg["direct_calls"]
    assert functions[EXPORTED_FUNCTION]["exports"] == ["Exported"], functions[EXPORTED_FUNCTION]
    assert len(cfg["jump_tables"]) == 1, cfg["jump_tables"]
    table = cfg["jump_tables"][0]
    assert (table["site_rva"], table["table_rva"], table["targets"]) == (JUMP_SITE, TABLE_RVA, CASES), table
    assert len(cfg["external_iat_calls"]) == 1, cfg["external_iat_calls"]
    call = cfg["external_iat_calls"][0]
    assert (call["site_rva"], call["iat_rva"], call["module"].lower(), call["symbol"], call["kind"]) == (
        IAT_SITE, IAT_RVA, "fixture.dll", "Other", "call"
    ), call


def check_bad_table_target(tool, path):
    make_cfg_fixture(path)
    image = bytearray(path.read_bytes())
    struct.pack_into("<I", image, RELOC_RAW + 4, IMAGE_BASE + ENTRY + 2)
    path.write_bytes(image)
    cfg = analyze(tool, path)
    assert cfg["jump_tables"] == [], cfg["jump_tables"]
    assert {"site_rva": JUMP_SITE, "kind": "jump"} in cfg["unresolved_indirect"], cfg["unresolved_indirect"]


def check_relative_cfg(tool, path):
    for use_jae in (False, True):
        make_relative_cfg_fixture(path, use_jae=use_jae)
        cfg = analyze(tool, path)
        assert cfg["jump_tables"] == [
            {"site_rva": RELATIVE_JUMP, "table_rva": TABLE_RVA, "targets": RELATIVE_TARGETS},
        ], cfg["jump_tables"]
        assert cfg["unresolved_indirect"] == [], cfg["unresolved_indirect"]
        assert len(cfg["functions"]) == 1 and cfg["functions"][0]["rva"] == ENTRY, cfg["functions"]
        blocks = {block["rva"]: block for block in cfg["functions"][0]["blocks"]}
        assert set(blocks) == {ENTRY, RELATIVE_LOAD, RELATIVE_NEGATIVE, RELATIVE_POSITIVE, RELATIVE_DEFAULT}, blocks
        assert blocks[ENTRY]["successors"] == [RELATIVE_LOAD, RELATIVE_DEFAULT], blocks[ENTRY]
        assert blocks[RELATIVE_LOAD]["instruction_rvas"] == [RELATIVE_LOAD, RELATIVE_ADD, RELATIVE_JUMP], blocks[RELATIVE_LOAD]
        assert blocks[RELATIVE_LOAD]["successors"] == [RELATIVE_NEGATIVE, RELATIVE_POSITIVE], blocks[RELATIVE_LOAD]
        for target in (RELATIVE_NEGATIVE, RELATIVE_POSITIVE, RELATIVE_DEFAULT):
            assert blocks[target]["instruction_rvas"] == [target, target + 5] and not blocks[target]["successors"]


def check_bad_relative_tables(tool, path):
    def expect_unresolved(label):
        cfg = analyze(tool, path)
        assert cfg["jump_tables"] == [], (label, cfg["jump_tables"])
        assert {"site_rva": RELATIVE_JUMP, "kind": "jump"} in cfg["unresolved_indirect"], (label, cfg)

    def at(rva):
        return TEXT_RAW + rva - TEXT_RVA

    def jump(source, destination):
        return b"\xeb" + (destination - source - 2).to_bytes(1, "little", signed=True)

    make_relative_cfg_fixture(path, table_rva=TABLE_RVA + 0x1FC)
    expect_unresolved("truncated table")
    make_relative_cfg_fixture(path)
    original = path.read_bytes()
    for label, offset, replacement in (
        ("nonexecuting data target", RELOC_RAW + 4, struct.pack("<i", IDATA_RVA - RELATIVE_BASE)),
        ("mid-instruction target", RELOC_RAW + 4, struct.pack("<i", ENTRY + 1 - RELATIVE_BASE)),
        ("guard index mismatch", at(ENTRY + 5), b"\xfa"),  # CMP EDX instead of CMP ECX.
        ("different jump register", at(RELATIVE_JUMP + 1), b"\xe2"),
        ("load bypass", at(RELATIVE_DEFAULT), jump(RELATIVE_DEFAULT, RELATIVE_ADD)),
        ("full dispatch bypass", at(RELATIVE_DEFAULT), jump(RELATIVE_DEFAULT, RELATIVE_JUMP)),
        ("case edge invalidates guard", at(RELATIVE_POSITIVE), jump(RELATIVE_POSITIVE, RELATIVE_LOAD)),
    ):
        image = bytearray(original)
        image[offset:offset + len(replacement)] = replacement
        path.write_bytes(image)
        expect_unresolved(label)


def check_shared_tail_cfg(tool, path):
    make_shared_tail_cfg_fixture(path)
    cfg = analyze(tool, path)
    functions = {function["rva"]: function for function in cfg["functions"]}
    assert set(functions) == {ENTRY, SHARED_TAIL_FIRST, SHARED_TAIL_SECOND}, functions
    assert cfg["direct_calls"] == [
        {"site_rva": ENTRY + 2, "target_rva": SHARED_TAIL_FIRST},
        {"site_rva": ENTRY + 11, "target_rva": SHARED_TAIL_SECOND},
    ], cfg["direct_calls"]
    for entry in (SHARED_TAIL_FIRST, SHARED_TAIL_SECOND):
        blocks = {block["rva"]: block for block in functions[entry]["blocks"]}
        assert set(blocks) == {entry, SHARED_TAIL_BODY}, blocks
        assert blocks[entry]["successors"] == [SHARED_TAIL_BODY], blocks[entry]
        assert blocks[SHARED_TAIL_BODY]["instruction_rvas"] == [SHARED_TAIL_BODY + i for i in (0, 3, 5, 7)], blocks
    assert cfg["unclaimed_text_ranges"] == [{"rva": SHARED_TAIL_TRAP, "end_rva": SHARED_TAIL_TRAP + 2}], cfg


def analyze_code(tool, path, pieces, data=b""):
    """Author .text from RVA-addressed pieces over INT3 padding, with optional data words at TABLE_RVA."""
    make_cfg_fixture(path)
    image = bytearray(path.read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3C)
    struct.pack_into("<II", image, nt + 24 + 96, 0, 0)
    image[TEXT_RAW:TEXT_RAW + 0x200] = b"\xcc" * 0x200
    image[RELOC_RAW:RELOC_RAW + 0x200] = data.ljust(0x200, b"\0")
    section = nt + 24 + 224
    for index in range(struct.unpack_from("<H", image, nt + 6)[0]):
        if image[section + 40 * index:section + 40 * index + 6] == b".reloc":
            image[section + 40 * index:section + 40 * index + 8] = b".rdata\0\0"
    for rva, code in pieces.items():
        raw = TEXT_RAW + rva - TEXT_RVA
        image[raw:raw + len(code)] = code
    path.write_bytes(image)
    return analyze(tool, path)


def words(*rvas):
    return struct.pack(f"<{len(rvas)}I", *(IMAGE_BASE + rva for rva in rvas))


def check_scheduled_tables(tool, path):
    cases = [ENTRY + 0x40, ENTRY + 0x48]
    default, table, selectors = ENTRY + 0x50, ENTRY + 0x60, ENTRY + 0x70
    pieces = {cases[0]: b"\x31\xc0\xc3", cases[1]: b"\x31\xc9\xc3", default: b"\xc3", table: words(*cases)}

    # CMP EAX,3 / PUSH ESI / JA default / MOVZX ECX,byte [EAX+selectors] / PUSH EDI / JMP [ECX*4+table]
    pieces[ENTRY] = (b"\x83\xf8\x03\x56\x77" + bytes([default - ENTRY - 6]) + b"\x0f\xb6\x88" + words(selectors) +
                     b"\x57\xff\x24\x8d" + words(table))
    pieces[selectors] = bytes([0, 1, 0, 1])
    cfg = analyze_code(tool, path, pieces)
    assert cfg["jump_tables"] == [{"site_rva": ENTRY + 14, "table_rva": table, "targets": cases,
                                   "byte_table": {"rva": selectors, "size": 4}}], cfg["jump_tables"]
    assert cfg["unresolved_indirect"] == [], cfg["unresolved_indirect"]

    # An instruction that changes the flags between CMP and JA leaves only the inferred bound.
    pieces[ENTRY] = b"\x83\xf8\x01\x46\x77" + bytes([default - ENTRY - 6]) + b"\xff\x24\x85" + words(table)
    del pieces[selectors]
    cfg = analyze_code(tool, path, pieces)
    assert cfg["jump_tables"] == [{"site_rva": ENTRY + 6, "table_rva": table, "targets": cases,
                                   "inferred": True}], cfg["jump_tables"]

    pieces[ENTRY] = b"\x83\xe0\x01\xff\x24\x85" + words(table)  # AND EAX,1 bounds the selector.
    cfg = analyze_code(tool, path, pieces)
    assert cfg["jump_tables"] == [{"site_rva": ENTRY + 3, "table_rva": table, "targets": cases}], cfg["jump_tables"]


def check_pointer_roots(tool, path):
    virtual, callback, nested, junk = (ENTRY + offset for offset in (0x40, 0x50, 0x60, 0x80))
    pieces = {ENTRY: b"\x68" + words(callback) + b"\x58\x31\xc0\xc3",
              virtual: b"\x8b\x01\xff\x60\x04",  # MOV EAX,[ECX] / JMP [EAX+4]
              callback: b"\xb8" + words(nested) + b"\xc3", nested: b"\xc2\x04\x00",
              junk: b"\x31\xc0\xf4\xc3"}  # HLT marks data rather than user code.
    cfg = analyze_code(tool, path, pieces, words(virtual, ENTRY + 6, junk, callback + 1))
    origins = {function["rva"]: function["origins"] for function in cfg["functions"]}
    assert origins == {ENTRY: ["entry"], virtual: ["data_pointer"], callback: ["code_pointer"],
                       nested: ["code_pointer"]}, {hex(rva): origin for rva, origin in origins.items()}


def main():
    tool = Path(sys.argv[1]).resolve()
    if len(sys.argv) > 2:
        check_reference_pilot(tool, Path(sys.argv[2]).resolve())
    with tempfile.TemporaryDirectory(prefix="pirates-pe32-cfg-") as folder:
        check_exact_cfg(tool, Path(folder) / "cfg.exe")
        check_bad_table_target(tool, Path(folder) / "bad-table.exe")
        check_relative_cfg(tool, Path(folder) / "relative-table.exe")
        check_bad_relative_tables(tool, Path(folder) / "bad-relative-table.exe")
        check_shared_tail_cfg(tool, Path(folder) / "shared-tail.exe")
        check_scheduled_tables(tool, Path(folder) / "scheduled-table.exe")
        check_pointer_roots(tool, Path(folder) / "pointer-roots.exe")


if __name__ == "__main__":
    main()
