#include "x86_recomp_coverage.hpp"

#include <windows.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace pirates::recomp {
namespace {

using Json = nlohmann::json;
constexpr std::uint32_t default_prefix = 256;
constexpr std::size_t recent_call_limit = 32;

bool in_image(const Program& program, std::uint32_t address) {
    return address >= program.image_base && address - program.image_base < program.image_size;
}

std::map<std::uint32_t, std::string> symbol_names(const Program& program) {
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    std::map<std::uint32_t, std::string> names;
    if (!length || length >= path.size()) {
        return names;
    }
    const auto directory = std::filesystem::path(std::wstring_view(path.data(), length)).parent_path();
    std::ifstream file(directory / L"generated" / L"symbols.json", std::ios::binary);
    const auto symbols = Json::parse(file, nullptr, false);
    if (!symbols.is_array()) {
        return names;
    }
    for (const auto& item : symbols) {
        if (!item.is_object() || !item.contains("va") || !item["va"].is_number_unsigned() ||
            !item.contains("name") || !item["name"].is_string()) {
            continue;
        }
        const auto address = item["va"].get<std::uint64_t>();
        if (address >= program.image_base && address - program.image_base < program.image_size) {
            names.try_emplace(static_cast<std::uint32_t>(address), item["name"].get<std::string>());
        }
    }
    return names;
}

bool winmain_name(std::string_view name) {
    if (name.starts_with('_')) {
        name.remove_prefix(1);
    }
    if (name.ends_with("@16")) {
        name.remove_suffix(3);
    }
    return name == "WinMain" || name == "wWinMain" || name == "WinMainA" || name == "WinMainW";
}

} // namespace

Coverage::Coverage(const Program& program, std::filesystem::path path, std::optional<std::uint32_t> trap_limit,
                   std::optional<std::uint32_t> winmain_va)
    : program_(program), path_(std::move(path)), trap_limit_(trap_limit), winmain_va_(winmain_va),
      names_(symbol_names(program)) {}

void Coverage::attach(x86::GuestContext& guest) {
    guest.transfer_observer = this;
    guest.observe_transfer = [](void* observer, const x86::ControlTransfer& event) {
        static_cast<Coverage*>(observer)->transfer(event);
    };
}

void Coverage::start(std::uint32_t address, std::uint32_t esp, std::string_view phase,
                     std::optional<std::uint32_t> return_eip) {
    const auto kind = phase == "tls_callback" ? FrameKind::tls_callback : FrameKind::entry;
    const Frame root{kind, address, esp, std::nullopt, return_eip};
    call_chain_.assign(1, root);
    startup_frames_.push_back(root);
    caller_ = {};
}

void Coverage::transfer(const x86::ControlTransfer& event) {
    if (event.kind == x86::ControlTransferKind::call) {
        const Frame frame{FrameKind::call, event.target, event.frame_esp, event.instruction,
                          event.return_address};
        call_chain_.push_back(frame);
        if (recent_calls_.size() == recent_call_limit) {
            recent_calls_.pop_front();
        }
        recent_calls_.push_back(frame);
    } else {
        complete_return(event.frame_esp, event.target);
    }
}

void Coverage::complete_return(std::uint32_t esp, std::uint32_t address) {
    const auto frame = std::find_if(call_chain_.rbegin(), call_chain_.rend(), [&](const Frame& candidate) {
        return candidate.esp == esp && (!candidate.return_address || *candidate.return_address == address);
    });
    if (frame == call_chain_.rend()) {
        ++unmatched_returns_;
        return;
    }
    call_chain_.erase(std::prev(frame.base()), call_chain_.end());
}

void Coverage::thunk_return(std::uint32_t previous_esp, std::uint32_t return_eip) {
    complete_return(previous_esp, return_eip);
}

void Coverage::note_blocker() {
    if (!first_blocker_) {
        first_blocker_ = call_chain_;
    }
}

void Coverage::enter_block(std::uint32_t address, std::uint32_t function) {
    if (function && address == function) {
        ++functions_[address].hits;
        if (!winmain_) {
            const auto symbol = names_.find(address);
            const bool is_winmain = winmain_va_ ? *winmain_va_ == address
                                               : symbol != names_.end() && winmain_name(symbol->second);
            if (is_winmain) {
                winmain_ = Snapshot{address, call_chain_};
            }
        }
    }
}

void Coverage::leave_block(std::uint32_t address, std::uint32_t function) {
    caller_ = {address, function};
}

void Coverage::lookup_miss(std::uint32_t address) {
    if (current_ && current_->identity.address == address && current_->identity.resolved &&
        current_->identity.module == "d3d9.dll" && !current_->identity.interface_name.empty()) {
        mark_current_unimplemented(ThunkBlocker::unsupported_d3d9_method);
        stop("unsupported_d3d9_method");
        return;
    }
    auto& count = misses_.try_emplace(address, Count{0, caller_}).first->second;
    ++count.hits;
    if (caller_.function) {
        ++functions_[caller_.function].blockers;
    }
    note_blocker();
    stop("lookup_miss");
}

void Coverage::code_writes(std::span<const CodeWrite> events, std::uint64_t fallback_steps) {
    code_writes_.assign(events.begin(), events.end());
    fallback_steps_ = fallback_steps;
}

bool Coverage::begin_thunk(CoverageThunk identity) {
    const bool unimplemented = !identity.resolved;
    Event event{std::move(identity), caller_, thunk_count_ + 1,
                unimplemented ? ThunkBlocker::unimplemented : ThunkBlocker::none};
    if (trap_limit_ && thunk_count_ >= *trap_limit_) {
        pending_ = std::move(event);
        note_blocker();
        stop("trap_limit");
        return false;
    }
    ++thunk_count_;
    if (caller_.function) {
        ++functions_[caller_.function].thunks;
    }
    if (events_.size() < trap_limit_.value_or(default_prefix)) {
        events_.push_back(event);
    }
    if (unimplemented) {
        note_unimplemented(event);
    }
    current_ = std::move(event);
    return true;
}

void Coverage::note_unimplemented(const Event& event) {
    note_blocker();
    auto& count = unimplemented_.try_emplace(event.identity.address, event, 0).first->second;
    ++count.hits;
    if (event.caller.function) {
        ++functions_[event.caller.function].blockers;
    }
}

void Coverage::mark_current_unimplemented(ThunkBlocker blocker) {
    if (!current_ || current_->blocker != ThunkBlocker::none) {
        return;
    }
    current_->blocker = blocker;
    if (!events_.empty() && events_.back().sequence == current_->sequence) {
        events_.back().blocker = blocker;
    }
    note_unimplemented(*current_);
}

void Coverage::finish_thunk(bool unimplemented) {
    if (unimplemented) {
        mark_current_unimplemented(ThunkBlocker::unimplemented);
    }
    current_.reset();
}

void Coverage::fault(const x86::GuestContext* guest, std::string_view message) {
    fault_message_ = message;
    if (guest) {
        note_blocker();
        const auto function = program_.function_at ? program_.function_at(guest->eip) : caller_.function;
        fault_state_ = FaultState{guest->eip, guest->gpr, guest->eflags, function};
    }
}

void Coverage::dump(int exit_code) const {
    const auto location = [&](std::uint32_t address) {
        Json row{{"address", address}};
        if (in_image(program_, address)) {
            row["rva"] = address - program_.image_base;
        }
        if (const auto name = names_.find(address); name != names_.end()) {
            row["name"] = name->second;
        }
        return row;
    };
    const auto add_caller = [&](Json& row, Site caller) {
        if (caller.block) {
            row["caller_block"] = caller.block;
        }
        if (caller.function) {
            row["caller_function"] = caller.function;
            row["caller_rva"] = caller.function - program_.image_base;
            if (const auto name = names_.find(caller.function); name != names_.end()) {
                row["caller_name"] = name->second;
            }
        }
    };
    const auto frame_kind = [](FrameKind kind) -> std::string_view {
        switch (kind) {
        case FrameKind::call: return "call";
        case FrameKind::entry: return "entry";
        case FrameKind::tls_callback: return "tls_callback";
        }
        return "unknown";
    };
    const auto frame_row = [&](const Frame& frame) {
        auto row = location(frame.address);
        row["kind"] = frame_kind(frame.kind);
        row["esp"] = frame.esp;
        if (frame.call_site) {
            row["call_site"] = *frame.call_site;
        }
        if (frame.return_address) {
            row["return_address"] = *frame.return_address;
        }
        return row;
    };
    const auto chain_rows = [&](const auto& chain) {
        auto rows = Json::array();
        for (const auto& frame : chain) {
            rows.push_back(frame_row(frame));
        }
        return rows;
    };
    const auto thunk_row = [&](const Event& event) {
        const auto& id = event.identity;
        Json row{{"sequence", event.sequence}, {"address", id.address}, {"module", id.module},
                 {"symbol", id.symbol}, {"kind", id.d3d ? "d3d" : "thunk"}, {"resolved", id.resolved},
                 {"unimplemented", event.blocker != ThunkBlocker::none}};
        if (event.blocker == ThunkBlocker::unsupported_d3d9_method) {
            row["blocker_kind"] = "unsupported_d3d9_method";
        }
        if (!id.interface_name.empty()) {
            row["interface"] = id.interface_name;
        }
        if (id.iat_rva) {
            row["iat_rva"] = *id.iat_rva;
        }
        add_caller(row, event.caller);
        return row;
    };
    struct Candidate {
        unsigned priority;
        std::uint64_t blockers;
        std::uint64_t thunks;
        std::uint64_t hits;
        std::uint32_t address;
        Json row;
    };
    std::vector<Candidate> queue;
    Json functions = Json::array();
    for (const auto& [address, value] : functions_) {
        auto row = location(address);
        row["hits"] = value.hits;
        row["bridge_calls"] = value.thunks;
        row["blockers"] = value.blockers;
        if (value.hits) {
            functions.push_back(row);
        }
        row["kind"] = "function";
        queue.push_back({2, value.blockers, value.thunks, value.hits, address, std::move(row)});
    }
    Json misses = Json::array();
    for (const auto& [address, count] : misses_) {
        auto row = location(address);
        row["hits"] = count.hits;
        add_caller(row, count.first_caller);
        misses.push_back(row);
        row["kind"] = "lookup_miss";
        queue.push_back({0, count.hits, 0, count.hits, address, std::move(row)});
    }
    for (const auto& [address, value] : unimplemented_) {
        auto row = thunk_row(value.first);
        if (value.first.blocker == ThunkBlocker::unsupported_d3d9_method) {
            row["kind"] = "unsupported_d3d9_method";
        } else {
            row["kind"] = value.first.identity.resolved ? "unimplemented_thunk" : "unimplemented_import";
        }
        row["bridge_kind"] = value.first.identity.d3d ? "d3d" : "thunk";
        row["hits"] = value.hits;
        queue.push_back({0, value.hits, 0, value.hits, address, std::move(row)});
    }
    if (pending_) {
        auto row = thunk_row(*pending_);
        row["kind"] = "next_thunk";
        row["bridge_kind"] = pending_->identity.d3d ? "d3d" : "thunk";
        row["hits"] = 0;
        queue.push_back({1, 0, 0, 0, pending_->identity.address, std::move(row)});
    }
    std::ranges::stable_sort(queue, [](const Candidate& left, const Candidate& right) {
        if (left.priority != right.priority) return left.priority < right.priority;
        if (left.blockers != right.blockers) return left.blockers > right.blockers;
        if (left.thunks != right.thunks) return left.thunks > right.thunks;
        if (left.hits != right.hits) return left.hits > right.hits;
        return left.address < right.address;
    });
    Json ranked = Json::array();
    for (auto& entry : queue) {
        entry.row["rank"] = ranked.size() + 1;
        ranked.push_back(std::move(entry.row));
    }
    Json events = Json::array();
    for (const auto& event : events_) {
        events.push_back(thunk_row(event));
    }
    Json document{{"version", 1}, {"image_base", program_.image_base}, {"entry", program_.entry_va},
                  {"exit_code", exit_code}, {"stop_reason", stop_reason_},
                  {"trap_limit", trap_limit_ ? Json(*trap_limit_) : Json(nullptr)},
                  {"function_hits", std::move(functions)}, {"recomp_lookup_misses", std::move(misses)},
                  {"thunk_calls", std::move(events)}, {"thunk_call_count", thunk_count_},
                  {"thunk_calls_truncated", events_.size() < thunk_count_}, {"bring_up_queue", std::move(ranked)}};
    auto writes = Json::array();
    for (const auto& event : code_writes_) {
        auto row = location(event.address);
        row["pc"] = event.pc;
        row["size"] = event.size;
        row["precise"] = event.precise;
        writes.push_back(std::move(row));
    }
    document["code_writes"] = std::move(writes);
    document["code_fallback_steps"] = fallback_steps_;
    auto startup = Json::array();
    for (const auto& root : startup_frames_) {
        auto frames = Json::array({frame_row(root)});
        startup.push_back({{"phase", frame_kind(root.kind)}, {"address", root.address}, {"frames", frames}});
        if (root.kind == FrameKind::entry) {
            document["entry_call_chain"] = std::move(frames);
        }
    }
    document["startup_call_chains"] = std::move(startup);
    if (winmain_) {
        document["winmain_address"] = winmain_->address;
        document["winmain_call_chain"] = chain_rows(winmain_->frames);
    }
    if (first_blocker_) {
        document["first_blocker_call_chain"] = chain_rows(*first_blocker_);
    }
    document["stop_call_chain"] = chain_rows(call_chain_);
    document["recent_calls"] = chain_rows(recent_calls_);
    document["call_chain_unmatched_returns"] = unmatched_returns_;
    if (pending_) {
        document["next_thunk"] = thunk_row(*pending_);
    }
    if (!fault_message_.empty()) {
        document["fault"] = {{"message", fault_message_}};
        if (fault_state_) {
            auto& state = document["fault"];
            const auto& fault = *fault_state_;
            state["eip"] = fault.eip;
            state["eax"] = fault.gpr[static_cast<std::size_t>(x86::Reg::eax)];
            state["esp"] = fault.gpr[static_cast<std::size_t>(x86::Reg::esp)];
            state["eflags"] = fault.eflags;
            state["location"] = location(fault.eip);
            if (fault.function) {
                state["function"] = location(fault.function);
            }
            if (current_ && current_->identity.address == fault.eip) {
                state["thunk"] = thunk_row(*current_);
            } else if (pending_ && pending_->identity.address == fault.eip) {
                state["thunk"] = thunk_row(*pending_);
            }
            constexpr std::array names{"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
            for (std::size_t index = 0; index < names.size(); ++index) {
                state["gpr"][names[index]] = fault.gpr[index];
            }
        }
    }
    std::ofstream file(path_, std::ios::binary | std::ios::trunc);
    file << document.dump(2, ' ', false, Json::error_handler_t::replace) << '\n';
    file.close();
    if (!file) {
        throw std::runtime_error("Could not write the coverage dump");
    }
}

} // namespace pirates::recomp
