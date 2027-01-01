#!/usr/bin/env python3
"""Emit, validate, and run a native x64 recompilation launch manifest."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import struct
import subprocess
import sys


CONSOLE_EXTENSIONS = {
    "xbox": {".xbe", ".iso", ".xiso"},
    "wii": {".dol", ".iso", ".wbfs"},
}


class ManifestError(ValueError):
    pass


def is_windows_x64(stream, size, header):
    pe_offset, = struct.unpack_from("<I", header, 60)
    if not 64 <= pe_offset <= size - 24:
        return False

    stream.seek(pe_offset)
    header = stream.read(24)
    if len(header) != 24:
        return False
    signature, machine, sections, _, _, _, optional_size, flags = struct.unpack("<4sHHIIIHH", header)
    if (signature != b"PE\0\0" or machine != 0x8664 or not sections or optional_size < 112
            or not flags & 0x0002 or flags & 0x2000):
        return False
    sections_end = pe_offset + 24 + optional_size + sections * 40
    if sections_end > size:
        return False

    optional = stream.read(optional_size)
    if len(optional) != optional_size or struct.unpack_from("<H", optional)[0] != 0x20B:
        return False
    entry, = struct.unpack_from("<I", optional, 16)
    if not entry:
        return False

    for _ in range(sections):
        section = stream.read(40)
        if len(section) != 40:
            return False
        virtual_size, address, file_size, file_offset = struct.unpack_from("<4I", section, 8)
        characteristics, = struct.unpack_from("<I", section, 36)
        if (characteristics & 0x20000000 and 0 <= entry - address < min(virtual_size or file_size, file_size)
                and sections_end <= file_offset <= size - file_size):
            return True
    return False


def is_linux_x64(stream, size, header):
    kind, machine, version, entry, table = struct.unpack_from("<HHIQQ", header, 16)
    header_size, entry_size, entries = struct.unpack_from("<HHH", header, 52)
    if (kind not in (2, 3) or machine != 62 or version != 1 or not entry
            or header_size != 64 or entry_size != 56 or not entries or table < header_size
            or table + entry_size * entries > size):
        return False

    stream.seek(table)
    for _ in range(entries):
        segment = stream.read(entry_size)
        if len(segment) != entry_size:
            return False
        kind, flags, offset, address, _, file_size, memory_size, _ = struct.unpack("<II6Q", segment)
        if (kind == 1 and flags & 1 and file_size <= memory_size
                and 0 <= entry - address < file_size and offset <= size - file_size):
            return True
    return False


def read_x64_target(binary):
    with binary.open("rb") as stream:
        header = stream.read(64)
        if len(header) == 64:
            size = os.fstat(stream.fileno()).st_size
            if header.startswith(b"MZ") and is_windows_x64(stream, size, header):
                return "windows-x64"
            if header.startswith(b"\x7fELF\x02\x01\x01") and is_linux_x64(stream, size, header):
                return "linux-x64"
    raise ManifestError(f"binary is not a Windows x64 or Linux x64 executable: {binary}")


def executable_target(binary):
    if not binary.is_file():
        raise ManifestError(f"missing binary: {binary}")
    target = read_x64_target(binary)
    if target == "linux-x64" and sys.platform.startswith("linux") and not os.access(binary, os.X_OK):
        raise ManifestError(f"binary is not executable: {binary}")
    return target


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def string(value, field):
    if not isinstance(value, str) or not value or "\0" in value:
        raise ManifestError(f"{field} must be a nonempty string without NUL")
    return value


def require_fields(value, fields, field):
    if not isinstance(value, dict) or value.keys() != fields:
        raise ManifestError(f"{field} must contain exactly these fields: {', '.join(sorted(fields))}")
    return value


def reject_duplicate_fields(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ManifestError(f"duplicate manifest field: {key}")
        result[key] = value
    return result


def required_path(root, value, kind, *, field="required data", root_field="data_dir"):
    name = string(value, f"{field} path")
    # The manifest uses portable relative paths within the canonical data directory.
    if "\\" in name or ":" in name or any(part in ("", ".", "..") for part in name.split("/")):
        raise ManifestError(f"{field} path must be relative to {root_field}: {name}")
    target = (root / name).resolve()
    if not target.is_relative_to(root):
        raise ManifestError(f"{field} path escapes {root_field}: {name}")
    if kind == "file":
        if not target.is_file():
            raise ManifestError(f"missing {field} file: {name} ({target})")
    else:
        if not target.is_dir():
            raise ManifestError(f"missing {field} directory: {name} ({target})")
        # Opening the iterator checks that the directory can be listed.
        with os.scandir(target):
            pass
    return target


def check_digest(path, expected, field):
    if not re.fullmatch(r"[0-9a-f]{64}", string(expected, f"{field} sha256")):
        raise ManifestError(f"invalid SHA-256 for {field}")
    if sha256(path) != expected:
        raise ManifestError(f"SHA-256 mismatch for {field}: {path}")


def check_console_dumps(root, records):
    if not isinstance(records, list) or not records:
        raise ManifestError("console_dumps must be a nonempty array")
    platforms = set()
    paths = set()
    for record in records:
        require_fields(record, {"platform", "path", "sha256"}, "console dump entry")
        platform_name = string(record["platform"], "console dump platform")
        if platform_name not in CONSOLE_EXTENSIONS:
            raise ManifestError("console dump platform must be xbox or wii")
        if platform_name in platforms:
            raise ManifestError(f"duplicate console dump platform: {platform_name}")
        platforms.add(platform_name)

        name = string(record["path"], "console dump path")
        if Path(name).suffix.lower() not in CONSOLE_EXTENSIONS[platform_name]:
            raise ManifestError(f"unexpected file extension for {platform_name} console dump: {name}")
        path = required_path(root, name, "file", field="console dump", root_field="console_root")
        if path in paths:
            raise ManifestError(f"duplicate console dump file: {name}")
        paths.add(path)
        check_digest(path, record["sha256"], f"{platform_name} console dump")


def validate_arguments(arguments):
    if not isinstance(arguments, list):
        raise ManifestError("args must be an array of strings")
    for argument in arguments:
        if not isinstance(argument, str) or "\0" in argument:
            raise ManifestError("args must contain strings without NUL")
        if argument == "--data-dir" or argument.startswith("--data-dir="):
            raise ManifestError("set the runtime data directory through data_dir")


def check_presentation(settings, target):
    if target != "windows-x64":
        raise ManifestError("presentation settings require a Windows x64 linked runtime")
    fields = {"display_size", "internal_size", "frame_cap"}
    if not isinstance(settings, dict) or "display_size" not in settings or not settings.keys() <= fields:
        raise ManifestError("presentation must contain display_size with optional internal_size and frame_cap")
    for field in ("display_size", "internal_size"):
        if field not in settings:
            continue
        size = settings[field]
        if (not isinstance(size, list) or len(size) != 2 or
                any(type(extent) is not int or not 1 <= extent <= 16384 for extent in size)):
            raise ManifestError(f"presentation.{field} must contain width and height integers from 1 to 16384")
    if "internal_size" in settings:
        if any(internal > output for internal, output in zip(settings["internal_size"], settings["display_size"])):
            raise ManifestError("presentation.internal_size must fit within presentation.display_size")
    if "frame_cap" in settings:
        cap = settings["frame_cap"]
        if type(cap) is not int or not 0 <= cap <= 1000:
            raise ManifestError("presentation.frame_cap must be an integer from 0 to 1000")


def data_directory(path):
    if not path.is_dir():
        raise ManifestError(f"missing data directory: {path}")
    with os.scandir(path):
        pass
    return path


def manifest_path(path, base):
    try:
        return Path(os.path.relpath(path, base)).as_posix()
    except ValueError:
        # Windows paths on different volumes cannot be represented relative to each other.
        return path.as_posix()


def emit(manifest, binary, root, files, directories, arguments, console_root=None, console_inputs=(),
         *, presentation=None):
    if not manifest.parent.is_dir():
        raise ManifestError(f"manifest directory does not exist: {manifest.parent}")
    target = executable_target(binary)
    root = data_directory(root.resolve())
    validate_arguments(arguments)
    if presentation is not None:
        check_presentation(presentation, target)

    required = {}
    seen_paths = set()
    for kind, names in (("file", files), ("directory", directories)):
        for name in names:
            name = Path(name).as_posix()
            path = required_path(root, name, kind)
            if path in seen_paths:
                raise ManifestError(f"duplicate required data path: {name}")
            seen_paths.add(path)
            item = {"path": name, "kind": kind}
            if kind == "file":
                item["sha256"] = sha256(path)
            required[name] = item

    document = {
        "version": 1,
        "target": target,
        "binary": {"path": manifest_path(binary, manifest.parent), "sha256": sha256(binary)},
        "data_dir": manifest_path(root, manifest.parent),
        "required_data": [required[name] for name in sorted(required)],
        "args": arguments,
    }
    if console_root is not None or console_inputs:
        if console_root is None or not console_inputs:
            raise ManifestError("--console-root and at least one --console-input must be used together")
        console_root = data_directory(console_root.resolve())
        records = [{"platform": name, "path": Path(path).as_posix(), "sha256": digest.lower()}
                   for name, path, digest in console_inputs]
        check_console_dumps(console_root, records)
        document["version"] = 2
        document["console_root"] = manifest_path(console_root, manifest.parent)
        document["console_dumps"] = sorted(records, key=lambda entry: entry["platform"])
    if presentation is not None:
        document["version"] = 3
        document["presentation"] = presentation

    contents = json.dumps(document, ensure_ascii=False, indent=2) + "\n"
    # Preserve existing manifests and input files if the caller chooses an occupied output path.
    with manifest.open("x", encoding="utf-8", newline="\n") as stream:
        stream.write(contents)


def validate(manifest):
    with manifest.open(encoding="utf-8") as stream:
        document = json.load(stream, object_pairs_hook=reject_duplicate_fields)

    if not isinstance(document, dict) or type(document.get("version")) is not int or document["version"] not in (1, 2, 3):
        raise ManifestError("unsupported launch manifest version")
    version = document["version"]
    fields = {"version", "target", "binary", "data_dir", "required_data", "args"}
    console_fields = {"console_root", "console_dumps"}
    has_console = version == 2 or (version == 3 and bool(console_fields.intersection(document)))
    if has_console:
        fields.update(console_fields)
    if version == 3:
        fields.add("presentation")
    require_fields(document, fields, "manifest")
    target = document["target"]
    if target not in ("windows-x64", "linux-x64"):
        raise ManifestError("target must be windows-x64 or linux-x64")
    presentation = document.get("presentation")
    if version == 3:
        check_presentation(presentation, target)

    record = require_fields(document["binary"], {"path", "sha256"}, "binary")
    binary = (manifest.parent / string(record["path"], "binary path")).resolve()
    if executable_target(binary) != target:
        raise ManifestError(f"binary architecture does not match {target}: {binary}")
    check_digest(binary, record["sha256"], "binary")

    root = data_directory((manifest.parent / string(document["data_dir"], "data_dir")).resolve())
    if not isinstance(document["required_data"], list):
        raise ManifestError("required_data must be an array")
    seen_paths = set()
    for item in document["required_data"]:
        if not isinstance(item, dict) or item.get("kind") not in ("file", "directory"):
            raise ManifestError("required_data entries must be files or directories")
        fields = {"kind", "path", "sha256"} if item["kind"] == "file" else {"kind", "path"}
        require_fields(item, fields, "required_data entry")
        path = required_path(root, item["path"], item["kind"])
        if path in seen_paths:
            raise ManifestError(f"duplicate required data path: {item['path']}")
        seen_paths.add(path)
        if item["kind"] == "file":
            check_digest(path, item["sha256"], item["path"])
    validate_arguments(document["args"])
    if has_console:
        console_root = (manifest.parent / string(document["console_root"], "console_root")).resolve()
        check_console_dumps(data_directory(console_root), document["console_dumps"])
    return target, [str(binary), "--data-dir", str(root), *document["args"]], presentation


def host_target():
    if platform.machine().lower() in ("amd64", "x86_64"):
        if sys.platform == "win32":
            return "windows-x64"
        if sys.platform.startswith("linux"):
            return "linux-x64"
    return None


def run_check(label, command, cwd, success_prefix, **process_options):
    timeout = 15
    try:
        result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                                errors="replace", timeout=timeout, check=False, **process_options)
    except subprocess.TimeoutExpired as error:
        raise ManifestError(f"{label} timed out after {timeout} seconds") from error
    except OSError as error:
        raise ManifestError(f"could not start {label}: {error}") from error

    if result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip()
        raise ManifestError(f"{label} failed (exit {result.returncode})" + (f": {detail}" if detail else ""))
    for line in result.stdout.splitlines():
        if line.startswith(success_prefix):
            return line
    raise ManifestError(f"{label} returned an unrecognized result")


def preflight(target, command, cwd, probe, check_runtime, **runtime_options):
    if host_target() != target:
        raise ManifestError(f"this host cannot run a {target} executable")

    if check_runtime:
        # The linked runtime parses the full option list before --help returns without executing guest code.
        run_check("runtime configuration check", [*command, "--help"], cwd, "Usage: lifted-program ", **runtime_options)
        print("Runtime configuration accepted by the linked program", flush=True)

    if probe is not None:
        probe = probe.resolve()
        if executable_target(probe) != target:
            raise ManifestError(f"Vulkan probe architecture does not match {target}: {probe}")
        if probe.samefile(command[0]):
            raise ManifestError("choose a separate PiratesVulkanSmoke executable for the Vulkan probe")
        result = run_check("Vulkan preflight", [str(probe)], cwd,
                           "PASS: 64-bit Vulkan 1.3 queue submission and readback on ")
        print(result, flush=True)


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    emitter = commands.add_parser("emit", help="create a manifest; put runtime arguments after --")
    emitter.add_argument("manifest", type=Path)
    emitter.add_argument("--binary", type=Path, required=True)
    emitter.add_argument("--data-dir", type=Path, required=True)
    emitter.add_argument("--require", metavar="FILE", action="append", default=[], help="required data file")
    emitter.add_argument("--require-dir", metavar="DIR", action="append", default=[], help="required data directory")
    emitter.add_argument("--console-root", type=Path, help="directory containing the optional local console inputs")
    emitter.add_argument("--console-input", nargs=3, metavar=("PLATFORM", "FILE", "SHA256"),
                         action="append", default=[],
                         help="verify an Xbox or Wii file relative to --console-root against an expected hash")
    emitter.add_argument("--display-size", nargs=2, metavar=("WIDTH", "HEIGHT"), type=int,
                         help="set the Windows Vulkan output size in pixels")
    emitter.add_argument("--internal-size", nargs=2, metavar=("WIDTH", "HEIGHT"), type=int,
                         help="record the scene render size in pixels for validation")
    emitter.add_argument("--frame-cap", metavar="FPS", type=int,
                         help="set the Windows Vulkan frame cap (0 for uncapped)")
    commands.add_parser("validate", help="verify paths, hashes, and presentation settings").add_argument("manifest", type=Path)
    for command, description in (("preflight", "verify a manifest and check the local host"),
                                 ("run", "verify and run a manifest")):
        launch = commands.add_parser(command, help=description)
        launch.add_argument("manifest", type=Path)
        launch.add_argument("--vulkan-probe", metavar="EXE", type=Path,
                            help="run this build of PiratesVulkanSmoke on the local host")
        launch.add_argument("--runtime-config", action="store_true",
                            help="check the linked runtime's argument parser without booting the guest")

    runtime_arguments = []
    if argv and argv[0] == "emit" and "--" in argv:
        split = argv.index("--")
        argv, runtime_arguments = argv[:split], argv[split + 1:]
    options = parser.parse_args(argv)
    try:
        manifest = options.manifest.absolute()
        if options.command == "emit":
            settings = {"display_size": options.display_size, "internal_size": options.internal_size,
                        "frame_cap": options.frame_cap}
            presentation = {field: value for field, value in settings.items() if value is not None}
            emit(manifest, options.binary.absolute(), options.data_dir, options.require,
                 options.require_dir, runtime_arguments, options.console_root, options.console_input,
                 presentation=presentation or None)
            print(f"Wrote {manifest}")
        else:
            target, command, presentation = validate(manifest)
            runtime_options = {}
            if options.command in ("preflight", "run"):
                if presentation is not None:
                    display_size = presentation["display_size"]
                    if presentation.get("internal_size", display_size) != display_size:
                        raise ManifestError("linked runtime does not support a separate internal render size yet")
                    if "--vulkan" not in command:
                        command.append("--vulkan")
                    width, height = display_size
                    frame_cap = presentation.get("frame_cap", 0)
                    runtime_options["env"] = dict(os.environ, PIRATES_LINKED_PRESENTATION=f"{width}x{height}@{frame_cap}")
                preflight(target, command, manifest.parent, options.vulkan_probe, options.runtime_config, **runtime_options)
            if options.command == "run":
                status = subprocess.run(command, cwd=manifest.parent, check=False, **runtime_options).returncode
                if target == "linux-x64" and status < 0:
                    signal = -status
                    print(f"Launcher: native process terminated by signal {signal}", file=sys.stderr)
                    return 128 + signal
                return status
            action = "Preflight passed for" if options.command == "preflight" else "Validated"
            print(f"{action} {target} launch manifest {manifest}")
    except (OSError, ValueError, RuntimeError) as error:
        print(f"Launcher: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
