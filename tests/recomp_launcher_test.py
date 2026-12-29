import contextlib
import importlib.util
import io
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from unittest.mock import call, patch


def write_fixture(path, target):
    if target == "windows-x64":
        raw_offset = 0x200
        data = bytearray(raw_offset + 8)
        data[:2] = b"MZ"
        struct.pack_into("<I", data, 60, 64)
        struct.pack_into("<4sHHIIIHHH", data, 64, b"PE\0\0", 0x8664, 1, 0, 0, 0, 112, 2, 0x20B)
        struct.pack_into("<I", data, 64 + 24 + 16, 0x1000)
        section = 64 + 24 + 112
        struct.pack_into("<8sIIII", data, section, b".text", 4, 0x1000, 8, raw_offset)
        struct.pack_into("<I", data, section + 36, 0x60000020)
    else:
        data = bytearray(64 + 56 + 8)
        data[:7] = b"\x7fELF\x02\x01\x01"
        struct.pack_into("<HHIQQ", data, 16, 3, 62, 1, 0x1000, 64)
        struct.pack_into("<HHH", data, 52, 64, 56, 1)
        struct.pack_into("<II6Q", data, 64, 1, 5, 120, 0x1000, 0, 8, 16, 1)
    path.write_bytes(data)
    path.chmod(0o755)


def exercise_preflight(launcher, manifest, binary, data_dir, target):
    cwd = manifest.parent
    probe = cwd / "Vulkan smoke"
    write_fixture(probe, target)
    runtime_command = [str(binary), "--data-dir", str(data_dir), "--arg", "42"]
    runtime_call, probe_call = [*runtime_command, "--help"], [str(probe)]
    subprocess_options = dict(cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                              errors="replace", timeout=15, check=False)
    runtime_ok = subprocess.CompletedProcess(runtime_call, 0, "Usage: lifted-program [--arg UINT32]\n", "")
    probe_ok = subprocess.CompletedProcess(
        probe_call, 0, "PASS: 64-bit Vulkan 1.3 queue submission and readback on Fixture GPU\n", "")
    flags = ["--runtime-config", "--vulkan-probe", str(probe)]

    with patch.object(launcher, "host_target", return_value=target), patch.object(launcher.subprocess, "run") as run:
        run.side_effect = [runtime_ok, probe_ok]
        with contextlib.redirect_stdout(io.StringIO()) as output:
            assert launcher.main(["preflight", str(manifest), *flags]) == 0
        assert "Runtime configuration accepted" in output.getvalue()
        assert "Fixture GPU" in output.getvalue()
        assert run.call_args_list == [call(runtime_call, **subprocess_options), call(probe_call, **subprocess_options)]

        run.reset_mock()
        run.side_effect = [runtime_ok, probe_ok, subprocess.CompletedProcess(runtime_command, 7)]
        with contextlib.redirect_stdout(io.StringIO()):
            assert launcher.main(["run", str(manifest), *flags]) == 7
        assert run.call_args_list == [call(runtime_call, **subprocess_options), call(probe_call, **subprocess_options),
                                      call(runtime_command, cwd=cwd, check=False)]

    runtime_invalid = subprocess.CompletedProcess(runtime_call, 2, "", "Unknown runtime option")
    probe_unsupported = subprocess.CompletedProcess(probe_call, 1, "", "Vulkan 1.3 or newer loader required")
    wrong_tool = subprocess.CompletedProcess(probe_call, 0, "Success from a different executable", "")
    for results, expected, count in (
        ([runtime_invalid], "runtime configuration check failed (exit 2): Unknown runtime option", 1),
        ([runtime_ok, probe_unsupported], "Vulkan 1.3 or newer loader required", 2),
        ([runtime_ok, wrong_tool], "Vulkan preflight returned an unrecognized result", 2),
        ([runtime_ok, subprocess.TimeoutExpired(probe_call, 15)], "Vulkan preflight timed out", 2),
        ([runtime_ok, OSError("driver failed to start")], "could not start Vulkan preflight", 2),
    ):
        with patch.object(launcher, "host_target", return_value=target), patch.object(launcher.subprocess, "run") as run:
            run.side_effect = results
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as error:
                assert launcher.main(["run", str(manifest), *flags]) == 1
            assert expected in error.getvalue(), error.getvalue()
            assert run.call_count == count

    foreign_target = "linux-x64" if target == "windows-x64" else "windows-x64"
    write_fixture(probe, foreign_target)
    missing = cwd / "missing probe"
    for host, path, expected in (
        (target, binary, "choose a separate PiratesVulkanSmoke executable"),
        (target, probe, "Vulkan probe architecture does not match"),
        (target, missing, "missing binary"),
        (foreign_target, probe, "this host cannot run"),
    ):
        with patch.object(launcher, "host_target", return_value=host), patch.object(launcher.subprocess, "run") as run:
            with contextlib.redirect_stderr(io.StringIO()) as error:
                assert launcher.main(["preflight", str(manifest), "--vulkan-probe", str(path)]) == 1
            assert expected in error.getvalue(), error.getvalue()
            run.assert_not_called()


def exercise(script, launcher, parent, target):
    package = parent / f"package {target}"
    package.mkdir()
    data_dir = package / "external data"
    (data_dir / "empty").mkdir(parents=True)
    required = data_dir / "asset with spaces.bin"
    required.write_bytes(b"fixture")
    binary = package / "binary with spaces"
    write_fixture(binary, target)
    manifest = package / "launch.json"

    def cli(*arguments, cwd=parent, expect=0, message=None):
        result = subprocess.run([sys.executable, "-B", str(script), *map(str, arguments)],
                                cwd=cwd, text=True, capture_output=True, check=False)
        assert result.returncode == expect, result.stdout + result.stderr
        if message:
            assert message in result.stderr, result.stderr

    emit_options = ["--binary", binary, "--data-dir", data_dir, "--require", required.name,
                    "--require-dir", "empty", "--", "--arg", "42"]
    cli("emit", manifest, *emit_options)
    cli("emit", package / "second.json", *emit_options)
    cli("emit", manifest, *emit_options, expect=1)
    original = manifest.read_bytes()
    assert original == (package / "second.json").read_bytes()
    assert b"\r\n" not in original
    document = json.loads(original)
    assert document["binary"]["path"] == binary.name
    assert document["data_dir"] == data_dir.name
    cli("validate", manifest)
    exercise_preflight(launcher, manifest, binary, data_dir, target)

    with patch.object(launcher, "host_target", return_value=target), patch.object(launcher.subprocess, "run") as run:
        run.return_value.returncode = 42
        assert launcher.main(["run", str(manifest)]) == 42
        run.assert_called_once_with([str(binary), "--data-dir", str(data_dir), "--arg", "42"],
                                    cwd=package, check=False)
    if target == "linux-x64":
        with patch.object(launcher, "host_target", return_value=target), patch.object(launcher.subprocess, "run") as run:
            run.return_value.returncode = -15
            with contextlib.redirect_stderr(io.StringIO()) as error:
                assert launcher.main(["run", str(manifest)]) == 143
            assert "terminated by signal 15" in error.getvalue()

    required.unlink()
    cli("validate", manifest, expect=1, message="missing required data file")
    with patch.object(launcher, "host_target", return_value=target), patch.object(launcher.subprocess, "run") as run:
        with contextlib.redirect_stderr(io.StringIO()):
            assert launcher.main(["run", str(manifest)]) == 1
        run.assert_not_called()
    required.write_bytes(b"changed")
    cli("validate", manifest, expect=1, message="SHA-256 mismatch")
    required.write_bytes(b"fixture")

    (data_dir / "empty").rmdir()
    cli("validate", manifest, expect=1, message="missing required data directory")
    (data_dir / "empty").mkdir()
    write_fixture(binary, "linux-x64" if target == "windows-x64" else "windows-x64")
    cli("validate", manifest, expect=1, message="binary architecture does not match")
    write_fixture(binary, target)

    document["required_data"][0]["path"] = "../unvalidated.bin"
    manifest.write_text(json.dumps(document), encoding="utf-8")
    cli("validate", manifest, expect=1, message="required data path must be relative")
    manifest.write_bytes(original)
    external = parent / "external.bin"
    external.write_bytes(b"fixture")
    required.unlink()
    try:
        required.symlink_to(external)
    except (NotImplementedError, OSError):
        required.write_bytes(b"fixture")
    else:
        cli("validate", manifest, expect=1, message="required data path escapes data_dir")
        required.unlink()
        required.write_bytes(b"fixture")

    relocated = parent / f"relocated {target}"
    shutil.move(package, relocated)
    cli("validate", relocated / manifest.name)
    if target != launcher.host_target():
        cli("run", relocated / manifest.name, expect=1, message="this host cannot run")


def exercise_image_bounds(launcher, parent):
    fixture = parent / "image"
    for target, invalid_fields, truncated_lengths in (
        ("windows-x64", (
            ("<I", 60, 0xFFFFFFFF),        # e_lfanew past the file
            ("<H", 68, 0x014C),            # x86 machine
            ("<H", 84, 24),                # incomplete optional header
            ("<H", 86, 0x2002),            # DLL
            ("<I", 104, 0),                # missing entry point
            ("<I", 104, 0x1004),           # entry in file padding beyond the virtual section
            ("<I", 220, 0x1000),           # raw section data beyond the file
            ("<I", 220, 0),                # raw section overlaps the headers
            ("<I", 236, 0x40000040),       # section is not executable
        ), (48, 88, 228, 512, 519)),
        ("linux-x64", (
            ("<H", 16, 4),                 # core dump
            ("<H", 18, 183),               # AArch64
            ("<H", 54, 16),                # incomplete program header
            ("<Q", 24, 0),                 # missing entry point
            ("<Q", 24, 0x1008),            # entry in zero-filled memory beyond file data
            ("<Q", 32, 0xFFFFFFFFFFFFFFFF),  # program header table beyond the file
            ("<I", 64, 3),                 # no loadable segment
            ("<I", 68, 4),                 # segment is not executable
            ("<Q", 72, 121),               # segment data extends beyond the file
            ("<Q", 104, 7),                # file data exceeds segment memory
        ), (48, 64, 119, 120, 127)),
    ):
        write_fixture(fixture, target)
        original = fixture.read_bytes()
        assert launcher.executable_target(fixture) == target
        if target == "linux-x64":
            # Legacy ET_EXEC binaries and newer position-independent launches are both executable.
            executable = bytearray(original)
            struct.pack_into("<H", executable, 16, 2)
            fixture.write_bytes(executable)
            assert launcher.executable_target(fixture) == target

        def expect_invalid(data):
            fixture.write_bytes(data)
            try:
                launcher.executable_target(fixture)
            except launcher.ManifestError as error:
                assert "not a Windows x64 or Linux x64 executable" in str(error), error
            else:
                raise AssertionError(f"Invalid {target} image was accepted")

        for encoding, offset, value in invalid_fields:
            changed = bytearray(original)
            struct.pack_into(encoding, changed, offset, value)
            expect_invalid(changed)
        for length in truncated_lengths:
            expect_invalid(original[:length])


def exercise_console_inputs(script, launcher, parent, target):
    package = parent / "console package"
    package.mkdir()
    dumps = parent / "local console inputs"
    (dumps / "Xbox media").mkdir(parents=True)
    xbox = dumps / "Xbox media" / "sample.XBE"
    wii = dumps / "sample.dol"
    xbox.write_bytes(b"synthetic xbox input")
    wii_bytes = b"synthetic wii input"
    wii.write_bytes(wii_bytes)
    binary = package / "runtime"
    write_fixture(binary, target)
    manifest = package / "launch.json"
    xbox_name = xbox.relative_to(dumps).as_posix()
    xbox_digest, wii_digest = launcher.sha256(xbox), launcher.sha256(wii)

    def cli(*args, expect=0, message=None):
        result = subprocess.run([sys.executable, "-B", str(script), *map(str, args)],
                                cwd=parent, capture_output=True, text=True, check=False)
        assert result.returncode == expect, result.stdout + result.stderr
        if message:
            assert message in result.stderr, result.stderr

    base = ["--binary", binary, "--data-dir", package]
    root = ["--console-root", dumps]
    xb = ["--console-input", "xbox", xbox_name, xbox_digest.upper()]
    wi = ["--console-input", "wii", wii.name, wii_digest]
    cli("emit", manifest, *base, *root, *xb, *wi)
    repeat = package / "repeat.json"
    cli("emit", repeat, *base, *root, *wi, *xb)
    original = manifest.read_bytes()
    assert repeat.read_bytes() == original
    doc = json.loads(original)
    assert doc["version"] == 2 and doc["console_root"] == "../local console inputs"
    assert doc["console_dumps"] == [
        {"platform": "wii", "path": wii.name, "sha256": wii_digest},
        {"platform": "xbox", "path": xbox_name, "sha256": xbox_digest},
    ]
    assert set(package.iterdir()) == {binary, manifest, repeat}
    cli("validate", manifest)

    with patch.object(launcher, "host_target", return_value=target), patch.object(launcher.subprocess, "run") as run:
        run.return_value.returncode = 0
        assert launcher.main(["run", str(manifest)]) == 0
        run.assert_called_once_with([str(binary), "--data-dir", str(package)], cwd=package, check=False)
        run.reset_mock()
        wii.write_bytes(b"changed after emit")
        with contextlib.redirect_stderr(io.StringIO()) as error:
            assert launcher.main(["run", str(manifest)]) == 1
        assert "SHA-256 mismatch for wii console dump" in error.getvalue()
        run.assert_not_called()
    wii.write_bytes(wii_bytes)

    invalid = package / "invalid.json"
    for args, error in (
        (xb, "--console-root and at least one --console-input"),
        (root, "--console-root and at least one --console-input"),
        ([*root, *xb, *xb], "duplicate console dump platform"),
        ([*root, *xb[:-1], "bad hash"], "invalid SHA-256"),
        ([*root, *xb[:-1], "0" * 64], "SHA-256 mismatch for xbox"),
        ([*root, "--console-input", "wii", xbox_name, xbox_digest], "unexpected file extension"),
        ([*root, "--console-input", "wii", "../outside.dol", wii_digest], "must be relative to console_root"),
    ):
        cli("emit", invalid, *base, *args, expect=1, message=error)
        assert not invalid.exists()

    doc["version"] = 1
    manifest.write_text(json.dumps(doc), encoding="utf-8")
    cli("validate", manifest, expect=1, message="manifest must contain exactly")
    manifest.write_bytes(original)
    wii.unlink()
    cli("validate", manifest, expect=1, message="missing console dump file")
    escaped = parent / "outside.dol"
    escaped.write_bytes(wii_bytes)
    try:
        wii.symlink_to(escaped)
    except (NotImplementedError, OSError):
        pass
    else:
        cli("validate", manifest, expect=1, message="console dump path escapes console_root")
        wii.unlink()
    wii.write_bytes(wii_bytes)
    cli("validate", manifest)


def main():
    script = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).parent.parent / "tools/recomp_launcher.py"
    script = script.resolve()
    spec = importlib.util.spec_from_file_location("recomp_launcher", script)
    launcher = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(launcher)
    native = launcher.host_target()
    if native:
        assert launcher.executable_target(Path(sys.executable).resolve()) == native
    with tempfile.TemporaryDirectory(prefix="pirates-launcher-") as temporary:
        parent = Path(temporary).resolve()
        exercise_image_bounds(launcher, parent)
        for target in ("windows-x64", "linux-x64"):
            exercise(script, launcher, parent, target)
        exercise_console_inputs(script, launcher, parent, native or "windows-x64")
    print("Validated reproducible Windows and Linux launch bundles, host checks, and preboot failures.")


if __name__ == "__main__":
    main()
