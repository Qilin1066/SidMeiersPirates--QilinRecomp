#include "x86_recomp_replay.hpp"

#include <charconv>
#include <format>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace pirates::recomp {
namespace {

using Json = nlohmann::json;

std::string_view kind_for(std::string_view api) {
    if (api == "msvcrt.dll!rand" || api == "msvcrt.dll!srand") return "rng";
    if (api.starts_with("user32.dll!") || api.starts_with("dinput8.dll!")) return "input";
    return "timer";
}

std::string to_hex(std::span<const std::byte> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        text.push_back(digits[value >> 4]);
        text.push_back(digits[value & 15u]);
    }
    return text;
}

std::vector<std::byte> from_hex(std::string_view text) {
    if (text.size() % 2 || text.size() > 1024 * 1024) {
        throw std::invalid_argument("Invalid replay memory payload length");
    }
    std::vector<std::byte> bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t offset = 0; offset < text.size(); offset += 2) {
        unsigned byte{};
        const auto end = text.data() + offset + 2;
        const auto result = std::from_chars(text.data() + offset, end, byte, 16);
        if (result.ptr != end || result.ec != std::errc{}) {
            throw std::invalid_argument("Invalid replay memory payload hex");
        }
        bytes.push_back(static_cast<std::byte>(byte));
    }
    return bytes;
}

std::uint32_t integer(const Json& value) {
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("Replay value is outside the guest DWORD range");
    }
    return value.get<std::uint32_t>();
}

Json outcome_json(int exit_code, const std::optional<ReplayOutcome>& guest) {
    Json result{{"exit_code", exit_code}};
    if (guest) {
        result["eip"] = guest->eip;
        result["gpr"] = guest->registers;
        result["eflags"] = guest->eflags;
    }
    return result;
}

std::uint32_t hash_state(std::string_view text, std::uint32_t hash = 2166136261u) {
    for (const unsigned char byte : text) {
        hash = (hash ^ byte) * 16777619u;
    }
    return hash;
}

} // namespace

ReplaySession::ReplaySession(std::filesystem::path path, bool playback, std::uint32_t image_base,
                             std::uint32_t entry, std::span<const std::uint32_t> arguments)
    : path_(std::move(path)), playback_(playback) {
    const Json invocation{{"image_base", image_base}, {"entry", entry}, {"args", arguments}};
    if (!playback_) {
        document_ = {{"version", 1}, {"invocation", invocation}, {"events", Json::array()}};
        return;
    }
    std::ifstream input(path_, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Could not open the replay trace");
    }
    document_ = Json::parse(input);
    if (!document_.is_object() || document_.value("version", 0) != 1 || !document_.contains("events") ||
        !document_["events"].is_array() || !document_.contains("outcome")) {
        throw std::invalid_argument("Invalid or unsupported replay trace");
    }
    if (document_.at("invocation") != invocation) {
        throw std::invalid_argument("Replay divergence in the guest entry or arguments");
    }
}

TraceResult ReplaySession::observe(std::string_view api, std::span<const std::uint32_t> args,
                                   const std::function<TraceResult()>& live) {
    auto& events = document_["events"];
    if (!playback_) {
        auto result = live();
        auto writes = Json::array();
        for (const auto& write : result.writes) {
            writes.push_back({{"address", write.address}, {"bytes", to_hex(write.bytes)}});
        }
        events.push_back({{"kind", kind_for(api)}, {"api", api}, {"args", args}, {"eax", result.eax},
                          {"last_error", result.last_error}, {"writes", std::move(writes)}});
        return result;
    }
    if (cursor_ >= events.size()) {
        throw std::runtime_error(std::format("Replay divergence at event {}: unexpected {}", cursor_ + 1, api));
    }
    const auto& event = events.at(cursor_);
    if (event.at("api") != Json(api) || event.at("kind") != Json(kind_for(api)) || event.at("args") != Json(args)) {
        throw std::runtime_error(std::format("Replay divergence at event {}: expected {}, observed {} or different arguments",
                                             cursor_ + 1, event.at("api").dump(), api));
    }
    TraceResult result{integer(event.at("eax")), integer(event.at("last_error")), {}};
    const auto& writes = event.at("writes");
    if (!writes.is_array() || writes.size() > 8) {
        throw std::invalid_argument("Invalid replay memory write list");
    }
    for (const auto& write : writes) {
        result.writes.push_back({integer(write.at("address")),
                                 from_hex(write.at("bytes").get_ref<const std::string&>())});
    }
    ++cursor_;
    return result;
}

std::uint32_t ReplaySession::check_outcome(int exit_code, const std::optional<ReplayOutcome>& guest) {
    const auto value = outcome_json(exit_code, guest);
    if (playback_) {
        if (cursor_ != document_["events"].size()) {
            throw std::runtime_error(std::format("Replay divergence: consumed {} of {} events",
                                                 cursor_, document_["events"].size()));
        }
        if (value != document_.at("outcome")) {
            throw std::runtime_error("Replay divergence in final guest state");
        }
    } else {
        document_["outcome"] = value;
    }
    return hash_state(document_["events"].dump(), hash_state(value.dump()));
}

bool ReplaySession::expects_frame() const {
    return playback_ && document_.contains("frame");
}

void ReplaySession::check_frame(std::uint32_t width, std::uint32_t height, std::uint64_t hash) {
    const auto signature = std::format("{:016x}", hash);
    const Json frame{{"width", width}, {"height", height}, {"hash", signature}};
    if (playback_) {
        if (expects_frame() && document_.at("frame") != frame) {
            throw std::runtime_error(std::format("Offscreen frame mismatch: expected {}, rendered {}",
                                                 document_.at("frame").dump(), signature));
        }
    } else {
        document_["frame"] = frame;
    }
}

void ReplaySession::save() const {
    if (!playback_) {
        std::ofstream output(path_, std::ios::binary | std::ios::trunc);
        output << document_.dump(2) << '\n';
        output.close();
        if (!output) {
            throw std::runtime_error("Could not write the replay trace");
        }
    }
}

std::uint32_t diagnostic_frame_state(int exit_code, const std::optional<ReplayOutcome>& guest) {
    return hash_state(outcome_json(exit_code, guest).dump());
}

} // namespace pirates::recomp
