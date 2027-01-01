"""Exercise patch manifests and selective MSVC rebuilds on an original PE32 fixture."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

from pe32_diagnostic_test import IMAGE_BASE, RELOC_RVA, TEXT_RAW, TEXT_RVA, fixture


def make_target(path):
    fixture(path)
    image = bytearray(path.read_bytes())
    nt, = struct.unpack_from("<I", image, 0x3C)
    struct.pack_into("<II", image, nt + 24 + 96 + 5 * 8, 0, 0)
    image[TEXT_RAW:TEXT_RAW + 0x200] = b"\xcc" * 0x200
    call = b"\xe8" + struct.pack("<i", 0x40 - 5)
    jump = b"\xff\x24\x8d" + struct.pack("<I", IMAGE_BASE + RELOC_RVA + 0x80)
    entry = call + b"\x83\xc0\x20\x8b\x4c\x24\x04" + jump
    image[TEXT_RAW:TEXT_RAW + len(entry)] = entry
    image[TEXT_RAW + 0x40] = 0xC3
    image[TEXT_RAW + 0x60:TEXT_RAW + 0x64] = b"\x83\xc0\x01\xc3"
    image[TEXT_RAW + 0x70:TEXT_RAW + 0x78] = b"\xd9\xe8\xdd\xd8\x83\xc0\x02\xc3"
    path.write_bytes(image)


def write_toml(path, *, alias="dispatch_fixture", patch="03"):
    path.write_text(f'''entry = "{alias}"

[symbols]
"0x1000" = "{alias}"

[replacements."0x1040"]
body = "replacement body.inc"
stack_bytes = 0

[jump_tables."0x100c"]
targets = [0x1060, "0x1070"]

[[patches]]
rva = 0x1005
nop = 3

[[patches]]
rva = "0x1062"
bytes = "{patch}"
''', encoding="utf-8")


def objects(directory):
    files = {path.name: path.stat().st_mtime_ns for path in directory.rglob("*.obj")}
    assert "bootstrap.obj" in files and len(files) > 5, files
    return files


def rebuild(directory):
    subprocess.run(["cmake", "--build", directory, "--config", "Release"], check=True, timeout=180)


def changed_objects(directory, previous):
    current = objects(directory)
    assert current.keys() == previous.keys(), (current.keys(), previous.keys())
    return {name for name, timestamp in current.items() if timestamp != previous[name]}, current


def run(program, index, eax):
    result = subprocess.run([program, "--arg", str(index)], capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    assert f"EAX=0x{eax:08X}" in result.stdout, result.stdout


def compare_generated(first, second):
    # Check reusable output while holding the inputs and replacement-body path fixed.
    # The CMake wrapper embeds tool/SDK/input paths and the generation stamp tracks mtime.
    def hashes(directory):
        return {
            path.name: hashlib.sha256(path.read_bytes()).digest()
            for path in directory.iterdir()
            if path.suffix in {".cpp", ".hpp"} or path.name in {"sources.cmake", "symbols.json"}
        }

    original = hashes(first)
    repeat = hashes(second)
    assert {"bootstrap.cpp", "lifted_program.hpp", "sources.cmake", "symbols.json"} <= original.keys()
    assert original.keys() == repeat.keys(), sorted(original.keys() ^ repeat.keys())
    changed = sorted(name for name in original if original[name] != repeat[name])
    assert not changed, f"Generated files differ: {changed}"
    return len(original)


def verify_clean_emission(tool, target, manifest, root):
    command = [tool, target, "--manifest", manifest, "--shard-size", "1", "--emit-only"]
    outputs = [root / "clean emit", root / "second clean output"]
    for output in outputs:
        subprocess.run([*command, "--build-dir", output], check=True, timeout=30)
    count = compare_generated(*(output / "generated" for output in outputs))
    print(f"PASS: {count} generated source and symbol files matched across clean output directories")


def verify_private_header_refresh(root, sdk, generated, binary):
    origin_source = root / "SDK origin source"
    origin_build = root / "SDK origin build"
    shutil.copytree(sdk / "include", origin_source)
    abi_headers = ("win32_thunks.hpp", "win32_d3d9.hpp", "win32_presenter.hpp")
    headers = [origin_source / name for name in abi_headers]
    for header in headers:
        header.write_text("// Original fixture for an internal SDK ABI header.\n", encoding="utf-8")
    refresh_log = origin_build / "refreshes.txt"
    (origin_source / "record-refresh.cmake").write_text(
        'if(NOT "$ENV{MSBUILDDISABLENODEREUSE}" STREQUAL "1")\n'
        '    message(FATAL_ERROR "The nested SDK build did not disable MSBuild node reuse")\n'
        'endif()\n'
        'file(LOCK "${log}.active" GUARD PROCESS TIMEOUT 0 RESULT_VARIABLE entered)\n'
        'if(NOT entered STREQUAL "0")\n'
        '    message(FATAL_ERROR "Two SDK refreshes entered the origin concurrently")\n'
        'endif()\n'
        'execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 0.25 COMMAND_ERROR_IS_FATAL ANY)\n'
        'file(APPEND "${log}" "refresh\\n")\n',
        encoding="utf-8",
    )
    (origin_source / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(FakeSdk LANGUAGES NONE)\n"
        "add_custom_target(PiratesX86RecompSdk\n"
        f'    COMMAND "${{CMAKE_COMMAND}}" "-Dlog={refresh_log.as_posix()}"\n'
        '        -P "${CMAKE_CURRENT_SOURCE_DIR}/record-refresh.cmake" VERBATIM)\n',
        encoding="utf-8",
    )
    (sdk / "origin.cmake").write_text(
        f'set(X86RECOMP_ORIGIN_BUILD "{origin_build.as_posix()}")\n'
        f'set(X86RECOMP_ORIGIN_SOURCE "{origin_source.as_posix()}")\n'
        f'set(X86RECOMP_ORIGIN_SDK "{sdk.as_posix()}")\n',
        encoding="utf-8",
    )
    generator = ["-G", "Visual Studio 17 2022", "-A", "x64"]
    subprocess.run(["cmake", "-S", origin_source, "-B", origin_build, *generator], check=True, timeout=60)
    consumers = [binary, root / "parallel SDK consumer"]
    for consumer in consumers:
        subprocess.run(["cmake", "-S", generated, "-B", consumer, *generator], check=True, timeout=60)
    outer_env = dict(os.environ)
    outer_env.pop("MSBUILDDISABLENODEREUSE", None)

    def refresh(consumer):
        subprocess.run(["cmake", "--build", consumer, "--config", "Release", "--target", "refresh_recomp_sdk"],
                       env=outer_env, check=True, timeout=60)
        return (consumer / "x86recomp-sdk-refresh.stamp").stat().st_mtime_ns

    with ThreadPoolExecutor(max_workers=len(consumers)) as workers:
        before, parallel_stamp = workers.map(refresh, consumers)
    assert refresh_log.read_text(encoding="utf-8").splitlines() == ["refresh", "refresh"]
    assert refresh(binary) == before and refresh(consumers[1]) == parallel_stamp, "No-op builds refreshed the SDK"
    assert refresh_log.read_text(encoding="utf-8").splitlines() == ["refresh", "refresh"]
    print("PASS: parallel generated SDK refreshes serialized with node reuse disabled only for nested builds")
    for header in headers:
        with header.open("a", encoding="utf-8") as out:
            out.write("// Changed internal ABI header.\n")
        after = refresh(binary)
        assert after > before, f"{header.name} did not refresh the SDK"
        before = after
    print("PASS: in-tree thunk, D3D9 and presenter ABI header edits refreshed the generated SDK")


def verify(tool, root):
    # Refreshing this copied SDK must never rebuild or overwrite the original SDK.
    portable = root / "tool"
    portable.mkdir()
    sdk = portable / "x86recomp-sdk"
    shutil.copytree(tool.parent / sdk.name, sdk)
    tool = Path(shutil.copy2(tool, portable))
    target = root / "fixture.exe"
    make_target(target)
    original = target.read_bytes()
    manifest = root / "patches.toml"
    body = root / "replacement body.inc"
    body.write_text("ctx.gpr[0] = 40u;\n", encoding="utf-8")
    write_toml(manifest)
    verify_clean_emission(tool, target, manifest, root)
    output = root / "transformed"
    command = [tool, target, "--manifest", manifest, "--build-dir", output, "--shard-size", "1"]
    subprocess.run(command, check=True, timeout=240)
    program, binary = output / "recompiled.exe", output / "build"
    run(program, 0, 43)
    run(program, 1, 42)
    failed_jump = subprocess.run([program, "--arg", "2"], capture_output=True, text=True, timeout=30)
    assert failed_jump.returncode and re.search(r"jump table|jump-table", failed_jump.stderr, re.IGNORECASE), failed_jump
    assert target.read_bytes() == original

    generated = output / "generated"
    symbols = json.loads((generated / "symbols.json").read_text(encoding="utf-8"))
    assert {"name": "dispatch_fixture", "rva": TEXT_RVA, "va": IMAGE_BASE + TEXT_RVA} in symbols, symbols
    replacement_source = (generated / "lift_override_00001040.cpp").read_text(encoding="utf-8")
    assert "lift_warnings_" not in replacement_source, replacement_source
    replacement_obj = "lift_override_00001040.obj"
    x87_sources = [path for path in generated.glob("lift_*.cpp")
                   if '#include "x86_x87.hpp"' in path.read_text(encoding="utf-8")]
    assert len(x87_sources) == 1, x87_sources
    x87_obj = x87_sources[0].with_suffix(".obj").name
    previous = objects(binary)

    executable_time = program.stat().st_mtime_ns
    rebuild(binary)
    changed, previous = changed_objects(binary, previous)
    assert not changed, changed
    # MSBuild's file tracker may omit linker output under %TEMP% (MSB8029).
    windows_temp = os.environ.get("TEMP")
    if not windows_temp or not binary.resolve().is_relative_to(Path(windows_temp).resolve()):
        assert program.stat().st_mtime_ns == executable_time, "An unchanged build relinked"

    body.write_text("ctx.gpr[0] = 41u;\n", encoding="utf-8")
    rebuild(binary)
    run(program, 0, 44)
    changed, previous = changed_objects(binary, previous)
    assert changed == {replacement_obj}, changed

    write_toml(manifest, alias="renamed_fixture")
    rebuild(binary)
    changed, previous = changed_objects(binary, previous)
    assert not changed, changed
    assert "renamed_fixture" in (generated / "symbols.json").read_text(encoding="utf-8")

    write_toml(manifest, alias="renamed_fixture", patch="04")
    rebuild(binary)
    run(program, 0, 45)
    changed, previous = changed_objects(binary, previous)
    code_changes = {name for name in changed if re.fullmatch(r"lift_\d+\.obj", name)}
    assert len(code_changes) == 1 and x87_obj not in code_changes, changed
    assert all(name.startswith("lift_data_leaf_") for name in changed - code_changes), changed

    executable_time = program.stat().st_mtime_ns
    with (sdk / "include" / "x86_x87.hpp").open("a", encoding="utf-8") as header:
        header.write("\n// Scoped rebuild test.\n")
    rebuild(binary)
    changed, _ = changed_objects(binary, previous)
    assert changed == {x87_obj}, changed
    assert program.stat().st_mtime_ns != executable_time, "Runtime header change did not relink the executable"
    run(program, 0, 45)

    json_manifest = root / "patches.json"
    equivalent = {
        "entry": "renamed_fixture", "symbols": {"0x1000": "renamed_fixture"},
        "replacements": {"0x1040": {"body": body.name, "stack_bytes": 0}},
        "jump_tables": {"0x100c": {"targets": [0x1060, "0x1070"]}},
        "patches": [{"rva": 0x1005, "nop": 3}, {"rva": "0x1062", "bytes": "04"}],
    }
    json_manifest.write_text(json.dumps(equivalent), encoding="utf-8")
    json_output = root / "json output"
    json_command = [tool, target, "--manifest", json_manifest, "--shard-size", "1", "--emit-only"]
    subprocess.run([*json_command, "--build-dir", json_output], check=True, timeout=30)
    compare_generated(generated, json_output / "generated")

    equivalent["symbols"]["0x1040"] = "renamed_fixture"
    json_manifest.write_text(json.dumps(equivalent), encoding="utf-8")
    collision_output = root / "duplicate label"
    result = subprocess.run([*json_command, "--build-dir", collision_output], capture_output=True, text=True, timeout=30)
    assert result.returncode and "symbol names must be nonempty and unique" in result.stderr, result
    assert not collision_output.exists()
    del equivalent["symbols"]["0x1040"]

    equivalent["patches"].append({"rva": "0x1006", "bytes": "90"})
    json_manifest.write_text(json.dumps(equivalent), encoding="utf-8")
    invalid_output = root / "overlap"
    result = subprocess.run([*json_command, "--build-dir", invalid_output], capture_output=True, text=True, timeout=30)
    assert result.returncode and "overlapping" in result.stderr, result
    assert not invalid_output.exists()
    verify_private_header_refresh(root, sdk, output / "generated", binary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    options = parser.parse_args()
    # Not in %TEMP%: MSBuild doesn't keep track of files there (MSB8029), and a build with nothing to do builds again.
    outside = os.environ.get("RUNNER_TEMP") or options.tool.resolve().parent
    with tempfile.TemporaryDirectory(prefix="pirates-manifest-", dir=outside) as folder:
        verify(options.tool.resolve(), Path(folder))
    print("PASS: JSON/TOML manifests, replacements, byte patches, jump overrides, and selective rebuilds")


if __name__ == "__main__":
    main()
