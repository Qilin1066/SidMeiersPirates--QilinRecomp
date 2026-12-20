#include "fsr.hpp"

#include <windows.h>

#include <stdexcept>
#include <string>
#include <system_error>

namespace pirates {

void launch_magpie(const std::filesystem::path& magpie_exe) {
    const auto filename = magpie_exe.filename();
    if (CompareStringOrdinal(filename.c_str(), -1, L"Magpie.exe", -1, TRUE) != CSTR_EQUAL) {
        throw std::invalid_argument("Select Magpie.exe from an extracted Magpie release.");
    }

    const auto executable = std::filesystem::absolute(magpie_exe);
    if (!std::filesystem::is_regular_file(executable)) {
        throw std::invalid_argument("Magpie.exe could not be found at the selected path.");
    }

    const auto working_directory = executable.parent_path();
    std::wstring command_line = L"\"" + executable.native() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, working_directory.c_str(), &startup, &process)) {
        const auto error = GetLastError();
        throw std::system_error(static_cast<int>(error), std::system_category(),
                                "Could not start Magpie");
    }

    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}

}  // namespace pirates
