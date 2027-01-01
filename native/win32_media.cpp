#include "win32_media.hpp"
#include "guest_harness.hpp"
#include "pcm_output.hpp"
#include "pcm_ring.hpp"
#include "wasapi_output.hpp"
#include "win32_timing.hpp"
#include "x86_abi.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <dinput.h>
#include <dsound.h>
#include <xinput.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pirates {
namespace {

using x86_abi::read32;
using x86_abi::write32;
using Args = std::span<const std::uint32_t>;
constexpr std::uint32_t first_token = 0xf2000000;
constexpr std::uint32_t table_stride = 0x1000;
constexpr std::uint32_t slot_stride = 16;
constexpr std::uint32_t max_audio_bytes = 8 * 1024 * 1024;
// DirectInput passes these property identifiers as small integer GUID references.
constexpr std::uint32_t buffer_size_property = 1;
constexpr std::uint32_t axis_mode_property = 2;
constexpr std::uint32_t force_feedback_gain_property = 7;
constexpr std::uint32_t max_input_buffer_slots = 4096;

enum class Interface : std::uint32_t { exports, sound, buffer, input, device };
enum class InputDevice { keyboard, mouse, gamepad };
struct InputIdentity {
    const GUID& guid;
    std::string_view name;
    DWORD type;
};

constexpr std::array input_identities{
    InputIdentity{GUID_SysKeyboard, "System Keyboard", DI8DEVTYPE_KEYBOARD},
    InputIdentity{GUID_SysMouse, "System Mouse", DI8DEVTYPE_MOUSE},
    InputIdentity{win32_gamepad_instance, "Virtual XInput Gamepad", DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8)},
};

static_assert(sizeof(DIDEVCAPS_DX3) == 24 && sizeof(DIDEVCAPS) == 44);
static_assert(sizeof(DIDEVICEINSTANCE_DX3A) == 560 && sizeof(DIDEVICEINSTANCEA) == 580);
static_assert(sizeof(DIDEVCAPS_DX3) == offsetof(DIDEVCAPS, dwFFSamplePeriod));
static_assert(sizeof(DIDEVICEINSTANCE_DX3A) == offsetof(DIDEVICEINSTANCEA, guidFFDriver));
static_assert(sizeof(DIDEVICEINSTANCEA) == Win32InputEnumeration::instance_size);
static_assert(sizeof(DIDEVICEOBJECTINSTANCEA) == Win32InputObjectEnumeration::instance_size);
static_assert(sizeof(DIDEVICEOBJECTINSTANCE_DX3A) == 292);

struct MouseObject {
    const GUID& guid;
    DWORD offset;
    DWORD type;
    DWORD flags;
    std::string_view name;
};

const std::array mouse_objects{
    MouseObject{GUID_XAxis, 0, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(0), DIDOI_ASPECTPOSITION, "X-axis"},
    MouseObject{GUID_YAxis, 4, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(1), DIDOI_ASPECTPOSITION, "Y-axis"},
    MouseObject{GUID_ZAxis, 8, DIDFT_RELAXIS | DIDFT_MAKEINSTANCE(2), DIDOI_ASPECTPOSITION, "Wheel"},
    MouseObject{GUID_Button, 12, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(3), 0, "Button 0"},
    MouseObject{GUID_Button, 13, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(4), 0, "Button 1"},
    MouseObject{GUID_Button, 14, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(5), 0, "Button 2"},
    MouseObject{GUID_Button, 15, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(6), 0, "Button 3"},
    MouseObject{GUID_Button, 16, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(7), 0, "Button 4"},
};

DIDEVICEOBJECTINSTANCEA mouse_object_instance(const MouseObject& object, DWORD size) noexcept {
    DIDEVICEOBJECTINSTANCEA instance{};
    instance.dwSize = size;
    instance.guidType = object.guid;
    instance.dwOfs = object.offset;
    instance.dwType = object.type;
    instance.dwFlags = object.flags;
    std::ranges::copy(object.name, instance.tszName);
    return instance;
}

DIDEVICEINSTANCEA input_device_instance(const InputIdentity& description, DWORD size) noexcept {
    DIDEVICEINSTANCEA identity{};
    identity.dwSize = size;
    identity.guidInstance = identity.guidProduct = description.guid;
    identity.dwDevType = description.type;
    std::ranges::copy(description.name, identity.tszInstanceName);
    std::ranges::copy(description.name, identity.tszProductName);
    return identity;
}

enum Export : std::uint32_t {
    sound_create, sound_create8, time_get, time_begin, time_end, time_caps, input_create,
    wave_count, wave_open, wave_prepare, wave_write, wave_position, wave_reset, wave_unprepare, wave_close,
    wave_pause, wave_restart, miles_set_redist_directory, miles_set_malloc, miles_set_free
};

constexpr auto token(Interface type, std::uint32_t index) {
    return first_token + static_cast<std::uint32_t>(type) * table_stride + index * slot_stride;
}

// Returned callback identities share the mapped export page without publishing extra DLL exports.
constexpr auto miles_default_malloc = token(Interface::exports, 0x80);
constexpr auto miles_default_free = token(Interface::exports, 0x81);

std::string_view miles_default_memory_hook(std::uint32_t address) noexcept {
    if (address == miles_default_malloc) { return "AIL_default_malloc"; }
    if (address == miles_default_free) { return "AIL_default_free"; }
    return {};
}

constexpr std::array import_table{
    Pe32ImportThunk{"dsound.dll", std::string_view{"DirectSoundCreate"}, token(Interface::exports, sound_create)},
    Pe32ImportThunk{"dsound.dll", std::string_view{"DirectSoundCreate8"}, token(Interface::exports, sound_create8)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"timeGetTime"}, Win32Timing::token(WinmmTimer::get_time)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"timeBeginPeriod"}, Win32Timing::token(WinmmTimer::begin_period)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"timeEndPeriod"}, Win32Timing::token(WinmmTimer::end_period)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"timeGetDevCaps"}, Win32Timing::token(WinmmTimer::capabilities)},
    Pe32ImportThunk{"dinput8.dll", std::string_view{"DirectInput8Create"}, token(Interface::exports, input_create)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutGetNumDevs"}, token(Interface::exports, wave_count)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutOpen"}, token(Interface::exports, wave_open)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutPrepareHeader"}, token(Interface::exports, wave_prepare)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutWrite"}, token(Interface::exports, wave_write)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutGetPosition"}, token(Interface::exports, wave_position)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutReset"}, token(Interface::exports, wave_reset)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutUnprepareHeader"}, token(Interface::exports, wave_unprepare)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutClose"}, token(Interface::exports, wave_close)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutPause"}, token(Interface::exports, wave_pause)},
    Pe32ImportThunk{"winmm.dll", std::string_view{"waveOutRestart"}, token(Interface::exports, wave_restart)},
    Pe32ImportThunk{"mss32.dll", std::string_view{"_AIL_set_redist_directory@4"},
                   token(Interface::exports, miles_set_redist_directory)},
    Pe32ImportThunk{"mss32.dll", std::string_view{"_AIL_mem_use_malloc@4"}, token(Interface::exports, miles_set_malloc)},
    Pe32ImportThunk{"mss32.dll", std::string_view{"_AIL_mem_use_free@4"}, token(Interface::exports, miles_set_free)},
};

// Guest stdcall argument counts, including the COM 'this' pointer for each SDK vtable.
constexpr std::array<std::uint8_t, Win32Media::import_count> export_args{
    3, 3, 0, 1, 1, 2, 5, 0, 6, 3, 3, 3, 1, 3, 1, 1, 1, 1, 1, 1,
};
static_assert(import_table.size() == export_args.size());
constexpr std::array<std::uint8_t, 12> sound_args{3, 1, 1, 4, 2, 3, 3, 1, 2, 2, 2, 2};
constexpr std::array<std::uint8_t, 24> buffer_args{
    3, 1, 1, 2, 3, 4, 2, 2, 2, 2, 3, 8, 4, 2, 2, 2, 2, 2, 1, 5, 1, 4, 4, 5,
};
constexpr std::array<std::uint8_t, 11> input_args{3, 1, 1, 4, 5, 2, 3, 3, 4, 6, 5};
constexpr std::uint32_t enum_devices_slot = 4;
static_assert(input_args[enum_devices_slot] == Win32InputEnumeration::argument_count);
constexpr std::array<std::uint8_t, 32> device_args{
    3, 1, 1, 2, 4, 3, 3, 1, 1, 3, 5, 2, 2, 3, 4, 2, 3, 4, 5, 4, 3, 2, 2, 4, 2, 1, 5, 5, 5, 4, 4, 2,
};
constexpr std::uint32_t enum_objects_slot = 4;
static_assert(device_args[enum_objects_slot] == Win32InputObjectEnumeration::argument_count);

std::span<const std::uint8_t> arities(Interface type) noexcept {
    switch (type) {
    case Interface::exports: return export_args;
    case Interface::sound: return sound_args;
    case Interface::buffer: return buffer_args;
    case Interface::input: return input_args;
    case Interface::device: return device_args;
    }
    return {};
}

struct ThunkSlot {
    Interface type;
    std::uint32_t index;
    std::uint8_t arity;
};

std::optional<ThunkSlot> decode_token(std::uint32_t address) noexcept {
    if (address < first_token || (address - first_token) % slot_stride) {
        return std::nullopt;
    }
    const auto offset = address - first_token;
    const auto type = static_cast<Interface>(offset / table_stride);
    const auto index = (offset % table_stride) / slot_stride;
    const auto slots = arities(type);
    if (index >= slots.size()) {
        return std::nullopt;
    }
    return ThunkSlot{type, index, slots[index]};
}

struct MediaError { HRESULT result; };
[[noreturn]] void reject(HRESULT error) { throw MediaError{error}; }

std::uint16_t read16(std::span<const std::byte> bytes, std::size_t offset) {
    std::uint16_t result{};
    std::memcpy(&result, bytes.data() + offset, sizeof(result));
    return result;
}

void write16(std::span<std::byte> bytes, std::size_t offset, std::uint16_t value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

std::uint32_t signed_bits(std::int32_t value) { return std::bit_cast<std::uint32_t>(value); }

GUID read_guid(const X86Memory& memory, std::uint32_t pointer) {
    const auto bytes = memory.read(pointer, 16);
    GUID guid{};
    guid.Data1 = read32(bytes);
    guid.Data2 = read16(bytes, 4);
    guid.Data3 = read16(bytes, 6);
    std::memcpy(guid.Data4, bytes.data() + 8, sizeof(guid.Data4));
    return guid;
}

std::optional<PcmFormat> decode_pcm_format(std::span<const std::byte> bytes) noexcept {
    const PcmFormat format{read32(bytes, 4), read16(bytes, 2), read16(bytes, 14)};
    if (read16(bytes, 0) != WAVE_FORMAT_PCM || (format.channels != 1 && format.channels != 2) ||
        (format.bits != 8 && format.bits != 16) || format.rate < 8000 || format.rate > 192000 ||
        read16(bytes, 12) != format.frame_bytes() || read32(bytes, 8) != format.rate * format.frame_bytes()) {
        return std::nullopt;
    }
    return format;
}

PcmFormat read_pcm(const X86Memory& memory, std::uint32_t pointer) {
    if (const auto format = decode_pcm_format(memory.read(pointer, 16))) {
        return *format;
    }
    reject(DSERR_BADFORMAT);
}

void write_pcm(std::span<std::byte> bytes, PcmFormat format) {
    write16(bytes, 0, WAVE_FORMAT_PCM);
    write16(bytes, 2, format.channels);
    write32(bytes, 4, format.rate);
    write32(bytes, 8, format.rate * format.frame_bytes());
    write16(bytes, 12, static_cast<std::uint16_t>(format.frame_bytes()));
    write16(bytes, 14, format.bits);
    write16(bytes, 16, 0);
}

class Arena {
public:
    explicit Arena(const Win32MediaConfig& config) {
        if (!config.arena_address || config.arena_address % 4 || !config.arena_size ||
            config.arena_size % 4 || std::uint64_t{config.arena_address} + config.arena_size > first_token) {
            throw std::invalid_argument("Invalid guest multimedia arena");
        }
        free_.emplace(config.arena_address, config.arena_size);
    }

    struct Block {
        std::uint32_t address{};
        std::uint32_t size{};
    };

    Block take(std::uint32_t size, const X86Memory* memory = nullptr) {
        const auto aligned = (size + 3u) & ~3u;
        const auto found = std::ranges::find_if(free_, [=](const auto& span) { return span.second >= aligned; });
        if (found == free_.end()) {
            reject(E_OUTOFMEMORY);
        }
        const Block result{found->first, aligned};
        if (memory) { static_cast<void>(memory->write(result.address, result.size)); }
        const auto remaining = found->second - aligned;
        if (remaining) {
            free_.emplace(result.address + aligned, remaining);
        }
        free_.erase(found);
        return result;
    }

    void release(Block block) {
        auto after = free_.lower_bound(block.address);
        if (after != free_.begin()) {
            const auto before = std::prev(after);
            if (before->first + before->second == block.address) {
                before->second += block.size;
                if (after != free_.end() && before->first + before->second == after->first) {
                    before->second += after->second;
                    free_.erase(after);
                }
                return;
            }
        }
        if (after != free_.end() && block.address + block.size == after->first) {
            block.size += after->second;
            free_.erase(after);
        }
        free_.emplace(block.address, block.size);
    }

private:
    std::map<std::uint32_t, std::uint32_t> free_;
};

struct Buffer {
    PcmRing pcm;
    Arena::Block samples;
    DWORD flags;
    std::optional<RingWindow> lock;
};

enum class WaveState { prepared, queued, done };
struct WaveHeader {
    std::uint32_t data;
    std::uint32_t capacity;
    WaveState state;
};
struct WaveJob {
    std::uint32_t header;
    PcmRing pcm;
};
struct WaveDevice {
    PcmFormat format;
    std::unordered_map<std::uint32_t, WaveHeader> headers{};
    std::deque<WaveJob> jobs{};
    std::uint64_t completed_bytes{};
    std::uint32_t queued_bytes{};
    bool paused{};
};

constexpr std::uint32_t miles_sample_slot_bytes = 680;
constexpr std::uint32_t miles_sample_pool_bytes = miles_sample_slot_bytes * win32_miles_sample_capacity;
constexpr std::uint32_t miles_positional_sample_bytes = 40;
constexpr std::uint32_t miles_listener_bytes = 40;
constexpr std::uint32_t miles_fast_2d_provider_bytes = 252;
constexpr Win32MilesSampleState miles_ordinary_sample{2, 11025};
constexpr Win32MilesSampleState miles_positional_sample{2, std::nullopt};

struct MilesSampleSlot {
    std::uint32_t handle{};
    Win32MilesSampleKind kind{};
    Win32MilesSampleState state{};
    std::uint32_t stream_owner{};
};

struct MilesPcmStream {
    MilesPcmStream(const Win32MilesPcmWave& wave, std::span<const std::byte> bytes, std::size_t sample_slot)
        : pcm(wave.format, wave.data_bytes), data_offset(wave.data_offset), slot(sample_slot) {
        pcm.write(pcm.split(0, wave.data_bytes), bytes.subspan(wave.data_offset, wave.data_bytes), {});
    }

    PcmRing pcm;
    std::uint32_t data_offset;
    std::size_t slot;
};

struct MilesFast2DProvider {
    explicit MilesFast2DProvider(std::uint32_t address) : allocation(address) {}

    std::uint32_t allocation;
    std::vector<std::uint32_t> listeners;
};

struct MilesDigitalDriver {
    MilesDigitalDriver(PcmFormat format, std::uint32_t bytes, std::uint32_t pool) : pcm(format, bytes), output_pool(pool) {}

    PcmRing pcm;
    std::uint32_t output_pool;
    std::optional<MilesFast2DProvider> fast_2d_provider;
    std::array<MilesSampleSlot, win32_miles_sample_capacity> samples{};
    std::unordered_map<std::uint32_t, MilesPcmStream> streams;
};

struct BufferedInputEvent {
    std::uint32_t offset;
    std::uint32_t value;
    std::uint32_t timestamp;
    std::uint32_t sequence;
};

class XInputGamepad {
public:
    XInputGamepad(bool enabled, Win32Media::PollXInputSlot poll_slot) : poll_slot_(std::move(poll_slot)) {
        if (enabled && !poll_slot_) {
            module_ = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (module_) {
                read_ = std::bit_cast<Read>(GetProcAddress(module_, "XInputGetState"));
            }
        }
    }

    ~XInputGamepad() {
        if (module_) {
            FreeLibrary(module_);
        }
    }
    XInputGamepad(const XInputGamepad&) = delete;
    XInputGamepad& operator=(const XInputGamepad&) = delete;

    [[nodiscard]] bool available() const noexcept { return read_ || poll_slot_; }
    [[nodiscard]] bool attached() const { return find_slot().has_value(); }

    struct Poll {
        std::optional<Win32GamepadState> state;
        bool lost_selection{};
    };

    [[nodiscard]] Poll poll() {
        const auto found = find_slot();
        const auto next = found ? std::optional{found->slot} : std::nullopt;
        const bool lost = selected_ && next != selected_;
        selected_ = next;
        return {found ? std::optional{found->state} : std::nullopt, lost};
    }

private:
    struct SlotState {
        std::uint32_t slot;
        Win32GamepadState state;
    };

    [[nodiscard]] std::optional<SlotState> find_slot() const {
        if (selected_) {
            if (const auto state = read_slot(*selected_)) { return SlotState{*selected_, *state}; }
        }
        for (std::uint32_t slot = 0; slot < XUSER_MAX_COUNT; ++slot) {
            if (selected_ == slot) { continue; }
            if (const auto state = read_slot(slot)) { return SlotState{slot, *state}; }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Win32GamepadState> read_slot(std::uint32_t slot) const {
        if (poll_slot_) { return poll_slot_(slot); }
        XINPUT_STATE state{};
        if (!read_ || read_(slot, &state) != ERROR_SUCCESS) {
            return std::nullopt;
        }
        const auto& pad = state.Gamepad;
        return Win32GamepadState{pad.sThumbLX, pad.sThumbLY, pad.sThumbRX, pad.sThumbRY,
                                pad.bLeftTrigger, pad.bRightTrigger, pad.wButtons};
    }

    using Read = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
    HMODULE module_{};
    Read read_{};
    Win32Media::PollXInputSlot poll_slot_;
    std::optional<std::uint32_t> selected_;
};

constexpr std::array<std::uint16_t, 10> gamepad_buttons{
    XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
    XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER,
    XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB,
};
constexpr std::uint32_t joystick_bytes = 80;
constexpr std::uint32_t joystick_extended_bytes = 272;
constexpr std::uint32_t max_gamepad_format_bytes = 1024;
constexpr std::uint32_t optional_input_object = 0x80000000u; // DIDFT_OPTIONAL in predefined DirectInput formats.
constexpr std::array gamepad_offsets{0u, 4u, 8u, 12u, 16u, 32u, 48u, 49u, 50u, 51u, 52u, 53u, 54u, 55u, 56u, 57u};
constexpr std::array gamepad_axis_and_pov_guids{&GUID_XAxis, &GUID_YAxis, &GUID_ZAxis, &GUID_RxAxis, &GUID_RyAxis, &GUID_POV};
constexpr std::size_t gamepad_pov = 5;
constexpr std::size_t first_gamepad_button = 6;
using GamepadControls = std::array<std::uint32_t, gamepad_offsets.size()>;

struct GamepadFormat {
    std::array<std::optional<std::uint32_t>, gamepad_offsets.size()> offsets;
    std::vector<std::uint32_t> neutral_hats;
    bool legacy_layout{};
};

GamepadFormat parse_gamepad_format(std::uint32_t size, std::span<const std::byte> entries, const X86Memory& memory) {
    GamepadFormat result;
    result.legacy_layout = size == joystick_bytes || size == joystick_extended_bytes;
    for (std::size_t position = 0; result.legacy_layout && position < entries.size(); position += 16) {
        const auto object = entries.subspan(position, 16);
        const auto offset = read32(object, 4);
        const auto type = read32(object, 8);
        const auto canonical_kind = offset < 32 || offset >= 176 ? DIDFT_AXIS : offset < 48 ? DIDFT_POV : DIDFT_BUTTON;
        result.legacy_layout = !read32(object, 0) && type <= 0xff && (type & canonical_kind) && !read32(object, 12);
    }

    std::array<bool, max_gamepad_format_bytes> occupied{};
    const auto claim = [&](std::uint32_t offset, std::uint32_t width) {
        for (auto byte = offset; byte < offset + width; ++byte) {
            if (occupied[byte]) { reject(DIERR_INVALIDPARAM); }
            occupied[byte] = true;
        }
    };
    for (std::size_t position = 0; position < entries.size(); position += 16) {
        const auto object = entries.subspan(position, 16);
        const auto guid_pointer = read32(object, 0);
        const auto offset = read32(object, 4);
        const auto type = read32(object, 8);
        const auto kind = DIDFT_GETTYPE(type);
        const auto aspect = read32(object, 12) & DIDOI_ASPECTMASK;
        const bool axis = kind == DIDFT_AXIS || kind == DIDFT_ABSAXIS || kind == DIDFT_RELAXIS;
        const bool pov = kind == DIDFT_POV;
        const bool button = kind == DIDFT_BUTTON || kind == DIDFT_PSHBUTTON || kind == DIDFT_TGLBUTTON;
        const auto width = button ? 1u : 4u;
        if ((!axis && !pov && !button) || offset >= size || width > size - offset || offset % width) {
            reject(DIERR_INVALIDPARAM);
        }
        if (result.legacy_layout) {
            claim(offset, width);
            const auto match = std::ranges::find(gamepad_offsets, offset);
            if (match != gamepad_offsets.end()) {
                result.offsets[static_cast<std::size_t>(match - gamepad_offsets.begin())] = offset;
            }
            continue;
        }

        const auto guid = guid_pointer ? std::optional{read_guid(memory, guid_pointer)} : std::nullopt;
        const bool any_instance = (type & DIDFT_INSTANCEMASK) == DIDFT_ANYINSTANCE;
        const auto instance = static_cast<std::size_t>(DIDFT_GETINSTANCE(type));
        const bool supported_aspect = !aspect || aspect == DIDOI_ASPECTPOSITION;
        bool matched = false;
        for (std::size_t index = 0; supported_aspect && index < result.offsets.size(); ++index) {
            const bool is_button = index >= first_gamepad_button;
            const auto& control_guid = is_button ? GUID_Button : *gamepad_axis_and_pov_guids[index];
            const auto control_instance = is_button ? index - first_gamepad_button : index == gamepad_pov ? 0u : index;
            const bool same_kind = is_button ? button && kind != DIDFT_TGLBUTTON :
                                   index == gamepad_pov ? pov : axis && kind != DIDFT_RELAXIS;
            if (same_kind && !result.offsets[index] && (any_instance || instance == control_instance) &&
                (!guid || *guid == control_guid)) {
                claim(offset, width);
                result.offsets[index] = offset;
                matched = true;
                break;
            }
        }
        if (!matched) {
            if (!(type & optional_input_object)) { reject(DIERR_INVALIDPARAM); }
            // The SDK extended format aliases unavailable slider aspects at the same offsets.
            if (pov) {
                claim(offset, width);
                result.neutral_hats.push_back(offset);
            }
        }
    }
    return result;
}

GamepadControls gamepad_controls(const Win32GamepadState& pad) {
    constexpr std::uint32_t neutral_pov = 0xffffffffu;
    const auto forward_axis = [](std::int16_t value) { return static_cast<std::uint32_t>(32768 + value); };
    const auto inverted_axis = [](std::int16_t value) { return static_cast<std::uint32_t>(32767 - value); };
    // DirectInput exposes the two Xbox triggers on one centered Z axis.
    const auto triggers = static_cast<std::uint32_t>(255 + pad.left_trigger - pad.right_trigger);
    GamepadControls controls{
        forward_axis(pad.left_x), inverted_axis(pad.left_y), (triggers * 65535u + 255u) / 510u,
        forward_axis(pad.right_x), inverted_axis(pad.right_y),
    };
    const auto horizontal = 1 + static_cast<unsigned>(bool(pad.buttons & XINPUT_GAMEPAD_DPAD_RIGHT)) -
                            static_cast<unsigned>(bool(pad.buttons & XINPUT_GAMEPAD_DPAD_LEFT));
    const auto vertical = 1 + static_cast<unsigned>(bool(pad.buttons & XINPUT_GAMEPAD_DPAD_DOWN)) -
                          static_cast<unsigned>(bool(pad.buttons & XINPUT_GAMEPAD_DPAD_UP));
    constexpr std::array pov_angles{
        std::array{31500u, 0u, 4500u},
        std::array{27000u, neutral_pov, 9000u},
        std::array{22500u, 18000u, 13500u},
    };
    controls[5] = pov_angles[vertical][horizontal];
    for (std::size_t index = 0; index < gamepad_buttons.size(); ++index) {
        controls[first_gamepad_button + index] = pad.buttons & gamepad_buttons[index] ? 0x80u : 0u;
    }
    return controls;
}

void write_gamepad(std::span<std::byte> output, const GamepadControls& controls, const GamepadFormat& format) {
    std::ranges::fill(output, std::byte{});
    for (std::size_t index = 0; index < controls.size(); ++index) {
        const auto offset = format.legacy_layout ? std::optional{gamepad_offsets[index]} : format.offsets[index];
        if (!offset) { continue; }
        if (index < first_gamepad_button) {
            write32(output, *offset, controls[index]);
        } else {
            output[*offset] = static_cast<std::byte>(controls[index]);
        }
    }
    if (format.legacy_layout) {
        for (const auto offset : {36u, 40u, 44u}) {
            write32(output, offset, 0xffffffffu);
        }
    }
    for (const auto offset : format.neutral_hats) {
        write32(output, offset, 0xffffffffu);
    }
}

TraceResult capture_buffered_input(std::uint32_t eax, std::uint32_t last_error, Args args, const X86Memory& memory) {
    TraceResult result{eax, last_error, {}};
    if (eax != DI_OK && eax != DI_BUFFEROVERFLOW) {
        return result;
    }
    const auto count = memory.read(args[3], 4);
    result.writes.push_back({args[3], {count.begin(), count.end()}});
    if (const auto records = read32(count); args[2] && records) {
        const auto bytes = memory.read(args[2], std::size_t{records} * args[1]);
        result.writes.push_back({args[2], {bytes.begin(), bytes.end()}});
    }
    return result;
}

void restore_gamepad_events(const TraceResult& result, Args args, std::uint32_t slots, const X86Memory& memory) {
    if (result.eax != DI_OK && result.eax != DI_BUFFEROVERFLOW) {
        if (!result.writes.empty()) {
            throw std::runtime_error("Failed gamepad replay contains guest writes");
        }
        return;
    }
    const auto stride = args[1];
    if ((stride != 16 && stride != 20) || (args[4] & ~DIGDD_PEEK) ||
        result.writes.empty() || result.writes[0].address != args[3] || result.writes[0].bytes.size() != 4) {
        throw std::runtime_error("Invalid buffered gamepad replay count output");
    }
    const auto count_out = memory.write(args[3], 4);
    const auto count = read32(result.writes[0].bytes);
    const bool has_records = args[2] && count;
    const auto bytes = std::size_t{count} * stride;
    if (count > read32(count_out) || count >= std::min(slots, max_input_buffer_slots) ||
        result.writes.size() != (has_records ? 2u : 1u)) {
        throw std::runtime_error("Buffered gamepad replay count exceeds the requested window");
    }
    if (has_records) {
        if (result.writes[1].address != args[2] || result.writes[1].bytes.size() != bytes) {
            throw std::runtime_error("Invalid buffered gamepad replay event output");
        }
        const auto output = memory.write(args[2], bytes);
        std::ranges::copy(result.writes[1].bytes, output.begin());
    }
    write32(count_out, 0, count);
}

struct Device {
    InputDevice kind{InputDevice::keyboard};
    bool acquired{};
    bool foreground{true};
    bool focus_lost{};
    std::uint32_t cooperative_window{};
    std::uint32_t format_bytes{};
    std::uint32_t axis_mode{DIPROPAXISMODE_ABS};
    std::uint32_t force_feedback_gain{DI_FFNOMINALMAX};
    std::array<std::int64_t, 3> cursor{};
    std::uint32_t buffer_size{};
    std::deque<BufferedInputEvent> events{};
    bool overflow{};
    bool gamepad_lost{};
    GamepadFormat gamepad_format{};
    std::optional<GamepadControls> previous_gamepad{};

    void discard_events() noexcept {
        events.clear();
        overflow = false;
        gamepad_lost = false;
        previous_gamepad.reset();
    }

    void enqueue(BufferedInputEvent event) {
        // DirectInput reserves one slot and retains the oldest events when full.
        if (events.size() >= std::min(buffer_size, max_input_buffer_slots) - 1) {
            overflow = true;
            return;
        }
        try {
            events.push_back(event);
        } catch (const std::bad_alloc&) {
            overflow = true;
        }
    }
};

struct TraceInputFormat {
    std::uint32_t state_bytes{};
    std::uint32_t gamepad_slots{};
};

struct Object {
    Arena::Block guest{};
    Interface type;
    bool version8{};
    std::uint32_t refs{1};
    std::optional<Buffer> buffer{};
    Device device{};
};

struct InputState {
    std::array<std::byte, 256> keys{};
    std::array<std::byte, 8> buttons{};
    std::array<std::int64_t, 3> mouse{};
    std::optional<std::pair<std::int16_t, std::int16_t>> previous;
    std::uint32_t window{};

    void clear_focus() {
        keys.fill(std::byte{});
        buttons.fill(std::byte{});
        previous.reset();
    }

    void message(const X86WindowMessage& msg, const auto& emit) {
        const auto param = signed_bits(msg.lparam);
        const auto update_button = [&](std::byte& current, bool pressed, bool mouse_device, std::uint32_t offset) {
            const auto value = pressed ? std::byte{0x80} : std::byte{};
            if (value != current) {
                current = value;
                emit(mouse_device, offset, std::to_integer<std::uint32_t>(value));
            }
        };
        const auto mouse_button = [&](std::uint32_t index, bool pressed) {
            update_button(buttons[index], pressed, true, 12 + index);
        };
        const auto move_axis = [&](std::uint32_t index, std::int32_t delta) {
            if (delta) {
                mouse[index] += delta;
                emit(true, 4 * index, signed_bits(delta));
            }
        };
        switch (msg.message) {
        case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
            auto scan = ((param >> 16) & 0xff) | ((param >> 17) & 0x80);
            if (msg.wparam == VK_PAUSE) { scan = DIK_PAUSE; }
            if (msg.wparam == VK_NUMLOCK) { scan = DIK_NUMLOCK; }
            if (msg.wparam == VK_SNAPSHOT) { scan = DIK_SYSRQ; }
            if (scan) {
                update_button(keys[scan], msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN, false, scan);
            }
            return;
        }
        case WM_MOVE:
            if (msg.window == window) {
                previous.reset();
            }
            return;
        case WM_MOUSEMOVE: {
            const auto x = std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(param));
            const auto y = std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(param >> 16));
            if (previous && msg.window == window) {
                move_axis(0, x - previous->first);
                move_axis(1, y - previous->second);
            }
            previous = {x, y};
            window = msg.window;
            return;
        }
        case WM_MOUSEWHEEL:
            move_axis(2, std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(msg.wparam >> 16)));
            return;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: mouse_button(0, true); return;
        case WM_LBUTTONUP: mouse_button(0, false); return;
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: mouse_button(1, true); return;
        case WM_RBUTTONUP: mouse_button(1, false); return;
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: mouse_button(2, true); return;
        case WM_MBUTTONUP: mouse_button(2, false); return;
        case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
        case WM_XBUTTONUP: {
            const auto xbutton = msg.wparam >> 16;
            if (xbutton == XBUTTON1 || xbutton == XBUTTON2) {
                mouse_button(2 + xbutton, msg.message != WM_XBUTTONUP);
            }
            return;
        }
        }
    }
};

} // namespace

std::optional<Win32MilesPcmWave> inspect_miles_pcm_wave(std::span<const std::byte> bytes) noexcept {
    constexpr std::size_t riff_header = 12;
    constexpr std::size_t chunk_header = 8;
    constexpr std::size_t pcm_format_size = 16;
    if (bytes.size() < riff_header || bytes.size() > win32_miles_max_wave_bytes ||
        std::memcmp(bytes.data(), "RIFF", 4) != 0 || std::memcmp(bytes.data() + 8, "WAVE", 4) != 0 ||
        read32(bytes, 4) != bytes.size() - 8) {
        return std::nullopt;
    }

    std::optional<PcmFormat> format;
    std::optional<Win32MilesPcmWave> wave;
    std::size_t offset = riff_header;
    while (offset < bytes.size()) {
        const auto chunk = bytes.subspan(offset);
        if (chunk.size() < chunk_header) { return std::nullopt; }
        const std::size_t length = read32(chunk, 4);
        const auto padding = length & 1u;
        const auto available = chunk.size() - chunk_header;
        if (length > available || padding > available - length) { return std::nullopt; }

        if (std::memcmp(chunk.data(), "fmt ", 4) == 0) {
            if (format || length != pcm_format_size) { return std::nullopt; }
            format = decode_pcm_format(chunk.subspan(chunk_header, length));
            if (!format) { return std::nullopt; }
        } else if (std::memcmp(chunk.data(), "data", 4) == 0) {
            if (!format || wave || !length || length > max_audio_bytes || length % format->frame_bytes()) {
                return std::nullopt;
            }
            wave = Win32MilesPcmWave{*format, static_cast<std::uint32_t>(offset + chunk_header),
                                     static_cast<std::uint32_t>(length)};
        }
        offset += chunk_header + length + padding;
    }
    return wave;
}

class Win32Media::Impl {
    enum class Sink { endpoint, headless, headless_packet };

public:
    Impl(Win32MediaConfig config, PollXInputSlot poll_xinput_slot)
        : arena_(config), headless_(config.headless),
          poll_gamepad_(std::move(config.poll_gamepad)),
          physical_gamepad_(!headless_ && !poll_gamepad_, std::move(poll_xinput_slot)),
          output_(WasapiOutput::create_backend({
              .render = [this](const PcmOutputPacket& packet) {
                  render(packet.samples, packet.padding_frames, Sink::endpoint, packet.generation, packet);
              },
              .observe_padding = [this](std::uint32_t padding, std::uint64_t generation) {
                  observe_padding(padding, generation);
              },
          })) {}

    std::uint32_t call(Interface type, std::uint32_t slot, Args args, const X86Memory& memory);
    Win32InputEnumeration plan_input_enumeration(Args args);
    Win32InputObjectEnumeration plan_input_object_enumeration(Args args);

    Win32MilesMemoryHooks miles_memory_hooks() {
        const std::lock_guard lock(mutex_);
        return {miles_malloc_, miles_free_};
    }

    void open_miles_digital_driver(std::uint32_t handle, PcmFormat format, std::uint32_t ring_bytes,
                                   std::uint32_t output_pool) {
        const std::lock_guard lock(mutex_);
        if (output_pool && (std::uint64_t{output_pool} + miles_sample_pool_bytes > x86_abi::address_limit ||
                            miles_guest_addresses_overlap(output_pool, miles_sample_pool_bytes))) {
            throw std::invalid_argument("Invalid Miles digital driver sample pool");
        }
        if (!handle || ring_bytes > max_audio_bytes ||
            !miles_drivers_.try_emplace(handle, format, ring_bytes, output_pool).second) {
            throw std::invalid_argument("Invalid Miles digital driver registration");
        }
    }

    bool close_miles_digital_driver(std::uint32_t handle) {
        const std::lock_guard lock(mutex_);
        return miles_drivers_.erase(handle) != 0;
    }

    std::optional<PcmFormat> miles_digital_driver_format(std::uint32_t handle) {
        const std::lock_guard lock(mutex_);
        if (const auto driver = miles_drivers_.find(handle); driver != miles_drivers_.end()) {
            return driver->second.pcm.format;
        }
        return std::nullopt;
    }

    std::uint32_t miles_fast_2d_provider_name(const X86Memory& memory) {
        constexpr char name[] = "Miles Fast 2D Positional Audio";
        const std::lock_guard lock(mutex_);
        if (!miles_provider_name_.address) {
            const auto allocation = arena_.take(sizeof(name), &memory);
            const auto bytes = memory.write(allocation.address, sizeof(name));
            std::memcpy(bytes.data(), name, sizeof(name));
            miles_provider_name_ = allocation;
        }
        return miles_provider_name_.address;
    }

    void set_miles_fast_2d_provider(std::uint32_t handle, std::uint32_t allocation) {
        const std::lock_guard lock(mutex_);
        const auto driver = miles_drivers_.find(handle);
        if (driver == miles_drivers_.end() || driver->second.fast_2d_provider.has_value() == bool(allocation)) {
            throw std::logic_error("Invalid Miles Fast 2D provider state transition");
        }
        auto& provider = driver->second.fast_2d_provider;
        if (allocation) {
            provider.emplace(allocation);
        } else {
            provider.reset();
        }
    }

    bool register_miles_listener(std::uint32_t handle, std::uint32_t allocation) {
        const std::lock_guard lock(mutex_);
        const auto provider = find_miles_provider(handle);
        if (!provider || !allocation || std::uint64_t{allocation} + miles_listener_bytes > x86_abi::address_limit ||
            miles_guest_addresses_overlap(allocation, miles_listener_bytes)) {
            return false;
        }
        provider->listeners.push_back(allocation);
        return true;
    }

    bool release_miles_listener(std::uint32_t handle, std::uint32_t listener) {
        const std::lock_guard lock(mutex_);
        const auto provider = find_miles_provider(handle);
        if (!provider) { return false; }
        const auto found = std::ranges::find(provider->listeners, listener);
        if (found == provider->listeners.end()) { return false; }
        provider->listeners.erase(found);
        return true;
    }

    std::vector<std::uint32_t> miles_listener_allocations(std::uint32_t handle) {
        const std::lock_guard lock(mutex_);
        const auto provider = find_miles_provider(handle);
        return provider ? provider->listeners : std::vector<std::uint32_t>{};
    }

    std::uint32_t allocate_miles_2d_sample(std::uint32_t handle) {
        const std::lock_guard lock(mutex_);
        const auto driver = miles_drivers_.find(handle);
        if (driver == miles_drivers_.end() || !driver->second.output_pool) { return 0; }
        auto& samples = driver->second.samples;
        const auto slot = std::ranges::find(samples, 0u, &MilesSampleSlot::handle);
        if (slot == samples.end()) { return 0; }
        const auto index = static_cast<std::uint32_t>(slot - samples.begin());
        const auto address = driver->second.output_pool + index * miles_sample_slot_bytes;
        *slot = {address, Win32MilesSampleKind::ordinary, miles_ordinary_sample};
        return address;
    }

    bool register_miles_3d_sample(std::uint32_t handle, std::uint32_t allocation) {
        const std::lock_guard lock(mutex_);
        const auto driver = miles_drivers_.find(handle);
        if (driver == miles_drivers_.end() || !driver->second.fast_2d_provider || !driver->second.output_pool ||
            !allocation || std::uint64_t{allocation} + miles_positional_sample_bytes > x86_abi::address_limit ||
            miles_guest_addresses_overlap(allocation, miles_positional_sample_bytes)) {
            throw std::invalid_argument("Invalid Miles 3D sample allocation");
        }
        auto& samples = driver->second.samples;
        const auto slot = std::ranges::find(samples, 0u, &MilesSampleSlot::handle);
        if (slot == samples.end()) { return false; }
        *slot = {allocation, Win32MilesSampleKind::positional, miles_positional_sample};
        return true;
    }

    bool release_miles_sample(std::uint32_t driver, std::uint32_t handle, Win32MilesSampleKind kind) {
        const std::lock_guard lock(mutex_);
        const auto slot = find_miles_sample(driver, handle, kind);
        if (!slot) { return false; }
        *slot = {};
        return true;
    }

    bool init_miles_2d_sample(std::uint32_t driver, std::uint32_t handle) {
        const std::lock_guard lock(mutex_);
        const auto slot = find_miles_sample(driver, handle, Win32MilesSampleKind::ordinary);
        if (!slot) { return false; }
        slot->state = miles_ordinary_sample;
        return true;
    }

    std::optional<Win32MilesSampleState> miles_sample_state(std::uint32_t driver, std::uint32_t handle,
                                                           Win32MilesSampleKind kind) {
        const std::lock_guard lock(mutex_);
        const auto slot = find_miles_sample(driver, handle, kind);
        return slot ? std::optional{slot->state} : std::nullopt;
    }

    std::array<std::uint32_t, win32_miles_sample_capacity> miles_3d_sample_allocations(std::uint32_t handle) {
        const std::lock_guard lock(mutex_);
        std::array<std::uint32_t, win32_miles_sample_capacity> result{};
        if (const auto driver = miles_drivers_.find(handle); driver != miles_drivers_.end()) {
            std::ranges::transform(driver->second.samples, result.begin(), [](const MilesSampleSlot& slot) {
                return slot.kind == Win32MilesSampleKind::positional ? slot.handle : 0u;
            });
        }
        return result;
    }

    bool miles_pcm_stream_slot_available(std::uint32_t handle) {
        const std::lock_guard lock(mutex_);
        const auto driver = miles_drivers_.find(handle);
        if (driver == miles_drivers_.end() || !driver->second.output_pool) { return false; }
        const auto& samples = driver->second.samples;
        return std::ranges::find(samples, 0u, &MilesSampleSlot::handle) != samples.end();
    }

    bool open_miles_pcm_stream(std::uint32_t handle, std::uint32_t stream, std::span<const std::byte> bytes) {
        const auto wave = inspect_miles_pcm_wave(bytes);
        if (!wave || !stream) { return false; }

        const std::lock_guard lock(mutex_);
        const auto driver = miles_drivers_.find(handle);
        if (driver == miles_drivers_.end() || !driver->second.output_pool ||
            miles_guest_addresses_overlap(stream, 1) || std::ranges::any_of(miles_drivers_, [&](const auto& owner) {
                return owner.second.streams.contains(stream);
            })) {
            return false;
        }
        auto& samples = driver->second.samples;
        const auto slot = std::ranges::find(samples, 0u, &MilesSampleSlot::handle);
        if (slot == samples.end()) { return false; }
        const auto index = static_cast<std::uint32_t>(slot - samples.begin());
        driver->second.streams.try_emplace(stream, *wave, bytes, index);
        const auto address = driver->second.output_pool + index * miles_sample_slot_bytes;
        *slot = {address, Win32MilesSampleKind::ordinary, miles_ordinary_sample, stream};
        return true;
    }

    bool close_miles_pcm_stream(std::uint32_t handle, std::uint32_t stream) {
        const std::lock_guard lock(mutex_);
        const auto driver = miles_drivers_.find(handle);
        if (driver == miles_drivers_.end()) { return false; }
        const auto found = driver->second.streams.find(stream);
        if (found == driver->second.streams.end()) { return false; }
        driver->second.samples[found->second.slot] = {};
        driver->second.streams.erase(found);
        return true;
    }

    std::optional<Win32MilesPcmWave> miles_pcm_stream_info(std::uint32_t handle, std::uint32_t stream) {
        const std::lock_guard lock(mutex_);
        const auto driver = miles_drivers_.find(handle);
        if (driver != miles_drivers_.end()) {
            const auto found = driver->second.streams.find(stream);
            if (found != driver->second.streams.end()) {
                const auto& value = found->second;
                return Win32MilesPcmWave{value.pcm.format, value.data_offset, value.pcm.size()};
            }
        }
        return std::nullopt;
    }

    void message(const X86WindowMessage& message) {
        const std::lock_guard lock(mutex_);
        if (focus_message(message)) { return; }
        if (app_active_) {
            if (focused_window_ && *focused_window_ != message.window) { return; }
        } else if (std::ranges::none_of(objects_, [](const auto& entry) {
            const auto& device = entry.second.device;
            return device.acquired && !device.foreground && device.kind != InputDevice::gamepad;
        })) {
            return;
        }
        std::optional<std::uint32_t> sequence;
        state_.message(message, [&](bool mouse, std::uint32_t offset, std::uint32_t value) {
            const auto kind = mouse ? InputDevice::mouse : InputDevice::keyboard;
            if (!sequence) {
                sequence = input_sequence_++;
            }
            for (auto& [address, object] : objects_) {
                auto& device = object.device;
                if (!device.acquired || device.kind != kind || !device.buffer_size || offset >= device.format_bytes) {
                    continue;
                }
                device.enqueue({offset, value, message.time, *sequence});
            }
        });
    }

    void render_headless(std::span<std::int16_t> samples) {
        render(samples, 0, Sink::headless, 0, [] { return true; });
    }
    void render_headless_packet(std::span<std::int16_t> samples, std::uint32_t padding, bool accepted,
                                std::uint64_t generation) {
        render(samples, padding, Sink::headless_packet, generation, [accepted] { return accepted; });
    }
    void observe_headless_padding(std::uint32_t padding, std::uint64_t generation) {
        if (!headless_ || !generation) { throw std::invalid_argument("Invalid headless padding observation"); }
        observe_padding(padding, generation);
    }
    TraceInputFormat trace_input_format(std::uint32_t address) {
        const std::lock_guard lock(mutex_);
        const auto found = objects_.find(address);
        if (found == objects_.end() || found->second.type != Interface::device) {
            return {};
        }
        const auto& device = found->second.device;
        return {device.format_bytes, device.kind == InputDevice::gamepad ? device.buffer_size : 0u};
    }
    void reserve_gamepad_sequence() {
        const std::lock_guard lock(mutex_);
        ++input_sequence_;
    }
    void service(const X86Memory& memory) {
        const std::lock_guard lock(mutex_);
        for (auto& [handle, wave] : waves_) { refresh_headers(wave, memory); }
    }

private:
    MilesFast2DProvider* find_miles_provider(std::uint32_t driver) {
        const auto found = miles_drivers_.find(driver);
        return found != miles_drivers_.end() && found->second.fast_2d_provider ? &*found->second.fast_2d_provider : nullptr;
    }

    template<class Apply>
    void for_each_miles_pcm(const Apply& apply) {
        for (auto& [handle, driver] : miles_drivers_) {
            apply(driver.pcm);
            for (auto& [stream_handle, stream] : driver.streams) { apply(stream.pcm); }
        }
    }

    MilesSampleSlot* find_miles_sample(std::uint32_t driver, std::uint32_t handle, Win32MilesSampleKind kind) {
        const auto found = miles_drivers_.find(driver);
        if (!handle || found == miles_drivers_.end()) { return nullptr; }
        auto& samples = found->second.samples;
        const auto slot = std::ranges::find(samples, handle, &MilesSampleSlot::handle);
        return slot != samples.end() && slot->kind == kind && !slot->stream_owner ? &*slot : nullptr;
    }

    bool miles_guest_addresses_overlap(std::uint32_t address, std::uint32_t size) const {
        const auto overlaps = [&](std::uint32_t other, std::uint32_t other_size) {
            return other && std::uint64_t{address} + size > other && std::uint64_t{other} + other_size > address;
        };
        return std::ranges::any_of(miles_drivers_, [&](const auto& entry) {
            const auto& driver = entry.second;
            const auto& provider = driver.fast_2d_provider;
            if (provider && (overlaps(provider->allocation, miles_fast_2d_provider_bytes) ||
                             std::ranges::any_of(provider->listeners, [&](std::uint32_t listener) {
                                 return overlaps(listener, miles_listener_bytes);
                             }))) {
                return true;
            }
            return overlaps(driver.output_pool, miles_sample_pool_bytes) ||
                std::ranges::any_of(driver.samples, [&](const MilesSampleSlot& sample) {
                    return sample.kind == Win32MilesSampleKind::positional &&
                        overlaps(sample.handle, miles_positional_sample_bytes);
                });
        });
    }

    template<class Submit>
    void render(std::span<std::int16_t> samples, std::uint32_t padding, Sink sink, std::uint64_t generation,
                const Submit& submit);
    void observe_padding(std::uint32_t padding, std::uint64_t generation);
    void retire_audio(std::uint32_t padding, std::uint64_t generation);
    void replace_audio_endpoint(std::uint64_t generation) noexcept;
    bool has_foreground(const Device& device) const;
    bool focus_message(const X86WindowMessage& message);
    void refresh_focus(bool clear_gamepads = false);
    std::uint32_t exports(std::uint32_t slot, Args args, const X86Memory& memory);
    std::uint32_t set_redist_directory(std::uint32_t address, const X86Memory& memory);
    std::uint32_t wave(std::uint32_t slot, Args args, const X86Memory& memory);
    static void refresh_headers(WaveDevice& wave, const X86Memory& memory);
    static void retire_wave(WaveDevice& wave, std::uint64_t played);
    std::uint32_t sound(Object& obj, std::uint32_t slot, Args args, const X86Memory& memory);
    std::uint32_t buffer(Buffer& buffer, std::uint32_t slot, Args args, const X86Memory& memory);
    std::uint32_t input(std::uint32_t slot, Args args, const X86Memory& memory);
    std::uint32_t device(Device& device, std::uint32_t slot, Args args, const X86Memory& memory);
    GamepadControls sample_gamepad(Device& device, std::optional<std::uint32_t> sequence = {});
    std::uint32_t create(Object obj, std::span<std::byte> result, const X86Memory& memory);

    Arena arena_;
    Arena::Block redist_directory_{};
    std::uint32_t miles_malloc_ = miles_default_malloc;
    std::uint32_t miles_free_ = miles_default_free;
    std::unordered_map<std::uint32_t, MilesDigitalDriver> miles_drivers_;
    Arena::Block miles_provider_name_{};
    bool headless_;
    std::function<std::optional<Win32GamepadState>()> poll_gamepad_;
    XInputGamepad physical_gamepad_;
    std::mutex mutex_;
    std::unordered_map<std::uint32_t, Object> objects_;
    Win32Timing timing_;
    InputState state_;
    bool app_active_{true};
    // No initial activation message is required. Zero after deactivation means no active/focused guest window.
    std::optional<std::uint32_t> active_window_;
    std::optional<std::uint32_t> focused_window_;
    std::uint32_t input_sequence_{};
    std::unordered_map<std::uint32_t, WaveDevice> waves_;
    std::uint32_t next_wave_handle_ = 0xe2000000;
    std::uint64_t submitted_frames_{};
    std::uint64_t endpoint_generation_{};
    std::vector<float> mixed_;
    std::vector<std::pair<PcmRing*, PcmRing::RenderCheckpoint>> render_checkpoints_;
    std::unique_ptr<PcmOutput> output_;
};

bool Win32Media::Impl::has_foreground(const Device& device) const {
    if (!device.foreground || device.kind == InputDevice::gamepad) {
        return true;
    }
    return app_active_ && (!active_window_ ||
           (*active_window_ && (!device.cooperative_window || *active_window_ == device.cooperative_window)));
}

void Win32Media::Impl::refresh_focus(bool clear_gamepads) {
    state_.clear_focus();
    for (auto& [address, object] : objects_) {
        auto& device = object.device;
        if (device.kind == InputDevice::gamepad) {
            if (clear_gamepads) { device.discard_events(); }
            continue;
        }
        if (!device.foreground) { continue; }
        device.discard_events();
        if (device.kind == InputDevice::mouse) {
            device.cursor = state_.mouse;
        }
        if (device.acquired && !has_foreground(device)) {
            device.acquired = false;
            device.focus_lost = true;
        }
    }
}

bool Win32Media::Impl::focus_message(const X86WindowMessage& message) {
    const auto window = message.window;
    switch (message.message) {
    case WM_ACTIVATEAPP: {
        const bool active = message.wparam != 0;
        if (app_active_ != active) {
            app_active_ = active;
            if (active) {
                if (!active_window_.value_or(0)) { active_window_ = window; }
                if (!focused_window_.value_or(0)) { focused_window_ = *active_window_; }
            }
            refresh_focus(!active);
        }
        return true;
    }
    case WM_SIZE:
        if (message.wparam != SIZE_MINIMIZED) {
            return false;
        }
        [[fallthrough]];
    case WM_ACTIVATE:
        if (message.message == WM_ACTIVATE && LOWORD(message.wparam) != WA_INACTIVE && !HIWORD(message.wparam)) {
            if (active_window_ != window || focused_window_ != window) {
                active_window_ = focused_window_ = window;
                refresh_focus();
            }
        } else if (!active_window_ || active_window_ == window) {
            active_window_ = 0;
            if (!focused_window_ || focused_window_ == window) { focused_window_ = 0; }
            refresh_focus();
        }
        return true;
    case WM_SETFOCUS:
        if (focused_window_ != window) {
            focused_window_ = window;
            refresh_focus();
        }
        return true;
    case WM_KILLFOCUS:
        if (!focused_window_ || focused_window_ == window) {
            focused_window_ = 0;
            refresh_focus(true);
        }
        return true;
    default:
        return false;
    }
}

std::uint32_t Win32Media::Impl::create(Object obj, std::span<std::byte> result, const X86Memory& memory) {
    const auto slots = arities(obj.type).size();
    const auto block = arena_.take(static_cast<std::uint32_t>((slots + 1) * 4));
    obj.guest = block;
    try {
        auto bytes = memory.write(block.address, block.size);
        write32(bytes, 0, block.address + 4);
        for (std::uint32_t slot = 0; slot < slots; ++slot) {
            write32(bytes, 4 + slot * 4, token(obj.type, slot));
        }
        objects_.emplace(block.address, std::move(obj));
        write32(result, 0, block.address);
    } catch (...) {
        arena_.release(block);
        throw;
    }
    return S_OK;
}

std::uint32_t Win32Media::Impl::set_redist_directory(std::uint32_t address, const X86Memory& memory) {
    // The path is guest state. No host file or provider is opened here.
    const auto path = address ? memory.string(address) : std::string_view{};
    const bool add_separator = !path.empty() && path.find_last_of("/\\:") != path.size() - 1;
    const auto terminated_size = path.size() + static_cast<std::size_t>(add_separator) + 1;
    if (terminated_size > MAX_PATH) { return 0; }
    const auto block = redist_directory_.address ? redist_directory_ : arena_.take(MAX_PATH, &memory);
    const auto output = memory.write(block.address, terminated_size);
    if (!path.empty()) {
        std::memmove(output.data(), path.data(), path.size());
    }
    if (add_separator) {
        output[path.size()] = std::byte{'/'};
    }
    output.back() = std::byte{};
    redist_directory_ = block;
    return block.address;
}

std::uint32_t Win32Media::Impl::exports(std::uint32_t slot, Args args, const X86Memory& memory) {
    if (slot >= wave_count && slot <= wave_restart) { return wave(slot, args, memory); }
    switch (slot) {
    case miles_set_redist_directory:
        return set_redist_directory(args[0], memory);
    case miles_set_malloc:
        return std::exchange(miles_malloc_, args[0] ? args[0] : miles_default_malloc);
    case miles_set_free:
        return std::exchange(miles_free_, args[0] ? args[0] : miles_default_free);
    case sound_create: case sound_create8: {
        const auto result = memory.write(args[1], 4);
        write32(result, 0, 0);
        if (args[2]) { reject(CLASS_E_NOAGGREGATION); }
        if (args[0]) {
            const auto guid = read_guid(memory, args[0]);
            if (guid != GUID_NULL && guid != DSDEVID_DefaultPlayback && guid != DSDEVID_DefaultVoicePlayback) {
                reject(DSERR_NODRIVER);
            }
        }
        return create(Object{.type = Interface::sound, .version8 = slot == sound_create8}, result, memory);
    }
    case input_create: {
        const auto result = memory.write(args[3], 4);
        write32(result, 0, 0);
        if (args[4]) { reject(CLASS_E_NOAGGREGATION); }
        if (args[1] != 0x0800) { reject(DIERR_OLDDIRECTINPUTVERSION); }
        if (read_guid(memory, args[2]) != IID_IDirectInput8A) { reject(E_NOINTERFACE); }
        return create(Object{.type = Interface::input}, result, memory);
    }
    case time_get:
    case time_begin:
    case time_end:
    case time_caps:
        return timing_.timer_call(static_cast<WinmmTimer>(slot - time_get), args, memory);
    }
    reject(E_NOTIMPL);
}


std::uint32_t Win32Media::Impl::wave(std::uint32_t slot, Args args, const X86Memory& memory) {
    if (slot == wave_count) { return headless_ || waveOutGetNumDevs() ? 1u : 0u; }
    if (slot == wave_open) {
        if (args[1] != WAVE_MAPPER && args[1] != 0) { return MMSYSERR_BADDEVICEID; }
        if (args[3] || (args[5] & ~(WAVE_FORMAT_QUERY | WAVE_FORMAT_DIRECT))) { return MMSYSERR_NOTSUPPORTED; }
        PcmFormat format;
        try {
            format = read_pcm(memory, args[2]);
        } catch (const MediaError&) {
            return WAVERR_BADFORMAT;
        }
        if (args[5] & WAVE_FORMAT_QUERY) { return MMSYSERR_NOERROR; }
        const auto result = memory.write(args[0], 4);
        write32(result, 0, 0);
        if (next_wave_handle_ == first_token) { return MMSYSERR_NOMEM; }
        if (!headless_ && !output_->start()) { return MMSYSERR_NODRIVER; }
        const auto handle = next_wave_handle_++;
        waves_.emplace(handle, WaveDevice{.format = format});
        write32(result, 0, handle);
        return MMSYSERR_NOERROR;
    }

    const auto found = waves_.find(args[0]);
    if (found == waves_.end()) { return MMSYSERR_INVALHANDLE; }
    auto& wave = found->second;
    refresh_headers(wave, memory);
    if (slot == wave_pause || slot == wave_restart) {
        wave.paused = slot == wave_pause;
        return MMSYSERR_NOERROR;
    }
    if (slot == wave_close) {
        if (!wave.jobs.empty()) { return WAVERR_STILLPLAYING; }
        std::vector<std::span<std::byte>> headers;
        headers.reserve(wave.headers.size());
        for (const auto& [address, header] : wave.headers) {
            headers.push_back(memory.write(address, 32));
        }
        for (const auto fields : headers) {
            write32(fields, 16, read32(fields, 16) & ~WHDR_PREPARED);
        }
        waves_.erase(found);
        return MMSYSERR_NOERROR;
    }
    if (slot == wave_reset) {
        // Validate all WAVEHDR destinations before canceling playback or changing any flags.
        std::vector<std::span<std::byte>> headers;
        headers.reserve(wave.jobs.size());
        for (const auto& job : wave.jobs) {
            headers.push_back(memory.write(job.header, 32));
        }
        for (std::size_t index = 0; index < headers.size(); ++index) {
            const auto fields = headers[index];
            write32(fields, 16, (read32(fields, 16) | WHDR_DONE | WHDR_PREPARED) & ~WHDR_INQUEUE);
            wave.headers.at(wave.jobs[index].header).state = WaveState::prepared;
        }
        wave.jobs.clear();
        wave.completed_bytes = wave.queued_bytes = 0;
        wave.paused = false;
        return MMSYSERR_NOERROR;
    }
    if (slot == wave_position) {
        if (args[2] < 12) { return MMSYSERR_INVALPARAM; }
        const auto info = memory.write(args[1], 12);
        const auto bytes = wave.completed_bytes +
                          (wave.jobs.empty() ? 0 : wave.jobs.front().pcm.played_bytes());
        const auto frames = bytes / wave.format.frame_bytes();
        const auto type = read32(info);
        constexpr auto bytes_type = static_cast<std::uint32_t>(TIME_BYTES);
        if (type != TIME_MS && type != TIME_SAMPLES && type != TIME_BYTES) {
            write32(info, 0, bytes_type);
        }
        const auto position = type == TIME_MS ? frames * 1000 / wave.format.rate :
                              type == TIME_SAMPLES ? frames : bytes;
        write32(info, 4, static_cast<std::uint32_t>(position));
        write32(info, 8, 0);
        return MMSYSERR_NOERROR;
    }

    if (args[2] < 32) { return MMSYSERR_INVALPARAM; }
    const auto header = memory.write(args[1], 32);
    const auto flags = read32(header, 16);
    const auto entry = wave.headers.find(args[1]);
    if (slot == wave_prepare) {
        if (entry != wave.headers.end()) { return MMSYSERR_NOERROR; }
        const auto data = read32(header);
        const auto bytes = read32(header, 4);
        if (flags || !bytes || bytes > max_audio_bytes || bytes % wave.format.frame_bytes()) {
            return MMSYSERR_INVALPARAM;
        }
        static_cast<void>(memory.read(data, bytes));
        wave.headers.emplace(args[1], WaveHeader{data, bytes, WaveState::prepared});
        write32(header, 16, WHDR_PREPARED);
        return MMSYSERR_NOERROR;
    }
    if (entry == wave.headers.end()) {
        return slot == wave_unprepare ? MMSYSERR_NOERROR : WAVERR_UNPREPARED;
    }
    if (entry->second.state == WaveState::queued) { return WAVERR_STILLPLAYING; }
    if (slot == wave_unprepare) {
        write32(header, 16, flags & ~WHDR_PREPARED);
        wave.headers.erase(entry);
        return MMSYSERR_NOERROR;
    }

    const auto bytes = read32(header, 4);
    if (flags & (WHDR_BEGINLOOP | WHDR_ENDLOOP)) { return MMSYSERR_NOTSUPPORTED; }
    if (read32(header) != entry->second.data || !bytes || bytes > entry->second.capacity ||
        bytes % wave.format.frame_bytes()) { return MMSYSERR_INVALPARAM; }
    if (bytes > max_audio_bytes - wave.queued_bytes) { return MMSYSERR_NOMEM; }
    PcmRing pcm(wave.format, bytes);
    pcm.write(pcm.split(0, bytes), memory.read(entry->second.data, bytes), {});
    pcm.play(false);
    wave.jobs.push_back({args[1], std::move(pcm)});
    wave.queued_bytes += bytes;
    entry->second.state = WaveState::queued;
    write32(header, 16, (flags | WHDR_PREPARED | WHDR_INQUEUE) & ~WHDR_DONE);
    return MMSYSERR_NOERROR;
}

void Win32Media::Impl::refresh_headers(WaveDevice& wave, const X86Memory& memory) {
    struct Completion {
        WaveHeader& header;
        std::span<std::byte> bytes;
    };
    // A guest write fault must leave every completion pending for the next refresh.
    std::vector<Completion> completed;
    for (auto& [address, header] : wave.headers) {
        if (header.state == WaveState::done) {
            completed.push_back({header, memory.write(address, 32)});
        }
    }
    for (const auto& [header, bytes] : completed) {
        write32(bytes, 16, (read32(bytes, 16) | WHDR_DONE | WHDR_PREPARED) & ~WHDR_INQUEUE);
        header.state = WaveState::prepared;
    }
}

void Win32Media::Impl::retire_wave(WaveDevice& wave, std::uint64_t played) {
    while (!wave.jobs.empty()) {
        auto& job = wave.jobs.front();
        job.pcm.retire(played);
        if (job.pcm.playing()) { break; }
        wave.completed_bytes += job.pcm.size();
        wave.queued_bytes -= job.pcm.size();
        wave.headers.at(job.header).state = WaveState::done;
        wave.jobs.pop_front();
    }
}


std::uint32_t Win32Media::Impl::sound(Object& obj, std::uint32_t slot, Args args, const X86Memory& memory) {
    switch (slot) {
    case 3: { // CreateSoundBuffer
        auto result = memory.write(args[2], 4);
        write32(result, 0, 0);
        if (args[3]) { reject(CLASS_E_NOAGGREGATION); }
        const auto description = memory.read(args[1], 20);
        const auto structure_size = read32(description);
        if (structure_size != 20 && structure_size != 36) { reject(DSERR_INVALIDPARAM); }
        static_cast<void>(memory.read(args[1], structure_size));
        const auto flags = read32(description, 4);
        if (flags & (DSBCAPS_CTRL3D | DSBCAPS_CTRLFX | DSBCAPS_LOCHARDWARE)) { reject(DSERR_UNSUPPORTED); }
        const bool primary = (flags & DSBCAPS_PRIMARYBUFFER) != 0;
        const auto format = primary ? PcmFormat{} : read_pcm(memory, read32(description, 16));
        const auto bytes = primary ? 9600u : read32(description, 8);
        if (!bytes || bytes > max_audio_bytes || bytes % format.frame_bytes()) { reject(DSERR_INVALIDPARAM); }
        PcmRing pcm(format, bytes);
        const auto staging = arena_.take(bytes);
        try {
            auto storage = memory.write(staging.address, bytes);
            std::ranges::fill(storage, format.bits == 8 ? std::byte{128} : std::byte{});
            return create(Object{.type = Interface::buffer, .version8 = obj.version8 && !primary,
                                 .buffer = Buffer{std::move(pcm), staging, flags, {}}}, result, memory);
        } catch (...) {
            arena_.release(staging);
            throw;
        }
    }
    case 4: { // GetCaps, x86 DSCAPS contains 24 DWORDs.
        const auto caps = memory.write(args[1], 96);
        if (read32(caps) != 96) { reject(DSERR_INVALIDPARAM); }
        std::ranges::fill(caps.subspan(4), std::byte{});
        write32(caps, 4, DSCAPS_PRIMARYMONO | DSCAPS_PRIMARYSTEREO | DSCAPS_PRIMARY8BIT | DSCAPS_PRIMARY16BIT |
                         DSCAPS_SECONDARYMONO | DSCAPS_SECONDARYSTEREO | DSCAPS_SECONDARY8BIT | DSCAPS_SECONDARY16BIT |
                         DSCAPS_CONTINUOUSRATE | DSCAPS_EMULDRIVER);
        write32(caps, 8, 8000);
        write32(caps, 12, 192000);
        write32(caps, 16, 1);
        return S_OK;
    }
    case 6: // SetCooperativeLevel
        return args[2] >= DSSCL_NORMAL && args[2] <= DSSCL_WRITEPRIMARY ? S_OK : DSERR_INVALIDPARAM;
    case 7: return S_OK; // Compact
    case 8: // GetSpeakerConfig
        write32(memory.write(args[1], 4), 0, DSSPEAKER_STEREO);
        return S_OK;
    default:
        reject(E_NOTIMPL);
    }
}

std::uint32_t Win32Media::Impl::buffer(Buffer& value, std::uint32_t slot, Args args, const X86Memory& memory) {
    auto& pcm = value.pcm;
    switch (slot) {
    case 3: { // GetCaps
        const auto bytes = memory.write(args[1], 20);
        if (read32(bytes) != 20) { reject(DSERR_INVALIDPARAM); }
        write32(bytes, 4, value.flags | DSBCAPS_LOCSOFTWARE);
        write32(bytes, 8, pcm.size());
        write32(bytes, 12, 0);
        write32(bytes, 16, 0);
        return S_OK;
    }
    case 4: { // GetCurrentPosition
        const auto play = args[1] ? memory.write(args[1], 4) : std::span<std::byte>{};
        const auto write = args[2] ? memory.write(args[2], 4) : std::span<std::byte>{};
        if (!play.empty()) { write32(play, 0, pcm.play_cursor()); }
        if (!write.empty()) { write32(write, 0, pcm.write_cursor()); }
        return S_OK;
    }
    case 5: { // GetFormat
        if (args[1] && args[2] < 18) { reject(DSERR_INVALIDPARAM); }
        const auto bytes = args[1] ? memory.write(args[1], 18) : std::span<std::byte>{};
        const auto count = args[3] ? memory.write(args[3], 4) : std::span<std::byte>{};
        if (!bytes.empty()) { write_pcm(bytes, pcm.format); }
        if (!count.empty()) { write32(count, 0, 18); }
        return S_OK;
    }
    case 6: write32(memory.write(args[1], 4), 0, signed_bits(pcm.volume)); return S_OK;
    case 7: write32(memory.write(args[1], 4), 0, signed_bits(pcm.pan)); return S_OK;
    case 8: write32(memory.write(args[1], 4), 0, pcm.frequency); return S_OK;
    case 9: {
        const auto flags = (pcm.playing() ? DSBSTATUS_PLAYING : 0) |
                           (pcm.playing() && pcm.looping() ? DSBSTATUS_LOOPING : 0);
        write32(memory.write(args[1], 4), 0, flags);
        return S_OK;
    }
    case 11: { // Lock
        if (value.lock) { reject(DSERR_INVALIDCALL); }
        const auto flags = args[7];
        if (flags & ~(DSBLOCK_FROMWRITECURSOR | DSBLOCK_ENTIREBUFFER)) { reject(DSERR_INVALIDPARAM); }
        const auto offset = flags & DSBLOCK_ENTIREBUFFER ? 0 :
                            flags & DSBLOCK_FROMWRITECURSOR ? pcm.write_cursor() : args[1];
        const auto count = flags & DSBLOCK_ENTIREBUFFER ? pcm.size() : args[2];
        if (offset >= pcm.size() || count > pcm.size()) { reject(DSERR_INVALIDPARAM); }
        const auto window = pcm.split(offset, count);
        if ((args[5] == 0) != (args[6] == 0) || (window.second && !args[5])) { reject(DSERR_INVALIDPARAM); }
        const auto pointer1 = memory.write(args[3], 4);
        const auto size1 = memory.write(args[4], 4);
        const auto pointer2 = args[5] ? memory.write(args[5], 4) : std::span<std::byte>{};
        const auto size2 = args[6] ? memory.write(args[6], 4) : std::span<std::byte>{};
        write32(pointer1, 0, value.samples.address + window.offset);
        write32(size1, 0, window.first);
        if (!pointer2.empty()) {
            write32(pointer2, 0, window.second ? value.samples.address : 0);
            write32(size2, 0, window.second);
        }
        value.lock = window;
        return S_OK;
    }
    case 12: // Play
        if (args[1] || (args[3] & ~DSBPLAY_LOOPING)) { reject(DSERR_INVALIDPARAM); }
        if (!headless_ && !output_->start()) { reject(DSERR_NODRIVER); }
        pcm.play((args[3] & DSBPLAY_LOOPING) != 0);
        return S_OK;
    case 13:
        if (args[1] >= pcm.size() || args[1] % pcm.format.frame_bytes()) { reject(DSERR_INVALIDPARAM); }
        pcm.seek(args[1]);
        return S_OK;
    case 14: { // SetFormat for the primary buffer
        if (!(value.flags & DSBCAPS_PRIMARYBUFFER) || pcm.playing() || value.lock) { reject(DSERR_INVALIDCALL); }
        const auto format = read_pcm(memory, args[1]);
        pcm = PcmRing(format, pcm.size());
        std::ranges::fill(memory.write(value.samples.address, pcm.size()),
                          format.bits == 8 ? std::byte{128} : std::byte{});
        return S_OK;
    }
    case 15: {
        const auto volume = std::bit_cast<std::int32_t>(args[1]);
        if (volume < DSBVOLUME_MIN || volume > DSBVOLUME_MAX) { reject(DSERR_INVALIDPARAM); }
        pcm.volume = volume;
        return S_OK;
    }
    case 16: {
        const auto pan = std::bit_cast<std::int32_t>(args[1]);
        if (pan < DSBPAN_LEFT || pan > DSBPAN_RIGHT) { reject(DSERR_INVALIDPARAM); }
        pcm.pan = pan;
        return S_OK;
    }
    case 17:
        if (args[1] && (args[1] < DSBFREQUENCY_MIN || args[1] > DSBFREQUENCY_MAX)) { reject(DSERR_INVALIDPARAM); }
        pcm.frequency = args[1] ? args[1] : pcm.format.rate;
        return S_OK;
    case 18: pcm.stop(); return S_OK;
    case 19: { // Unlock
        if (!value.lock) { reject(DSERR_INVALIDCALL); }
        const auto window = *value.lock;
        if (args[1] != value.samples.address + window.offset || args[2] > window.first ||
            args[3] != (window.second ? value.samples.address : 0) || args[4] > window.second) {
            reject(DSERR_INVALIDPARAM);
        }
        const auto first = args[2] ? memory.read(args[1], args[2]) : std::span<const std::byte>{};
        const auto second = args[4] ? memory.read(args[3], args[4]) : std::span<const std::byte>{};
        pcm.write({window.offset, args[2], args[4]}, first, second);
        value.lock.reset();
        return S_OK;
    }
    case 20: return S_OK; // Restore
    default: reject(E_NOTIMPL);
    }
}

std::uint32_t Win32Media::Impl::input(std::uint32_t slot, Args args, const X86Memory& memory) {
    if (slot != 3 && slot != 5) { reject(E_NOTIMPL); }
    const auto guid = read_guid(memory, args[1]);
    std::optional<InputDevice> kind;
    if (guid == GUID_SysMouse) {
        kind = InputDevice::mouse;
    } else if (guid == GUID_SysKeyboard) {
        kind = InputDevice::keyboard;
    } else if (guid == win32_gamepad_instance && (poll_gamepad_ || physical_gamepad_.available())) {
        kind = InputDevice::gamepad;
    }
    if (slot == 5) { return kind ? DI_OK : DIERR_DEVICENOTREG; }

    const auto result = memory.write(args[2], 4);
    write32(result, 0, 0);
    if (args[3]) { reject(CLASS_E_NOAGGREGATION); }
    if (!kind) { reject(DIERR_DEVICENOTREG); }
    return create(Object{.type = Interface::device, .device = Device{.kind = *kind}}, result, memory);
}

Win32InputEnumeration Win32Media::Impl::plan_input_enumeration(Args args) {
    const std::lock_guard lock(mutex_);
    Win32InputEnumeration result{.callback = args[2], .reference = args[3]};
    const auto object = objects_.find(args[0]);
    if (object == objects_.end() || object->second.type != Interface::input) {
        result.status = static_cast<std::uint32_t>(E_POINTER);
        return result;
    }
    const bool gamepad_registered = poll_gamepad_ || physical_gamepad_.available();

    constexpr std::uint32_t supported_flags = DIEDFL_ATTACHEDONLY | DIEDFL_FORCEFEEDBACK |
                                              DIEDFL_INCLUDEALIASES | DIEDFL_INCLUDEPHANTOMS | DIEDFL_INCLUDEHIDDEN;
    const auto selector = args[1];
    const auto flags = args[4];
    if (!result.callback || (flags & ~supported_flags) ||
        (selector > DI8DEVCLASS_GAMECTRL && (selector < DI8DEVTYPE_DEVICE || selector > DI8DEVTYPE_SUPPLEMENTAL))) {
        result.status = static_cast<std::uint32_t>(DIERR_INVALIDPARAM);
        return result;
    }
    if (flags & DIEDFL_FORCEFEEDBACK) {
        return result; // The virtual inventory has no force-feedback devices.
    }

    constexpr std::array<std::uint32_t, 3> device_classes{
        DI8DEVCLASS_KEYBOARD, DI8DEVCLASS_POINTER, DI8DEVCLASS_GAMECTRL,
    };
    for (std::size_t index = 0; index < input_identities.size(); ++index) {
        const auto& identity = input_identities[index];
        if (selector != DI8DEVCLASS_ALL && selector != device_classes[index] &&
            selector != GET_DIDEVICE_TYPE(identity.type)) {
            continue;
        }
        if (index == static_cast<std::size_t>(InputDevice::gamepad) &&
            (!gamepad_registered || ((flags & DIEDFL_ATTACHEDONLY) &&
                                     !(poll_gamepad_ ? poll_gamepad_().has_value() : physical_gamepad_.attached())))) {
            continue;
        }
        const auto instance = input_device_instance(identity, sizeof(DIDEVICEINSTANCEA));
        std::memcpy(result.devices[result.count++].data(), &instance, sizeof(instance));
    }
    return result;
}

Win32InputObjectEnumeration Win32Media::Impl::plan_input_object_enumeration(Args args) {
    const std::lock_guard lock(mutex_);
    Win32InputObjectEnumeration result{.callback = args[1], .reference = args[2]};
    const auto object = objects_.find(args[0]);
    if (object == objects_.end() || object->second.type != Interface::device) {
        result.status = static_cast<std::uint32_t>(E_POINTER);
        return result;
    }
    if (object->second.device.kind != InputDevice::mouse) {
        result.status = static_cast<std::uint32_t>(E_NOTIMPL);
        return result;
    }
    constexpr DWORD force_feedback = DIDFT_FFACTUATOR | DIDFT_FFEFFECTTRIGGER;
    constexpr DWORD supported_flags = DIDFT_AXIS | DIDFT_BUTTON | DIDFT_POV | DIDFT_COLLECTION | DIDFT_NODATA |
        DIDFT_NOCOLLECTION | force_feedback | DIDFT_VENDORDEFINED | DIDFT_ALIAS | DIDFT_OUTPUT;
    const auto flags = args[3];
    if (!result.callback || (flags & ~supported_flags)) {
        result.status = static_cast<std::uint32_t>(DIERR_INVALIDPARAM);
        return result;
    }
    // System mouse objects are not HID aliases, vendor-defined controls, or outputs.
    // Native ignores alias and vendor selectors for this device but requires output if requested.
    const auto filter = flags & ~(DIDFT_VENDORDEFINED | DIDFT_ALIAS);
    const auto collection = filter & DIDFT_NOCOLLECTION;
    if ((filter & (force_feedback | DIDFT_OUTPUT)) || (collection && collection != DIDFT_NOCOLLECTION)) {
        return result;
    }
    for (const auto& descriptor : mouse_objects) {
        if (filter != DIDFT_ALL && !(filter & DIDFT_GETTYPE(descriptor.type))) {
            continue;
        }
        const auto instance = mouse_object_instance(descriptor, sizeof(DIDEVICEOBJECTINSTANCEA));
        std::memcpy(result.objects[result.count++].data(), &instance, sizeof(instance));
    }
    return result;
}

GamepadControls Win32Media::Impl::sample_gamepad(Device& device, std::optional<std::uint32_t> sequence) {
    const auto sample = poll_gamepad_ ? XInputGamepad::Poll{poll_gamepad_()} : physical_gamepad_.poll();
    if (sample.lost_selection) {
        for (auto& [address, object] : objects_) {
            if (object.type == Interface::device && object.device.kind == InputDevice::gamepad) {
                object.device.discard_events();
                object.device.gamepad_lost = true;
            }
        }
        reject(DIERR_INPUTLOST);
    }
    if (!sample.state) {
        device.discard_events();
        device.gamepad_lost = true;
        reject(DIERR_INPUTLOST);
    }
    device.gamepad_lost = false;
    const auto controls = gamepad_controls(*sample.state);
    if (sequence) {
        if (device.previous_gamepad) {
            const auto timestamp = static_cast<std::uint32_t>(timing_.counter() / 1'000'000);
            for (std::size_t index = 0; index < controls.size(); ++index) {
                const auto offset = device.gamepad_format.offsets[index];
                if (offset && controls[index] != (*device.previous_gamepad)[index]) {
                    device.enqueue({*offset, controls[index], timestamp, *sequence});
                }
            }
        }
        device.previous_gamepad = controls;
    }
    return controls;
}

std::uint32_t Win32Media::Impl::device(Device& device, std::uint32_t slot, Args args, const X86Memory& memory) {
    const bool mouse = device.kind == InputDevice::mouse;
    const bool gamepad = device.kind == InputDevice::gamepad;
    const auto require_acquired = [&] {
        if (!device.acquired) { reject(device.focus_lost ? DIERR_INPUTLOST : DIERR_NOTACQUIRED); }
    };
    switch (slot) {
    case 3: { // GetCapabilities
        const auto size = read32(memory.read(args[1], 4));
        if (size != sizeof(DIDEVCAPS) && size != sizeof(DIDEVCAPS_DX3)) { reject(DIERR_INVALIDPARAM); }
        auto bytes = memory.write(args[1], size);
        std::ranges::fill(bytes.subspan(4), std::byte{});
        const auto polling = gamepad ? DIDC_POLLEDDEVICE | DIDC_POLLEDDATAFORMAT : 0;
        write32(bytes, 4, DIDC_ATTACHED | DIDC_EMULATED | polling);
        write32(bytes, 8, input_identities[static_cast<std::size_t>(device.kind)].type);
        if (gamepad) {
            write32(bytes, 12, 5);
            write32(bytes, 16, static_cast<std::uint32_t>(gamepad_buttons.size()));
            write32(bytes, 20, 1);
        } else {
            write32(bytes, 12, mouse ? 3 : 0);
            write32(bytes, 16, mouse ? 5 : 256);
        }
        return DI_OK;
    }
    case 5: case 6: { // GetProperty / SetProperty
        const auto property_id = args[1];
        const bool get = slot == 5;
        const bool gain = property_id == force_feedback_gain_property;
        if (property_id != buffer_size_property && property_id != axis_mode_property && !gain) {
            reject(DIERR_UNSUPPORTED);
        }
        if (!get && device.acquired && !gain) { reject(DIERR_ACQUIRED); }
        const auto property = memory.read(args[2], 20);
        if (read32(property) != 20 || read32(property, 4) != 16 || read32(property, 8) ||
            read32(property, 12) != DIPH_DEVICE) {
            reject(DIERR_INVALIDPARAM);
        }
        if (gain) {
            if (get) {
                write32(memory.write(args[2], 20), 16, device.force_feedback_gain);
            } else {
                // Native non-force-feedback devices accept a 16-bit gain in a DIPROPDWORD, even while acquired.
                const auto value = read32(property, 16);
                if (value > std::numeric_limits<std::uint16_t>::max()) { reject(DIERR_INVALIDPARAM); }
                device.force_feedback_gain = value;
            }
            return DI_OK;
        }
        if (get) {
            const auto value = property_id == buffer_size_property ? device.buffer_size : device.axis_mode;
            write32(memory.write(args[2], 20), 16, value);
        } else if (property_id == buffer_size_property) {
            device.buffer_size = read32(property, 16);
            device.discard_events();
        } else {
            const auto mode = read32(property, 16);
            const std::uint32_t supported = gamepad ? DIPROPAXISMODE_ABS : DIPROPAXISMODE_REL;
            if (device.kind == InputDevice::keyboard) {
                if (mode != DIPROPAXISMODE_ABS && mode != DIPROPAXISMODE_REL) { reject(DIERR_INVALIDPARAM); }
                device.axis_mode = mode;
                return DI_PROPNOEFFECT; // Key reports have no axes to reinterpret.
            }
            if (mode != supported) { reject(DIERR_INVALIDPARAM); }
            device.axis_mode = mode;
        }
        return DI_OK;
    }
    case 7: // Acquire
        if (!device.format_bytes) { reject(DIERR_INVALIDPARAM); }
        if (!has_foreground(device)) { reject(DIERR_OTHERAPPHASPRIO); }
        if (device.acquired) { return S_FALSE; }
        device.acquired = true;
        device.focus_lost = false;
        device.cursor = state_.mouse;
        device.discard_events();
        return DI_OK;
    case 8: // Unacquire
        device.focus_lost = false;
        if (!device.acquired) { return S_FALSE; }
        device.acquired = false;
        device.discard_events();
        return DI_OK;
    case 9: { // GetDeviceState
        require_acquired();
        if (args[1] != device.format_bytes) { reject(DIERR_INVALIDPARAM); }
        const auto bytes = memory.write(args[2], args[1]);
        if (gamepad) {
            write_gamepad(bytes, sample_gamepad(device), device.gamepad_format);
            return DI_OK;
        }
        if (!mouse) {
            std::ranges::copy(state_.keys, bytes.begin());
            return DI_OK;
        }
        for (std::size_t axis = 0; axis < state_.mouse.size(); ++axis) {
            constexpr auto low = std::numeric_limits<std::int32_t>::min();
            constexpr auto high = std::numeric_limits<std::int32_t>::max();
            const auto delta = std::clamp<std::int64_t>(state_.mouse[axis] - device.cursor[axis], low, high);
            write32(bytes, 4 * axis, signed_bits(static_cast<std::int32_t>(delta)));
        }
        std::ranges::copy(std::span(state_.buttons).first(bytes.size() - 12), bytes.begin() + 12);
        device.cursor = state_.mouse;
        return DI_OK;
    }
    case 10: { // GetDeviceData, x86 DIDEVICEOBJECTDATA and its pre-DirectInput 8 form
        if (!device.buffer_size) { reject(DIERR_NOTBUFFERED); }
        require_acquired();
        if (device.gamepad_lost) { reject(DIERR_INPUTLOST); }
        const auto stride = args[1];
        if ((stride != 16 && stride != 20) || (args[4] & ~DIGDD_PEEK)) { reject(DIERR_INVALIDPARAM); }
        const auto count_field = memory.write(args[3], 4);
        const auto count = std::min(read32(count_field), static_cast<std::uint32_t>(device.events.size()));
        if (args[2] && count) {
            const auto output = memory.write(args[2], count * stride);
            for (std::uint32_t index = 0; index < count; ++index) {
                const auto& event = device.events[index];
                const auto record = output.subspan(index * stride, stride);
                write32(record, 0, event.offset);
                write32(record, 4, event.value);
                write32(record, 8, event.timestamp);
                write32(record, 12, event.sequence);
                if (stride == 20) { write32(record, 16, 0xffffffffu); }
            }
        }
        write32(count_field, 0, count);
        const auto result = device.overflow ? DI_BUFFEROVERFLOW : DI_OK;
        if (!(args[4] & DIGDD_PEEK)) {
            for (std::uint32_t index = 0; index < count; ++index) {
                device.events.pop_front();
            }
            device.overflow = false;
        }
        return result;
    }
    case 11: { // SetDataFormat, x86 DIDATAFORMAT and DIOBJECTDATAFORMAT
        if (device.acquired) { reject(DIERR_ACQUIRED); }
        const auto format = memory.read(args[1], 24);
        const auto flags = read32(format, 8);
        const auto size = read32(format, 12);
        const auto count = read32(format, 16);
        if (read32(format) != 24 || read32(format, 4) != 16) { reject(DIERR_INVALIDPARAM); }
        if (gamepad) {
            if (!size || size > max_gamepad_format_bytes || size % 4 || flags != DIDF_ABSAXIS ||
                !count || count > size) { reject(DIERR_INVALIDPARAM); }
        } else if (mouse) {
            if ((size != 16 && size != 20) || flags != DIDF_RELAXIS || count != size - 9) { reject(DIERR_INVALIDPARAM); }
        } else if (size != 256 || count != 256 || (flags != DIDF_RELAXIS && flags != DIDF_ABSAXIS)) {
            reject(DIERR_INVALIDPARAM);
        }
        const auto entries = memory.read(read32(format, 20), count * 16);
        if (gamepad) {
            device.gamepad_format = parse_gamepad_format(size, entries, memory);
            device.format_bytes = size;
            return DI_OK;
        }
        std::array<bool, 256> seen{};
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = read32(entries, index * 16 + 4);
            const auto type = read32(entries, index * 16 + 8);
            if (offset >= size || seen[offset]) { reject(DIERR_INVALIDPARAM); }
            if (mouse && offset < 12) {
                if (offset % 4 || !(type & DIDFT_AXIS)) { reject(DIERR_INVALIDPARAM); }
            } else if (!(type & DIDFT_BUTTON)) {
                reject(DIERR_INVALIDPARAM);
            }
            seen[offset] = true;
        }
        device.format_bytes = size;
        device.axis_mode = flags == DIDF_RELAXIS ? DIPROPAXISMODE_REL : DIPROPAXISMODE_ABS;
        return DI_OK;
    }
    case 13: { // SetCooperativeLevel
        constexpr auto access = DISCL_EXCLUSIVE | DISCL_NONEXCLUSIVE;
        constexpr auto focus = DISCL_FOREGROUND | DISCL_BACKGROUND;
        if (!std::has_single_bit(args[2] & access) || !std::has_single_bit(args[2] & focus)) {
            reject(DIERR_INVALIDPARAM);
        }
        if (device.acquired) { reject(DIERR_ACQUIRED); }
        device.cooperative_window = args[1];
        device.foreground = (args[2] & DISCL_FOREGROUND) != 0;
        // Virtual devices accept exclusive requests without locking host devices or excluding guest peers.
        return DI_OK;
    }
    case 14: { // GetObjectInfo, native identity for the modeled relative mouse.
        if (!mouse) { reject(E_NOTIMPL); }
        const auto size = read32(memory.read(args[1], sizeof(std::uint32_t)));
        if (size != sizeof(DIDEVICEOBJECTINSTANCEA) && size != sizeof(DIDEVICEOBJECTINSTANCE_DX3A)) {
            reject(DIERR_INVALIDPARAM);
        }
        if (args[3] != DIPH_BYID) { reject(E_NOTIMPL); }
        const auto found = std::ranges::find_if(mouse_objects, [&](const MouseObject& object) {
            return object.type == args[2];
        });
        if (found == mouse_objects.end()) { reject(DIERR_OBJECTNOTFOUND); }
        const auto instance = mouse_object_instance(*found, size);
        std::memcpy(memory.write(args[1], size).data(), &instance, size);
        return DI_OK;
    }
    case 15: { // GetDeviceInfo
        const auto size = read32(memory.read(args[1], 4));
        if (size != sizeof(DIDEVICEINSTANCEA) && size != sizeof(DIDEVICEINSTANCE_DX3A)) {
            reject(DIERR_INVALIDPARAM);
        }
        const auto& description = input_identities[static_cast<std::size_t>(device.kind)];
        const auto identity = input_device_instance(description, size);
        std::memcpy(memory.write(args[1], size).data(), &identity, size);
        return DI_OK;
    }
    case 25: // Poll
        require_acquired();
        if (gamepad && device.buffer_size) {
            static_cast<void>(sample_gamepad(device, input_sequence_++));
            return DI_OK;
        }
        return DI_NOEFFECT;
    default: reject(E_NOTIMPL);
    }
}

std::uint32_t Win32Media::Impl::call(Interface type, std::uint32_t slot, Args args, const X86Memory& memory) {
    const std::lock_guard lock(mutex_);
    if (type == Interface::exports) { return exports(slot, args, memory); }
    const auto found = objects_.find(args[0]);
    if (found == objects_.end() || found->second.type != type) { reject(E_POINTER); }
    auto& obj = found->second;
    switch (slot) {
    case 0: { // QueryInterface
        const auto result = memory.write(args[2], 4);
        write32(result, 0, 0);
        const auto iid = read_guid(memory, args[1]);
        const auto supported = iid == IID_IUnknown ||
            (type == Interface::sound && (iid == IID_IDirectSound || (obj.version8 && iid == IID_IDirectSound8))) ||
            (type == Interface::buffer && (iid == IID_IDirectSoundBuffer || (obj.version8 && iid == IID_IDirectSoundBuffer8))) ||
            (type == Interface::input && iid == IID_IDirectInput8A) ||
            (type == Interface::device && iid == IID_IDirectInputDevice8A);
        if (!supported) { reject(E_NOINTERFACE); }
        ++obj.refs;
        write32(result, 0, obj.guest.address);
        return S_OK;
    }
    case 1: return ++obj.refs;
    case 2: {
        const auto refs = --obj.refs;
        if (!refs) {
            if (obj.buffer) { arena_.release(obj.buffer->samples); }
            arena_.release(obj.guest);
            objects_.erase(found);
        }
        return refs;
    }
    }
    switch (type) {
    case Interface::sound: return sound(obj, slot, args, memory);
    case Interface::buffer: return buffer(*obj.buffer, slot, args, memory);
    case Interface::input: return input(slot, args, memory);
    case Interface::device: return device(obj.device, slot, args, memory);
    default: reject(E_NOTIMPL);
    }
}

void Win32Media::Impl::replace_audio_endpoint(std::uint64_t generation) noexcept {
    if (endpoint_generation_) {
        // The old endpoint's final position is unknown. Remix its unconfirmed tail, which may repeat
        // frames played since the last observed padding. The new queue never credits that tail as played.
        for (auto& [address, object] : objects_) {
            if (object.buffer) { object.buffer->pcm.discard_unretired(); }
        }
        for (auto& [handle, wave] : waves_) {
            for (auto& job : wave.jobs) { job.pcm.discard_unretired(); }
        }
        for_each_miles_pcm([](PcmRing& pcm) { pcm.discard_unretired(); });
        submitted_frames_ = 0;
    }
    endpoint_generation_ = generation;
}

void Win32Media::Impl::observe_padding(std::uint32_t padding, std::uint64_t generation) {
    const std::lock_guard lock(mutex_);
    retire_audio(padding, generation);
}

void Win32Media::Impl::retire_audio(std::uint32_t padding, std::uint64_t generation) {
    if (generation && generation != endpoint_generation_) { replace_audio_endpoint(generation); }
    const auto played = submitted_frames_ - std::min<std::uint64_t>(submitted_frames_, padding);
    for (auto& [address, object] : objects_) {
        if (object.buffer) { object.buffer->pcm.retire(played); }
    }
    for (auto& [handle, wave] : waves_) { retire_wave(wave, played); }
    for_each_miles_pcm([played](PcmRing& pcm) { pcm.retire(played); });
}

template<class Submit>
void Win32Media::Impl::render(std::span<std::int16_t> samples, std::uint32_t padding, Sink sink, std::uint64_t generation,
                             const Submit& submit) {
    if ((sink != Sink::endpoint) != headless_ || samples.size() % PcmOutput::channels ||
        (sink != Sink::headless && !generation)) {
        throw std::invalid_argument("Invalid multimedia render sink or frame size");
    }
    const std::lock_guard lock(mutex_);
    retire_audio(padding, generation);
    mixed_.assign(samples.size(), 0.0f);
    const auto mix = [&](PcmRing& pcm, std::size_t offset) {
        render_checkpoints_.emplace_back(&pcm, pcm.checkpoint_render());
        return pcm.mix(std::span(mixed_).subspan(PcmOutput::channels * offset), submitted_frames_ + offset);
    };
    const auto discard = [&] {
        for (const auto& [pcm, checkpoint] : render_checkpoints_) { pcm->restore_render(checkpoint); }
        render_checkpoints_.clear();
    };
    // Keep guest calls from seeing speculative cursor and queue state before the endpoint accepts it.
    try {
        for (auto& [address, object] : objects_) {
            if (object.buffer) { mix(object.buffer->pcm, 0); }
        }
        for_each_miles_pcm([&](PcmRing& pcm) { mix(pcm, 0); });
        for (auto& [handle, wave] : waves_) {
            if (wave.paused) { continue; }
            std::size_t offset = 0;
            for (auto& job : wave.jobs) {
                offset += mix(job.pcm, offset);
                if (offset == mixed_.size() / PcmOutput::channels) { break; }
            }
        }
        std::ranges::transform(mixed_, samples.begin(), [](float sample) {
            return static_cast<std::int16_t>(std::clamp(std::lround(std::clamp(sample, -1.0f, 1.0f) * 32768.0f), -32768l, 32767l));
        });
        if (!submit()) {
            discard();
            return;
        }
    } catch (...) {
        discard();
        throw;
    }
    render_checkpoints_.clear();
    submitted_frames_ += samples.size() / PcmOutput::channels;
    if (sink == Sink::headless) {
        for (auto& [handle, wave] : waves_) { retire_wave(wave, submitted_frames_); }
        for (auto& [address, object] : objects_) {
            if (object.buffer) { object.buffer->pcm.retire(submitted_frames_); }
        }
        for_each_miles_pcm([this](PcmRing& pcm) { pcm.retire(submitted_frames_); });
    }
}

Win32Media::Win32Media(Win32MediaConfig config) : Win32Media(std::move(config), {}) {}
Win32Media::Win32Media(Win32MediaConfig config, PollXInputSlot poll_xinput_slot)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(poll_xinput_slot))) {}
Win32Media::~Win32Media() = default;

std::span<const Pe32ImportThunk> Win32Media::imports() noexcept { return import_table; }

bool Win32Media::is_input_enumeration(std::uint32_t address) noexcept {
    return address == token(Interface::input, enum_devices_slot);
}

template <std::size_t arity>
auto input_enum_arguments(const X86ThreadState& thread, const X86Memory& memory) {
    constexpr auto frame_size = sizeof(std::uint32_t) * (arity + 1);
    if (std::uint64_t{thread.esp} + frame_size >= x86_abi::address_limit) {
        throw X86MemoryFault("Guest enumeration frame wraps the address space",
                             {X86MemoryAccess::read, thread.esp, frame_size});
    }
    const auto stack = memory.read(thread.esp, frame_size);
    std::array<std::uint32_t, arity> args{};
    for (std::size_t index = 0; index < args.size(); ++index) {
        args[index] = read32(stack, (index + 1) * sizeof(std::uint32_t));
    }
    return args;
}

Win32InputEnumeration Win32Media::plan_input_enumeration(const X86ThreadState& thread, const X86Memory& memory) {
    return impl_->plan_input_enumeration(input_enum_arguments<Win32InputEnumeration::argument_count>(thread, memory));
}

bool Win32Media::is_input_object_enumeration(std::uint32_t address) noexcept {
    return address == token(Interface::device, enum_objects_slot);
}

Win32InputObjectEnumeration Win32Media::plan_input_object_enumeration(const X86ThreadState& thread,
                                                                     const X86Memory& memory) {
    return impl_->plan_input_object_enumeration(
        input_enum_arguments<Win32InputObjectEnumeration::argument_count>(thread, memory));
}

Win32MilesMemoryHooks Win32Media::miles_memory_hooks() const { return impl_->miles_memory_hooks(); }

void Win32Media::open_miles_digital_driver(std::uint32_t handle, PcmFormat format, std::uint32_t ring_bytes) {
    open_miles_digital_driver(handle, format, ring_bytes, 0);
}

void Win32Media::open_miles_digital_driver(std::uint32_t handle, PcmFormat format, std::uint32_t ring_bytes,
                                           std::uint32_t output_pool) {
    impl_->open_miles_digital_driver(handle, format, ring_bytes, output_pool);
}

bool Win32Media::close_miles_digital_driver(std::uint32_t handle) { return impl_->close_miles_digital_driver(handle); }

std::optional<PcmFormat> Win32Media::miles_digital_driver_format(std::uint32_t handle) const {
    return impl_->miles_digital_driver_format(handle);
}

std::uint32_t Win32Media::miles_fast_2d_provider_name(const X86Memory& memory) {
    return impl_->miles_fast_2d_provider_name(memory);
}

void Win32Media::set_miles_fast_2d_provider(std::uint32_t driver, std::uint32_t allocation) {
    impl_->set_miles_fast_2d_provider(driver, allocation);
}

bool Win32Media::register_miles_listener(std::uint32_t driver, std::uint32_t allocation) {
    return impl_->register_miles_listener(driver, allocation);
}

bool Win32Media::release_miles_listener(std::uint32_t driver, std::uint32_t listener) {
    return impl_->release_miles_listener(driver, listener);
}

std::vector<std::uint32_t> Win32Media::miles_listener_allocations(std::uint32_t driver) const {
    return impl_->miles_listener_allocations(driver);
}

std::uint32_t Win32Media::allocate_miles_2d_sample(std::uint32_t driver) {
    return impl_->allocate_miles_2d_sample(driver);
}

bool Win32Media::register_miles_3d_sample(std::uint32_t driver, std::uint32_t allocation) {
    return impl_->register_miles_3d_sample(driver, allocation);
}

bool Win32Media::release_miles_sample(std::uint32_t driver, std::uint32_t handle, Win32MilesSampleKind kind) {
    return impl_->release_miles_sample(driver, handle, kind);
}

bool Win32Media::init_miles_2d_sample(std::uint32_t driver, std::uint32_t handle) {
    return impl_->init_miles_2d_sample(driver, handle);
}

std::optional<Win32MilesSampleState> Win32Media::miles_sample_state(
    std::uint32_t driver, std::uint32_t handle, Win32MilesSampleKind kind) const {
    return impl_->miles_sample_state(driver, handle, kind);
}

std::array<std::uint32_t, win32_miles_sample_capacity> Win32Media::miles_3d_sample_allocations(
    std::uint32_t driver) const {
    return impl_->miles_3d_sample_allocations(driver);
}

bool Win32Media::miles_pcm_stream_slot_available(std::uint32_t driver) const {
    return impl_->miles_pcm_stream_slot_available(driver);
}

bool Win32Media::open_miles_pcm_stream(std::uint32_t driver, std::uint32_t stream, std::span<const std::byte> wave) {
    return impl_->open_miles_pcm_stream(driver, stream, wave);
}

bool Win32Media::close_miles_pcm_stream(std::uint32_t driver, std::uint32_t stream) {
    return impl_->close_miles_pcm_stream(driver, stream);
}

std::optional<Win32MilesPcmWave> Win32Media::miles_pcm_stream_info(std::uint32_t driver, std::uint32_t stream) const {
    return impl_->miles_pcm_stream_info(driver, stream);
}

std::optional<Win32ThunkDescription> Win32Media::describe(std::uint32_t address) noexcept {
    if (const auto hook = miles_default_memory_hook(address); !hook.empty()) {
        return Win32ThunkDescription{"mss32.dll", hook};
    }
    const auto decoded = decode_token(address);
    if (!decoded) {
        return std::nullopt;
    }
    const auto slot = decoded->index;
    switch (decoded->type) {
    case Interface::exports:
        return Win32ThunkDescription{import_table[slot].module, import_table[slot].symbol};
    case Interface::sound: {
        constexpr std::array<std::string_view, sound_args.size()> names{
            "QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps", "DuplicateSoundBuffer",
            "SetCooperativeLevel", "Compact", "GetSpeakerConfig", "SetSpeakerConfig", "Initialize",
            "VerifyCertification",
        };
        return Win32ThunkDescription{"dsound.dll", names[slot], slot == 11 ? "IDirectSound8" : "IDirectSound"};
    }
    case Interface::buffer: {
        constexpr std::array<std::string_view, buffer_args.size()> names{
            "QueryInterface", "AddRef", "Release", "GetCaps", "GetCurrentPosition", "GetFormat",
            "GetVolume", "GetPan", "GetFrequency", "GetStatus", "Initialize", "Lock", "Play",
            "SetCurrentPosition", "SetFormat", "SetVolume", "SetPan", "SetFrequency", "Stop", "Unlock",
            "Restore", "SetFX", "AcquireResources", "GetObjectInPath",
        };
        return Win32ThunkDescription{"dsound.dll", names[slot],
                                     slot >= 21 ? "IDirectSoundBuffer8" : "IDirectSoundBuffer"};
    }
    case Interface::input: {
        constexpr std::array<std::string_view, input_args.size()> names{
            "QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus",
            "RunControlPanel", "Initialize", "FindDevice", "EnumDevicesBySemantics", "ConfigureDevices",
        };
        return Win32ThunkDescription{"dinput8.dll", names[slot], "IDirectInput8A"};
    }
    case Interface::device: {
        constexpr std::array<std::string_view, device_args.size()> names{
            "QueryInterface", "AddRef", "Release", "GetCapabilities", "EnumObjects", "GetProperty",
            "SetProperty", "Acquire", "Unacquire", "GetDeviceState", "GetDeviceData", "SetDataFormat",
            "SetEventNotification", "SetCooperativeLevel", "GetObjectInfo", "GetDeviceInfo", "RunControlPanel",
            "Initialize", "CreateEffect", "EnumEffects", "GetEffectInfo", "GetForceFeedbackState",
            "SendForceFeedbackCommand", "EnumCreatedEffectObjects", "Escape", "Poll", "SendDeviceData",
            "EnumEffectsInFile", "WriteEffectToFile", "BuildActionMap", "SetActionMap", "GetImageInfo",
        };
        return Win32ThunkDescription{"dinput8.dll", names[slot], "IDirectInputDevice8A"};
    }
    }
    return std::nullopt;
}

std::string_view Win32Media::thunk_name(std::uint32_t address) noexcept {
    if (const auto decoded = describe(address)) {
        if (const auto* name = std::get_if<std::string_view>(&decoded->symbol)) {
            return *name;
        }
    }
    return {};
}

bool Win32Media::invoke(X86ThreadState& thread, const X86Memory& memory, bool* unimplemented, Win32Trace* trace) {
    if (unimplemented) {
        *unimplemented = false;
    }
    if (!miles_default_memory_hook(thread.eip).empty()) {
        throw X86MemoryFault("Unsupported Miles default memory callback", {X86MemoryAccess::execute, thread.eip, 1});
    }
    const auto decoded = decode_token(thread.eip);
    if (!decoded) {
        return false;
    }
    const auto [type, slot, arity] = *decoded;
    const bool redist_directory = type == Interface::exports && slot == miles_set_redist_directory;
    const bool wave_export = type == Interface::exports && slot >= wave_count && slot <= wave_restart;

    x86_abi::stdcall(thread, memory, arity, [&](Args args) -> std::uint32_t {
        const auto live = [&]() -> std::uint32_t {
            try {
                return impl_->call(type, slot, args, memory);
            } catch (const MediaError& error) {
                if (redist_directory) { return 0; }
                return static_cast<std::uint32_t>(error.result);
            } catch (const X86MemoryFault& fault) {
                trace_guest_memory_fault(thread, fault);
                if (redist_directory) { return 0; }
                if (wave_export) { return MMSYSERR_INVALPARAM; }
                if (type == Interface::exports && slot >= time_get && slot <= time_caps) { return TIMERR_STRUCT; }
                return static_cast<std::uint32_t>(E_POINTER);
            } catch (const std::bad_alloc&) {
                if (redist_directory) { return 0; }
                if (wave_export) { return MMSYSERR_NOMEM; }
                return static_cast<std::uint32_t>(E_OUTOFMEMORY);
            }
        };
        constexpr auto read_device_state = 9u;
        constexpr auto read_device_data = 10u;
        constexpr auto poll_device = 25u;
        const auto input = trace && type == Interface::device &&
            (slot == read_device_state || slot == read_device_data || slot == poll_device)
            ? impl_->trace_input_format(args[0]) : TraceInputFormat{};
        std::uint32_t result{};
        if (trace && type == Interface::device && slot == read_device_state) {
            constexpr auto name = "dinput8.dll!IDirectInputDevice8A::GetDeviceState";
            result = x86_abi::observe(*trace, name, args, thread, memory, live,
                [&](std::uint32_t eax) -> std::optional<x86_abi::TraceOutput> {
                    if (eax != DI_OK) {
                        return std::nullopt;
                    }
                    if (!input.state_bytes || args[1] != input.state_bytes) {
                        throw std::runtime_error("Unexpected DirectInput state output size in trace");
                    }
                    return x86_abi::TraceOutput{args[2], args[1]};
                });
        } else if (trace && input.gamepad_slots && slot == poll_device) {
            result = x86_abi::observe(*trace, "dinput8.dll!IDirectInputDevice8A::Poll", args, thread, memory, live,
                                      [](std::uint32_t) -> std::optional<x86_abi::TraceOutput> { return {}; });
            // A sampled poll reserves one sequence even when the state did not change or the pad disconnected.
            if (trace->playback() && (result == DI_OK || result == static_cast<std::uint32_t>(DIERR_INPUTLOST) ||
                                     result == static_cast<std::uint32_t>(E_OUTOFMEMORY))) {
                impl_->reserve_gamepad_sequence();
            }
        } else if (trace && type == Interface::device && slot == read_device_data) {
            constexpr auto name = "dinput8.dll!IDirectInputDevice8A::GetDeviceData";
            const auto playback = trace->playback();
            const auto capture = [&] {
                const auto eax = live();
                return capture_buffered_input(eax, thread.last_error, args, memory);
            };
            const auto recorded = trace->observe(name, args, [&] {
                if (playback) {
                    throw std::logic_error("Replay requested live buffered input");
                }
                return capture();
            });
            if (playback) {
                // Version 1 traces made before buffering recorded the unsupported call with no writes.
                if (recorded.eax == static_cast<std::uint32_t>(E_NOTIMPL)) {
                    if (!recorded.writes.empty()) {
                        throw std::runtime_error("Legacy buffered input replay unexpectedly contains writes");
                    }
                } else if (input.gamepad_slots) {
                    // Physical inputs are already captured in the recorded output buffers.
                    restore_gamepad_events(recorded, args, input.gamepad_slots, memory);
                } else {
                    // Consume the queue reconstructed by dispatching the recorded messages.
                    const auto actual = capture();
                    const auto same_write = [](const TraceWrite& lhs, const TraceWrite& rhs) {
                        return lhs.address == rhs.address && lhs.bytes == rhs.bytes;
                    };
                    if (actual.eax != recorded.eax || !std::ranges::equal(actual.writes, recorded.writes, same_write)) {
                        throw std::runtime_error("Buffered DirectInput result differs from the replay trace");
                    }
                }
            }
            thread.last_error = recorded.last_error;
            result = recorded.eax;
        } else {
            result = live();
        }
        if (result == static_cast<std::uint32_t>(E_NOTIMPL)) {
            if (unimplemented) {
                *unimplemented = true;
            }
            trace_unimplemented_thunk(thread);
        }
        return result;
    });
    return true;
}

void Win32Media::service(const X86Memory& memory) { impl_->service(memory); }

void Win32Media::on_message(const X86WindowMessage& message) { impl_->message(message); }

void Win32Media::render_headless(std::span<std::int16_t> samples) { impl_->render_headless(samples); }

void Win32Media::render_headless_packet(std::span<std::int16_t> samples, std::uint32_t padding, bool accepted,
                                        std::uint64_t generation) {
    impl_->render_headless_packet(samples, padding, accepted, generation);
}

void Win32Media::observe_headless_padding(std::uint32_t padding, std::uint64_t generation) {
    impl_->observe_headless_padding(padding, generation);
}

} // namespace pirates
