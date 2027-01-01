#!/usr/bin/env python3
"""Differential test: the lifted C++ against the original x86 code under Unicorn.

For every lifted function, many trials. Each starts both sides from one state
made from a seed (registers, x87 and xmm registers, arguments, and memory that
comes to be page by page as the original touches it), runs the original's bytes
in Unicorn and the lifted function, and compares what they leave: the general,
xmm, x87 and MMX registers, the x87's top, tags and control word, and every
page of memory either could have written. engine.cpp does this; tables.py works
out what it needs to know of the program.

A trial where the original faults must trap in the lifted code too; one that
runs past the instruction budget is given up. Neither counts as a comparison.
What counts is an instruction that ran in a trial both sides finished alike.

Usage:
  difftest.py --qilin build/qilin --game <the game's folder> --lib build/qilin_difftest.dll \
      --gen <what it was built from>
              [--module binkw32.dll] [--work DIR] [--jobs N] [--seconds N] [--trials N] [--test ADDR,...]

--lib is CMake's target qilin_difftest, from QILIN_GEN_DIR (the same --gen).

The functions are run in chunks, each in a process of its own whose result is
a file in --work. --seconds stops starting chunks after about that long; the
same command goes on from there, and the report always covers what is done so
far. --fresh starts over. --round 1, 2 ... goes over the instructions the
rounds before left out, with other seeds and a larger budget.

  difftest.py ... --replay ADDR:K     one trial again, with its path
  difftest.py ... --report            only the report

Exit status 1 if any function mismatches. Needs: pip install unicorn mpmath
"""
import argparse
import array
import base64
import ctypes as C
import fractions
import glob
import hashlib
import json
import math
import os
import pickle
import random
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import settings  # noqa: E402
import tables  # noqa: E402

DEFAULT_WORK = os.path.join(tempfile.gettempdir(), "qilin-difftest")
IMPORTS = 0xF0000000  # each import's stand-in address, as the runtime's natives have
STATUS = ("pass", "pass-nan", "pass-x87wide", "pass-noreturn", "fail", "fault-both", "budget", "quirk", "stray")
GPRS = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")
PC24, PC53 = 0x007F, 0x027F  # the game's precision once Direct3D has made its device, and before and on other threads

# The kinds of words a trial is made of (engine.cpp's word()), in weights of 256:
# zero, 0-8, a byte, an object, inside one, a common float, a float, any bits, one of the function's
# constants, a string, -1 or -2, a constant +- 1.
MIX = {
    "objects": (30, 40, 10, 90, 10, 16, 24, 4, 16, 8, 4, 4),
    "numbers": (40, 76, 26, 32, 0, 20, 30, 6, 14, 4, 4, 4),
    "floats": (16, 20, 4, 48, 2, 40, 114, 2, 8, 0, 1, 1),
    "zeros": (150, 30, 4, 48, 0, 8, 8, 0, 6, 0, 1, 1),
    "constants": (20, 30, 8, 50, 0, 10, 14, 2, 90, 6, 6, 20),
    "pointers": (10, 10, 2, 200, 16, 2, 4, 0, 8, 4, 0, 0),
    "strings": (20, 30, 20, 50, 4, 4, 8, 2, 30, 80, 4, 4),
}
assert all(sum(m) == 256 for m in MIX.values())
# (memory, arguments, answers): taken in turn
PLANS = (("objects", "pointers", "objects"), ("numbers", "objects", "numbers"), ("floats", "pointers", "floats"),
    ("zeros", "pointers", "numbers"),
         ("constants", "objects", "constants"), ("strings", "strings", "objects"), ("numbers", "constants",
             "constants"),
         ("constants", "pointers", "zeros"), ("objects", "numbers", "zeros"), ("floats", "floats", "objects"))


class Trial(C.Structure):
    _fields_ = [("fn", C.c_uint32), ("deep", C.c_uint32), ("seed", C.c_uint64), ("fpcw", C.c_uint32),
        ("budget", C.c_uint32), ("x87", C.c_uint32),
                ("glue", C.c_uint32), ("heap", C.c_uint8 * 12), ("argument", C.c_uint8 * 12), ("answer",
                    C.c_uint8 * 12), ("vtables", C.c_uint32),
                ("data", C.c_uint32), ("steer", C.c_uint32), ("frame", C.c_uint32), ("turns", C.c_uint32), ("force",
                    C.c_uint32), ("at", C.c_uint32 * 8), ("seeds", C.c_uint64 * 8)]


class Result(C.Structure):
    _fields_ = [("status", C.c_int32), ("insns", C.c_uint32), ("pages", C.c_uint32), ("calls", C.c_uint32),
        ("fresh", C.c_uint32), ("reached", C.c_uint32), ("regs", C.c_uint32 * 8),
                ("detail", C.c_char * 480)]


class X80(C.Structure):
    _fields_ = [("mant", C.c_uint64), ("se", C.c_uint16)]


def x80_exact(mant, se):
    """An 80-bit value as an exact Fraction, or None for an infinity or NaN."""
    e = se & 0x7FFF
    if e == 0x7FFF:
        return None
    q = fractions.Fraction(mant, 1 << 63) * fractions.Fraction(2) ** (max(e, 1) - 16383)
    return -q if se >> 15 else q


def correct_transcendental(mnem, x, y):
    """The correctly rounded double of the x87 transcendental at the operands
    x = ST(0), y = ST(1), or None where the operands are special (zeros,
    infinities, NaNs, out of range, x <= 0 or 1 for fyl2x): there the engine
    leaves Unicorn's answer.

    The lifted registers are doubles: an operand the original holds to 64
    bits (fldln2's ln 2, a tbyte load) is the double nearest it there, so the
    specification is the function of the operands rounded to double."""
    import mpmath
    try:
        x = None if x is None else fractions.Fraction(float(x))
        y = None if y is None else fractions.Fraction(float(y))
    except OverflowError:
        return None
    if x is None or x == 0 or (mnem in ("fpatan", "fyl2x") and (y is None or y == 0)):
        return None
    if mnem in ("fsin", "fcos", "fptan") and abs(x) >= 2 ** 63:
        return None
    if mnem == "fyl2x" and (x <= 0 or x == 1):
        return None
    mpmath.mp.prec = 320
    mx = mpmath.mpf(x.numerator) / x.denominator  # exact: the denominator is a power of two
    if mnem == "fsin":
        v = mpmath.sin(mx)
    elif mnem == "fcos":
        v = mpmath.cos(mx)
    elif mnem == "fptan":
        v = mpmath.tan(mx)
    elif mnem == "f2xm1":
        v = mpmath.expm1(mx * mpmath.log(2))
    else:
        my = mpmath.mpf(y.numerator) / y.denominator
        v = mpmath.atan2(my, mx) if mnem == "fpatan" else my * mpmath.log(mx, 2)
    sign, man, exp, _ = v._mpf_
    q = fractions.Fraction(-int(man) if sign else int(man)) * fractions.Fraction(2) ** int(exp)
    try:
        return float(q)  # correctly rounded, subnormals included
    except OverflowError:
        return math.copysign(math.inf, q)


TRANSCENDENTAL = C.CFUNCTYPE(C.c_int, C.c_int, C.POINTER(X80), C.POINTER(X80), C.POINTER(C.c_double))


@TRANSCENDENTAL
def transcendental(which, x, y, out):
    try:
        name = next(k for k, v in tables.WHICH.items() if v == which)
        r = correct_transcendental(name, x80_exact(x[0].mant, x[0].se), x80_exact(y[0].mant, y[0].se))
        if r is None:
            return 0
        out[0] = r
        return 1
    except Exception as e:  # never into the C++ frames
        print(f"transcendental: {e!r}", file=sys.stderr)
        return 0


# ---------------------------------------------------------------- what the engine is given
def stdcall_bytes():
    """{name: argument bytes} of Windows' functions, from the decorated names
    in the SDK's 32-bit import libraries, where this computer has them."""
    out = {}
    for lib in glob.glob("C:/Program Files (x86)/Windows Kits/10/Lib/*/um/x86/*.[Ll]ib"):
        if os.path.basename(lib).lower() in ("kernel32.lib", "user32.lib", "gdi32.lib", "advapi32.lib", "shell32.lib",
            "ole32.lib",
                                             "oleaut32.lib", "version.lib", "winmm.lib"):
            for name, n in re.findall(rb"\0_(\w+)@(\d+)(?=\0)", open(lib, "rb").read()):
                out[name.decode()] = int(n)
    return out


# Imports that never return, by the C library's and Windows' own definition.
NO_RETURN = {"_CxxThrowException", "longjmp", "exit", "_exit", "_amsg_exit", "abort", "ExitProcess", "ExitThread",
    "?terminate@@YAXXZ", "?_Nomemory@std@@YAXXZ"}


def import_stubs(path):
    """{slot: (the address it gets, the argument bytes the import drops or None)}"""
    sizes, out = stdcall_bytes(), {}
    for line in open(path):
        m = re.match(r"([0-9A-Fa-f]{8})\s+(\S+)\s+(\S+)", line)
        if not m:
            continue
        slot, module, name = int(m.group(1), 16), m.group(2).lower(), m.group(3)
        decorated = re.fullmatch(r"_\w+@(\d+)", name)
        pops = (0 if module.startswith("msvcr") and not name.startswith("?") or "@@YA" in name  # (__cdecl)
                else int(decorated.group(1)) if decorated else sizes.get(name))
        out[slot] = (IMPORTS + 16 * len(out), pops)
    return out


def prepare(args):
    """Runs qilin and writes the tables, once for the library and lift given."""
    gen, lib = os.path.abspath(args.gen), os.path.abspath(args.lib)
    if not os.path.exists(os.path.join(gen, "hooks.txt")):
        sys.exit(f"{gen} is the lift itself: give the copy hooks.py makes of it, which --lib has to be built from")
    stamp = hashlib.sha256()
    for path in (lib, os.path.join(gen, "functions.txt"), os.path.join(HERE, "tables.py"),
        os.path.join(HERE, "settings.py")):
        stamp.update(open(path, "rb").read())
    stamp.update(repr((args.module.lower(), args.seed)).encode())
    stamp = stamp.hexdigest()
    path = os.path.join(args.work, "tables.pickle")
    if os.path.exists(path):
        with open(path, "rb") as f:
            old = pickle.load(f)
        if old["stamp"] == stamp:
            return old
        if not args.fresh and glob.glob(os.path.join(args.work, "chunk.*.json")):
            sys.exit(f"{args.work} holds results of another build, module or seed: --fresh throws them away")
    forget(args.work)

    def qilin(command, *more):
        subprocess.run([args.qilin, command, args.game, *more, "--module", args.module], check=True,
            stdout=subprocess.DEVNULL)
    image, insns, imports, info = (os.path.join(args.work, n)
        for n in ("image.bin", "insns.txt", "imports.txt", "info.json"))
    qilin("image", image)
    qilin("insns", "-o", insns)
    qilin("info", "--json", info)
    with open(imports, "w") as f:
        subprocess.run([args.qilin, "imports", args.game, "--module", args.module], check=True, stdout=f)
    build = settings.derive(gen, insns, args.module)
    print(settings.describe(build), flush=True)
    stubs = import_stubs(imports)
    build["no_return"] = {int(w[0], 16) for w in map(str.split, open(imports)) if len(w) > 2 and w[2] in NO_RETURN}
    lo, hi = build["module"]
    data = bytearray(open(image, "rb").read())
    data += bytes(-len(data) % 4096 + 0)
    data += bytes(max(0, ((hi + 4095) & ~4095) - lo - len(data)))
    build["module"] = (lo, lo + len(data))
    for slot, (at, _) in stubs.items():
        struct.pack_into("<I", data, slot - lo, at)
    sections = json.load(open(info))["sections"]
    spans = [(int(s["va"], 16), int(s["va"], 16) + s["vsize"], s["writable"]) for s in sections if not s["code"]]
    build["writable"] = [(a, (b + 4095) & ~4095) for a, b, w in spans if w]
    build["data"] = [(a, b) for a, b, _ in spans]
    build["functions"] = tables.read_functions(gen)
    t = tables.derive(build, build["listing"], bytes(data), stubs)
    t.update(stamp=stamp, image=bytes(data), lib=lib, insns={a: (n, tables.form(m, o)) for a,
        (n, m, o) in build["listing"].items()})
    t["secondary"] = {int(x, 16) for x in open(os.path.join(gen, "secondary.txt")).read().split()}
    with open(path, "wb") as f:
        pickle.dump(t, f)
    return t


def forget(work):
    for f in glob.glob(os.path.join(work, "chunk.*")) + glob.glob(os.path.join(work, "tables.pickle")):
        os.remove(f)


class Engine:
    def __init__(self, t):
        import unicorn
        from unicorn import x86_const as x
        path = next(p for root in unicorn.__path__ for p in glob.glob(os.path.join(root, "**", "*"), recursive=True)
                    if re.fullmatch(r"(unicorn\.dll|libunicorn\.(so(\.\d+)*|\d*\.?dylib))", os.path.basename(p)))
        names = ["EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI", "EIP", "EFLAGS", "FPCW", "FPSW", "FPTAG",
            "MXCSR", "CR0", "CR4", "GDTR",
                 "CS", "SS", "DS", "ES", "FS", "XMM0", "FP0"]
        regs = [getattr(x, "UC_X86_REG_" + n) for n in names]
        self.t, self.lib = t, C.CDLL(t["lib"])
        L = self.lib
        if L.qe_sizes() != C.sizeof(tables.Special) | C.sizeof(tables.Function) << 8 | \
                C.sizeof(tables.Site) << 16 | C.sizeof(tables.Range) << 24 or \
                L.qe_trial_sizes() != C.sizeof(Trial) | C.sizeof(Result) << 16:
            sys.exit("the library and tables.py disagree about the tables' layout")
        if e := L.qe_open(path.encode(), (C.c_int * len(regs))(*regs), len(regs)):
            sys.exit(f"cannot open Unicorn at {path} ({e})")
        (lo, hi), (code_lo, code_hi) = t["module"], t["code"]
        L.qe_covered.restype = C.POINTER(C.c_uint8)
        L.qe_marks.restype = C.POINTER(C.c_uint16)
        if e := L.qe_module(t["image"], lo, hi, code_lo, code_hi, t["flags"], t["special_at"]):
            sys.exit(f"Unicorn: error {e}")

        def count(name, kind):
            return len(t[name]) // C.sizeof(kind)
        L.qe_tables(t["specials"], count("specials", tables.Special), t["functions"],
            count("functions", tables.Function), t["ranges"],
                    count("ranges", tables.Range), t["sites"], count("sites",
                        tables.Site), t["writable"], count("writable", tables.Range),
                    t["vtables"], len(t["vtables"]) // 4, t["wanted"], len(t["wanted"]) // 4)
        L.qe_ways_out(t["ways_out"], len(t["ways_out"]) // 8)
        L.qe_transcendental(transcendental)
        L.qe_path.argtypes = [C.POINTER(C.POINTER(C.c_uint32))]

    def words(self, fn):
        w = self.t["words"].get(fn, b"")
        self.lib.qe_words(w, len(w) // 4)

    def graph(self, fn, want):
        """The function's blocks, for forced trials."""
        blocks, edges = self.t["graphs"][fn], []
        nodes = (tables.Node * len(blocks))()
        for k, (first, last, to) in enumerate(blocks):
            nodes[k] = tables.Node(first, last, len(edges), len(to))
            edges += to
        self.lib.qe_graph(nodes, len(blocks), (C.c_int32 * len(edges))(*edges), len(edges), want)

    def covered(self):
        """For each byte of code the matching trials it ran in, and the marks they left (engine.cpp)."""
        lo, hi = self.t["code"]
        return bytes(C.cast(self.lib.qe_covered(), C.POINTER(C.c_uint8 * (hi - lo))).contents) + \
            bytes(C.cast(self.lib.qe_marks(), C.POINTER(C.c_uint8 * (2 * (hi - lo)))).contents)

    def went(self):
        """The way the last forced trial went, for the recipe of one that goes the same."""
        p = C.POINTER(C.c_uint16)()
        n = self.lib.qe_went(C.byref(p))
        way = bytes(C.cast(p, C.POINTER(C.c_uint16 * n)).contents)
        return base64.urlsafe_b64encode(zlib.compress(way, 9)).decode() \
            if n else ""

    def run(self, fn, recipe, seed, budget):
        """One trial of a function. Its recipe is "k", from which with fn and the
        seed everything follows, or "k/at.seed/..." with turns (engine.cpp's Trial)."""
        k, *turns = recipe.split("/")
        force, script = recipe.startswith("F"), b""
        if force:  # "Fk", or "Fk/way"
            if turns:
                script, turns = zlib.decompress(base64.urlsafe_b64decode(turns[0])), []
            k = k[1:]
        k = int(k)
        heap, argument, answer = (MIX[m] for m in PLANS[k % len(PLANS)])
        rng = random.Random(f"{seed}:{fn}:{k}")
        given = self.t["x87_args"].get(fn, 0) or (1 if rng.random() < 0.1 else 0)
        budget *= 10 if k % 16 == 5 else 1  # (mostly a short one: what runs on is a loop on made-up numbers)
        trial = Trial(fn, int(k % 4 == 3), rng.getrandbits(64), PC53 if k % 5 == 4 else PC24, budget, min(given, 8),
            self.t["glue_pops"].get(fn, 0),
                      heap, argument, answer, rng.choice((0, 128, 256)), rng.choice((0, 0, 64, 160)), rng.choice((0,
                          128, 200, 240)) if k else 0,
                      int(fn in self.t["secondary"]))
        trial.turns = len(turns)
        if force:
            if k % 4:
                trial.steer = 0  # (what a test asks for is what it then keeps the code after it from)
            trial.force, trial.deep, trial.fpcw = 1, 2 if k % 3 == 2 else 0, PC53 if k % 5 in (1, 3) else PC24
            self.lib.qe_script((C.c_uint16 * (len(script) // 2)).from_buffer_copy(script), len(script) // 2)
        for j, turn in enumerate(turns):
            at, to = turn.split(".")
            trial.at[j], trial.seeds[j] = int(at), int(to, 16)
        r = Result()
        self.lib.qe_run(C.byref(trial), C.byref(r))
        return r

    def path(self):
        p = C.POINTER(C.c_uint32)()
        n = self.lib.qe_path(C.byref(p))
        return p[:n]


# ---------------------------------------------------------------- a chunk of functions, in a process of its own
def on_big_stack(f):
    """Lifted code nests on the host's stack as deeply as the guest's does."""
    threading.stack_size((255 if os.name == "nt" else 512) << 20)  # Python on Windows: under 256 MB
    out = []

    def body():
        try:
            out.append((f(), None))
        except BaseException as e:
            out.append((None, e))
    t = threading.Thread(target=body)
    t.start()
    t.join()
    if out[0][1]:
        raise out[0][1]
    return out[0][0]


def run_chunk(args, t, path):
    """Runs the functions named in path.todo and writes path."""
    funcs = json.load(open(path + ".todo"))
    E = Engine(t)
    per, fails, kept = {}, {}, {}
    done = set(json.load(open(path + ".crashed"))) if os.path.exists(path + ".crashed") else set()
    code_lo = t["code"][0]
    cover = E.lib.qe_covered()
    if args.before:
        size = t["code"][1] - code_lo
        C.memmove(cover, args.before[:size], size)
        C.memmove(E.lib.qe_marks(), args.before[size:], 2 * size)
    for f in funcs:
        if f in done:
            per[f] = {"crash": 1}
            continue
        with open(path + ".now", "w") as now:
            now.write(str(f))
        own = [a for lo, hi in t["spans"][f] for a in range(lo, hi) if a in t["insns"]]
        counts, idle, finished = Counter(), 0, 0
        E.words(f)
        start = time.monotonic()
        first = args.round * 1000
        rng = random.Random(f"{args.seed}:{f}:{first}:turns")
        good = [tuple(x) for x in args.good.get(str(f), [])] if args.round else []  # (recipe, its instructions)
        E.graph(f, args.want if args.force else 1)
        for k in range(first, first + args.trials):
            recipe = f"F{k}" if args.force else str(k)
            # a trial that got somewhere new, gone on with another way from some point of it
            if args.round and good and k % 4 and not args.force:
                base, n = good[-1 - min(int(rng.expovariate(0.25)), len(good) - 1)]
                head, *turns = base.split("/")
                at = rng.randrange(n + 1)
                turns = [x for x in turns if int(x.split(".")[0]) < at][:7] + [f"{at}.{rng.getrandbits(64):x}"]
                recipe = "/".join([head, *turns])
            try:
                r = E.run(f, recipe, args.seed, args.budget)
            except OSError as e:
                sys.exit(f"{f:08X}:{recipe} {e}")
            if r.reached and not args.force:
                good = (good + [(recipe, min(r.insns, 5000))])[-24:]
            s = STATUS[r.status]
            if s == "fail" and f in t["secondary"] and r.detail.startswith(b"returned to "):
                s = "fragment"  # entered in another function's frame: it returns through what a trial can't build
            counts[s] += 1
            if s == "fail" and len(fails.setdefault(f, [])) < 3:
                fails[f].append([recipe + ("/" + E.went() if args.force else ""), r.detail.decode(errors="replace")])
            finished += s.startswith("pass")
            idle = 0 if r.fresh or (r.reached and not args.force) else idle + 1
            if args.force:
                if (r.fresh or k == first) and not E.lib.qe_lacking():
                    break
                if idle >= args.idle:
                    counts["gave-up"] += 1
                    break
            elif finished >= args.enough and (idle >= args.idle or all(cover[a - code_lo] for a in own)):
                break
            if time.monotonic() - start > args.fn_seconds:
                counts["out-of-time"] += 1
                break
        per[f] = counts
        kept[f] = good
    with open(path + ".part", "w") as out:
        json.dump({"functions": {str(f): dict(c) for f, c in per.items()},
            "fails": {str(f): v for f, v in fails.items()}, "good": {str(f): v for f, v in kept.items()},
                   "covered": base64.b64encode(zlib.compress(E.covered())).decode()}, out)
    for end in (".todo", ".crashed", ".now"):
        if os.path.exists(path + end):
            os.remove(path + end)
    os.replace(path + ".part", path)


def run_all(args, t, funcs):
    """Chunks of functions in up to --jobs processes, until they or the time run out."""
    chunks = [funcs[k:k + args.chunk] for k in range(0, len(funcs), args.chunk)]
    todo = []
    for k, chunk in enumerate(chunks):
        path = os.path.join(args.work, f"chunk.{args.round}.{k:04}.json")
        if not os.path.exists(path):
            todo.append((path, chunk))
    random.Random(args.seed).shuffle(todo)  # a run cut short has been everywhere
    print(f"{len(chunks) - len(todo)} of {len(chunks)} chunks done before", flush=True)
    start, running = time.monotonic(), {}
    while todo or running:
        in_time = not args.seconds or time.monotonic() - start < args.seconds
        while todo and in_time and len(running) < args.jobs:
            path, chunk = todo.pop()
            with open(path + ".todo", "w") as f:
                json.dump(chunk, f)
            running[path] = (subprocess.Popen([sys.executable, *sys.argv, "--run-chunk", path]), time.monotonic())
        if not in_time and not running:
            print(f"out of time after {args.seconds} s: {len(todo)} chunks left; the same command goes on from here")
            return False
        time.sleep(0.2)
        for path, (p, since) in list(running.items()):
            if p.poll() is None:
                if time.monotonic() - since > args.chunk_seconds:
                    p.kill()
                    p.wait()
                else:
                    continue
            del running[path]
            if os.path.exists(path):
                continue
            # The process ended in the middle of a function: that one is set aside, the rest run again.
            at = int(open(path + ".now").read() or 0) if os.path.exists(path + ".now") else 0
            crashed = json.load(open(path + ".crashed")) if os.path.exists(path + ".crashed") else []
            print(f"  the chunk's process ended (status {p.returncode}) in {at:08X}", flush=True)
            if not at or at in crashed or len(crashed) > 8:
                print(f"  {os.path.basename(path)} given up")
                continue
            with open(path + ".crashed", "w") as f:
                json.dump(crashed + [at], f)
            todo.append((path, json.load(open(path + ".todo"))))
    return True


# ---------------------------------------------------------------- the report
def gather(args, t):
    """One chunk's file at a time: the covered bytes are or-ed, the counts added."""
    lo, hi = t["code"]
    covered, per, fails = 0, {}, {}  # (or-ed: counts are as many low bits)
    for path in sorted(glob.glob(os.path.join(args.work, "chunk.*.json"))):
        r = json.load(open(path))
        covered |= int.from_bytes(zlib.decompress(base64.b64decode(r["covered"])), "little")
        for f, c in r["functions"].items():
            per.setdefault(int(f), Counter()).update(c)
        for f, v in r["fails"].items():
            fails.setdefault(int(f), []).extend(v)
    return covered.to_bytes(3 * (hi - lo), "little"), per, fails


def report(args, t, covered, per, fails):
    lo = t["code"][0]
    insns = t["insns"]
    total = Counter()
    for c in per.values():
        total.update(c)
    passed = {f for f, c in per.items() if any(k.startswith("pass") for k in c)}
    spans = t["spans"]
    lifted = {a for s in spans.values() for b, e in s for a in range(b, e) if a in insns}
    ran = {a for a in lifted if covered[a - lo]}
    whole = sum(1 for f in per if all(a in ran for b, e in spans[f] for a in range(b, e) if a in insns))
    print(f"functions: {len(per)} of {len(spans)}; trials: {sum(v for k, v in total.items() if k != 'out-of-time')} "
          f"({', '.join(f'{k} {v}' for k, v in total.most_common())})")
    print(f"functions with a completed, matching trial: {len(passed)} ({100 * len(passed) / max(1, len(per)):.1f} %)")
    print(f"functions whose every instruction ran in one: {whole}")
    print(f"instructions run in a matching trial: {len(ran)} of {len(lifted)} ({100 * len(ran) / len(lifted):.2f} %)")
    marks = array.array("H", covered[t["code"][1] - lo:])
    natural = sum(1 for a in ran if marks[a - lo] & 1)
    x87 = {a for a in lifted if insns[a][1][0] == "f"}
    jumps = {last for blocks in t["graphs"].values() for _, last, to in blocks if len(to) == 2
             and insns[last][1][0] == "j" and not insns[last][1].startswith("jmp")}
    read = t["flags_read"] & lifted

    def share(what, some, all_):
        print(f"  {what}: {some} of {all_} ({100 * some / max(1, all_):.2f} %)")
    share("without a jump forced in it", natural, len(lifted))
    share("in a trial whose function returned (registers compared)", sum(1 for a in ran if marks[a - lo] & 256),
        len(lifted))
    for n in (2, 3, 8):
        share(f"in {n} trials or more", sum(1 for a in lifted if covered[a - lo].bit_count() >= n), len(lifted))
    share("x87 instructions at 24 bits", sum(1 for a in x87 if marks[a - lo] & 4), len(x87))
    share("x87 instructions at 53 bits", sum(1 for a in x87 if marks[a - lo] & 8), len(x87))
    single = sum(1 for a in x87 if marks[a - lo] & 16)
    print(f"  in a stretch that stayed in single precision: {single} x87 instructions")
    share("conditional jumps whose condition was both true and false by itself",
        sum(1 for a in jumps if marks[a - lo] & 192 == 192), len(jumps))
    share("instructions whose flags are read, and were", sum(1 for a in read if marks[a - lo] & 32), len(read))
    forms, seen = Counter(), Counter()
    for a in lifted:
        forms[insns[a][1]] += 1
        seen[insns[a][1]] += a in ran
    never = sorted((f for f in forms if not seen[f]), key=lambda f: -forms[f])
    print(f"instruction forms run: {len(forms) - len(never)} of {len(forms)}")
    with open(os.path.join(args.work, "report.txt"), "w") as out:
        print("instruction forms never run in a matching trial (and how many there are):", file=out)
        for f in never:
            print(f"  {forms[f]:6} {f}", file=out)
        print("functions with no completed trial:", file=out)
        for f in sorted(set(per) - passed):
            print(f"  {f:08X} {dict(per[f])}", file=out)
        print("blocks never run, by function (* no way leads there from the function's entry):", file=out)
        for f, blocks in sorted(t["graphs"].items()):
            lost = [k for k, (first, last, _) in enumerate(blocks) if first not in ran or last not in ran]
            if lost:
                got = tables.reached(f, blocks)
                print(f"  {f:08X} {dict(per.get(f, {}))}",
                    *(f"{'*' * (k not in got)}{blocks[k][0]:08X}-{blocks[k][1]:08X}"
                    for k in lost), file=out)
        print("functions by instructions never run:", file=out)
        left = {f: sum(1 for b, e in spans[f] for a in range(b, e) if a in insns and a not in ran) for f in per}
        for f in sorted(left, key=lambda f: -left[f]):
            if left[f]:
                print(f"  {f:08X} {left[f]:5} of {sum(1 for b, e in spans[f] for a in range(b, e) if a in insns)}",
                    file=out)
    print("never run: " + ", ".join(f"{f} ({forms[f]})" for f in never[:40]) + (" ..." if len(never) > 40 else ""))
    print(f"functions with a mismatch: {len(fails)}")
    for f in sorted(fails)[:args.show]:
        k, detail = fails[f][0]
        print(f"  {f:08X}:{k} {detail[:400]}")
    crashed = [f for f, c in per.items() if c["crash"]]
    if crashed:
        print("the process ended in: " + ", ".join(f"{f:08X}" for f in crashed))
    print(f"(the whole lists: {os.path.join(args.work, 'report.txt')})")
    return not fails and not crashed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--qilin", required=True)
    ap.add_argument("--game", required=True, help="the folder the game is installed in")
    ap.add_argument("--module", default="Pirates!.exe", help="the program, or a library lifted with it")
    ap.add_argument("--lib", required=True, help="the library to test (CMake's qilin_difftest)")
    ap.add_argument("--gen", required=True, help="the `qilin lift` output it was built from")
    ap.add_argument("--work", default=DEFAULT_WORK)
    ap.add_argument("--trials", type=int, default=60, help="at most, for a function")
    ap.add_argument("--enough", type=int, default=8, help="finished trials after which a function may be done")
    ap.add_argument("--idle", type=int, default=16, help="trials in a row that reach nothing new before it is")
    ap.add_argument("--budget", type=int, default=20000, help="instructions a trial may run")
    ap.add_argument("--fn-seconds", type=float, default=2.0)
    ap.add_argument("--test", help="comma-separated function addresses: only these, printed as they run")
    ap.add_argument("--replay", help="ADDR:K: one trial, in full")
    ap.add_argument("--memory", help="with --replay: addresses whose words both sides leave are shown")
    ap.add_argument("--accesses", action="store_true", help="with --replay: every read and write of the original's")
    ap.add_argument("--report", action="store_true", help="only report what --work holds")
    ap.add_argument("--round", type=int, default=0)
    ap.add_argument("--force", action="store_true", help="a round that forces its way to what lacks trials")
    ap.add_argument("--want", type=int, default=3,
        help="with --force: matching trials each instruction should have run in")
    ap.add_argument("--fresh", action="store_true", help="throw away the results --work holds")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--jobs", type=int, default=3)
    ap.add_argument("--chunk", type=int, default=100, help="functions a process runs")
    ap.add_argument("--chunk-seconds", type=float, default=280)
    ap.add_argument("--seconds", type=int, default=0, help="start no chunk after this long")
    ap.add_argument("--show", type=int, default=60, help="mismatches to print")
    ap.add_argument("--run-chunk", help=argparse.SUPPRESS)
    args = ap.parse_args()
    args.before = None
    os.makedirs(args.work, exist_ok=True)
    if args.run_chunk:
        with open(os.path.join(args.work, "tables.pickle"), "rb") as f:
            t = pickle.load(f)
        if args.round:
            args.before = open(os.path.join(args.work, "covered.bin"), "rb").read()
            args.good = {} if args.force else json.load(open(os.path.join(args.work, f"good.{args.round}.json")))
        on_big_stack(lambda: run_chunk(args, t, args.run_chunk))
        return
    if args.fresh:
        forget(args.work)
    t = prepare(args)
    args.fresh = False
    if "--fresh" in sys.argv:
        sys.argv.remove("--fresh")
    if args.replay or args.test:
        on_big_stack(lambda: by_hand(args, t))
        return
    if not args.report:
        funcs = sorted(t["spans"])
        if args.round:  # only what has instructions left
            covered, per, fails = gather(args, t)
            mine = os.path.join(args.work, f"round.{args.round}.json")
            if glob.glob(os.path.join(args.work, f"chunk.{args.round}.*")) and os.path.exists(mine):
                funcs = json.load(open(mine))
            else:
                lo = t["code"][0]
                want = args.want if args.force else 1
                marks = array.array("H", covered[t["code"][1] - lo:])
                funcs = [f for f in funcs if any(a in t["insns"] and (covered[a - lo].bit_count() < want
                    or (args.force and t["insns"][a][1][0] == "f" and marks[a - lo] & 12 != 12))
                    for b, e in t["spans"][f] for a in range(b, e))]
                json.dump(funcs, open(mine, "w"))
                open(os.path.join(args.work, "covered.bin"), "wb").write(covered)
                good = {}
                for path in sorted(glob.glob(os.path.join(args.work, "chunk.*.json"))):
                    for f, v in json.load(open(path))["good"].items():
                        good[f] = v  # (a round begins with the one before's)
                json.dump(good, open(os.path.join(args.work, f"good.{args.round}.json"), "w"))
        run_all(args, t, funcs)
    sys.exit(0 if report(args, t, *gather(args, t)) else 1)


def by_hand(args, t):
    E = Engine(t)
    if args.replay:
        fn, k = args.replay.split(":")
        todo = [(int(fn, 16), [k])]
    else:
        todo = [(int(f, 16), ["F" * args.force + str(k) for k in range(args.trials)]) for f in args.test.split(",")]
    E.lib.qe_trace(int(args.accesses))
    for f, ks in todo:
        if f not in t["spans"]:
            sys.exit(f"difftest: no lifted function at {f:08X}")
        E.words(f)
        E.graph(f, args.want)
        for k in ks:
            r = E.run(f, k, args.seed, args.budget)
            print(f"{f:08X}:{k} {STATUS[r.status]} insns {r.insns} calls {r.calls} pages {r.pages} new {r.fresh} "
                  f"{r.detail.decode(errors='replace')}")
            if args.replay:
                print(" ".join(f"{n}={v:08X}" for n, v in zip(GPRS, r.regs)))
                for a in [int(x, 16) for x in args.memory.split(",")] if args.memory else []:
                    print(f"{a:08X}: original", *(f"{E.lib.qe_word(a + 4 * j, 0) & 0xFFFFFFFF:08X}" for j in range(8)))
                    print(f"{a:08X}: lifted  ", *(f"{E.lib.qe_word(a + 4 * j, 1) & 0xFFFFFFFF:08X}" for j in range(8)))
                print("path: " + " ".join(f"{a:08X}" for a in E.path()))
                if k[0] == "F":
                    print("way: " + E.went())


if __name__ == "__main__":
    main()
