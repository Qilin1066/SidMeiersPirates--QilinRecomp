"""Generate and compile the x86 pilot's C++23 lift, then compare native state."""

import argparse
import subprocess
from pathlib import Path

from parity.compare import output


def generate(command, destination):
    temporary = destination.with_suffix(destination.suffix + ".tmp")
    try:
        with temporary.open("wb") as stream:
            subprocess.run(command, stdout=stream, check=True)
        temporary.replace(destination)
    finally:
        temporary.unlink(missing_ok=True)


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("--analyzer", required=True, type=Path)
    args.add_argument("--lifter", required=True, type=Path)
    args.add_argument("--reference", required=True, type=Path)
    args.add_argument("--build-dir", required=True, type=Path)
    args.add_argument("--config", default="Release")
    args.add_argument("--cmake", default="cmake")
    options = args.parse_args()

    build = options.build_dir.resolve()
    build.mkdir(parents=True, exist_ok=True)
    image = options.reference.resolve()
    cfg = build / "lifted_pilot.cfg.json"
    header = build / "lifted_pilot.hpp"
    generate([str(options.analyzer.resolve()), str(image)], cfg)
    generate([str(options.lifter.resolve()), str(image), "--cfg", str(cfg), "--export", "lifter_reference_step"], header)

    project = Path(__file__).resolve().with_name("parity")
    subprocess.run([options.cmake, "-S", str(project), "-B", str(build), "-G", "Visual Studio 17 2022",
                    "-A", "x64", f"-DPIRATES_LIFTED_HEADER={header}"], check=True)
    subprocess.run([options.cmake, "--build", str(build), "--config", options.config, "--parallel",
                    "--target", "pilot-lifted-state"], check=True)

    expected = output(image, 0x014C)
    actual = output(build / options.config / "pilot-lifted-state.exe", 0x8664)
    fields = ("EAX", "ECX", "EDX", "EBX", "ESP delta", "EBP", "ESI", "EDI", "EFLAGS")
    if len(expected) != 100_064 or len(actual) != 100_064:
        raise SystemExit(f"Expected 100,064 native and lifted snapshots, received {len(expected):,} and {len(actual):,}")

    for case, (native, lifted) in enumerate(zip(expected, actual, strict=True), 1):
        native_words, lifted_words = native.split(), lifted.split()
        if len(native_words) != len(fields) or len(lifted_words) != len(fields):
            raise SystemExit(f"Malformed state snapshot at case {case}: {native!r} / {lifted!r}")
        if native_words != lifted_words:
            mismatches = ", ".join(f"{field}: x86 {a.decode()}, lifted {b.decode()}"
                                   for field, a, b in zip(fields, native_words, lifted_words, strict=True) if a != b)
            raise SystemExit(f"Case {case:,}: {mismatches}")

    # The state fixture implements the same arithmetic as the original pilot.
    original = image.with_name("pilot-reference.exe")
    if original.is_file():
        original_values = output(original, 0x014C)
        if original_values != [line.split()[0] for line in actual]:
            raise SystemExit("Lifted EAX does not match the original x86 parity pilot")
    print("PASS: 100,064 native x86 and generated x64 register/EFLAGS snapshots matched")


if __name__ == "__main__":
    main()
