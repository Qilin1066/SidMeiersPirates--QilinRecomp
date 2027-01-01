#include "win32_thunks.hpp"
#include "guest_harness.hpp"
#include "win32_d3d9.hpp"
#include "win32_media.hpp"
#include "win32_process_heap.hpp"
#include "win32_resources.hpp"
#include "virtual_registry.hpp"
#include "win32_timing.hpp"
#include "x86_abi.hpp"

#include <windows.h>
#include <windowsx.h>
#include <process.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pirates {
namespace {

constexpr std::uint64_t guest_limit = std::uint64_t{1} << 32;
constexpr std::size_t max_ansi_string = 32768;
constexpr std::size_t guest_msg_size = 28;
constexpr std::size_t guest_cs_size = 24;
constexpr std::size_t guest_window_class_size = 48;
constexpr std::uint32_t first_string_atom = 0xc000;
constexpr std::size_t guest_find_data_size = 320;
constexpr std::uint32_t guest_mouse_keys_size = 28;
constexpr DWORD file_open_read_access = GENERIC_READ | FILE_READ_DATA | FILE_READ_EA | FILE_READ_ATTRIBUTES |
                                        READ_CONTROL | SYNCHRONIZE;
static_assert(sizeof(MOUSEKEYS) == guest_mouse_keys_size);
constexpr std::uint32_t thunk_base = 0xf1000000;
constexpr std::uint32_t thunk_stride = 16;
// Each isolated runtime models one process. Worker IDs occupy the range below it.
constexpr std::uint32_t guest_process_id = 0x7fffffffu;
constexpr std::uint32_t guest_main_thread_id = 0x80000000u;
constexpr std::array module_imports{
    Pe32ImportThunk{"kernel32.dll", std::string_view{"GetModuleHandleA"}, 0xf2a00000u},
};
constexpr std::uint32_t create_thread_address = 0xf2a10000u;
constexpr std::uint32_t thread_exit_code_address = 0xf2a10010u;
constexpr std::uint32_t resume_thread_address = 0xf2a10020u;
constexpr std::array thread_imports{
    Pe32ImportThunk{"kernel32.dll", std::string_view{"CreateThread"}, create_thread_address},
    Pe32ImportThunk{"kernel32.dll", std::string_view{"GetExitCodeThread"}, thread_exit_code_address},
    Pe32ImportThunk{"kernel32.dll", std::string_view{"ResumeThread"}, resume_thread_address},
};
constexpr std::size_t guest_worker_limit = 64;
constexpr std::size_t guest_tls_limit = TLS_MINIMUM_AVAILABLE + 1024; // Base slots plus Win32 expansion slots.

struct ApiError {
    DWORD code;
};

[[noreturn]] void api_error(DWORD code) { throw ApiError{code}; }

enum class Api : std::uint32_t {
    CreateFile, ReadFile, SetFilePointer, CloseHandle, GetLastError,
    CreateEvent, SetEvent, ResetEvent, WaitForSingleObject,
    InitializeCriticalSection, EnterCriticalSection, LeaveCriticalSection, DeleteCriticalSection,
    CreateWindow, PostMessage, PeekMessage, DispatchMessage,
    RegOpenKey, RegQueryValue, RegSetValue, RegCloseKey, QueryPerformanceCounter, QueryPerformanceFrequency, Sleep,
    FindResource, LoadResource, LockResource, SizeofResource, Rand, Srand, RegEnumKey, FindResourceWide, LoadStringAnsi,
    ClipCursor, GetClipCursor, GetCursorPos, PostQuitMessage, GetClientRect, ClientToScreen, ScreenToClient, GetMessage, DestroyWindow,
    GetFileAttributes, FindFirst, FindNext, FindClose,
    CreateFileWide, WriteFile,
    CreateSemaphore, ReleaseSemaphore, WaitForMultipleObjects,
    CreateMutex, ReleaseMutex, GetSystemTimeAsFileTime, GetCurrentProcessId, GetCurrentThreadId, GetTickCount, GetVersionExAnsi,
    SystemParametersInfoAnsi, TlsAlloc, TlsGetValue, TlsSetValue, TlsFree, GetFileTime, FileTimeToLocal, FileTimeToSystem,
    GetDateFormatAnsi, GetTimeFormatAnsi, SetCurrentDirectoryAnsi, GetSpecialFolderPathAnsi, CreateDirectoryAnsi,
    GetCurrentDirectoryAnsi, LoadCursorAnsi, GetStockObject, RegisterClassExAnsi, AdjustWindowRectEx,
    RegisterSessionNotification, UnregisterSessionNotification, Rand71, Srand71, GetFileSize,
    CreateFileMappingAnsi, MapFileView, UnmapFileView, LoadCursorFromFileAnsi, GetCursor, SetCursor,
    InterlockedDecrement, GetUserDefaultLangId, GetLocalTime, CoInitialize, CoUninitialize,
    RegOpenKeyAnsi, GetSystemTime, SetClassLongAnsi
};

struct Definition {
    const char* module;
    const char* name;
    std::size_t arity;
    std::uint32_t failure;
    bool caller_cleanup{};
};

constexpr std::array definitions{
    Definition{"kernel32.dll", "CreateFileA", 7, 0xffffffffu},
    Definition{"kernel32.dll", "ReadFile", 5, 0},
    Definition{"kernel32.dll", "SetFilePointer", 4, INVALID_SET_FILE_POINTER},
    Definition{"kernel32.dll", "CloseHandle", 1, 0},
    Definition{"kernel32.dll", "GetLastError", 0, 0},
    Definition{"kernel32.dll", "CreateEventA", 4, 0},
    Definition{"kernel32.dll", "SetEvent", 1, 0},
    Definition{"kernel32.dll", "ResetEvent", 1, 0},
    Definition{"kernel32.dll", "WaitForSingleObject", 2, WAIT_FAILED},
    Definition{"kernel32.dll", "InitializeCriticalSection", 1, 0},
    Definition{"kernel32.dll", "EnterCriticalSection", 1, 0},
    Definition{"kernel32.dll", "LeaveCriticalSection", 1, 0},
    Definition{"kernel32.dll", "DeleteCriticalSection", 1, 0},
    Definition{"user32.dll", "CreateWindowExA", 12, 0},
    Definition{"user32.dll", "PostMessageA", 4, 0},
    Definition{"user32.dll", "PeekMessageA", 5, 0},
    Definition{"user32.dll", "DispatchMessageA", 1, 0},
    Definition{"advapi32.dll", "RegOpenKeyExA", 5, ERROR_NOACCESS},
    Definition{"advapi32.dll", "RegQueryValueExA", 6, ERROR_NOACCESS},
    Definition{"advapi32.dll", "RegSetValueExA", 6, ERROR_NOACCESS},
    Definition{"advapi32.dll", "RegCloseKey", 1, ERROR_NOACCESS},
    Definition{"kernel32.dll", "QueryPerformanceCounter", 1, 0},
    Definition{"kernel32.dll", "QueryPerformanceFrequency", 1, 0},
    Definition{"kernel32.dll", "Sleep", 1, 0},
    Definition{"kernel32.dll", "FindResourceA", 3, 0},
    Definition{"kernel32.dll", "LoadResource", 2, 0},
    Definition{"kernel32.dll", "LockResource", 1, 0},
    Definition{"kernel32.dll", "SizeofResource", 2, 0},
    Definition{"msvcrt.dll", "rand", 0, 0, true},
    Definition{"msvcrt.dll", "srand", 1, 0, true},
    Definition{"advapi32.dll", "RegEnumKeyExA", 8, ERROR_NOACCESS},
    Definition{"kernel32.dll", "FindResourceW", 3, 0},
    Definition{"user32.dll", "LoadStringA", 4, 0},
    Definition{"user32.dll", "ClipCursor", 1, 0},
    Definition{"user32.dll", "GetClipCursor", 1, 0},
    Definition{"user32.dll", "GetCursorPos", 1, 0},
    Definition{"user32.dll", "PostQuitMessage", 1, 0},
    Definition{"user32.dll", "GetClientRect", 2, 0},
    Definition{"user32.dll", "ClientToScreen", 2, 0},
    Definition{"user32.dll", "ScreenToClient", 2, 0},
    Definition{"user32.dll", "GetMessageA", 4, 0xffffffffu},
    Definition{"user32.dll", "DestroyWindow", 1, 0},
    Definition{"kernel32.dll", "GetFileAttributesA", 1, INVALID_FILE_ATTRIBUTES},
    Definition{"kernel32.dll", "FindFirstFileA", 2, 0xffffffffu},
    Definition{"kernel32.dll", "FindNextFileA", 2, FALSE},
    Definition{"kernel32.dll", "FindClose", 1, FALSE},
    Definition{"kernel32.dll", "CreateFileW", 7, 0xffffffffu},
    Definition{"kernel32.dll", "WriteFile", 5, FALSE},
    Definition{"kernel32.dll", "CreateSemaphoreA", 4, 0},
    Definition{"kernel32.dll", "ReleaseSemaphore", 3, FALSE},
    Definition{"kernel32.dll", "WaitForMultipleObjects", 4, WAIT_FAILED},
    Definition{"kernel32.dll", "CreateMutexA", 3, 0},
    Definition{"kernel32.dll", "ReleaseMutex", 1, FALSE},
    Definition{"kernel32.dll", "GetSystemTimeAsFileTime", 1, ERROR_NOACCESS},
    Definition{"kernel32.dll", "GetCurrentProcessId", 0, 0},
    Definition{"kernel32.dll", "GetCurrentThreadId", 0, 0},
    Definition{"kernel32.dll", "GetTickCount", 0, 0},
    Definition{"kernel32.dll", "GetVersionExA", 1, FALSE},
    Definition{"user32.dll", "SystemParametersInfoA", 4, FALSE},
    Definition{"kernel32.dll", "TlsAlloc", 0, TLS_OUT_OF_INDEXES},
    Definition{"kernel32.dll", "TlsGetValue", 1, 0},
    Definition{"kernel32.dll", "TlsSetValue", 2, FALSE},
    Definition{"kernel32.dll", "TlsFree", 1, FALSE},
    Definition{"kernel32.dll", "GetFileTime", 4, FALSE},
    Definition{"kernel32.dll", "FileTimeToLocalFileTime", 2, FALSE},
    Definition{"kernel32.dll", "FileTimeToSystemTime", 2, FALSE},
    Definition{"kernel32.dll", "GetDateFormatA", 6, 0},
    Definition{"kernel32.dll", "GetTimeFormatA", 6, 0},
    Definition{"kernel32.dll", "SetCurrentDirectoryA", 1, FALSE},
    Definition{"shell32.dll", "SHGetSpecialFolderPathA", 4, FALSE},
    Definition{"kernel32.dll", "CreateDirectoryA", 2, FALSE},
    Definition{"kernel32.dll", "GetCurrentDirectoryA", 2, 0},
    Definition{"user32.dll", "LoadCursorA", 2, 0},
    Definition{"gdi32.dll", "GetStockObject", 1, 0},
    Definition{"user32.dll", "RegisterClassExA", 1, 0},
    Definition{"user32.dll", "AdjustWindowRectEx", 4, FALSE},
    Definition{"wtsapi32.dll", "WTSRegisterSessionNotification", 2, FALSE},
    Definition{"wtsapi32.dll", "WTSUnRegisterSessionNotification", 1, FALSE},
    Definition{"msvcr71.dll", "rand", 0, 0, true},
    Definition{"msvcr71.dll", "srand", 1, 0, true},
    Definition{"kernel32.dll", "GetFileSize", 2, INVALID_FILE_SIZE},
    Definition{"kernel32.dll", "CreateFileMappingA", 6, 0},
    Definition{"kernel32.dll", "MapViewOfFile", 5, 0},
    Definition{"kernel32.dll", "UnmapViewOfFile", 1, FALSE},
    Definition{"user32.dll", "LoadCursorFromFileA", 1, 0},
    Definition{"user32.dll", "GetCursor", 0, 0},
    Definition{"user32.dll", "SetCursor", 1, 0},
    Definition{"kernel32.dll", "InterlockedDecrement", 1, 0},
    Definition{"kernel32.dll", "GetUserDefaultLangID", 0, 0},
    Definition{"kernel32.dll", "GetLocalTime", 1, ERROR_NOACCESS},
    Definition{"ole32.dll", "CoInitialize", 1, static_cast<std::uint32_t>(E_INVALIDARG)},
    Definition{"ole32.dll", "CoUninitialize", 0, 0},
    Definition{"advapi32.dll", "RegOpenKeyA", 3, ERROR_NOACCESS},
    Definition{"kernel32.dll", "GetSystemTime", 1, ERROR_NOACCESS},
    Definition{"user32.dll", "SetClassLongA", 3, 0},
};
constexpr auto first_mapping_api = static_cast<std::size_t>(Api::CreateFileMappingAnsi);
constexpr auto end_mapping_api = static_cast<std::size_t>(Api::UnmapFileView) + 1;
static_assert(definitions.size() == static_cast<std::size_t>(Api::SetClassLongAnsi) + 1);

bool is_mapping_api(std::size_t index) noexcept {
    return index >= first_mapping_api && index < end_mapping_api;
}

constexpr std::uint32_t first_file_cursor = 0xf2f00000u;
constexpr std::uint32_t end_file_cursor = 0xf3000000u;
constexpr std::uint32_t stock_cursor_token_base = 0xf2c00000u;
// Predefined IDC ordinals, including IDC_SIZE and IDC_ICON for native failure parity.
constexpr std::array stock_cursors{
    32512u, 32513u, 32514u, 32515u, 32516u, // Arrow, I-beam, wait, cross, up arrow.
    32640u, 32641u, 32642u, 32643u, 32644u, 32645u, 32646u, // Obsolete IDs and resize cursors.
    32648u, 32649u, 32650u, 32651u, 32671u, 32672u, // No, hand, app starting, help, pin, person.
};

constexpr auto import_table = [] {
    std::array<Pe32ImportThunk, definitions.size()> entries{};
    for (std::uint32_t index = 0; index < entries.size(); ++index) {
        entries[index] = {definitions[index].module, std::string_view(definitions[index].name),
                          thunk_base + index * thunk_stride};
    }
    return entries;
}();

std::optional<std::uint32_t> api_index(std::uint32_t address) noexcept {
    if (address < thunk_base) {
        return std::nullopt;
    }
    const auto offset = address - thunk_base;
    const auto index = offset / thunk_stride;
    if (offset % thunk_stride || index >= definitions.size()) {
        return std::nullopt;
    }
    return index;
}

std::string_view trace_api(Api api) {
    switch (api) {
    case Api::PostMessage: return "user32.dll!PostMessageA";
    case Api::PostQuitMessage: return "user32.dll!PostQuitMessage";
    case Api::PeekMessage: return "user32.dll!PeekMessageA";
    case Api::GetMessage: return "user32.dll!GetMessageA";
    case Api::GetClipCursor: return "user32.dll!GetClipCursor";
    case Api::GetCursorPos: return "user32.dll!GetCursorPos";
    case Api::GetClientRect: return "user32.dll!GetClientRect";
    case Api::ClientToScreen: return "user32.dll!ClientToScreen";
    case Api::ScreenToClient: return "user32.dll!ScreenToClient";
    case Api::QueryPerformanceCounter: return "kernel32.dll!QueryPerformanceCounter";
    case Api::QueryPerformanceFrequency: return "kernel32.dll!QueryPerformanceFrequency";
    case Api::GetSystemTimeAsFileTime: return "kernel32.dll!GetSystemTimeAsFileTime";
    case Api::GetLocalTime: return "kernel32.dll!GetLocalTime";
    case Api::GetSystemTime: return "kernel32.dll!GetSystemTime";
    case Api::GetTickCount: return "kernel32.dll!GetTickCount";
    case Api::GetVersionExAnsi: return "kernel32.dll!GetVersionExA";
    case Api::SystemParametersInfoAnsi: return "user32.dll!SystemParametersInfoA";
    case Api::Sleep: return "kernel32.dll!Sleep";
    case Api::Rand: return "msvcrt.dll!rand";
    case Api::Srand: return "msvcrt.dll!srand";
    case Api::Rand71: return "msvcr71.dll!rand";
    case Api::Srand71: return "msvcr71.dll!srand";
    default: return {};
    }
}

static_assert(sizeof(OSVERSIONINFOA) == 148 && sizeof(OSVERSIONINFOEXA) == 156);

bool valid_ansi_version_size(std::uint32_t size) noexcept {
    return size == sizeof(OSVERSIONINFOA) || size == sizeof(OSVERSIONINFOEXA);
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996) // Preserve the guest's legacy manifest-aware Windows API.
#endif
BOOL query_ansi_os_version(OSVERSIONINFOEXA& info) {
    return ::GetVersionExA(reinterpret_cast<OSVERSIONINFOA*>(&info));
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

SYSTEMTIME local_system_time(std::uint64_t ticks) {
    const FILETIME stamp{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
    SYSTEMTIME utc{};
    SYSTEMTIME local{};
    if (!::FileTimeToSystemTime(&stamp, &utc) || !::SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        api_error(GetLastError());
    }
    return local;
}

std::optional<x86_abi::TraceOutput> trace_output(Api api, std::span<const std::uint32_t> args,
                                                 std::uint32_t eax) {
    if (api == Api::GetMessage && (eax == TRUE || eax == FALSE)) {
        return x86_abi::TraceOutput{args[0], guest_msg_size};
    }
    if (api == Api::GetSystemTimeAsFileTime && eax == 0) {
        return x86_abi::TraceOutput{args[0], sizeof(std::uint64_t)};
    }
    if ((api == Api::GetLocalTime || api == Api::GetSystemTime) && eax == 0) {
        return x86_abi::TraceOutput{args[0], sizeof(SYSTEMTIME)};
    }
    if (eax == TRUE) {
        if (api == Api::GetVersionExAnsi) {
            if (args.size() != 2 || !valid_ansi_version_size(args[1])) {
                throw std::runtime_error("Unexpected GetVersionExA size in trace");
            }
            return x86_abi::TraceOutput{args[0], args[1]};
        }
        if (api == Api::SystemParametersInfoAnsi) {
            if (args.size() != 5 || args[0] != SPI_GETMOUSEKEYS || args[1] != guest_mouse_keys_size ||
                args[4] != guest_mouse_keys_size) {
                throw std::runtime_error("Unexpected SystemParametersInfoA MouseKeys query in trace");
            }
            return x86_abi::TraceOutput{args[2], guest_mouse_keys_size};
        }
        if (api == Api::PeekMessage) {
            return x86_abi::TraceOutput{args[0], guest_msg_size};
        }
        if (api == Api::QueryPerformanceCounter || api == Api::QueryPerformanceFrequency) {
            return x86_abi::TraceOutput{args[0], sizeof(std::uint64_t)};
        }
        if (api == Api::GetClipCursor || api == Api::GetCursorPos) {
            return x86_abi::TraceOutput{args[0], api == Api::GetClipCursor ? 16u : 8u};
        }
        if (api == Api::GetClientRect || api == Api::ClientToScreen || api == Api::ScreenToClient) {
            return x86_abi::TraceOutput{args[1], api == Api::GetClientRect ? 16u : 8u};
        }
    }
    return std::nullopt;
}

using x86_abi::read32;
using x86_abi::write32;

SECURITY_ATTRIBUTES read_security(const X86Memory& memory, std::uint32_t address) {
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    if (address) {
        const auto fields = memory.read(address, 12);
        if (read32(fields) != 12) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        if (read32(fields, 4) || read32(fields, 8)) {
            api_error(ERROR_NOT_SUPPORTED);
        }
    }
    return attributes;
}

std::wstring widen(std::string_view name) {
    if (name.empty()) {
        return {};
    }
    const auto chars = static_cast<int>(name.size());
    const auto size = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, name.data(), chars, nullptr, 0);
    if (size == 0) {
        api_error(GetLastError());
    }
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, name.data(), chars, result.data(), size)) {
        api_error(GetLastError());
    }
    return result;
}

Win32ResourceIdentifier resource_identifier(const X86Memory& memory, std::uint32_t value,
                                            bool wide, std::wstring& storage) {
    if (value <= UINT16_MAX) {
        return static_cast<std::uint16_t>(value);
    }
    storage = wide ? memory.wide_string(value) : widen(memory.string(value));
    const auto name = std::wstring_view(storage);
    if (name.starts_with(L'#')) {
        if (name.size() == 1) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        std::uint32_t identifier = 0;
        for (const auto digit : name.substr(1)) {
            if (digit < L'0' || digit > L'9') {
                api_error(ERROR_INVALID_PARAMETER);
            }
            identifier = 10 * identifier + static_cast<std::uint32_t>(digit - L'0');
            if (identifier > UINT16_MAX) {
                api_error(ERROR_INVALID_PARAMETER);
            }
        }
        return static_cast<std::uint16_t>(identifier);
    }
    return name;
}

std::string bounded_ansi(std::wstring_view value, std::size_t limit) {
    std::string result;
    result.reserve(std::min(limit, value.size()));
    while (!value.empty() && result.size() < limit) {
        const bool pair = value.size() >= 2 && IS_HIGH_SURROGATE(value[0]) && IS_LOW_SURROGATE(value[1]);
        const int units = pair ? 2 : 1;
        char encoded[8];
        const auto size = WideCharToMultiByte(CP_ACP, 0, value.data(), units, encoded, sizeof(encoded),
                                             nullptr, nullptr);
        if (!size) {
            api_error(GetLastError());
        }
        if (static_cast<std::size_t>(size) > limit - result.size()) {
            break;
        }
        result.append(encoded, static_cast<std::size_t>(size));
        value.remove_prefix(static_cast<std::size_t>(units));
    }
    return result;
}

struct CloseNative {
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};
using NativeHandle = std::unique_ptr<void, CloseNative>;

struct UnmapNativeView {
    void operator()(const std::byte* view) const noexcept { ::UnmapViewOfFile(view); }
};

NativeHandle checked_handle(HANDLE handle) {
    if (handle == INVALID_HANDLE_VALUE || handle == nullptr) {
        api_error(GetLastError());
    }
    return NativeHandle(handle);
}

void require_regular_file(HANDLE handle) {
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info))) {
        api_error(GetLastError());
    }
    if (info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
        api_error(ERROR_ACCESS_DENIED);
    }
}

struct CloseSearch {
    void operator()(void* handle) const noexcept { FindClose(handle); }
};
using SearchHandle = std::unique_ptr<void, CloseSearch>;

bool equal_ordinal(std::wstring_view left, std::wstring_view right) {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool invalid_component(std::wstring_view component) {
    if (component.empty() || component == L".." || component.back() == L'.' || component.back() == L' ' ||
        component.find_first_of(L"<>:\"|?*") != std::wstring_view::npos ||
        std::ranges::any_of(component, [](wchar_t character) { return character < L' '; })) {
        return true;
    }
    const auto stem = component.substr(0, component.find(L'.'));
    constexpr std::array devices{L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
    if (std::ranges::any_of(devices, [&](const auto* name) { return equal_ordinal(stem, name); })) {
        return true;
    }
    return stem.size() == 4 &&
           (equal_ordinal(stem.substr(0, 3), L"COM") || equal_ordinal(stem.substr(0, 3), L"LPT")) &&
           std::wstring_view(L"123456789\u00b9\u00b2\u00b3").find(stem.back()) != std::wstring_view::npos;
}

NativeHandle pin_directory(const std::filesystem::path& path, DWORD not_directory = ERROR_ACCESS_DENIED) {
    auto handle = checked_handle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
                                             nullptr, OPEN_EXISTING,
                                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &info, sizeof(info))) {
        api_error(GetLastError());
    }
    if (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        api_error(ERROR_ACCESS_DENIED);
    }
    if (!(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        api_error(not_directory);
    }
    return handle;
}

std::optional<std::wstring> lookup_component(const std::filesystem::path& directory, std::wstring_view component) {
    const auto search = directory / L"*";
    WIN32_FIND_DATAW entry{};
    const auto first = FindFirstFileW(search.c_str(), &entry);
    if (first == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) {
            return std::nullopt;
        }
        api_error(GetLastError());
    }
    const SearchHandle handle(first);
    std::optional<std::wstring> matched;
    do {
        if (equal_ordinal(entry.cFileName, component)) {
            if (matched) {
                api_error(ERROR_DUP_NAME);
            }
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                api_error(ERROR_ACCESS_DENIED);
            }
            matched = entry.cFileName;
        }
    } while (FindNextFileW(handle.get(), &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) {
        api_error(GetLastError());
    }
    return matched;
}

struct VirtualPath {
    std::filesystem::path path;
    std::vector<NativeHandle> parents;
};

enum class PathPurpose { access, search, directory, create_directory };

VirtualPath virtual_path(const std::filesystem::path& root, std::wstring name,
                         std::wstring_view current_directory, PathPurpose purpose = PathPurpose::access) {
    std::ranges::replace(name, L'/', L'\\');
    const bool create_directory = purpose == PathPurpose::create_directory;
    const bool existing_directory = purpose == PathPurpose::directory;
    const bool directory = create_directory || existing_directory;
    if (create_directory && name.empty()) {
        api_error(ERROR_PATH_NOT_FOUND);
    }
    if (name.empty() || name.starts_with(L"\\\\") || (!directory && name.back() == L'\\')) {
        api_error(ERROR_INVALID_NAME);
    }
    // A rooted DOS path selects the same virtual root regardless of the guest drive letter.
    if (name.size() >= 3 && name[1] == L':' && name[2] == L'\\' &&
        ((name[0] >= L'A' && name[0] <= L'Z') || (name[0] >= L'a' && name[0] <= L'z'))) {
        name.erase(0, 3);
    } else if (name.front() == L'\\') {
        name.erase(0, 1);
    } else if (!current_directory.empty()) {
        name.insert(0, 1, L'\\');
        name.insert(0, current_directory);
    }
    if (directory && !name.empty() && name.back() == L'\\') {
        name.pop_back();
    }

    VirtualPath result{root, {}};
    result.parents.push_back(pin_directory(root));
    if (directory && name.empty()) {
        if (create_directory) {
            api_error(ERROR_ALREADY_EXISTS);
        }
        return result;
    }
    for (std::size_t offset = 0;;) {
        const auto separator = name.find(L'\\', offset);
        const auto last = separator == std::wstring::npos;
        const auto component = std::wstring_view(name).substr(offset, last ? separator : separator - offset);
        if (last && purpose == PathPurpose::search && component.find_first_of(L"*?") != std::wstring_view::npos) {
            // The host implements DOS wildcard matching. Only the leaf can be a pattern.
            if (component.back() == L' ' || component.find_first_of(L"<>:\\\"|") != std::wstring_view::npos ||
                std::ranges::any_of(component, [](wchar_t character) { return character < L' '; })) {
                api_error(ERROR_INVALID_NAME);
            }
            result.path /= std::wstring(component);
            return result;
        }
        if (component != L"." || (last && !directory)) {
            if (invalid_component(component)) {
                api_error(ERROR_INVALID_NAME);
            }
            const auto matched = lookup_component(result.path, component);
            if (!matched && !last) {
                api_error(ERROR_PATH_NOT_FOUND);
            }
            if (!matched && (purpose == PathPurpose::search || existing_directory)) {
                api_error(ERROR_FILE_NOT_FOUND);
            }
            if (matched && last && create_directory) {
                api_error(ERROR_ALREADY_EXISTS);
            }
            result.path /= matched ? *matched : std::wstring(component);
            if (!last || existing_directory) {
                const DWORD not_directory = directory ? (last ? ERROR_DIRECTORY : ERROR_PATH_NOT_FOUND) : ERROR_ACCESS_DENIED;
                result.parents.push_back(pin_directory(result.path, not_directory));
            }
        }
        if (last) {
            if (create_directory && component == L".") {
                api_error(ERROR_ALREADY_EXISTS);
            }
            return result;
        }
        offset = separator + 1;
    }
}

struct DirectorySearch {
    std::vector<NativeHandle> directories;
    SearchHandle handle;
};

void skip_hidden_search_entries(HANDLE search, WIN32_FIND_DATAW& entry, DWORD end_error) {
    while ((entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || invalid_component(entry.cFileName)) {
        if (!FindNextFileW(search, &entry)) {
            const auto error = GetLastError();
            api_error(error == ERROR_NO_MORE_FILES ? end_error : error);
        }
    }
}

void write_find_data(std::span<std::byte> output, const WIN32_FIND_DATAW& entry) {
    std::array<std::byte, guest_find_data_size> record{};
    write32(record, 0, entry.dwFileAttributes);
    write32(record, 4, entry.ftCreationTime.dwLowDateTime);
    write32(record, 8, entry.ftCreationTime.dwHighDateTime);
    write32(record, 12, entry.ftLastAccessTime.dwLowDateTime);
    write32(record, 16, entry.ftLastAccessTime.dwHighDateTime);
    write32(record, 20, entry.ftLastWriteTime.dwLowDateTime);
    write32(record, 24, entry.ftLastWriteTime.dwHighDateTime);
    write32(record, 28, entry.nFileSizeHigh);
    write32(record, 32, entry.nFileSizeLow);
    // Reserved fields and alignment padding stay zero.
    auto* bytes = reinterpret_cast<char*>(record.data());
    if (!WideCharToMultiByte(CP_ACP, 0, entry.cFileName, -1, bytes + 44, 260, nullptr, nullptr) ||
        !WideCharToMultiByte(CP_ACP, 0, entry.cAlternateFileName, -1, bytes + 304, 14, nullptr, nullptr)) {
        api_error(GetLastError());
    }
    std::ranges::copy(record, output.begin());
}

enum class HandleType { file, event, semaphore, mutex, thread, file_mapping };

class SuspendedThreadStart {
public:
    bool wait(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        return changed_.wait(lock, stop, [this] { return resumed_; }) && !stop.stop_requested();
    }

    std::uint32_t resume() {
        const std::lock_guard lock(mutex_);
        if (std::exchange(resumed_, true)) {
            return 0;
        }
        changed_.notify_one();
        return 1;
    }

private:
    std::mutex mutex_;
    std::condition_variable_any changed_;
    bool resumed_{};
};

struct Object {
    HandleType type;
    NativeHandle handle;
    std::uint64_t mapping_size{};
    bool file_read_only{};
    std::shared_ptr<SuspendedThreadStart> suspended_start{};
    // Headless guest threads share one host thread, so their mutex ownership lives here.
    std::uint32_t mutex_owner{};
    std::uint32_t mutex_depth{};
    bool mutex_abandoned{};
};

struct GuestTlsValue {
    std::uint64_t generation{};
    std::uint32_t value{};
};

using GuestTlsValues = std::array<GuestTlsValue, guest_tls_limit>;

struct GuestThreadLocalState {
    const void* owner;
    std::uint32_t id;
    GuestTlsValues tls_values{};
    std::uint32_t crt71_random_state = 1;
    std::uint32_t cursor_handle{};
    std::uint32_t com_initializations{};
};

thread_local GuestThreadLocalState* active_guest_thread = nullptr;

class ScopedGuestThread {
public:
    explicit ScopedGuestThread(GuestThreadLocalState& state) noexcept
        : previous_(std::exchange(active_guest_thread, &state)) {}
    ~ScopedGuestThread() { active_guest_thread = previous_; }
    ScopedGuestThread(const ScopedGuestThread&) = delete;
    ScopedGuestThread& operator=(const ScopedGuestThread&) = delete;

private:
    GuestThreadLocalState* previous_;
};

struct GuestThreadStart {
    GuestThreadLocalState local;
    std::shared_ptr<const Win32Thunks::GuestThreadExecutor> executor;
    std::stop_token stop;
    std::uint32_t entry;
    std::uint32_t parameter;
    std::shared_ptr<SuspendedThreadStart> suspended_start;
};

unsigned __stdcall run_guest_thread(void* context) noexcept {
    const std::unique_ptr<GuestThreadStart> start(static_cast<GuestThreadStart*>(context));
    const ScopedGuestThread scope(start->local);
    // A failing executor ends this worker and still signals its waitable handle.
    std::uint32_t exit_code = ERROR_UNHANDLED_EXCEPTION;
    try {
        exit_code = !start->suspended_start || start->suspended_start->wait(start->stop)
            ? (*start->executor)(start->stop, start->entry, start->parameter, start->local.id)
            : ERROR_CANCELLED;
    } catch (...) {
    }
    return exit_code;
}

struct CriticalSection {
    // Cooperative guest threads share a host thread. Hosted workers each have their own.
    struct Owner {
        std::thread::id host;
        std::uint32_t guest{};
        bool operator==(const Owner&) const = default;
    };
    std::condition_variable available;
    Owner owner;
    std::uint32_t depth{};
    std::size_t waiters{};
};

void serialize_message(std::span<std::byte> bytes, const X86WindowMessage& message) {
    write32(bytes, 0, message.window);
    write32(bytes, 4, message.message);
    write32(bytes, 8, message.wparam);
    write32(bytes, 12, std::bit_cast<std::uint32_t>(message.lparam));
    write32(bytes, 16, message.time);
    write32(bytes, 20, std::bit_cast<std::uint32_t>(message.x));
    write32(bytes, 24, std::bit_cast<std::uint32_t>(message.y));
}

X86WindowMessage deserialize_message(std::span<const std::byte> bytes) {
    return {read32(bytes, 0), read32(bytes, 4), read32(bytes, 8),
            std::bit_cast<std::int32_t>(read32(bytes, 12)), read32(bytes, 16),
            std::bit_cast<std::int32_t>(read32(bytes, 20)), std::bit_cast<std::int32_t>(read32(bytes, 24))};
}

} // namespace

X86Memory::X86Memory(std::span<const X86MemoryRegion> regions) : regions_(regions) {
    std::uint64_t end = 1;
    for (const auto& region : regions_) {
        if (region.address < end || region.bytes.empty() || region.bytes.size() > guest_limit - region.address) {
            throw std::invalid_argument("Guest regions must be nonempty, sorted and nonoverlapping");
        }
        end = std::uint64_t{region.address} + region.bytes.size();
    }
}

X86Memory::X86Memory(std::span<const X86MemoryRegion> regions, const std::vector<X86MemoryRegion>& file_views)
    : X86Memory(regions) {
    file_views_ = &file_views;
}

const X86MemoryRegion& X86Memory::region_at(X86FaultAccess access) const {
    const auto address = access.address;
    const auto lookup = [address](std::span<const X86MemoryRegion> regions) -> const X86MemoryRegion* {
        const auto after = std::ranges::upper_bound(regions, address, {}, &X86MemoryRegion::address);
        if (after == regions.begin() || address - (after - 1)->address >= (after - 1)->bytes.size()) {
            return nullptr;
        }
        return &*(after - 1);
    };
    if (const auto* region = lookup(regions_)) {
        return *region;
    }
    if (file_views_) {
        if (const auto* region = lookup(*file_views_)) {
            return *region;
        }
    }
    throw X86MemoryFault("Unmapped guest pointer", access);
}

std::span<const std::byte> X86Memory::read(std::uint32_t address, std::size_t size) const {
    const X86FaultAccess access{X86MemoryAccess::read, address, size};
    const auto& region = region_at(access);
    const auto offset = address - region.address;
    if (size > region.bytes.size() - offset) {
        throw X86MemoryFault("Guest read crosses a memory region boundary", access);
    }
    return region.bytes.subspan(offset, size);
}

std::span<std::byte> X86Memory::write(std::uint32_t address, std::size_t size) const {
    const X86FaultAccess access{X86MemoryAccess::write, address, size};
    const auto& region = region_at(access);
    const auto offset = address - region.address;
    if (!region.writable || size > region.bytes.size() - offset) {
        throw X86MemoryFault("Guest write targets protected or unmapped memory", access);
    }
    return region.bytes.subspan(offset, size);
}

static std::string_view terminated_text(const X86MemoryRegion& region, std::uint32_t address, std::size_t maximum) {
    const auto bytes = region.bytes.subspan(address - region.address);
    const auto* first = reinterpret_cast<const char*>(bytes.data());
    const auto limit = std::min(bytes.size(), maximum);
    const auto* last = static_cast<const char*>(std::memchr(first, 0, limit));
    if (!last) {
        throw X86MemoryFault("Unterminated or oversized guest ANSI string", {X86MemoryAccess::string, address, limit});
    }
    return {first, static_cast<std::size_t>(last - first)};
}

std::string_view X86Memory::string(std::uint32_t address) const {
    return terminated_text(region_at({X86MemoryAccess::string, address, 1}), address, max_ansi_string);
}

std::string_view X86Memory::text(std::uint32_t address) const {
    return terminated_text(region_at({X86MemoryAccess::string, address, 1}), address, SIZE_MAX);
}

std::wstring X86Memory::wide_string(std::uint32_t address) const {
    static_assert(sizeof(wchar_t) == 2);
    const X86FaultAccess access{X86MemoryAccess::string, address, sizeof(wchar_t)};
    const auto& region = region_at(access);
    const auto bytes = region.bytes.subspan(address - region.address);
    const auto limit = std::min(bytes.size() / sizeof(wchar_t), std::size_t{UINT16_MAX} + 1);
    std::wstring output;
    for (std::size_t index = 0; index < limit; ++index) {
        wchar_t value;
        std::memcpy(&value, bytes.data() + index * sizeof(value), sizeof(value));
        if (!value) {
            return output;
        }
        output.push_back(value);
    }
    throw X86MemoryFault("Unterminated or oversized guest UTF-16 string",
                         {access.operation, address, limit * sizeof(wchar_t)});
}

class Win32Thunks::Impl {
public:
    Impl(const std::filesystem::path& data_directory, MessageHandler handler, std::shared_ptr<Win32Media> media,
          Win32ThunkOptions options)
        : root_(std::filesystem::canonical(data_directory)), handler_(std::move(handler)), media_(std::move(media)),
          d3d9_(std::move(options.d3d9)),
          registry_(options.registry_file.empty() ? std::filesystem::path{} : root_ / options.registry_file),
          timing_(std::move(options.clock)), headless_diagnostics_(options.headless_diagnostics),
          resources_(std::move(options.resources)), trace_(options.trace) {
        const auto root = root_.native();
        if (!std::filesystem::is_directory(root_) || root.size() < 3 || root[1] != L':' || root[2] != L'\\') {
            throw std::invalid_argument("Win32 thunks require a local drive data directory");
        }
        root_ = std::filesystem::path(L"\\\\?\\" + root);
    }

    std::uint32_t call(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread,
                       const X86Memory& memory);

    bool post_host_window_message(std::uint32_t guest_window, const HostWindowMessage& message);
    bool owns_live_top_level_window(std::uint32_t guest_window);
    void post_primary_host_window_message(const HostWindowMessage& message);
    std::optional<PrimaryWindow> primary_window();
    bool thread_message_pending();
    void post_translated_message(const X86WindowMessage& message);
    std::optional<bool> exchange_window_visibility(std::uint32_t guest_window, bool visible);
    bool has_live_window();
    std::optional<WindowDispatch> plan_window_dispatch(std::uint32_t message_address, const X86Memory& memory);

    Win32Trace* trace() const noexcept { return trace_; }

    bool com_initialized() {
        const std::lock_guard lock(mutex_);
        return com_initializations() != 0;
    }

    void configure_process_heap(std::uint32_t guest_base, std::span<std::byte> arena) {
        if (heap_) {
            throw std::logic_error("The guest process heap has already been configured");
        }
        heap_ = std::make_unique<Win32ProcessHeap>(arena, guest_base);
    }

    void configure_file_mappings(ReadOnlyFileMapper map, FileViewUnmapper unmap) {
        if (map_file_view_ || !map || !unmap) {
            throw std::invalid_argument("File views require a map and unmap callback configured once");
        }
        map_file_view_ = std::move(map);
        unmap_file_view_ = std::move(unmap);
    }

    bool file_mappings_configured() const noexcept { return static_cast<bool>(map_file_view_); }

    void configure_main_module(std::uint32_t guest_base, std::wstring name) {
        if (main_module_) {
            throw std::logic_error("The main guest module has already been configured");
        }
        std::wstring launch_path;
        auto basename = name;
        if (headless_diagnostics_) {
            std::ranges::replace(name, L'/', L'\\');
            const auto executable = std::filesystem::path(name);
            if (executable.is_absolute()) {
                basename = executable.filename().native();
                // root_ is already canonical and uses the Win32 extended-length prefix. The folder's given name may hold
                // a short one (C:\Users\RUNNER~1).
                std::error_code unresolved;
                const auto folder = std::filesystem::canonical(executable.parent_path(), unresolved);
                const auto parent = unresolved ? executable.parent_path().native() : folder.native();
                if (name.size() <= max_ansi_string && name.find(L'\0') == std::wstring::npos &&
                    equal_ordinal(parent, std::wstring_view(root_.native()).substr(4))) {
                    launch_path = std::move(name);
                }
            }
        }
        if (!guest_base || basename.empty() || basename.size() > max_ansi_string ||
            basename.find_first_of(L"\\/:") != std::wstring::npos || basename.find(L'\0') != std::wstring::npos) {
            throw std::invalid_argument("The main guest module requires a base and a basename");
        }
        main_module_ = MainModule{guest_base, std::move(basename), std::move(launch_path)};
    }

    void add_guest_module(std::uint32_t guest_base, std::wstring basename) {
        if (!main_module_ || !guest_base || basename.empty() || find_guest_module(basename)) {
            throw std::invalid_argument("A guest DLL requires a main module, a base and a unique basename");
        }
        guest_modules_.emplace_back(std::move(basename), guest_base);
    }

    // As in Windows, a name without an extension refers to a DLL.
    std::uint32_t find_guest_module(std::wstring name) const {
        if (name.find(L'.') == std::wstring::npos) { name += L".dll"; }
        const auto found = std::ranges::find_if(guest_modules_, [&](const auto& entry) {
            return equal_ordinal(entry.first, name);
        });
        return found == guest_modules_.end() ? 0 : found->second;
    }

    void configure_wait_timeout_reporter(WaitTimeoutReporter reporter) {
        wait_timeout_reporter_ = std::move(reporter);
    }
    void configure_guest_thread_executor(GuestThreadExecutor executor, std::size_t max_workers);
    void shutdown_guest_threads() noexcept;
    std::uint32_t next_guest_thread_context_id();
    CooperativeWaitPoll poll_cooperative_wait(std::span<const std::uint32_t> handles, bool wait_all);
    bool critical_section_would_block(std::uint32_t address);
    std::uint32_t create_thread_handle(std::shared_ptr<Object>& completion);
    bool is_thread_handle(const std::shared_ptr<Object>& completion, std::uint32_t token);
    void complete_thread(Object* completion, std::uint32_t guest_id);

    std::string guest_current_directory() {
        const std::lock_guard paths_lock(paths_);
        const auto path = L"C:\\" + current_directory_;
        std::string text(static_cast<std::size_t>(WideCharToMultiByte(
                             CP_ACP, 0, path.data(), static_cast<int>(path.size()), nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_ACP, 0, path.data(), static_cast<int>(path.size()), text.data(),
                            static_cast<int>(text.size()), nullptr, nullptr);
        return text;
    }

    std::uint32_t current_guest_thread_id() const noexcept {
        return active_guest_thread && active_guest_thread->owner == this ? active_guest_thread->id : guest_main_thread_id;
    }

    std::optional<Win32ThunkDescription> describe_extension(std::uint32_t address) const noexcept {
        if (thread_executor_) {
            for (const auto& entry : thread_imports) {
                if (entry.guest_address == address) {
                    return Win32ThunkDescription{entry.module, entry.symbol};
                }
            }
        }
        const auto& module_import = module_imports.front();
        if (main_module_ && address == module_import.guest_address) {
            return Win32ThunkDescription{module_import.module, module_import.symbol};
        }
        const auto description = Win32Media::describe(address);
        if (description && (media_ || (address >= Win32Timing::token(WinmmTimer::get_time) &&
                                       address <= Win32Timing::token(WinmmTimer::capabilities)))) {
            return description;
        }
        if (heap_) {
            if (const auto heap_description = Win32ProcessHeap::describe(address)) {
                return heap_description;
            }
        }
        return d3d9_ ? d3d9_->describe_thunk(address) : std::nullopt;
    }

    bool invoke_extension(X86ThreadState& thread, const X86Memory& memory, bool* unimplemented) {
        const bool creating_thread = thread.eip == create_thread_address;
        const bool resuming_thread = thread.eip == resume_thread_address;
        if (thread_executor_ && (creating_thread || resuming_thread || thread.eip == thread_exit_code_address)) {
            const auto argument_count = creating_thread ? 6u : (resuming_thread ? 1u : 2u);
            x86_abi::stdcall(thread, memory, argument_count, [&](std::span<const std::uint32_t> args) -> std::uint32_t {
                try {
                    if (creating_thread) {
                        return create_guest_thread(args, memory);
                    }
                    if (resuming_thread) {
                        const auto worker = object(args[0], HandleType::thread);
                        return worker->suspended_start ? worker->suspended_start->resume() : 0u;
                    }
                    return thread_exit_code(args[0], args[1], memory);
                } catch (const X86MemoryFault& fault) {
                    trace_guest_memory_fault(thread, fault);
                    thread.last_error = ERROR_NOACCESS;
                } catch (const ApiError& error) {
                    thread.last_error = error.code;
                } catch (const std::bad_alloc&) {
                    thread.last_error = ERROR_NOT_ENOUGH_MEMORY;
                }
                return resuming_thread ? UINT32_MAX : 0u;
            });
            return true;
        }
        if (main_module_ && thread.eip == module_imports.front().guest_address) {
            x86_abi::stdcall(thread, memory, 1, [&](std::span<const std::uint32_t> args) -> std::uint32_t {
                try {
                    if (!args[0] || equal_ordinal(widen(memory.string(args[0])), main_module_->basename)) {
                        return main_module_->base;
                    }
                    if (const auto base = find_guest_module(widen(memory.string(args[0])))) {
                        return base;
                    }
                    thread.last_error = ERROR_MOD_NOT_FOUND;
                } catch (const X86MemoryFault& fault) {
                    trace_guest_memory_fault(thread, fault);
                    thread.last_error = ERROR_NOACCESS;
                } catch (const ApiError& error) {
                    thread.last_error = error.code;
                }
                return 0;
            });
            return true;
        }
        return timing_.invoke_winmm(thread, memory, trace_) ||
            (media_ && media_->invoke(thread, memory, unimplemented, trace_)) ||
            (d3d9_ && d3d9_->invoke(thread, memory)) || (heap_ && heap_->invoke(thread, memory));
    }

    std::optional<std::vector<std::byte>> read_sandbox_file(std::string_view guest_path, std::size_t max_bytes);

private:
    static constexpr std::size_t message_limit = 10000;

    std::uint32_t& com_initializations() noexcept {
        return active_guest_thread && active_guest_thread->owner == this ?
            active_guest_thread->com_initializations : main_com_initializations_;
    }

    struct QueuedMessage {
        std::thread::id owner;
        X86WindowMessage message;
    };

    std::uint32_t new_token();
    std::shared_ptr<Object> object(std::uint32_t token, std::optional<HandleType> type = {});
    std::uint32_t insert(std::shared_ptr<Object> object);
    std::uint32_t create_file(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread,
                              const X86Memory& memory);
    std::uint32_t find_first(std::uint32_t pattern, std::uint32_t output, const X86Memory& memory);
    std::uint32_t find_next(std::uint32_t token, std::uint32_t output, const X86Memory& memory);
    std::uint32_t create_waitable(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread,
                                  const X86Memory& memory);
    DWORD poll_headless_wait(std::span<const std::shared_ptr<Object>> objects, std::span<const HANDLE> handles,
                             bool wait_all);
    DWORD wait_for_handles(std::span<const std::uint32_t> tokens, bool wait_all, DWORD milliseconds);
    void report_wait_timeout(DWORD status, const WaitTimeout& timeout) const noexcept;
    std::uint32_t wait_for_multiple(std::span<const std::uint32_t> args, const X86Memory& memory);
    std::uint32_t create_guest_thread(std::span<const std::uint32_t> args, const X86Memory& memory);
    std::uint32_t thread_exit_code(std::uint32_t token, std::uint32_t address, const X86Memory& memory);
    std::uint32_t tls_call(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread);
    std::uint32_t file_io(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread,
                          const X86Memory& memory);
    std::uint32_t file_mapping(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread);
    std::uint32_t critical_section(Api api, std::uint32_t address, const X86Memory& memory);
    std::uint32_t window_call(Api api, std::span<const std::uint32_t> args, const X86Memory& memory);
    std::uint32_t register_window_class(std::uint32_t address, const X86Memory& memory);
    std::uint32_t resource_call(Api api, std::span<const std::uint32_t> args, const X86Memory& memory);
    std::uint32_t cursor_call(Api api, std::uint32_t address, const X86Memory& memory);
    void confine_cursor() noexcept;
    void destroy_window(std::uint32_t token, std::thread::id caller);
    void unlink_window(std::uint32_t token);
    std::int32_t send_window_message(const X86WindowMessage& message);
    bool enqueue_host_window_message(std::uint32_t guest_window, const HostWindowMessage& message);
    void enqueue_primary_host_window_message(const HostWindowMessage& message);
    std::optional<X86WindowMessage> poll_message(std::thread::id caller, std::span<const std::uint32_t> args,
                                                  bool remove);
    std::uint32_t retrieve_message(Api api, std::span<const std::uint32_t> args, const X86Memory& memory);

    std::filesystem::path root_;
    MessageHandler handler_;
    std::shared_ptr<Win32Media> media_;
    std::shared_ptr<Win32D3d9> d3d9_;
    std::unique_ptr<Win32ProcessHeap> heap_;
    ReadOnlyFileMapper map_file_view_;
    FileViewUnmapper unmap_file_view_;
    struct MainModule {
        std::uint32_t base;
        std::wstring basename;
        std::wstring launch_path;
    };
    std::optional<MainModule> main_module_;
    std::vector<std::pair<std::wstring, std::uint32_t>> guest_modules_;
    std::shared_ptr<const GuestThreadExecutor> thread_executor_;
    std::stop_source thread_stop_{std::nostopstate};
    std::vector<std::shared_ptr<Object>> active_threads_;
    std::size_t max_threads_{};
    std::uint32_t next_thread_id_ = 1;
    bool threads_stopping_{};
    std::mutex tls_mutex_;
    // Odd generations are allocated. Allocating or freeing a slot invalidates every prior per-thread value.
    std::array<std::uint64_t, guest_tls_limit> tls_generations_{};
    GuestTlsValues main_tls_values_{};
    VirtualRegistry registry_;
    Win32Timing timing_;
    bool headless_diagnostics_;
    WaitTimeoutReporter wait_timeout_reporter_;
    std::shared_ptr<Win32Resources> resources_;
    Win32Trace* trace_;
    std::uint32_t random_state_ = 1;
    std::uint32_t main_crt71_random_state_ = 1;
    std::mutex mutex_;
    std::mutex paths_;
    std::wstring current_directory_; // Relative to root_ and shared by this guest's threads.
    std::uint32_t next_token_ = 1;
    std::uint32_t next_file_cursor_ = first_file_cursor;
    std::array<bool, stock_cursors.size()> issued_stock_cursors_{};
    std::uint32_t main_cursor_handle_{};
    std::uint32_t main_com_initializations_{};
    std::unordered_map<std::uint32_t, std::shared_ptr<Object>> handles_;
    std::unordered_map<std::uint32_t, DirectorySearch> file_searches_;
    std::unordered_map<std::wstring, std::weak_ptr<Object>> named_waitables_;
    std::unordered_map<std::uint32_t, std::shared_ptr<CriticalSection>> critical_sections_;
    bool cursor_issued(std::uint32_t token) const {
        const auto ordinal = std::ranges::find(stock_cursors, token - stock_cursor_token_base);
        return !token || (token >= first_file_cursor && token < next_file_cursor_) ||
               (ordinal != stock_cursors.end() &&
                issued_stock_cursors_[static_cast<std::size_t>(ordinal - stock_cursors.begin())]);
    }

    struct WindowClass {
        std::uint32_t instance;
        std::uint16_t atom;
        std::wstring name;
        std::array<std::byte, guest_window_class_size> record;
    };
    std::vector<WindowClass> window_classes_;
    std::uint32_t next_class_atom_ = first_string_atom;
    struct Window {
        std::thread::id owner;
        POINT client_origin;
        std::uint32_t width;
        std::uint32_t height;
        std::uint32_t parent;
        std::vector<std::uint32_t> children{};
        bool destroying = false;
        std::uint32_t session_registrations{};
        bool all_sessions{};
        std::uint32_t procedure{};
        bool visible{};
        std::uint16_t class_atom{};
    };
    std::unordered_map<std::uint32_t, Window> windows_;
    std::uint32_t primary_window_{};
    std::deque<HostWindowMessage> primary_host_state_;
    std::condition_variable message_changed_;
    std::deque<QueuedMessage> messages_;
    std::unordered_map<std::thread::id, std::uint32_t> pending_quits_;
    POINT cursor_{};
    std::optional<RECT> cursor_clip_;
    std::uint32_t focused_cursor_window_{};
    std::uint32_t pointer_window_{};
    std::uint32_t clip_window_{};
};

void Win32Thunks::Impl::configure_guest_thread_executor(GuestThreadExecutor executor, std::size_t max_workers) {
    if (!executor || !max_workers || max_workers > guest_worker_limit) {
        throw std::invalid_argument("The guest thread executor requires a worker limit from 1 to 64");
    }
    const std::lock_guard lock(mutex_);
    if (thread_executor_ || threads_stopping_) {
        throw std::logic_error("The guest thread executor cannot be reconfigured");
    }
    auto shared_executor = std::make_shared<const GuestThreadExecutor>(std::move(executor));
    std::stop_source stop;
    active_threads_.reserve(max_workers);
    thread_executor_ = std::move(shared_executor);
    thread_stop_ = std::move(stop);
    max_threads_ = max_workers;
}

void Win32Thunks::Impl::shutdown_guest_threads() noexcept {
    std::vector<std::shared_ptr<Object>> workers;
    {
        const std::lock_guard lock(mutex_);
        threads_stopping_ = true;
        workers.swap(active_threads_);
    }
    // Stop callbacks and thread exits may need the table lock to complete.
    thread_stop_.request_stop();
    for (const auto& worker : workers) {
        WaitForSingleObject(worker->handle.get(), INFINITE);
    }
}

std::uint32_t Win32Thunks::Impl::next_guest_thread_context_id() {
    const std::lock_guard lock(mutex_);
    if (threads_stopping_ || next_thread_id_ == guest_process_id) {
        throw std::logic_error("No further guest thread contexts can be allocated");
    }
    return next_thread_id_++;
}

std::uint32_t Win32Thunks::Impl::create_guest_thread(std::span<const std::uint32_t> args,
                                                     const X86Memory& memory) {
    if (headless_diagnostics_ || args[0] || args[1] || (args[4] & ~static_cast<std::uint32_t>(CREATE_SUSPENDED))) {
        api_error(ERROR_NOT_SUPPORTED);
    }
    if (!args[2]) {
        api_error(ERROR_INVALID_PARAMETER);
    }
    const auto id_output = args[5] ? memory.write(args[5], sizeof(std::uint32_t)) : std::span<std::byte>{};

    const std::lock_guard lock(mutex_);
    if (threads_stopping_) {
        api_error(ERROR_SHUTDOWN_IN_PROGRESS);
    }
    std::erase_if(active_threads_, [](const auto& worker) {
        return WaitForSingleObject(worker->handle.get(), 0) == WAIT_OBJECT_0;
    });
    if (active_threads_.size() == max_threads_ || next_thread_id_ == guest_process_id) {
        api_error(ERROR_MAX_THRDS_REACHED);
    }
    const auto guest_id = next_thread_id_++;
    auto worker = std::make_shared<Object>(Object{HandleType::thread, {}});
    if (args[4] == CREATE_SUSPENDED) {
        worker->suspended_start = std::make_shared<SuspendedThreadStart>();
    }
    auto start = std::make_unique<GuestThreadStart>(
        GuestThreadStart{{this, guest_id}, thread_executor_, thread_stop_.get_token(), args[2], args[3],
                         worker->suspended_start});
    // Publish the token only after the OS handle is valid. No allocations follow a successful start.
    const auto token = insert(worker);
    auto* context = start.release();
    const auto native = _beginthreadex(nullptr, 0, run_guest_thread, context, 0, nullptr);
    if (!native) {
        const auto error = errno == EAGAIN ? ERROR_MAX_THRDS_REACHED : ERROR_NOT_ENOUGH_MEMORY;
        delete context;
        handles_.erase(token);
        api_error(error);
    }
    worker->handle.reset(reinterpret_cast<HANDLE>(native));
    active_threads_.push_back(std::move(worker));
    if (!id_output.empty()) {
        write32(id_output, 0, guest_id);
    }
    return token;
}

std::uint32_t Win32Thunks::Impl::thread_exit_code(std::uint32_t token, std::uint32_t address,
                                                  const X86Memory& memory) {
    const auto worker = object(token, HandleType::thread);
    const auto output = memory.write(address, sizeof(std::uint32_t));
    DWORD code{};
    if (!GetExitCodeThread(worker->handle.get(), &code)) {
        api_error(GetLastError());
    }
    write32(output, 0, code);
    return TRUE;
}

std::uint32_t Win32Thunks::Impl::tls_call(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread) {
    const std::lock_guard lock(tls_mutex_);
    if (api == Api::TlsAlloc) {
        const auto available = std::ranges::find_if(tls_generations_, [](std::uint64_t generation) {
            // Leave room for both allocation and release without reviving any stale value on wraparound.
            return (generation & 1u) == 0 && generation < std::numeric_limits<std::uint64_t>::max() - 1;
        });
        if (available == tls_generations_.end()) { api_error(ERROR_NOT_ENOUGH_MEMORY); }
        ++*available;
        return static_cast<std::uint32_t>(available - tls_generations_.begin());
    }
    const auto index = args[0];
    if (index >= tls_generations_.size()) { api_error(ERROR_INVALID_PARAMETER); }
    auto& generation = tls_generations_[index];
    if (api == Api::TlsFree) {
        if ((generation & 1u) == 0) { api_error(ERROR_INVALID_PARAMETER); }
        ++generation;
        return TRUE;
    }
    // The Win32 Get/Set fast paths accept any in-range index, including a slot that is currently free.
    auto& values = active_guest_thread && active_guest_thread->owner == this ?
        active_guest_thread->tls_values : main_tls_values_;
    auto& value = values[index];
    if (api == Api::TlsSetValue) {
        value = {generation, args[1]};
        return TRUE;
    }
    thread.last_error = ERROR_SUCCESS;
    return value.generation == generation ? value.value : 0;
}

std::uint32_t Win32Thunks::Impl::new_token() {
    if (next_token_ == thunk_base) {
        api_error(ERROR_TOO_MANY_OPEN_FILES);
    }
    return next_token_++;
}

std::shared_ptr<Object> Win32Thunks::Impl::object(std::uint32_t token, std::optional<HandleType> type) {
    const std::lock_guard lock(mutex_);
    const auto found = handles_.find(token);
    if (found == handles_.end() || (type && found->second->type != *type)) {
        api_error(ERROR_INVALID_HANDLE);
    }
    return found->second;
}

std::uint32_t Win32Thunks::Impl::insert(std::shared_ptr<Object> object) {
    const auto token = new_token();
    handles_.emplace(token, std::move(object));
    return token;
}

std::optional<std::vector<std::byte>> Win32Thunks::Impl::read_sandbox_file(
    std::string_view guest_path, std::size_t max_bytes) try {
    NativeHandle handle;
    {
        const std::lock_guard lock(paths_);
        const auto target = virtual_path(root_, widen(guest_path), current_directory_);
        handle = checked_handle(::CreateFileW(target.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        require_regular_file(handle.get());
    }
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(handle.get(), &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > std::min(max_bytes, Win32Thunks::file_view_limit)) {
        return std::nullopt;
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size.QuadPart));
    if (!bytes.empty()) {
        const auto requested = static_cast<DWORD>(bytes.size());
        DWORD count{};
        if (!::ReadFile(handle.get(), bytes.data(), requested, &count, nullptr) || count != requested) {
            return std::nullopt;
        }
    }
    return bytes;
} catch (const ApiError&) {
    return std::nullopt;
}

std::uint32_t Win32Thunks::Impl::create_file(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread,
                                            const X86Memory& memory) {
    auto name = api == Api::CreateFileWide ? memory.wide_string(args[0]) : widen(memory.string(args[0]));
    auto attributes = read_security(memory, args[3]);
    const auto disposition = args[4];
    const bool read_only = (args[1] & ~file_open_read_access) == 0;
    if (headless_diagnostics_ && (disposition != OPEN_EXISTING || !read_only)) {
        api_error(ERROR_ACCESS_DENIED);
    }
    const auto flags = args[5];
    constexpr auto unsupported = FILE_FLAG_OVERLAPPED | FILE_FLAG_POSIX_SEMANTICS |
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_DELETE_ON_CLOSE;
    if (flags & unsupported) {
        api_error(ERROR_NOT_SUPPORTED);
    }
    const auto template_file = args[6] ? object(args[6], HandleType::file) : nullptr;

    // Serialize the lookup and open across guest callers to keep case-insensitive creation consistent.
    const std::lock_guard paths_lock(paths_);
    if (main_module_ && !main_module_->launch_path.empty()) {
        std::ranges::replace(name, L'/', L'\\');
        if (equal_ordinal(name, main_module_->launch_path)) {
            name = L"\\" + main_module_->basename;
        }
    }
    const auto target = virtual_path(root_, std::move(name), current_directory_);
    const auto host_disposition = disposition == CREATE_ALWAYS ? OPEN_ALWAYS : disposition;
    if (disposition == CREATE_ALWAYS && !(args[1] & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA))) {
        api_error(ERROR_ACCESS_DENIED);
    }
    SetLastError(ERROR_SUCCESS);
    const auto raw = CreateFileW(target.path.c_str(), args[1] | FILE_READ_ATTRIBUTES, args[2],
                                 args[3] ? &attributes : nullptr, host_disposition,
                                 flags | FILE_FLAG_OPEN_REPARSE_POINT, template_file ? template_file->handle.get() : nullptr);
    const auto open_error = GetLastError();
    auto handle = checked_handle(raw);

    require_regular_file(handle.get());
    if (disposition == CREATE_ALWAYS && open_error == ERROR_ALREADY_EXISTS && !SetEndOfFile(handle.get())) {
        api_error(GetLastError());
    }

    const std::lock_guard lock(mutex_);
    const auto token = insert(std::make_shared<Object>(
        Object{.type = HandleType::file, .handle = std::move(handle), .file_read_only = read_only}));
    if (disposition == CREATE_ALWAYS || disposition == OPEN_ALWAYS) {
        thread.last_error = open_error;
    }
    return token;
}

std::uint32_t Win32Thunks::Impl::find_first(std::uint32_t pattern, std::uint32_t address, const X86Memory& memory) {
    const auto output = memory.write(address, guest_find_data_size);
    const std::lock_guard paths_lock(paths_);
    auto search = virtual_path(root_, widen(memory.string(pattern)), current_directory_, PathPurpose::search);
    WIN32_FIND_DATAW entry{};
    const auto first = FindFirstFileW(search.path.c_str(), &entry);
    if (first == INVALID_HANDLE_VALUE) {
        api_error(GetLastError());
    }
    SearchHandle handle(first);
    skip_hidden_search_entries(first, entry, ERROR_FILE_NOT_FOUND);
    const std::lock_guard lock(mutex_);
    const auto token = new_token();
    write_find_data(output, entry);
    file_searches_.emplace(token, DirectorySearch{std::move(search.parents), std::move(handle)});
    return token;
}

std::uint32_t Win32Thunks::Impl::find_next(std::uint32_t token, std::uint32_t address, const X86Memory& memory) {
    const std::lock_guard lock(mutex_);
    const auto found = file_searches_.find(token);
    if (found == file_searches_.end()) {
        api_error(ERROR_INVALID_HANDLE);
    }
    const auto output = memory.write(address, guest_find_data_size);
    WIN32_FIND_DATAW entry{};
    const auto search = found->second.handle.get();
    if (!FindNextFileW(search, &entry)) {
        api_error(GetLastError());
    }
    skip_hidden_search_entries(search, entry, ERROR_NO_MORE_FILES);
    write_find_data(output, entry);
    return TRUE;
}

std::uint32_t Win32Thunks::Impl::file_io(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread,
                                       const X86Memory& memory) {
    if (api == Api::ReadFile) {
        if (args[4]) {
            api_error(ERROR_NOT_SUPPORTED);
        }
        const auto count_output = memory.write(args[3], 4);
        write32(count_output, 0, 0);
        const auto buffer = args[2] ? memory.write(args[1], args[2]) : std::span<std::byte>{};
        const auto file = object(args[0], HandleType::file);
        DWORD count{};
        std::byte empty{};
        if (!ReadFile(file->handle.get(), args[2] ? buffer.data() : &empty, args[2], &count, nullptr)) {
            api_error(GetLastError());
        }
        write32(count_output, 0, count);
        return TRUE;
    }

    if (api == Api::WriteFile) {
        if (args[4]) {
            api_error(ERROR_NOT_SUPPORTED);
        }
        const auto count_output = memory.write(args[3], 4);
        write32(count_output, 0, 0);
        if (headless_diagnostics_) {
            api_error(ERROR_ACCESS_DENIED);
        }
        const auto buffer = args[2] ? memory.read(args[1], args[2]) : std::span<const std::byte>{};
        const auto file = object(args[0], HandleType::file);
        DWORD count{};
        const std::byte empty{};
        if (!WriteFile(file->handle.get(), args[2] ? buffer.data() : &empty, args[2], &count, nullptr)) {
            api_error(GetLastError());
        }
        write32(count_output, 0, count);
        return TRUE;
    }

    const auto file = object(args[0], HandleType::file);
    const auto high_output = args[2] ? memory.write(args[2], 4) : std::span<std::byte>{};
    LONG high = args[2] ? std::bit_cast<std::int32_t>(read32(high_output)) : 0;
    const LONG low = std::bit_cast<std::int32_t>(args[1]);
    SetLastError(ERROR_SUCCESS);
    const auto offset = SetFilePointer(file->handle.get(), low, args[2] ? &high : nullptr, args[3]);
    const auto error = GetLastError();
    if (offset == INVALID_SET_FILE_POINTER) {
        if (error != ERROR_SUCCESS) {
            api_error(error);
        }
        // The sentinel also represents a valid low DWORD. Guest GetLastError disambiguates it.
        thread.last_error = ERROR_SUCCESS;
    }
    if (args[2]) {
        write32(high_output, 0, static_cast<std::uint32_t>(high));
    }
    return offset;
}

std::uint32_t Win32Thunks::Impl::create_waitable(Api api, std::span<const std::uint32_t> args,
                                              X86ThreadState& thread, const X86Memory& memory) {
    auto attributes = read_security(memory, args[0]);
    const auto name_address = api == Api::CreateMutex ? args[2] : args[3];
    const auto name = name_address ? widen(memory.string(name_address)) : std::wstring{};
    HandleType type;
    switch (api) {
    case Api::CreateEvent: type = HandleType::event; break;
    case Api::CreateSemaphore: type = HandleType::semaphore; break;
    case Api::CreateMutex: type = HandleType::mutex; break;
    default: throw std::logic_error("Unsupported waitable creation thunk");
    }
    const std::lock_guard lock(mutex_);
    if (!name.empty()) {
        const auto found = named_waitables_.find(name);
        if (found != named_waitables_.end()) {
            if (auto waitable = found->second.lock()) {
                if (waitable->type != type) {
                    api_error(ERROR_INVALID_HANDLE);
                }
                const auto token = insert(std::move(waitable));
                thread.last_error = ERROR_ALREADY_EXISTS;
                return token;
            }
            named_waitables_.erase(found);
        }
    }
    // The guest namespace never opens a kernel object by its host name.
    auto* security = args[0] ? &attributes : nullptr;
    HANDLE handle;
    switch (type) {
    case HandleType::event:
        handle = CreateEventW(security, args[1] != 0, args[2] != 0, nullptr);
        break;
    case HandleType::semaphore:
        handle = CreateSemaphoreW(security, std::bit_cast<LONG>(args[1]), std::bit_cast<LONG>(args[2]), nullptr);
        break;
    case HandleType::mutex:
        handle = headless_diagnostics_ ? CreateEventW(security, FALSE, args[1] == 0, nullptr) :
                                         CreateMutexW(security, args[1] != 0, nullptr);
        break;
    default:
        throw std::logic_error("Unsupported native waitable type");
    }
    auto waitable = std::make_shared<Object>(Object{type, checked_handle(handle)});
    if (headless_diagnostics_ && type == HandleType::mutex && args[1]) {
        waitable->mutex_owner = current_guest_thread_id();
        waitable->mutex_depth = 1;
    }
    if (!name.empty()) {
        named_waitables_.emplace(name, waitable);
    }
    const auto token = insert(std::move(waitable));
    thread.last_error = ERROR_SUCCESS;
    return token;
}

void Win32Thunks::Impl::report_wait_timeout(DWORD status, const WaitTimeout& timeout) const noexcept {
    if (status != WAIT_TIMEOUT || headless_diagnostics_ || timeout.milliseconds == 0 ||
        !wait_timeout_reporter_) {
        return;
    }
    try {
        wait_timeout_reporter_(timeout);
    } catch (...) {
        // A diagnostics consumer must not change the guest wait result.
    }
}

std::uint32_t Win32Thunks::Impl::wait_for_multiple(std::span<const std::uint32_t> args, const X86Memory& memory) {
    const auto count = args[0];
    if (count == 0 || count > MAXIMUM_WAIT_OBJECTS) {
        api_error(ERROR_INVALID_PARAMETER);
    }
    const auto input = memory.read(args[1], count * sizeof(std::uint32_t));
    std::array<std::uint32_t, MAXIMUM_WAIT_OBJECTS> tokens{};
    for (std::size_t index = 0; index < count; ++index) {
        tokens[index] = read32(input, index * sizeof(std::uint32_t));
    }
    const auto wait_all = args[2] != 0;
    const auto selected = std::span(tokens).first(count);
    const auto status = wait_for_handles(selected, wait_all, headless_diagnostics_ ? 0 : args[3]);
    report_wait_timeout(status, {selected, args[3], wait_all});
    return status;
}

DWORD Win32Thunks::Impl::wait_for_handles(std::span<const std::uint32_t> tokens, bool wait_all,
                                         DWORD milliseconds) {
    std::array<HANDLE, MAXIMUM_WAIT_OBJECTS> handles{};
    std::array<std::shared_ptr<Object>, MAXIMUM_WAIT_OBJECTS> objects;
    std::array<NativeHandle, MAXIMUM_WAIT_OBJECTS> aliases;
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const auto token = tokens[index];
        const auto previous_tokens = tokens.first(index);
        if (std::ranges::find(previous_tokens, token) != previous_tokens.end()) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        objects[index] = object(token);
        const auto type = objects[index]->type;
        if (type == HandleType::file || type == HandleType::file_mapping) {
            api_error(ERROR_INVALID_HANDLE);
        }
        auto handle = objects[index]->handle.get();
        const auto previous_handles = std::span(handles).first(index);
        if (std::ranges::find(previous_handles, handle) != previous_handles.end()) {
            // Distinct guest handles reopened by name may share one native handle.
            // Windows requires distinct handles in the native wait array.
            const auto process = GetCurrentProcess();
            HANDLE duplicate{};
            if (!DuplicateHandle(process, handle, process, &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                api_error(GetLastError());
            }
            aliases[index].reset(duplicate);
            handle = duplicate;
        }
        handles[index] = handle;
    }
    if (headless_diagnostics_) {
        return poll_headless_wait(std::span(objects).first(tokens.size()), std::span(handles).first(tokens.size()), wait_all);
    }
    const auto status = WaitForMultipleObjects(static_cast<DWORD>(tokens.size()), handles.data(), wait_all, milliseconds);
    if (status == WAIT_FAILED) {
        api_error(GetLastError());
    }
    return status;
}

DWORD Win32Thunks::Impl::poll_headless_wait(std::span<const std::shared_ptr<Object>> objects,
                                           std::span<const HANDLE> handles, bool wait_all) {
    const std::lock_guard lock(mutex_);
    const auto caller = current_guest_thread_id();
    std::array<HANDLE, MAXIMUM_WAIT_OBJECTS> pending{};
    std::array<DWORD, MAXIMUM_WAIT_OBJECTS> indices{};
    DWORD count = 0;
    std::optional<DWORD> recursive;
    for (DWORD index = 0; index < objects.size(); ++index) {
        const auto& entry = *objects[index];
        if (entry.type == HandleType::mutex && entry.mutex_depth && entry.mutex_owner == caller) {
            if (!recursive) { recursive = index; }
            if (wait_all) { continue; }
            break; // Wait-any prefers the lowest signaled index.
        }
        pending[count] = handles[index];
        indices[count++] = index;
    }

    DWORD selected = 0;
    const auto status = count ? WaitForMultipleObjects(count, pending.data(), wait_all, 0) : WAIT_OBJECT_0;
    if (status == WAIT_FAILED) {
        api_error(GetLastError());
    }
    if (!wait_all) {
        if (count && status != WAIT_TIMEOUT) {
            selected = indices[status - WAIT_OBJECT_0];
        } else if (recursive) {
            selected = *recursive;
        } else {
            return WAIT_TIMEOUT;
        }
    } else if (status == WAIT_TIMEOUT) {
        return WAIT_TIMEOUT;
    }

    bool abandoned = false;
    const auto acquire = [&](Object& entry) {
        if (entry.type != HandleType::mutex) { return; }
        entry.mutex_owner = caller;
        ++entry.mutex_depth;
        abandoned |= std::exchange(entry.mutex_abandoned, false);
    };
    if (wait_all) {
        for (const auto& entry : objects) { acquire(*entry); }
    } else {
        acquire(*objects[selected]);
    }
    return (abandoned ? WAIT_ABANDONED_0 : WAIT_OBJECT_0) + selected;
}

Win32Thunks::CooperativeWaitPoll Win32Thunks::Impl::poll_cooperative_wait(std::span<const std::uint32_t> handles,
                                                                         bool wait_all) {
    if (!headless_diagnostics_) {
        return {WAIT_FAILED, ERROR_NOT_SUPPORTED, false};
    }
    if (handles.empty() || handles.size() > MAXIMUM_WAIT_OBJECTS) {
        return {WAIT_FAILED, ERROR_INVALID_PARAMETER};
    }
    try {
        return {wait_for_handles(handles, wait_all, 0)};
    } catch (const ApiError& error) {
        return {WAIT_FAILED, error.code};
    }
}

bool Win32Thunks::Impl::critical_section_would_block(std::uint32_t address) {
    const std::lock_guard lock(mutex_);
    const auto found = critical_sections_.find(address);
    return found != critical_sections_.end() && found->second->depth &&
           found->second->owner != CriticalSection::Owner{std::this_thread::get_id(), current_guest_thread_id()};
}

std::uint32_t Win32Thunks::Impl::create_thread_handle(std::shared_ptr<Object>& completion) {
    if (!headless_diagnostics_ || completion) {
        throw std::logic_error("A cooperative guest thread needs one handle in a headless runtime");
    }
    auto worker = std::make_shared<Object>(
        Object{HandleType::thread, checked_handle(CreateEventW(nullptr, TRUE, FALSE, nullptr))});
    const std::lock_guard lock(mutex_);
    const auto token = insert(worker);
    completion = std::move(worker);
    return token;
}

bool Win32Thunks::Impl::is_thread_handle(const std::shared_ptr<Object>& completion, std::uint32_t token) {
    const std::lock_guard lock(mutex_);
    const auto found = handles_.find(token);
    return completion && found != handles_.end() && found->second == completion;
}

void Win32Thunks::Impl::complete_thread(Object* completion, std::uint32_t guest_id) {
    const std::lock_guard lock(mutex_);
    for (const auto& [token, entry] : handles_) {
        if (entry->type == HandleType::mutex && entry->mutex_depth && entry->mutex_owner == guest_id) {
            entry->mutex_owner = entry->mutex_depth = 0;
            entry->mutex_abandoned = true;
            SetEvent(entry->handle.get());
        }
    }
    if (completion) { SetEvent(completion->handle.get()); }
}

std::uint32_t Win32Thunks::Impl::critical_section(Api api, std::uint32_t address, const X86Memory& memory) {
    const auto fields = memory.write(address, guest_cs_size);
    if (address % sizeof(std::uint32_t) != 0) {
        api_error(ERROR_INVALID_PARAMETER);
    }

    std::unique_lock lock(mutex_);
    const auto found = critical_sections_.find(address);
    if (api == Api::InitializeCriticalSection) {
        if (found != critical_sections_.end()) {
            api_error(ERROR_ALREADY_INITIALIZED);
        }
        critical_sections_.emplace(address, std::make_shared<CriticalSection>());
        std::ranges::fill(fields, std::byte{});
        write32(fields, 4, 0xffffffffu); // x86 LockCount in an initialized, unowned structure.
        return 0;
    }
    if (found == critical_sections_.end()) {
        api_error(ERROR_INVALID_PARAMETER);
    }

    const auto section = found->second;
    const CriticalSection::Owner caller{std::this_thread::get_id(), current_guest_thread_id()};
    if (api == Api::EnterCriticalSection) {
        ++section->waiters;
        section->available.wait(lock, [&] { return section->depth == 0 || section->owner == caller; });
        --section->waiters;
        section->owner = caller;
        ++section->depth;
    } else if (api == Api::LeaveCriticalSection) {
        if (!section->depth || section->owner != caller) {
            api_error(ERROR_NOT_OWNER);
        }
        if (--section->depth == 0) {
            section->owner = {};
            section->available.notify_one();
        }
    } else {
        if (section->depth || section->waiters) {
            api_error(ERROR_BUSY);
        }
        critical_sections_.erase(found);
        std::ranges::fill(fields, std::byte{});
    }
    return 0;
}

void Win32Thunks::Impl::confine_cursor() noexcept {
    if (cursor_clip_) {
        cursor_.x = std::clamp(cursor_.x, cursor_clip_->left, cursor_clip_->right - 1);
        cursor_.y = std::clamp(cursor_.y, cursor_clip_->top, cursor_clip_->bottom - 1);
    }
}

std::uint32_t Win32Thunks::Impl::cursor_call(Api api, std::uint32_t address, const X86Memory& memory) {
    const std::lock_guard lock(mutex_);
    if (api == Api::ClipCursor) {
        if (!address) {
            cursor_clip_.reset();
            return TRUE;
        }
        const auto rectangle = memory.read(address, 16);
        const RECT requested{std::bit_cast<std::int32_t>(read32(rectangle, 0)),
                             std::bit_cast<std::int32_t>(read32(rectangle, 4)),
                             std::bit_cast<std::int32_t>(read32(rectangle, 8)),
                             std::bit_cast<std::int32_t>(read32(rectangle, 12))};
        if (requested.left >= requested.right || requested.top >= requested.bottom) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        cursor_clip_ = requested;
        clip_window_ = focused_cursor_window_ ? focused_cursor_window_ : pointer_window_;
        confine_cursor();
        return TRUE;
    }
    if (api == Api::GetCursorPos) {
        const auto result = memory.write(address, 8);
        write32(result, 0, static_cast<std::uint32_t>(cursor_.x));
        write32(result, 4, static_cast<std::uint32_t>(cursor_.y));
        return TRUE;
    }

    const auto result = memory.write(address, 16);
    RECT rectangle{};
    if (cursor_clip_) {
        rectangle = *cursor_clip_;
    } else {
        rectangle.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        rectangle.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        rectangle.right = rectangle.left + std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
        rectangle.bottom = rectangle.top + std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    }
    write32(result, 0, static_cast<std::uint32_t>(rectangle.left));
    write32(result, 4, static_cast<std::uint32_t>(rectangle.top));
    write32(result, 8, static_cast<std::uint32_t>(rectangle.right));
    write32(result, 12, static_cast<std::uint32_t>(rectangle.bottom));
    return TRUE;
}

bool Win32Thunks::Impl::post_host_window_message(std::uint32_t guest_window, const HostWindowMessage& message) {
    const std::lock_guard lock(mutex_);
    return enqueue_host_window_message(guest_window, message);
}

bool Win32Thunks::Impl::owns_live_top_level_window(std::uint32_t guest_window) {
    const std::lock_guard lock(mutex_);
    const auto window = windows_.find(guest_window);
    return window != windows_.end() && !window->second.parent && !window->second.destroying;
}

void Win32Thunks::Impl::post_primary_host_window_message(const HostWindowMessage& message) {
    const std::lock_guard lock(mutex_);
    // Keep the latest host geometry and focus for startup or rebinding.
    const auto category = [](std::uint32_t kind) { return kind == WM_KILLFOCUS ? WM_SETFOCUS : kind; };
    switch (const auto kind = category(message.message); kind) {
    case WM_MOVE:
    case WM_SIZE:
    case WM_SETFOCUS:
    case WM_ACTIVATE:
    case WM_ACTIVATEAPP:
    case WM_CLOSE:
        std::erase_if(primary_host_state_, [&](const auto& previous) {
            return category(previous.message) == kind;
        });
        primary_host_state_.push_back(message);
        break;
    }
    if (!primary_window_) { return; }
    enqueue_primary_host_window_message(message);
}

std::optional<Win32Thunks::PrimaryWindow> Win32Thunks::Impl::primary_window() {
    const std::lock_guard lock(mutex_);
    const auto window = windows_.find(primary_window_);
    if (window == windows_.end() || window->second.destroying) {
        return std::nullopt;
    }
    return PrimaryWindow{primary_window_, window->second.client_origin.x, window->second.client_origin.y};
}

bool Win32Thunks::Impl::thread_message_pending() {
    const auto caller = std::this_thread::get_id();
    const std::lock_guard lock(mutex_);
    return pending_quits_.contains(caller) ||
           std::ranges::any_of(messages_, [&](const QueuedMessage& entry) { return entry.owner == caller; });
}

void Win32Thunks::Impl::post_translated_message(const X86WindowMessage& message) {
    const std::lock_guard lock(mutex_);
    messages_.push_front({std::this_thread::get_id(), message});
}

std::optional<bool> Win32Thunks::Impl::exchange_window_visibility(std::uint32_t guest_window, bool visible) {
    const std::lock_guard lock(mutex_);
    const auto window = windows_.find(guest_window);
    if (window == windows_.end() || window->second.destroying) {
        return std::nullopt;
    }
    return std::exchange(window->second.visible, visible);
}

bool Win32Thunks::Impl::has_live_window() {
    const std::lock_guard lock(mutex_);
    return std::ranges::any_of(windows_, [](const auto& entry) { return !entry.second.destroying; });
}

std::optional<Win32Thunks::WindowDispatch> Win32Thunks::Impl::plan_window_dispatch(std::uint32_t message_address,
                                                                                  const X86Memory& memory) {
    const auto message = deserialize_message(memory.read(message_address, guest_msg_size));
    std::uint32_t procedure{};
    {
        const std::lock_guard lock(mutex_);
        const auto window = windows_.find(message.window);
        if (message.message == WM_QUIT || window == windows_.end() || !window->second.procedure ||
            window->second.owner != std::this_thread::get_id()) {
            return std::nullopt;
        }
        procedure = window->second.procedure;
    }
    if (media_) { media_->on_message(message); }
    return WindowDispatch{procedure, message};
}

void Win32Thunks::Impl::enqueue_primary_host_window_message(const HostWindowMessage& message) {
    enqueue_host_window_message(primary_window_, message);
    if (message.message == WM_CLOSE) {
        pending_quits_.try_emplace(windows_.at(primary_window_).owner, 0);
        message_changed_.notify_all();
    }
}

bool Win32Thunks::Impl::enqueue_host_window_message(std::uint32_t guest_window, const HostWindowMessage& message) {
    const auto window = windows_.find(guest_window);
    if (window == windows_.end() || window->second.destroying) {
        return false;
    }
    // Explicit notifications use guest session IDs. This runtime owns logical session 1.
    constexpr std::int32_t guest_session = 1;
    if (message.message == WM_WTSSESSION_CHANGE &&
        (!window->second.session_registrations || (!window->second.all_sessions && message.lparam != guest_session))) {
        return false;
    }

    X86WindowMessage queued{guest_window, message.message, message.wparam, message.lparam,
                            message.time, message.screen_x, message.screen_y};
    const auto kind = message.message;
    if (kind == WM_MOVE) {
        window->second.client_origin = {GET_X_LPARAM(message.lparam), GET_Y_LPARAM(message.lparam)};
    }
    if (kind == WM_SIZE) {
        const auto size = message.wparam == SIZE_MINIMIZED ? 0 : message.lparam;
        window->second.width = LOWORD(size);
        window->second.height = HIWORD(size);
    }
    const bool app_deactivated = kind == WM_ACTIVATEAPP && !message.wparam;
    const bool window_deactivated = kind == WM_KILLFOCUS || kind == WM_CLOSE ||
        (kind == WM_SIZE && message.wparam == SIZE_MINIMIZED) ||
        (kind == WM_ACTIVATE && (LOWORD(message.wparam) == WA_INACTIVE || HIWORD(message.wparam)));
    if (app_deactivated || (window_deactivated && (!clip_window_ || clip_window_ == guest_window))) {
        cursor_clip_.reset();
    }
    if (app_deactivated || (window_deactivated && focused_cursor_window_ == guest_window)) {
        focused_cursor_window_ = 0;
    }
    if (app_deactivated || (window_deactivated && pointer_window_ == guest_window)) {
        pointer_window_ = 0;
    }
    if (kind == WM_SETFOCUS) {
        focused_cursor_window_ = guest_window;
        if (cursor_clip_ && !clip_window_) {
            clip_window_ = guest_window;
        }
    }
    if (kind >= WM_MOUSEFIRST && kind <= WM_MOUSELAST) {
        pointer_window_ = guest_window;
        cursor_ = {message.screen_x, message.screen_y};
        confine_cursor();
        queued.x = cursor_.x;
        queued.y = cursor_.y;
        // Preserve the client-to-screen origin for client coordinates in the packed payload.
        // Wheel messages already carry screen coordinates.
        const auto offset_x = std::int64_t{cursor_.x} - message.screen_x;
        const auto offset_y = std::int64_t{cursor_.y} - message.screen_y;
        const auto x = static_cast<std::uint16_t>(GET_X_LPARAM(message.lparam) + offset_x);
        const auto y = static_cast<std::uint16_t>(GET_Y_LPARAM(message.lparam) + offset_y);
        queued.lparam = std::bit_cast<std::int32_t>(std::uint32_t{x} | (std::uint32_t{y} << 16));
    }
    if (messages_.size() >= message_limit) {
        return false;
    }
    messages_.push_back({window->second.owner, queued});
    message_changed_.notify_all();
    return true;
}

std::int32_t Win32Thunks::Impl::send_window_message(const X86WindowMessage& message) {
    if (media_) { media_->on_message(message); }
    return handler_ ? handler_(message) : 0;
}

void Win32Thunks::Impl::unlink_window(std::uint32_t token) {
    // Destruction visits children before unlinking their parent.
    const auto window = windows_.find(token);
    if (window == windows_.end()) { return; }
    if (window->second.parent) {
        std::erase(windows_.at(window->second.parent).children, token);
    }
    windows_.erase(window);
    std::erase_if(messages_, [token](const auto& entry) { return entry.message.window == token; });
    if (clip_window_ == token || (!clip_window_ && primary_window_ == token)) {
        cursor_clip_.reset();
        clip_window_ = 0;
    }
    if (focused_cursor_window_ == token) { focused_cursor_window_ = 0; }
    if (pointer_window_ == token) { pointer_window_ = 0; }
    if (primary_window_ == token) { primary_window_ = 0; }
}

void Win32Thunks::Impl::destroy_window(std::uint32_t token, std::thread::id caller) {
    struct Notification { std::uint32_t window; std::uint32_t message; };
    std::vector<Notification> notifications;
    {
        const std::lock_guard lock(mutex_);
        if (!windows_.contains(token)) {
            api_error(ERROR_INVALID_WINDOW_HANDLE);
        }
        std::vector<Notification> pending{{token, WM_DESTROY}};
        while (!pending.empty()) {
            const auto next = pending.back();
            pending.pop_back();
            notifications.push_back(next);
            if (next.message == WM_DESTROY) {
                const auto& window = windows_.at(next.window);
                if (window.owner != caller || window.destroying) { api_error(ERROR_ACCESS_DENIED); }
                pending.push_back({next.window, WM_NCDESTROY});
                for (const auto child : window.children) {
                    pending.push_back({child, WM_DESTROY});
                }
            }
        }
        for (const auto& event : notifications) {
            windows_.at(event.window).destroying = true;
        }
    }
    try {
        for (const auto& event : notifications) {
            const auto time = static_cast<std::uint32_t>(timing_.counter() / 1'000'000);
            if (event.message == WM_DESTROY && media_) {
                media_->on_message({event.window, WM_ACTIVATE, WA_INACTIVE, 0, time, 0, 0});
            }
            send_window_message({event.window, event.message, 0, 0, time, 0, 0});
            if (event.message == WM_NCDESTROY) {
                const std::lock_guard lock(mutex_);
                unlink_window(event.window);
            }
        }
    } catch (...) {
        const std::lock_guard lock(mutex_);
        for (const auto& event : notifications) {
            if (event.message == WM_NCDESTROY) { unlink_window(event.window); }
        }
        throw;
    }
}

std::uint32_t Win32Thunks::Impl::register_window_class(std::uint32_t address, const X86Memory& memory) {
    const auto record = memory.read(address, guest_window_class_size);
    if (read32(record) != guest_window_class_size || std::bit_cast<std::int32_t>(read32(record, 12)) < 0 ||
        std::bit_cast<std::int32_t>(read32(record, 16)) < 0) {
        api_error(ERROR_INVALID_PARAMETER);
    }
    const auto identifier = read32(record, 40);
    if (!identifier) {
        api_error(ERROR_INVALID_PARAMETER);
    }
    auto instance = read32(record, 20);
    if (!instance && main_module_) {
        instance = main_module_->base;
    }
    auto atom = std::uint16_t{};
    std::wstring name;
    if (identifier > UINT16_MAX) {
        const auto ansi = memory.string(identifier);
        if (ansi.empty()) {
            api_error(ERROR_INVALID_NAME);
        }
        name = widen(ansi);
        if (name.size() > 255) {
            api_error(ERROR_INVALID_PARAMETER);
        }
    } else {
        atom = static_cast<std::uint16_t>(identifier);
    }

    const std::lock_guard lock(mutex_);
    if (!name.empty()) {
        const auto existing = std::ranges::find_if(window_classes_, [&](const WindowClass& entry) {
            return !entry.name.empty() && equal_ordinal(entry.name, name);
        });
        if (existing != window_classes_.end()) {
            atom = existing->atom;
        }
    } else if (atom >= first_string_atom &&
               std::ranges::find(window_classes_, atom, &WindowClass::atom) == window_classes_.end()) {
        api_error(ERROR_INVALID_HANDLE);
    }
    const bool global = (read32(record, 4) & CS_GLOBALCLASS) != 0;
    if (atom && std::ranges::any_of(window_classes_, [&](const WindowClass& entry) {
            const bool existing_global = (read32(entry.record, 4) & CS_GLOBALCLASS) != 0;
            return entry.atom == atom && (existing_global ? global : entry.instance == instance);
        })) {
        api_error(ERROR_CLASS_ALREADY_EXISTS);
    }
    constexpr std::size_t max_window_classes = 0x4000;
    if (window_classes_.size() == max_window_classes) {
        api_error(ERROR_NOT_ENOUGH_MEMORY);
    }
    const bool allocate_atom = !atom;
    if (allocate_atom) {
        if (next_class_atom_ > UINT16_MAX) {
            api_error(ERROR_NOT_ENOUGH_MEMORY);
        }
        atom = static_cast<std::uint16_t>(next_class_atom_);
    }
    // Retain guest attributes for future class queries without interpreting them as native handles or callbacks.
    WindowClass entry{instance, atom, std::move(name), {}};
    std::ranges::copy(record, entry.record.begin());
    window_classes_.push_back(std::move(entry));
    if (allocate_atom) {
        ++next_class_atom_;
    }
    return atom;
}

std::uint32_t Win32Thunks::Impl::window_call(Api api, std::span<const std::uint32_t> args,
                                            const X86Memory& memory) {
    const auto caller = std::this_thread::get_id();
    if (api == Api::CreateWindow) {
        if (!args[1] || (args[1] > 0xffff && memory.string(args[1]).empty())) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        if (args[2]) {
            static_cast<void>(memory.string(args[2]));
        }
        const auto class_name = args[1] > UINT16_MAX ? widen(memory.string(args[1])) : std::wstring{};
        const std::lock_guard lock(mutex_);
        const auto parent = args[8];
        if (parent && (!windows_.contains(parent) || windows_.at(parent).destroying)) {
            api_error(ERROR_INVALID_WINDOW_HANDLE);
        }
        const auto token = new_token();
        const auto initial_position = [](std::uint32_t value) {
            const auto signed_value = std::bit_cast<std::int32_t>(value);
            return signed_value == CW_USEDEFAULT ? 0 : signed_value;
        };
        const auto initial_size = [](std::uint32_t value) {
            return static_cast<std::uint32_t>(std::max(0, std::bit_cast<std::int32_t>(value)));
        };
        const auto instance = !args[10] && main_module_ ? main_module_->base : args[10];
        const auto registered = std::ranges::find_if(window_classes_, [&](const WindowClass& entry) {
            return (entry.instance == instance || (read32(entry.record, 4) & CS_GLOBALCLASS)) &&
                   (class_name.empty() ? entry.atom == args[1] : equal_ordinal(entry.name, class_name));
        });
        const auto procedure = registered == window_classes_.end() ? 0 : read32(registered->record, 8);
        windows_.emplace(token, Window{caller, {initial_position(args[4]), initial_position(args[5])},
                                       initial_size(args[6]), initial_size(args[7]), parent, {}, false, 0, false,
                                       procedure, (args[3] & WS_VISIBLE) != 0,
                                       registered == window_classes_.end() ? std::uint16_t{} : registered->atom});
        if (parent) {
            try {
                windows_.at(parent).children.push_back(token);
            } catch (...) {
                windows_.erase(token);
                throw;
            }
        }
        if (!parent && !primary_window_) {
            primary_window_ = token;
            for (const auto& event : primary_host_state_) {
                enqueue_primary_host_window_message(event);
            }
            // No presenter reports focus in a headless run. Windows activates a new visible main window.
            if (headless_diagnostics_ && procedure && primary_host_state_.empty() && (args[3] & WS_VISIBLE)) {
                const auto time = static_cast<std::uint32_t>(timing_.counter() / 1'000'000);
                enqueue_primary_host_window_message({WM_ACTIVATEAPP, TRUE, 0, time, 0, 0});
                enqueue_primary_host_window_message({WM_ACTIVATE, WA_ACTIVE, 0, time, 0, 0});
                enqueue_primary_host_window_message({WM_SETFOCUS, 0, 0, time, 0, 0});
            }
        }
        return token;
    }
    if (api == Api::DestroyWindow) {
        destroy_window(args[0], caller);
        return TRUE;
    }
    if (api == Api::GetClientRect || api == Api::ClientToScreen || api == Api::ScreenToClient) {
        const std::lock_guard lock(mutex_);
        const auto window = windows_.find(args[0]);
        if (window == windows_.end()) {
            api_error(ERROR_INVALID_WINDOW_HANDLE);
        }
        const auto& geometry = window->second;
        if (api == Api::GetClientRect) {
            const auto fields = memory.write(args[1], 16);
            write32(fields, 0, 0);
            write32(fields, 4, 0);
            write32(fields, 8, geometry.width);
            write32(fields, 12, geometry.height);
            return TRUE;
        }
        const auto fields = memory.write(args[1], 8);
        const auto direction = api == Api::ClientToScreen ? 1 : -1;
        const auto x = std::bit_cast<std::int32_t>(read32(fields, 0)) +
                       direction * std::int64_t{geometry.client_origin.x};
        const auto y = std::bit_cast<std::int32_t>(read32(fields, 4)) +
                       direction * std::int64_t{geometry.client_origin.y};
        if (!std::in_range<std::int32_t>(x) || !std::in_range<std::int32_t>(y)) {
            api_error(ERROR_ARITHMETIC_OVERFLOW);
        }
        write32(fields, 0, static_cast<std::uint32_t>(x));
        write32(fields, 4, static_cast<std::uint32_t>(y));
        return TRUE;
    }
    if (api == Api::PostQuitMessage) {
        const std::lock_guard lock(mutex_);
        pending_quits_.insert_or_assign(caller, args[0]);
        message_changed_.notify_all();
        return 0;
    }
    if (api == Api::PostMessage) {
        const std::lock_guard lock(mutex_);
        const auto window = windows_.find(args[0]);
        if (args[0] && window == windows_.end()) {
            api_error(ERROR_INVALID_WINDOW_HANDLE);
        }
        if (messages_.size() >= message_limit) {
            api_error(ERROR_NOT_ENOUGH_QUOTA);
        }
        messages_.push_back({window == windows_.end() ? caller : window->second.owner,
                             {args[0], args[1], args[2], std::bit_cast<std::int32_t>(args[3]),
                              static_cast<std::uint32_t>(timing_.counter() / 1'000'000), 0, 0}});
        message_changed_.notify_all();
        return TRUE;
    }
    if (api == Api::DispatchMessage) {
        const auto message = deserialize_message(memory.read(args[0], guest_msg_size));
        if (!message.window || message.message == WM_QUIT) {
            return 0;
        }
        {
            const std::lock_guard lock(mutex_);
            const auto window = windows_.find(message.window);
            if (window == windows_.end() || window->second.owner != caller) {
                api_error(ERROR_INVALID_WINDOW_HANDLE);
            }
        }
        return static_cast<std::uint32_t>(send_window_message(message));
    }

    return retrieve_message(api, args, memory);
}

std::optional<X86WindowMessage> Win32Thunks::Impl::poll_message(std::thread::id caller,
                                                                std::span<const std::uint32_t> args, bool remove) {
    // The caller holds mutex_ while selecting or removing a queue entry.
    constexpr std::uint32_t thread_messages_only = 0xffffffffu;
    const auto found = std::ranges::find_if(messages_, [&](const QueuedMessage& entry) {
        const auto& msg = entry.message;
        const auto window = args[1] == thread_messages_only ? 0 : args[1];
        const bool match_window = args[1] == 0 || window == msg.window;
        const bool match_range = (!args[2] && !args[3]) || (msg.message >= args[2] && msg.message <= args[3]);
        return entry.owner == caller && match_window && (match_range || msg.message == WM_QUIT);
    });
    if (found != messages_.end()) {
        const auto message = found->message;
        if (remove) {
            messages_.erase(found);
        }
        return message;
    }

    const auto quit = pending_quits_.find(caller);
    // PostQuitMessage produces a thread-wide message when its posted queue is empty.
    if (quit == pending_quits_.end() ||
        std::ranges::any_of(messages_, [&](const QueuedMessage& entry) { return entry.owner == caller; })) {
        return std::nullopt;
    }
    const X86WindowMessage message{0, WM_QUIT, quit->second, 0,
                                   static_cast<std::uint32_t>(timing_.counter() / 1'000'000), cursor_.x, cursor_.y};
    if (remove) {
        pending_quits_.erase(quit);
    }
    return message;
}

std::uint32_t Win32Thunks::Impl::retrieve_message(Api api, std::span<const std::uint32_t> args,
                                                  const X86Memory& memory) {
    const auto caller = std::this_thread::get_id();
    const bool wait = api == Api::GetMessage;
    const bool remove = wait || (args[4] & PM_REMOVE);
    constexpr std::uint32_t thread_messages_only = 0xffffffffu;
    for (;;) {
        if (media_) { media_->service(memory); }
        const auto output = memory.write(args[0], guest_msg_size);
        std::unique_lock lock(mutex_);
        if (args[1] && args[1] != thread_messages_only) {
            const auto window = windows_.find(args[1]);
            if (window == windows_.end() || window->second.owner != caller) {
                api_error(ERROR_INVALID_WINDOW_HANDLE);
            }
        }
        if (const auto message = poll_message(caller, args, remove)) {
            serialize_message(output, *message);
            return wait && message->message == WM_QUIT ? FALSE : TRUE;
        }
        if (!wait) {
            return FALSE;
        }
        if (media_) {
            // Keep publishing waveOut completion to guest memory when the queue is idle.
            message_changed_.wait_for(lock, std::chrono::milliseconds(10));
        } else {
            message_changed_.wait(lock);
        }
    }
}

std::uint32_t Win32Thunks::Impl::resource_call(Api api, std::span<const std::uint32_t> args, const X86Memory& memory) {
    if (!resources_) {
        const bool resource_lookup = api == Api::FindResource || api == Api::FindResourceWide || api == Api::LoadStringAnsi;
        api_error(resource_lookup ? ERROR_RESOURCE_DATA_NOT_FOUND : ERROR_INVALID_HANDLE);
    }
    try {
        switch (api) {
        case Api::FindResource:
        case Api::FindResourceWide: {
            const bool wide = api == Api::FindResourceWide;
            std::wstring name_storage;
            std::wstring type_storage;
            const auto name = resource_identifier(memory, args[1], wide, name_storage);
            const auto type = resource_identifier(memory, args[2], wide, type_storage);
            return resources_->find(args[0], name, type);
        }
        case Api::LoadStringAnsi: {
            const auto capacity = std::bit_cast<std::int32_t>(args[3]);
            if (capacity <= 0) {
                api_error(ERROR_INVALID_PARAMETER);
            }
            const auto value = bounded_ansi(resources_->load_string(args[0], args[1]),
                                           static_cast<std::size_t>(capacity) - 1);
            const auto output = memory.write(args[2], value.size() + 1);
            std::memcpy(output.data(), value.c_str(), output.size());
            return static_cast<std::uint32_t>(value.size());
        }
        case Api::LoadResource: {
            const auto data = resources_->get(args[0], args[1]);
            static_cast<void>(memory.read(data.address, data.size));
            resources_->mark_loaded(data.address);
            return data.address;
        }
        case Api::LockResource:
            return resources_->lock(args[0]);
        case Api::SizeofResource:
            return resources_->get(args[0], args[1]).size;
        default:
            throw std::logic_error("Invalid resource thunk");
        }
    } catch (const Win32ResourceError& fault) {
        api_error(fault.code);
    }
}

std::uint32_t Win32Thunks::Impl::call(Api api, std::span<const std::uint32_t> args, X86ThreadState& thread,
                                    const X86Memory& memory) {
    switch (api) {
    case Api::CreateFile:
    case Api::CreateFileWide:
        return create_file(api, args, thread, memory);
    case Api::GetFileAttributes: {
        const auto name = widen(memory.string(args[0]));
        const std::lock_guard paths_lock(paths_);
        const auto target = virtual_path(root_, name, current_directory_);
        const auto handle = checked_handle(CreateFileW(target.path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &info, sizeof(info))) {
            api_error(GetLastError());
        }
        if (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            api_error(ERROR_ACCESS_DENIED);
        }
        return info.FileAttributes;
    }
    case Api::SetCurrentDirectoryAnsi: {
        auto name = widen(memory.string(args[0]));
        const std::lock_guard paths_lock(paths_);
        const auto host_root = std::wstring_view(root_.native()).substr(4);
        // The diagnostic receives the absolute path of its input image. Alias only the configured directory.
        if (headless_diagnostics_) {
            std::ranges::replace(name, L'/', L'\\');
            auto requested = std::wstring_view(name);
            if (requested.size() > host_root.size() && requested.back() == L'\\') {
                requested.remove_suffix(1);
            }
            if (equal_ordinal(requested, host_root)) {
                name = L"\\";
            }
        }
        const auto target = virtual_path(root_, std::move(name), current_directory_, PathPurpose::directory);
        current_directory_ = target.path == root_ ? std::wstring{} : target.path.lexically_relative(root_).native();
        return TRUE;
    }
    case Api::GetCurrentDirectoryAnsi: {
        const std::lock_guard paths_lock(paths_);
        const auto path = L"C:\\" + current_directory_;
        const auto required = WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (required == 0) {
            api_error(GetLastError());
        }
        if (args[0] < static_cast<std::uint32_t>(required)) {
            return static_cast<std::uint32_t>(required);
        }
        const auto output = memory.write(args[1], static_cast<std::size_t>(required));
        if (!WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, reinterpret_cast<char*>(output.data()), required,
                                 nullptr, nullptr)) {
            api_error(GetLastError());
        }
        return static_cast<std::uint32_t>(required - 1);
    }
    case Api::CreateDirectoryAnsi: {
        auto name = widen(memory.string(args[0]));
        auto attributes = read_security(memory, args[1]);
        const std::lock_guard paths_lock(paths_);
        const auto target = virtual_path(root_, std::move(name), current_directory_, PathPurpose::create_directory);
        if (headless_diagnostics_) {
            api_error(ERROR_ACCESS_DENIED);
        }
        if (!::CreateDirectoryW(target.path.c_str(), args[1] ? &attributes : nullptr)) {
            api_error(GetLastError());
        }
        return TRUE;
    }
    case Api::GetSpecialFolderPathAnsi: {
        constexpr std::uint32_t csidl_personal = 5;
        constexpr auto directory_name = L"Documents";
        constexpr char guest_path[] = "C:\\Documents";
        const auto output = memory.write(args[1], MAX_PATH);
        if (args[2] != csidl_personal) {
            api_error(ERROR_NOT_SUPPORTED);
        }
        const std::lock_guard paths_lock(paths_);
        const auto root_handle = pin_directory(root_);
        auto folder = lookup_component(root_, directory_name);
        if (!folder) {
            if (!args[3] || headless_diagnostics_) {
                api_error(ERROR_FILE_NOT_FOUND);
            }
            if (!::CreateDirectoryW((root_ / directory_name).c_str(), nullptr)) {
                const auto error = GetLastError();
                if (error != ERROR_ALREADY_EXISTS) {
                    api_error(error);
                }
            }
            folder = lookup_component(root_, directory_name);
            if (!folder) {
                api_error(ERROR_PATH_NOT_FOUND);
            }
        }
        const auto directory = pin_directory(root_ / *folder, ERROR_DIRECTORY);
        std::memcpy(output.data(), guest_path, sizeof(guest_path));
        return TRUE;
    }
    case Api::FindFirst:
        return find_first(args[0], args[1], memory);
    case Api::FindNext:
        return find_next(args[0], args[1], memory);
    case Api::FindClose: {
        const std::lock_guard lock(mutex_);
        if (file_searches_.erase(args[0]) == 0) {
            api_error(ERROR_INVALID_HANDLE);
        }
        return TRUE;
    }
    case Api::ReadFile:
    case Api::WriteFile:
    case Api::SetFilePointer:
        return file_io(api, args, thread, memory);
    case Api::GetFileSize: {
        const auto file = object(args[0], HandleType::file);
        DWORD high{};
        SetLastError(ERROR_SUCCESS);
        const auto low = ::GetFileSize(file->handle.get(), args[1] ? &high : nullptr);
        if (low == INVALID_FILE_SIZE) {
            const auto error = GetLastError();
            if (error != ERROR_SUCCESS) {
                api_error(error);
            }
            // This low DWORD is also a valid result. Clear guest LastError only for the sentinel.
            thread.last_error = ERROR_SUCCESS;
        }
        if (args[1]) {
            write32(memory.write(args[1], sizeof(high)), 0, high);
        }
        return low;
    }
    case Api::CreateFileMappingAnsi:
    case Api::MapFileView:
    case Api::UnmapFileView:
        return file_mapping(api, args, thread);
    case Api::GetFileTime: {
        const auto file = object(args[0], HandleType::file);
        std::array<FILETIME, 3> times{};
        if (!::GetFileTime(file->handle.get(), &times[0], &times[1], &times[2])) {
            api_error(GetLastError());
        }
        std::array<std::span<std::byte>, times.size()> outputs{};
        for (std::size_t i = 0; i < outputs.size(); ++i) {
            if (args[i + 1]) {
                outputs[i] = memory.write(args[i + 1], 8);
            }
        }
        for (std::size_t i = 0; i < outputs.size(); ++i) {
            if (!outputs[i].empty()) {
                write32(outputs[i], 0, times[i].dwLowDateTime);
                write32(outputs[i], 4, times[i].dwHighDateTime);
            }
        }
        return TRUE;
    }
    case Api::FileTimeToLocal: {
        const auto bytes = memory.read(args[0], 8);
        const FILETIME utc{read32(bytes), read32(bytes, 4)};
        FILETIME local{};
        if (!::FileTimeToLocalFileTime(&utc, &local)) {
            api_error(GetLastError());
        }
        const auto output = memory.write(args[1], 8);
        write32(output, 0, local.dwLowDateTime);
        write32(output, 4, local.dwHighDateTime);
        return TRUE;
    }
    case Api::FileTimeToSystem: {
        const auto bytes = memory.read(args[0], 8);
        const FILETIME file_time{read32(bytes), read32(bytes, 4)};
        SYSTEMTIME system{};
        if (!::FileTimeToSystemTime(&file_time, &system)) {
            api_error(GetLastError());
        }
        static_assert(sizeof(SYSTEMTIME) == 16);
        const auto output = memory.write(args[1], sizeof(system));
        std::memcpy(output.data(), &system, sizeof(system));
        return TRUE;
    }
    case Api::GetDateFormatAnsi:
    case Api::GetTimeFormatAnsi: {
        SYSTEMTIME time{};
        static_assert(sizeof(time) == 16);
        if (args[2]) {
            const auto input = memory.read(args[2], sizeof(time));
            std::memcpy(&time, input.data(), sizeof(time));
        } else {
            time = local_system_time(timing_.system_file_time());
        }
        const auto format = args[3] ? std::string(memory.string(args[3])) : std::string{};
        const auto capacity = std::bit_cast<std::int32_t>(args[5]);
        const auto output = args[4] && capacity > 0 ? memory.write(args[4], static_cast<std::size_t>(capacity)) :
                                                       std::span<std::byte>{};
        const auto format_time = api == Api::GetDateFormatAnsi ? &::GetDateFormatA : &::GetTimeFormatA;
        const auto count = format_time(args[0], args[1], &time, args[3] ? format.c_str() : nullptr,
                                       reinterpret_cast<char*>(output.data()), capacity);
        if (!count) {
            api_error(GetLastError());
        }
        return static_cast<std::uint32_t>(count);
    }
    case Api::CloseHandle: {
        const std::lock_guard lock(mutex_);
        if (handles_.erase(args[0]) == 0) {
            api_error(ERROR_INVALID_HANDLE);
        }
        return TRUE;
    }
    case Api::GetLastError:
        return thread.last_error;
    case Api::CreateEvent:
    case Api::CreateSemaphore:
    case Api::CreateMutex:
        return create_waitable(api, args, thread, memory);
    case Api::ReleaseMutex: {
        const auto mutex = object(args[0], HandleType::mutex);
        if (headless_diagnostics_) {
            const std::lock_guard lock(mutex_);
            if (!mutex->mutex_depth || mutex->mutex_owner != current_guest_thread_id()) {
                api_error(ERROR_NOT_OWNER);
            }
            if (--mutex->mutex_depth == 0) {
                mutex->mutex_owner = 0;
                SetEvent(mutex->handle.get());
            }
            return TRUE;
        }
        if (!ReleaseMutex(mutex->handle.get())) {
            api_error(GetLastError());
        }
        return TRUE;
    }
    case Api::ReleaseSemaphore: {
        const auto semaphore = object(args[0], HandleType::semaphore);
        const auto output = args[2] ? memory.write(args[2], sizeof(std::uint32_t)) : std::span<std::byte>{};
        LONG previous{};
        if (!ReleaseSemaphore(semaphore->handle.get(), std::bit_cast<LONG>(args[1]), args[2] ? &previous : nullptr)) {
            api_error(GetLastError());
        }
        if (args[2]) {
            write32(output, 0, std::bit_cast<std::uint32_t>(previous));
        }
        return TRUE;
    }
    case Api::WaitForMultipleObjects:
        return wait_for_multiple(args, memory);
    case Api::SetEvent:
    case Api::ResetEvent: {
        const auto event = object(args[0], HandleType::event);
        if (!(api == Api::SetEvent ? SetEvent(event->handle.get()) : ResetEvent(event->handle.get()))) {
            api_error(GetLastError());
        }
        return TRUE;
    }
    case Api::WaitForSingleObject: {
        const auto target = object(args[0]);
        const auto status = WaitForSingleObject(target->handle.get(), headless_diagnostics_ ? 0 : args[1]);
        report_wait_timeout(status, {args.first(1), args[1], false});
        if (status == WAIT_FAILED) {
            api_error(GetLastError());
        }
        return status;
    }
    case Api::InterlockedDecrement: {
        static_assert(sizeof(LONG) == sizeof(std::uint32_t) && alignof(LONG) == 4);
        const auto address = args[0];
        const auto bytes = memory.write(address, sizeof(LONG));
        if (address % alignof(LONG) || reinterpret_cast<std::uintptr_t>(bytes.data()) % alignof(LONG)) {
            throw X86MemoryFault("InterlockedDecrement requires aligned guest and host addresses",
                                 {X86MemoryAccess::write, address, sizeof(LONG)});
        }
        // Use the Windows atomic primitive on guest storage without requiring a live C++ atomic object.
        return std::bit_cast<std::uint32_t>(::InterlockedDecrement(reinterpret_cast<volatile LONG*>(bytes.data())));
    }
    case Api::InitializeCriticalSection:
    case Api::EnterCriticalSection:
    case Api::LeaveCriticalSection:
    case Api::DeleteCriticalSection:
        return critical_section(api, args[0], memory);
    case Api::RegisterClassExAnsi:
        return register_window_class(args[0], memory);
    case Api::RegisterSessionNotification:
    case Api::UnregisterSessionNotification: {
        const std::lock_guard lock(mutex_);
        const auto window = windows_.find(args[0]);
        if (window == windows_.end() || window->second.destroying) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        auto& registration = window->second;
        if (api == Api::UnregisterSessionNotification) {
            if (!registration.session_registrations) {
                api_error(ERROR_FILE_NOT_FOUND);
            }
            --registration.session_registrations;
            return TRUE;
        }
        if (args[1] > 1) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        if (registration.session_registrations == std::numeric_limits<std::uint32_t>::max()) {
            api_error(ERROR_NOT_ENOUGH_MEMORY);
        }
        if (!registration.session_registrations) {
            registration.all_sessions = args[1] == 1;
        }
        ++registration.session_registrations;
        thread.last_error = ERROR_SUCCESS;
        return TRUE;
    }
    case Api::AdjustWindowRectEx: {
        const auto bytes = memory.write(args[0], 16);
        RECT rectangle{std::bit_cast<std::int32_t>(read32(bytes, 0)),
                       std::bit_cast<std::int32_t>(read32(bytes, 4)),
                       std::bit_cast<std::int32_t>(read32(bytes, 8)),
                       std::bit_cast<std::int32_t>(read32(bytes, 12))};
        SetLastError(ERROR_SUCCESS);
        if (!::AdjustWindowRectEx(&rectangle, args[1], args[2] != 0, args[3])) {
            const auto error = GetLastError();
            if (error != ERROR_SUCCESS) {
                api_error(error);
            }
            return FALSE;
        }
        write32(bytes, 0, static_cast<std::uint32_t>(rectangle.left));
        write32(bytes, 4, static_cast<std::uint32_t>(rectangle.top));
        write32(bytes, 8, static_cast<std::uint32_t>(rectangle.right));
        write32(bytes, 12, static_cast<std::uint32_t>(rectangle.bottom));
        return TRUE;
    }
    case Api::CreateWindow:
    case Api::DestroyWindow:
    case Api::PostMessage:
    case Api::PostQuitMessage:
    case Api::PeekMessage:
    case Api::GetMessage:
    case Api::DispatchMessage:
    case Api::GetClientRect:
    case Api::ClientToScreen:
    case Api::ScreenToClient:
        return window_call(api, args, memory);
    case Api::LoadCursorAnsi: {
        if (args[0] || args[1] > UINT16_MAX) {
            api_error(ERROR_NOT_SUPPORTED);
        }
        const auto ordinal = std::ranges::find(stock_cursors, args[1]);
        if (ordinal == stock_cursors.end()) {
            api_error(ERROR_RESOURCE_NAME_NOT_FOUND);
        }
        SetLastError(ERROR_SUCCESS);
        if (!::LoadCursorW(nullptr, MAKEINTRESOURCEW(args[1]))) {
            const auto error = GetLastError();
            if (error != ERROR_SUCCESS) {
                api_error(error);
            }
            return 0;
        }
        // Keep only the ordinal in a guest handle, separate from the f2b00000 icon tokens.
        const std::lock_guard lock(mutex_);
        issued_stock_cursors_[static_cast<std::size_t>(ordinal - stock_cursors.begin())] = true;
        return stock_cursor_token_base + args[1];
    }
    case Api::LoadCursorFromFileAnsi: {
        if (args[0] <= UINT16_MAX) {
            return 0;
        }
        const auto name = memory.string(args[0]);
        if (name.empty()) {
            api_error(ERROR_FILE_NOT_FOUND);
        }
        const std::lock_guard paths_lock(paths_);
        const auto target = virtual_path(root_, widen(name), current_directory_);
        const auto file = checked_handle(CreateFileW(target.path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &info, sizeof(info))) {
            api_error(GetLastError());
        }
        if (info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
            api_error(ERROR_ACCESS_DENIED);
        }
        // Keep the file and every parent pinned while the native loader validates the cursor data.
        SetLastError(thread.last_error);
        const auto cursor = ::LoadCursorFromFileW(target.path.c_str());
        const auto error = GetLastError();
        if (!cursor) {
            api_error(error);
        }
        ::DestroyCursor(cursor);
        const std::lock_guard lock(mutex_);
        if (next_file_cursor_ == end_file_cursor) {
            api_error(ERROR_NOT_ENOUGH_MEMORY);
        }
        thread.last_error = error;
        return next_file_cursor_++;
    }
    case Api::GetCursor:
    case Api::SetCursor: {
        const std::lock_guard lock(mutex_);
        auto& current = active_guest_thread && active_guest_thread->owner == this ?
            active_guest_thread->cursor_handle : main_cursor_handle_;
        if (api == Api::GetCursor) {
            return current;
        }
        const auto token = args[0];
        if (!cursor_issued(token)) {
            api_error(ERROR_INVALID_CURSOR_HANDLE);
        }
        return std::exchange(current, token);
    }
    case Api::SetClassLongAnsi: {
        const std::lock_guard lock(mutex_);
        const auto window = windows_.find(args[0]);
        if (window == windows_.end()) {
            api_error(ERROR_INVALID_WINDOW_HANDLE);
        }
        const auto registered = std::ranges::find(window_classes_, window->second.class_atom, &WindowClass::atom);
        if (std::bit_cast<std::int32_t>(args[1]) != GCLP_HCURSOR || registered == window_classes_.end()) {
            api_error(ERROR_NOT_SUPPORTED);
        }
        if (!cursor_issued(args[2])) {
            api_error(ERROR_INVALID_CURSOR_HANDLE);
        }
        constexpr std::size_t cursor_offset = 28; // WNDCLASSEXA::hCursor on x86.
        const auto previous = read32(registered->record, cursor_offset);
        write32(registered->record, cursor_offset, args[2]);
        thread.last_error = ERROR_SUCCESS;
        return previous;
    }
    case Api::GetStockObject: {
        const auto index = std::bit_cast<std::int32_t>(args[0]);
        if (index < WHITE_BRUSH || index > DC_PEN || (index > NULL_PEN && index < OEM_FIXED_FONT)) {
            return 0;
        }
        SetLastError(ERROR_SUCCESS);
        if (!::GetStockObject(index)) {
            const auto error = GetLastError();
            if (error != ERROR_SUCCESS) {
                api_error(error);
            }
            return 0;
        }
        constexpr std::uint32_t stock_gdi_token_base = 0xf2d00000u;
        return stock_gdi_token_base + args[0];
    }
    case Api::ClipCursor:
    case Api::GetClipCursor:
    case Api::GetCursorPos:
        return cursor_call(api, args[0], memory);
    case Api::RegOpenKey:
    case Api::RegQueryValue:
    case Api::RegSetValue:
    case Api::RegEnumKey:
    case Api::RegCloseKey:
        try {
            const auto operation = api == Api::RegEnumKey ? RegistryCall::enumerate :
                static_cast<RegistryCall>(static_cast<std::uint32_t>(api) - static_cast<std::uint32_t>(Api::RegOpenKey));
            return registry_.call(operation, args, memory);
        } catch (const X86MemoryFault& fault) {
            trace_guest_memory_fault(thread, fault);
            return ERROR_NOACCESS;
        }
    case Api::RegOpenKeyAnsi:
        try {
            // The Windows 3.1 form is RegOpenKeyExA with no options and the maximum access.
            const std::array<std::uint32_t, 5> expanded{args[0], args[1], 0, MAXIMUM_ALLOWED, args[2]};
            return registry_.call(RegistryCall::open, expanded, memory);
        } catch (const X86MemoryFault& fault) {
            trace_guest_memory_fault(thread, fault);
            return ERROR_NOACCESS;
        }
    case Api::QueryPerformanceCounter:
    case Api::QueryPerformanceFrequency: {
        const auto output = memory.write(args[0], 8);
        const auto value = api == Api::QueryPerformanceCounter ? timing_.counter() : Win32Timing::frequency;
        write32(output, 0, static_cast<std::uint32_t>(value));
        write32(output, 4, static_cast<std::uint32_t>(value >> 32));
        return TRUE;
    }
    case Api::GetSystemTimeAsFileTime: {
        const auto output = memory.write(args[0], 8);
        const auto value = timing_.system_file_time();
        write32(output, 0, static_cast<std::uint32_t>(value));
        write32(output, 4, static_cast<std::uint32_t>(value >> 32));
        return 0;
    }
    case Api::GetSystemTime: {
        const auto output = memory.write(args[0], sizeof(SYSTEMTIME));
        const auto ticks = timing_.system_file_time();
        const FILETIME time{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
        SYSTEMTIME utc{};
        if (!::FileTimeToSystemTime(&time, &utc)) {
            throw std::runtime_error("The guest clock is outside the SYSTEMTIME range");
        }
        std::memcpy(output.data(), &utc, sizeof(utc));
        return 0;
    }
    case Api::GetLocalTime: {
        static_assert(sizeof(SYSTEMTIME) == 16);
        const auto output = memory.write(args[0], sizeof(SYSTEMTIME));
        const auto local = local_system_time(timing_.system_file_time());
        std::memcpy(output.data(), &local, sizeof(local));
        return 0;
    }
    case Api::GetCurrentProcessId:
        return guest_process_id;
    case Api::GetCurrentThreadId:
        return current_guest_thread_id();
    case Api::GetUserDefaultLangId:
        return static_cast<std::uint32_t>(::GetUserDefaultLangID());
    case Api::CoInitialize:
    case Api::CoUninitialize: {
        const std::lock_guard lock(mutex_);
        // Track apartment setup for the active guest thread without initializing native COM.
        auto& count = com_initializations();
        if (api == Api::CoUninitialize) {
            if (count) {
                --count;
            }
            return 0;
        }
        if (args[0]) {
            return static_cast<std::uint32_t>(E_INVALIDARG);
        }
        if (count == std::numeric_limits<std::uint32_t>::max()) {
            return static_cast<std::uint32_t>(E_OUTOFMEMORY);
        }
        return count++ == 0 ? S_OK : S_FALSE;
    }
    case Api::TlsAlloc:
    case Api::TlsGetValue:
    case Api::TlsSetValue:
    case Api::TlsFree:
        return tls_call(api, args, thread);
    case Api::GetTickCount:
        return timing_.tick_count();
    case Api::GetVersionExAnsi: {
        const auto size = read32(memory.read(args[0], 4));
        if (!valid_ansi_version_size(size)) {
            api_error(ERROR_INSUFFICIENT_BUFFER);
        }
        const auto output = memory.write(args[0], size);
        OSVERSIONINFOEXA version{};
        version.dwOSVersionInfoSize = size;
        if (!query_ansi_os_version(version)) {
            api_error(GetLastError());
        }
        std::memcpy(output.data(), &version, size);
        return TRUE;
    }
    case Api::SystemParametersInfoAnsi: {
        if (args[0] != SPI_GETMOUSEKEYS) {
            api_error(ERROR_NOT_SUPPORTED);
        }
        if (args[1] != guest_mouse_keys_size || read32(memory.read(args[2], 4)) != guest_mouse_keys_size) {
            api_error(ERROR_INVALID_PARAMETER);
        }
        const auto output = memory.write(args[2], guest_mouse_keys_size);
        MOUSEKEYS settings{};
        settings.cbSize = guest_mouse_keys_size;
        if (!::SystemParametersInfoA(SPI_GETMOUSEKEYS, guest_mouse_keys_size, &settings, 0)) {
            api_error(GetLastError());
        }
        std::memcpy(output.data(), &settings, output.size());
        return TRUE;
    }
    case Api::Sleep:
        timing_.sleep(args[0]);
        return 0;
    case Api::FindResource:
    case Api::FindResourceWide:
    case Api::LoadStringAnsi:
    case Api::LoadResource:
    case Api::LockResource:
    case Api::SizeofResource:
        return resource_call(api, args, memory);
    case Api::Rand:
    case Api::Srand:
    case Api::Rand71:
    case Api::Srand71: {
        const std::lock_guard lock(mutex_);
        // The older msvcrt shim keeps its process-wide sequence. MSVCR71 uses one sequence per guest thread.
        const bool crt71 = api == Api::Rand71 || api == Api::Srand71;
        auto& legacy_state = active_guest_thread && active_guest_thread->owner == this
            ? active_guest_thread->crt71_random_state : main_crt71_random_state_;
        auto& state = crt71 ? legacy_state : random_state_;
        if (api == Api::Srand || api == Api::Srand71) {
            state = args[0];
            return 0;
        }
        state = state * 214013u + 2531011u;
        return (state >> 16) & 0x7fffu;
    }
    }
    throw std::logic_error("Unknown Win32 thunk");
}

std::uint32_t Win32Thunks::Impl::file_mapping(Api api, std::span<const std::uint32_t> args,
                                             X86ThreadState& thread) try {
    if (api == Api::CreateFileMappingAnsi) {
        const auto file = object(args[0], HandleType::file);
        if (args[1] || args[2] != PAGE_READONLY || args[5]) {
            api_error(ERROR_NOT_SUPPORTED);
        }
        // The section cannot extend a file if another process changes its size after our query.
        if (!file->file_read_only) {
            api_error(ERROR_ACCESS_DENIED);
        }
        LARGE_INTEGER file_size{};
        if (!::GetFileSizeEx(file->handle.get(), &file_size)) {
            api_error(GetLastError());
        }
        const auto maximum = (std::uint64_t{args[3]} << 32) | args[4];
        const auto length = static_cast<std::uint64_t>(file_size.QuadPart);
        if (maximum > length) {
            api_error(ERROR_NOT_ENOUGH_MEMORY);
        }
        auto handle = checked_handle(::CreateFileMappingW(file->handle.get(), nullptr, PAGE_READONLY,
                                                          args[3], args[4], nullptr));
        const auto token = insert(std::make_shared<Object>(
            Object{HandleType::file_mapping, std::move(handle), maximum ? maximum : length}));
        thread.last_error = ERROR_SUCCESS;
        return token;
    }
    if (api == Api::UnmapFileView) {
        if (!unmap_file_view_(args[0])) {
            api_error(ERROR_INVALID_ADDRESS);
        }
        return TRUE;
    }

    const auto mapping = object(args[0], HandleType::file_mapping);
    if (args[1] != FILE_MAP_READ) {
        api_error(ERROR_ACCESS_DENIED);
    }
    const auto offset = (std::uint64_t{args[2]} << 32) | args[3];
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    if (offset % system.dwAllocationGranularity) {
        api_error(ERROR_MAPPED_ALIGNMENT);
    }
    if (offset >= mapping->mapping_size || args[4] > mapping->mapping_size - offset) {
        api_error(ERROR_ACCESS_DENIED);
    }
    const auto size = args[4] ? args[4] : mapping->mapping_size - offset;
    if (size > file_view_limit) {
        api_error(ERROR_NOT_ENOUGH_MEMORY);
    }
    const auto size_bytes = static_cast<std::size_t>(size);
    const std::unique_ptr<const std::byte, UnmapNativeView> native_view(
        static_cast<const std::byte*>(::MapViewOfFile(mapping->handle.get(), FILE_MAP_READ, args[2], args[3],
                                                     size_bytes)));
    if (!native_view) {
        api_error(GetLastError());
    }
    const auto address = map_file_view_({native_view.get(), size_bytes});
    if (!address) {
        api_error(ERROR_NOT_ENOUGH_MEMORY);
    }
    return address;
} catch (const std::bad_alloc&) {
    api_error(ERROR_NOT_ENOUGH_MEMORY);
}

Win32Thunks::Win32Thunks(const std::filesystem::path& data_directory, MessageHandler handler,
                         std::shared_ptr<Win32Media> media, Win32ThunkOptions options)
    : impl_(std::make_unique<Impl>(data_directory, std::move(handler), std::move(media), std::move(options))) {}

Win32Thunks::~Win32Thunks() {
    impl_->shutdown_guest_threads();
}

std::optional<std::vector<std::byte>> Win32Thunks::read_sandbox_file(
    std::string_view guest_path, std::size_t max_bytes) const {
    return impl_->read_sandbox_file(guest_path, max_bytes);
}

std::span<const Pe32ImportThunk> Win32Thunks::file_mapping_imports() noexcept {
    return std::span(import_table).subspan(first_mapping_api, end_mapping_api - first_mapping_api);
}

void Win32Thunks::configure_file_mappings(ReadOnlyFileMapper map, FileViewUnmapper unmap) {
    impl_->configure_file_mappings(std::move(map), std::move(unmap));
}

bool Win32Thunks::com_initialized() const { return impl_->com_initialized(); }

void Win32Thunks::configure_process_heap(std::uint32_t guest_base, std::span<std::byte> arena) {
    impl_->configure_process_heap(guest_base, arena);
}

std::span<const Pe32ImportThunk> Win32Thunks::main_module_imports() noexcept {
    return module_imports;
}

void Win32Thunks::configure_main_module(std::uint32_t guest_base, std::wstring name) {
    impl_->configure_main_module(guest_base, std::move(name));
}

void Win32Thunks::add_guest_module(std::uint32_t guest_base, std::wstring basename) {
    impl_->add_guest_module(guest_base, std::move(basename));
}

std::span<const Pe32ImportThunk> Win32Thunks::guest_thread_imports() noexcept {
    return thread_imports;
}

void Win32Thunks::configure_wait_timeout_reporter(WaitTimeoutReporter reporter) {
    impl_->configure_wait_timeout_reporter(std::move(reporter));
}

class Win32Thunks::GuestThreadContext::Impl {
public:
    Impl(const void* owner, std::uint32_t id) : state{owner, id} {}

    GuestThreadLocalState state;
    std::shared_ptr<Object> completion;
};

Win32Thunks::GuestThreadContext::GuestThreadContext(const void* owner, std::uint32_t id)
    : impl_(std::make_unique<Impl>(owner, id)) {}

Win32Thunks::GuestThreadContext::~GuestThreadContext() = default;

std::uint32_t Win32Thunks::GuestThreadContext::id() const noexcept {
    return impl_->state.id;
}

std::unique_ptr<Win32Thunks::GuestThreadContext> Win32Thunks::create_guest_thread_context() {
    return std::unique_ptr<GuestThreadContext>(new GuestThreadContext(impl_.get(), impl_->next_guest_thread_context_id()));
}

void Win32Thunks::with_guest_thread_context(GuestThreadContext& context, const std::function<void()>& execute) {
    if (context.impl_->state.owner != impl_.get()) {
        throw std::invalid_argument("Guest thread context belongs to a different runtime");
    }
    const ScopedGuestThread scope(context.impl_->state);
    execute();
}

std::uint32_t Win32Thunks::current_guest_thread_id() const noexcept { return impl_->current_guest_thread_id(); }

std::string Win32Thunks::guest_current_directory() const { return impl_->guest_current_directory(); }

std::uint32_t Win32Thunks::create_guest_thread_handle(GuestThreadContext& context) {
    return impl_->create_thread_handle(context.impl_->completion);
}

bool Win32Thunks::is_guest_thread_handle(const GuestThreadContext& context, std::uint32_t handle) const {
    return impl_->is_thread_handle(context.impl_->completion, handle);
}

void Win32Thunks::complete_guest_thread(GuestThreadContext& context) {
    impl_->complete_thread(context.impl_->completion.get(), context.id());
}

bool Win32Thunks::critical_section_would_block(std::uint32_t address) const {
    return impl_->critical_section_would_block(address);
}

Win32Thunks::CooperativeWaitPoll Win32Thunks::poll_cooperative_wait(std::span<const std::uint32_t> handles,
                                                                  bool wait_all) {
    return impl_->poll_cooperative_wait(handles, wait_all);
}

void Win32Thunks::configure_guest_thread_executor(GuestThreadExecutor executor, std::size_t max_workers) {
    impl_->configure_guest_thread_executor(std::move(executor), max_workers);
}

void Win32Thunks::shutdown_guest_threads() noexcept {
    impl_->shutdown_guest_threads();
}

bool Win32Thunks::post_host_window_message(std::uint32_t guest_window, const HostWindowMessage& message) {
    return impl_->post_host_window_message(guest_window, message);
}

bool Win32Thunks::owns_live_top_level_window(std::uint32_t guest_window) const {
    return impl_->owns_live_top_level_window(guest_window);
}

void Win32Thunks::post_primary_host_window_message(const HostWindowMessage& message) {
    impl_->post_primary_host_window_message(message);
}

std::optional<Win32Thunks::PrimaryWindow> Win32Thunks::primary_window() const { return impl_->primary_window(); }

bool Win32Thunks::thread_message_pending() const { return impl_->thread_message_pending(); }

void Win32Thunks::post_translated_message(const X86WindowMessage& message) { impl_->post_translated_message(message); }

std::optional<bool> Win32Thunks::exchange_window_visibility(std::uint32_t guest_window, bool visible) {
    return impl_->exchange_window_visibility(guest_window, visible);
}

bool Win32Thunks::has_live_window() const { return impl_->has_live_window(); }

std::optional<Win32Thunks::WindowDispatch> Win32Thunks::plan_window_dispatch(const X86ThreadState& thread,
                                                                            const X86Memory& memory) {
    if (thread.eip != import_table[static_cast<std::size_t>(Api::DispatchMessage)].guest_address) {
        return std::nullopt;
    }
    return impl_->plan_window_dispatch(read32(memory.read(thread.esp, 8), 4), memory);
}

std::span<const Pe32ImportThunk> Win32Thunks::imports() noexcept {
    static const auto entries = [] {
        std::array<Pe32ImportThunk, import_table.size() - (end_mapping_api - first_mapping_api) +
                                    Win32Media::import_count> result{};
        // Keep the original public core/WinMM order and append newer core exports after it.
        constexpr auto appended = import_table.begin() + static_cast<std::size_t>(Api::GetSystemTimeAsFileTime);
        const auto media = std::copy(import_table.begin(), appended, result.begin());
        const auto next = std::ranges::copy(Win32Media::imports(), media).out;
        const auto appended_core = std::copy(appended, import_table.begin() + first_mapping_api, next);
        std::copy(import_table.begin() + end_mapping_api, import_table.end(), appended_core);
        return result;
    }();
    return entries;
}

std::optional<Win32ThunkDescription> Win32Thunks::describe(std::uint32_t guest_address) const noexcept {
    if (const auto index = api_index(guest_address);
        index && (!is_mapping_api(*index) || impl_->file_mappings_configured())) {
        const auto& entry = import_table[*index];
        return Win32ThunkDescription{entry.module, entry.symbol};
    }
    return impl_->describe_extension(guest_address);
}

bool Win32Thunks::invoke(X86ThreadState& thread, const X86Memory& memory, bool* unimplemented) {
    if (unimplemented) {
        *unimplemented = false;
    }
    const auto index = api_index(thread.eip);
    if (!index || (is_mapping_api(*index) && !impl_->file_mappings_configured())) {
        return impl_->invoke_extension(thread, memory, unimplemented);
    }

    const auto& definition = definitions[*index];
    auto dispatch = [&](std::span<const std::uint32_t> args) {
        const auto api = static_cast<Api>(*index);
        const auto live = [&] {
            try {
                return impl_->call(api, args, thread, memory);
            } catch (const X86MemoryFault& fault) {
                trace_guest_memory_fault(thread, fault);
                thread.last_error = ERROR_NOACCESS;
                return definition.failure;
            } catch (const ApiError& error) {
                thread.last_error = error.code;
                return definition.failure;
            }
        };
        if (auto* trace = impl_->trace()) {
            if (const auto name = trace_api(api); !name.empty()) {
                std::array<std::uint32_t, 5> traced_args{};
                auto observed_args = args;
                if (api == Api::ClientToScreen || api == Api::ScreenToClient) {
                    try {
                        const auto point = memory.read(args[1], 8);
                        traced_args = {args[0], args[1], read32(point, 0), read32(point, 4)};
                        observed_args = std::span(traced_args).first(4);
                    } catch (const X86MemoryFault&) {
                        // The live thunk owns access checks and the guest's LastError.
                    }
                } else if (api == Api::GetVersionExAnsi) {
                    try {
                        traced_args = {args[0], read32(memory.read(args[0], 4))};
                        observed_args = std::span(traced_args).first(2);
                    } catch (const X86MemoryFault&) {
                        // The live thunk owns access checks and the guest's LastError.
                    }
                } else if (api == Api::SystemParametersInfoAnsi && args[0] == SPI_GETMOUSEKEYS &&
                           args[1] == guest_mouse_keys_size) {
                    try {
                        traced_args = {args[0], args[1], args[2], args[3], read32(memory.read(args[2], 4))};
                        observed_args = traced_args;
                    } catch (const X86MemoryFault&) {
                        // The live thunk owns access checks and the guest's LastError.
                    }
                }
                return x86_abi::observe(*trace, name, observed_args, thread, memory, live,
                                       [&](std::uint32_t eax) { return trace_output(api, observed_args, eax); });
            }
        }
        return live();
    };
    if (definition.caller_cleanup) {
        x86_abi::cdecl_call(thread, memory, definition.arity, dispatch);
    } else {
        x86_abi::stdcall(thread, memory, definition.arity, dispatch);
    }
    return true;
}

} // namespace pirates
