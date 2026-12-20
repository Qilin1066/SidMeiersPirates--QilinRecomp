#include "dxvk.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace pirates {
namespace {

namespace fs = std::filesystem;

constexpr DWORD read_shares = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr std::string_view ownership_marker = "Qilin Pirates DXVK installation v1";
constexpr unsigned long long max_dll_size = 128 * 1024 * 1024;

class FileHandle {
public:
    explicit FileHandle(HANDLE handle) : handle_(handle) {}
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;

    ~FileHandle() {
        if (valid()) {
            CloseHandle(handle_);
        }
    }

    bool valid() const { return handle_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return handle_; }

private:
    HANDLE handle_;
};

[[noreturn]] void fail_windows(const char* operation, DWORD error = GetLastError()) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

bool is_missing(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

class StagedFile {
public:
    explicit StagedFile(const fs::path& directory) {
        if (GetTempFileNameW(directory.c_str(), L"qdx", 0, name_.data()) == 0) {
            fail_windows("Create a staging file in the game directory");
        }
    }

    StagedFile(const StagedFile&) = delete;
    StagedFile& operator=(const StagedFile&) = delete;
    ~StagedFile() { DeleteFileW(name_.data()); }

    const wchar_t* path() const { return name_.data(); }

private:
    std::array<wchar_t, MAX_PATH> name_{};
};

fs::path marker_path(fs::path dll_path) {
    dll_path += L":QilinPiratesDXVK";
    return dll_path;
}

bool has_marker(const fs::path& dll_path) {
    const FileHandle marker(CreateFileW(marker_path(dll_path).c_str(), GENERIC_READ,
                                        read_shares, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!marker.valid()) {
        const DWORD error = GetLastError();
        if (is_missing(error) || error == ERROR_INVALID_NAME || error == ERROR_NOT_SUPPORTED) {
            return false;
        }
        fail_windows("Read DXVK ownership marker", error);
    }

    std::array<char, ownership_marker.size() + 1> buffer{};
    DWORD read = 0;
    if (!ReadFile(marker.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
        fail_windows("Read DXVK ownership marker");
    }
    return std::string_view(buffer.data(), read) == ownership_marker;
}

std::vector<char> read_dll(HANDLE file) {
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length)) {
        fail_windows("Read D3D9 DLL size");
    }
    if (length.QuadPart <= 0 || static_cast<unsigned long long>(length.QuadPart) > max_dll_size) {
        throw std::runtime_error("The selected D3D9 DLL has an invalid size.");
    }

    std::vector<char> bytes(static_cast<std::size_t>(length.QuadPart));
    DWORD read = 0;
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) {
        fail_windows("Read D3D9 DLL");
    }
    if (read != bytes.size()) {
        throw std::runtime_error("The D3D9 DLL changed while it was being read.");
    }
    return bytes;
}

bool is_x86_dll(const std::vector<char>& bytes) {
    IMAGE_DOS_HEADER dos{};
    if (bytes.size() < sizeof(dos)) {
        return false;
    }
    std::memcpy(&dos, bytes.data(), sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < static_cast<LONG>(sizeof(dos))) {
        return false;
    }

    const auto pe_offset = static_cast<std::size_t>(dos.e_lfanew);
    IMAGE_NT_HEADERS32 header{};
    if (pe_offset > bytes.size() || bytes.size() - pe_offset < sizeof(header)) {
        return false;
    }
    std::memcpy(&header, bytes.data() + pe_offset, sizeof(header));
    if (header.Signature != IMAGE_NT_SIGNATURE || header.FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
        header.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        (header.FileHeader.Characteristics & IMAGE_FILE_DLL) == 0 ||
        header.FileHeader.SizeOfOptionalHeader < sizeof(header.OptionalHeader) ||
        header.FileHeader.NumberOfSections == 0) {
        return false;
    }

    const auto section_offset = pe_offset + sizeof(header.Signature) + sizeof(header.FileHeader) +
                                header.FileHeader.SizeOfOptionalHeader;
    return section_offset <= bytes.size() &&
           header.FileHeader.NumberOfSections <= (bytes.size() - section_offset) / sizeof(IMAGE_SECTION_HEADER);
}

std::vector<char> read_source(const fs::path& dll_path) {
    const FileHandle source(CreateFileW(dll_path.c_str(), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!source.valid()) {
        fail_windows("Open the selected DXVK DLL");
    }
    auto bytes = read_dll(source.get());
    if (!is_x86_dll(bytes)) {
        throw std::runtime_error("Select the 32-bit d3d9.dll from the DXVK release's x32 folder.");
    }
    return bytes;
}

void write_file(const fs::path& path, std::string_view bytes, DWORD disposition, const char* operation) {
    const FileHandle output(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, disposition,
                                        FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!output.valid()) {
        fail_windows(operation);
    }
    DWORD written = 0;
    const DWORD size = static_cast<DWORD>(bytes.size());
    if (!WriteFile(output.get(), bytes.data(), size, &written, nullptr)) {
        fail_windows(operation);
    }
    if (written != size) {
        fail_windows(operation, ERROR_WRITE_FAULT);
    }
    if (!FlushFileBuffers(output.get())) {
        fail_windows(operation);
    }
}

bool is_regular_file(HANDLE file) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info)) {
        fail_windows("Inspect the game-directory D3D9 DLL");
    }
    return (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
}

} // namespace

void install_dxvk(const fs::path& game_directory, const fs::path& dxvk_dll) {
    const auto destination = fs::absolute(game_directory) / L"d3d9.dll";
    const DWORD attributes = GetFileAttributesW(destination.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        throw std::runtime_error("The game directory already contains d3d9.dll.");
    }
    const DWORD attributes_error = GetLastError();
    if (!is_missing(attributes_error)) {
        fail_windows("Check the game directory for d3d9.dll", attributes_error);
    }

    const auto bytes = read_source(dxvk_dll);
    StagedFile stage(destination.parent_path());
    write_file(stage.path(), std::string_view(bytes.data(), bytes.size()), TRUNCATE_EXISTING,
               "Write the staged DXVK DLL");
    // Attach ownership to the staged DLL so the final, no-replace rename publishes both together.
    write_file(marker_path(stage.path()), ownership_marker, CREATE_NEW,
               "Write the DXVK ownership marker (the game drive must support named file streams)");
    if (!MoveFileExW(stage.path(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        fail_windows("Install d3d9.dll beside the game executable");
    }
}

void remove_dxvk(const fs::path& game_directory, const fs::path& dxvk_dll) {
    const auto destination = fs::absolute(game_directory) / L"d3d9.dll";
    const FileHandle installed(CreateFileW(destination.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!installed.valid()) {
        const DWORD error = GetLastError();
        if (is_missing(error)) {
            return;
        }
        fail_windows("Open the installed DXVK DLL for removal", error);
    }

    if (!is_regular_file(installed.get()) || !has_marker(destination)) {
        throw std::runtime_error("The existing d3d9.dll is not owned by this launcher.");
    }
    if (read_dll(installed.get()) != read_source(dxvk_dll)) {
        throw std::runtime_error("Select the original DXVK DLL used for this installation before removing it.");
    }

    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(installed.get(), FileDispositionInfo, &disposition, sizeof(disposition))) {
        fail_windows("Remove the installed DXVK DLL");
    }
}

bool is_dxvk_installed(const fs::path& game_directory) {
    const auto destination = fs::absolute(game_directory) / L"d3d9.dll";
    const FileHandle installed(CreateFileW(destination.c_str(), FILE_READ_ATTRIBUTES, read_shares,
                                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!installed.valid()) {
        const DWORD error = GetLastError();
        if (is_missing(error)) {
            return false;
        }
        fail_windows("Inspect the game-directory D3D9 DLL", error);
    }

    return is_regular_file(installed.get()) && has_marker(destination);
}

} // namespace pirates
