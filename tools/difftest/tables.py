#!/usr/bin/env python3
"""What the differential test's engine (engine.cpp) has to know of the program,
worked out from what `qilin lift` and `qilin insns` write:

  flags      per byte of code: an instruction's start, a function's, and how
             the instruction can leave its function;
  specials   the instructions where Unicorn is corrected (engine.cpp, before);
  functions  which registers a call to it can change, the argument bytes its
             ret drops, and its code;
  sites      for every call, by the address after it: how many argument bytes
             the caller expects the callee to drop, whether the call returns,
             and how many x87 values the code after it reads;
  vtables    the tables of functions in the program's data;
  words      for every function, the constants it compares with.

A call through a pointer says nothing of its callee's arguments. What it drops
follows from the caller: esp is back where it was at every ret, and the same
at a point whichever way it is reached, which gives equations between the
function's unknown calls (Stack).
"""
import ctypes as C
import os
import re
import struct
from collections import Counter

import settings

INSN, ENTRY, CALL, POINTER, JUMP, RET, SPECIAL, COND, TABLE = 1, 2, 4, 8, 16, 32, 64, 128, 256
SETS_CARRY, SETS_FLAGS, ASKS_CARRY, ASKS_FLAGS, X87 = 512, 1024, 2048, 4096, 8192
RDTSC, CPUID, FCOMI, FST_REG, FNSAVE, ALIGNED, SSE_ARITH, TRANSCENDENTAL = 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80
FPREM, FNSTSW, FYL2X, TRIG, WIDE, RECIPROCAL, RANGE, REP = 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 0x8000
STEER, DIVIDE, DOUBLE, QUIET = 0x10000, 0x20000, 0x40000, 0x80000
WHICH = {"fsin": 0, "fcos": 1, "fptan": 2, "fpatan": 3, "fyl2x": 4, "fsincos": 5, "f2xm1": 6}
GPR = {r: k for k, r in enumerate(("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"))}


# The conditions, numbered as in the opcodes; then jcxz and jecxz.
CONDITIONS = {c: k for k, c in enumerate(("o", "no", "b", "nb", "z", "nz", "be", "nbe", "s", "ns", "p", "np", "l", "nl",
    "le", "nle", "cxz", "ecxz"))}
CARRY_ONLY, CARRY_TOO = {"b", "nb"}, {"be", "nbe"}
LEAVES, NEVER = -1, -2  # engine.cpp's kLeaves, kNever


def flags_of(m, ops):
    """Which flags the instruction writes and reads, as the bits above (for the count of those something read)."""
    both = SETS_CARRY | SETS_FLAGS
    if m[0] == "j" and m[1:] in CONDITIONS and not m.endswith("cxz") or m[:3] == "set" or m[:4] == "cmov":
        c = m[1:] if m[0] == "j" else m[3:] if m[0] == "s" else m[4:]
        return ASKS_CARRY if c in CARRY_ONLY else ASKS_CARRY | ASKS_FLAGS if c in CARRY_TOO else ASKS_FLAGS
    if m in ("adc", "sbb"):
        return ASKS_CARRY | both
    if m in ("rcl", "rcr", "cmc"):
        return ASKS_CARRY | SETS_CARRY
    if m in ("rol", "ror", "stc", "clc", "bt", "bts", "btr", "btc"):
        return SETS_CARRY
    if m in ("lahf", "pushfd"):
        return ASKS_CARRY | ASKS_FLAGS
    if m in ("inc", "dec", "bsf", "bsr"):
        return SETS_FLAGS
    if m in ("add", "sub", "cmp", "test", "and", "or", "xor", "neg", "sahf", "imul", "mul", "shl", "shr", "sar", "shld",
            "shrd", "fcomi", "fcomip", "fucomi", "fucomip", "comiss", "ucomiss") or m[:4] in ("cmps", "scas"):
        return both
    return 0


class Node(C.Structure):
    _fields_ = [("first", C.c_uint32), ("last", C.c_uint32), ("edges", C.c_uint32), ("nedges", C.c_uint32)]


def graph(c, listing, never=frozenset()):
    """A function's blocks as engine.cpp's qe_graph takes them, [(first, last, [edges])]. A conditional jump's edges
    are what follows it, then its target; a jump table's are its targets, each once. Nothing follows a call of what
    never returns (its address, or an import's slot, in never)."""
    inside = list(c.insns(listing))
    there = set(inside)
    starts = {c.addr}
    after = {}
    for a in inside:
        n, m, ops = listing[a]
        t = settings.branch_target(ops) if m[0] == "j" else None
        if m in ("call", "jmp") and callee_of(ops) in never:
            to = [NEVER]
            if a + n in there:
                starts.add(a + n)  # (a block of its own, which perhaps nothing leads to)
        elif m == "jmp":
            to = list(dict.fromkeys(c.tables[a])) if a in c.tables else [t if t in there else LEAVES]
        elif t is not None:
            to = [a + n if a + n in there else NEVER, t if t in there else LEAVES]
        elif m == "ret":
            to = [LEAVES]
        elif m in ("int3", "hlt", "ud2"):
            to = [NEVER]
        else:
            to = [a + n] if a + n in there else [NEVER]
            if to[0] >= 0 and m != "call":
                after[a] = to
                continue
        after[a] = to
        starts.update(x for x in to if x >= 0)
    blocks = []
    for s in sorted(starts):
        a = s
        while after[a][0] == a + listing[a][0] and len(after[a]) == 1 and after[a][0] not in starts:
            a = after[a][0]
        blocks.append((s, a, after[a]))
    at = {s: k for k, (s, _, _) in enumerate(blocks)}
    return [(s, e, [at[x] if x >= 0 else x for x in to]) for s, e, to in blocks]


def callee_of(ops):
    """What a call or jmp goes to: an address, or the slot it is read from."""
    slot = re.fullmatch(r"dword ptr \[0x([0-9A-Fa-f]+)\]", ops.strip())
    return int(slot.group(1), 16) if slot else settings.branch_target(ops)


def never_return(functions, listing, slots):
    """slots, and the functions in which every way from the entry ends in a call of one that never returns."""
    never = set(slots)
    callers = {}
    for a, c in functions.items():
        for i in c.insns(listing):
            _, m, ops = listing[i]
            if m == "call" or m[0] == "j":
                callers.setdefault(callee_of(ops), set()).add(a)
    work = [a for s in slots for a in callers.get(s, ())]
    while work:
        a = work.pop()
        if a in never:
            continue
        blocks = graph(functions[a], listing, never)
        if not any(LEAVES in blocks[k][2] for k in reached(a, blocks)):
            never.add(a)
            work += callers.get(a, ())
    return never


def reached(f, blocks):
    """The blocks some way leads to from the function's entry."""
    got = {next(k for k, b in enumerate(blocks) if b[0] == f)}
    work = list(got)
    while work:
        for x in blocks[work.pop()][2]:
            if x >= 0 and x not in got:
                got.add(x)
                work.append(x)
    return got


def ways_out(blocks):
    """(a jump's address, where the shortest way to a return goes from it) for each that has a choice."""
    into = [[] for _ in blocks]
    for k, (_, _, to) in enumerate(blocks):
        for x in to:
            if x >= 0:
                into[x].append(k)
    best = {k: LEAVES for k, b in enumerate(blocks) if LEAVES in b[2]}
    work = list(best)
    for k in work:
        for p in into[k]:
            if p not in best:
                best[p] = k
                work.append(p)
    return [(blocks[k][1], blocks[x][0]) for k, x in best.items() if x >= 0 and len(blocks[k][2]) > 1]


def flags_read(blocks, listing):
    """The instructions of the function whose flags something reads on some way on from them."""
    steps = []
    for s, e, to in blocks:
        a, own = s, []
        while True:
            n, m, ops = listing[a]
            own.append((a, 0 if m != "call" else -1, flags_of(m, ops)))
            if a == e:
                break
            a += n
        steps.append(own)
    live, out, work = [0] * len(blocks), set(), True
    while work:
        work = False
        for k in range(len(blocks) - 1, -1, -1):
            v = 0
            for x in blocks[k][2]:
                v |= live[x] if x >= 0 else 0
            for a, call, f in reversed(steps[k]):
                if call:
                    v = 0
                if v & (f & (SETS_CARRY | SETS_FLAGS)):
                    out.add(a)
                v = v & ~f | (f & (ASKS_CARRY | ASKS_FLAGS)) >> 2
            if v != live[k]:
                live[k], work = v, True
    return out


class Special(C.Structure):
    _fields_ = [("what", C.c_uint32), ("next", C.c_uint32), ("disp", C.c_uint32), ("base", C.c_int8),
        ("index", C.c_int8), ("scale", C.c_int8),
                ("dst", C.c_int8), ("src", C.c_int8), ("lanes", C.c_uint8), ("arg", C.c_uint8), ("bytes",
                    C.c_uint8), ("wanted", C.c_uint32)]


class Function(C.Structure):
    _fields_ = [("addr", C.c_uint32), ("touched", C.c_uint32), ("pops", C.c_int32), ("runs", C.c_uint32),
        ("ranges", C.c_uint32),
                ("nranges", C.c_uint32)]


class Site(C.Structure):
    _fields_ = [("ret", C.c_uint32), ("pops", C.c_int32), ("indirect", C.c_uint8), ("no_return", C.c_uint8),
        ("st", C.c_uint8), ("pad", C.c_uint8), ("wanted", C.c_uint32)]


class Range(C.Structure):
    _fields_ = [("lo", C.c_uint32), ("hi", C.c_uint32)]


class Code:
    """A lifted function, from functions.txt."""
    def __init__(self, line):
        parts = line.split()
        self.addr, self.touched, self.proven, self.inline = int(parts[0], 16), int(parts[1],
            16), int(parts[2]), parts[3] == "i"
        self.ranges, self.tables = [], {}
        for p in parts[4:]:
            if p[0] == "j":
                at, *targets = (int(x, 16) for x in p[1:].split(","))
                self.tables[at] = targets
            else:
                lo, hi = p.split("-")
                self.ranges.append((int(lo, 16), int(hi, 16)))

    def insns(self, listing):
        for lo, hi in self.ranges:
            a = lo
            while a < hi:
                yield a
                a += listing[a][0]


def read_functions(gen):
    return {c.addr: c for c in map(Code, open(os.path.join(gen, "functions.txt")))}


def memory_operand(text):
    """(base, index, scale, displacement) of the operand in [...], register numbers or -1."""
    base = index = -1
    scale, disp = 1, 0
    for term in text[text.index("[") + 1:text.index("]")].replace("-", "+-").split("+"):
        term = term.strip()
        if not term:
            continue
        if "*" in term:
            r, k = term.split("*")
            index, scale = GPR[r], int(k, 0)
        elif term in GPR:
            if base < 0:
                base = GPR[term]
            else:
                index = GPR[term]
        else:
            disp += int(term, 16)
    return base, index, scale, disp & 0xFFFFFFFF


def special_of(at, n, m, text):
    """The corrections an instruction needs, or None."""
    what, arg, dst, src, lanes = 0, 0, -1, -1, 0
    ops = text.split(None, 1)[1] if " " in text else ""
    if m == "rdtsc":
        what |= RDTSC
    if m in ("div", "idiv") and ("dword ptr" in ops or ops.strip() in GPR):
        what, arg, dst = what | DIVIDE, int(m == "idiv"), GPR.get(ops.strip(), -1)
    if m[:4] in ("movs", "stos") and ops == m:
        what |= REP
    if m == "cpuid":
        what |= CPUID
    if m in ("fcomi", "fcomip", "fucomi", "fucomip"):
        what |= FCOMI
    if m in ("fst", "fstp") and re.fullmatch(r"st[1-7]", ops.strip()):
        what, arg = what | FST_REG, int(ops.strip()[2])
    if m in ("fnsave", "fnstenv"):
        what |= FNSAVE
    if "xmmword ptr [" in text and m not in ("movups", "movupd", "movdqu", "lddqu"):
        what |= ALIGNED
    if m in ("addss", "subss", "mulss", "divss", "addps", "subps", "mulps", "divps", "rcpss", "rcpps", "rsqrtss",
        "rsqrtps"):
        d, s = ops.split(", ", 1)
        what |= RECIPROCAL if m.startswith("r") else SSE_ARITH
        lanes, dst = 1 if m.endswith("ss") else 4, int(d.strip()[3:])
        src = int(s.strip()[3:]) if re.fullmatch(r"xmm\d", s.strip()) else -1
    if m in WHICH:
        what, arg = what | TRANSCENDENTAL, WHICH[m]
    if m in ("fsin", "fcos", "fsincos"):
        what |= TRIG
    if m == "fyl2x":
        what |= FYL2X
    if m in settings.ARITH | settings.COMPARE | {"fld"} and "qword ptr" in text:
        what |= DOUBLE
    if m == "fld" and ("qword ptr" in text or "dword ptr" in text):
        what |= QUIET
    if m == "fprem":
        what |= FPREM
    if m == "fnstsw":
        what, arg = what | FNSTSW, int(ops.strip() == "ax")
    if m in ("fldpi", "fldl2e", "fldl2t", "fldln2", "fldlg2") or (m == "fld" and "tbyte" in text) or (m == "fild"
        and "qword" in text):
        what |= WIDE
    if m.startswith("f") and m not in settings.NO_STACK and m not in ("fnsave", "fninit", "femms"):
        what |= RANGE
    if not what:
        return None
    base, index, scale, disp = memory_operand(text) if "[" in text and what != RANGE else (-1, -1, 1, 0)
    return Special(what, at + n if what & (RDTSC | CPUID | FYL2X | DIVIDE) else 0, disp, base, index, scale, dst, src,
        lanes, arg, 0, 0)


PARTS = {r: k for k, rs in enumerate(("eax ax al ah", "ecx cx cl ch", "edx dx dl dh", "ebx bx bl bh", "esp sp",
    "ebp bp", "esi si", "edi di"))
         for r in rs.split()}
SIZES = {"byte": 1, "word": 2, "dword": 4}


def asked(listing, a, reg):
    """The values the code from a on compares register number reg with, before it writes it: each way, a little further.
    Empty when it is used as an address (memory's own words hold those)."""
    out, work, seen = Counter(), [(a, 0)], set()
    based = re.compile(rf"\[[^\]]*\b{next(r for r, k in GPR.items() if k == reg)}\b(?!\*)")
    while work and len(seen) < 60:
        a, less = work.pop(0)  # less: what has been subtracted so far
        while a in listing and a not in seen and len(seen) < 60:
            seen.add(a)
            n, m, ops = listing[a]
            if based.search(ops) and m != "lea":
                return Counter()
            o = [x.strip() for x in ops.split(",")]
            mine = PARTS.get(o[0]) == reg and not o[0].endswith("h")
            k = number(o[1]) if len(o) > 1 else None
            if m in ("cmp", "test") and mine:
                if k is None:
                    # (a count, or what one is compared with)
                    out.update((0, 1, 0xFFFFFFFF) if o[0] == o[1] else (1, 2, 3))
                elif m == "test":
                    out.update((0, k, ~k & 0xFFFFFFFF))
                else:
                    after = listing.get(a + n, (0, "", ""))[1]
                    near = range(k + 2) if after in ("jnbe", "jbe") and k < 128 else (k - 1, k, k, k, k, k, k + 1)
                    out.update((x + less) & 0xFFFFFFFF for x in near)
            elif m in ("cmp", "test") and len(o) > 1 and PARTS.get(o[1]) == reg:
                out.update((1, 2, 3))
            elif m in ("sub", "add", "inc", "dec") and mine and (k is not None or m in ("inc", "dec")):
                less += k if m == "sub" else -k if m == "add" else -1 if m == "inc" else 1
                out.update([less & 0xFFFFFFFF] * 4)
            elif m == "and" and mine and k is not None:
                out.update((0, k))
                break
            elif reg == 1 and ops.strip() == m and m[:4] in ("movs", "stos"):  # rep
                out.update((1, 4, 7, 16))
                break
            elif m == "ret" or m == "int3" or (m == "call" and reg < 3):
                break
            elif mine and m != "push" and not m.startswith("f"):
                break
            target = settings.branch_target(ops) if m[0] in "jl" else None
            if m == "jmp":
                if target is None:
                    break
                a = target
                continue
            if target is not None:
                work.append((target, less))
            a += n
    return out


def steered(listing, a, constant_at):
    """(bytes, the values) for an instruction that loads a number the code after it asks for, or None."""
    n, m, ops = listing[a]
    o = [x.strip() for x in ops.split(",")]
    at = next((k for k, x in enumerate(o) if " ptr [" in x), None)
    if at is None or o[at].split()[0] not in SIZES or "fs:" in ops:
        return None
    size, out = SIZES[o[at].split()[0]], Counter()
    if m in ("cmp", "test"):
        k = number(o[1 - at])
        if k is None:
            out = Counter((0, 1, 2, 3))
        else:
            out = Counter((0, k, ~k & 0xFFFFFFFF) if m == "test"
                else ((k - 1) & 0xFFFFFFFF, k, k, k, k, k, (k + 1) & 0xFFFFFFFF))
    elif m in ("mov", "movzx", "movsx") and at == 1 and o[0] in PARTS and PARTS[o[0]] != 4:
        out = asked(listing, a + n, PARTS[o[0]])
    elif m == "fld" and size == 4:
        b = a + n
        for _ in range(6):
            if b not in listing:
                break
            n2, m2, ops2 = listing[b]
            if m2 in ("fcom", "fcomp") and (slot := slot_of(ops2)) is not None and (v := constant_at(slot)) is not None:
                f = struct.unpack("<f", struct.pack("<I", v))[0]
                if abs(f) < 1e30:
                    out = Counter(struct.unpack("<I", struct.pack("<f", x))[0] for x in (f, f + 1, f - 1, -f, f * 2))
            if m2 in ("fstp", "call", "jmp"):
                break
            b += n2
    return (size, out) if out else None


class Stack:
    """The argument bytes each of a function's indirect calls drops. esp is
    followed relative to the entry as a sum of numbers and unknowns, one per
    such call."""
    def __init__(self, code, listing, pops_of, imports):
        self.code, self.listing, self.pops_of, self.imports = code, listing, pops_of, imports
        self.weak = []  # those of a jump to another function, which expects what this one got
        self.equations = []  # {unknown: 1 or -1 ..., None: constant} that come to 0
        self.guess = {}
        self.solved = self.run()

    def run(self):
        L, seen = self.listing, {}
        inside = set(self.code.insns(L))
        zero = ((), 0)
        # address, esp, ebp when it is a copy of esp, dwords pushed since the last call,
        # the registers the function has written and, where it is one, the import each holds
        work = [(self.code.addr, zero, None, 0, {})]
        while work:
            a, esp, ebp, pushed, regs = work.pop()
            regs = dict(regs)
            while True:
                if a not in inside:
                    break
                if a in seen:
                    self.equal(seen[a], esp)
                    break
                seen[a] = esp
                n, m, ops = L[a]
                o = [x.strip() for x in ops.split(",")] if ops else []
                if m == "ret":
                    self.equal(esp, zero)
                    break
                if m in ("push", "pushfd"):
                    # (its caller's: no argument)
                    saved = bool(o) and o[0] in ("ebx", "ebp", "esi", "edi") and o[0] not in regs
                    esp, pushed = add(esp, -4), 0 if saved else pushed + 1
                elif m in ("pop", "popfd"):
                    if o and o[0] == "esp":
                        break
                    if o and o[0] == "ebp":
                        ebp = None
                    esp, pushed = add(esp, 4), max(0, pushed - 1)
                elif m in ("add", "sub") and o and o[0] == "esp":
                    k = number(o[1])
                    if k is None:
                        break
                    esp, pushed = add(esp, k if m == "add" else -k), 0 if m == "add" else pushed
                elif m == "and" and o[0] == "esp":
                    pass  # (an alignment, as if it were there: nothing after it depends on how far it goes)
                elif m == "leave":
                    if ebp is None:
                        break
                    esp, ebp = add(ebp, 4), None
                elif m == "mov" and o == ["ebp", "esp"]:
                    ebp = esp
                elif m == "mov" and o == ["esp", "ebp"] and ebp is not None:
                    esp = ebp
                elif m == "lea" and o[0] == "esp":
                    r = re.fullmatch(r"(?:dword ptr )?\[(esp|ebp)([+-]0x[0-9A-Fa-f]+)?\]", o[1])
                    from_ = (esp if r and r.group(1) == "esp" else ebp) if r else None
                    if from_ is None:
                        break
                    esp = add(from_, int(r.group(2) or "0", 16))
                elif o and o[0] == "esp" and m not in ("cmp", "test"):
                    break
                elif m == "call":
                    t = settings.branch_target(ops)
                    import_ = slot_of(ops) if t is None else None
                    import_ = regs.get(ops.strip()) if t is None and import_ is None else import_
                    if t is None and self.imports.get(import_) is not None:
                        esp, pushed = add(esp, self.imports[import_]), 0
                    elif t is not None:
                        k = self.pops_of(t)
                        if k is None:
                            break
                        esp, pushed = add(esp, k), 0
                    else:
                        after = L.get(a + n)
                        cleans = after and ((after[1] == "add" and after[2].startswith("esp,"))
                            or (after[1] == "pop" and after[2].strip() == "ecx"))
                        self.guess[a] = 0 if cleans else 4 * pushed
                        esp, pushed = (esp[0] + (a,), esp[1]), 0
                elif m == "jmp":
                    t = settings.branch_target(ops)
                    if t is None:
                        for x in self.code.tables.get(a, ()):
                            work.append((x, esp, ebp, pushed, regs))
                        break
                    if t not in inside:
                        self.equal(esp, zero, self.weak)
                    a = t
                    continue
                elif m.startswith("j") or m.startswith("loop"):
                    t = settings.branch_target(ops)
                    if t is not None:
                        work.append((t, esp, ebp, pushed, dict(regs)))
                elif m in ("int3", "hlt"):
                    break
                if o and o[0] in GPR and m not in ("push", "cmp", "test", "call"):
                    regs[o[0]] = slot_of(o[1]) if m == "mov" else None
                a += n
        return self.solve()

    def equal(self, x, y, to=None):
        e = {None: x[1] - y[1]}
        for a in x[0]:
            e[a] = e.get(a, 0) + 1
        for a in y[0]:
            e[a] = e.get(a, 0) - 1
        e = {k: v for k, v in e.items() if v or k is None}
        if len(e) > 1:
            (self.equations if to is None else to).append(e)

    def solve(self):
        known = {}
        left, weak = self.equations, self.weak
        while True:
            rest, found = [], False
            for e in left:
                e = dict(e)
                for a in [a for a in e if a in known]:
                    e[None] += e.pop(a) * known[a]
                unknown = [a for a in e if a is not None]
                if len(unknown) == 1:
                    v = -e[None] / e[unknown[0]]
                    whole = v == int(v) and 0 <= v <= 128 and v % 4 == 0
                    known[unknown[0]] = int(v) if whole else self.guess[unknown[0]]
                    found = True
                elif unknown:
                    rest.append(e)
            left = rest
            if not found and weak:
                left, weak = left + weak, []
                continue
            if not found:
                # Only sums are known: the first call gets what was pushed for it.
                first = min((a for e in left for a in e if a is not None), default=None)
                if first is None:
                    break
                known[first] = self.guess[first]
        return {a: known.get(a, g) for a, g in self.guess.items()}


def add(x, k):
    return x[0], x[1] + k


def number(text):
    return int(text, 0) if re.fullmatch(r"0x[0-9A-Fa-f]+|\d+", text) else None


def slot_of(operand):
    """The address a dword operand names outright, or None."""
    r = re.fullmatch(r"dword ptr \[0x([0-9A-Fa-f]+)\]", operand.strip())
    return int(r.group(1), 16) if r else None


def st_reads(listing, a, limit=40):
    """The x87 values the code at a reads before loading them, along its fall-through path to the next call or ret."""
    need = depth = 0
    for _ in range(limit):
        if a not in listing:
            break
        n, m, ops = listing[a]
        if m in ("call", "ret", "int3"):
            break
        if m == "jmp":
            a = settings.branch_target(ops)
            continue
        if m.startswith("f"):
            effect = settings.x87_effect(m, ops)
            if effect is None:
                break
            for r in effect[0]:
                need = max(need, r + 1 - depth)
            depth += effect[1]
        a += n
    return min(need, 8)


def drops(code, listing):
    """What its rets drop beyond the return address, if they agree."""
    found = {number(listing[a][2].strip()) or 0 if listing[a][2].strip() else 0 for a in code.insns(listing)
        if listing[a][1] == "ret"}
    return found.pop() if len(found) == 1 else None


def form(m, ops):
    """An instruction's form: its mnemonic and the kinds of its operands."""
    def kind(o):
        o = o.strip()
        if "[" in o:
            size = o.split(" ptr ")[0] if " ptr " in o else "m"
            return {"byte": "m8", "word": "m16", "dword": "m32", "qword": "m64", "tbyte": "m80", "xmmword": "m128",
                "mmword": "m64"}.get(size, size)
        if o in GPR:
            return "r32"
        if re.fullmatch(r"[abcd][lh]", o):
            return "r8"
        if re.fullmatch(r"[abcd]x|[sd]i|[sb]p", o):
            return "r16"
        if re.fullmatch(r"st\d?", o):
            return "st" if o in ("st", "st0") else "st(i)"
        if re.fullmatch(r"xmm\d", o):
            return "xmm"
        if re.fullmatch(r"mm\d", o):
            return "mm"
        return "imm" if re.fullmatch(r"-?(0x)?[0-9A-Fa-f]+", o) else o
    return (m + " " + ", ".join(kind(o) for o in ops.split(","))).strip() if ops.strip() else m


def derive(build, listing, image, stubs):
    """Everything above, as plain bytes and dicts the workers load. stubs: for
    each import's slot the address it gets there and the argument bytes it drops, or None."""
    lo, hi = build["module"]
    code_lo, code_hi = build["code"]
    functions = {a: c for a, c in build["functions"].items() if lo <= a < hi}
    flags = bytearray(2 * (code_hi - code_lo))
    special_at = bytearray(4 * (code_hi - code_lo))
    specials, numbers = [Special()], {}  # each once, by its bytes

    wanted, lists = [], {}

    def wanted_list(values):
        """Where a set of values is in the table of them, as engine.cpp reads it."""
        values = tuple(sorted(values.elements())[:255])  # (each as often as it is asked for)
        if values not in lists:
            lists[values] = len(wanted) << 8 | len(values)
            wanted.extend(values)
        return lists[values]

    def constant_at(slot):
        fixed = lo <= slot <= lo + len(image) - 4 and not any(a <= slot < b for a, b in build["writable"])
        return struct.unpack_from("<I", image, slot - lo)[0] if fixed else None

    def flag(a, bits):
        struct.pack_into("<H", flags, 2 * (a - code_lo), struct.unpack_from("<H", flags, 2 * (a - code_lo))[0] | bits)
    tables = {at for c in functions.values() for at in c.tables}
    called = set()
    for a, (n, m, ops) in listing.items():
        bits = INSN
        target = settings.branch_target(ops) if m[0] in "jlc" else None
        if m == "call":
            bits |= CALL | (0 if target is not None else POINTER)
            if target is not None:
                called.add(target)
        elif m == "jmp":
            bits |= JUMP if target is not None else POINTER if a not in tables else JUMP
        elif target is not None:
            bits |= JUMP
        elif m == "ret":
            bits |= RET
        bits |= flags_of(m, ops) | (X87 if m[0] == "f" and m != "femms" else 0)
        s = special_of(a, n, m, (m + " " + ops).strip())
        if target is not None and m[1:] in CONDITIONS:
            s = Special(0, a + n, target, arg=CONDITIONS[m[1:]])
            bits |= COND
        elif a in tables:
            s = Special(0, 0, 0, -1, -1, 1)
            if ops.strip() in GPR:
                s.base, s.arg = GPR[ops.strip()], 1
            else:
                s.base, s.index, s.scale, s.disp = memory_operand(ops)
            bits |= TABLE
        elif s is None or s.what == RANGE:
            load = steered(listing, a, constant_at)
            if load and s is None:
                s = Special(STEER, 0, 0, -1, -1, 1, -1, -1, 0, 0, load[0], wanted_list(load[1]))
                s.base, s.index, s.scale, s.disp = memory_operand(ops)
            elif load:
                s.what |= STEER
                s.base, s.index, s.scale, s.disp = memory_operand(ops)
                s.bytes, s.wanted = load[0], wanted_list(load[1])
        if s:
            k = numbers.setdefault(bytes(s), len(specials))
            if k == len(specials):
                specials.append(s)
            struct.pack_into("<I", special_at, 4 * (a - code_lo), k)
            bits |= 0 if bits & (COND | TABLE) else SPECIAL
        flag(a, bits)
    for a in called | set(functions):
        if code_lo <= a < code_hi:
            flag(a, ENTRY)

    # What calls drop.
    dropped = {a: drops(c, listing) for a, c in functions.items()}

    def tail_target(c):
        ends = {settings.branch_target(listing[a][2]) for a in c.insns(listing) if listing[a][1] == "jmp"}
        return next(iter(ends)) if len(ends) == 1 else None
    for a, c in functions.items():  # an import's thunk drops what the import does
        m, ops = listing[a][1:]
        slot = re.fullmatch(r"dword ptr \[0x([0-9A-Fa-f]+)\]", ops.strip()) if m == "jmp" else None
        if slot and int(slot.group(1), 16) in stubs:
            dropped[a] = stubs[int(slot.group(1), 16)][1]
    for _ in range(3):  # a function that only jumps on drops what its target does
        for a, c in functions.items():
            if dropped[a] is None and (t := tail_target(c)) in functions:
                dropped[a] = dropped[t]
    glue = set(build["stack_glue"])
    runs = {a for a, c in functions.items() if c.inline or a in glue or (c.proven < 0 and dropped[a] is None)}
    always = {a for a in runs if functions[a].inline or a in glue}
    # (one whose stack isn't followed to an unchanged esp: alloca's probe, a shared epilogue)
    for a, c in functions.items():
        if c.proven < 0 and a not in runs and moves_stack(c, listing):
            runs.add(a)
            always.add(a)

    def pops_of(t):
        return None if t in runs and t not in functions else None if t in glue else dropped.get(t)
    imports = {slot: pops for slot, (_, pops) in stubs.items()}
    sites, by_slot = {}, {}
    for c in functions.values():
        inside = set(c.insns(listing))
        solved = None
        for a in sorted(inside):
            n, m, ops = listing[a]
            if m != "call" or a + n in sites:
                continue
            t = settings.branch_target(ops)
            pops = dropped.get(t)
            if t is None:
                if solved is None:
                    solved = Stack(c, listing, pops_of, imports).solved
                pops = solved.get(a)
                slot = re.fullmatch(r"dword ptr \[0x([0-9A-Fa-f]+)\]", ops.strip())
                if slot and int(slot.group(1), 16) in stubs:
                    by_slot.setdefault(int(slot.group(1), 16), []).append(a + n)
            sites[a + n] = Site(a + n, -1 if pops is None else pops, t is None, a + n not in inside,
                st_reads(listing, a + n), 0, wanted_list(w) if (w := asked(listing, a + n, 0)) else 0)
    # An import's calls agree: the name's own count where it is known, else what most of its callers expect.
    for slot, at in by_slot.items():
        counts = [sites[r].pops for r in at if sites[r].pops >= 0]
        pops = stubs[slot][1] if stubs[slot][1] is not None else max(set(counts), key=counts.count) if counts else 0
        for r in at:
            sites[r].pops = pops

    ranges, table = [], []
    for a in sorted(functions):
        c = functions[a]
        table.append(Function(a, c.touched, -1 if dropped[a] is None else dropped[a], (3 if a in always else 1)
            if a in runs else 0, len(ranges),
            len(c.ranges)))
        ranges += [Range(*r) for r in c.ranges]
    for t in sorted(called - set(functions)) + sorted(at for at, _ in stubs.values()):  # never run
        pops = next((p for at, p in stubs.values() if at == t), None)
        table.append(Function(t, 0xFFFFFFFF, -1 if pops is None else pops, 2, 0, 0))
    table.sort(key=lambda f: f.addr)

    # Tables of functions in the data: two or more in a row.
    vtables = []
    for s_lo, s_hi in build["data"]:
        run = 0
        for a in range(s_lo, min(s_hi, lo + len(image)) - 3, 4):
            v = struct.unpack_from("<I", image, a - lo)[0]
            run = run + 1 if v in functions else 0
            if run == 2:
                vtables.append(a - 4)
    words = {a: sorted(constants(c, listing, image, lo)) for a, c in functions.items()}

    never = never_return(functions, listing, build["no_return"])
    graphs = {a: graph(c, listing, never) for a, c in functions.items()}
    out = sorted({a: to for g in graphs.values() for a, to in ways_out(g)}.items())

    def packed(kind, items):
        return bytes((kind * max(1, len(items)))(*items))
    return {"flags": bytes(flags), "special_at": bytes(special_at), "specials": packed(Special, specials),
        "functions": packed(Function, table),
            "ranges": packed(Range, ranges), "sites": packed(Site,
                [sites[a] for a in sorted(sites)]), "writable": packed(Range, [Range(*r) for r in build["writable"]]),
            "wanted": struct.pack(f"<{max(1, len(wanted))}I",
                *(wanted or [0])), "vtables": struct.pack(f"<{len(vtables)}I", *vtables),
                "words": {a: struct.pack(f"<{len(w)}I", *w) for a, w in words.items()},
            "code": (code_lo, code_hi), "module": (lo,
                hi), "runs": len(runs), "x87_args": build["x87_args"], "glue_pops": build["glue_pops"],
            "spans": {a: c.ranges for a, c in functions.items()},
            "graphs": graphs, "ways_out": struct.pack(f"<{2 * len(out)}I",
                *(x for p in out for x in p)), "flags_read": set().union(*(flags_read(g, listing)
                for g in graphs.values()))}


def moves_stack(c, listing):
    """Whether esp is set from somewhere else than the function's own frame (xchg eax, esp; mov esp, eax)."""
    own = [listing[a][1:] for a in c.insns(listing)]
    frame = any(m == "leave" or m == "mov" and re.fullmatch(r"esp,\s*ebp", ops) for m, ops in own)
    for m, ops in own:
        if m == "sub" and re.fullmatch(r"esp,\s*e[a-d]x", ops) and not frame:  # (the C runtime's __SEH_prolog)
            return True
        if m == "xchg" and "esp" in ops and "[" not in ops:
            return True
        if m == "mov" and re.match(r"esp,(?!\s*(ebp\b|dword ptr \[ebp))", ops):  # ([ebp-...]: after an exception)
            return True
    return False


def constants(c, listing, image, base):
    """The numbers the function compares with (an immediate, or a float in its read-only data)."""
    out = set()
    for a in c.insns(listing):
        _, m, ops = listing[a]
        if m in ("cmp", "sub", "test", "and", "add", "xor") and "," in ops:
            v = number(ops.rsplit(",", 1)[1].strip())
            if v and not (m in ("sub", "add") and ops.startswith("esp")):
                out.add(v & 0xFFFFFFFF)
                if v < 256 and m == "cmp" and re.match(r"([abcd][lh]|byte)", ops):
                    out.add(v * 0x01010101)
        elif m in ("fcom", "fcomp", "fadd", "fsub", "fld") and (r := re.fullmatch(r"dword ptr \[0x([0-9A-Fa-f]+)\]",
            ops.strip())):
            k = int(r.group(1), 16) - base
            if 0 <= k <= len(image) - 4:
                out.add(struct.unpack_from("<I", image, k)[0])
    return set(sorted(out)[:400])
