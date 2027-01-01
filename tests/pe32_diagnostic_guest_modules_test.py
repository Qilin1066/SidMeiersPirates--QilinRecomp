"""Check --guest-module with original synthetic DLLs: relocation, DllMain order, exports, thunks and callbacks."""

import hashlib
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from pe32_builder import Builder

KERNEL = "kernel32.dll"
MAIN_BASE, ALPHA_BASE, BETA_BASE = 0x42000000, 0x10000000, 0x18400000
WINDOW = range(0x18000000, 0x20000000)
FACTOR = 3


def alpha(*, refuse=False):
    """Prefers a base outside the module window, so every absolute address in it needs a relocation."""
    dll = Builder(ALPHA_BASE, dll=True)
    dll.variable("factor", bytes(4))
    dll.variable("handle", bytes(4))
    dll.variable("path", bytes(260))
    dll.label("entry")  # BOOL __stdcall DllMain(HINSTANCE, DWORD reason, LPVOID reserved)
    dll.emit("837c240801", "750b")  # Ignore every reason except DLL_PROCESS_ATTACH.
    dll.emit("837c240c00", "7402", "eb05", "31c0c20c00")  # A static load passes a nonzero reserved value.
    dll.emit("8b442404", "a3", ("abs", "handle"))
    dll.push(0, "path", 260)
    dll.emit("58")  # Replace the placeholder with the module handle.
    dll.emit("ff35", ("abs", "handle"))
    dll.call(KERNEL, "GetModuleFileNameA")
    dll.emit("85c0", "7502", "0f0b")
    dll.emit("c705", ("abs", "factor"), FACTOR)
    dll.emit("b8", 0 if refuse else 1, "c20c00")

    dll.label("add_scaled")  # stdcall (a + b) * factor
    dll.emit("8b442404", "03442408", "0faf05", ("abs", "factor"), "c20800")
    dll.label("seventh")
    dll.emit("b8", 0x77, "c3")
    dll.label("get_handle")
    dll.emit("a1", ("abs", "handle"), "c3")
    dll.label("get_path")
    dll.emit("b8", ("abs", "path"), "c3")
    dll.label("call_back")  # stdcall (function, value): function(function(value))
    dll.emit("ff742408", "ff542408", "50", "ff542408", "c20800")
    dll.label("compare")  # cdecl qsort comparator
    dll.emit("8b442404", "8b00", "8b4c2408", "2b01", "c3")
    dll.label("run_worker")  # Start worker(&counter) and wait for it.
    dll.push(0, 0, "worker", "counter", 0, 0)
    dll.call(KERNEL, "CreateThread")
    dll.emit("85c0", "7502", "0f0b", "6aff", "50")
    dll.call(KERNEL, "WaitForSingleObject")
    dll.emit("a1", ("abs", "counter"), "c3")
    dll.variable("counter", bytes(4))
    dll.label("worker")
    dll.emit("8b442404", "c700", 0x55, "b8", 0, "c20400")
    dll.label("missing")  # Reaches an import that nothing implements.
    dll.call("absent.dll", "Nothing")
    dll.emit("c3")

    dll.export("add_scaled", 1, "add_scaled")
    dll.export("get_handle", 2, "get_handle")
    dll.export("get_path", 3, "get_path")
    dll.export("call_back", 4, "call_back")
    dll.export("compare", 5, "compare")
    dll.export("run_worker", 6, "run_worker")
    dll.export(None, 7, "seventh")
    dll.export("missing", 8, "missing")
    dll.export("forwarded", 9, "KERNEL32.Sleep")
    return dll.build()


def beta():
    """Calls alpha from its own DllMain, so alpha must be attached already."""
    dll = Builder(BETA_BASE, dll=True)
    dll.variable("value", bytes(4))
    dll.label("entry")
    dll.push(4, 6)
    dll.call("ALPHA.dll", "add_scaled")
    dll.emit("50")
    dll.call("alpha.dll", 7)
    dll.emit("59", "01c8", "a3", ("abs", "value"), "b8", 1, "c20c00")
    dll.label("beta_value")
    dll.emit("a1", ("abs", "value"), "c3")
    dll.label("unused")
    dll.call("absent.dll", "Nothing")
    dll.call("absent.dll", 12)
    dll.export("beta_value", 1, "beta_value")
    return dll.build()


def target(mode="valid"):
    exe = Builder(MAIN_BASE)
    for name, text in (("alpha_name", b"Alpha\0"), ("alpha_file", b"alpha.DLL\0"), ("add_name", b"add_scaled\0"),
                       ("absent_name", b"absent_export\0"), ("values", b"\5\0\0\0\1\0\0\0\3\0\0\0")):
        exe.variable(name, text)
    exe.label("entry")
    if mode in ("missing", "forwarded"):
        exe.call("alpha.dll", mode)
        exe.emit("c3")
        return exe.build()
    exe.emit("89e5")
    exe.push(2, 5)
    exe.call("alpha.dll", "add_scaled")
    exe.expect(FACTOR * 7)
    exe.call("alpha.dll", 7)
    exe.expect(0x77)
    exe.call("beta.dll", "beta_value")
    exe.expect(FACTOR * 10 + 0x77)

    # LoadLibraryA, GetModuleHandleA and DllMain agree on the handle.
    exe.call("alpha.dll", "get_handle")
    exe.emit("89c3")  # ebx = alpha
    for function, name in (("LoadLibraryA", "alpha_file"), ("GetModuleHandleA", "alpha_name")):
        exe.push(name)
        exe.call(KERNEL, function)
        exe.emit("39d8", "74020f0b")
    # GetProcAddress returns the same addresses that the loader wrote into the import slots.
    for argument, slot in (("add_name", "add_scaled"), (7, 7)):
        exe.push(argument)
        exe.emit("53")
        exe.call(KERNEL, "GetProcAddress")
        exe.emit("3b05", ("abs", exe.slot("alpha.dll", slot)), "74020f0b")
    exe.push("absent_name")
    exe.emit("53")
    exe.call(KERNEL, "GetProcAddress")
    exe.expect(0)
    exe.emit("53")
    exe.call(KERNEL, "FreeLibrary")
    exe.expect(1)

    # Guest code on either side can call the other, and a host thunk can call into the DLL.
    exe.push("double", 21)
    exe.call("alpha.dll", "call_back")
    exe.expect(84)
    exe.emit("ff35", ("abs", exe.slot("alpha.dll", "compare")))
    exe.emit("58")
    exe.emit("50")
    exe.push("values", 3, 4)
    exe.call("msvcr71.dll", "qsort")
    exe.emit("83c410")
    for index, value in enumerate((1, 3, 5)):
        exe.emit("b8", ("abs", "values"), "8b40", f"{4 * index:02x}")
        exe.expect(value)
    exe.call("alpha.dll", "run_worker")
    exe.expect(0x55)
    exe.call("alpha.dll", "get_path")
    exe.emit("50")
    exe.call(KERNEL, "OutputDebugStringA")
    exe.emit("39ec", "74020f0b", "31c0", "c3")
    exe.label("double")
    exe.emit("8b442404", "01c0", "c20400")
    return exe.build()


def run(executable, fixture, *options):
    result = subprocess.run([str(executable), "--strict-stubs", "--instruction-budget-only", "--cooperative-threads",
                             "--max-instructions", "20000", "--report", str(fixture.with_suffix(".hpp")), *options,
                             str(fixture)], capture_output=True, text=True, timeout=20)
    return result.returncode, [json.loads(line) for line in result.stderr.splitlines() if line.strip()]


def main():
    executable = Path(sys.argv[1]).resolve(strict=True)
    modules = ("--guest-module", "alpha.dll", "--guest-module", "beta.dll")
    with TemporaryDirectory() as temp:
        sandbox = Path(temp).resolve()
        fixture = sandbox / "target.exe"
        fixture.write_bytes(target())
        (sandbox / "alpha.dll").write_bytes(alpha())
        (sandbox / "beta.dll").write_bytes(beta())

        status, events = run(executable, fixture, *modules)
        assert status == 0 and events[-1] == {"event": "execution_complete", "guest_exit_code": 0}, (status, events)
        first, second = events[:2]
        for event, name, base in ((first, "alpha.dll", ALPHA_BASE), (second, "beta.dll", BETA_BASE)):
            assert event["event"] == "guest_module_loaded" and event["module"] == name, event
            assert event["sha256"] == hashlib.sha256((sandbox / name).read_bytes()).hexdigest(), event
            assert int(event["preferred_base"], 16) == base and int(event["guest_base"], 16) in WINDOW, event
        assert first["guest_base"] != first["preferred_base"], first
        assert second["guest_base"] == second["preferred_base"], second
        assert first["unimplemented_imports"] == ["absent.dll!Nothing"], first
        assert second["unimplemented_imports"] == ["absent.dll!#12"], second
        missing, path = events[2:4]
        assert (missing["event"], missing["symbol"]) == ("missing_dynamic_export", "absent_export"), missing
        assert Path(path["text"]) == sandbox / "alpha.dll", path
        print("PASS: relocated and fixed-base DLLs attach in order and share thunks, exports, callbacks and threads")

        status, events = run(executable, fixture, *modules, "--trace-guest-exports")
        calls = [event for event in events if event["event"] == "guest_export_return"]
        assert status == 0 and [call.get("symbol", call["ordinal"]) for call in calls] == [
            "add_scaled", 7, "beta_value", "get_handle", "call_back", "run_worker", "get_path"], (status, calls)
        assert [call["instructions"] for call in calls[:3]] == [4, 2, 2], calls
        assert int(calls[0]["result_eax"], 16) == FACTOR * 7, calls
        print("PASS: the export trace names each call from the target and counts its instructions")

        for mode, module, symbol in (("missing", "absent.dll", "Nothing"), ("forwarded", "alpha.dll", "forwarded")):
            fixture.write_bytes(target(mode))
            status, events = run(executable, fixture, *modules)
            stop = events[-1]
            assert status == 1 and stop["event"] == "unimplemented_iat" and stop["severity"] == "fatal", (mode, events)
            assert (stop["module"], stop["symbol"]) == (module, symbol), (mode, stop)
        status, events = run(executable, fixture)
        assert status == 1 and (events[-1]["module"], events[-1]["symbol"]) == ("alpha.dll", "forwarded"), events
        fixture.write_bytes(target())
        (sandbox / "alpha.dll").write_bytes(alpha(refuse=True))
        status, events = run(executable, fixture, *modules)
        assert status == 1 and "refused DLL_PROCESS_ATTACH" in events[-1]["detail"], (status, events)
        for name, detail in (("none.dll", "beside the target"), ("..\\alpha.dll", "without a directory"),
                             ("target.exe", "must be a PE32 DLL")):
            status, events = run(executable, fixture, "--guest-module", name)
            assert status == 2 and detail in events[-1]["detail"], (name, status, events)
        print("PASS: unimplemented imports, forwarders, refused attaches and bad module names stop with their name")


if __name__ == "__main__":
    main()
