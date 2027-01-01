from pathlib import Path
from struct import pack, pack_into

BASE = 0x42000000
TEXT_RVA, IDATA_RVA, RELOC_RVA = 0x1000, 0x2000, 0x3000
TEXT_RAW, IDATA_RAW, RELOC_RAW = 0x200, 0x800, 0x1000
WORKER_RVA = TEXT_RVA + 0x400
CONTROL_RVA = IDATA_RVA + 0x600
IMPORTS = (
    ("msvcr71.dll", ("_beginthreadex",)),
    ("kernel32.dll", ("TlsAlloc", "TlsSetValue", "TlsGetValue", "TlsFree", "GetCurrentThreadId",
                       "GetLastError", "ResumeThread", "WaitForSingleObject", "GetExitCodeThread", "CloseHandle",
                       "CreateMutexA", "ReleaseMutex", "CreateSemaphoreA", "ReleaseSemaphore",
                       "WaitForMultipleObjects", "SleepEx", "SetThreadPriority", "GetTickCount", "ExitThread")),
)
RESULT = 0x2468ACE1
PARENT_TLS = 0x11223344

def generate(path, mode):
    image = bytearray(0x1200)
    image[:2] = b"MZ"
    pack_into("<I", image, 0x3C, 0x80)
    pack_into("<4sHHIIIHH", image, 0x80, b"PE\0\0", 0x14C, 3, 0, 0, 0, 224, 0x0102)
    opt = 0x98
    pack_into("<H", image, opt, 0x10B)
    pack_into("<IIIIII", image, opt + 16, TEXT_RVA, TEXT_RVA, IDATA_RVA, BASE, 0x1000, 0x200)
    pack_into("<II", image, opt + 56, 0x4000, TEXT_RAW)
    pack_into("<H", image, opt + 68, 3)
    pack_into("<I", image, opt + 92, 16)
    pack_into("<II", image, opt + 104, IDATA_RVA, 60)
    for index, (name, length, rva, raw, flags) in enumerate((
        (b".text", 0x600, TEXT_RVA, TEXT_RAW, 0x60000020),
        (b".idata", 0x800, IDATA_RVA, IDATA_RAW, 0xC0000040),
        (b".reloc", 0x200, RELOC_RVA, RELOC_RAW, 0x40000040),
    )):
        pack_into("<8sIIIIIIHHI", image, opt + 224 + 40 * index, name, length, rva, length, raw, 0, 0, 0, 0, flags)

    imports = {}
    strings = 0x250
    for module_index, (module, exports) in enumerate(IMPORTS):
        module_raw = (module + "\0").encode("ascii")
        image[IDATA_RAW + strings:IDATA_RAW + strings + len(module_raw)] = module_raw
        module_rva = IDATA_RVA + strings
        strings += len(module_raw)
        lookup, iat = 0x50 + module_index * 0x80, 0x150 + module_index * 0x80
        assert len(exports) < 0x20
        pack_into("<5I", image, IDATA_RAW + module_index * 20, IDATA_RVA + lookup, 0, 0, module_rva, IDATA_RVA + iat)
        for index, symbol in enumerate(exports):
            name = b"\0\0" + symbol.encode("ascii") + b"\0"
            image[IDATA_RAW + strings:IDATA_RAW + strings + len(name)] = name
            pack_into("<I", image, IDATA_RAW + lookup + 4 * index, IDATA_RVA + strings)
            pack_into("<I", image, IDATA_RAW + iat + 4 * index, IDATA_RVA + strings)
            imports[symbol] = IDATA_RVA + iat + 4 * index
            strings += len(name)
    assert strings < CONTROL_RVA - IDATA_RVA

    code = bytearray()
    relocations = []

    def emit(hex_text):
        code.extend(bytes.fromhex(hex_text))

    def imm(value):
        code.extend(pack("<I", value))

    def absolute(rva):
        relocations.append(0x3000 | len(code))
        imm(BASE + rva)

    def push(value):
        emit("68")
        imm(value)

    def push_address(rva):
        emit("68")
        absolute(rva)

    def call(name):
        emit("ff15")
        absolute(imports[name])

    def equal():
        emit("74020f0b")

    def expect(value):
        emit("3d")
        imm(value)
        equal()

    def close_arg():
        emit("ff75f8")
        call("CloseHandle")
        expect(1)

    def get_exit(expected):
        emit("8d45f050ff75f8")
        call("GetExitCodeThread")
        expect(1)
        emit("817df0")
        imm(expected)
        equal()

    def wait_for_worker(milliseconds, expected):
        push(milliseconds)
        emit("ff75f8")
        call("WaitForSingleObject")
        expect(expected)

    def resume_worker():
        emit("ff75f8")
        call("ResumeThread")
        expect(1)

    def finish():
        get_exit(RESULT)
        close_arg()
        emit("31c0c9c3")

    def begin_worker():
        emit("8d45e850")  # TID output
        push(4)
        push_address(CONTROL_RVA)
        push_address(WORKER_RVA)
        push(0)
        push(0)
        call("_beginthreadex")
        emit("8d55b839d4")  # ESP still retains six cdecl argument words
        equal()
        emit("837c241004")
        equal()
        emit("83c41885c075020f0b8945f8")
        emit("817de444332211")
        equal()
        emit("817dec88776655")
        equal()
        emit("837de80075020f0b")

    emit("5589e583ec30")
    emit("c745e444332211c745ec88776655")
    call("GetCurrentThreadId")
    emit("8945e0")
    call("TlsAlloc")
    emit("8945fc")
    emit("a3")
    absolute(CONTROL_RVA)
    push(PARENT_TLS)
    emit("ff75fc")
    call("TlsSetValue")
    expect(1)
    push(0)
    call("CloseHandle")
    expect(0)
    begin_worker()
    emit("8b45f8a3")
    absolute(CONTROL_RVA + 0x14)
    call("GetLastError")
    expect(6)
    get_exit(259)
    emit("a1")
    absolute(CONTROL_RVA + 4)
    expect(0)

    if mode == "main-wait":
        wait_for_worker(0xFFFFFFFF, 0)  # The worker stays suspended, so this can never finish.
    elif mode == "worker-wait":
        resume_worker()
        wait_for_worker(0xFFFFFFFF, 0)  # The worker waits for itself.
    elif mode == "mutex":
        push(0)
        push(1)
        push(0)
        call("CreateMutexA")
        emit("85c075020f0ba3")
        absolute(CONTROL_RVA + 0x18)
        resume_worker()
        wait_for_worker(50, 258)  # The worker blocks on the mutex while virtual time passes.
        call("GetTickCount")
        expect(50)
        emit("ff35")
        absolute(CONTROL_RVA + 0x18)
        call("ReleaseMutex")
        expect(1)
        wait_for_worker(0xFFFFFFFF, 0)
        finish()
    elif mode == "sleep":
        push(0)
        push(1)
        push(0)
        push(0)
        call("CreateSemaphoreA")
        emit("85c075020f0ba3")
        absolute(CONTROL_RVA + 0x18)
        push(1)
        emit("ff75f8")
        call("SetThreadPriority")
        expect(1)
        push(99)
        emit("ff75f8")
        call("SetThreadPriority")
        expect(0)
        call("GetLastError")
        expect(87)
        resume_worker()
        # The control block holds {thread, semaphore} at +0x14. The worker sleeps, posts, sleeps, then exits.
        for expected, ticks in ((1, 20), (0, 50)):
            push(0xFFFFFFFF)
            push(0)
            push_address(CONTROL_RVA + 0x14)
            push(2)
            call("WaitForMultipleObjects")
            expect(expected)
            call("GetTickCount")
            expect(ticks)
        finish()
    else:
        push(0)
        emit("ff75f8")
        call("WaitForSingleObject")
        expect(258)
        emit("ff75f8")
        call("ResumeThread")
        expect(1)
        emit("ff75f8")
        call("ResumeThread")
        expect(0)
        emit("be20000000")
        poll = len(code)
        push(0)
        emit("ff75f8")
        call("WaitForSingleObject")
        emit("85c074")
        passed = len(code)
        emit("00")
        expect(258)
        emit("4e75")
        code.extend(pack("<b", poll - len(code) - 1))
        emit("0f0b")
        code[passed] = len(code) - passed - 1
        get_exit(RESULT)
        emit("ff75f8")
        call("ResumeThread")
        expect(0)
        emit("a1")
        absolute(CONTROL_RVA + 4)
        expect(1)
        emit("a1")
        absolute(CONTROL_RVA + 8)
        emit("3b45e8")
        equal()
        emit("3b45e075020f0b")
        emit("ff75fc")
        call("TlsGetValue")
        expect(PARENT_TLS)
        close_arg()

        # Closing a second suspended worker must leave existing shared state unchanged.
        begin_worker()
        close_arg()
        emit("ff75f8")
        call("ResumeThread")
        expect(0xFFFFFFFF)
        call("GetLastError")
        expect(6)
        emit("a1")
        absolute(CONTROL_RVA + 4)
        expect(1)
        emit("ff75fc")
        call("TlsFree")
        expect(1)
        emit("31c0c9c3")

    assert len(code) < WORKER_RVA - TEXT_RVA
    code.extend(bytes(WORKER_RVA - TEXT_RVA - len(code)))
    emit("538b5c2408ff4304")
    if mode == "worker-wait":
        push(0xFFFFFFFF)
        emit("ff7314")
        call("WaitForSingleObject")
        emit("0f0b")
    elif mode == "mutex":
        for timeout, expected in ((0, 258), (0xFFFFFFFF, 0), (0, 0)):  # The last acquisition is recursive.
            push(timeout)
            emit("ff7318")
            call("WaitForSingleObject")
            expect(expected)
        for expected in (1, 1, 0):
            emit("ff7318")
            call("ReleaseMutex")
            expect(expected)
    elif mode == "sleep":
        push(0)
        push(20)
        call("SleepEx")
        expect(0)
        push(0)
        push(1)
        emit("ff7318")
        call("ReleaseSemaphore")
        expect(1)
        push(0)
        push(30)
        call("SleepEx")
        expect(0)
        push(RESULT)
        call("ExitThread")
        emit("0f0b")
    emit("ff33")
    call("TlsGetValue")
    expect(0)
    push(0xAABBCCDD)
    emit("ff33")
    call("TlsSetValue")
    expect(1)
    call("GetCurrentThreadId")
    emit("894308643b0524000000")
    equal()
    emit("ff33")
    call("TlsGetValue")
    expect(0xAABBCCDD)
    emit("b8")
    imm(RESULT)
    emit("5bc20400")
    image[TEXT_RAW:TEXT_RAW + len(code)] = code
    if len(relocations) % 2:
        relocations.append(0)
    block_size = 8 + 2 * len(relocations)
    pack_into("<II", image, opt + 136, RELOC_RVA, block_size)
    pack_into("<II", image, RELOC_RAW, TEXT_RVA, block_size)
    pack_into(f"<{len(relocations)}H", image, RELOC_RAW + 8, *relocations)
    path.write_bytes(image)

if __name__ == "__main__":
    for name in ("normal", "main-wait", "worker-wait", "mutex", "sleep"):
        generate(Path(f"cooperative-{name}.exe"), name)
