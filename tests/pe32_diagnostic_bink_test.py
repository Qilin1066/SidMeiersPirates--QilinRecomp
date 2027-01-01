"""Decode frames of an installed game's Bink videos with the game's own binkw32.dll, run as a guest module.

Nothing from the game is part of this test. It skips when no game directory is given.
"""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import shutil
from struct import unpack_from
import subprocess
import sys
from tempfile import TemporaryDirectory

from pe32_builder import Builder

KERNEL, BINK = "kernel32.dll", "binkw32.dll"
SURFACE_32, SURFACE_YV12, COPY_ALL = 3, 15, 0x80000000
SKIPPED = 77
CHUNK = 1600  # Picture bytes in one debug string.


def player(video, width, height, frames):
    """Open the video, decode up to the last wanted frame and print each wanted one as BGRX and as YV12.

    The diagnostic keeps guest files read-only, so the pictures leave as debug strings with a letter per half byte.
    """
    exe = Builder(0x42000000)
    exe.variable("video", str(video).encode("ascii") + b"\0")
    exe.variable("wanted", b"".join(frame.to_bytes(4, "little") for frame in (*frames, 0)))
    exe.variable("bink", bytes(4))
    exe.variable("buffer", bytes(4))
    exe.variable("text", bytes(2 * CHUNK + 1))
    exe.label("entry")
    exe.push(0, width * height * 4, 0x1000, 4)
    exe.call(KERNEL, "VirtualAlloc")
    exe.emit("85c0", "0f84", ("rel", "fail"), "a3", ("abs", "buffer"))
    # The same calls as the game without a DirectSound device.
    exe.emit("6a00", "ff35", ("abs", exe.slot(BINK, "_BinkOpenDirectSound@4")))
    exe.call(BINK, "_BinkSetSoundSystem@8")
    exe.push("video", 0)
    exe.call(BINK, "_BinkOpen@8")
    exe.emit("85c0", "0f84", ("rel", "no_video"), "a3", ("abs", "bink"))
    exe.emit("be", ("abs", "wanted"), "31ff")  # esi = next wanted frame, edi = frame
    exe.label("frame")
    exe.emit("47", "ff35", ("abs", "bink"))
    exe.call(BINK, "_BinkDoFrame@4")
    exe.emit("3b3e", "0f85", ("rel", "advance"))
    for surface, pitch, size in ((SURFACE_32, 4 * width, 4 * width * height),
                                 (SURFACE_YV12, width, width * height * 3 // 2)):
        exe.push(pitch, height, 0, 0, surface | COPY_ALL)
        exe.emit("ff35", ("abs", "buffer"), "ff35", ("abs", "bink"))
        exe.call(BINK, "_BinkCopyToBuffer@28")
        assert size % CHUNK == 0, size
        exe.push(size)
        exe.emit("ff35", ("abs", "buffer"), "e8", ("rel", "print"))
    exe.emit("83c604", "833e00", "0f84", ("rel", "finish"))
    exe.label("advance")
    exe.emit("ff35", ("abs", "bink"))
    exe.call(BINK, "_BinkNextFrame@4")
    exe.emit("e9", ("rel", "frame"))
    exe.label("finish")
    exe.emit("ff35", ("abs", "bink"))
    exe.call(BINK, "_BinkClose@4")
    exe.emit("31c0", "c3")
    exe.label("no_video")
    exe.call(BINK, "_BinkGetError@0")
    exe.emit("50")
    exe.call(KERNEL, "OutputDebugStringA")
    exe.label("fail")
    exe.emit("b8", 1, "c3")
    exe.label("print")  # stdcall (bytes, size)
    exe.emit("565753", "8b742410", "8b5c2414")
    exe.label("chunk")
    exe.emit("bf", ("abs", "text"), "b9", CHUNK)
    exe.emit("ac", "88c4", "c0e804", "80e40f", "66056161", "66ab", "49", "75ee")  # Store 'a' + each half byte.
    exe.push("text")
    exe.call(KERNEL, "OutputDebugStringA")
    exe.emit("81eb", CHUNK, "0f85", ("rel", "chunk"), "5b5f5e", "c20800")
    return exe.build()


def decode(executable, sandbox, game, name, frames, budget=4_000_000_000):
    """Return the video size, the guest events and the (BGRX, YV12) bytes of each frame."""
    source = game / "Assets" / "Bink" / name
    header = source.open("rb").read(44)
    assert header[:3] == b"BIK", source
    width, height = unpack_from("<II", header, 20)
    shutil.copy2(game / BINK, sandbox / BINK)
    shutil.copy2(source, sandbox / name)
    fixture = sandbox / "player.exe"
    fixture.write_bytes(player(name, width, height, frames))
    result = subprocess.run([str(executable), "--strict-stubs", "--instruction-budget-only", "--cooperative-threads",
                             "--max-instructions", str(budget), "--report", str(sandbox / "player.hpp"),
                             "--guest-module", BINK, "--trace-guest-exports", str(fixture)],
                            capture_output=True, text=True, timeout=110)
    events = [json.loads(line) for line in result.stderr.splitlines() if line.strip()]
    assert result.returncode == 0 and events[-1].get("guest_exit_code") == 0, (result.returncode, events[-3:])
    text = "".join(event["text"] for event in events if "text" in event)
    data = bytes.fromhex(text.translate(str.maketrans("abcdefghijklmnop", "0123456789abcdef")))
    rgb, yuv = 4 * width * height, width * height * 3 // 2
    assert len(data) == len(frames) * (rgb + yuv), len(data)
    pictures = [(data[start:start + rgb], data[start + rgb:start + rgb + yuv])
                for start in range(0, len(data), rgb + yuv)]
    return (width, height), events, pictures


def reference(ffmpeg, video, frame, size):
    """One frame from an installed ffmpeg, used only to compare pixels. Its planes are in Y, U, V order."""
    width, height = size
    data = subprocess.run([ffmpeg, "-v", "error", "-i", str(video), "-an", "-vf", f"select=eq(n\\,{frame - 1})",
                           "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-"],
                          capture_output=True, check=True, timeout=60).stdout
    luma, chroma = width * height, width * height // 4
    assert len(data) == luma + 2 * chroma, len(data)
    return data[:luma] + data[luma + chroma:] + data[luma:luma + chroma]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("diagnostic", type=Path)
    parser.add_argument("--game-dir", default="")
    parser.add_argument("--video", default="Logos.bik")
    parser.add_argument("--frames", default="1,30")
    args = parser.parse_args()
    game = Path(args.game_dir)
    if not args.game_dir or not (game / BINK).is_file() or not (game / "Assets" / "Bink" / args.video).is_file():
        print("SKIP: no game directory with binkw32.dll and its videos")
        return SKIPPED
    frames = [int(value) for value in args.frames.split(",")]
    with TemporaryDirectory() as temp:
        size, events, pictures = decode(args.diagnostic.resolve(strict=True), Path(temp).resolve(), game, args.video,
                                        frames)
    costs = [event["instructions"] for event in events if event.get("symbol") == "_BinkDoFrame@4"]
    assert len(costs) == frames[-1], len(costs)
    assert any(len(set(picture[0])) > 16 for picture in pictures), "every decoded frame is flat"
    print(f"PASS: {size[0]}x{size[1]}, {len(costs)} frames, {sum(costs) // len(costs)} instructions per BinkDoFrame")
    for frame, picture in zip(frames, pictures):
        print(f"frame {frame}: sha256 BGRX {sha256(picture[0]).hexdigest()} YV12 {sha256(picture[1]).hexdigest()}")
    ffmpeg = shutil.which("ffmpeg")
    if ffmpeg:
        for frame, (_, planes) in zip(frames, pictures):
            expected = reference(ffmpeg, game / "Assets" / "Bink" / args.video, frame, size)
            different = sum(a != b for a, b in zip(planes, expected))
            worst = max(abs(a - b) for a, b in zip(planes, expected))
            print(f"frame {frame}: {different} of {len(planes)} samples differ from ffmpeg, by at most {worst}")
            assert worst <= 2, (frame, different, worst)
    return 0


if __name__ == "__main__":
    sys.exit(main())
