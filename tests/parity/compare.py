import argparse
import struct
import subprocess
from pathlib import Path


def output(executable: Path, expected_machine: int) -> list[bytes]:
    with executable.open("rb") as binary:
        binary.seek(0x3C)
        header_offset, = struct.unpack("<I", binary.read(4))
        binary.seek(header_offset)
        signature, machine = struct.unpack("<4sH", binary.read(6))
    if signature != b"PE\0\0" or machine != expected_machine:
        raise SystemExit(f"Unexpected executable format: {executable}")

    return subprocess.run([executable.resolve()], check=True, capture_output=True).stdout.splitlines()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("reference", type=Path)
    parser.add_argument("translated", type=Path)
    args = parser.parse_args()

    reference = output(args.reference, 0x014C)
    translated = output(args.translated, 0x8664)
    expected_cases = 8 * 8 + 100_000
    if len(reference) != expected_cases or len(translated) != expected_cases:
        raise SystemExit(f"Unexpected case counts: {len(reference)} and {len(translated)}")

    for case, (original, rebuilt) in enumerate(zip(reference, translated, strict=True), 1):
        if original != rebuilt:
            raise SystemExit(f"Case {case}: x86 returned {original!r}, x64 returned {rebuilt!r}")

    print(f"PASS: x86 reference and standalone x64 translation matched on {expected_cases:,} synthetic cases")


if __name__ == "__main__":
    main()
