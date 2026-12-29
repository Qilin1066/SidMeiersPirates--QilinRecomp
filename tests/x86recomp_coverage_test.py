"""Exercise linked x64 coverage and trap limits with an original PE32 fixture."""

import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from pe32_diagnostic_test import FIXTURE_IAT, IDATA_RAW, IDATA_RVA, IMAGE_BASE, KERNEL_IAT, TEXT_RAW, TEXT_RVA, fixture


WORKER_RVA = TEXT_RVA + 0x80
HOT_WORKER, TIED_WORKER = TEXT_RVA + 0xD0, TEXT_RVA + 0xE0
UNCOVERED_RVA = TEXT_RVA + 0x180
RETURN_VALUE = 0x13579BDF


def make_target(path):
    fixture(path)
    image = bytearray(path.read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3C)
    struct.pack_into("<II", image, nt + 24 + 96 + 5 * 8, 0, 0)
    image[TEXT_RAW:TEXT_RAW + 0x200] = b"\xcc" * 0x200

    def write_code(rva, code):
        start = TEXT_RAW + rva - TEXT_RVA
        image[start:start + len(code)] = code

    def near_call(rva, target=WORKER_RVA):
        return b"\xe8" + struct.pack("<i", target - rva - 5)

    def import_call(iat_rva):
        return b"\xff\x15" + struct.pack("<I", IMAGE_BASE + iat_rva)

    returned_rva = TEXT_RVA + 0x30
    d3d_rva = TEXT_RVA + 0x40
    loop_rva = TEXT_RVA + 0x50
    ranked_rva = TEXT_RVA + 0x90
    main = bytearray(near_call(TEXT_RVA) + near_call(TEXT_RVA + 5))
    for mode, target in ((0, returned_rva), (1, d3d_rva), (3, loop_rva), (4, ranked_rva)):
        main += b"\x83\x7c\x24\x04" + bytes([mode])  # cmp dword ptr [esp+4], mode
        main += b"\x74" + struct.pack("<b", target - (TEXT_RVA + len(main) + 2))
    main += b"\xb8" + struct.pack("<I", IMAGE_BASE + UNCOVERED_RVA) + b"\xff\xe0"  # jmp eax
    write_code(TEXT_RVA, main)
    returned = b"\xb8" + struct.pack("<I", RETURN_VALUE) + b"\xc3"
    write_code(returned_rva, returned)
    write_code(d3d_rva, b"\x6a\x20" + import_call(FIXTURE_IAT) + b"\xc3")
    loop = b"\xb9" + struct.pack("<I", 300)  # mov ecx,300
    loop += near_call(loop_rva + len(loop)) + b"\x49\x75\xf8"  # dec ecx / jne call
    write_code(loop_rva, loop + returned)
    targets = (TIED_WORKER, HOT_WORKER, HOT_WORKER, TIED_WORKER, HOT_WORKER)
    ranked_calls = b"".join(near_call(ranked_rva + 5 * index, target) for index, target in enumerate(targets))
    write_code(ranked_rva, ranked_calls + returned)
    for worker in (WORKER_RVA, HOT_WORKER, TIED_WORKER):
        write_code(worker, import_call(KERNEL_IAT) + b"\xc3")
    write_code(UNCOVERED_RVA, b"\xc3")

    d3d_module = b"d3d9.dll\0"
    image[IDATA_RAW + 0xB0:IDATA_RAW + 0xB0 + len(d3d_module)] = d3d_module
    d3d_import = b"\0\0Direct3DCreate9\0"
    image[IDATA_RAW + 0x110:IDATA_RAW + 0x110 + len(d3d_import)] = d3d_import
    for offset in (0x40, 0x80):
        struct.pack_into("<4I", image, IDATA_RAW + offset, IDATA_RVA + 0x110, 0, 0, 0)
    path.write_bytes(image)


def invoke(program, cwd, mode, *options):
    return subprocess.run([program, "--arg", str(mode), *map(str, options)], cwd=cwd,
                          capture_output=True, text=True, timeout=30, check=False)


def read_report(path, reason):
    report = json.loads(path.read_text(encoding="utf-8"))
    assert report["stop_reason"] == reason, report
    assert (report["image_base"], report["entry"]) == (IMAGE_BASE, IMAGE_BASE + TEXT_RVA), report
    ranks = [row["rank"] for row in report["bring_up_queue"]]
    assert ranks == list(range(1, len(ranks) + 1)), ranks
    return report


def assert_hits(report, worker_count=2):
    hits = {row["address"]: row for row in report["function_hits"]}
    driver = hits[IMAGE_BASE + TEXT_RVA]
    worker = hits[IMAGE_BASE + WORKER_RVA]
    assert (driver["rva"], driver["hits"], driver["name"]) == (TEXT_RVA, 1, "coverage_driver"), hits
    assert (worker["rva"], worker["hits"], worker["name"]) == (WORKER_RVA, worker_count, "query_worker"), hits


def assert_calls(report, symbols):
    calls = report["thunk_calls"]
    assert [row["symbol"] for row in calls] == symbols, calls
    assert [row["sequence"] for row in calls] == list(range(1, len(calls) + 1)), calls
    return calls


def verify(tool, root):
    target = root / "coverage fixture.exe"
    make_target(target)
    manifest = root / "coverage symbols.json"
    manifest.write_text(json.dumps({"symbols": {hex(TEXT_RVA): "coverage_driver", hex(WORKER_RVA): "query_worker"}}),
                        encoding="utf-8")
    output = root / "linked"
    subprocess.run([tool, target, "--manifest", manifest, "--build-dir", output, "--shard-size", "1"],
                   check=True, timeout=240)
    program = output / "recompiled.exe"
    default_report = root / "coverage.json"
    report_path = root / "bring up queue.json"

    result = invoke(program, root, 0)
    assert result.returncode == 0 and f"EAX=0x{RETURN_VALUE:08X}" in result.stdout, result
    assert not default_report.exists()

    result = invoke(program, root, 0, "--coverage-dump", report_path)
    assert result.returncode == 0 and f"EAX=0x{RETURN_VALUE:08X}" in result.stdout, result
    returned = read_report(report_path, "returned")
    assert_hits(returned)
    calls = assert_calls(returned, ["GetLastError", "GetLastError"])
    assert all(row["module"].lower() == "kernel32.dll" for row in calls), calls
    assert all(row["kind"] == "thunk" and row["resolved"] and not row["unimplemented"] for row in calls), calls
    assert all(row["caller_function"] == IMAGE_BASE + WORKER_RVA for row in calls), calls
    assert returned["thunk_call_count"] == 2, returned
    assert not returned["recomp_lookup_misses"], returned
    assert not returned["thunk_calls_truncated"], returned
    first = returned["bring_up_queue"][0]
    assert first["kind"] == "function" and first["address"] == IMAGE_BASE + WORKER_RVA, first

    result = invoke(program, root, 0, "--coverage-dump")
    assert result.returncode == 0, result
    assert_hits(read_report(default_report, "returned"))

    result = invoke(program, root, 0, "--trap-limit", "0")
    assert result.returncode and re.search(r"trap.limit", result.stderr, re.IGNORECASE), result
    trapped = read_report(default_report, "trap_limit")
    assert_hits(trapped, worker_count=1)
    assert_calls(trapped, [])
    assert trapped["thunk_call_count"] == 0 and trapped["next_thunk"]["symbol"] == "GetLastError", trapped

    result = invoke(program, root, 1, "--trap-limit", "2", "--coverage-dump", report_path)
    assert result.returncode and re.search(r"trap.limit", result.stderr, re.IGNORECASE), result
    trapped = read_report(report_path, "trap_limit")
    assert_hits(trapped)
    assert_calls(trapped, ["GetLastError", "GetLastError"])
    assert trapped["thunk_call_count"] == 2 and trapped["next_thunk"]["symbol"] == "Direct3DCreate9", trapped
    assert trapped["bring_up_queue"][0]["kind"] == "next_thunk", trapped

    result = invoke(program, root, 0, "--trap-limit", "2", "--coverage-dump", report_path)
    assert result.returncode == 0 and f"EAX=0x{RETURN_VALUE:08X}" in result.stdout, result
    assert_calls(read_report(report_path, "returned"), ["GetLastError", "GetLastError"])

    result = invoke(program, root, 1, "--coverage-dump", report_path)
    assert result.returncode and "Direct3DCreate9" in result.stderr, result
    unknown = read_report(report_path, "unimplemented_import")
    calls = assert_calls(unknown, ["GetLastError", "GetLastError", "Direct3DCreate9"])
    d3d = calls[-1]
    assert d3d["module"].lower() == "d3d9.dll" and d3d["kind"] == "d3d" and d3d["unimplemented"], d3d
    assert d3d["caller_function"] == IMAGE_BASE + TEXT_RVA and d3d["iat_rva"] == FIXTURE_IAT, d3d
    first = unknown["bring_up_queue"][0]
    assert first["kind"] == "unimplemented_import" and first["symbol"] == "Direct3DCreate9", first
    fault = unknown["fault"]
    assert fault["thunk"]["symbol"] == "Direct3DCreate9" and fault["eip"] == d3d["address"], fault
    assert set(fault["gpr"]) == {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"}, fault
    assert (fault["gpr"]["eax"], fault["gpr"]["esp"]) == (fault["eax"], fault["esp"]), fault
    assert unknown["recent_calls"][-1]["address"] == d3d["address"], unknown["recent_calls"]

    result = invoke(program, root, 2, "--coverage-dump", report_path)
    assert result.returncode and re.search(r"lookup|lifted block", result.stderr, re.IGNORECASE), result
    missing = read_report(report_path, "lookup_miss")
    assert_hits(missing)
    misses = missing["recomp_lookup_misses"]
    assert len(misses) == 1 and misses[0]["address"] == IMAGE_BASE + UNCOVERED_RVA, misses
    assert misses[0]["hits"] == 1 and misses[0]["caller_function"] == IMAGE_BASE + TEXT_RVA, misses
    first = missing["bring_up_queue"][0]
    assert first["kind"] == "lookup_miss" and first["address"] == IMAGE_BASE + UNCOVERED_RVA, first

    result = invoke(program, root, 3, "--coverage-dump", report_path)
    assert result.returncode == 0, result
    looped = read_report(report_path, "returned")
    assert_hits(looped, worker_count=302)
    assert_calls(looped, ["GetLastError"] * 256)
    assert looped["thunk_call_count"] == 302 and looped["thunk_calls_truncated"], looped
    assert len(looped["recent_calls"]) == 32 and all(row["kind"] == "call" for row in looped["recent_calls"])
    assert all(row["call_site"] != IMAGE_BASE + TEXT_RVA for row in looped["recent_calls"])

    result = invoke(program, root, 3, "--step-limit", "128", "--coverage-dump", report_path)
    assert result.returncode and "dispatch step limit" in result.stderr, result
    stopped = read_report(report_path, "step_limit")
    assert len(stopped["recent_calls"]) == 32, stopped["recent_calls"]
    assert stopped["fault"]["location"]["address"] == stopped["fault"]["eip"], stopped["fault"]
    assert stopped["fault"]["gpr"]["ecx"] < 300, stopped["fault"]

    result = invoke(program, root, 4, "--coverage-dump", report_path)
    assert result.returncode == 0 and f"EAX=0x{RETURN_VALUE:08X}" in result.stdout, result
    ranked = read_report(report_path, "returned")
    calls = assert_calls(ranked, ["GetLastError"] * 7)
    expected_callers = [WORKER_RVA, WORKER_RVA, TIED_WORKER, HOT_WORKER, HOT_WORKER, TIED_WORKER, HOT_WORKER]
    assert [row["caller_function"] - IMAGE_BASE for row in calls] == expected_callers, calls
    queue = ranked["bring_up_queue"]
    assert [(row["kind"], row["rva"], row["bridge_calls"], row["hits"]) for row in queue] == [
        ("function", HOT_WORKER, 3, 3), ("function", WORKER_RVA, 2, 2),
        ("function", TIED_WORKER, 2, 2), ("function", TEXT_RVA, 0, 1),
    ], queue

    result = invoke(program, root, 4, "--trap-limit", "6", "--coverage-dump", report_path)
    assert result.returncode and re.search(r"trap.limit", result.stderr, re.IGNORECASE), result
    ranked = read_report(report_path, "trap_limit")
    calls = assert_calls(ranked, ["GetLastError"] * 6)
    assert [row["caller_function"] - IMAGE_BASE for row in calls] == expected_callers[:-1], calls
    first = ranked["bring_up_queue"][0]
    assert (first["kind"], first["caller_function"], first["hits"]) == (
        "next_thunk", IMAGE_BASE + HOT_WORKER, 0), first

    result = invoke(program, root, 0, "--step-limit", "0")
    assert result.returncode and "--step-limit must be positive" in result.stderr, result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("--work-dir", type=Path, help="Parent directory for generated builds")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pirates-coverage-", dir=options.work_dir) as folder:
        verify(options.tool.resolve(), Path(folder))
    print("PASS: linked function coverage, lookup misses, thunk and D3D traces, and trap limits")


if __name__ == "__main__":
    main()
