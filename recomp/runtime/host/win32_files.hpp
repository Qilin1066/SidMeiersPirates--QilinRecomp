// Open files by handle, for the C runtime's streams and Miles as well as kernel32 (win32_files.cpp).
#pragma once

#include <cstdint>
#include <string_view>

namespace qilin::host::win {

enum class Disposition : uint32_t {
    create_new = 1,
    create_always = 2,
    open_existing = 3,
    open_always = 4,
    truncate_existing = 5
};
// 0 with *error set when it can't be. *existed: the file was there before.
uint32_t open_guest_file(std::string_view guest, bool read, bool write, Disposition how, uint32_t* error,
                         bool* existed = nullptr);
bool is_open_file(uint32_t handle);
bool read_open_file(uint32_t handle, void* to, uint32_t bytes, uint32_t* done);
bool write_open_file(uint32_t handle, const void* from, uint32_t bytes, uint32_t* done);
bool flush_open_file(uint32_t handle);
// From the start (0), the position (1) or the end (2); the new position, or -1.
int64_t seek_open_file(uint32_t handle, int64_t by, int whence);
int64_t open_file_size(uint32_t handle);
void delete_open_file_on_close(uint32_t handle);
bool close_open_file(uint32_t handle, bool* written = nullptr);  // written: all of it reached the file

}  // namespace qilin::host::win
