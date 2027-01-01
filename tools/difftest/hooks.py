#!/usr/bin/env python3
"""A copy of `qilin lift`'s output for the differential test, whose branches ask it where to go.

    hooks.py <gen> <the copy's folder>

The game's own build compiles <gen> as it is; qilin_difftest is built from the copy. Only these places differ:

  if (c) {                     if (rt::branch(0xADDRu, c)) {       a conditional jump (jecxz too)
  switch (r) {                 switch (rt::choice(0xADDRu, r)) {   a jump table, or a jump through a register
  rt::rep_movs(..., ecx, ...)  rt::few(ecx), rt::rep_movs(...)     a repeated movs or stos, its count
  rt::div32(, rt::idiv32(      rt::any_div32(, rt::any_idiv32(     a division that may fault
  goto E_ADDR;                 rt::singles(...); goto E_ADDR;      the end of a stretch in single precision

A conditional jump this finds no branch for is an error: nothing goes unasked. Without a trial that forces its way
(engine.cpp) every one of them answers what it was given.
"""
import os
import re
import sys

DECLARED = """
#include <cstdint>
namespace qilin::rt {
bool branch(uint32_t at, bool condition);
uint32_t choice(uint32_t at, uint32_t index);
void few(uint32_t& count);
void any_div32(uint32_t& eax, uint32_t& edx, uint32_t divisor, uint32_t at);
void any_idiv32(uint32_t& eax, uint32_t& edx, uint32_t divisor, uint32_t at);
void singles(uint32_t first, uint32_t last);
}  // namespace qilin::rt
"""
INSN = re.compile(r"    // ([0-9A-F]{8})  (\S+)(.*)")


def condition(line):
    """The text before, inside and after the parentheses of the line's `if (...) {`."""
    if not line.startswith("    if ("):
        return None
    depth = 0
    for k in range(7, len(line)):
        depth += (line[k] == "(") - (line[k] == ")")
        if depth == 0:
            return line[:8], line[8:k], line[k:]
    return None


def hooked(text, path):
    out, at, mnemonic, asked, stretch = [], 0, "", True, 0
    for line in text.split("\n"):
        m = INSN.match(line)
        if m:
            if not asked:
                sys.exit(f"{path}: no branch for {mnemonic} at {at:08X}")
            at, mnemonic = int(m.group(1), 16), m.group(2)
            asked = mnemonic == "jmp" or mnemonic[0] != "j"
            stretch = stretch or at
        elif not asked:
            parts = condition(line)
            if parts:
                line = f"{parts[0]}rt::branch(0x{at:X}u, {parts[1]}){parts[2]}"
                asked = True
        elif mnemonic == "jmp" and (r := re.fullmatch(r"    switch \((\w+)\) \{", line)):
            line = f"    switch (rt::choice(0x{at:X}u, {r.group(1)})) {{"
        elif line.startswith("    if (rt::x87_nearest24(fpcw)) "):
            stretch = 0  # (the next instruction begins it)
        elif "goto E_" in line:
            line = re.sub(r"goto E_([0-9A-F]{8});",
                lambda e: f"rt::singles(0x{stretch:X}u, 0x{e.group(1)}u); {e.group(0)}",
                line)
        line = re.sub(r"rt::(rep_(?:movs|stos)\w*)\(", r"rt::few(ecx), rt::\1(", line)
        line = re.sub(r"rt::(i?div32)\(", r"rt::any_\1(", line)
        out.append(line)
    return "\n".join(out)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    gen, to = sys.argv[1:]
    os.makedirs(to, exist_ok=True)
    for name in sorted(os.listdir(gen)):
        text = open(os.path.join(gen, name), encoding="utf-8", newline="").read()
        if re.fullmatch(r"lifted_\d+\.cpp", name):
            text = hooked(text, name)
            if '#include "guest.hpp"' not in text:
                sys.exit(f"{name}: where are the declarations to go?")
            text = text.replace('#include "guest.hpp"', '#include "guest.hpp"\n' + DECLARED, 1)
        path = os.path.join(to, name)
        if not os.path.exists(path) or open(path, encoding="utf-8", newline="").read() != text:
            open(path, "w", encoding="utf-8", newline="").write(text)
    with open(os.path.join(to, "hooks.txt"), "w") as f:
        f.write("branches ask the differential test (tools/difftest/hooks.py)\n")


if __name__ == "__main__":
    main()
