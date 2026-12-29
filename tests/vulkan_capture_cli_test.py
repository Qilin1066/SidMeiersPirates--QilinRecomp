"""Exercise the standalone Vulkan replay capture command."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


def invoke(executable, arguments, exit_code, message):
    result = subprocess.run([executable, *arguments], capture_output=True, text=True, timeout=10)
    stream = result.stdout if exit_code == 0 else result.stderr
    if result.returncode != exit_code or message not in stream:
        raise AssertionError(
            f"{arguments!r}: expected exit {exit_code} and {message!r}, "
            f"got exit {result.returncode}\nstdout: {result.stdout}\nstderr: {result.stderr}"
        )
    return stream


def check_arguments(executable, output):
    invoke(executable, ["--help"], 0, "--capture-replay UINT32 OUTPUT.ppm")
    for arguments in ([], ["0"], ["0", str(output), "extra"]):
        invoke(executable, ["--capture-replay", *arguments], 2, "requires a state and an output path")
    invoke(executable, ["--capture-replay", "0", ""], 2, "requires an output path")

    invalid_states = ("", "0x", "-1", "+1", " 1", "1 ", "12.0", "0xZZ", "\uff11", "4294967296", "0x100000000")
    for state in invalid_states:
        invoke(executable, ["--capture-replay", state, str(output)], 2, "unsigned 32-bit integer")
    if output.exists():
        raise AssertionError("Invalid capture arguments created an output file")
    count = 1 + 3 + 1 + len(invalid_states)
    if sys.platform == "win32":
        cases = (
            (["--width", "709"], "must be specified together"),
            (["--height", "363"], "must be specified together"),
            (["--width", "0", "--height", "363"], "dimensions must be between 1 and 65535"),
            (["--width", "709", "--height", "65536"], "dimensions must be between 1 and 65535"),
        )
        for arguments, error in cases:
            invoke(executable, ["--present", *arguments], 2, error)
        count += len(cases)
    return count


def capture(executable, output, state, left, right):
    report = invoke(executable, ["--capture-replay", state, str(output)], 0, "64x64 RGBA hash")
    expected = b"P6\n64 64\n255\n" + (bytes(left) * 32 + bytes(right) * 32) * 64
    if output.read_bytes() != expected:
        raise AssertionError(f"{state}: exported PPM differs from the reference")
    return report


def check_gpu(executable, output):
    reference = capture(executable, output, "0x12345678", (0x78, 0x56, 0x34), (0x12, 0x34, 0xA9))
    unicode_output = output.with_name("capture \u6e2c\u8a66.ppm")
    decimal = capture(executable, unicode_output, "305419896", (0x78, 0x56, 0x34), (0x12, 0x34, 0xA9))
    if "bcab5869f672b325" not in reference or decimal != reference:
        raise AssertionError("Decimal and hexadecimal encodings must yield the pinned replay digest")
    capture(executable, output, "0X13345678", (0x78, 0x56, 0x34), (0x13, 0x34, 0xA9))
    capture(executable, output, "0", (0, 0, 0), (0, 0, 255))
    capture(executable, output, "4294967295", (255, 255, 255), (255, 255, 0))
    invoke(executable, ["--capture-replay", "0", str(output.parent)], 1, "Could not write the replay screenshot")
    return 6


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--gpu", action="store_true")
    options = parser.parse_args()
    executable = options.executable.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="pirates-vulkan-") as directory:
        output = Path(directory) / "capture with spaces.ppm"
        count = check_gpu(executable, output) if options.gpu else check_arguments(executable, output)
    print(f"PASS: {count} Vulkan replay capture command scenarios")


if __name__ == "__main__":
    main()
