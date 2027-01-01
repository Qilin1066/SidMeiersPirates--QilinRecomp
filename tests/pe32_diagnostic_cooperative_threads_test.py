import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from make_cooperative_worker_fixture import generate


def run(exe, fixture, cooperative):
    arguments = [str(exe), "--strict-stubs", "--instruction-budget-only", "--max-instructions", "5000",
                 "--report", str(fixture.with_suffix(".hpp"))]
    if cooperative:
        arguments.append("--cooperative-threads")
    result = subprocess.run([*arguments, str(fixture)], capture_output=True, text=True, timeout=15)
    events = [json.loads(line) for line in result.stderr.splitlines() if line.strip()]
    return result.returncode, events


def main():
    executable = Path(sys.argv[1]).resolve(strict=True)
    with TemporaryDirectory() as temp:
        sandbox = Path(temp)
        fixture = sandbox / "suspended.exe"
        generate(fixture, "normal")
        status, events = run(executable, fixture, False)
        assert status == 1 and any(event.get("symbol") == "_beginthreadex" for event in events), (status, events)
        status, events = run(executable, fixture, True)
        assert (status, events) == (0, [{"event": "execution_complete", "guest_exit_code": 0}]), (status, events)
        print("PASS: real diagnostic harness reaches deferred CRT worker, isolated TLS, and checked thread handles")

        for mode in ("mutex", "sleep"):
            fixture = sandbox / f"{mode}.exe"
            generate(fixture, mode)
            status, events = run(executable, fixture, True)
            assert (status, events) == (0, [{"event": "execution_complete", "guest_exit_code": 0}]), (mode, status, events)
        print("PASS: blocked guest threads hand over mutexes, mixed waits, and virtual deadlines")

        for mode in ("main-wait", "worker-wait"):
            fixture = sandbox / f"{mode}.exe"
            generate(fixture, mode)
            status, events = run(executable, fixture, True)
            assert status == 1 and len(events) == 1, (mode, status, events)
            event = events[0]
            assert event["event"] == "cooperative_deadlock" and event["guest_thread_id"] == 0, event
            main_wait, worker = event["waits"]
            assert main_wait["symbol"] == "WaitForSingleObject" and len(main_wait["handles"]) == 1, event
            assert worker["guest_thread_id"] != 0 and worker["suspended"] == (mode == "main-wait"), event
            assert worker.get("handles") == (None if mode == "main-wait" else main_wait["handles"]), event
        print("PASS: a deadlock names every blocked or suspended guest thread")


if __name__ == "__main__":
    main()
