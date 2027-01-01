#pragma once

#include "x86_recomp_runtime.hpp"
#include "x86_code_watch.hpp"

#include <array>
#include <compare>
#include <deque>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace pirates::recomp {

struct CoverageThunk {
    std::uint32_t address;
    std::string_view module;
    std::string symbol;
    std::string_view interface_name;
    std::optional<std::uint32_t> iat_rva;
    bool resolved;
    bool d3d;
};

class Coverage {
public:
    Coverage(const Program& program, std::filesystem::path path, std::optional<std::uint32_t> trap_limit,
             std::optional<std::uint32_t> winmain_va = {});

    void attach(x86::GuestContext& guest);
    void start(std::uint32_t address, std::uint32_t esp, std::string_view phase,
               std::optional<std::uint32_t> return_eip = {});
    void thunk_return(std::uint32_t previous_esp, std::uint32_t return_eip);
    void enter_block(std::uint32_t address, std::uint32_t function);
    void leave_block(std::uint32_t address, std::uint32_t function);
    void lookup_miss(std::uint32_t address);
    void code_writes(std::span<const CodeWrite> events, std::uint64_t fallback_steps);
    bool begin_thunk(CoverageThunk identity);
    void finish_thunk(bool unimplemented);
    void fault(const x86::GuestContext* guest, std::string_view message);
    void stop(std::string_view reason) { stop_reason_ = reason; }
    void dump(int exit_code) const;

private:
    enum class FrameKind : std::uint8_t { call, entry, tls_callback };
    struct Frame {
        FrameKind kind;
        std::uint32_t address;
        std::uint32_t esp;
        std::optional<std::uint32_t> call_site;
        std::optional<std::uint32_t> return_address;
    };
    struct Snapshot {
        std::uint32_t address;
        std::vector<Frame> frames;
    };
    struct Site {
        std::uint32_t block{};
        std::uint32_t function{};
    };
    struct Count {
        std::uint64_t hits{};
        Site first_caller{};
    };
    struct Function {
        std::uint64_t hits{};
        std::uint64_t thunks{};
        std::uint64_t blockers{};
    };
    enum class ThunkBlocker : std::uint8_t { none, unimplemented, unsupported_d3d9_method };
    enum class D3d9Kind : std::uint8_t { render_state, sampler_state, texture_stage_state, format, first_shader_opcode, vertex_format, user_primitive };
    struct D3d9Key {
        D3d9Kind kind;
        std::uint32_t selector;
        std::uint32_t binding{};
        std::uint32_t slot{};
        std::uint32_t shader_version{};
        auto operator<=>(const D3d9Key&) const = default;
    };
    struct D3d9Detail {
        D3d9Key key;
        std::string_view method;
        std::optional<std::uint32_t> value{};
        std::optional<std::uint32_t> shader_word_offset{};
    };
    struct Event {
        CoverageThunk identity;
        Site caller;
        std::uint64_t sequence;
        ThunkBlocker blocker;
        std::optional<D3d9Detail> d3d9_detail{};
    };
    struct Unimplemented {
        Event first;
        std::uint64_t hits;
    };
    struct FaultState {
        std::uint32_t eip;
        std::array<std::uint32_t, 8> gpr;
        std::uint32_t eflags;
        std::uint32_t function;
    };

    void note_unimplemented(const Event& event);
    void mark_current_unimplemented(ThunkBlocker blocker);
    [[nodiscard]] std::optional<D3d9Detail> inspect_d3d9(const CoverageThunk& identity) const;
    void note_blocker();
    void transfer(const x86::ControlTransfer& event);
    void complete_return(std::uint32_t esp, std::uint32_t address);

    const Program& program_;
    std::filesystem::path path_;
    std::optional<std::uint32_t> trap_limit_;
    std::optional<std::uint32_t> winmain_va_;
    std::map<std::uint32_t, std::string> names_;
    std::map<std::uint32_t, Function> functions_;
    std::map<std::uint32_t, Count> misses_;
    std::map<std::uint32_t, Unimplemented> unimplemented_;
    std::map<D3d9Key, Unimplemented> d3d9_states_;
    std::vector<Event> events_;
    std::optional<Event> pending_;
    std::optional<Event> current_;
    const x86::GuestContext* guest_{};
    Site caller_{};
    std::uint64_t thunk_count_{};
    std::vector<CodeWrite> code_writes_;
    std::uint64_t fallback_steps_{};
    std::string_view stop_reason_ = "startup_fault";
    std::string fault_message_;
    std::optional<FaultState> fault_state_;
    std::vector<Frame> call_chain_;
    std::deque<Frame> recent_calls_;
    std::vector<Frame> startup_frames_;
    std::optional<Snapshot> winmain_;
    std::optional<std::vector<Frame>> first_blocker_;
    std::uint64_t unmatched_returns_{};
};

} // namespace pirates::recomp
