#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace pirates::recomp {

struct CodeWrite {
    std::uint32_t pc;
    std::uint32_t address;
    std::size_t size;
    bool precise;
};

// Guest executable addresses remain logical. Host backing is never executable.
class CodeWatch {
public:
    CodeWatch(std::uint32_t memory_base, std::size_t memory_size);

    [[nodiscard]] static std::size_t host_page_size();
    [[nodiscard]] std::span<std::byte> memory() const;
    void protect_guard_page(std::uint32_t address);
    void add_executable(std::uint32_t address, std::size_t size);
    void reset();
    [[nodiscard]] bool notify_write(std::uint32_t pc, std::uint32_t address, std::size_t size);
    [[nodiscard]] bool poll(std::uint32_t pc);
    [[nodiscard]] bool invalidated(std::uint32_t start, std::uint32_t exclusive_end) const;
    [[nodiscard]] bool executable(std::uint32_t address) const;
    [[nodiscard]] std::span<const std::byte> instruction_bytes(std::uint32_t address) const;
    [[nodiscard]] std::span<const CodeWrite> events() const { return events_; }

private:
    struct Release {
        void operator()(std::byte* address) const noexcept;
    };

    struct Range {
        std::uint64_t start;
        std::uint64_t end;
    };

    struct Page {
        bool executable = false;
        bool dirty = false;
        bool reported = false;
    };

    [[nodiscard]] const Range* region_at(std::uint32_t address) const;
    [[nodiscard]] std::size_t page_index(std::uint64_t address) const;
    void record(std::uint32_t pc, std::uint32_t address, std::size_t size, bool precise);
    void clear_reported();

    std::uint32_t memory_base_;
    std::size_t memory_size_;
    std::size_t page_size_;
    std::uint32_t page_base_;
    std::unique_ptr<std::byte, Release> allocation_;
    std::vector<Page> pages_;
    std::size_t watched_first_;
    std::size_t watched_limit_ = 0;
    std::vector<void*> writes_;
    std::vector<Range> ranges_;
    std::vector<CodeWrite> events_;
};

} // namespace pirates::recomp
