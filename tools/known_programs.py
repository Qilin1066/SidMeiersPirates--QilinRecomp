#!/usr/bin/env python3
"""The fixed function's programs and pipelines the game is known to draw with, for the renderer to make before they are
drawn with the first time the game is played (gfx/d3d9/d3d9_known_programs.inc).

  python tools/known_programs.py <d3d9_programs.cache or folder>...

Each d3d9_programs.cache is what one run drew with. Nothing of the game's own goes into the list: a program made from
one of its shaders is left out, and so are the pipelines that use it. What is there is Direct3D's own state, as numbers.
"""
import collections
import pathlib
import struct
import sys

OUT = pathlib.Path(__file__).resolve().parent.parent / "recomp/runtime/gfx/d3d9/d3d9_known_programs.inc"
SEAL, PROGRAMS, PIPELINES = b"QILSEAL1", 0x53395144, 0x33504B51
OLD_PIPELINES = 0x32504B51  # After the 16 bytes of the card's driver.
MARKS = (0, 0x6D6F74696F6E0001, 0x6D6F74696F6E0002, 0x6D6F74696F6E0003)  # Program::motion's (d3d9_programs.cpp).


def identity(stage, words):  # identity_of (d3d9_programs.cpp)
    value = 0x9E3779B97F4A7C15 ^ stage
    for word in words:
        value = ((value ^ word) * 0x9FB21C651E98DF25) & (1 << 64) - 1
        value ^= value >> 32
    return value


def words_of(data):
    return struct.unpack(f"<{len(data) // 4}I", data[: len(data) // 4 * 4])


def main():
    files = []
    for name in sys.argv[1:]:
        path = pathlib.Path(name)
        files += sorted(path.rglob("d3d9_programs.cache")) if path.is_dir() else [path]
    programs, pipelines = collections.Counter(), collections.Counter()
    header = None
    for file in files:
        data = file.read_bytes()
        if data[:8] != SEAL:
            continue
        data = data[32:]
        size = struct.unpack_from("<I", data)[0]
        saved, rest = data[4 : 4 + size], data[4 + size :]
        mark, version, vertex_key, pixel_key, count_words, count, _ = struct.unpack_from("<6IQ", saved)
        if mark != PROGRAMS or header not in (None, (version, vertex_key, pixel_key)):
            continue
        header = (version, vertex_key, pixel_key)
        body, at = words_of(saved[32 : 32 + count_words * 4]), 0
        for _ in range(count):
            stage, length = body[at : at + 2]
            key = (vertex_key if stage == 0 else pixel_key) // 4
            if not length:
                programs[stage, body[at + 2 : at + 2 + key]] += 1
            at += 2 + key + length
        body = words_of(rest)
        at = 5 if len(body) > 4 and body[4] == OLD_PIPELINES else 1
        if at == 1 and (not body or body[0] != PIPELINES):
            continue
        while at < len(body):
            pipelines[body[at + 1 : at + 1 + body[at]]] += 1
            at += 1 + body[at]
    if not header:
        sys.exit("no run's programs there")
    known = {identity(*program): program for program in programs}

    def program(low, high):
        return next((known[i] for mark in MARKS if (i := (low | high << 32) ^ mark) in known), None)

    kept, used = [], {}
    for key, _ in sorted(pipelines.items(), key=lambda item: (-item[1], item[0])):  # (Those of every run first.)
        pair = program(*key[0:2]), program(*key[2:4])
        if None not in pair:
            kept.append(key)
            used.update(dict.fromkeys(pair))
    lines = ["// Made by tools/known_programs.py from what runs of the game drew with. Direct3D state only.",
             f"constexpr std::uint32_t known_programs_version = {header[0]}, known_vertex_key = {header[1]}, known_pixel_key = {header[2]};",
             f"constexpr std::uint32_t known_program_count = {len(used)};"]

    def table(name, words):
        lines.append(f"constexpr std::uint32_t {name}[] = {{")
        line = ""
        for word in words:
            text = (str(word) if word < 1000 else hex(word) + "u") + ","
            if len(line) + len(text) > 116:
                lines.append("    " + line)
                line = ""
            line += text
        lines.extend(["    " + line, "};"])

    table("known_programs", [w for stage, key in used for w in (stage, 0, *key)])
    table("known_pipelines", [w for key in kept for w in (len(key), *key)])
    OUT.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(files)} runs: {len(used)} programs, {len(kept)} pipelines of {len(pipelines)}")


main()
