#include "win32_thunks.hpp"
#include "win32_replay.hpp"

#ifdef PIRATES_TEST_PRESENT_INPUT
#include "win32_presenter.hpp"
#endif

#include <windows.h>
#include <mmsystem.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using pirates::Win32Thunks;
using pirates::X86Memory;
using pirates::X86MemoryFault;
using pirates::X86MemoryRegion;
using pirates::X86ThreadState;
using pirates::X86WindowMessage;
using namespace std::chrono_literals;

void check(bool condition, const char* what) {
    if (!condition) {
        throw std::runtime_error(what);
    }
}

class DataDirectory {
public:
    DataDirectory() {
        const auto temp = std::filesystem::temp_directory_path();
        for (unsigned suffix = 0; suffix < 100; ++suffix) {
            path = temp / (L"pirates-thunks-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                           std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(suffix));
            if (std::filesystem::create_directory(path)) {
                if (!std::filesystem::create_directory(path / L"MiXeD")) {
                    throw std::runtime_error("Could not create the synthetic data subdirectory");
                }
                return;
            }
        }
        throw std::runtime_error("Could not create a synthetic data directory");
    }

    ~DataDirectory() {
        std::error_code error;
        std::filesystem::remove(path / L"MiXeD" / L"Demo.BIN", error);
        std::filesystem::remove(path / L"MiXeD" / L"Size.BIN", error);
        std::filesystem::remove(path / L"MiXeD" / L"new.bin", error);
        std::filesystem::remove(path / L"MiXeD" / L"\u00c9crit.BIN", error);
        std::filesystem::remove(path / L"MiXeD" / L"Link.BIN", error);
        std::filesystem::remove(path / L"MiXeD" / L"Authored.CUR", error);
        std::filesystem::remove(path / L"MiXeD" / L"Malformed.CUR", error);
        std::filesystem::remove(path / L"MiXeD" / L"CursorLink.CUR", error);
        std::filesystem::remove(path / L"MiXeD", error);
        std::filesystem::remove(path / L"cwd-launch.exe", error);
        std::filesystem::remove(path / L"Documents", error);
        std::filesystem::remove(path / L"registry.json", error);
        std::filesystem::remove(path / L"mapping-data.bin", error);
        std::filesystem::remove(path / L"mapping-empty.bin", error);
        std::filesystem::remove(path, error);
    }

    std::filesystem::path path;
};

struct Guest {
    static constexpr std::uint32_t base = 0x100000;
    static constexpr std::uint32_t stack = base + 0x20;
    static constexpr std::uint32_t last_byte = base + 0xfff;
    static constexpr std::uint32_t read_only = base + 0x1000;
    static constexpr std::uint32_t data = base + 0x100;

    std::array<std::byte, 0x1000> area{};
    std::array<std::byte, 32> ro{};
    const std::array<X86MemoryRegion, 2> regions{{{base, area}, {read_only, ro, false}}};
    const X86Memory memory{regions};
    X86ThreadState cpu{};

    void put(std::uint32_t address, std::uint32_t value) const {
        std::memcpy(memory.write(address, 4).data(), &value, 4);
    }

    std::uint32_t get(std::uint32_t address) const {
        std::uint32_t value{};
        std::memcpy(&value, memory.read(address, 4).data(), 4);
        return value;
    }

    void string(std::uint32_t address, std::string_view text) const {
        auto bytes = memory.write(address, text.size() + 1);
        std::memcpy(bytes.data(), text.data(), text.size());
        bytes.back() = std::byte{};
    }

    void wide_string(std::uint32_t address, std::wstring_view text) const {
        static_assert(sizeof(wchar_t) == 2);
        auto bytes = memory.write(address, (text.size() + 1) * sizeof(wchar_t));
        std::memcpy(bytes.data(), text.data(), text.size() * sizeof(wchar_t));
        bytes[bytes.size() - 2] = std::byte{};
        bytes.back() = std::byte{};
    }

    std::uint32_t call(Win32Thunks& runtime, std::string_view name, std::initializer_list<std::uint32_t> args,
                       bool callee_cleanup = true) {
        return call_import(runtime, Win32Thunks::imports(), name, args, callee_cleanup);
    }

    std::uint32_t call_import(Win32Thunks& runtime, std::span<const pirates::Pe32ImportThunk> imports,
                              std::string_view name, std::initializer_list<std::uint32_t> args,
                              bool callee_cleanup = true) {
        const auto entry = std::ranges::find_if(imports, [&](const auto& thunk) {
            return std::get<std::string_view>(thunk.symbol) == name;
        });
        check(entry != imports.end(), "Thunk missing from the PE32 import table");
        const auto return_address = 0x401168u;
        put(stack, return_address);
        auto cursor = stack + 4;
        for (auto argument : args) {
            put(cursor, argument);
            cursor += 4;
        }
        cpu.esp = stack;
        cpu.eip = entry->guest_address;
        check(runtime.invoke(cpu, memory), "Registered thunk was not dispatched");
        check(cpu.eip == return_address && cpu.esp == (callee_cleanup ? cursor : stack + 4),
              "Incorrect x86 thunk return or stack cleanup");
        return cpu.eax;
    }
};

void check_dispatch_frame(Win32Thunks& runtime, Guest& guest) {
    guest.cpu = {7, Guest::stack, 0xf1000001, 9};
    check(!runtime.invoke(guest.cpu, guest.memory), "Misaligned thunk address unexpectedly dispatched");
    check(guest.cpu.eax == 7 && guest.cpu.eip == 0xf1000001 && guest.cpu.esp == Guest::stack &&
          guest.cpu.last_error == 9, "Unknown thunk modified guest thread state");

    guest.cpu.eip = Win32Thunks::imports().front().guest_address;
    guest.cpu.esp = Guest::last_byte - 3;
    try {
        runtime.invoke(guest.cpu, guest.memory);
    } catch (const X86MemoryFault&) {
        check(guest.cpu.eax == 7 && guest.cpu.esp == Guest::last_byte - 3 && guest.cpu.last_error == 9,
              "Invalid stack frame modified guest thread state");
        return;
    }
    throw std::runtime_error("Truncated guest stack frame unexpectedly dispatched");
}

void file_calls(Win32Thunks& runtime, const std::filesystem::path& root) {
    constexpr auto path = Guest::data;
    constexpr auto buffer = Guest::data + 0x80;
    constexpr auto bytes_read = Guest::data + 0xa0;
    constexpr auto seek_high = Guest::data + 0xb0;
    constexpr auto security = Guest::data + 0xc0;
    {
        std::ofstream fixture(root / L"MiXeD" / L"Demo.BIN", std::ios::binary);
        fixture << "abcdefgh";
        check(fixture.good(), "Could not write fixture file");
    }
    const auto snapshot = runtime.read_sandbox_file("D:\\mixed/DEMO.bin", 8);
    check(snapshot && snapshot->size() == 8 && std::memcmp(snapshot->data(), "abcdefgh", 8) == 0,
          "Sandbox snapshot did not resolve the case-insensitive file");
    check(!runtime.read_sandbox_file("mixed\\Demo.bin", 7) &&
              !runtime.read_sandbox_file("mixed", 8) && !runtime.read_sandbox_file("mixed\\absent.bin", 8) &&
              !runtime.read_sandbox_file("..\\escape.bin", 8),
          "Sandbox snapshot accepted an oversized, missing, directory or escaping path");
    Guest guest;
    guest.string(path, "D:\\mixed/DEMO.bin");
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    const auto attributes = guest.call(runtime, "GetFileAttributesA", {path});
    check(attributes != INVALID_FILE_ATTRIBUTES &&
          attributes == GetFileAttributesW((root / L"MiXeD" / L"Demo.BIN").c_str()) &&
          guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "GetFileAttributesA did not report the case-insensitive match");
    guest.string(path, "mixed");
    const auto directory_attributes = guest.call(runtime, "GetFileAttributesA", {path});
    check(directory_attributes != INVALID_FILE_ATTRIBUTES && (directory_attributes & FILE_ATTRIBUTE_DIRECTORY),
          "GetFileAttributesA did not identify the directory");
    guest.string(path, "mixed\\absent.bin");
    check(guest.call(runtime, "GetFileAttributesA", {path}) == INVALID_FILE_ATTRIBUTES &&
          guest.cpu.last_error == ERROR_FILE_NOT_FOUND, "GetFileAttributesA accepted an absent leaf");
    guest.string(path, "..\\escape.bin");
    check(guest.call(runtime, "GetFileAttributesA", {path}) == INVALID_FILE_ATTRIBUTES &&
          guest.cpu.last_error == ERROR_INVALID_NAME, "GetFileAttributesA accepted a root escape");
    guest.string(path, "D:\\mixed/DEMO.bin");
    guest.put(security, 12);
    guest.put(security + 4, 0);
    guest.put(security + 8, 0);
    const auto file = guest.call(runtime, "CreateFileA", {path, GENERIC_READ, FILE_SHARE_READ, security,
                                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
    if (file == INVALID_SET_FILE_POINTER) {
        throw std::runtime_error("Case-insensitive virtual file open failed with " +
                                 std::to_string(guest.cpu.last_error));
    }
    constexpr std::array times{buffer + 1, buffer + 11, buffer + 21};
    constexpr auto canary = std::byte{0xa5};
    std::ranges::fill(guest.memory.write(buffer, 30), canary);
    const auto native = CreateFileW((root / L"MiXeD" / L"Demo.BIN").c_str(), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(native != INVALID_HANDLE_VALUE, "Could not open native file timestamp fixture");
    std::array<FILETIME, 3> native_times{};
    const auto got_native_times = ::GetFileTime(native, &native_times[0], &native_times[1], &native_times[2]);
    CloseHandle(native);
    check(got_native_times != FALSE, "Could not read native file timestamps");
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    check(guest.call(runtime, "GetFileTime", {file, times[0], times[1], times[2]}) == TRUE &&
          guest.cpu.last_error == ERROR_ALREADY_EXISTS, "GetFileTime failed or overwrote LastError");
    for (std::size_t i = 0; i < times.size(); ++i) {
        check(guest.get(times[i]) == native_times[i].dwLowDateTime &&
              guest.get(times[i] + 4) == native_times[i].dwHighDateTime &&
              guest.memory.read(times[i] - 1, 1).front() == canary &&
              guest.memory.read(times[i] + 8, 1).front() == canary, "GetFileTime output or canary mismatch");
    }
    check(guest.call(runtime, "GetFileTime", {file, 0, 0, 0}) == TRUE,
          "GetFileTime rejected all-null outputs");
    check(guest.call(runtime, "GetFileTime", {file, times[0], times[0], times[0]}) == TRUE &&
          guest.get(times[0]) == native_times[2].dwLowDateTime &&
          guest.get(times[0] + 4) == native_times[2].dwHighDateTime, "GetFileTime aliasing order differs");
    guest.put(times[0], 0x13572468u);
    check(guest.call(runtime, "GetFileTime", {file, times[0], Guest::read_only, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS && guest.get(times[0]) == 0x13572468u,
          "GetFileTime modified output on a guest memory fault");
    check(guest.call(runtime, "GetFileTime", {0xffffffffu, times[0], Guest::read_only, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE && guest.get(times[0]) == 0x13572468u,
          "GetFileTime did not reject an invalid handle before accessing its outputs");
    check(guest.call(runtime, "ReadFile", {file, buffer, 3, bytes_read, 0}) == TRUE, "ReadFile failed");
    check(guest.get(bytes_read) == 3 && std::memcmp(guest.memory.read(buffer, 3).data(), "abc", 3) == 0,
          "ReadFile payload or 32-bit byte count mismatch");

    check(guest.call(runtime, "SetFilePointer", {file, 0xfffffffeu, 0, FILE_END}) == 6,
          "Signed SetFilePointer relative seek mismatch");
    check(guest.call(runtime, "ReadFile", {file, buffer, 8, bytes_read, 0}) == TRUE &&
          guest.get(bytes_read) == 2 && std::memcmp(guest.memory.read(buffer, 2).data(), "gh", 2) == 0,
          "ReadFile end-of-file count mismatch");
    check(guest.call(runtime, "ReadFile", {file, buffer, 8, bytes_read, 0}) == TRUE && guest.get(bytes_read) == 0,
          "ReadFile should return success and zero bytes at EOF");

    guest.cpu.last_error = ERROR_ACCESS_DENIED;
    guest.put(seek_high, 1);
    check(guest.call(runtime, "SetFilePointer", {file, 0xffffffffu, seek_high, FILE_BEGIN}) == 0xffffffffu &&
          guest.get(seek_high) == 1 && guest.cpu.last_error == ERROR_SUCCESS,
          "Valid 64-bit seek with low DWORD equal to INVALID_SET_FILE_POINTER was mistaken for failure");
    guest.put(seek_high, 0);
    check(guest.call(runtime, "SetFilePointer", {file, 1, seek_high, FILE_CURRENT}) == 0 &&
          guest.get(seek_high) == 2, "SetFilePointer did not write back the new high DWORD");

    check(guest.call(runtime, "ReadFile", {file, Guest::read_only, 3, bytes_read, 0}) == FALSE &&
          guest.get(bytes_read) == 0 && guest.call(runtime, "GetLastError", {}) == ERROR_NOACCESS,
          "ReadFile accepted a read-only guest buffer");
    check(guest.call(runtime, "CloseHandle", {file}) == TRUE &&
          guest.call(runtime, "CloseHandle", {file}) == FALSE && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "CloseHandle did not invalidate the guest token");

    guest.string(path, "mIxEd\\new.bin");
    const auto created = guest.call(runtime, "CreateFileA", {path, GENERIC_WRITE, FILE_SHARE_READ, 0,
                                                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0});
    check(created != 0xffffffffu && guest.cpu.last_error == ERROR_SUCCESS &&
          guest.call(runtime, "CloseHandle", {created}) == TRUE &&
          std::filesystem::exists(root / L"MiXeD" / L"new.bin"), "Virtual file creation failed");
    guest.string(path, "MIXED\\NEW.BIN");
    const auto reopened = guest.call(runtime, "CreateFileA", {path, GENERIC_WRITE, FILE_SHARE_READ, 0,
                                                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0});
    check(reopened != 0xffffffffu && guest.cpu.last_error == ERROR_ALREADY_EXISTS &&
          guest.call(runtime, "CloseHandle", {reopened}) == TRUE, "CREATE_ALWAYS did not reopen an existing file");

    for (const auto bad : {"..\\escape.bin", "mixed\\..\\escape.bin", "\\\\host\\share\\file", "NUL", "X:file",
                           "mixed\\Demo.BIN:hidden", "mixed\\Demo.BIN."}) {
        guest.string(path, bad);
        check(guest.call(runtime, "CreateFileA", {path, GENERIC_READ, FILE_SHARE_READ, 0,
                                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0}) == 0xffffffffu &&
              guest.cpu.last_error == ERROR_INVALID_NAME, "Guest path escaped the virtual naming rules");
    }
    guest.put(security + 4, 0x12345000);
    guest.string(path, "mixed\\Demo.BIN");
    check(guest.call(runtime, "CreateFileA", {path, GENERIC_READ, FILE_SHARE_READ, security,
                                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0}) == 0xffffffffu &&
          guest.cpu.last_error == ERROR_NOT_SUPPORTED, "Guest security descriptor pointer was accepted");
}

void file_size_calls(Win32Thunks& runtime, const std::filesystem::path& root) {
    constexpr auto filename = Guest::data;
    constexpr auto high_output = Guest::data + 0x81;
    constexpr auto canary = 0xa5a5a5a5u;
    constexpr auto unwritten = 0x5a5a5a5au;
    constexpr auto saved_error = ERROR_ACCESS_DENIED;
    constexpr std::uint32_t invalid_handle = 0xffffffffu;
    constexpr char contents[] = "file-size-fixture";
    constexpr DWORD fixture_size = sizeof(contents) - 1;
    const auto native_path = root / L"MiXeD" / L"Size.BIN";
    const auto native = CreateFileW(native_path.c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    check(native != INVALID_HANDLE_VALUE, "Could not create the file-size fixture");
    std::unique_ptr<void, decltype(&CloseHandle)> owned(native, CloseHandle);
    DWORD written{};
    check(WriteFile(native, contents, fixture_size, &written, nullptr) && written == fixture_size,
          "Could not write the file-size fixture");

    Guest guest;
    guest.string(filename, "mixed\\size.bin");
    const auto file = guest.call(runtime, "CreateFileA", {filename, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                         0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
    check(file != invalid_handle, "Could not open the synthetic file-size fixture through the virtual filesystem");
    guest.put(high_output - 4, canary);
    guest.put(high_output + 4, canary);
    const auto query = [&](std::uint32_t handle, std::uint32_t high) {
        guest.put(Guest::stack - 4, canary);
        guest.put(Guest::stack + 12, canary);
        guest.cpu.last_error = saved_error;
        const auto result = guest.call(runtime, "GetFileSize", {handle, high});
        check(guest.get(Guest::stack - 4) == canary && guest.get(Guest::stack + 12) == canary,
              "GetFileSize modified its x86 stdcall stack guards");
        check(guest.get(high_output - 4) == canary && guest.get(high_output + 4) == canary,
              "GetFileSize modified memory outside its high-order DWORD output");
        return result;
    };
    const auto verify_size = [&](std::uint32_t expected_low, std::uint32_t expected_high, DWORD error) {
        guest.put(high_output, unwritten);
        check(query(file, high_output) == expected_low && guest.get(high_output) == expected_high &&
                  guest.cpu.last_error == error,
              "GetFileSize returned incorrect low/high DWORDs or LastError");
        guest.put(high_output, unwritten);
        check(query(file, 0) == expected_low && guest.get(high_output) == unwritten && guest.cpu.last_error == error,
              "GetFileSize with an omitted high output returned incorrect data or LastError");
    };

    check(guest.call(runtime, "SetFilePointer", {file, 3, 0, FILE_BEGIN}) == 3, "Could not position the guest file cursor");
    verify_size(fixture_size, 0, saved_error);
    for (const auto address : {Guest::read_only, Guest::last_byte - 1, 0x200000u}) {
        check(query(file, address) == INVALID_FILE_SIZE && guest.cpu.last_error == ERROR_NOACCESS,
              "GetFileSize accepted a read-only, truncated or unmapped output");
    }
    check(guest.get(Guest::read_only) == 0 && guest.memory.read(Guest::last_byte - 1, 2)[0] == std::byte{} &&
              guest.memory.read(Guest::last_byte - 1, 2)[1] == std::byte{},
          "GetFileSize changed a rejected output");
    const auto event = guest.call(runtime, "CreateEventA", {0, 0, 0, 0});
    check(event != 0, "Could not create a non-file handle for GetFileSize");
    for (const auto handle : {0u, invalid_handle, event}) {
        guest.put(high_output, unwritten);
        check(query(handle, high_output) == INVALID_FILE_SIZE && guest.get(high_output) == unwritten &&
                  guest.cpu.last_error == ERROR_INVALID_HANDLE &&
                  query(handle, Guest::read_only) == INVALID_FILE_SIZE && guest.cpu.last_error == ERROR_INVALID_HANDLE,
              "GetFileSize did not reject an invalid file handle before accessing the optional output");
    }
    check(guest.call(runtime, "CloseHandle", {event}) == TRUE, "Could not close the synthetic event");

    DWORD ignored{};
    if (DeviceIoControl(native, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ignored, nullptr)) {
        for (const auto size : {0ull, 0xffffffffull, 0x100000005ull, 0x1ffffffffull}) {
            LARGE_INTEGER eof{};
            eof.QuadPart = static_cast<LONGLONG>(size);
            check(SetFilePointerEx(native, eof, nullptr, FILE_BEGIN) && SetEndOfFile(native),
                  "Could not resize the sparse GetFileSize fixture");
            const auto low = static_cast<std::uint32_t>(size);
            verify_size(low, static_cast<std::uint32_t>(size >> 32), low == INVALID_FILE_SIZE ? ERROR_SUCCESS : saved_error);
        }
    } else {
        const auto error = GetLastError();
        check(error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED,
              "Could not mark the GetFileSize fixture as sparse");
        std::puts("SKIP: sparse GetFileSize sizes on this temporary volume");
    }
    check(guest.call(runtime, "SetFilePointer", {file, 0, 0, FILE_CURRENT}) == 3,
          "GetFileSize changed the guest file cursor");
    check(guest.call(runtime, "CloseHandle", {file}) == TRUE, "Could not close the synthetic guest file");
    guest.put(high_output, unwritten);
    check(query(file, high_output) == INVALID_FILE_SIZE && guest.get(high_output) == unwritten &&
              guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "GetFileSize accepted a stale guest file token");
    owned.reset();
    check(std::filesystem::remove(native_path), "Could not remove the synthetic GetFileSize fixture");
}

void file_mapping_calls(const std::filesystem::path& root) {
    constexpr std::uint32_t granularity = 0x10000;
    constexpr std::uint32_t file_size = granularity + 8;
    constexpr DWORD previous_error = ERROR_ALREADY_EXISTS;
    {
        std::ofstream bytes(root / L"mapping-data.bin", std::ios::binary);
        bytes << "HEAD";
        bytes.seekp(granularity);
        bytes << "TAIL-END";
        check(bytes.good(), "Could not write the synthetic mapped file");
        const std::ofstream empty(root / L"mapping-empty.bin", std::ios::binary);
        check(empty.good(), "Could not create the empty synthetic mapped file");
    }

    std::map<std::uint32_t, std::vector<std::byte>> mapped;
    std::uint32_t next_view = 0x300000;
    Win32Thunks runtime(root);
    runtime.configure_file_mappings(
        [&](std::span<const std::byte> bytes) {
            const auto address = next_view;
            next_view += granularity;
            mapped.emplace(address, std::vector<std::byte>(bytes.begin(), bytes.end()));
            return address;
        },
        [&](std::uint32_t address) { return mapped.erase(address) == 1; });
    Guest guest;
    const auto imports = Win32Thunks::file_mapping_imports();
    const auto open_file = [&](std::string_view name) {
        guest.string(Guest::data, name);
        const auto handle = guest.call(runtime, "CreateFileA", {Guest::data, GENERIC_READ, FILE_SHARE_READ,
                                                              0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
        check(handle != 0xffffffffu, "Could not open an authored mapping fixture through the sandbox");
        return handle;
    };
    const auto section = [&](std::uint32_t file, std::uint32_t size, std::uint32_t protection = PAGE_READONLY,
                             std::uint32_t security = 0, std::uint32_t name = 0) {
        guest.cpu.last_error = previous_error;
        return guest.call_import(runtime, imports, "CreateFileMappingA", {file, security, protection, 0, size, name});
    };
    const auto view = [&](std::uint32_t mapping, std::uint32_t low, std::uint32_t size,
                          std::uint32_t access = FILE_MAP_READ, std::uint32_t high = 0) {
        guest.cpu.last_error = previous_error;
        return guest.call_import(runtime, imports, "MapViewOfFile", {mapping, access, high, low, size});
    };
    const auto unmap = [&](std::uint32_t address) {
        guest.cpu.last_error = previous_error;
        return guest.call_import(runtime, imports, "UnmapViewOfFile", {address});
    };
    const auto file = open_file("mapping-data.bin");
    const auto whole = section(file, 0);
    check(whole != 0 && guest.cpu.last_error == ERROR_SUCCESS, "Could not create a read-only file mapping");
    const auto prefix = section(file, 4);
    check(prefix != 0 && prefix != whole && guest.cpu.last_error == ERROR_SUCCESS,
          "Could not create a separate prefix mapping");

    check(!section(0, 0) && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "CreateFileMappingA accepted an invalid guest file handle");
    check(!section(file, file_size + 1) && guest.cpu.last_error == ERROR_NOT_ENOUGH_MEMORY,
          "CreateFileMappingA accepted an extension of a read-only file");
    check(!section(file, 0, PAGE_READWRITE) && guest.cpu.last_error == ERROR_NOT_SUPPORTED &&
              !section(file, 0, PAGE_READONLY, Guest::data) && guest.cpu.last_error == ERROR_NOT_SUPPORTED &&
              !section(file, 0, PAGE_READONLY, 0, Guest::data) && guest.cpu.last_error == ERROR_NOT_SUPPORTED,
          "CreateFileMappingA accepted unsupported protection, security attributes, or a name");
    const auto empty = open_file("mapping-empty.bin");
    check(!section(empty, 0) && guest.cpu.last_error == ERROR_FILE_INVALID,
          "CreateFileMappingA accepted an empty mapping");
    check(guest.call(runtime, "CloseHandle", {empty}) == TRUE && guest.call(runtime, "CloseHandle", {file}) == TRUE,
          "Could not close the authored mapping source files");

    const auto beginning = view(whole, 0, 4);
    check(beginning && mapped.at(beginning).size() == 4 &&
              std::memcmp(mapped.at(beginning).data(), "HEAD", 4) == 0 && guest.cpu.last_error == previous_error,
          "MapViewOfFile failed to expose the exact explicit prefix");
    const auto end = view(whole, granularity, 0);
    check(end && end != beginning && mapped.at(end).size() == 8 &&
              std::memcmp(mapped.at(end).data(), "TAIL-END", 8) == 0 && guest.cpu.last_error == previous_error,
          "MapViewOfFile failed to expose the exact aligned tail");
    const auto bounded = view(prefix, 0, 0);
    check(bounded && bounded != beginning && bounded != end && mapped.at(bounded).size() == 4 &&
              std::memcmp(mapped.at(bounded).data(), "HEAD", 4) == 0 && guest.cpu.last_error == previous_error,
          "MapViewOfFile ignored the mapping object's explicit maximum size");

    check(!view(whole, 1, 1) && guest.cpu.last_error == ERROR_MAPPED_ALIGNMENT &&
              !view(whole, granularity, 9) && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
              !view(whole, 0, 1, FILE_MAP_READ, 1) && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
              !view(whole, 0, 1, FILE_MAP_WRITE) && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
              !view(0, 1, 1) && guest.cpu.last_error == ERROR_INVALID_HANDLE && mapped.size() == 3,
          "MapViewOfFile accepted an invalid offset, size, access, or handle");
    check(guest.call(runtime, "CloseHandle", {whole}) == TRUE && guest.call(runtime, "CloseHandle", {prefix}) == TRUE &&
              mapped.size() == 3 && !view(whole, 0, 4) && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "Closing a mapping object retained its handle or retired live views");
    check(!unmap(end + 1) && guest.cpu.last_error == ERROR_INVALID_ADDRESS && mapped.size() == 3,
          "UnmapViewOfFile accepted an address inside a view");
    for (const auto address : {beginning, bounded, end}) {
        check(unmap(address) && guest.cpu.last_error == previous_error && !mapped.contains(address),
              "UnmapViewOfFile failed to retire an exact view base");
    }
    check(mapped.empty() && !unmap(end) && guest.cpu.last_error == ERROR_INVALID_ADDRESS &&
              !unmap(0) && guest.cpu.last_error == ERROR_INVALID_ADDRESS,
          "UnmapViewOfFile accepted a stale or null base");
    guest.string(Guest::data, "mapping-data.bin");
    const auto writable = guest.call(runtime, "CreateFileA", {Guest::data, GENERIC_READ | GENERIC_WRITE,
                                                               0, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
    check(writable != 0xffffffffu && !section(writable, 0) && guest.cpu.last_error == ERROR_ACCESS_DENIED,
          "CreateFileMappingA accepted a writable sandbox file handle");
    check(guest.call(runtime, "CloseHandle", {writable}) == TRUE &&
              std::filesystem::file_size(root / L"mapping-data.bin") == file_size,
          "Read-only mapping changed the fixture length or retained the underlying file");
}

void wide_file_calls(Win32Thunks& runtime, const std::filesystem::path& root) {
    constexpr auto path = Guest::data;
    constexpr auto buffer = Guest::data + 0x100;
    constexpr auto count = Guest::data + 0x180;
    constexpr auto failure = 0xffffffffu;
    constexpr auto guard = 0xdeadbeefu;

    Guest guest;
    guest.wide_string(path, L"E:\\mixed/\u00c9crit.BIN");
    const auto file = guest.call(runtime, "CreateFileW", {
        path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, 0, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, 0,
    });
    check(file != failure, "CreateFileW failed to create a Unicode file under the virtual root");

    guest.wide_string(path, L"D:\\MIXED\\\u00e9CRIT.bin");
    check(guest.call(runtime, "CreateFileW", {path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0,
                                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0}) == failure &&
          guest.cpu.last_error == ERROR_SHARING_VIOLATION,
          "Mixed-case CreateFileW failed to honor file sharing");

    std::memcpy(guest.ro.data(), "xY!", 3);
    guest.put(count, guard);
    guest.put(count + 4, guard);
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    check(guest.call(runtime, "WriteFile", {file, Guest::read_only, 3, count, 0}) == TRUE &&
          guest.get(count) == 3 && guest.get(count + 4) == guard &&
          guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "WriteFile failed to read guest-protected data or narrow the byte count to a DWORD");

    check(guest.call(runtime, "WriteFile", {file, 0, 0, count, 0}) == TRUE &&
          guest.get(count) == 0 && guest.call(runtime, "SetFilePointer", {file, 0, 0, FILE_CURRENT}) == 3,
          "Zero-byte WriteFile changed the file position or required a data pointer");

    guest.put(count, guard);
    check(guest.call(runtime, "WriteFile", {file, Guest::read_only, 3, Guest::read_only, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS, "WriteFile accepted a read-only byte count");
    check(guest.call(runtime, "WriteFile", {file, Guest::read_only, 3, Guest::last_byte - 2, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS, "WriteFile accepted a truncated byte count");
    check(guest.call(runtime, "WriteFile", {file, Guest::last_byte, 2, count, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS && guest.get(count) == 0 && guest.get(count + 4) == guard,
          "WriteFile accepted a truncated input or failed to zero the byte count");
    check(guest.call(runtime, "WriteFile", {file, Guest::read_only, 3, count, buffer}) == FALSE &&
          guest.cpu.last_error == ERROR_NOT_SUPPORTED,
          "WriteFile accepted an overlapped request");

    guest.string(buffer, "z?");
    check(guest.call(runtime, "WriteFile", {file, buffer, 2, count, 0}) == TRUE && guest.get(count) == 2 &&
          guest.call(runtime, "SetFilePointer", {file, 0, 0, FILE_CURRENT}) == 5,
          "WriteFile did not advance the file pointer");
    check(guest.call(runtime, "CloseHandle", {file}) == TRUE, "Could not close the guest write handle");
    check(std::filesystem::exists(root / L"MiXeD" / L"\u00c9crit.BIN"), "CreateFileW lost the UTF-16 name");

    const auto read = guest.call(runtime, "CreateFileW", {
        path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0,
    });
    check(read != failure && guest.call(runtime, "ReadFile", {read, buffer, 8, count, 0}) == TRUE &&
          guest.get(count) == 5 && std::memcmp(guest.memory.read(buffer, 5).data(), "xY!z?", 5) == 0,
          "Reopening the mixed-case wide name did not read back the exact guest data");
    check(guest.call(runtime, "WriteFile", {read, Guest::read_only, 3, count, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_ACCESS_DENIED && guest.get(count) == 0,
          "WriteFile accepted a handle with read-only access");
    check(guest.call(runtime, "CloseHandle", {read}) == TRUE, "Could not close the guest read handle");

    Win32Thunks diagnostics(root, {}, {}, {.headless_diagnostics = true});
    check(guest.call(diagnostics, "CreateFileW", {path, GENERIC_WRITE, FILE_SHARE_READ, 0,
                                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0}) == failure &&
          guest.cpu.last_error == ERROR_ACCESS_DENIED,
          "Diagnostics accepted a wide file open with write access");
    const auto probe = guest.call(diagnostics, "CreateFileW", {
        path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0,
    });
    check(probe != failure && guest.call(diagnostics, "WriteFile", {probe, Guest::read_only, 3, count, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_ACCESS_DENIED && guest.get(count) == 0,
          "Diagnostics did not reject the write with a zero result count");
    check(guest.call(diagnostics, "CloseHandle", {probe}) == TRUE, "Could not close the diagnostic read handle");

    for (const auto bad : {L"..\\escape.bin", L"\\\\host\\share\\file", L"Mixed\\Demo.BIN:secret"}) {
        guest.wide_string(path, bad);
        check(guest.call(runtime, "CreateFileW", {path, GENERIC_WRITE, FILE_SHARE_READ, 0,
                                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0}) == failure &&
              guest.cpu.last_error == ERROR_INVALID_NAME, "CreateFileW accepted an unconfined guest path");
    }
    guest.wide_string(path, L"mixed\\LINK.bin\\escape.bin");
    check(guest.call(runtime, "CreateFileW", {path, GENERIC_WRITE, FILE_SHARE_READ, 0,
                                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0}) == failure &&
          guest.cpu.last_error == ERROR_ACCESS_DENIED, "CreateFileW traversed a directory junction");
}

void make_directory_junction(const std::filesystem::path& link, const std::filesystem::path& target) {
    const auto substitute = L"\\??\\" + target.native();
    struct MountPoint {
        DWORD tag;
        WORD data_size;
        WORD reserved;
        WORD substitute_offset;
        WORD substitute_size;
        WORD print_offset;
        WORD print_size;
        std::array<wchar_t, 1024> names;
    } data{};
    static_assert(offsetof(MountPoint, names) == 16);
    check(substitute.size() + 2 <= data.names.size(), "Junction target path is too long for the fixture");
    data.tag = IO_REPARSE_TAG_MOUNT_POINT;
    data.substitute_size = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    data.print_offset = static_cast<WORD>(data.substitute_size + sizeof(wchar_t));
    data.data_size = static_cast<WORD>(8 + data.print_offset + sizeof(wchar_t));
    std::ranges::copy(substitute, data.names.begin());
    check(std::filesystem::create_directory(link), "Could not create the junction's temporary directory");
    const auto handle = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    check(handle != INVALID_HANDLE_VALUE, "Could not open the junction's temporary directory");
    DWORD written{};
    const auto created = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &data,
                                         8 + data.data_size, nullptr, 0, &written, nullptr);
    CloseHandle(handle);
    check(created != FALSE, "Could not create the directory junction for the confinement test");
}

void file_search_calls(Win32Thunks& runtime, const std::filesystem::path& root) {
    constexpr auto path = Guest::data;
    constexpr auto output = Guest::data + 0x100;
    constexpr std::size_t find_data_bytes = 320;
    const DataDirectory outside;
    make_directory_junction(root / L"MiXeD" / L"Link.BIN", outside.path);
    check(!runtime.read_sandbox_file("mixed\\Link.BIN", 128) &&
              !runtime.read_sandbox_file("mixed\\Link.BIN\\Demo.BIN", 128),
          "Sandbox snapshot accepted a directory junction");

    Guest guest;
    const auto check_entry = [&] {
        const auto name = guest.memory.string(output + 44);
        check(name == "Demo.BIN" || name == "new.bin", "Wildcard leaked a link or returned the wrong name");
        check(!(guest.get(output) & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
              guest.get(output + 20) != 0 && guest.get(output + 28) == 0 &&
              guest.get(output + 32) == (name == "Demo.BIN" ? 8u : 0u) &&
              guest.get(output + 36) == 0 && guest.get(output + 40) == 0,
              "x86 WIN32_FIND_DATAA properties, times or size were wrong");
        return name;
    };
    guest.string(path, "Z:\\mIxEd/*.b?n");
    check(guest.call(runtime, "FindFirstFileA", {path, Guest::read_only}) == 0xffffffffu &&
          guest.cpu.last_error == ERROR_NOACCESS, "FindFirstFileA accepted a read-only output");
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    const auto token = guest.call(runtime, "FindFirstFileA", {path, output});
    check(token != 0xffffffffu && guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "Case-insensitive DOS wildcard search failed");
    const auto first = check_entry();
    check(guest.call(runtime, "CloseHandle", {token}) == FALSE && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "CloseHandle accepted a find handle");
    const auto event = guest.call(runtime, "CreateEventA", {0, 0, 0, 0});
    check(event != 0 && guest.call(runtime, "FindClose", {event}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE && guest.call(runtime, "CloseHandle", {event}) == TRUE,
          "FindClose accepted an ordinary handle");
    check(guest.call(runtime, "FindNextFileA", {token, Guest::last_byte - 318}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS, "FindNextFileA accepted a short output region");
    check(guest.call(runtime, "FindNextFileA", {token, output}) == TRUE && check_entry() != first,
          "An invalid output consumed the next match");

    const auto record = guest.memory.write(output, find_data_bytes);
    std::ranges::fill(record, std::byte{0x5a});
    check(guest.call(runtime, "FindNextFileA", {token, output}) == FALSE &&
          guest.cpu.last_error == ERROR_NO_MORE_FILES &&
          std::ranges::all_of(record, [](std::byte value) { return value == std::byte{0x5a}; }),
          "Exhausted search modified its output or returned the wrong error");
    check(guest.call(runtime, "FindClose", {token}) == TRUE &&
          guest.call(runtime, "FindNextFileA", {token, output}) == FALSE && guest.cpu.last_error == ERROR_INVALID_HANDLE &&
          guest.call(runtime, "FindClose", {token}) == FALSE && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "FindClose did not invalidate the guest search token");

    guest.string(path, "mixed\\DeMo.bIn");
    const auto exact = guest.call(runtime, "FindFirstFileA", {path, output});
    check(exact != 0xffffffffu && check_entry() == "Demo.BIN" &&
          guest.call(runtime, "FindClose", {exact}) == TRUE, "Case-insensitive exact-name search failed");
    guest.string(path, "mixed\\absent*.bin");
    check(guest.call(runtime, "FindFirstFileA", {path, output}) == 0xffffffffu &&
          guest.cpu.last_error == ERROR_FILE_NOT_FOUND, "Missing wildcard match reported the wrong error");

    for (const auto pattern : {"..\\*.bin", "mixed\\..\\*.bin", "m*\\*.bin", "\\\\host\\share\\*", "\\\\?\\C:\\*",
                               "mixed\\Demo.BIN:*", "NUL", "X:*.bin"}) {
        guest.string(path, pattern);
        check(guest.call(runtime, "FindFirstFileA", {path, output}) == 0xffffffffu &&
              guest.cpu.last_error == ERROR_INVALID_NAME, "Search accepted an invalid or escaping guest path");
    }
    for (const auto pattern : {"mixed\\Link.BIN", "mixed\\Link.BIN\\*"}) {
        guest.string(path, pattern);
        check(guest.call(runtime, "FindFirstFileA", {path, output}) == 0xffffffffu &&
              guest.cpu.last_error == ERROR_ACCESS_DENIED, "Search exposed a junction name or traversed it");
    }
}

void current_directory_calls(const std::filesystem::path& root) {
    constexpr auto path = Guest::data;
    constexpr auto output = Guest::data + 0x200;
    constexpr auto cwd_output = Guest::data + 0x400;
    constexpr auto missing = 0xffffffffu;
    constexpr char guest_root[] = "C:\\";
    constexpr char guest_mixed[] = "C:\\MiXeD";
    const auto original_host_cwd = std::filesystem::current_path();
    const auto launch_path = root / L"cwd-launch.exe";
    {
        std::ofstream launch_file(launch_path, std::ios::binary);
        launch_file << "synthetic executable";
        check(launch_file.good(), "Could not write the synthetic launch path");
    }
    Win32Thunks runtime(root, {}, {}, {.headless_diagnostics = true});
    runtime.configure_main_module(0x400000, launch_path.native());
    Win32Thunks independent(root);
    Guest guest;
    const auto change = [&](std::string_view name) {
        guest.string(path, name);
        return guest.call(runtime, "SetCurrentDirectoryA", {path});
    };
    const auto output_bytes = guest.memory.write(cwd_output - 1, sizeof(guest_mixed) + 3);
    std::ranges::fill(output_bytes, std::byte{0xa5});
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call(runtime, "GetCurrentDirectoryA", {0, 0}) == sizeof(guest_root) &&
          guest.call(runtime, "GetCurrentDirectoryA", {sizeof(guest_root) - 1, cwd_output}) == sizeof(guest_root) &&
          guest.cpu.last_error == ERROR_BUSY &&
          std::ranges::all_of(output_bytes, [](std::byte value) { return value == std::byte{0xa5}; }),
          "Current-directory sizing modified output or LastError");
    check(guest.call(runtime, "GetCurrentDirectoryA", {sizeof(guest_root), cwd_output}) == sizeof(guest_root) - 1 &&
          guest.memory.string(cwd_output) == guest_root && guest.cpu.last_error == ERROR_BUSY &&
          output_bytes.front() == std::byte{0xa5} && output_bytes[1 + sizeof(guest_root)] == std::byte{0xa5},
          "Current-directory root was not a stable NUL-terminated guest DOS path");
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    check(change("mIxEd/") == TRUE && guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "Could not set a case-insensitive guest directory or preserve LastError");
    check(change(".") == TRUE, "The guest could not retain its current directory");
    std::ranges::fill(output_bytes, std::byte{0xa5});
    check(guest.call(runtime, "GetCurrentDirectoryA", {0, 1}) == sizeof(guest_mixed) &&
          guest.call(runtime, "GetCurrentDirectoryA", {1, Guest::read_only}) == sizeof(guest_mixed) &&
          guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "A sizing call touched an invalid or read-only destination");
    check(guest.call(runtime, "GetCurrentDirectoryA", {260, cwd_output}) == sizeof(guest_mixed) - 1 &&
          guest.memory.string(cwd_output) == guest_mixed && guest.cpu.last_error == ERROR_ALREADY_EXISTS &&
          output_bytes.front() == std::byte{0xa5} && output_bytes[1 + sizeof(guest_mixed)] == std::byte{0xa5},
          "Current-directory output did not resolve the cased guest path or wrote beyond its terminator");
    check(guest.call(runtime, "GetCurrentDirectoryA", {sizeof(guest_mixed), Guest::read_only}) == 0 &&
          guest.cpu.last_error == ERROR_NOACCESS &&
          guest.call(runtime, "GetCurrentDirectoryA", {sizeof(guest_mixed), Guest::last_byte - 1}) == 0 &&
          guest.cpu.last_error == ERROR_NOACCESS, "Current-directory output accepted a read-only or short guest span");
    check(guest.call(independent, "GetCurrentDirectoryA", {sizeof(guest_root), cwd_output}) == sizeof(guest_root) - 1 &&
          guest.memory.string(cwd_output) == guest_root, "Current-directory state leaked to another guest instance");

    guest.string(path, "DEMO.bin");
    const auto read = guest.call(runtime, "CreateFileA", {path, GENERIC_READ, FILE_SHARE_READ, 0,
                                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
    check(read != missing && guest.call(runtime, "CloseHandle", {read}) == TRUE,
          "CreateFileA ignored the guest current directory");
    check(guest.call(independent, "GetFileAttributesA", {path}) == INVALID_FILE_ATTRIBUTES,
          "Changing the guest directory affected an independent Win32 process");
    guest.wide_string(path, L"DEMO.bin");
    const auto wide = guest.call(runtime, "CreateFileW", {path, GENERIC_READ, FILE_SHARE_READ, 0,
                                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
    check(wide != missing && guest.call(runtime, "CloseHandle", {wide}) == TRUE,
          "CreateFileW ignored the guest current directory");
    guest.string(path, "Demo.BIN");
    check(guest.call(runtime, "GetFileAttributesA", {path}) != INVALID_FILE_ATTRIBUTES,
          "GetFileAttributesA ignored the guest current directory");

    guest.string(path, "?e*.b?n");
    const auto find = guest.call(runtime, "FindFirstFileA", {path, output});
    check(find != missing, "FindFirstFileA ignored the guest current directory");
    const std::string first(guest.memory.string(output + 44));
    check(first == "Demo.BIN" || first == "new.bin", "Relative find returned an unexpected match");
    guest.string(path, launch_path.string());
    const auto launch = guest.call(runtime, "CreateFileA", {path, GENERIC_READ, FILE_SHARE_READ, 0,
                                                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
    check(launch != missing && guest.call(runtime, "CloseHandle", {launch}) == TRUE,
          "The exact launch-image alias moved into the guest current directory");

    check(change("absent") == FALSE && guest.cpu.last_error == ERROR_FILE_NOT_FOUND,
          "SetCurrentDirectoryA accepted a missing directory");
    check(change("absent\\child") == FALSE && guest.cpu.last_error == ERROR_PATH_NOT_FOUND &&
          change("Demo.BIN\\child") == FALSE && guest.cpu.last_error == ERROR_PATH_NOT_FOUND,
          "SetCurrentDirectoryA accepted a missing or non-directory parent");
    check(change("Demo.BIN") == FALSE && guest.cpu.last_error == ERROR_DIRECTORY,
          "SetCurrentDirectoryA accepted a regular file");
    check(change("Link.BIN") == FALSE && guest.cpu.last_error == ERROR_ACCESS_DENIED,
          "SetCurrentDirectoryA traversed a junction");
    for (auto invalid : {"", "..", "\\\\host\\share", "\\\\?\\C:\\Windows", "C:relative", "NUL", "*"}) {
        check(change(invalid) == FALSE && guest.cpu.last_error == ERROR_INVALID_NAME,
              "SetCurrentDirectoryA accepted an invalid or escaping path");
    }
    check(guest.call(runtime, "SetCurrentDirectoryA", {1}) == FALSE && guest.cpu.last_error == ERROR_NOACCESS,
          "SetCurrentDirectoryA accepted an invalid guest pointer");
    guest.string(path, "Demo.BIN");
    check(guest.call(runtime, "GetFileAttributesA", {path}) != INVALID_FILE_ATTRIBUTES,
          "An unsuccessful change corrupted the guest current directory");

    check(change(std::filesystem::canonical(root).string() + "\\") == TRUE,
          "The configured headless launch directory did not alias the guest root");
    check(guest.call(runtime, "FindNextFileA", {find, output}) == TRUE &&
          guest.memory.string(output + 44) != first && guest.call(runtime, "FindClose", {find}) == TRUE,
          "Changing the directory moved an in-progress guest enumeration");
    guest.string(path, "Demo.BIN");
    check(guest.call(runtime, "GetFileAttributesA", {path}) == INVALID_FILE_ATTRIBUTES,
          "The guest directory did not return to its configured root");
    guest.string(path, "\\MiXeD\\Demo.BIN");
    check(guest.call(runtime, "GetFileAttributesA", {path}) != INVALID_FILE_ATTRIBUTES &&
          std::filesystem::current_path() == original_host_cwd,
          "Rooted guest lookup or host current-directory isolation failed");
}

void special_folder_calls() {
    const DataDirectory data;
    const DataDirectory outside;
    const auto folder = data.path / L"Documents";
    Win32Thunks runtime(data.path);
    Win32Thunks diagnostics(data.path, {}, {}, {.headless_diagnostics = true});
    Guest guest;
    constexpr auto output = Guest::data + 1;
    constexpr std::uint32_t csidl_personal = 5;
    constexpr char documents[] = "C:\\Documents";
    const auto bytes = guest.memory.write(output - 1, MAX_PATH + 2);
    std::ranges::fill(bytes, std::byte{0xa5});
    const auto get_documents = [&](Win32Thunks& instance, std::uint32_t dest, bool create) {
        return guest.call(instance, "SHGetSpecialFolderPathA", {0, dest, csidl_personal, create});
    };
    check(get_documents(runtime, Guest::last_byte - (MAX_PATH - 2), true) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS && !std::filesystem::exists(folder),
          "A truncated special-folder output created a directory");
    check(guest.call(runtime, "SHGetSpecialFolderPathA", {0, output, 0, TRUE}) == FALSE &&
          guest.cpu.last_error == ERROR_NOT_SUPPORTED && !std::filesystem::exists(folder),
          "An unsupported CSIDL was accepted");
    check(get_documents(runtime, output, false) == FALSE && guest.cpu.last_error == ERROR_FILE_NOT_FOUND &&
          get_documents(diagnostics, output, true) == FALSE && guest.cpu.last_error == ERROR_FILE_NOT_FOUND &&
          !std::filesystem::exists(folder), "A non-creating special-folder request modified the data root");
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    check(get_documents(runtime, output, true) == TRUE && guest.cpu.last_error == ERROR_ALREADY_EXISTS &&
          std::filesystem::is_directory(folder) && guest.memory.string(output) == documents &&
          bytes.front() == std::byte{0xa5} && bytes[sizeof(documents) + 1] == std::byte{0xa5} &&
          bytes.back() == std::byte{0xa5}, "Guest Documents creation, output or LastError mismatch");
    check(get_documents(diagnostics, output, true) == TRUE && guest.memory.string(output) == documents,
          "Headless diagnostic could not query an existing safe directory");
    constexpr auto cwd = Guest::data + 0x200;
    guest.string(cwd, "mixed");
    check(guest.call(runtime, "SetCurrentDirectoryA", {cwd}) == TRUE &&
          get_documents(runtime, output, false) == TRUE &&
          (guest.call(runtime, "GetFileAttributesA", {output}) & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
          guest.cpu.eax != INVALID_FILE_ATTRIBUTES, "Guest Documents path was not rooted after changing directory");

    check(std::filesystem::remove(folder), "Could not remove the synthetic Documents directory");
    make_directory_junction(folder, outside.path);
    check(get_documents(runtime, output, true) == FALSE && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
          get_documents(diagnostics, output, true) == FALSE && guest.cpu.last_error == ERROR_ACCESS_DENIED,
          "Special-folder lookup accepted a junction outside the data root");
}

void create_directory_calls() {
    const DataDirectory data;
    const DataDirectory outside;
    const auto mixed = data.path / L"MiXeD";
    make_directory_junction(mixed / L"Link.BIN", outside.path);
    {
        std::ofstream file(mixed / L"Demo.BIN");
        file << "file collision";
        check(file.good(), "Could not write the synthetic directory collision");
    }
    Win32Thunks runtime(data.path);
    Win32Thunks diagnostics(data.path, {}, {}, {.headless_diagnostics = true});
    Guest guest;
    constexpr auto path = Guest::data;
    constexpr auto security = Guest::data + 0x200;
    const auto create = [&](Win32Thunks& instance, std::string_view name, std::uint32_t attributes = 0) {
        guest.string(path, name);
        return guest.call(instance, "CreateDirectoryA", {path, attributes});
    };
    guest.string(path, "mixed");
    check(guest.call(runtime, "SetCurrentDirectoryA", {path}) == TRUE,
          "Could not choose a guest directory for relative creation");
    guest.put(security, 12);
    guest.put(security + 4, 0);
    guest.put(security + 8, 0);
    guest.cpu.last_error = ERROR_BUSY;
    check(create(runtime, "new-folder\\", security) == TRUE && guest.cpu.last_error == ERROR_BUSY &&
          std::filesystem::is_directory(mixed / L"new-folder"),
          "Relative directory creation lost the guest working directory, attributes or LastError");
    check(create(runtime, "D:\\rooted-folder") == TRUE &&
          std::filesystem::is_directory(data.path / L"rooted-folder"),
          "Absolute guest directory creation ignored the configured data root");
    check(create(runtime, "NeW-FoLdEr") == FALSE && guest.cpu.last_error == ERROR_ALREADY_EXISTS &&
          create(runtime, "Demo.BIN") == FALSE && guest.cpu.last_error == ERROR_ALREADY_EXISTS &&
          create(runtime, ".") == FALSE && guest.cpu.last_error == ERROR_ALREADY_EXISTS &&
          create(runtime, "D:\\") == FALSE && guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "Creating an existing directory or file returned the wrong error");
    check(create(runtime, "missing\\child") == FALSE && guest.cpu.last_error == ERROR_PATH_NOT_FOUND &&
          create(runtime, "Demo.BIN\\child") == FALSE && guest.cpu.last_error == ERROR_PATH_NOT_FOUND &&
          create(runtime, "") == FALSE && guest.cpu.last_error == ERROR_PATH_NOT_FOUND,
          "Directory creation accepted a missing or non-directory parent");

    check(create(diagnostics, "C:\\mixed\\new-folder") == FALSE && guest.cpu.last_error == ERROR_ALREADY_EXISTS &&
          create(diagnostics, "C:\\mixed\\headless-only") == FALSE && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
          !std::filesystem::exists(mixed / L"headless-only"),
          "Headless directory handling created a host directory or hid an existing one");
    for (auto invalid : {"..\\escape", "new-folder\\..\\escape", "\\\\host\\share", "C:relative", "NUL", "*"}) {
        check(create(runtime, invalid) == FALSE && guest.cpu.last_error == ERROR_INVALID_NAME,
              "Directory creation accepted an invalid or escaping guest path");
    }
    check(create(runtime, "Link.BIN") == FALSE && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
          create(runtime, "Link.BIN\\escape") == FALSE && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
          !std::filesystem::exists(outside.path / L"escape"), "Directory creation followed a junction");

    guest.put(security, 11);
    check(create(runtime, "bad-attributes", security) == FALSE && guest.cpu.last_error == ERROR_INVALID_PARAMETER,
          "Directory creation accepted an invalid SECURITY_ATTRIBUTES size");
    guest.put(security, 12);
    guest.put(security + 4, 1);
    check(create(runtime, "bad-attributes", security) == FALSE && guest.cpu.last_error == ERROR_NOT_SUPPORTED,
          "Directory creation accepted a guest security descriptor");
    check(create(runtime, "bad-attributes", Guest::last_byte) == FALSE && guest.cpu.last_error == ERROR_NOACCESS &&
          !std::filesystem::exists(mixed / L"bad-attributes"),
          "Directory creation read a truncated SECURITY_ATTRIBUTES or created the directory");
    check(guest.call(runtime, "CreateDirectoryA", {1, 0}) == FALSE && guest.cpu.last_error == ERROR_NOACCESS,
          "Directory creation accepted an invalid guest name pointer");
    check(std::filesystem::remove(mixed / L"new-folder") &&
          std::filesystem::remove(data.path / L"rooted-folder"), "Could not clean up synthetic directories");
}

void event_calls(Win32Thunks& runtime) {
    Guest guest;
    guest.string(Guest::data, "synthetic-event");
    const auto event = guest.call(runtime, "CreateEventA", {0, 0, 1, Guest::data});
    check(event && guest.cpu.last_error == ERROR_SUCCESS, "Initial event creation failed");
    const auto reopened = guest.call(runtime, "CreateEventA", {0, 1, 0, Guest::data});
    check(reopened && reopened != event && guest.cpu.last_error == ERROR_ALREADY_EXISTS, "Event name lookup failed");
    check(guest.call(runtime, "WaitForSingleObject", {reopened, 0}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "WaitForSingleObject", {event, 0}) == WAIT_TIMEOUT,
          "Auto-reset event did not share its signaled state across handles");
    check(guest.call(runtime, "SetEvent", {event}) == TRUE &&
          guest.call(runtime, "WaitForSingleObject", {reopened, 10}) == WAIT_OBJECT_0, "SetEvent was not visible");
    check(guest.call(runtime, "CloseHandle", {event}) == TRUE &&
          guest.call(runtime, "CloseHandle", {reopened}) == TRUE, "Event closure failed");
    check(guest.call(runtime, "WaitForSingleObject", {event, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "Wait accepted a closed event handle");

    const auto manual = guest.call(runtime, "CreateEventA", {0, 1, 1, 0});
    check(manual && guest.call(runtime, "WaitForSingleObject", {manual, 0}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "WaitForSingleObject", {manual, 0}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "ResetEvent", {manual}) == TRUE &&
          guest.call(runtime, "WaitForSingleObject", {manual, 0}) == WAIT_TIMEOUT,
          "Manual-reset event state mismatch");
    check(guest.call(runtime, "CloseHandle", {manual}) == TRUE, "Manual event closure failed");
}

void semaphore_calls(Win32Thunks& runtime, const std::filesystem::path& root) {
    constexpr auto name = Guest::data;
    constexpr auto handles = Guest::data + 0x80;
    constexpr auto previous = Guest::data + 0x90;
    Guest guest;

    check(guest.call(runtime, "CreateSemaphoreA", {0, 2, 1, 0}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER, "Semaphore accepted an initial count above its limit");
    guest.string(name, "synthetic-semaphore");
    const auto semaphore = guest.call(runtime, "CreateSemaphoreA", {0, 1, 2, name});
    check(semaphore && guest.cpu.last_error == ERROR_SUCCESS, "Initial semaphore creation failed");
    const auto reopened = guest.call(runtime, "CreateSemaphoreA", {0, 7, 8, name});
    check(reopened && reopened != semaphore && guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "Named semaphore reopening failed");
    check(guest.call(runtime, "CreateEventA", {0, 0, 0, name}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "Named semaphore and event used separate namespaces");

    const auto event = guest.call(runtime, "CreateEventA", {0, 0, 0, 0});
    check(event && guest.call(runtime, "ReleaseSemaphore", {event, 1, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "ReleaseSemaphore accepted an event");
    check(guest.call(runtime, "SetEvent", {semaphore}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "SetEvent accepted a semaphore");

    guest.put(handles, event);
    guest.put(handles + 4, reopened);
    check(guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 0}) == WAIT_TIMEOUT &&
          guest.call(runtime, "WaitForMultipleObjects", {2, handles, FALSE, 0}) == WAIT_OBJECT_0 + 1 &&
          guest.call(runtime, "WaitForSingleObject", {semaphore, 0}) == WAIT_TIMEOUT,
          "Wait-all consumed a permit on timeout or wait-any returned the wrong index");

    guest.put(previous, 0x12345678);
    guest.put(previous + 4, 0x99aabbcc);
    check(guest.call(runtime, "ReleaseSemaphore", {semaphore, 2, Guest::read_only}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS &&
          guest.call(runtime, "WaitForSingleObject", {reopened, 0}) == WAIT_TIMEOUT,
          "A fault writing the previous count released semaphore permits");
    check(guest.call(runtime, "ReleaseSemaphore", {semaphore, 2, previous}) == TRUE &&
          guest.get(previous) == 0 && guest.get(previous + 4) == 0x99aabbcc,
          "ReleaseSemaphore did not report the previous count in one guest DWORD");
    guest.put(previous, 0x12345678);
    check(guest.call(runtime, "ReleaseSemaphore", {reopened, 1, previous}) == FALSE &&
          guest.cpu.last_error == ERROR_TOO_MANY_POSTS && guest.get(previous) == 0x12345678,
          "Exceeding the semaphore limit changed the previous count");
    check(guest.call(runtime, "SetEvent", {event}) == TRUE &&
          guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 0}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "WaitForSingleObject", {event, 0}) == WAIT_TIMEOUT &&
          guest.call(runtime, "WaitForSingleObject", {semaphore, 0}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "WaitForMultipleObjects", {2, handles, FALSE, 0}) == WAIT_TIMEOUT,
          "Successful wait-all did not consume exactly one event signal and one semaphore permit");

    check(guest.call(runtime, "WaitForMultipleObjects", {0, 0, FALSE, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          guest.call(runtime, "WaitForMultipleObjects", {MAXIMUM_WAIT_OBJECTS + 1, 0, TRUE, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER, "WaitForMultipleObjects accepted an invalid handle count");
    check(guest.call(runtime, "WaitForMultipleObjects", {2, Guest::last_byte - 3, FALSE, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_NOACCESS, "WaitForMultipleObjects accepted a truncated handle array");
    guest.put(handles, semaphore);
    guest.put(handles + 4, semaphore);
    check(guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER, "WaitForMultipleObjects accepted a duplicate guest handle");
    guest.put(handles + 4, reopened);
    check(guest.call(runtime, "ReleaseSemaphore", {reopened, 1, 0}) == TRUE &&
          guest.call(runtime, "WaitForMultipleObjects", {2, handles, FALSE, 0}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "WaitForSingleObject", {semaphore, 0}) == WAIT_TIMEOUT,
          "Distinct guest handles to one semaphore did not share its count");

    guest.string(name, "mixed/Demo.BIN");
    const auto file = guest.call(runtime, "CreateFileA", {name, GENERIC_READ, FILE_SHARE_READ, 0,
                                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0});
    check(file != INVALID_FILE_ATTRIBUTES, "Could not open the synthetic file used for the wait type check");
    guest.put(handles, file);
    check(guest.call(runtime, "WaitForMultipleObjects", {2, handles, FALSE, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE &&
          guest.call(runtime, "CloseHandle", {file}) == TRUE, "WaitForMultipleObjects accepted a file object");
    check(guest.call(runtime, "CloseHandle", {reopened}) == TRUE &&
          guest.call(runtime, "WaitForMultipleObjects", {1, handles + 4, FALSE, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE &&
          guest.call(runtime, "CloseHandle", {semaphore}) == TRUE &&
          guest.call(runtime, "CloseHandle", {event}) == TRUE, "Wait accepted a closed semaphore");

    Win32Thunks diagnostics(root, {}, {}, {.headless_diagnostics = true});
    const auto unsignaled = guest.call(diagnostics, "CreateSemaphoreA", {0, 0, 1, 0});
    check(unsignaled != 0, "Could not create a diagnostic semaphore");
    guest.put(handles, unsignaled);
    check(guest.call(diagnostics, "WaitForMultipleObjects", {1, handles, FALSE, INFINITE}) == WAIT_TIMEOUT,
          "Headless diagnostic WaitForMultipleObjects did not poll");
}

void wait_timeout_reports(const std::filesystem::path& root) {
    Guest guest;
    Win32Thunks runtime(root);
    const auto first = guest.call(runtime, "CreateEventA", {0, TRUE, FALSE, 0});
    const auto second = guest.call(runtime, "CreateEventA", {0, TRUE, TRUE, 0});
    constexpr auto handles = Guest::data;
    guest.put(handles, first);
    guest.put(handles + 4, second);
    struct Report {
        std::vector<std::uint32_t> handles;
        std::uint32_t milliseconds;
        bool wait_all;
    };
    std::vector<Report> reports;
    runtime.configure_wait_timeout_reporter([&](const Win32Thunks::WaitTimeout& timeout) {
        reports.push_back({{timeout.handles.begin(), timeout.handles.end()},
                           timeout.milliseconds, timeout.wait_all});
        throw std::runtime_error("Synthetic diagnostics consumer failure");
    });
    check(guest.call(runtime, "WaitForSingleObject", {first, 0}) == WAIT_TIMEOUT &&
          guest.call(runtime, "WaitForMultipleObjects", {2, handles, FALSE, 2}) == WAIT_OBJECT_0 + 1 &&
          reports.empty(), "Polling or a successful wait produced a timeout report");
    check(guest.call(runtime, "WaitForSingleObject", {first, 1}) == WAIT_TIMEOUT &&
          guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 2}) == WAIT_TIMEOUT &&
          reports.size() == 2, "A timed wait did not preserve its result or report once");
    check(reports[0].handles == std::vector{first} && reports[0].milliseconds == 1 &&
          !reports[0].wait_all && reports[1].handles == std::vector{first, second} &&
          reports[1].milliseconds == 2 && reports[1].wait_all,
          "Wait timeout report lost guest handles, timeout or wait mode");

    Win32Thunks diagnostics(root, {}, {}, {.headless_diagnostics = true});
    diagnostics.configure_wait_timeout_reporter([&](const Win32Thunks::WaitTimeout&) {
        reports.push_back({});
    });
    const auto headless_event = guest.call(diagnostics, "CreateEventA", {0, TRUE, FALSE, 0});
    check(guest.call(diagnostics, "WaitForSingleObject", {headless_event, INFINITE}) == WAIT_TIMEOUT &&
          reports.size() == 2, "A headless diagnostic poll produced a timeout report");
}

void mutex_calls(Win32Thunks& runtime) {
    constexpr auto name = Guest::data;
    constexpr auto handles = Guest::data + 0x80;
    Guest guest;
    guest.string(name, "synthetic-mutex");
    const auto mutex = guest.call(runtime, "CreateMutexA", {0, TRUE, name});
    check(mutex && guest.cpu.last_error == ERROR_SUCCESS, "Initial mutex creation failed");
    check(guest.call(runtime, "WaitForSingleObject", {mutex, 0}) == WAIT_OBJECT_0,
          "Mutex owner could not acquire recursively");
    check(guest.call(runtime, "CreateEventA", {0, FALSE, FALSE, name}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "Event creation accepted an existing mutex name");
    check(guest.call(runtime, "CreateSemaphoreA", {0, 0, 1, name}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "Semaphore creation accepted an existing mutex name");

    const auto reopened = guest.call(runtime, "CreateMutexA", {0, TRUE, name});
    check(reopened && reopened != mutex && guest.cpu.last_error == ERROR_ALREADY_EXISTS,
          "Named mutex reopening failed");
    const auto verify_contended = [&] {
        std::async(std::launch::async, [&] {
            Guest other;
            other.string(name, "synthetic-mutex");
            const auto same_mutex = other.call(runtime, "CreateMutexA", {0, TRUE, name});
            check(same_mutex && other.cpu.last_error == ERROR_ALREADY_EXISTS,
                  "Other thread could not reopen the named mutex");
            check(other.call(runtime, "ReleaseMutex", {same_mutex}) == FALSE &&
                  other.cpu.last_error == ERROR_NOT_OWNER, "Non-owner released a mutex reopened with initial ownership");
            check(other.call(runtime, "WaitForSingleObject", {same_mutex, 0}) == WAIT_TIMEOUT,
                  "Mutex reopener acquired while another thread still owned it");
            check(other.call(runtime, "CloseHandle", {same_mutex}) == TRUE,
                  "Other thread could not close its mutex handle");
        }).get();
    };
    verify_contended();
    check(guest.call(runtime, "ReleaseMutex", {reopened}) == TRUE,
          "Owning thread could not release the mutex through a reopened handle");
    verify_contended();
    check(guest.call(runtime, "ReleaseMutex", {mutex}) == TRUE, "Final recursive mutex release failed");

    const auto event = guest.call(runtime, "CreateEventA", {0, TRUE, FALSE, 0});
    check(event, "Could not create the event for the mutex wait fixture");
    check(guest.call(runtime, "ReleaseMutex", {event}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "ReleaseMutex accepted an event token");

    const auto acquire_and_exit = [&](std::uint32_t token) {
        // Join before the next guest wait so the native mutex has actually been abandoned.
        std::packaged_task<void()> acquire([&] {
            Guest other;
            check(other.call(runtime, "WaitForSingleObject", {token, 0}) == WAIT_OBJECT_0,
                  "A mutex remained owned after its final release");
        });
        auto result = acquire.get_future();
        std::thread owner(std::move(acquire));
        owner.join();
        result.get();
    };
    guest.put(handles, event);
    guest.put(handles + 4, mutex);
    acquire_and_exit(reopened);
    check(guest.call(runtime, "WaitForMultipleObjects", {2, handles, FALSE, 0}) == WAIT_ABANDONED_0 + 1 &&
          guest.call(runtime, "ReleaseMutex", {mutex}) == TRUE,
          "Wait-any lost the abandoned mutex index or did not transfer ownership");
    acquire_and_exit(mutex);
    check(guest.call(runtime, "WaitForSingleObject", {reopened, 0}) == WAIT_ABANDONED &&
          guest.call(runtime, "ReleaseMutex", {reopened}) == TRUE,
          "Single wait did not transfer abandoned mutex ownership");

    check(guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 0}) == WAIT_TIMEOUT &&
          guest.call(runtime, "ReleaseMutex", {mutex}) == FALSE &&
          guest.cpu.last_error == ERROR_NOT_OWNER, "Unsuccessful wait-all acquired a mutex");
    check(guest.call(runtime, "SetEvent", {event}) == TRUE &&
          guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 0}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "ReleaseMutex", {mutex}) == TRUE,
          "Successful wait-all did not acquire a mutex alongside an event");
    check(guest.call(runtime, "CloseHandle", {event}) == TRUE &&
          guest.call(runtime, "CloseHandle", {reopened}) == TRUE &&
          guest.call(runtime, "CloseHandle", {mutex}) == TRUE, "Mutex fixture handle cleanup failed");

    std::puts("PASS: guest mutex ownership, recursive release, named reopening and abandoned waits");
}

void dynamic_tls_calls(const std::filesystem::path& root) {
    constexpr std::size_t capacity = 1088;
    Win32Thunks runtime(root);
    Guest guest;
    const auto imports = Win32Thunks::imports();
    constexpr std::array<std::string_view, 4> names{"TlsAlloc", "TlsGetValue", "TlsSetValue", "TlsFree"};
    const auto predecessor = std::ranges::find(imports, 0xf10003a0u, &pirates::Pe32ImportThunk::guest_address);
    check(predecessor != imports.end() && imports.end() - predecessor > std::ssize(names) &&
          std::get<std::string_view>(predecessor->symbol) == "SystemParametersInfoA",
          "Dynamic TLS displaced an existing thunk-table entry");
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto& entry = predecessor[i + 1];
        check(entry.module == "kernel32.dll" && std::get<std::string_view>(entry.symbol) == names[i] &&
              entry.guest_address == 0xf10003b0u + 16u * i,
              "Dynamic TLS import name or append-only token was incorrect");
    }

    guest.cpu.last_error = ERROR_BUSY;
    const auto slot = guest.call(runtime, "TlsAlloc", {});
    check(slot < capacity && guest.cpu.last_error == ERROR_BUSY, "TlsAlloc changed last error on success");
    check(guest.call(runtime, "TlsGetValue", {slot}) == 0 && guest.cpu.last_error == ERROR_SUCCESS,
          "A new TLS slot did not contain an unambiguous null value");
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call(runtime, "TlsSetValue", {slot, 0x89abcdefu}) == TRUE && guest.cpu.last_error == ERROR_BUSY &&
          guest.call(runtime, "TlsGetValue", {slot}) == 0x89abcdefu && guest.cpu.last_error == ERROR_SUCCESS,
          "TLS failed to round-trip an opaque 32-bit payload or preserve set last error");
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call(runtime, "TlsFree", {slot}) == TRUE && guest.cpu.last_error == ERROR_BUSY &&
          guest.call(runtime, "TlsGetValue", {slot}) == 0 && guest.cpu.last_error == ERROR_SUCCESS,
          "TlsFree retained the old value or changed last error on success");
    check(guest.call(runtime, "TlsFree", {slot}) == FALSE && guest.cpu.last_error == ERROR_INVALID_PARAMETER,
          "TlsFree accepted a double free");
    check(guest.call(runtime, "TlsSetValue", {slot, 0x11223344u}) == TRUE &&
          guest.call(runtime, "TlsGetValue", {slot}) == 0x11223344u && guest.cpu.last_error == ERROR_SUCCESS &&
          guest.call(runtime, "TlsAlloc", {}) == slot && guest.call(runtime, "TlsGetValue", {slot}) == 0,
          "The Win32 free-index fast path or zero initialization on reuse was incorrect");
    check(guest.call(runtime, "TlsGetValue", {static_cast<std::uint32_t>(capacity)}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          guest.call(runtime, "TlsSetValue", {TLS_OUT_OF_INDEXES, 1}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          guest.call(runtime, "TlsFree", {TLS_OUT_OF_INDEXES}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER, "Dynamic TLS accepted an out-of-range index");

    std::array<bool, capacity> taken{};
    taken[slot] = true;
    for (std::size_t remaining = capacity - 1; remaining > 0; --remaining) {
        const auto index = guest.call(runtime, "TlsAlloc", {});
        check(index < capacity && !taken[index], "Dynamic TLS exhausted early or returned an allocated index");
        taken[index] = true;
    }
    check(guest.call(runtime, "TlsAlloc", {}) == TLS_OUT_OF_INDEXES &&
          guest.cpu.last_error == ERROR_NOT_ENOUGH_MEMORY, "Dynamic TLS exhaustion returned the wrong error");
    check(guest.call(runtime, "TlsFree", {slot}) == TRUE && guest.call(runtime, "TlsAlloc", {}) == slot &&
          guest.call(runtime, "TlsGetValue", {slot}) == 0, "Dynamic TLS did not reclaim a slot after exhaustion");
    std::puts("PASS: Win32 TLS allocation, free-index access, last error, bounds and capacity");
}

void guest_thread_calls(const std::filesystem::path& root) {
    constexpr auto entry = 0x401200u;
    constexpr auto id_address = Guest::data;
    constexpr auto handles = Guest::data + 0x20;
    constexpr auto exit_address = Guest::data + 0x40;
    constexpr auto completed_code = 0xdeadbeefu;
    constexpr auto sentinel = 0x1f2e3d4cu;
    constexpr auto process_api = "GetCurrentProcessId";
    constexpr auto thread_api = "GetCurrentThreadId";
    struct Probe {
        std::promise<std::array<std::uint32_t, 16>> started;
        std::promise<bool> finished;
        std::mutex mutex;
        std::condition_variable_any changed;
        bool released{};
    };
    std::array<Probe, 2> probes;
    std::atomic<bool> check_table_on_shutdown{false};
    std::atomic<std::uint32_t> shutdown_wait{WAIT_FAILED};
    std::atomic<std::uint32_t> first_tls_after_reuse{0xffffffffu};
    Win32Thunks unrelated(root);
    Win32Thunks runtime(root);
    const auto thread_imports = Win32Thunks::guest_thread_imports();
    Guest guest;
    guest.cpu.last_error = ERROR_BUSY;
    const auto process_id = guest.call(runtime, process_api, {});
    const auto main_thread_id = guest.call(runtime, thread_api, {});
    const auto imports = Win32Thunks::imports();
    const auto file_time = std::ranges::find_if(imports, [](const auto& entry) {
        return std::get<std::string_view>(entry.symbol) == "GetSystemTimeAsFileTime";
    });
    check(imports.end() - file_time >= 3, "Appended identity imports are missing");
    const auto& process_import = file_time[1];
    const auto& thread_import = file_time[2];
    check(process_id != 0 && guest.call(runtime, process_api, {}) == process_id &&
          guest.cpu.last_error == ERROR_BUSY &&
          std::get<std::string_view>(process_import.symbol) == process_api &&
          process_import.guest_address == file_time->guest_address + 16,
          "Virtual process ID or appended thunk token was unstable");
    check(main_thread_id != 0 && main_thread_id != process_id && guest.call(runtime, thread_api, {}) == main_thread_id &&
          guest.cpu.last_error == ERROR_BUSY && std::get<std::string_view>(thread_import.symbol) == thread_api &&
          thread_import.guest_address == process_import.guest_address + 16,
          "Main thread ID or appended thunk token was unstable");
    for (const auto& import : thread_imports) {
        guest.cpu.eip = import.guest_address;
        check(!runtime.describe(import.guest_address) && !runtime.invoke(guest.cpu, guest.memory) &&
              std::ranges::none_of(Win32Thunks::imports(), [&](const auto& item) {
                  return item.guest_address == import.guest_address || item.symbol == import.symbol;
              }), "Unconfigured thread API was exposed in the default import table");
    }
    constexpr std::uint32_t main_tls_value = 0x13579bdfu;
    constexpr std::uint32_t other_tls_value = 0x2468ace0u;
    constexpr std::uint32_t worker_tls_value = 0x98765430u;
    const auto tls_slot = guest.call(runtime, "TlsAlloc", {});
    const auto other_slot = guest.call(unrelated, "TlsAlloc", {});
    check(tls_slot != TLS_OUT_OF_INDEXES && tls_slot == other_slot &&
          guest.call(runtime, "TlsSetValue", {tls_slot, main_tls_value}) == TRUE &&
          guest.call(unrelated, "TlsSetValue", {other_slot, other_tls_value}) == TRUE,
          "Could not prepare independent process-local TLS values");
    const auto event = guest.call(runtime, "CreateEventA", {0, TRUE, TRUE, 0});
    check(event != 0, "Could not create the guest thread wait fixture event");
    const auto worker_cursor = guest.call(runtime, "LoadCursorA", {0, 32512});
    const auto main_cursor = guest.call(runtime, "LoadCursorA", {0, 32514});
    check(worker_cursor && main_cursor && guest.call(runtime, "SetCursor", {main_cursor}) == 0,
          "Could not select the main guest thread cursor");
    check(guest.call(runtime, "CoInitialize", {0}) == S_OK, "Could not initialize the main guest COM apartment");

    auto first_started = probes[0].started.get_future();
    auto first_finished = probes[0].finished.get_future();
    auto second_started = probes[1].started.get_future();
    auto second_finished = probes[1].finished.get_future();
    runtime.configure_guest_thread_executor([&](std::stop_token stop, std::uint32_t address,
                                                 std::uint32_t parameter, std::uint32_t id) {
        auto& probe = probes.at(parameter);
        Guest worker;
        const auto initial_tls = worker.call(runtime, "TlsGetValue", {tls_slot});
        const auto written_tls = worker.call(runtime, "TlsSetValue", {tls_slot, worker_tls_value + parameter});
        const auto initial_cursor = worker.call(runtime, "GetCursor", {});
        const auto previous_cursor = worker.call(runtime, "SetCursor", {worker_cursor});
        const auto initialize = worker.call(runtime, "CoInitialize", {0});
        const auto repeat_initialize = worker.call(runtime, "CoInitialize", {0});
        const auto uninitialize = worker.call(runtime, "CoUninitialize", {});
        probe.started.set_value({address, parameter, id, worker.call(runtime, process_api, {}),
                                 worker.call(runtime, thread_api, {}), worker.call(unrelated, thread_api, {}),
                                 initial_tls, written_tls, worker.call(runtime, "TlsGetValue", {tls_slot}),
                                 worker.call(unrelated, "TlsGetValue", {other_slot}), initial_cursor,
                                 previous_cursor, worker.call(runtime, "GetCursor", {}),
                                 initialize, repeat_initialize, uninitialize});
        {
            std::unique_lock lock(probe.mutex);
            probe.changed.wait(lock, stop, [&] { return probe.released; });
        }
        if (parameter == 0) {
            first_tls_after_reuse.store(worker.call(runtime, "TlsGetValue", {tls_slot}));
        }
        if (check_table_on_shutdown.load()) {
            shutdown_wait.store(worker.call(runtime, "WaitForSingleObject", {event, 0}));
        }
        probe.finished.set_value(stop.stop_requested());
        return completed_code;
    }, 1);
    for (const auto& import : thread_imports) {
        const auto description = runtime.describe(import.guest_address);
        check(description && description->module == import.module && description->symbol == import.symbol,
              "Configured thread API has an incorrect thunk description");
    }

    guest.put(id_address, sentinel);
    check(guest.call_import(runtime, thread_imports, "CreateThread",
                            {0, 0, entry, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, id_address}) == 0 &&
          guest.cpu.last_error == ERROR_NOT_SUPPORTED && guest.get(id_address) == sentinel,
          "Unsupported flags launched a thread or changed its optional ID");
    check(guest.call_import(runtime, thread_imports, "CreateThread", {0, 0, 0, 0, 0, id_address}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER && guest.get(id_address) == sentinel,
          "Null start address was accepted");
    check(guest.call_import(runtime, thread_imports, "CreateThread", {0, 0, entry, 0, 0, Guest::read_only}) == 0 &&
          guest.cpu.last_error == ERROR_NOACCESS && first_started.wait_for(0ms) == std::future_status::timeout,
          "CreateThread did not validate its optional ID output before launch");

    guest.put(id_address + 4, sentinel);
    const auto first = guest.call_import(runtime, thread_imports, "CreateThread", {0, 0, entry, 0, 0, id_address});
    check(first != 0 && first_started.wait_for(5s) == std::future_status::ready, "First guest worker did not start");
    guest.put(exit_address, sentinel);
    guest.put(exit_address + 4, sentinel);
    check(guest.call_import(runtime, thread_imports, "GetExitCodeThread", {event, exit_address}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE && guest.get(exit_address) == sentinel,
          "GetExitCodeThread accepted an event handle or wrote an output on failure");
    check(guest.call_import(runtime, thread_imports, "GetExitCodeThread", {first, Guest::read_only}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS,
          "GetExitCodeThread accepted a read-only guest output");
    guest.cpu.last_error = ERROR_INVALID_DATA;
    check(guest.call_import(runtime, thread_imports, "GetExitCodeThread", {first, exit_address}) == TRUE &&
          guest.get(exit_address) == STILL_ACTIVE && guest.get(exit_address + 4) == sentinel &&
          guest.cpu.last_error == ERROR_INVALID_DATA,
          "GetExitCodeThread did not write only STILL_ACTIVE or changed last error on success");

    const auto first_args = first_started.get();
    check(first_args == std::array<std::uint32_t, 16>{entry, 0, 1, process_id, guest.get(id_address), main_thread_id,
                                                     0, TRUE, worker_tls_value, other_tls_value, 0, 0, worker_cursor,
                                                     S_OK, S_FALSE, 0} &&
          first_args[2] == first_args[4] && first_args[2] != main_thread_id && first_args[2] != process_id &&
          guest.get(id_address + 4) == sentinel,
          "Guest worker arguments, IDs, TLS, cursor or COM initialization were incorrect");
    check(guest.call(runtime, "GetCursor", {}) == main_cursor && guest.call(unrelated, "GetCursor", {}) == 0,
          "Worker cursor changes leaked to its main thread or an unrelated guest runtime");
    check(guest.call(runtime, "WaitForSingleObject", {first, 0}) == WAIT_TIMEOUT,
          "A running guest worker handle was signaled");
    guest.put(handles, event);
    guest.put(handles + 4, first);
    check(guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 0}) == WAIT_TIMEOUT,
          "Wait-all ignored a running guest worker");
    check(guest.call(runtime, "TlsGetValue", {tls_slot}) == main_tls_value &&
          guest.call(runtime, "TlsFree", {tls_slot}) == TRUE && guest.call(runtime, "TlsAlloc", {}) == tls_slot &&
          guest.call(runtime, "TlsGetValue", {tls_slot}) == 0 &&
          guest.call(runtime, "TlsSetValue", {tls_slot, main_tls_value + 1}) == TRUE,
          "A live worker changed main-thread TLS or prevented process-wide slot reuse");
    {
        const std::lock_guard lock(probes[0].mutex);
        probes[0].released = true;
    }
    probes[0].changed.notify_all();
    check(guest.call(runtime, "WaitForMultipleObjects", {2, handles, TRUE, 5000}) == WAIT_OBJECT_0 &&
          guest.call(runtime, "WaitForSingleObject", {first, 0}) == WAIT_OBJECT_0 && !first_finished.get(),
          "Completed worker did not signal wait-all and single wait");
    check(first_tls_after_reuse.load() == 0 && guest.call(runtime, "TlsGetValue", {tls_slot}) == main_tls_value + 1,
          "TLS slot reuse returned a stale value to a running worker or changed the main thread's value");
    check(guest.call_import(runtime, thread_imports, "GetExitCodeThread", {first, exit_address}) == TRUE &&
          guest.get(exit_address) == completed_code && guest.get(exit_address + 4) == sentinel,
          "GetExitCodeThread did not preserve the worker's full 32-bit exit code");

    const auto second = guest.call_import(runtime, thread_imports, "CreateThread", {0, 0, entry, 1, 0, 0});
    check(second != 0 && second_started.wait_for(5s) == std::future_status::ready,
          "Completed worker was not reaped from the limit or null ID output was rejected");
    const auto second_args = second_started.get();
    check(second_args == std::array<std::uint32_t, 16>{entry, 1, 2, process_id, 2, main_thread_id,
                                                      0, TRUE, worker_tls_value + 1, other_tls_value, 0, 0, worker_cursor,
                                                      S_OK, S_FALSE, 0} &&
          second_args[2] != main_thread_id && second_args[2] != process_id,
          "Second worker received an incorrect guest ID or inherited TLS, cursor or COM state");
    check(guest.call(runtime, "CloseHandle", {second}) == TRUE &&
          guest.call(runtime, "WaitForSingleObject", {second, 0}) == WAIT_FAILED &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE && second_finished.wait_for(0ms) == std::future_status::timeout,
          "Closing a guest thread handle either kept it waitable or canceled its worker");
    guest.put(exit_address, sentinel);
    check(guest.call_import(runtime, thread_imports, "GetExitCodeThread", {second, exit_address}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE && guest.get(exit_address) == sentinel,
          "GetExitCodeThread accepted a closed thread handle or wrote an output on failure");
    guest.put(id_address, sentinel);
    check(guest.call_import(runtime, thread_imports, "CreateThread", {0, 0, entry, 0, 0, id_address}) == 0 &&
          guest.cpu.last_error == ERROR_MAX_THRDS_REACHED && guest.get(id_address) == sentinel,
          "Closing a running worker allowed the table to exceed its active worker limit");
    check_table_on_shutdown.store(true);
    runtime.shutdown_guest_threads();
    check(second_finished.wait_for(0ms) == std::future_status::ready && second_finished.get() &&
          shutdown_wait.load() == WAIT_OBJECT_0, "Shutdown failed to stop and join the closed-handle worker");
    check(guest.call_import(runtime, thread_imports, "CreateThread", {0, 0, entry, 1, 0, id_address}) == 0 &&
          guest.cpu.last_error == ERROR_SHUTDOWN_IN_PROGRESS && guest.get(id_address) == sentinel,
          "Guest thread shutdown allowed another worker");
    check(guest.call(runtime, "CloseHandle", {first}) == TRUE && guest.call(runtime, "CloseHandle", {event}) == TRUE,
          "Guest thread fixture handle cleanup failed");
    check(guest.call(runtime, "CoInitialize", {0}) == S_FALSE && guest.call(runtime, "CoUninitialize", {}) == 0 &&
          guest.call(runtime, "CoUninitialize", {}) == 0 && guest.call(runtime, "CoInitialize", {0}) == S_OK &&
          guest.call(runtime, "CoUninitialize", {}) == 0, "Guest workers changed the main COM initialization depth");

    std::atomic<unsigned> diagnostic_calls{};
    Win32Thunks diagnostics(root, {}, {}, {.headless_diagnostics = true});
    check(guest.call(diagnostics, process_api, {}) == process_id && guest.call(diagnostics, thread_api, {}) == main_thread_id,
          "Diagnostics used a different guest process or main thread identity");
    diagnostics.configure_guest_thread_executor([&](std::stop_token, std::uint32_t, std::uint32_t, std::uint32_t) {
        ++diagnostic_calls;
        return 0u;
    });
    check(guest.call_import(diagnostics, thread_imports, "CreateThread", {0, 0, entry, 0, 0, id_address}) == 0 &&
          guest.cpu.last_error == ERROR_NOT_SUPPORTED && diagnostic_calls.load() == 0 &&
          guest.get(id_address) == sentinel, "Headless diagnostics launched an asynchronous guest worker");

    std::promise<void> destructor_worker_started;
    std::promise<std::uint32_t> destructor_worker_result;
    auto destructor_started = destructor_worker_started.get_future();
    auto destructor_result = destructor_worker_result.get_future();
    auto borrowed = std::make_shared<const std::uint32_t>(sentinel);
    const std::weak_ptr<const std::uint32_t> capture_lifetime = borrowed;
    {
        Win32Thunks teardown(root);
        teardown.configure_guest_thread_executor(
            [&, lifetime = borrowed](std::stop_token stop, std::uint32_t, std::uint32_t, std::uint32_t) {
                std::mutex mutex;
                std::condition_variable_any changed;
                destructor_worker_started.set_value();
                std::unique_lock lock(mutex);
                changed.wait(lock, stop, [] { return false; });
                destructor_worker_result.set_value(*lifetime);
                return 0u;
            });
        const auto token = guest.call_import(teardown, thread_imports, "CreateThread", {0, 0, entry, 0, 0, 0});
        check(token && destructor_started.wait_for(5s) == std::future_status::ready, "Destructor fixture worker did not start");
        check(guest.call(teardown, "CloseHandle", {token}) == TRUE, "Destructor fixture handle close failed");
        borrowed.reset();
        check(!capture_lifetime.expired(), "Closing a guest thread handle destroyed its executor resources");
    }
    check(destructor_result.wait_for(0ms) == std::future_status::ready && destructor_result.get() == sentinel &&
          capture_lifetime.expired(), "Thunk table destruction did not join its worker before releasing the executor");
    std::atomic<unsigned> normal_returns{};
    Win32Thunks faults(root);
    faults.configure_guest_thread_executor([&](std::stop_token, std::uint32_t, std::uint32_t parameter, std::uint32_t) {
        if (parameter == 0) {
            throw std::runtime_error("Synthetic guest executor failure");
        }
        ++normal_returns;
        return 0u;
    }, 1);
    const auto failed = guest.call_import(faults, thread_imports, "CreateThread", {0, 0, entry, 0, 0, 0});
    check(failed && guest.call(faults, "WaitForSingleObject", {failed, 5000}) == WAIT_OBJECT_0,
          "Throwing executor did not terminate its worker and signal the handle");
    check(guest.call_import(faults, thread_imports, "GetExitCodeThread", {failed, exit_address}) == TRUE &&
          guest.get(exit_address) == ERROR_UNHANDLED_EXCEPTION && guest.get(exit_address + 4) == sentinel,
          "GetExitCodeThread did not report the executor's exception exit code");
    const auto next = guest.call_import(faults, thread_imports, "CreateThread", {0, 0, entry, 1, 0, 0});
    check(next && guest.call(faults, "WaitForSingleObject", {next, 5000}) == WAIT_OBJECT_0 &&
          normal_returns.load() == 1,
          "A failed worker prevented a later executor from running at the same active worker limit");
    check(guest.call(faults, "CloseHandle", {failed}) == TRUE &&
          guest.call(faults, "CloseHandle", {next}) == TRUE, "Executor fault fixture handle cleanup failed");
    std::atomic<unsigned> resumed_calls{};
    std::promise<std::array<std::uint32_t, 3>> resumed_entry;
    auto resumed_observation = resumed_entry.get_future();
    Win32Thunks suspended(root);
    suspended.configure_guest_thread_executor([&](std::stop_token, std::uint32_t address,
                                                   std::uint32_t parameter, std::uint32_t id) {
        if (++resumed_calls == 1) {
            resumed_entry.set_value({address, parameter, id});
        }
        return completed_code;
    }, 1);
    const auto pending = guest.call_import(suspended, thread_imports, "CreateThread",
                                           {0, 0, entry, sentinel, CREATE_SUSPENDED, id_address});
    const auto pending_id = guest.get(id_address);
    check(pending && pending_id && pending_id != sentinel && resumed_calls.load() == 0 &&
          guest.call(suspended, "WaitForSingleObject", {pending, 0}) == WAIT_TIMEOUT &&
          guest.call_import(suspended, thread_imports, "GetExitCodeThread", {pending, exit_address}) == TRUE &&
          guest.get(exit_address) == STILL_ACTIVE,
          "A suspended thread ran early or lacked a valid pending token and ID");
    check(guest.call_import(suspended, thread_imports, "ResumeThread", {0}) == UINT32_MAX &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "ResumeThread accepted a null handle");
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call_import(suspended, thread_imports, "ResumeThread", {pending}) == 1 &&
          guest.call_import(suspended, thread_imports, "ResumeThread", {pending}) == 0 &&
          guest.cpu.last_error == ERROR_BUSY, "ResumeThread did not return the previous suspend count");
    check(guest.call(suspended, "WaitForSingleObject", {pending, 5000}) == WAIT_OBJECT_0 &&
          resumed_observation.wait_for(0ms) == std::future_status::ready &&
          resumed_observation.get() == std::array{entry, sentinel, pending_id} &&
          guest.call_import(suspended, thread_imports, "GetExitCodeThread", {pending, exit_address}) == TRUE &&
          guest.get(exit_address) == completed_code, "Resumed entry arguments or exit status changed");
    check(guest.call(suspended, "CloseHandle", {pending}) == TRUE, "Could not close the resumed worker handle");
    const auto unresumed = guest.call_import(suspended, thread_imports, "CreateThread",
                                             {0, 0, entry, 0, CREATE_SUSPENDED, 0});
    check(unresumed && guest.call(suspended, "CloseHandle", {unresumed}) == TRUE,
          "Could not close an unresumed worker handle");
    check(guest.call_import(suspended, thread_imports, "CreateThread", {0, 0, entry, 0, 0, 0}) == 0 &&
          guest.cpu.last_error == ERROR_MAX_THRDS_REACHED, "A closed suspended handle bypassed the worker limit");
    suspended.shutdown_guest_threads();
    check(resumed_calls.load() == 1, "Shutdown ran a suspended entry point");
    std::puts("PASS: suspended guest thread signaling, resume count and unresumed shutdown");
    std::puts("PASS: guest executor exception signals its handle and permits a replacement worker");
    std::puts("PASS: opt-in guest thread exit codes, invalid handles and guest output validation");
    std::puts("PASS: opt-in guest thread ID, bounded workers, wait, handle close and cooperative shutdown");
}

void cooperative_guest_thread_contexts(const std::filesystem::path& root) {
    constexpr std::string_view thread_api = "GetCurrentThreadId";
    constexpr std::uint32_t sentinel = 0x12345678u;
    Guest guest;
    Win32Thunks cooperative(root);
    const auto main_id = guest.call(cooperative, thread_api, {});
    const auto cooperative_tls = guest.call(cooperative, "TlsAlloc", {});
    check(cooperative_tls != TLS_OUT_OF_INDEXES &&
          guest.call(cooperative, "TlsSetValue", {cooperative_tls, sentinel}) == TRUE,
          "Could not initialize main TLS for the cooperative fixture");
    const auto slice_one = cooperative.create_guest_thread_context();
    const auto slice_two = cooperative.create_guest_thread_context();
    check(slice_one->id() != main_id && slice_two->id() != main_id && slice_one->id() != slice_two->id(),
          "Cooperative guest IDs overlap");
    struct InterruptedSlice {};
    cooperative.with_guest_thread_context(*slice_one, [&] {
        check(guest.call(cooperative, thread_api, {}) == slice_one->id() &&
              guest.call(cooperative, "TlsGetValue", {cooperative_tls}) == 0 &&
              guest.call(cooperative, "TlsSetValue", {cooperative_tls, 1}) == TRUE,
              "A cooperative context inherited main TLS or identity");
        try {
            cooperative.with_guest_thread_context(*slice_two, [&] {
                check(guest.call(cooperative, thread_api, {}) == slice_two->id() &&
                      guest.call(cooperative, "TlsGetValue", {cooperative_tls}) == 0 &&
                      guest.call(cooperative, "TlsSetValue", {cooperative_tls, 2}) == TRUE,
                      "Nested cooperative context inherited another worker's TLS or identity");
                throw InterruptedSlice{};
            });
            throw std::runtime_error("Interrupted slice returned normally");
        } catch (const InterruptedSlice&) {
            check(guest.call(cooperative, thread_api, {}) == slice_one->id() &&
                  guest.call(cooperative, "TlsGetValue", {cooperative_tls}) == 1,
                  "Interrupted slice did not restore the caller's state");
        }
    });
    cooperative.with_guest_thread_context(*slice_two, [&] {
        check(guest.call(cooperative, "TlsGetValue", {cooperative_tls}) == 2,
              "A later slice lost its thread-local storage");
    });
    Win32Thunks unrelated(root);
    try {
        unrelated.with_guest_thread_context(*slice_one, [] {});
        throw std::runtime_error("A different runtime accepted the cooperative context");
    } catch (const std::invalid_argument&) {
    }
    check(guest.call(cooperative, thread_api, {}) == main_id &&
          guest.call(cooperative, "TlsGetValue", {cooperative_tls}) == sentinel,
          "Cooperative slices changed main TLS or identity");
    std::puts("PASS: cooperative guest scopes preserve TLS, identity and nested restoration");
}

void cooperative_guest_waits(const std::filesystem::path& root) {
    Win32Thunks runtime(root, {}, {}, {.headless_diagnostics = true});
    Guest guest;
    const auto event = guest.call(runtime, "CreateEventA", {0, FALSE, FALSE, 0});
    const auto semaphore = guest.call(runtime, "CreateSemaphoreA", {0, 1, 1, 0});
    const auto mutex = guest.call(runtime, "CreateMutexA", {0, FALSE, 0});
    check(event && semaphore && mutex, "Could not create cooperative wait handles");
    const std::array handles{event, semaphore};
    const auto timed_out = runtime.poll_cooperative_wait(handles, true);
    check(timed_out.supported && timed_out.result == WAIT_TIMEOUT && !timed_out.error,
          "Cooperative wait-all did not defer an unsignaled event");
    check(guest.call(runtime, "SetEvent", {event}) == TRUE, "Could not signal the cooperative event");
    const auto completed = runtime.poll_cooperative_wait(handles, true);
    check(completed.supported && completed.result == WAIT_OBJECT_0 && !completed.error &&
          runtime.poll_cooperative_wait(handles, false).result == WAIT_TIMEOUT,
          "Cooperative wait-all partially consumed a signal or consumed one twice");
    check(guest.call(runtime, "ReleaseSemaphore", {semaphore, 1, 0}) == TRUE &&
          runtime.poll_cooperative_wait(handles, false).result == WAIT_OBJECT_0 + 1,
          "Cooperative wait-any lost the signaled handle index");

    check(guest.call(runtime, "SetEvent", {event}) == TRUE, "Could not resignal the cooperative event");
    auto worker = runtime.create_guest_thread_context();
    const auto as_worker = [&](const auto& action) { runtime.with_guest_thread_context(*worker, action); };
    const std::array mutex_only{mutex};
    check(runtime.poll_cooperative_wait(mutex_only, false).result == WAIT_OBJECT_0 &&
          runtime.poll_cooperative_wait(std::array{mutex, event}, false).result == WAIT_OBJECT_0,
          "A guest thread could not acquire its mutex recursively");
    as_worker([&] {
        check(runtime.poll_cooperative_wait(mutex_only, false).result == WAIT_TIMEOUT &&
              runtime.poll_cooperative_wait(std::array{mutex, event}, true).result == WAIT_TIMEOUT &&
              guest.call(runtime, "ReleaseMutex", {mutex}) == FALSE && guest.cpu.last_error == ERROR_NOT_OWNER,
              "A second guest thread shared mutex ownership with the first");
    });
    check(guest.call(runtime, "ReleaseMutex", {mutex}) == TRUE, "Could not release the recursive mutex level");
    as_worker([&] {
        check(runtime.poll_cooperative_wait(mutex_only, false).result == WAIT_TIMEOUT,
              "A mutex changed owner before its final release");
    });
    check(guest.call(runtime, "ReleaseMutex", {mutex}) == TRUE && guest.call(runtime, "ReleaseMutex", {mutex}) == FALSE &&
          guest.cpu.last_error == ERROR_NOT_OWNER, "A released mutex kept an owner");
    const auto worker_handle = runtime.create_guest_thread_handle(*worker);
    constexpr auto section = Guest::data;
    guest.call(runtime, "InitializeCriticalSection", {section});
    as_worker([&] {
        check(runtime.poll_cooperative_wait(mutex_only, false).result == WAIT_OBJECT_0,
              "A released mutex stayed unavailable to another guest thread");
        guest.call(runtime, "EnterCriticalSection", {section});
        check(!runtime.critical_section_would_block(section), "A critical section blocked its owner");
    });
    check(runtime.critical_section_would_block(section), "A critical section ignored its guest owner");
    guest.call(runtime, "LeaveCriticalSection", {section});
    check(guest.cpu.last_error == ERROR_NOT_OWNER, "Another guest thread released a critical section");
    as_worker([&] { guest.call(runtime, "LeaveCriticalSection", {section}); });
    check(!runtime.critical_section_would_block(section), "A released critical section still blocked");
    guest.call(runtime, "DeleteCriticalSection", {section});

    // Ending the worker signals its handle and abandons the mutex, which the next owner sees once.
    check(runtime.is_guest_thread_handle(*worker, worker_handle) && !runtime.is_guest_thread_handle(*worker, event) &&
          runtime.poll_cooperative_wait(std::array{worker_handle}, false).result == WAIT_TIMEOUT,
          "A live cooperative thread handle was signaled or misidentified");
    runtime.complete_guest_thread(*worker);
    check(runtime.poll_cooperative_wait(std::array{worker_handle, mutex}, true).result == WAIT_ABANDONED_0 &&
          runtime.poll_cooperative_wait(std::array{worker_handle}, false).result == WAIT_OBJECT_0 &&
          runtime.poll_cooperative_wait(mutex_only, false).result == WAIT_OBJECT_0,
          "Thread completion did not signal its handle or abandon its mutex once");
    check(guest.call(runtime, "ReleaseMutex", {mutex}) == TRUE && guest.call(runtime, "ReleaseMutex", {mutex}) == TRUE &&
          guest.call(runtime, "CloseHandle", {worker_handle}) == TRUE &&
          !runtime.is_guest_thread_handle(*worker, worker_handle), "Cooperative thread handle cleanup failed");
    const auto duplicate = runtime.poll_cooperative_wait(std::array{event, event}, false);
    check(duplicate.supported && duplicate.result == WAIT_FAILED && duplicate.error == ERROR_INVALID_PARAMETER &&
          runtime.poll_cooperative_wait(std::array{event}, false).result == WAIT_OBJECT_0,
          "Invalid cooperative waits consumed an unrelated event signal");
    check(guest.call(runtime, "CloseHandle", {event}) == TRUE, "Could not close the cooperative event");
    const auto closed = runtime.poll_cooperative_wait(std::array{event}, false);
    check(closed.supported && closed.result == WAIT_FAILED && closed.error == ERROR_INVALID_HANDLE,
          "Cooperative wait accepted a closed handle");
    check(guest.call(runtime, "CloseHandle", {mutex}) == TRUE && guest.call(runtime, "CloseHandle", {semaphore}) == TRUE,
          "Could not close remaining cooperative wait handles");
    std::puts("PASS: cooperative wait polls consume event and semaphore signals once and track guest mutex owners");
}

void interlocked_decrement_calls(Win32Thunks& runtime) {
    constexpr std::string_view api = "InterlockedDecrement";
    constexpr auto target = Guest::data;
    constexpr auto guard = 0x13579bdfu;
    constexpr auto last_error = ERROR_BUSY;
    Guest guest;
    guest.put(target - 4, guard);
    guest.put(target + 4, guard);
    for (const auto initial : {1u, 0u, 0x80000000u, 0x80000001u, 0xffffffffu}) {
        volatile LONG native = std::bit_cast<LONG>(initial);
        SetLastError(last_error);
        const auto expected = std::bit_cast<std::uint32_t>(::InterlockedDecrement(&native));
        check(expected == initial - 1u && GetLastError() == last_error,
              "Native InterlockedDecrement did not preserve its DWORD bit pattern or LastError");
        guest.put(target, initial);
        guest.cpu.last_error = last_error;
        check(guest.call(runtime, api, {target}) == expected && guest.get(target) == expected &&
              guest.cpu.last_error == last_error && guest.get(target - 4) == guard && guest.get(target + 4) == guard,
              "Guest InterlockedDecrement changed the result, LastError, or adjacent DWORDs");
    }

    const auto imports = Win32Thunks::imports();
    const auto entry = std::ranges::find(imports, pirates::Pe32ImportSymbol{api}, &pirates::Pe32ImportThunk::symbol);
    check(entry != imports.end() && entry != imports.begin() && entry->module == "kernel32.dll" &&
          (entry - 1)->symbol == pirates::Pe32ImportSymbol{std::string_view{"SetCursor"}} &&
          entry->guest_address == (entry - 1)->guest_address + 16,
          "InterlockedDecrement did not append after the existing import addresses");
    const auto invoke = [&](const X86Memory& memory, std::uint32_t address) {
        constexpr auto return_pc = 0x401168u;
        const std::array frame{return_pc, address};
        std::memcpy(memory.write(Guest::stack, sizeof(frame)).data(), frame.data(), sizeof(frame));
        X86ThreadState cpu{0, Guest::stack, entry->guest_address, last_error};
        check(runtime.invoke(cpu, memory) && cpu.eip == return_pc && cpu.esp == Guest::stack + sizeof(frame),
              "InterlockedDecrement did not return with x86 stdcall stack cleanup");
        return cpu;
    };

    constexpr auto short_region = 0x200000u;
    constexpr auto mismatched_alignment = 0x300000u;
    alignas(LONG) std::array<std::byte, 8> rejected_bytes{};
    const std::array regions{guest.regions[0], guest.regions[1],
        X86MemoryRegion{short_region, std::span(rejected_bytes).first(3)},
        X86MemoryRegion{mismatched_alignment, std::span(rejected_bytes).subspan(1, 4)}};
    const X86Memory checked_memory(regions);
    guest.put(target, guard);
    guest.ro.fill(std::byte{0x42});
    for (const auto invalid : {0u, Guest::read_only, target + 1, short_region, mismatched_alignment}) {
        const auto cpu = invoke(checked_memory, invalid);
        check(cpu.eax == 0 && cpu.last_error == ERROR_NOACCESS,
              "InterlockedDecrement accepted an inaccessible, short or unaligned guest DWORD");
    }
    check(guest.get(target) == guard && guest.get(target - 4) == guard && guest.get(target + 4) == guard &&
          guest.get(Guest::read_only) == 0x42424242u &&
          std::ranges::all_of(rejected_bytes, [](std::byte value) { return value == std::byte{}; }),
          "An invalid InterlockedDecrement changed guest memory");

    constexpr std::size_t worker_count = 4;
    constexpr std::size_t operations = 1024;
    constexpr auto total = static_cast<std::uint32_t>(worker_count * operations);
    constexpr auto shared_address = 0x200000u;
    alignas(LONG) std::array<std::byte, sizeof(LONG)> counter{};
    std::memcpy(counter.data(), &total, sizeof(total));
    std::array<std::future<std::array<std::uint32_t, operations>>, worker_count> workers;
    std::promise<void> start;
    const auto gate = start.get_future().share();
    for (auto& worker : workers) {
        worker = std::async(std::launch::async, [&, gate] {
            std::array<std::byte, 8> stack{};
            const std::array ranges{X86MemoryRegion{Guest::stack, stack}, X86MemoryRegion{shared_address, counter}};
            const X86Memory memory(ranges);
            std::array<std::uint32_t, operations> results{};
            gate.wait();
            for (auto& result : results) {
                const auto cpu = invoke(memory, shared_address);
                check(cpu.last_error == last_error, "Concurrent InterlockedDecrement changed LastError");
                result = cpu.eax;
            }
            return results;
        });
    }
    start.set_value();
    std::array<std::uint32_t, total> observed{};
    auto output = observed.begin();
    for (auto& worker : workers) {
        output = std::ranges::copy(worker.get(), output).out;
    }
    std::ranges::sort(observed);
    for (std::uint32_t value = 0; value < total; ++value) {
        check(observed[value] == value, "Concurrent InterlockedDecrement duplicated or skipped a result");
    }
    std::uint32_t final{};
    std::memcpy(&final, counter.data(), sizeof(final));
    check(final == 0, "Concurrent InterlockedDecrement did not retire every operation");
    std::puts("PASS: Win32 InterlockedDecrement wrap, exact bounds and 4096 atomic decrements");
}

void user_language_calls(Win32Thunks& runtime) {
    constexpr std::string_view api = "GetUserDefaultLangID";
    constexpr auto guard = 0x7e53a1b9u;
    constexpr auto last_error = ERROR_BUSY;
    const auto imports = Win32Thunks::imports();
    const auto entry = std::ranges::find(imports, pirates::Pe32ImportSymbol{api}, &pirates::Pe32ImportThunk::symbol);
    check(entry != imports.end() && entry != imports.begin() && entry->module == "kernel32.dll" &&
          (entry - 1)->symbol == pirates::Pe32ImportSymbol{std::string_view{"InterlockedDecrement"}} &&
          entry->guest_address == (entry - 1)->guest_address + 16, "User language import changed existing thunk addresses");

    Guest guest;
    guest.put(Guest::stack - 4, guard);
    guest.put(Guest::stack + 4, guard);
    guest.put(Guest::data, guard);
    guest.cpu.eax = 0xffff0000u;
    guest.cpu.last_error = last_error;
    const auto native = static_cast<std::uint32_t>(::GetUserDefaultLangID());
    check(guest.call(runtime, api, {}) == native && guest.cpu.last_error == last_error &&
          guest.get(Guest::stack - 4) == guard && guest.get(Guest::stack + 4) == guard && guest.get(Guest::data) == guard,
          "GetUserDefaultLangID did not return the native LANGID as an unsigned EAX or preserve guest state");
    std::printf("PASS: native user default LANGID 0x%04x with guest LastError and stack preserved\n", native);
}

void com_lifetime_calls(Win32Thunks& runtime, const std::filesystem::path& root) {
    constexpr auto invalid_argument = static_cast<std::uint32_t>(E_INVALIDARG);
    constexpr auto last_error = ERROR_BUSY;
    const auto imports = Win32Thunks::imports();
    const auto entry = std::ranges::find(imports, pirates::Pe32ImportSymbol{std::string_view{"CoInitialize"}},
                                          &pirates::Pe32ImportThunk::symbol);
    check(entry != imports.begin() && imports.end() - entry >= 2 && entry->module == "ole32.dll" &&
          (entry - 1)->symbol == pirates::Pe32ImportSymbol{std::string_view{"GetLocalTime"}} &&
          entry->guest_address == (entry - 1)->guest_address + 16 && entry[1].module == "ole32.dll" &&
          entry[1].symbol == pirates::Pe32ImportSymbol{std::string_view{"CoUninitialize"}} &&
          entry[1].guest_address == entry->guest_address + 16, "Guest COM imports changed the existing thunk range");

    Guest guest;
    constexpr auto canary = 0x12345678u;
    guest.put(Guest::data, canary);
    guest.cpu.last_error = last_error;
    const auto initialize = [&](std::uint32_t reserved) { return guest.call(runtime, "CoInitialize", {reserved}); };
    const auto uninitialize = [&] { return guest.call(runtime, "CoUninitialize", {}); };
    check(uninitialize() == 0 && initialize(Guest::data) == invalid_argument && initialize(0x70000000) == invalid_argument &&
          guest.cpu.last_error == last_error && guest.get(Guest::data) == canary && initialize(0) == S_OK,
          "An empty uninitialize or reserved-pointer error changed guest COM state or touched the pointer");
    check(initialize(0) == S_FALSE && initialize(Guest::data) == invalid_argument && guest.cpu.last_error == last_error &&
          uninitialize() == 0 && initialize(0) == S_FALSE,
          "Repeated initialization or invalid reserved argument changed the outstanding COM count");

    Win32Thunks other(root);
    check(guest.call(other, "CoInitialize", {0}) == S_OK && guest.call(other, "CoUninitialize", {}) == 0,
          "Guest COM initialization leaked across runtime instances");
    check(uninitialize() == 0 && uninitialize() == 0 && uninitialize() == 0 && initialize(0) == S_OK &&
          uninitialize() == 0 && guest.cpu.last_error == last_error,
          "Balanced guest COM shutdown or an unbalanced call did not preserve state and LastError");
    std::puts("PASS: guest COM first and repeated initialization, reserved rejection, balanced and empty teardown");
}

void critical_calls(Win32Thunks& runtime) {
    constexpr auto address = Guest::data;
    Guest guest;
    guest.put(address + 24, 0x9abc0123);
    guest.call(runtime, "InitializeCriticalSection", {address});
    check(guest.get(address) == 0 && guest.get(address + 4) == 0xffffffffu && guest.get(address + 20) == 0 &&
          guest.get(address + 24) == 0x9abc0123, "Critical-section storage was not an x86 24-byte layout");
    guest.call(runtime, "EnterCriticalSection", {address});
    guest.call(runtime, "EnterCriticalSection", {address});

    std::promise<void> started;
    auto ready = started.get_future();
    auto worker = std::async(std::launch::async, [&] {
        Guest other;
        started.set_value();
        other.call(runtime, "EnterCriticalSection", {address});
        other.call(runtime, "LeaveCriticalSection", {address});
        return other.cpu.last_error;
    });
    ready.get();
    const auto first_wait = worker.wait_for(20ms);
    guest.call(runtime, "LeaveCriticalSection", {address});
    const auto second_wait = worker.wait_for(20ms);
    guest.call(runtime, "LeaveCriticalSection", {address});
    const auto worker_error = worker.get();
    check(first_wait == std::future_status::timeout && second_wait == std::future_status::timeout &&
          worker_error == ERROR_SUCCESS, "Critical section released a waiter before its final recursive leave");
    guest.call(runtime, "DeleteCriticalSection", {address});
    check(guest.get(address + 4) == 0 && guest.get(address + 24) == 0x9abc0123,
          "Critical-section cleanup wrote outside the guest structure");
    guest.call(runtime, "EnterCriticalSection", {address});
    check(guest.cpu.last_error == ERROR_INVALID_PARAMETER, "Deleted critical section accepted an enter");
}

void window_calls(Win32Thunks& runtime, const std::optional<X86WindowMessage>& dispatched) {
    Guest guest;
    guest.string(Guest::data, "SyntheticClass");
    guest.string(Guest::data + 32, "Synthetic title");
    // Use a deliberately unaligned MSG pointer and a sentinel immediately after the 28-byte x86 layout.
    constexpr auto msg = Guest::data + 0x81;
    guest.put(msg + 28, 0xfeedbeef);
    const auto window = guest.call(runtime, "CreateWindowExA",
                                   {0, Guest::data, Guest::data + 32, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    check(window != 0, "Synthetic window creation failed");
    constexpr auto custom_message = WM_APP + 3u;
    check(guest.call(runtime, "PostMessageA", {window, custom_message, 0x81230001, 0xfffffffeu}) == TRUE,
          "Message post failed");
    check(guest.call(runtime, "PeekMessageA", {msg, window, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE}) == FALSE,
          "PeekMessage ignored the filter range");
    check(guest.call(runtime, "PeekMessageA", {msg, window, 0, 0, PM_NOREMOVE}) == TRUE &&
          guest.get(msg) == window && guest.get(msg + 4) == custom_message &&
          guest.get(msg + 8) == 0x81230001 && guest.get(msg + 12) == 0xfffffffeu && guest.get(msg + 28) == 0xfeedbeef,
          "PeekMessage did not marshal the 28-byte x86 MSG");
    check(guest.call(runtime, "PeekMessageA", {Guest::read_only, window, 0, 0, PM_REMOVE}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS, "PeekMessage accepted a read-only output");
    check(guest.call(runtime, "PeekMessageA", {msg, window, 0, 0, PM_REMOVE}) == TRUE,
          "PM_NOREMOVE or failed PeekMessage consumed the message");
    guest.put(msg + 20, 0xfffffffau);
    guest.put(msg + 24, 0x0000ffffu);
    check(guest.call(runtime, "DispatchMessageA", {msg}) == 0xffffffd6u && dispatched &&
          dispatched->window == window && dispatched->message == custom_message && dispatched->wparam == 0x81230001 &&
          dispatched->lparam == -2 && dispatched->x == -6 && dispatched->y == 65535 &&
          dispatched->time == guest.get(msg + 16), "DispatchMessage did not deserialize guest fields or return LRESULT");
    check(guest.call(runtime, "PeekMessageA", {msg, window, 0, 0, PM_REMOVE}) == FALSE,
          "PM_REMOVE failed to consume the message");
    constexpr pirates::HostWindowMessage host_event{WM_MOUSEMOVE, MK_LBUTTON, -2, 12345, -840, 217};
    bool posted = false;
    bool accepted_invalid_window = true;
    bool read_from_host_thread = true;
    std::jthread producer([&] {
        accepted_invalid_window = runtime.post_host_window_message(0, host_event);
        posted = runtime.post_host_window_message(window, host_event);
        Guest unrelated_thread;
        read_from_host_thread = unrelated_thread.call(runtime, "PeekMessageA", {msg, 0, 0, 0, PM_REMOVE}) != FALSE;
    });
    producer.join();
    check(posted && !accepted_invalid_window && !read_from_host_thread, "Host event did not target guest owner");
    check(guest.call(runtime, "PeekMessageA", {msg, window, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE}) == TRUE &&
          guest.get(msg) == window && guest.get(msg + 4) == WM_MOUSEMOVE && guest.get(msg + 8) == MK_LBUTTON &&
          guest.get(msg + 12) == 0xfffffffeu && guest.get(msg + 16) == 12345 &&
          guest.get(msg + 20) == static_cast<std::uint32_t>(-840) && guest.get(msg + 24) == 217,
          "Host event did not preserve signed payload, time and screen coordinates");
    check(guest.call(runtime, "DispatchMessageA", {msg}) == 0xffffffd6u && dispatched &&
          dispatched->message == WM_MOUSEMOVE && dispatched->x == -840 && dispatched->y == 217,
          "Host event did not travel through the guest message pump");
    check(guest.call(runtime, "PostMessageA", {0, WM_QUIT, 12, 0}) == TRUE &&
          guest.call(runtime, "PeekMessageA", {msg, 0xffffffffu, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE}) == TRUE &&
          guest.get(msg) == 0 && guest.get(msg + 4) == WM_QUIT &&
          guest.call(runtime, "DispatchMessageA", {msg}) == 0, "Thread WM_QUIT handling mismatch");
}


void session_notification_calls(const std::filesystem::path& root) {
    Win32Thunks runtime(root);
    Guest guest;
    constexpr auto reg = "WTSRegisterSessionNotification";
    constexpr auto unreg = "WTSUnRegisterSessionNotification";
    constexpr auto msg = Guest::data + 1;
    constexpr pirates::HostWindowMessage local{WM_WTSSESSION_CHANGE, 7, 1, 20, 30, 40};
    constexpr pirates::HostWindowMessage other{WM_WTSSESSION_CHANGE, 7, 2, 20, 30, 40};
    const auto window = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0});
    check(window != 0 && !runtime.post_host_window_message(window, local), "Unregistered window accepted a session event");
    check(guest.call(runtime, reg, {0, 0}) == FALSE && guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          guest.call(runtime, reg, {window, 2}) == FALSE && guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          guest.call(runtime, unreg, {window}) == FALSE && guest.cpu.last_error == ERROR_FILE_NOT_FOUND,
          "Session registration accepted invalid input");
    check(guest.call(runtime, reg, {window, 0}) == TRUE && guest.cpu.last_error == ERROR_SUCCESS &&
          guest.call(runtime, reg, {window, 1}) == TRUE && guest.cpu.last_error == ERROR_SUCCESS &&
          !runtime.post_host_window_message(window, other), "Repeated registration changed the original session scope");
    check(runtime.post_host_window_message(window, local) &&
          guest.call(runtime, "PeekMessageA", {msg, window, WM_WTSSESSION_CHANGE, WM_WTSSESSION_CHANGE, PM_REMOVE}) == TRUE &&
          guest.get(msg) == window && guest.get(msg + 4) == WM_WTSSESSION_CHANGE && guest.get(msg + 8) == 7 &&
          guest.get(msg + 12) == 1 && guest.get(msg + 16) == 20, "Registered session event was not marshalled");
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call(runtime, unreg, {window}) == TRUE && guest.cpu.last_error == ERROR_BUSY &&
          runtime.post_host_window_message(window, local) &&
          guest.call(runtime, unreg, {window}) == TRUE && guest.cpu.last_error == ERROR_BUSY &&
          !runtime.post_host_window_message(window, local) &&
          guest.call(runtime, unreg, {window}) == FALSE && guest.cpu.last_error == ERROR_FILE_NOT_FOUND,
          "Session notification registrations were not balanced");
    check(guest.call(runtime, reg, {window, 1}) == TRUE && runtime.post_host_window_message(window, other) &&
          guest.call(runtime, "DestroyWindow", {window}) == TRUE &&
          !runtime.post_host_window_message(window, local) &&
          guest.call(runtime, unreg, {window}) == FALSE && guest.cpu.last_error == ERROR_INVALID_PARAMETER,
          "Destroyed window retained a session registration");
}

void quit_message(const std::filesystem::path& root) {
    const auto clock = std::make_shared<pirates::ManualWin32Clock>(7ms);
    Win32Thunks runtime(root, {}, {}, {.clock = clock});
    Guest guest;
    const auto window = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 100, 100, 0, 0, 0, 0});
    constexpr auto msg = Guest::data + 0x81;
    check(window != 0, "Quit fixture window creation failed");
    guest.call(runtime, "PostQuitMessage", {3});
    check(guest.call(runtime, "PostMessageA", {window, WM_APP + 1u, 11, 0}) == TRUE,
          "Normal posting failed while quit was pending");
    guest.call(runtime, "PostQuitMessage", {7});

    bool leaked = true;
    std::jthread other([&] {
        Guest unrelated;
        leaked = unrelated.call(runtime, "PeekMessageA", {msg, 0, 0, 0, PM_REMOVE}) != FALSE;
    });
    other.join();
    check(!leaked && guest.call(runtime, "PeekMessageA", {msg, window, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE}) == FALSE,
          "Quit leaked to another thread or took priority over an unmatched posted message");
    check(guest.call(runtime, "PeekMessageA", {msg, 0, 0, 0, PM_REMOVE}) == TRUE &&
          guest.get(msg) == window && guest.get(msg + 4) == WM_APP + 1u && guest.get(msg + 8) == 11,
          "PostQuitMessage displaced a posted window message");
    guest.call(runtime, "Sleep", {5});
    check(guest.call(runtime, "PeekMessageA", {msg, window, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE}) == TRUE &&
          guest.get(msg) == 0 && guest.get(msg + 4) == WM_QUIT && guest.get(msg + 8) == 7 &&
          guest.get(msg + 12) == 0 && guest.get(msg + 16) == 12,
          "Pending quit did not bypass the window and range filters with the latest exit code");
    guest.call(runtime, "Sleep", {5});
    check(guest.call(runtime, "PeekMessageA", {msg, 0xffffffffu, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE}) == TRUE &&
          guest.get(msg + 4) == WM_QUIT && guest.get(msg + 8) == 7 && guest.get(msg + 16) == 17 &&
          guest.call(runtime, "PeekMessageA", {msg, 0, 0, 0, PM_REMOVE}) == FALSE,
          "Quit peek removed the message early or returned it more than once");
    std::puts("PASS: thread-isolated, low-priority PostQuitMessage");
}


void blocking_message(const std::filesystem::path& root) {
    Win32Thunks runtime(root);
    Guest sender;
    constexpr auto msg = Guest::data + 0x81;
    check(sender.call(runtime, "GetMessageA", {msg, 0x12345678u, 0, 0}) == 0xffffffffu &&
          sender.cpu.last_error == ERROR_INVALID_WINDOW_HANDLE, "GetMessage did not report an invalid HWND");
    check(sender.call(runtime, "GetMessageA", {Guest::read_only, 0, 0, 0}) == 0xffffffffu &&
          sender.cpu.last_error == ERROR_NOACCESS, "GetMessage accepted read-only output");

    std::promise<std::uint32_t> receiver_window;
    auto token = receiver_window.get_future();
    auto receiver = std::async(std::launch::async, [&] {
        Guest guest;
        const auto window = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 100, 100, 0, 0, 0, 0});
        receiver_window.set_value(window);
        check(guest.call(runtime, "GetMessageA", {msg, window, WM_KEYFIRST, WM_KEYLAST}) == TRUE &&
              guest.get(msg) == window && guest.get(msg + 4) == WM_KEYDOWN && guest.get(msg + 8) == 'T',
              "GetMessage woke with an incorrect filtered input event");
        check(guest.call(runtime, "PeekMessageA", {msg, window, 0, 0, PM_REMOVE}) == TRUE &&
              guest.get(msg + 4) == WM_APP + 5u, "GetMessage consumed an unmatched message");
        guest.call(runtime, "PostQuitMessage", {42});
        check(guest.call(runtime, "GetMessageA", {msg, window, WM_KEYFIRST, WM_KEYLAST}) == FALSE &&
              guest.get(msg) == 0 && guest.get(msg + 4) == WM_QUIT && guest.get(msg + 8) == 42,
              "GetMessage did not serialize WM_QUIT with a zero return");
    });
    const auto window = token.get();
    const auto posted = sender.call(runtime, "PostMessageA", {window, WM_APP + 5u, 11, 0});
    const bool still_waiting = receiver.wait_for(25ms) == std::future_status::timeout;
    const auto delivered = runtime.post_host_window_message(window, {WM_KEYDOWN, 'T', 1, 0, 0, 0});
    receiver.get();
    check(posted == TRUE && delivered && still_waiting, "GetMessage did not wait for a matching event");
    std::puts("PASS: blocking GetMessage filter, host wake, quit return and error result");
}


void destroy_windows(const std::filesystem::path& root) {
    Guest guest, callback_guest;
    Win32Thunks* thunks{};
    std::uint32_t parent{}, child{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> order;
    constexpr auto fields = Guest::data + 1;
    Win32Thunks runtime(root, [&](const X86WindowMessage& event) {
        order.emplace_back(event.window, event.message);
        check(!thunks->owns_live_top_level_window(event.window),
              "A window pending destruction remained eligible for presentation");
        check(callback_guest.call(*thunks, "GetClientRect", {event.window, fields}) == TRUE,
              "The window handle expired before its destruction handler returned");
        if (event.window == parent && event.message == WM_DESTROY) {
            check(callback_guest.call(*thunks, "GetClientRect", {child, fields}) == TRUE,
                  "The child expired before its parent's WM_DESTROY");
            check(callback_guest.call(*thunks, "DestroyWindow", {child}) == FALSE,
                  "Reentrant destruction duplicated a pending child callback");
        }
        if (event.window == parent && event.message == WM_NCDESTROY) {
            check(callback_guest.call(*thunks, "GetClientRect", {child, fields}) == FALSE,
                  "The child survived its parent's WM_NCDESTROY");
        }
        return 0;
    });
    thunks = &runtime;
    const auto create = [&](std::uint32_t owner) {
        return guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 64, 64, owner, 0, 0, 0});
    };
    runtime.post_primary_host_window_message({WM_SIZE, SIZE_RESTORED, 0x00c8012c, 1, 0, 0});
    parent = create(0);
    child = create(parent);
    const auto grandchild = create(child);
    const auto other = create(0);
    check(parent && child && grandchild && other, "DestroyWindow fixture creation failed");
    const Win32Thunks foreign(root);
    check(runtime.owns_live_top_level_window(parent) && runtime.owns_live_top_level_window(other) &&
          !runtime.owns_live_top_level_window(child) && !runtime.owns_live_top_level_window(grandchild) &&
          !runtime.owns_live_top_level_window(0) && !runtime.owns_live_top_level_window(0xffffffffu) &&
          !foreign.owns_live_top_level_window(parent), "Guest top-level window ownership check accepted the wrong token");

    std::uint32_t result = TRUE, error = 0;
    bool live_on_nonowner{};
    std::jthread nonowner([&] {
        Guest unrelated;
        live_on_nonowner = runtime.owns_live_top_level_window(parent);
        result = unrelated.call(runtime, "DestroyWindow", {parent});
        error = unrelated.cpu.last_error;
    });
    nonowner.join();
    check(live_on_nonowner && result == FALSE && error == ERROR_ACCESS_DENIED && order.empty(),
          "Cross-thread membership and destruction permissions disagreed");

    check(guest.call(runtime, "GetClipCursor", {fields}) == TRUE, "Guest desktop bounds were unavailable");
    const auto desktop_left = guest.get(fields);
    const auto desktop_right = guest.get(fields + 8);
    guest.put(fields, 0xffffff9cu);
    guest.put(fields + 4, 0);
    guest.put(fields + 8, 0);
    guest.put(fields + 12, 10);
    check(runtime.post_host_window_message(parent, {WM_SETFOCUS, 0, 0, 2, 0, 0}) &&
          guest.call(runtime, "ClipCursor", {fields}) == TRUE &&
          guest.call(runtime, "PostMessageA", {grandchild, WM_APP, 0, 0}) == TRUE &&
          guest.call(runtime, "PostMessageA", {other, WM_APP + 1u, 0, 0}) == TRUE,
          "Could not prepare window queue and cursor state");
    check(guest.call(runtime, "DestroyWindow", {parent}) == TRUE, "Owning thread could not destroy its window tree");
    check(!runtime.owns_live_top_level_window(parent) && runtime.owns_live_top_level_window(other),
          "Destruction left a stale presentation token or invalidated an unrelated top-level window");
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> expected{
        {parent, WM_DESTROY}, {child, WM_DESTROY}, {grandchild, WM_DESTROY},
        {grandchild, WM_NCDESTROY}, {child, WM_NCDESTROY}, {parent, WM_NCDESTROY}};
    check(order == expected, "Destruction notifications were duplicated or out of order");
    check(guest.call(runtime, "GetClientRect", {grandchild, fields}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_WINDOW_HANDLE &&
          guest.call(runtime, "PostMessageA", {parent, WM_APP, 0, 0}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_WINDOW_HANDLE, "Destroyed windows accepted guest calls");
    check(guest.call(runtime, "GetClipCursor", {fields}) == TRUE && guest.get(fields) == desktop_left &&
          guest.get(fields + 8) == desktop_right, "Destroying the primary window left its cursor clipped");
    constexpr auto message = Guest::data + 0x81;
    check(guest.call(runtime, "PeekMessageA", {message, 0, 0, 0, PM_REMOVE}) == TRUE &&
          guest.get(message) == other && guest.get(message + 4) == WM_APP + 1u &&
          guest.call(runtime, "PeekMessageA", {message, 0, 0, 0, PM_REMOVE}) == FALSE,
          "DestroyWindow removed unrelated messages or left stale events in the queue");
    const auto replacement = create(0);
    check(replacement && guest.call(runtime, "GetClientRect", {replacement, fields}) == TRUE &&
          guest.get(fields + 8) == 300 && guest.get(fields + 12) == 200 &&
          guest.call(runtime, "PeekMessageA", {message, replacement, WM_SIZE, WM_SIZE, PM_REMOVE}) == TRUE,
          "New primary window did not acquire the presenter's cached geometry");
    std::puts("PASS: owner-checked destruction, child notifications, queue cleanup and primary rebinding");
}


void primary_host_close(const std::filesystem::path& root) {
    Win32Thunks runtime(root);
    runtime.post_primary_host_window_message({WM_SIZE, SIZE_RESTORED, 0x02580320, 1, 0, 0});
    runtime.post_primary_host_window_message({WM_SETFOCUS, 0, 0, 2, 0, 0});
    runtime.post_primary_host_window_message({WM_KEYDOWN, 'A', 1, 3, 0, 0});
    runtime.post_primary_host_window_message({WM_SIZE, SIZE_RESTORED, 0x00c8012c, 4, 0, 0});
    runtime.post_primary_host_window_message({WM_ACTIVATEAPP, TRUE, 0, 5, 0, 0});
    runtime.post_primary_host_window_message({WM_KILLFOCUS, 0, 0, 6, 0, 0});
    runtime.post_primary_host_window_message({WM_ACTIVATEAPP, FALSE, 0, 7, 0, 0});
    runtime.post_primary_host_window_message({WM_CLOSE, 0, 0, 8, 0, 0});
    Guest guest;
    const auto window = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0});
    constexpr auto msg = Guest::data + 0x81;
    check(window && guest.call(runtime, "GetMessageA", {msg, window, 0, 0}) == TRUE &&
          guest.get(msg) == window && guest.get(msg + 4) == WM_SIZE && guest.get(msg + 12) == 0x00c8012c &&
          guest.get(msg + 16) == 4, "Primary window did not receive the latest startup geometry");
    check(guest.call(runtime, "GetMessageA", {msg, window, 0, 0}) == TRUE &&
          guest.get(msg + 4) == WM_KILLFOCUS && guest.get(msg + 16) == 6 &&
          guest.call(runtime, "GetMessageA", {msg, window, 0, 0}) == TRUE &&
          guest.get(msg + 4) == WM_ACTIVATEAPP && guest.get(msg + 8) == FALSE && guest.get(msg + 16) == 7,
          "Primary window did not receive only the latest focus and activation state");
    check(guest.call(runtime, "GetMessageA", {msg, window, 0, 0}) == TRUE &&
          guest.get(msg) == window && guest.get(msg + 4) == WM_CLOSE,
          "Host close did not follow startup geometry");
    check(guest.call(runtime, "GetMessageA", {msg, window, 0, 0}) == FALSE &&
          guest.get(msg + 4) == WM_QUIT && guest.get(msg + 8) == 0,
          "Host close did not quit the owning guest message loop");
    std::puts("PASS: primary guest binding preserves startup geometry and host close order");
}


void stock_cursor_calls(Win32Thunks& runtime) {
    Guest guest;
    constexpr std::uint32_t arrow_id = 32512;
    constexpr std::uint32_t wait_id = 32514;
    constexpr std::uint32_t hand_id = 32649;
    const auto load = [&](std::uint32_t ordinal) { return guest.call(runtime, "LoadCursorA", {0, ordinal}); };
    guest.cpu.last_error = ERROR_BUSY;
    const auto arrow = load(arrow_id);
    const auto wait = load(wait_id);
    const auto hand = load(hand_id);
    check(arrow == 0xf2c00000u + arrow_id && wait == 0xf2c00000u + wait_id && hand == 0xf2c00000u + hand_id &&
          load(arrow_id) == arrow && guest.cpu.last_error == ERROR_BUSY,
          "Stock cursors returned aliased or unstable tokens or changed guest LastError");
    check(guest.call(runtime, "CloseHandle", {arrow}) == FALSE && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "A stock cursor was accepted as an ordinary handle");
    check(load(32647) == 0 && guest.cpu.last_error == ERROR_RESOURCE_NAME_NOT_FOUND &&
          load(0) == 0 && guest.cpu.last_error == ERROR_RESOURCE_NAME_NOT_FOUND,
          "Unknown stock cursor IDs returned a token or the wrong error");
    for (const auto ordinal : {32640u, 32641u}) {
        SetLastError(ERROR_BUSY);
        const bool native_succeeded = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(ordinal)) != nullptr;
        const auto native_error = GetLastError();
        guest.cpu.last_error = ERROR_BUSY;
        const bool guest_succeeded = load(ordinal) != 0;
        check(guest_succeeded == native_succeeded && guest.cpu.last_error == native_error,
              "Obsolete stock cursor behavior differs from Windows");
    }
    guest.string(Guest::data, "IDC_ARROW");
    check(load(Guest::data) == 0 && guest.cpu.last_error == ERROR_NOT_SUPPORTED &&
          guest.call(runtime, "LoadCursorA", {0x00400000, arrow_id}) == 0 &&
          guest.cpu.last_error == ERROR_NOT_SUPPORTED, "A named or application cursor unexpectedly returned a stock token");
}

void file_cursor_calls(const std::filesystem::path& root) {
    constexpr auto initial_error = ERROR_BUSY;
    constexpr auto token_base = 0xf2f00000u;
    constexpr auto side = 16;
    constexpr auto image_offset = 22;
    constexpr auto dib_header = 40;
    constexpr auto pixel_bytes = side * side * 4;
    constexpr auto mask_bytes = side * 4;
    constexpr auto image_bytes = dib_header + pixel_bytes + mask_bytes;
    std::array<std::byte, image_offset + image_bytes> bytes{};
    const auto put16 = [&](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xffu);
        bytes[offset + 1] = static_cast<std::byte>(value >> 8);
    };
    const auto put32 = [&](std::size_t offset, std::uint32_t value) {
        put16(offset, static_cast<std::uint16_t>(value));
        put16(offset + 2, static_cast<std::uint16_t>(value >> 16));
    };
    put16(2, 2); // CUR file, one image with an authored diamond and hotspot.
    put16(4, 1);
    bytes[6] = bytes[7] = std::byte{side};
    put16(10, 6);
    put16(12, 8);
    put32(14, image_bytes);
    put32(18, image_offset);
    put32(image_offset, dib_header);
    put32(image_offset + 4, side);
    put32(image_offset + 8, side * 2);
    put16(image_offset + 12, 1);
    put16(image_offset + 14, 32);
    put32(image_offset + 20, pixel_bytes + mask_bytes);
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            if (std::abs(x - 6) + std::abs(y - 8) < 5) {
                const auto offset = image_offset + dib_header + static_cast<std::size_t>(y * side + x) * 4;
                put32(offset, 0xffd09122u);
            }
        }
    }
    const auto cursor_file = root / L"MiXeD" / L"Authored.CUR";
    const auto malformed = root / L"MiXeD" / L"Malformed.CUR";
    {
        std::ofstream fixture(cursor_file, std::ios::binary);
        fixture.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        check(fixture.good(), "Could not write the authored cursor fixture");
        std::ofstream bad(malformed, std::ios::binary);
        bad << "not a cursor";
        check(bad.good(), "Could not write the malformed cursor fixture");
    }
    SetLastError(initial_error);
    const auto native = ::LoadCursorFromFileW(cursor_file.c_str());
    const auto native_error = GetLastError();
    check(native && ::DestroyCursor(native), "Windows did not accept or destroy the authored fixture cursor");
    SetLastError(initial_error);
    const auto bad_native = ::LoadCursorFromFileW(malformed.c_str());
    const auto malformed_error = GetLastError();
    check(!bad_native, "Windows unexpectedly accepted the malformed cursor fixture");

    Win32Thunks runtime(root, {}, {}, {.headless_diagnostics = true});
    Guest guest;
    const auto imports = Win32Thunks::imports();
    const auto mappings = Win32Thunks::file_mapping_imports();
    const auto cursor = std::ranges::find(imports, pirates::Pe32ImportSymbol{std::string_view{"LoadCursorFromFileA"}},
                                          &pirates::Pe32ImportThunk::symbol);
    check(mappings.size() == 3 && cursor != imports.begin() && imports.end() - cursor >= 3,
          "Cursor imports changed the size of the mapping range");
    const auto thunk_stride = mappings[1].guest_address - mappings[0].guest_address;
    check(mappings[0].symbol == pirates::Pe32ImportSymbol{std::string_view{"CreateFileMappingA"}} &&
          mappings[1].symbol == pirates::Pe32ImportSymbol{std::string_view{"MapViewOfFile"}} &&
          mappings[2].symbol == pirates::Pe32ImportSymbol{std::string_view{"UnmapViewOfFile"}} &&
          cursor[-1].symbol == pirates::Pe32ImportSymbol{std::string_view{"GetFileSize"}} &&
          cursor[1].symbol == pirates::Pe32ImportSymbol{std::string_view{"GetCursor"}} &&
          cursor[2].symbol == pirates::Pe32ImportSymbol{std::string_view{"SetCursor"}} &&
          cursor->guest_address == mappings[2].guest_address + thunk_stride &&
          cursor[1].guest_address == cursor->guest_address + thunk_stride &&
          cursor[2].guest_address == cursor->guest_address + 2 * thunk_stride,
          "The cursor import changed the fixed Win32 mapping range");
    const auto load = [&](std::string_view name) {
        guest.string(Guest::data, name);
        guest.cpu.last_error = initial_error;
        return guest.call(runtime, "LoadCursorFromFileA", {Guest::data});
    };
    const auto first = load("D:\\mixed/AUTHORED.cur");
    check(first == token_base && guest.cpu.last_error == native_error,
          "Rooted guest cursor load did not match the native result");
    guest.string(Guest::data, "mixed");
    check(guest.call(runtime, "SetCurrentDirectoryA", {Guest::data}) == TRUE, "Could not set the guest cursor directory");
    const auto second = load("authored.CUR");
    check(second == first + 1 && guest.cpu.last_error == native_error &&
          guest.call(runtime, "CloseHandle", {first}) == FALSE && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "File cursors did not receive distinct virtual tokens outside the kernel handle table");
    check(load("Malformed.CUR") == 0 && guest.cpu.last_error == malformed_error,
          "Malformed guest cursor did not match native LastError");
    check(load("Missing.CUR") == 0 && guest.cpu.last_error == ERROR_FILE_NOT_FOUND &&
          load("AbsentFolder\\missing.cur") == 0 && guest.cpu.last_error == ERROR_PATH_NOT_FOUND &&
          load("") == 0 && guest.cpu.last_error == ERROR_FILE_NOT_FOUND,
          "Missing cursor input did not report the expected ANSI error");
    check(load("..\\Authored.CUR") == 0 && guest.cpu.last_error == ERROR_INVALID_NAME &&
          load("\\\\server\\share\\Authored.CUR") == 0 && guest.cpu.last_error == ERROR_INVALID_NAME,
          "Guest file cursor escaped its data directory");
    DataDirectory outside;
    const auto outside_cursor = outside.path / L"MiXeD" / L"Authored.CUR";
    std::filesystem::copy_file(cursor_file, outside_cursor);
    const auto link = root / L"MiXeD" / L"CursorLink.CUR";
    make_directory_junction(link, outside_cursor.parent_path());
    check(load("CursorLink.CUR") == 0 && guest.cpu.last_error == ERROR_ACCESS_DENIED &&
          load("CursorLink.CUR\\Authored.CUR") == 0 && guest.cpu.last_error == ERROR_ACCESS_DENIED,
          "Guest cursor validation followed a junction outside the data root");
    guest.cpu.last_error = initial_error;
    check(guest.call(runtime, "LoadCursorFromFileA", {0}) == 0 && guest.cpu.last_error == initial_error &&
          guest.call(runtime, "LoadCursorFromFileA", {0x70000000u}) == 0 && guest.cpu.last_error == ERROR_NOACCESS,
          "Invalid ANSI cursor addresses were not handled safely");

    // Deny replacement while the native file parser reads the pinned cursor.
    const auto writer = CreateFileW(cursor_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(writer != INVALID_HANDLE_VALUE, "Could not pin an authored cursor writer");
    const auto shared = load("authored.CUR");
    const auto shared_error = guest.cpu.last_error;
    CloseHandle(writer);
    check(shared == 0 && shared_error == ERROR_SHARING_VIOLATION,
          "Cursor validation bypassed the read-only leaf pin");

    constexpr auto record = Guest::data + 0x100;
    guest.put(record, 48);
    guest.put(record + 28, first);
    guest.put(record + 40, 0x1235);
    check(guest.call(runtime, "RegisterClassExA", {record}) == 0x1235,
          "Guest class registration rejected a virtual file cursor");
    std::puts("PASS: sandboxed ANSI file cursors, native validation and virtual class identity");

    guest.cpu.last_error = initial_error;
    check(guest.call(runtime, "GetCursor", {}) == 0 && guest.cpu.last_error == initial_error,
          "Loading or registering a cursor changed the initial guest cursor selection");
    const auto arrow = guest.call(runtime, "LoadCursorA", {0, 32512});
    check(arrow && guest.call(runtime, "SetCursor", {arrow}) == 0 && guest.call(runtime, "GetCursor", {}) == arrow &&
          guest.call(runtime, "SetCursor", {first}) == arrow && guest.call(runtime, "GetCursor", {}) == first &&
          guest.call(runtime, "SetCursor", {first}) == first && guest.cpu.last_error == initial_error,
          "Virtual cursor selection did not accept issued handles and return the previous one");
    for (const auto invalid : {second + 1, 0xf2c00000u + 32649u, 0xf2b00000u, 0xffffffffu}) {
        check(guest.call(runtime, "SetCursor", {invalid}) == 0 && guest.cpu.last_error == ERROR_INVALID_CURSOR_HANDLE &&
              guest.call(runtime, "GetCursor", {}) == first,
              "An unissued or non-cursor handle changed the guest cursor selection");
    }
    guest.cpu.last_error = initial_error;
    check(guest.call(runtime, "SetCursor", {0}) == first && guest.call(runtime, "GetCursor", {}) == 0 &&
          guest.call(runtime, "SetCursor", {0}) == 0 && guest.cpu.last_error == initial_error,
          "Hiding the virtual cursor did not return its old selection or preserve LastError");
    std::puts("PASS: guest-only GetCursor and SetCursor identity, previous selection and hiding");
}

void stock_gdi_calls(Win32Thunks& runtime) {
    Guest guest;
    constexpr std::uint32_t token_base = 0xf2d00000u;
    const auto stock = [&](std::uint32_t index) { return guest.call(runtime, "GetStockObject", {index}); };
    guest.cpu.last_error = ERROR_BUSY;
    for (std::uint32_t index = WHITE_BRUSH; index <= DC_PEN; ++index) {
        if (index == 9) {
            check(stock(index) == 0 && guest.cpu.last_error == ERROR_BUSY, "The unused stock index did not fail");
        } else {
            check(stock(index) == token_base + index && guest.cpu.last_error == ERROR_BUSY,
                  "The stock object was not a stable guest token or changed LastError");
        }
    }
    check(stock(BLACK_BRUSH) == token_base + BLACK_BRUSH &&
          stock(HOLLOW_BRUSH) == stock(NULL_BRUSH) &&
          stock(0xffffffffu) == 0 && stock(0x10000u) == 0 && guest.cpu.last_error == ERROR_BUSY,
          "The stock object alias, repeated token, or invalid index was mishandled");
    check(guest.call(runtime, "CloseHandle", {token_base + BLACK_BRUSH}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_HANDLE, "A stock GDI object was accepted as an ordinary handle");
}

void adjust_window_rectangle_calls(Win32Thunks& runtime) {
    Guest guest;
    constexpr auto address = Guest::data + 1;
    constexpr auto canary = std::byte{0xa5};
    constexpr RECT initial{-40, -20, 600, 460};
    static_assert(sizeof(RECT) == 16);
    const auto storage = guest.memory.write(address - 1, sizeof(RECT) + 2);
    const auto verify = [&](std::uint32_t style, std::uint32_t menu, std::uint32_t extended_style) {
        RECT expected = initial;
        check(::AdjustWindowRectEx(&expected, style, menu != 0, extended_style) != FALSE,
              "Native window rectangle adjustment failed");
        std::ranges::fill(storage, canary);
        std::memcpy(storage.data() + 1, &initial, sizeof(initial));
        guest.cpu.last_error = ERROR_BUSY;
        check(guest.call(runtime, "AdjustWindowRectEx", {address, style, menu, extended_style}) == TRUE &&
              guest.cpu.last_error == ERROR_BUSY &&
              std::memcmp(storage.data() + 1, &expected, sizeof(expected)) == 0 &&
              storage.front() == canary && storage.back() == canary,
              "Guest rectangle geometry, bounds or LastError differed");
    };
    verify(WS_POPUP | WS_VISIBLE, 0, WS_EX_APPWINDOW);
    verify(WS_OVERLAPPEDWINDOW, 0, WS_EX_CLIENTEDGE);
    verify(WS_OVERLAPPEDWINDOW, 7, WS_EX_CLIENTEDGE);

    guest.ro.fill(canary);
    const auto short_address = Guest::last_byte - 14;
    const auto short_bytes = guest.memory.write(short_address, 15);
    std::ranges::fill(short_bytes, canary);
    for (auto invalid : {0u, Guest::read_only, short_address}) {
        check(guest.call(runtime, "AdjustWindowRectEx", {invalid, WS_OVERLAPPEDWINDOW, 0, 0}) == FALSE &&
              guest.cpu.last_error == ERROR_NOACCESS, "Window rectangle adjustment accepted an unusable guest pointer");
    }
    const auto untouched = [](std::byte value) { return value == canary; };
    check(std::ranges::all_of(short_bytes, untouched) && std::ranges::all_of(guest.ro, untouched),
          "A rejected window rectangle adjustment changed guest memory");
}

void window_class_calls(const std::filesystem::path& root) {
    Win32Thunks runtime(root, {}, {}, {.headless_diagnostics = true});
    constexpr std::uint32_t module = 0x00400000u;
    runtime.configure_main_module(module, L"class-fixture.exe");
    Guest guest;
    constexpr auto record = Guest::data + 1;
    constexpr auto class_name = Guest::data + 0x80;
    constexpr auto size = 48u;
    const auto register_class = [&] { return guest.call(runtime, "RegisterClassExA", {record}); };
    guest.put(record, size);
    guest.put(record + 4, CS_DBLCLKS);
    guest.put(record + 8, 0x0a0bad00u); // Guest callback and drawing handles stay opaque.
    guest.put(record + 24, 0xf2b00000u);
    guest.put(record + 28, 0xf2c07f00u);
    guest.put(record + 32, 0xf2d00004u);
    guest.put(record + 40, 0xc000u);
    check(register_class() == 0 && guest.cpu.last_error == ERROR_INVALID_HANDLE,
          "RegisterClassExA accepted an unknown string atom");
    guest.put(record + 40, 0x1233u);
    guest.cpu.last_error = ERROR_BUSY;
    check(register_class() == 0x1233u && guest.cpu.last_error == ERROR_BUSY,
          "RegisterClassExA did not preserve the explicitly requested class atom");

    guest.string(class_name, "Synthetic.Class");
    guest.put(record + 40, class_name);
    const auto named_atom = register_class();
    check(named_atom == 0xc000u && guest.cpu.last_error == ERROR_BUSY,
          "RegisterClassExA failed or allocated outside the string-atom range");
    guest.string(class_name, "synthetic.class");
    guest.put(record + 20, module); // A null registration instance aliases the configured module.
    check(register_class() == 0 && guest.cpu.last_error == ERROR_CLASS_ALREADY_EXISTS,
          "Case-insensitive duplicate class was accepted for the same instance");
    guest.put(record + 20, 1); // A distinct module namespace may use the same class atom.
    guest.cpu.last_error = ERROR_BUSY;
    check(register_class() == named_atom && guest.cpu.last_error == ERROR_BUSY,
          "Distinct guest instances did not share the named atom");
    guest.put(record + 40, named_atom);
    check(register_class() == 0 && guest.cpu.last_error == ERROR_CLASS_ALREADY_EXISTS,
          "Duplicate registration by a known atom was accepted");
    guest.put(record + 20, 2);
    check(register_class() == named_atom, "RegisterClassExA lost the identity of a known string atom");
    guest.put(record + 40, 0x1234u);
    guest.put(record + 8, 0); // Native registration stores a null procedure without invoking it.
    check(register_class() == 0x1234u, "RegisterClassExA rejected a legacy explicit atom or null guest procedure");

    guest.put(record, size - 4);
    check(register_class() == 0 && guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          guest.call(runtime, "RegisterClassExA", {Guest::last_byte - 46}) == 0 &&
          guest.cpu.last_error == ERROR_NOACCESS, "RegisterClassExA accepted an invalid or truncated record");
    guest.put(record, size);
    guest.put(record + 40, 0x70000000u);
    check(register_class() == 0 && guest.cpu.last_error == ERROR_NOACCESS,
          "RegisterClassExA accepted an inaccessible class name");
    guest.put(record + 40, 0);
    check(register_class() == 0 && guest.cpu.last_error == ERROR_INVALID_PARAMETER,
          "RegisterClassExA accepted a null class name");
    guest.put(record + 40, class_name);
    guest.string(class_name, "");
    check(register_class() == 0 && guest.cpu.last_error == ERROR_INVALID_NAME,
          "RegisterClassExA accepted an empty class name");
    guest.string(class_name, "Valid after failures");
    guest.put(record + 12, 0xffffffffu);
    check(register_class() == 0 && guest.cpu.last_error == ERROR_INVALID_PARAMETER,
          "RegisterClassExA accepted negative class extra bytes");
    guest.put(record + 12, 0);
    guest.string(class_name, std::string(256, 'a'));
    check(register_class() == 0 && guest.cpu.last_error == ERROR_INVALID_PARAMETER,
          "RegisterClassExA accepted a class name longer than 255 characters");
    guest.string(class_name, "Valid after failures");
    check(register_class() == named_atom + 1, "Rejected registrations consumed an available class atom");

    guest.string(class_name, "Synthetic.GlobalClass");
    guest.put(record + 4, CS_GLOBALCLASS);
    guest.put(record + 20, module);
    const auto global_atom = register_class();
    check(global_atom != 0, "RegisterClassExA rejected a guest global class");
    guest.put(record + 20, 1);
    check(register_class() == 0 && guest.cpu.last_error == ERROR_CLASS_ALREADY_EXISTS,
          "RegisterClassExA accepted a duplicate global class from another instance");
    guest.put(record + 4, 0);
    check(register_class() == global_atom, "A local class in another instance did not share the global name atom");
    guest.put(record + 20, module);
    check(register_class() == global_atom && register_class() == 0 &&
          guest.cpu.last_error == ERROR_CLASS_ALREADY_EXISTS,
          "A local class did not shadow the same-module global class or allowed a duplicate");
}

void cursor_calls(Win32Thunks& runtime) {
    Guest guest;
    const auto window = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 100, 100, 0, 0, 0, 0});
    constexpr auto msg = Guest::data + 0x81;
    constexpr auto rect = Guest::data + 1;
    constexpr auto result = rect + 16;
    constexpr auto value = [](int n) { return static_cast<std::uint32_t>(n); };
    check(window && guest.call(runtime, "GetClipCursor", {result}) == TRUE,
          "Cursor did not report the unconfined desktop rectangle");
    const auto default_left = guest.get(result);
    const auto default_right = guest.get(result + 8);
    const auto other = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 100, 100, 0, 0, 0, 0});
    check(runtime.post_host_window_message(window, {WM_SETFOCUS, 0, 0, 0, 0, 0}) &&
          runtime.post_host_window_message(other, {WM_MOUSEMOVE, 0, 0, 0, -100, -33}),
          "Host focus and hover did not reach the two windows");
    check(guest.call(runtime, "GetClientRect", {window, rect}) == TRUE &&
          guest.get(rect + 8) == 100 && guest.get(rect + 12) == 100, "Initial guest client size was lost");
    check(runtime.post_host_window_message(window, {WM_MOVE, 0, std::bit_cast<std::int32_t>(0xffceff92u),
                                                     0, 0, 0}) &&
          runtime.post_host_window_message(window, {WM_SIZE, SIZE_RESTORED, 0x00140014, 0, 0, 0}),
          "Host geometry did not reach the guest window");
    check(guest.call(runtime, "GetClientRect", {window, rect}) == TRUE &&
          !guest.get(rect) && !guest.get(rect + 4) && guest.get(rect + 8) == 20 && guest.get(rect + 12) == 20,
          "Client rect did not reflect its host resize");
    check(guest.call(runtime, "ClientToScreen", {window, rect}) == TRUE &&
          guest.call(runtime, "ClientToScreen", {window, rect + 8}) == TRUE &&
          guest.get(rect) == value(-110) && guest.get(rect + 4) == value(-50) &&
          guest.get(rect + 8) == value(-90) && guest.get(rect + 12) == value(-30) &&
          guest.call(runtime, "ClipCursor", {rect}) == TRUE, "Client-space rectangle did not yield a screen clip");
    guest.put(result, value(-90));
    guest.put(result + 4, value(-30));
    check(guest.call(runtime, "ScreenToClient", {window, result}) == TRUE &&
          guest.get(result) == 20 && guest.get(result + 4) == 20, "Inverse coordinate conversion lost the origin");
    guest.put(result, 0x7fffffff);
    check(guest.call(runtime, "ScreenToClient", {window, result}) == FALSE &&
          guest.cpu.last_error == ERROR_ARITHMETIC_OVERFLOW && guest.get(result) == 0x7fffffff &&
          guest.get(result + 4) == 20, "Coordinate overflow partially changed the guest point");
    guest.put(rect + 8, value(-110));
    check(guest.call(runtime, "ClipCursor", {rect}) == FALSE && guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          guest.call(runtime, "ClipCursor", {0xffffffffu}) == FALSE && guest.cpu.last_error == ERROR_NOACCESS,
          "Invalid cursor rectangles were accepted");
    check(guest.call(runtime, "GetClipCursor", {Guest::read_only}) == FALSE && guest.cpu.last_error == ERROR_NOACCESS,
          "Cursor query accepted read-only output");
    check(guest.call(runtime, "GetClipCursor", {result}) == TRUE && guest.get(result) == value(-110) &&
          guest.get(result + 4) == value(-50) && guest.get(result + 8) == value(-90) &&
          guest.get(result + 12) == value(-30), "Invalid requests changed the clip");
    const auto read_mouse = [&](std::uint32_t packed, int x, int y, std::uint32_t event) {
        check(guest.call(runtime, "PeekMessageA", {msg, window, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE}) == TRUE &&
              guest.get(msg + 4) == event && guest.get(msg + 12) == packed &&
              guest.get(msg + 20) == value(x) && guest.get(msg + 24) == value(y),
              "Clipping lost the guest mouse payload or signed screen coordinates");
    };
    constexpr auto client = 0xfffa0007u;
    constexpr pirates::HostWindowMessage move{WM_MOUSEMOVE, MK_LBUTTON, std::bit_cast<std::int32_t>(client),
                                               12345, -125, -10};
    check(runtime.post_host_window_message(other, {WM_KILLFOCUS, 0, 0, 0, 0, 0}) &&
          runtime.post_host_window_message(window, move), "Host cursor event failed");
    read_mouse(0xffe50016u, -110, -31, WM_MOUSEMOVE);
    check(guest.call(runtime, "GetCursorPos", {result}) == TRUE && guest.get(result) == value(-110) &&
          guest.get(result + 4) == value(-31), "Position query did not observe the confined cursor");

    check(guest.call(runtime, "PostMessageA", {window, WM_MOUSEMOVE, 0, client}) == TRUE,
          "Synthetic guest post failed");
    read_mouse(client, 0, 0, WM_MOUSEMOVE);
    check(guest.call(runtime, "GetCursorPos", {result}) == TRUE && guest.get(result) == value(-110),
          "Synthetic guest post moved the virtual cursor");
    constexpr std::uint32_t wheel = 0xfff6ff83u;
    check(runtime.post_host_window_message(window, {WM_MOUSEWHEEL, 0, std::bit_cast<std::int32_t>(wheel),
                                                     12346, -125, -10}), "Host wheel event failed");
    read_mouse(0xffe1ff92u, -110, -31, WM_MOUSEWHEEL);

    check(runtime.post_host_window_message(window, {WM_SIZE, SIZE_MINIMIZED, 0, 0, 0, 0}) &&
          runtime.post_host_window_message(window, move), "Minimize did not reach the cursor owner");
    read_mouse(client, -125, -10, WM_MOUSEMOVE);
    check(guest.call(runtime, "GetClientRect", {window, result}) == TRUE &&
          !guest.get(result + 8) && !guest.get(result + 12), "Minimize did not clear the drawable client area");
    check(guest.call(runtime, "GetClipCursor", {result}) == TRUE && guest.get(result) == default_left &&
          guest.get(result + 8) == default_right, "Minimize did not release the clip");
    guest.put(rect + 8, value(-90));
    check(guest.call(runtime, "ClipCursor", {rect}) == TRUE && guest.call(runtime, "ClipCursor", {0}) == TRUE &&
          runtime.post_host_window_message(window, move), "Explicit cursor release failed");
    read_mouse(client, -125, -10, WM_MOUSEMOVE);
    check(guest.call(runtime, "ClipCursor", {rect}) == TRUE &&
          runtime.post_host_window_message(other, {WM_ACTIVATEAPP, FALSE, 0, 0, 0, 0}) &&
          runtime.post_host_window_message(window, move), "App deactivation did not reach the cursor owner");
    read_mouse(client, -125, -10, WM_MOUSEMOVE);
    std::puts("PASS: signed virtual cursor clipping, native-event translation and release");
}


void registry_calls(const std::filesystem::path& root) {
    constexpr auto hkcu = 0x80000001u;
    constexpr auto hklm = 0x80000002u;
    constexpr auto path = Guest::data;
    constexpr auto value_name = Guest::data + 0x100;
    constexpr auto handle_out = Guest::data + 0x200;
    constexpr auto type = Guest::data + 0x204;
    constexpr auto count = Guest::data + 0x208;
    constexpr auto bytes = Guest::data + 0x20c;
    constexpr auto name = Guest::data + 0x220;
    constexpr auto class_count = Guest::data + 0x240;
    constexpr auto class_name = Guest::data + 0x244;
    constexpr auto timestamp = Guest::data + 0x248;

    {
        std::ofstream file(root / L"registry.json", std::ios::binary);
        file << R"json({
            "version": 1,
            "keys": {
                "HKEY_CURRENT_USER\\Software\\alpha\\Nested": {},
                "HKEY_CURRENT_USER\\Software\\zebra": {},
                "HKEY_CURRENT_USER\\Software\\Pilot": {
                    "Label": {"type": 1, "data": [79, 75, 0]},
                    "": {"type": 3, "data": [0, 255]}
                }
            }
        })json";
        check(file.good(), "Could not create virtual registry seed");
    }

    Guest guest;
    {
        Win32Thunks runtime(root, {}, {}, {.registry_file = L"registry.json"});
        guest.cpu.last_error = 0x9876;
        guest.string(path, "sOfTwArE");
        check(guest.call(runtime, "RegOpenKeyExA", {hkcu, path, 0, KEY_READ, handle_out}) == ERROR_SUCCESS,
              "Implicit virtual registry parent could not open");
        const auto parent = guest.get(handle_out);
        const auto enumerate = [&](unsigned index, unsigned capacity, const char* expected) {
            guest.put(count, capacity);
            check(guest.call(runtime, "RegEnumKeyExA", {parent, index, name, count, 0, 0, 0, 0}) == ERROR_SUCCESS &&
                  guest.get(count) == std::strlen(expected) &&
                  std::memcmp(guest.memory.read(name, guest.get(count) + 1).data(), expected, guest.get(count) + 1) == 0,
                  "Virtual registry enumeration order or name mismatch");
        };
        enumerate(0, 6, "alpha");
        enumerate(1, 6, "Pilot");
        enumerate(2, 6, "zebra");
        guest.put(name, 0x1234abcd);
        guest.put(count, 5);
        check(guest.call(runtime, "RegEnumKeyExA", {parent, 0, name, count, 0, 0, 0, 0}) == ERROR_MORE_DATA &&
              guest.get(name) == 0x1234abcd && guest.get(count) == 5,
              "Registry enumeration wrote to a short buffer");
        check(guest.call(runtime, "RegEnumKeyExA", {parent, 3, name, count, 0, 0, 0, 0}) == ERROR_NO_MORE_ITEMS &&
              guest.get(name) == 0x1234abcd && guest.get(count) == 5, "Enumeration included a grandchild");
        guest.put(count, 9);
        guest.put(class_count, 1);
        guest.put(class_name, 0xaabbccffu);
        guest.put(timestamp, 1);
        guest.put(timestamp + 4, 2);
        check(guest.call(runtime, "RegEnumKeyExA", {hkcu, 0, name, count, 0, class_name, class_count, timestamp}) ==
              ERROR_SUCCESS && guest.get(count) == 8 &&
              std::memcmp(guest.memory.read(name, 9).data(), "Software", 9) == 0 &&
              guest.get(class_name) == 0xaabbcc00u && guest.get(class_count) == 0 &&
              guest.get(timestamp) == 0 && guest.get(timestamp + 4) == 0,
              "Virtual registry enumeration metadata mismatch");
        check(guest.call(runtime, "RegEnumKeyExA", {parent, 0, name, count, 1, 0, 0, 0}) == ERROR_INVALID_PARAMETER &&
              guest.call(runtime, "RegEnumKeyExA", {parent, 0, name, count, 0, class_name, 0, 0}) ==
              ERROR_INVALID_PARAMETER, "Registry accepted invalid enumeration parameters");
        guest.put(count, 6);
        guest.put(name, 0x1234abcd);
        check(guest.call(runtime, "RegEnumKeyExA", {parent, 0, name, count, 0, 0, 0, Guest::read_only}) ==
              ERROR_NOACCESS && guest.get(name) == 0x1234abcd && guest.get(count) == 6,
              "Registry enumeration wrote outputs before validating them");
        guest.string(path, "pIlOt");
        check(guest.call(runtime, "RegOpenKeyExA", {parent, path, 0, KEY_READ, handle_out}) == ERROR_SUCCESS,
              "Case-insensitive subkey open failed");
        const auto read_key = guest.get(handle_out);

        guest.string(value_name, "lAbEl");
        check(guest.call(runtime, "RegQueryValueExA", {read_key, value_name, 0, type, 0, count}) == ERROR_SUCCESS &&
              guest.get(type) == REG_SZ && guest.get(count) == 3, "Registry size-only query failed");
        guest.put(bytes, 0x9abcdef0);
        guest.put(count, 2);
        check(guest.call(runtime, "RegQueryValueExA", {read_key, value_name, 0, type, bytes, count}) == ERROR_MORE_DATA &&
              guest.get(count) == 3 && guest.get(bytes) == 0x9abcdef0,
              "Registry short buffer did not return the size without writing the value");
        check(guest.call(runtime, "RegQueryValueExA", {read_key, value_name, 0, type, bytes, count}) == ERROR_SUCCESS &&
              std::memcmp(guest.memory.read(bytes, 3).data(), "OK", 3) == 0,
              "Registry string payload or terminator was lost");
        guest.put(count, 4);
        check(guest.call(runtime, "RegQueryValueExA", {read_key, 0, 0, type, bytes, count}) == ERROR_SUCCESS &&
              guest.get(type) == REG_BINARY && guest.get(count) == 2 && (guest.get(bytes) & 0xffffu) == 0xff00u,
              "Unnamed binary registry value was not returned");
        check(guest.call(runtime, "RegSetValueExA", {read_key, value_name, 0, REG_DWORD, bytes, 4}) == ERROR_ACCESS_DENIED,
              "Registry allowed a write through a read-only handle");
        check(guest.call(runtime, "RegQueryValueExA", {read_key, 0, 0, Guest::read_only, 0, 0}) == ERROR_NOACCESS &&
              guest.cpu.last_error == 0x9876, "Registry status leaked into guest GetLastError");
        check(guest.call(runtime, "RegCloseKey", {read_key}) == ERROR_SUCCESS &&
              guest.call(runtime, "RegCloseKey", {read_key}) == ERROR_INVALID_HANDLE,
              "Closing a registry key did not invalidate its guest handle");
        check(guest.call(runtime, "RegCloseKey", {parent}) == ERROR_SUCCESS, "Virtual parent handle close failed");

        guest.string(path, "Software\\Pilot");
        check(guest.call(runtime, "RegOpenKeyExA", {hklm, path, 0, KEY_READ, handle_out}) == ERROR_FILE_NOT_FOUND,
              "Guest registry mixed virtual hives");
        check(guest.call(runtime, "RegOpenKeyExA", {hkcu, path, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, handle_out}) ==
              ERROR_SUCCESS, "Virtual registry write handle could not open");
        const auto write_key = guest.get(handle_out);
        check(guest.call(runtime, "RegEnumKeyExA", {write_key, 0, name, count, 0, 0, 0, 0}) == ERROR_ACCESS_DENIED,
              "Registry enumeration ignored the handle access mask");
        guest.string(value_name, "Ticks");
        guest.put(bytes, 0xdeadbeef);
        check(guest.call(runtime, "RegSetValueExA", {write_key, value_name, 0, REG_DWORD, bytes, 4}) == ERROR_SUCCESS,
              "Registry value was not persisted");
        check(guest.call(runtime, "RegCloseKey", {write_key}) == ERROR_SUCCESS &&
              guest.call(runtime, "RegCloseKey", {hkcu}) == ERROR_SUCCESS, "Virtual registry close failed");
    }

    {
        Win32Thunks runtime(root, {}, {}, {.registry_file = L"registry.json"});
        guest.string(path, "software\\pilot");
        guest.string(value_name, "TICKS");
        check(guest.call(runtime, "RegOpenKeyExA", {hkcu, path, 0, KEY_READ, handle_out}) == ERROR_SUCCESS,
              "Persisted registry key did not reopen");
        const auto read_key = guest.get(handle_out);
        guest.string(path, "software");
        // The legacy call grants every supported right, so the same handle can write and enumerate.
        check(guest.call(runtime, "RegOpenKeyA", {hkcu, path, handle_out}) == ERROR_SUCCESS &&
              guest.call(runtime, "RegSetValueExA", {guest.get(handle_out), value_name, 0, REG_DWORD, bytes, 4}) ==
                  ERROR_SUCCESS && guest.call(runtime, "RegCloseKey", {guest.get(handle_out)}) == ERROR_SUCCESS,
              "RegOpenKeyA did not grant the maximum access");
        guest.string(name, "software\\missing");
        check(guest.call(runtime, "RegOpenKeyA", {hkcu, name, handle_out}) == ERROR_FILE_NOT_FOUND &&
              guest.call(runtime, "RegOpenKeyA", {hkcu, path, 0}) == ERROR_NOACCESS,
              "RegOpenKeyA accepted a missing key or an invalid output");
        check(guest.call(runtime, "RegOpenKeyExA", {hkcu, path, 0, GENERIC_READ, handle_out}) == ERROR_SUCCESS,
              "Persisted parent could not reopen for enumeration");
        guest.put(count, 6);
        check(guest.call(runtime, "RegEnumKeyExA", {guest.get(handle_out), 1, name, count, 0, 0, 0, 0}) ==
              ERROR_SUCCESS && guest.get(count) == 5 &&
              std::memcmp(guest.memory.read(name, 6).data(), "Pilot", 6) == 0,
              "Persisted enumeration changed key order or spelling");
        guest.put(count, 4);
        guest.put(bytes, 0);
        check(guest.call(runtime, "RegQueryValueExA", {read_key, value_name, 0, type, bytes, count}) ==
              ERROR_SUCCESS && guest.get(type) == REG_DWORD && guest.get(count) == 4 && guest.get(bytes) == 0xdeadbeef,
              "Persisted registry value did not round-trip");
    }

    guest.string(value_name, "VolatileOnly");
    {
        Win32Thunks runtime(root);
        guest.put(bytes, 99);
        check(guest.call(runtime, "RegSetValueExA", {hkcu, value_name, 0, REG_DWORD, bytes, 4}) == ERROR_SUCCESS &&
              guest.call(runtime, "RegQueryValueExA", {hkcu, value_name, 0, type, 0, count}) == ERROR_SUCCESS,
              "In-memory registry write failed");
    }
    {
        Win32Thunks runtime(root);
        check(guest.call(runtime, "RegQueryValueExA", {hkcu, value_name, 0, type, 0, count}) == ERROR_FILE_NOT_FOUND,
              "In-memory registry writes escaped their runtime instance");
    }
    {
        Win32Thunks runtime(root, {}, {}, {.registry_file = L"missing-parent/registry.json"});
        check(guest.call(runtime, "RegSetValueExA", {hkcu, value_name, 0, REG_DWORD, bytes, 4}) == ERROR_PATH_NOT_FOUND &&
              guest.call(runtime, "RegQueryValueExA", {hkcu, value_name, 0, type, 0, count}) == ERROR_FILE_NOT_FOUND,
              "Failed persistence left a partial registry update");
    }
}

void timing_calls(const std::filesystem::path& root) {
    constexpr auto counter_out = Guest::data + 1;
    constexpr auto initial = std::chrono::milliseconds{0xfffffffeu} + 245ns;
    auto clock = std::make_shared<pirates::ManualWin32Clock>(initial);
    Win32Thunks runtime(root, {}, {}, {.clock = clock});
    Guest guest;
    const auto output = [&] {
        // An unaligned guest LARGE_INTEGER must be written as two little-endian DWORDs.
        const auto bits = (std::uint64_t{guest.get(counter_out + 4)} << 32) | guest.get(counter_out);
        return std::bit_cast<std::int64_t>(bits);
    };
    check(guest.call(runtime, "QueryPerformanceFrequency", {counter_out}) == TRUE && output() == 1'000'000'000,
          "Guest performance frequency mismatch");
    check(guest.call(runtime, "QueryPerformanceCounter", {counter_out}) == TRUE && output() == initial.count(),
          "Initial mock performance counter mismatch");
    check(guest.call(runtime, "timeGetTime", {}) == 0xfffffffeu && guest.call(runtime, "GetTickCount", {}) == 0xfffffffeu,
          "WinMM and GetTickCount did not share the injected clock");
    check(guest.call(runtime, "Sleep", {5}) == 0 && guest.call(runtime, "timeGetTime", {}) == 3 &&
          guest.call(runtime, "GetTickCount", {}) == 3,
          "Mock Sleep did not advance the shared clock or DWORD rollover failed");
    clock->advance(37ns);
    guest.call(runtime, "Sleep", {0});
    check(guest.call(runtime, "QueryPerformanceCounter", {counter_out}) == TRUE &&
          output() == (initial + 5ms + 37ns).count(), "High-resolution timing lost fractional milliseconds");
    check(guest.call(runtime, "QueryPerformanceCounter", {Guest::read_only}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS, "Performance counter wrote to read-only guest memory");
    check(guest.call(runtime, "timeBeginPeriod", {1}) == TIMERR_NOERROR &&
          guest.call(runtime, "timeBeginPeriod", {1}) == TIMERR_NOERROR &&
          guest.call(runtime, "timeEndPeriod", {1}) == TIMERR_NOERROR &&
          guest.call(runtime, "timeEndPeriod", {1}) == TIMERR_NOERROR &&
          guest.call(runtime, "timeEndPeriod", {1}) == TIMERR_NOCANDO &&
          guest.call(runtime, "timeBeginPeriod", {0}) == TIMERR_NOCANDO,
          "Guest timer period validation or reference counting failed");
    check(guest.call(runtime, "timeGetDevCaps", {counter_out, 8}) == TIMERR_NOERROR &&
          guest.get(counter_out) == 1 && guest.get(counter_out + 4) == 1000,
          "Virtual WinMM timer capabilities mismatch");

    const auto unchanged = clock->elapsed();
    try {
        clock->sleep(INFINITE);
        throw std::runtime_error("Manual clock accepted an infinite delay without a scheduler");
    } catch (const std::invalid_argument&) {
        check(clock->elapsed() == unchanged, "An unsupported delay changed virtual clock time");
    }

    Win32Thunks real(root);
    check(guest.call(real, "QueryPerformanceFrequency", {counter_out}) == TRUE && output() == 1'000'000'000,
          "Steady clock performance frequency mismatch");
    const auto read_counter = [&] {
        check(guest.call(real, "QueryPerformanceCounter", {counter_out}) == TRUE, "Steady clock query failed");
        return std::chrono::nanoseconds{output()};
    };
    const auto before = read_counter();
    const auto tick = guest.call(real, "timeGetTime", {});
    const auto after = read_counter();
    check(tick >= std::chrono::duration_cast<std::chrono::milliseconds>(before).count() &&
          tick <= std::chrono::duration_cast<std::chrono::milliseconds>(after).count(),
          "Real WinMM time did not come from the shared performance counter");
    check(guest.call(real, "Sleep", {0}) == 0 && read_counter() >= after,
          "Production zero-delay Sleep did not preserve monotonic time");
    const auto before_sleep = read_counter();
    check(guest.call(real, "Sleep", {2}) == 0 && read_counter() >= before_sleep + 2ms,
          "Production Sleep returned before the requested delay");
    check(guest.call(real, "timeBeginPeriod", {1000}) == TIMERR_NOERROR &&
          guest.call(real, "timeBeginPeriod", {1001}) == TIMERR_NOCANDO &&
          guest.call(real, "timeEndPeriod", {1000}) == TIMERR_NOERROR,
          "Real clock period boundary was not enforced");
    const auto event = guest.call(real, "CreateEventA", {0, TRUE, FALSE, 0});
    check(event && guest.call(real, "WaitForSingleObject", {event, 0}) == WAIT_TIMEOUT &&
          guest.call(real, "WaitForSingleObject", {event, 5}) == WAIT_TIMEOUT &&
          guest.call(real, "SetEvent", {event}) == TRUE &&
          guest.call(real, "WaitForSingleObject", {event, 0}) == WAIT_OBJECT_0 &&
          guest.call(real, "CloseHandle", {event}) == TRUE,
          "Guest timed wait or zero-time poll returned an unexpected status");
}

class InMemoryTrace final : public pirates::Win32Trace {
public:
    bool playback() const noexcept override { return replay; }

    pirates::TraceResult observe(std::string_view api, std::span<const std::uint32_t> args,
                                 const std::function<pirates::TraceResult()>& live) override {
        if (!replay) {
            auto result = live();
            entries.push_back({std::string(api), {args.begin(), args.end()}, result});
            return result;
        }
        const auto& entry = entries.at(cursor++);
        check(entry.api == api && std::ranges::equal(entry.args, args), "Replay event did not match the recording");
        auto result = entry.result;
        if (corrupt_address) {
            ++result.writes.at(0).address;
        }
        return result;
    }

    struct Entry {
        std::string api;
        std::vector<std::uint32_t> args;
        pirates::TraceResult result;
    };
    std::vector<Entry> entries;
    std::size_t cursor{};
    bool replay{};
    bool corrupt_address{};
};

void mouse_keys_calls(const std::filesystem::path& root) {
    constexpr auto name = "SystemParametersInfoA";
    constexpr std::uint32_t size = 28;
    constexpr auto out = Guest::data + 1;
    constexpr auto short_buffer = Guest::last_byte - 3;
    const auto imports = Win32Thunks::imports();
    const auto slot = std::ranges::find_if(imports, [name](const auto& entry) {
        return std::get<std::string_view>(entry.symbol) == name;
    });
    check(slot != imports.end() && slot != imports.begin() && slot->module == "user32.dll" &&
          std::get<std::string_view>((slot - 1)->symbol) == "GetVersionExA" &&
          slot->guest_address == (slot - 1)->guest_address + 16, "SystemParametersInfoA lost its appended token");

    MOUSEKEYS native{};
    native.cbSize = size;
    check(::SystemParametersInfoA(SPI_GETMOUSEKEYS, size, &native, 0) == TRUE, "Native MouseKeys query failed");
    const auto expected = std::as_bytes(std::span{&native, 1});
    const auto query = [&](Win32Thunks& runtime, Guest& guest) {
        auto guarded = guest.memory.write(out - 1, size + 2);
        std::ranges::fill(guarded, std::byte{0xa5});
        guest.put(out, size);
        guest.cpu.last_error = ERROR_BUSY;
        check(guest.call(runtime, name, {SPI_GETMOUSEKEYS, size, out, 0}) == TRUE &&
              std::ranges::equal(guest.memory.read(out, size), expected) && guest.cpu.last_error == ERROR_BUSY &&
              guarded.front() == std::byte{0xa5} && guarded.back() == std::byte{0xa5},
              "SystemParametersInfoA changed MouseKeys layout, guards, or guest LastError");
    };
    const auto failures = [&](Win32Thunks& runtime, Guest& guest) {
        guest.put(out, size - 1);
        guest.put(out + 4, 0xdecafbad);
        check(guest.call(runtime, name, {SPI_GETMOUSEKEYS, size - 1, out, 0}) == FALSE &&
              guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
              guest.call(runtime, name, {SPI_GETMOUSEKEYS, size, out, 0}) == FALSE &&
              guest.cpu.last_error == ERROR_INVALID_PARAMETER && guest.get(out) == size - 1 &&
              guest.get(out + 4) == 0xdecafbad, "SystemParametersInfoA accepted an invalid MouseKeys size");
        guest.put(short_buffer, size);
        std::memcpy(guest.ro.data(), &size, sizeof(size));
        check(guest.call(runtime, name, {SPI_GETMOUSEKEYS, size, short_buffer, 0}) == FALSE &&
              guest.cpu.last_error == ERROR_NOACCESS && guest.get(short_buffer) == size &&
              guest.call(runtime, name, {SPI_GETMOUSEKEYS, size, Guest::read_only, 0}) == FALSE &&
              guest.cpu.last_error == ERROR_NOACCESS && guest.get(Guest::read_only) == size,
              "SystemParametersInfoA accepted incomplete or read-only MouseKeys memory");
        guest.put(out, size);
        check(guest.call(runtime, name, {SPI_SETMOUSEKEYS, size, out, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE}) == FALSE &&
              guest.cpu.last_error == ERROR_NOT_SUPPORTED && guest.get(out + 4) == 0xdecafbad,
              "Unsupported MouseKeys write did not fail without touching guest output");
    };

    InMemoryTrace trace;
    Guest guest;
    {
        Win32Thunks record(root, {}, {}, {.trace = &trace});
        query(record, guest);
        failures(record, guest);
    }
    check(trace.entries.size() == 6 && trace.entries.front().api == "user32.dll!SystemParametersInfoA" &&
          trace.entries.front().args == std::vector<std::uint32_t>{SPI_GETMOUSEKEYS, size, out, 0, size} &&
          trace.entries.front().result.writes.size() == 1 && trace.entries.front().result.writes.front().address == out &&
          std::ranges::equal(trace.entries.front().result.writes.front().bytes, expected) &&
          std::ranges::all_of(std::span(trace.entries).subspan(1), [](const auto& entry) { return entry.result.writes.empty(); }),
          "SystemParametersInfoA trace lost the MouseKeys request, result, or failure boundaries");
    trace.replay = true;
    Win32Thunks playback(root, {}, {}, {.trace = &trace});
    query(playback, guest);
    failures(playback, guest);
    check(trace.cursor == trace.entries.size(), "SystemParametersInfoA did not consume the MouseKeys trace");
}

void version_info_calls(const std::filesystem::path& root) {
    constexpr auto name = "GetVersionExA";
    constexpr auto out = Guest::data + 1;
    constexpr auto basic = static_cast<std::uint32_t>(sizeof(OSVERSIONINFOA));
    constexpr auto extended = static_cast<std::uint32_t>(sizeof(OSVERSIONINFOEXA));
    const auto imports = Win32Thunks::imports();
    const auto slot = std::ranges::find_if(imports, [name](const auto& entry) {
        return std::get<std::string_view>(entry.symbol) == name;
    });
    check(slot != imports.end() && slot != imports.begin() &&
          std::get<std::string_view>((slot - 1)->symbol) == "GetTickCount" &&
          slot->guest_address == (slot - 1)->guest_address + 16, "GetVersionExA lost its appended token");

    const auto query = [&](Win32Thunks& runtime, Guest& guest, std::uint32_t size) {
        auto guarded = guest.memory.write(out - 1, size + 2);
        std::ranges::fill(guarded, std::byte{0xa5});
        guest.put(out, size);
        guest.cpu.last_error = ERROR_BUSY;
        check(guest.call(runtime, name, {out}) == TRUE && guest.cpu.last_error == ERROR_BUSY &&
              guest.get(out) == size && guest.get(out + 4) != 0 &&
              guarded.front() == std::byte{0xa5} && guarded.back() == std::byte{0xa5},
              "GetVersionExA did not preserve layout, guards or guest LastError");
    };
    const auto failures = [&](Win32Thunks& runtime, Guest& guest) {
        guest.put(out, basic - 1);
        guest.put(out + 4, 0xdeadbeef);
        check(guest.call(runtime, name, {out}) == FALSE && guest.cpu.last_error == ERROR_INSUFFICIENT_BUFFER &&
              guest.get(out) == basic - 1 && guest.get(out + 4) == 0xdeadbeef,
              "GetVersionExA modified an invalid-size buffer");
        constexpr auto short_buffer = Guest::last_byte - 3;
        guest.put(short_buffer, basic);
        check(guest.call(runtime, name, {short_buffer}) == FALSE && guest.cpu.last_error == ERROR_NOACCESS &&
              guest.get(short_buffer) == basic, "GetVersionExA wrote a partial buffer");
    };

    InMemoryTrace trace;
    Guest guest;
    {
        Win32Thunks record(root, {}, {}, {.trace = &trace});
        query(record, guest, basic);
        const auto major = guest.get(out + 4);
        const auto minor = guest.get(out + 8);
        query(record, guest, extended);
        check(guest.get(out + 4) == major && guest.get(out + 8) == minor,
              "GetVersionExA returned incompatible basic and extended version fields");
        failures(record, guest);
    }
    check(trace.entries.size() == 4 && trace.entries.front().args == std::vector<std::uint32_t>{out, basic} &&
          trace.entries.front().result.writes.at(0).bytes.size() == basic &&
          trace.entries[1].result.writes.at(0).bytes.size() == extended &&
          trace.entries[2].result.writes.empty() && trace.entries[3].result.writes.empty(),
          "GetVersionExA trace did not capture shape and exact successful output lengths");
    trace.replay = true;
    Win32Thunks playback(root, {}, {}, {.trace = &trace});
    query(playback, guest, basic);
    check(std::ranges::equal(guest.memory.read(out, basic), trace.entries[0].result.writes[0].bytes),
          "GetVersionExA basic replay bytes differ");
    query(playback, guest, extended);
    check(std::ranges::equal(guest.memory.read(out, extended), trace.entries[1].result.writes[0].bytes),
          "GetVersionExA extended replay bytes differ");
    failures(playback, guest);
    check(trace.cursor == trace.entries.size(), "GetVersionExA did not consume the trace");
}

void tick_count_calls(const std::filesystem::path& root) {
    constexpr auto name = "GetTickCount";
    constexpr auto final_tick = std::chrono::milliseconds{0xffffffffu} + 999'999ns;
    const auto imports = Win32Thunks::imports();
    const auto slot = std::ranges::find_if(imports, [name](const auto& entry) {
        return std::get<std::string_view>(entry.symbol) == name;
    });
    check(slot != imports.end() && slot != imports.begin() &&
          std::get<std::string_view>((slot - 1)->symbol) == "GetCurrentThreadId" &&
          slot->guest_address == (slot - 1)->guest_address + 16, "GetTickCount lost its appended token");

    InMemoryTrace trace;
    const auto clock = std::make_shared<pirates::ManualWin32Clock>(final_tick);
    Win32Thunks record(root, {}, {}, {.clock = clock, .trace = &trace});
    Guest guest;
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call(record, name, {}) == 0xffffffffu, "GetTickCount did not return the last pre-wrap millisecond");
    clock->advance(1ns);
    check(guest.call(record, name, {}) == 0, "GetTickCount did not wrap to zero at the 32-bit boundary");
    clock->advance(1ms);
    check(guest.call(record, name, {}) == 1 && guest.cpu.last_error == ERROR_BUSY,
          "GetTickCount did not advance after wrap or changed LastError");
    check(trace.entries.size() == 3 && trace.entries[1].api == "kernel32.dll!GetTickCount" &&
          trace.entries[1].args.empty() && trace.entries[1].result.writes.empty(),
          "GetTickCount trace recorded the wrong call shape");

    trace.replay = true;
    const auto other_clock = std::make_shared<pirates::ManualWin32Clock>(37ms);
    Win32Thunks playback(root, {}, {}, {.clock = other_clock, .trace = &trace});
    Guest replayed;
    check(replayed.call(playback, name, {}) == 0xffffffffu && replayed.call(playback, name, {}) == 0 &&
          replayed.call(playback, name, {}) == 1 && replayed.cpu.last_error == ERROR_BUSY &&
          other_clock->elapsed() == 37ms && trace.cursor == trace.entries.size(),
          "GetTickCount replay did not reproduce the recorded wrap and LastError");

    Win32Thunks live(root);
    const auto before = static_cast<std::uint32_t>(::GetTickCount());
    const auto tick = guest.call(live, name, {});
    const auto after = static_cast<std::uint32_t>(::GetTickCount());
    check(tick - before <= after - before, "Live guest GetTickCount did not match the host uptime counter");
}

void date_and_time_format_calls(const std::filesystem::path& root) {
    Win32Thunks runtime(root);
    Guest guest;
    constexpr auto date_address = Guest::data + 1;
    constexpr auto format_address = Guest::data + 32;
    constexpr auto output = Guest::data + 65;
    constexpr auto canary = std::byte{0xa5};
    constexpr char text[] = "2004-11-23";
    SYSTEMTIME date{2004, 11, 0, 23, 0, 0, 0, 0};
    std::memcpy(guest.memory.write(date_address, sizeof(date)).data(), &date, sizeof(date));
    guest.string(format_address, "yyyy'-'MM'-'dd");
    const auto bytes = guest.memory.write(output - 1, sizeof(text) + 2);
    std::ranges::fill(bytes, canary);
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call(runtime, "GetDateFormatA", {0, 0, date_address, format_address, Guest::read_only, 0}) == sizeof(text) &&
          guest.cpu.last_error == ERROR_BUSY, "Date format sizing touched an unused output or changed LastError");
    check(guest.call(runtime, "GetDateFormatA", {0, 0, date_address, format_address, output, sizeof(text)}) == sizeof(text) &&
          guest.cpu.last_error == ERROR_BUSY && std::memcmp(bytes.data() + 1, text, sizeof(text)) == 0 &&
          bytes.front() == canary && bytes.back() == canary, "Date format result, terminator or canary mismatch");
    std::ranges::fill(bytes, canary);
    check(guest.call(runtime, "GetDateFormatA", {0, 0, date_address, format_address, output, 4}) == 0 &&
          guest.cpu.last_error == ERROR_INSUFFICIENT_BUFFER && std::memcmp(bytes.data() + 1, text, 4) == 0 &&
          bytes[5] == canary && bytes.front() == canary, "Date format short buffer did not preserve native prefix writes");
    check(guest.call(runtime, "GetDateFormatA", {0, DATE_LONGDATE, date_address, format_address, output, 4}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_FLAGS, "Date format accepted conflicting options");
    check(guest.call(runtime, "GetDateFormatA", {0, 0, date_address, format_address, output, 0xffffffffu}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER, "Date format accepted a negative capacity");
    check(guest.call(runtime, "GetDateFormatA", {0, 0, date_address, format_address, Guest::read_only, sizeof(text)}) == 0 &&
          guest.cpu.last_error == ERROR_NOACCESS, "Date format accepted a read-only guest output");
    date.wDay = 31;
    std::memcpy(guest.memory.write(date_address, sizeof(date)).data(), &date, sizeof(date));
    std::ranges::fill(bytes, canary);
    check(guest.call(runtime, "GetDateFormatA", {0, 0, date_address, format_address, output, sizeof(text)}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER && std::ranges::all_of(bytes, [](auto byte) { return byte == canary; }),
          "Date format wrote output for an invalid calendar date");

    SYSTEMTIME time{};
    time.wHour = 18;
    time.wMinute = 5;
    time.wSecond = 9;
    constexpr char time_text[] = "18:05:09";
    std::memcpy(guest.memory.write(date_address, sizeof(time)).data(), &time, sizeof(time));
    guest.string(format_address, "HH':'mm':'ss");
    guest.cpu.last_error = ERROR_BUSY;
    check(guest.call(runtime, "GetTimeFormatA", {0, 0, date_address, format_address, 0, 0}) == sizeof(time_text) &&
          guest.cpu.last_error == ERROR_BUSY, "Time format sizing did not preserve LastError");
    check(guest.call(runtime, "GetTimeFormatA", {0, 0, date_address, format_address, output, sizeof(time_text)}) == sizeof(time_text) &&
          std::memcmp(bytes.data() + 1, time_text, sizeof(time_text)) == 0 &&
          bytes[sizeof(time_text) + 1] == canary && bytes.front() == canary, "Time format result, terminator or canary mismatch");
    std::ranges::fill(bytes, canary);
    check(guest.call(runtime, "GetTimeFormatA", {0, 0, date_address, format_address, output, 4}) == 0 &&
          guest.cpu.last_error == ERROR_INSUFFICIENT_BUFFER && std::memcmp(bytes.data() + 1, time_text, 4) == 0 &&
          bytes[5] == canary && bytes.front() == canary, "Time format short buffer did not preserve native prefix writes");
    time.wHour = 24;
    std::memcpy(guest.memory.write(date_address, sizeof(time)).data(), &time, sizeof(time));
    std::ranges::fill(bytes, canary);
    check(guest.call(runtime, "GetTimeFormatA", {0, 0, date_address, format_address, output, sizeof(time_text)}) == 0 &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER && std::ranges::all_of(bytes, [](auto byte) { return byte == canary; }),
          "Time format wrote output for an invalid time");

    const auto clock = std::make_shared<pirates::ManualWin32Clock>();
    Win32Thunks virtual_time(root, {}, {}, {.clock = clock});
    constexpr SYSTEMTIME epoch{1970, 1, 4, 1, 0, 0, 0, 0};
    SYSTEMTIME local{};
    check(::SystemTimeToTzSpecificLocalTime(nullptr, &epoch, &local) != FALSE,
          "Could not convert the clock fixture to local time");
    std::array<char, 32> expected{};
    const auto check_virtual_time = [&](std::string_view api, int count) {
        check(count > 0 &&
              guest.call(virtual_time, api, {0, 0, 0, format_address, output, static_cast<std::uint32_t>(expected.size())}) ==
                  static_cast<std::uint32_t>(count) &&
              std::memcmp(guest.memory.read(output, static_cast<std::size_t>(count)).data(), expected.data(),
                          static_cast<std::size_t>(count)) == 0, "Null SYSTEMTIME did not use the injected clock");
    };
    check_virtual_time("GetTimeFormatA", ::GetTimeFormatA(0, 0, &local, "HH':'mm':'ss", expected.data(),
                                                         static_cast<int>(expected.size())));
    guest.string(format_address, "yyyy'-'MM'-'dd");
    check_virtual_time("GetDateFormatA", ::GetDateFormatA(0, 0, &local, "yyyy'-'MM'-'dd", expected.data(),
                                                         static_cast<int>(expected.size())));
}

void file_time_conversion_calls(const std::filesystem::path& root) {
    Win32Thunks runtime(root);
    Guest guest;
    constexpr auto input = Guest::data + 1;
    constexpr auto output = Guest::data + 17;
    constexpr FILETIME utc{0x89abcdefu, 0x01da2704u};
    FILETIME local{};
    check(::FileTimeToLocalFileTime(&utc, &local) != FALSE, "Native file time conversion failed");
    guest.put(input, utc.dwLowDateTime);
    guest.put(input + 4, utc.dwHighDateTime);
    const auto surrounding = guest.memory.write(output - 1, 10);
    std::ranges::fill(surrounding, std::byte{0xa5});
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    check(guest.call(runtime, "FileTimeToLocalFileTime", {input, output}) == TRUE &&
          guest.get(output) == local.dwLowDateTime && guest.get(output + 4) == local.dwHighDateTime &&
          guest.cpu.last_error == ERROR_ALREADY_EXISTS && surrounding.front() == std::byte{0xa5} &&
          surrounding.back() == std::byte{0xa5}, "Local file time result, boundary or LastError mismatch");
    check(guest.call(runtime, "FileTimeToLocalFileTime", {0, output}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS && guest.get(output) == local.dwLowDateTime &&
          guest.get(output + 4) == local.dwHighDateTime, "Invalid file time input modified output");
    check(guest.call(runtime, "FileTimeToLocalFileTime", {input, Guest::last_byte}) == FALSE &&
          guest.cpu.last_error == ERROR_NOACCESS, "Truncated local file time output succeeded");
    check(guest.call(runtime, "FileTimeToLocalFileTime", {input, input}) == TRUE &&
          guest.get(input) == local.dwLowDateTime && guest.get(input + 4) == local.dwHighDateTime,
          "In-place local file time did not match native behavior");

    SYSTEMTIME system{};
    check(::FileTimeToSystemTime(&utc, &system) != FALSE, "Native system time conversion failed");
    guest.put(input, utc.dwLowDateTime);
    guest.put(input + 4, utc.dwHighDateTime);
    const auto system_region = guest.memory.write(output - 1, sizeof(system) + 2);
    std::ranges::fill(system_region, std::byte{0xa5});
    guest.cpu.last_error = ERROR_ALREADY_EXISTS;
    check(guest.call(runtime, "FileTimeToSystemTime", {input, output}) == TRUE &&
          std::memcmp(system_region.data() + 1, &system, sizeof(system)) == 0 &&
          guest.cpu.last_error == ERROR_ALREADY_EXISTS && system_region.front() == std::byte{0xa5} &&
          system_region.back() == std::byte{0xa5}, "System time result, boundary or LastError mismatch");
    guest.put(input + 4, 0x80000000u);
    check(guest.call(runtime, "FileTimeToSystemTime", {input, output}) == FALSE &&
          guest.cpu.last_error == ERROR_INVALID_PARAMETER &&
          std::memcmp(system_region.data() + 1, &system, sizeof(system)) == 0,
          "Out-of-range file time modified the system time output");
    guest.put(input + 4, utc.dwHighDateTime);
    check(guest.call(runtime, "FileTimeToSystemTime", {input, input}) == TRUE &&
          std::memcmp(guest.memory.read(input, sizeof(system)).data(), &system, sizeof(system)) == 0,
          "In-place system time did not match native behavior");
}

void file_time_calls(const std::filesystem::path& root) {
    constexpr auto name = "GetSystemTimeAsFileTime";
    constexpr auto output = Guest::data + 1;
    constexpr std::array start{
        std::byte{0x87}, std::byte{0x56}, std::byte{0x51}, std::byte{0xd5},
        std::byte{0xde}, std::byte{0xb1}, std::byte{0x9d}, std::byte{0x01},
    };
    auto advanced = start;
    advanced.front() = std::byte{0x88};
    const auto imports = Win32Thunks::imports();
    const auto previous = std::ranges::find_if(imports, [](const auto& entry) {
        return std::get<std::string_view>(entry.symbol) == "ReleaseMutex";
    });
    const auto file_time = std::ranges::find_if(imports, [name](const auto& entry) {
        return std::get<std::string_view>(entry.symbol) == name;
    });
    check(previous != imports.end() && file_time != imports.end() && file_time->guest_address == previous->guest_address + 16,
          "FILETIME import did not append a new stable core token");

    const auto query = [&](Win32Thunks& runtime, Guest& guest, const auto& expected) {
        guest.memory.write(output - 1, 1).front() = std::byte{0xa5};
        guest.memory.write(output + 8, 1).front() = std::byte{0x5a};
        check(guest.call(runtime, name, {output}) == 0 && guest.cpu.last_error == ERROR_BUSY &&
              std::ranges::equal(guest.memory.read(output, 8), expected) &&
              guest.memory.read(output - 1, 1).front() == std::byte{0xa5} &&
              guest.memory.read(output + 8, 1).front() == std::byte{0x5a},
              "FILETIME output bytes, bounds or LastError differ");
    };
    const auto fault = [&](Win32Thunks& runtime, Guest& guest) {
        guest.put(Guest::last_byte - 3, 0xdecafbad);
        guest.call(runtime, name, {Guest::last_byte - 3});
        check(guest.cpu.last_error == ERROR_NOACCESS && guest.get(Guest::last_byte - 3) == 0xdecafbad,
              "FILETIME wrote part of an inaccessible output range");
    };
    InMemoryTrace trace;
    const auto clock = std::make_shared<pirates::ManualWin32Clock>(123'456'789ns);
    {
        Win32Thunks record(root, {}, {}, {.clock = clock, .trace = &trace});
        Guest guest;
        guest.cpu.last_error = ERROR_BUSY;
        query(record, guest, start);
        query(record, guest, start);
        clock->advance(13ns);
        query(record, guest, advanced);
        fault(record, guest);
    }
    check(trace.entries.size() == 4 && trace.entries.front().api == "kernel32.dll!GetSystemTimeAsFileTime" &&
          trace.entries.front().result.writes.size() == 1 && trace.entries.front().result.writes.front().address == output &&
          std::ranges::equal(trace.entries.front().result.writes.front().bytes, start) &&
          trace.entries.back().result.writes.empty(), "FILETIME trace did not preserve the exact successful output");
    trace.replay = true;
    auto other_clock = std::make_shared<pirates::ManualWin32Clock>(42ms);
    Win32Thunks playback(root, {}, {}, {.clock = other_clock, .trace = &trace});
    Guest guest;
    query(playback, guest, start);
    query(playback, guest, start);
    query(playback, guest, advanced);
    fault(playback, guest);
    check(trace.cursor == trace.entries.size() && other_clock->elapsed() == 42ms,
          "FILETIME playback did not consume the trace or changed the injected clock");

    const auto utc = [] {
        FILETIME stamp{};
        ::GetSystemTimeAsFileTime(&stamp);
        return std::uint64_t{stamp.dwHighDateTime} << 32 | stamp.dwLowDateTime;
    };
    Win32Thunks live(root);
    const auto before = utc();
    guest.call(live, name, {output});
    const auto after = utc();
    const auto guest_stamp = std::uint64_t{guest.get(output + 4)} << 32 | guest.get(output);
    check(guest_stamp >= before && guest_stamp <= after, "Live guest FILETIME did not match host UTC");
}

void local_time_calls(const std::filesystem::path& root) {
    using namespace std::chrono;
    constexpr std::string_view api = "GetLocalTime";
    constexpr auto output = Guest::data + 1;
    constexpr auto short_buffer = Guest::last_byte - 14;
    constexpr auto marker = std::byte{0xa5};
    static_assert(sizeof(SYSTEMTIME) == 16);
    const auto imports = Win32Thunks::imports();
    const auto entry = std::ranges::find(imports, pirates::Pe32ImportSymbol{api}, &pirates::Pe32ImportThunk::symbol);
    check(entry != imports.end() && entry != imports.begin() && entry->module == "kernel32.dll" &&
          (entry - 1)->symbol == pirates::Pe32ImportSymbol{std::string_view{"GetUserDefaultLangID"}} &&
          entry->guest_address == (entry - 1)->guest_address + 16, "GetLocalTime changed an existing import address");

    constexpr auto elapsed = duration_cast<nanoseconds>(
        (sys_days{year{2024} / February / 29} + 23h + 59min + 59s + 980ms).time_since_epoch());
    constexpr std::array utc_times{SYSTEMTIME{2024, 2, 4, 29, 23, 59, 59, 980},
                                   SYSTEMTIME{2024, 3, 5, 1, 0, 0, 0, 20}};
    std::array<SYSTEMTIME, 2> expected{};
    for (std::size_t index = 0; index < expected.size(); ++index) {
        check(::SystemTimeToTzSpecificLocalTime(nullptr, &utc_times[index], &expected[index]) != FALSE,
              "Native local-time fixture conversion failed");
    }
    Guest guest;
    const auto wire = guest.memory.write(output - 1, sizeof(SYSTEMTIME) + 2);
    const auto query = [&](Win32Thunks& runtime) {
        std::ranges::fill(wire, marker);
        guest.cpu.last_error = ERROR_BUSY;
        check(guest.call(runtime, api, {output}) == 0 && guest.cpu.last_error == ERROR_BUSY &&
              wire.front() == marker && wire.back() == marker,
              "GetLocalTime changed LastError or wrote past the unaligned SYSTEMTIME record");
        SYSTEMTIME result{};
        std::memcpy(&result, wire.data() + 1, sizeof(result));
        return result;
    };
    const auto reject = [&](Win32Thunks& runtime) {
        const auto bytes = guest.memory.write(short_buffer, sizeof(SYSTEMTIME) - 1);
        std::ranges::fill(bytes, marker);
        guest.ro.fill(marker);
        for (const auto invalid : {0u, short_buffer, Guest::read_only}) {
            check(guest.call(runtime, api, {invalid}) == ERROR_NOACCESS && guest.cpu.last_error == ERROR_NOACCESS,
                  "GetLocalTime accepted an inaccessible, short or read-only SYSTEMTIME output");
        }
        const auto unchanged = [](std::byte value) { return value == marker; };
        check(std::ranges::all_of(bytes, unchanged) && std::ranges::all_of(guest.ro, unchanged),
              "GetLocalTime partially wrote a rejected output");
    };
    Win32Thunks utc(root, {}, {}, {.clock = std::make_shared<pirates::ManualWin32Clock>(elapsed)});
    SYSTEMTIME universal{};
    check(guest.call(utc, "GetSystemTime", {output}) == 0, "GetSystemTime rejected a writable record");
    std::memcpy(&universal, guest.memory.read(output, sizeof(universal)).data(), sizeof(universal));
    check(std::memcmp(&universal, &utc_times.front(), sizeof(universal)) == 0 &&
          guest.call(utc, "GetSystemTime", {short_buffer}) == ERROR_NOACCESS,
          "GetSystemTime differed from the manual UTC clock or accepted a short output");
    InMemoryTrace trace;
    const auto clock = std::make_shared<pirates::ManualWin32Clock>(elapsed);
    Win32Thunks record(root, {}, {}, {.clock = clock, .trace = &trace});
    for (const auto& reference : expected) {
        const auto actual = query(record);
        check(std::memcmp(&actual, &reference, sizeof(actual)) == 0, "Manual GetLocalTime differed from all eight WORDs");
        clock->advance(40ms);
    }
    reject(record);
    check(trace.entries.size() == 5 && trace.entries.front().api == "kernel32.dll!GetLocalTime" &&
          trace.entries.front().result.writes.size() == 1 &&
          trace.entries.front().result.writes.front().bytes.size() == sizeof(SYSTEMTIME) &&
          std::ranges::all_of(std::span(trace.entries).subspan(2),
                             [](const auto& event) { return event.result.writes.empty(); }),
          "Local time replay trace did not retain exactly the successful SYSTEMTIME writes");
    trace.replay = true;
    const auto replay_clock = std::make_shared<pirates::ManualWin32Clock>(42ms);
    Win32Thunks playback(root, {}, {}, {.clock = replay_clock, .trace = &trace});
    for (const auto& reference : expected) {
        const auto actual = query(playback);
        check(std::memcmp(&actual, &reference, sizeof(actual)) == 0, "GetLocalTime playback changed a recorded timestamp");
    }
    reject(playback);
    check(trace.cursor == trace.entries.size() && replay_clock->elapsed() == 42ms,
          "GetLocalTime playback did not consume the trace without touching its clock");

    const auto stamp = [](const SYSTEMTIME& time) {
        FILETIME result{};
        check(::SystemTimeToFileTime(&time, &result) != FALSE, "GetLocalTime produced an invalid calendar value");
        return (std::uint64_t{result.dwHighDateTime} << 32) | result.dwLowDateTime;
    };
    Win32Thunks live(root);
    SYSTEMTIME before{}, after{};
    ::GetLocalTime(&before);
    const auto current = query(live);
    ::GetLocalTime(&after);
    const auto lower = stamp(before);
    const auto upper = stamp(after);
    const auto actual = stamp(current);
    check(actual >= std::min(lower, upper) && actual <= std::max(lower, upper),
          "Live GetLocalTime fell outside the native local-time bracket");
    std::puts("PASS: GetLocalTime native bracket, exact manual SYSTEMTIME, invalid bounds and replay");
}

void crt71_random_calls(const std::filesystem::path& root) {
    const auto legacy = [](Win32Thunks& runtime, Guest& guest, std::string_view symbol,
                           std::initializer_list<std::uint32_t> args) {
        const auto imports = Win32Thunks::imports();
        const auto entry = std::ranges::find_if(imports, [&](const auto& thunk) {
            return thunk.module == "msvcr71.dll" && thunk.symbol == pirates::Pe32ImportSymbol{symbol};
        });
        check(entry != imports.end(), "MSVCR71 random symbol missing from the PE32 import table");
        return guest.call_import(runtime, std::span(&*entry, 1), symbol, args, false);
    };
    const auto check_sequence = [&](Win32Thunks& runtime, Guest& guest, std::uint32_t seed,
                                    std::uint32_t first, std::uint32_t second) {
        const int original_errno = errno;
        errno = EDOM;
        guest.cpu.last_error = ERROR_BUSY;
        legacy(runtime, guest, "srand", {seed});
        const auto actual_first = legacy(runtime, guest, "rand", {});
        const auto actual_second = legacy(runtime, guest, "rand", {});
        const bool unchanged_errno = errno == EDOM;
        errno = original_errno;
        check(actual_first == first && actual_second == second && unchanged_errno &&
              guest.cpu.last_error == ERROR_BUSY, "MSVCR71 sequence, host errno, or guest LastError differed");
    };

    Win32Thunks runtime(root);
    Guest main;
    check(legacy(runtime, main, "rand", {}) == 41, "MSVCR71 main thread did not start at seed 1");
    check_sequence(runtime, main, 0, 38, 7719);
    check_sequence(runtime, main, 1, 41, 18467);
    check_sequence(runtime, main, UINT32_MAX, 35, 29739);
    main.call(runtime, "srand", {0}, false);
    check(main.call(runtime, "rand", {}, false) == 38, "Could not prepare the separate MSVCRT sequence");

    constexpr std::uint32_t worker_exit = 0x7100;
    runtime.configure_guest_thread_executor([&](std::stop_token, std::uint32_t,
                                                std::uint32_t parameter, std::uint32_t) {
        Guest worker;
        check(legacy(runtime, worker, "rand", {}) == 41, "A new guest worker inherited an old CRT seed");
        if (parameter == 0) {
            check_sequence(runtime, worker, 0, 38, 7719);
            check(worker.call(runtime, "rand", {}, false) == 7719, "MSVCRT ceased to share its process state");
        } else {
            check_sequence(runtime, worker, UINT32_MAX, 35, 29739);
        }
        return worker_exit + parameter;
    }, 2);
    const auto thread_imports = Win32Thunks::guest_thread_imports();
    const auto first = main.call_import(runtime, thread_imports, "CreateThread", {0, 0, 0x401000, 0, 0, 0});
    const auto second = main.call_import(runtime, thread_imports, "CreateThread", {0, 0, 0x401000, 1, 0, 0});
    check(first && second, "Could not create the CRT worker fixtures");
    for (const auto& [handle, expected] : std::array{std::pair{first, worker_exit}, std::pair{second, worker_exit + 1}}) {
        check(main.call(runtime, "WaitForSingleObject", {handle, 5000}) == WAIT_OBJECT_0 &&
              main.call_import(runtime, thread_imports, "GetExitCodeThread", {handle, Guest::data}) == TRUE &&
              main.get(Guest::data) == expected && main.call(runtime, "CloseHandle", {handle}) == TRUE,
              "A guest worker did not return the expected independent CRT sequence");
    }
    check(legacy(runtime, main, "rand", {}) == 3374 && main.call(runtime, "rand", {}, false) == 21238,
          "Guest worker reseeding changed the main MSVCR71 sequence or separated the MSVCRT sequence");

    InMemoryTrace trace;
    Win32Thunks record(root, {}, {}, {.trace = &trace});
    Guest recording_guest;
    check_sequence(record, recording_guest, 0, 38, 7719);
    check(trace.entries.size() == 3 && trace.entries[0].api == "msvcr71.dll!srand" &&
          trace.entries[1].api == "msvcr71.dll!rand" && trace.entries[2].api == "msvcr71.dll!rand",
          "MSVCR71 RNG calls did not use their own trace identities");
    trace.replay = true;
    Win32Thunks playback(root, {}, {}, {.trace = &trace});
    Guest playback_guest;
    check_sequence(playback, playback_guest, 0, 38, 7719);
    check(trace.cursor == trace.entries.size(), "MSVCR71 RNG playback did not consume its trace");
}

void replay_calls(const std::filesystem::path& root) {
    constexpr auto output = Guest::data + 1;
    constexpr auto message = Guest::data + 0x20;
    InMemoryTrace trace;
    const auto record_clock = std::make_shared<pirates::ManualWin32Clock>(7ms);
    Win32Thunks record(root, {}, {}, {.clock = record_clock, .trace = &trace});
    const auto play = [&](Win32Thunks& runtime, Guest& guest) {
        check(guest.call(runtime, "QueryPerformanceCounter", {output}) == TRUE &&
              guest.get(output) == 7'000'000 && guest.get(output + 4) == 0,
              "Replay lost the exact unaligned performance-counter bytes");
        check(guest.call(runtime, "Sleep", {5}) == 0 && guest.call(runtime, "timeGetTime", {}) == 12,
              "Replay lost the timer result after Sleep");
        guest.call(runtime, "srand", {1}, false);
        check(guest.call(runtime, "rand", {}, false) == 41, "MSVCRT rand did not replay the seeded result");
        check(guest.call(runtime, "PostMessageA", {0, WM_KEYDOWN, 'A', 17}) == TRUE &&
              guest.call(runtime, "PeekMessageA", {message, 0, 0, 0, PM_REMOVE}) == TRUE &&
              guest.get(message + 4) == WM_KEYDOWN && guest.get(message + 8) == 'A' &&
              guest.get(message + 12) == 17 && guest.get(message + 16) == 12,
              "Replay lost the input message or its original timestamp");
    };
    Guest recording_guest;
    recording_guest.cpu.last_error = ERROR_BUSY;
    play(record, recording_guest);
    const auto window = recording_guest.call(record, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 100, 100, 0, 0, 0, 0});
    check(record.post_host_window_message(window, {WM_MOUSEMOVE, 0, 0, 0, -77, 24}),
          "Recording did not receive its host cursor sample");
    recording_guest.put(output, 0xffffff9cu);
    recording_guest.put(output + 4, 0);
    recording_guest.put(output + 8, 0);
    recording_guest.put(output + 12, 10);
    check(recording_guest.call(record, "ClipCursor", {output}) == TRUE, "Recording cursor clip failed");
    const auto cursor_queries = [&](Win32Thunks& runtime, Guest& guest) {
        check(guest.call(runtime, "GetCursorPos", {output}) == TRUE && guest.get(output) == 0xffffffb3u &&
              guest.get(output + 4) == 9, "Replay lost the host cursor position");
        check(guest.call(runtime, "GetClipCursor", {output}) == TRUE && guest.get(output) == 0xffffff9cu &&
              guest.get(output + 4) == 0 && guest.get(output + 8) == 0 && guest.get(output + 12) == 10,
              "Replay lost the cursor confinement rectangle");
    };
    cursor_queries(record, recording_guest);
    check(record.post_host_window_message(window, {WM_MOVE, 0, std::bit_cast<std::int32_t>(0xffceff92u),
                                                     0, 0, 0}), "Recording failed to receive a client move");
    const auto convert = [&](Win32Thunks& runtime, Guest& guest) {
        guest.put(output, 20);
        guest.put(output + 4, 20);
        check(guest.call(runtime, "ClientToScreen", {window, output}) == TRUE &&
              guest.get(output) == 0xffffffa6u && guest.get(output + 4) == 0xffffffe2u,
              "Replay lost the signed geometry conversion");
    };
    convert(record, recording_guest);
    check(trace.entries.size() == 10 && trace.entries.front().api == "kernel32.dll!QueryPerformanceCounter" &&
          trace.entries.back().api == "user32.dll!ClientToScreen" &&
          trace.entries.back().args == std::vector<std::uint32_t>{window, output, 20, 20},
          "Trace omitted the original point data or misidentified a thunk call");
    const auto drain_and_quit = [&](Win32Thunks& runtime, Guest& guest) {
        check(guest.call(runtime, "PeekMessageA", {message, 0, 0, 0, PM_REMOVE}) == TRUE &&
              guest.get(message + 4) == WM_MOUSEMOVE &&
              guest.call(runtime, "PeekMessageA", {message, 0, 0, 0, PM_REMOVE}) == TRUE &&
              guest.get(message + 4) == WM_MOVE, "Replay omitted host geometry or pointer input");
        guest.call(runtime, "PostQuitMessage", {27});
        check(guest.call(runtime, "GetMessageA", {message, 0, 0, 0}) == FALSE &&
              guest.get(message + 4) == WM_QUIT && guest.get(message + 8) == 27 &&
              guest.get(message + 16) == 12, "Replay lost the quit message or its retrieval time");
    };
    drain_and_quit(record, recording_guest);

    trace.replay = true;
    const auto playback_clock = std::make_shared<pirates::ManualWin32Clock>(22ms);
    Win32Thunks playback(root, {}, {}, {.clock = playback_clock, .trace = &trace});
    Guest playback_guest;
    play(playback, playback_guest);
    cursor_queries(playback, playback_guest);
    convert(playback, playback_guest);
    drain_and_quit(playback, playback_guest);
    check(playback_clock->elapsed() == 22ms && trace.cursor == trace.entries.size() &&
          playback_guest.cpu.last_error == ERROR_BUSY, "Replay called the live clock or lost LastError");

    trace.cursor = 0;
    trace.corrupt_address = true;
    playback_guest.put(output, 0xdeadbeef);
    try {
        playback_guest.call(playback, "QueryPerformanceCounter", {output});
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).starts_with("Unexpected replay output range") &&
              playback_guest.get(output) == 0xdeadbeef && playback_guest.cpu.esp == Guest::stack,
              "Malformed replay output partially modified the guest");
        return;
    }
    throw std::runtime_error("Replay accepted a redirected guest output");
}


#ifdef PIRATES_TEST_PRESENT_INPUT
void presenter_input(const std::filesystem::path& root) {
    std::optional<X86WindowMessage> dispatched;
    Win32Thunks runtime(root, [&](const X86WindowMessage& event) {
        dispatched = event;
        return 0;
    });
    Guest guest;
    pirates::smoke::Win32Presenter presenter({.input_sink = [&](const pirates::HostWindowMessage& event) {
        runtime.post_primary_host_window_message(event);
    }});
    const auto until = [&](const auto& predicate, const char* failure) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        do {
            presenter.check_failure();
            if (predicate()) {
                return;
            }
            std::this_thread::sleep_for(2ms);
        } while (std::chrono::steady_clock::now() < deadline);
        presenter.check_failure();
        throw std::runtime_error(failure);
    };
    const auto frame = [&](std::uint64_t previous) {
        check(presenter.present({}), "Presenter rejected a frame while the guest window was open");
        until([&] { return presenter.stats().presented > previous; }, "Guest-backed HWND did not present a frame");
    };

    frame(0);
    const auto initial = presenter.stats();
    auto window = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0});
    const auto other = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0});
    check(window && other, "Guest input windows were not created");
    constexpr auto msg = Guest::data + 0x81;
    constexpr auto rect = Guest::data + 1;
    const auto wait_for_size = [&](std::uint32_t kind, std::uint32_t w, std::uint32_t h) {
        until([&] {
            if (!guest.call(runtime, "PeekMessageA", {msg, window, WM_SIZE, WM_SIZE, PM_REMOVE})) {
                return false;
            }
            guest.call(runtime, "DispatchMessageA", {msg});
            check(dispatched && dispatched->window == window && dispatched->message == WM_SIZE,
                  "Native resize was dispatched to the wrong guest window");
            return dispatched->wparam == kind && LOWORD(dispatched->lparam) == w && HIWORD(dispatched->lparam) == h;
        }, "Timed out waiting for the host WM_SIZE in the guest queue");
        check(guest.call(runtime, "GetClientRect", {window, rect}) == TRUE && !guest.get(rect) &&
              !guest.get(rect + 4) && guest.get(rect + 8) == w && guest.get(rect + 12) == h,
              "Guest client geometry diverged from the real Win32 resize");
    };

    wait_for_size(SIZE_RESTORED, initial.width, initial.height);
    check(initial.width != 64 && initial.height != 64, "Presenter startup did not supply real client dimensions");
    presenter.resize(337, 219);
    wait_for_size(SIZE_RESTORED, 337, 219);
    check(guest.call(runtime, "PeekMessageA", {msg, other, WM_SIZE, WM_SIZE, PM_REMOVE}) == FALSE,
          "The host queued primary resize events for a second guest window");
    frame(1);

    const auto clip_rect = [&] {
        check(guest.call(runtime, "GetClipCursor", {rect}) == TRUE, "Cursor clip query failed");
        return std::array{guest.get(rect), guest.get(rect + 4), guest.get(rect + 8), guest.get(rect + 12)};
    };
    const auto desktop = clip_rect();
    const std::array confined{0xffffff9cu, 0xffffffd8u, 80u, 70u};
    for (std::size_t index = 0; index < confined.size(); ++index) {
        guest.put(rect + static_cast<std::uint32_t>(index) * 4, confined[index]);
    }
    check(guest.call(runtime, "ClipCursor", {rect}) == TRUE && clip_rect() == confined,
          "Guest could not set its test cursor clip");
    presenter.minimize();
    wait_for_size(SIZE_MINIMIZED, 0, 0);
    check(clip_rect() == desktop, "Real HWND minimize did not release guest cursor confinement");
    until([&] { return !presenter.stats().drawable; }, "Minimizing did not pause presentation");

    presenter.restore();
    wait_for_size(SIZE_RESTORED, 337, 219);
    frame(2);

    const auto previous_window = window;
    check(guest.call(runtime, "DestroyWindow", {previous_window}) == TRUE,
          "Guest could not destroy the window bound to the presenter");
    window = guest.call(runtime, "CreateWindowExA", {0, 1, 0, 0, 0, 0, 64, 64, 0, 0, 0, 0});
    check(window && window != previous_window, "Replacement guest window creation failed");
    wait_for_size(SIZE_RESTORED, 337, 219);
    presenter.resize(349, 227);
    wait_for_size(SIZE_RESTORED, 349, 227);
    frame(3);

    presenter.close();
    presenter.close();
    until([&] { return presenter.stats().closed; }, "Closing the host window did not stop presentation");
    check(!presenter.present({}), "A closed presenter accepted another frame");
    unsigned closes = 0, quits = 0;
    while (guest.call(runtime, "PeekMessageA", {msg, 0, 0, 0, PM_REMOVE}) == TRUE) {
        if (guest.get(msg + 4) == WM_CLOSE) {
            check(guest.get(msg) == window && quits == 0, "Host close reached the wrong guest window or order");
            guest.call(runtime, "DispatchMessageA", {msg});
            check(dispatched && dispatched->window == window && dispatched->message == WM_CLOSE,
                  "Guest dispatch lost WM_CLOSE");
            ++closes;
        } else if (guest.get(msg + 4) == WM_QUIT) {
            check(guest.get(msg) == 0 && closes == 1, "Host quit did not follow the guest close");
            ++quits;
        }
    }
    check(closes == 1 && quits == 1, "Duplicate or missing guest close and quit messages");
    presenter.finish();
    std::puts("PASS: real HWND resize, minimize, clip release, restore, primary rebinding and guest quit");
}
#endif

} // namespace

int main(int argc, char** argv) {
    try {
        const DataDirectory data;
#ifdef PIRATES_TEST_PRESENT_INPUT
        if (argc == 2 && std::string_view(argv[1]) == "--present-input") {
            presenter_input(data.path);
            return 0;
        }
#endif
        static_cast<void>(argv);
        check(argc == 1, "Unknown Win32 thunk test option");
        std::optional<X86WindowMessage> dispatched;
        Win32Thunks runtime(data.path, [&](const X86WindowMessage& message) {
            dispatched = message;
            return -42;
        });
        Guest guest;
        check_dispatch_frame(runtime, guest);
        file_calls(runtime, data.path);
        file_size_calls(runtime, data.path);
        file_mapping_calls(data.path);
        file_search_calls(runtime, data.path);
        wide_file_calls(runtime, data.path);
        current_directory_calls(data.path);
        special_folder_calls();
        create_directory_calls();
        event_calls(runtime);
        semaphore_calls(runtime, data.path);
        wait_timeout_reports(data.path);
        mutex_calls(runtime);
        dynamic_tls_calls(data.path);
        guest_thread_calls(data.path);
        cooperative_guest_thread_contexts(data.path);
        cooperative_guest_waits(data.path);
        interlocked_decrement_calls(runtime);
        user_language_calls(runtime);
        com_lifetime_calls(runtime, data.path);
        critical_calls(runtime);
        window_calls(runtime, dispatched);
        session_notification_calls(data.path);
        stock_cursor_calls(runtime);
        file_cursor_calls(data.path);
        stock_gdi_calls(runtime);
        adjust_window_rectangle_calls(runtime);
        window_class_calls(data.path);
        cursor_calls(runtime);
        quit_message(data.path);
        blocking_message(data.path);
        primary_host_close(data.path);
        destroy_windows(data.path);
        registry_calls(data.path);
        timing_calls(data.path);
        tick_count_calls(data.path);
        version_info_calls(data.path);
        mouse_keys_calls(data.path);
        date_and_time_format_calls(data.path);
        file_time_conversion_calls(data.path);
        file_time_calls(data.path);
        local_time_calls(data.path);
        crt71_random_calls(data.path);
        replay_calls(data.path);
        std::puts("PASS: x86 thunk ABI, virtual Win32 files, synchronization, messages, registry and timing replay");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Win32 thunk test failed: %s\n", error.what());
        return 1;
    }
}
