#include "pcm_ring.hpp"
#include "wasapi_output.hpp"
#include "win32_media.hpp"
#include "win32_replay.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <dinput.h>
#include <dsound.h>
#include <xinput.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <exception>
#include <future>
#include <initializer_list>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace pirates;
using namespace std::chrono_literals;

void check(bool condition, const char* message) {
    if (!condition) { throw std::runtime_error(message); }
}

class Fixture {
public:
    static constexpr std::uint32_t memory_base = 0x100000;
    static constexpr std::uint32_t memory_size = 0x3000;
    static constexpr std::uint32_t arena_base = 0x200000;
    static constexpr std::uint32_t arena_size = 0x30000;
    static constexpr std::uint32_t data = memory_base + 0x200;
    static constexpr std::uint32_t stack = memory_base + 0x20;
    static constexpr std::uint32_t separate_header = 0x300000;

    explicit Fixture(bool headless = true, Win32ThunkOptions options = {},
                     std::function<std::optional<Win32GamepadState>()> poll_gamepad = {},
                     Win32Media::PollXInputSlot poll_xinput_slot = {})
        : media(std::make_shared<Win32Media>(Win32MediaConfig{arena_base, arena_size, headless, std::move(poll_gamepad)},
                                             std::move(poll_xinput_slot))),
          runtime(std::filesystem::temp_directory_path(), {}, media, std::move(options)) {}

    std::shared_ptr<Win32Media> media;
    Win32Thunks runtime;

    void service() { media->service(memory_); }
    void set_separate_header_writable(bool writable) { regions_.back().writable = writable; }

    void put(std::uint32_t address, std::uint32_t value) {
        std::memcpy(memory_.write(address, 4).data(), &value, 4);
    }

    template<class T = std::uint32_t>
    T get(std::uint32_t address) const {
        T value{};
        std::memcpy(&value, memory_.read(address, sizeof(value)).data(), sizeof(value));
        return value;
    }

    auto byte(std::uint32_t address) const { return std::to_integer<unsigned>(memory_.read(address, 1).front()); }
    auto string(std::uint32_t address) const { return memory_.string(address); }

    template<class T>
    void copy(std::uint32_t address, std::span<const T> values) {
        const auto bytes = std::as_bytes(values);
        std::ranges::copy(bytes, memory_.write(address, bytes.size()).begin());
    }

    auto call(std::string_view name, std::initializer_list<std::uint32_t> args, bool preserve_last_error = false) {
        const auto imports = Win32Thunks::imports();
        const auto entry = std::ranges::find_if(imports, [&](const auto& candidate) {
            return candidate.symbol == Pe32ImportSymbol{name};
        });
        check(entry != imports.end(), "Missing import in the runtime IAT table");
        return invoke(entry->guest_address, args, preserve_last_error);
    }

    auto method(std::uint32_t object, std::uint32_t slot, std::initializer_list<std::uint32_t> args) {
        std::vector<std::uint32_t> values{object};
        values.insert(values.end(), args.begin(), args.end());
        return invoke(get(get(object) + slot * 4), values);
    }

    Win32InputEnumeration plan_input_enumeration(std::uint32_t input, std::uint32_t selector, std::uint32_t flags) {
        constexpr std::uint32_t callback = 0x402000, reference = 0x12345678;
        const std::array words{0x401000u, input, selector, callback, reference, flags};
        copy(stack, std::span<const std::uint32_t>(words));
        const auto entry = get(get(input) + 4 * 4);
        check(Win32Media::is_input_enumeration(entry), "EnumDevices slot did not publish the expected thunk");
        const auto plan = media->plan_input_enumeration(X86ThreadState{0, stack, entry, 0}, memory_);
        check(plan.callback == callback && plan.reference == reference, "Enumeration lost the guest callback arguments");
        return plan;
    }

private:
    std::uint32_t invoke(std::uint32_t entry, std::span<const std::uint32_t> args, bool preserve_last_error = false) {
        constexpr std::uint32_t return_to = 0x401000;
        put(stack, return_to);
        auto next = stack + 4;
        for (const auto value : args) {
            put(next, value);
            next += 4;
        }
        constexpr std::uint32_t last_error = 0x4321;
        X86ThreadState state{0, stack, entry, last_error};
        check(runtime.invoke(state, memory_), "Runtime rejected a shim address");
        check(state.eip == return_to && state.esp == next, "Incorrect multimedia stdcall return or stack cleanup");
        check(!preserve_last_error || state.last_error == last_error, "Multimedia thunk altered guest last error");
        return state.eax;
    }

    std::array<std::byte, memory_size> heap_{};
    std::vector<std::byte> arena_ = std::vector<std::byte>(arena_size);
    std::array<std::byte, 32> separate_header_bytes_{};
    std::array<X86MemoryRegion, 3> regions_{{
        {memory_base, heap_}, {arena_base, arena_}, {separate_header, separate_header_bytes_},
    }};
    const X86Memory memory_{regions_};
};

constexpr auto out = Fixture::data;
constexpr auto desc = Fixture::data + 0x40;
constexpr auto format = Fixture::data + 0x80;
constexpr auto lock_out = Fixture::data + 0x100;

void miles_redist_directory() {
    Fixture guest;
    constexpr std::string_view symbol = "_AIL_set_redist_directory@4";
    constexpr auto input = Fixture::data;
    const auto set = [&](std::string_view path) {
        const std::string terminated(path);
        guest.copy(input, std::span(terminated.c_str(), terminated.size() + 1));
        return guest.call(symbol, {input}, true);
    };
    const auto directory = set(".\\sound-data");
    check(directory >= Fixture::arena_base && directory < Fixture::arena_base + Fixture::arena_size &&
              guest.string(directory) == ".\\sound-data/" && guest.string(input) == ".\\sound-data",
          "Miles did not copy the guest path and append the native separator");
    check(set("already/") == directory && guest.string(directory) == "already/" &&
              set("already\\") == directory && guest.string(directory) == "already\\" &&
              set("C:") == directory && guest.string(directory) == "C:",
          "Miles changed paths with a trailing separator or drive marker");
    check(guest.call(symbol, {directory}, true) == directory && guest.string(directory) == "C:",
          "Miles did not allow reuse of the returned string as input");
    const std::string longest(MAX_PATH - 2, 'a');
    check(set(longest) == directory && guest.string(directory) == longest + "/",
          "Miles could not store the longest supported terminated path");
    check(set(longest + "a") == 0 && guest.string(directory) == longest + "/" &&
              guest.call(symbol, {0x500000}, true) == 0 && guest.string(directory) == longest + "/",
          "Miles changed the stored path after rejecting malformed guest input");
    check(set("") == directory && guest.string(directory).empty() &&
              guest.call(symbol, {0}, true) == directory && guest.string(directory).empty(),
          "Miles did not clear and reuse its buffer");
}

void miles_memory_hooks() {
    Fixture guest;
    Fixture other;
    constexpr std::string_view set_malloc = "_AIL_mem_use_malloc@4";
    constexpr std::string_view set_free = "_AIL_mem_use_free@4";
    constexpr auto first = Fixture::data;
    constexpr std::uint32_t second = 0x76543210; // The native setter stores even unmapped pointers.
    const auto default_malloc = guest.call(set_malloc, {0}, true);
    const auto default_free = guest.call(set_free, {0}, true);
    check(default_malloc && default_free && default_malloc != default_free,
          "Miles did not expose distinct default memory hook identities");
    check(guest.call(set_malloc, {first}, true) == default_malloc &&
              guest.call(set_free, {second}, true) == default_free &&
              guest.call(set_malloc, {second}, true) == first &&
              guest.call(set_free, {first}, true) == second,
          "Miles did not return the previous opaque memory hook on replacement");
    check(other.call(set_malloc, {0}, true) == default_malloc && other.call(set_free, {0}, true) == default_free,
          "Miles hook replacement affected another guest instance");
    check(guest.call(set_malloc, {0}, true) == second && guest.call(set_free, {0}, true) == first &&
              guest.call(set_malloc, {0}, true) == default_malloc && guest.call(set_free, {0}, true) == default_free,
          "Miles did not restore stable default memory hooks on reset");

    const X86Memory unmapped(std::span<const X86MemoryRegion>{});
    const auto verify_default = [&](std::uint32_t address, std::string_view name) {
        const auto description = guest.runtime.describe(address);
        check(description && description->module == "mss32.dll" && description->symbol == Pe32ImportSymbol{name},
              "Miles default hook lacks an attributable runtime symbol");
        X86ThreadState state{0x13579BDF, Fixture::stack, address, 0x1234};
        try {
            static_cast<void>(guest.runtime.invoke(state, unmapped));
            check(false, "Miles unexpectedly executed an unsupported default hook");
        } catch (const X86MemoryFault& fault) {
            const auto& access = fault.access();
            check(access && access->operation == X86MemoryAccess::execute && access->address == address && access->size == 1,
                  "Miles default hook reported the wrong execute fault");
        }
        check(state.eip == address && state.esp == Fixture::stack && state.eax == 0x13579BDF &&
                  state.last_error == 0x1234,
              "Miles default hook rejection changed guest state");
    };
    verify_default(default_malloc, "AIL_default_malloc");
    verify_default(default_free, "AIL_default_free");
}

void miles_digital_driver() {
    Fixture guest;
    Fixture other;
    constexpr auto handle = Fixture::data;
    constexpr PcmFormat requested_format{22050, 2, 16};
    constexpr std::uint32_t ring_bytes = 32768;
    guest.media->open_miles_digital_driver(handle, requested_format, ring_bytes);
    const auto configured = guest.media->miles_digital_driver_format(handle);
    check(configured && configured->rate == requested_format.rate && configured->channels == requested_format.channels &&
              configured->bits == requested_format.bits && configured->frame_bytes() == 4,
          "Miles digital driver did not retain the requested PCM format");
    check(!other.media->miles_digital_driver_format(handle) && !other.media->close_miles_digital_driver(handle),
          "Another media instance unexpectedly owned the digital driver");

    try {
        guest.media->open_miles_digital_driver(handle, {44100, 1, 8}, 1024);
        check(false, "Miles accepted reuse of a live driver identity");
    } catch (const std::invalid_argument&) {
        const auto retained = guest.media->miles_digital_driver_format(handle);
        check(retained && retained->rate == 22050 && retained->channels == 2 && retained->bits == 16,
              "Failed Miles driver open changed the live format");
    }
    try {
        guest.media->open_miles_digital_driver(handle + 4, requested_format, ring_bytes - 1);
        check(false, "Miles accepted a partial PCM frame");
    } catch (const std::invalid_argument&) {
        check(!guest.media->miles_digital_driver_format(handle + 4), "Invalid PCM geometry registered a driver");
    }

    std::array<std::int16_t, 32> output;
    output.fill(1234);
    guest.media->render_headless(output);
    check(std::ranges::all_of(output, [](auto value) { return value == 0; }),
          "Miles driver submitted audio without a guest voice");
    check(guest.media->close_miles_digital_driver(handle) && !guest.media->miles_digital_driver_format(handle) &&
              !guest.media->close_miles_digital_driver(handle),
          "Miles digital driver was not retired exactly once");
    guest.media->open_miles_digital_driver(handle, requested_format, ring_bytes);
    const auto reopened = guest.media->miles_digital_driver_format(handle);
    check(reopened && reopened->rate == 22050 && guest.media->close_miles_digital_driver(handle),
          "Miles could not reuse an address after its guest allocation was retired");
    std::puts("PASS: Miles guest driver PCM format, silent open, independent ownership and checked retirement");
}

void miles_shared_sample_pool() {
    Fixture guest;
    auto& media = *guest.media;
    constexpr auto driver = Fixture::data;
    constexpr auto provider = Fixture::data + 0x100;
    constexpr auto output_pool = Fixture::arena_base + 0x4000;
    constexpr auto first_positional = Fixture::arena_base + 0x10000;
    constexpr auto ordinary = Win32MilesSampleKind::ordinary;
    constexpr auto positional = Win32MilesSampleKind::positional;
    media.open_miles_digital_driver(driver, {22050, 2, 16}, 32768, output_pool);
    media.set_miles_fast_2d_provider(driver, provider);

    std::array<std::uint32_t, win32_miles_sample_capacity> handles{};
    for (std::uint32_t index = 0; index < handles.size(); ++index) {
        const auto handle = media.allocate_miles_2d_sample(driver);
        check(handle == output_pool + index * 680, "Miles did not allocate the native 2D output slot");
        handles[index] = handle;
    }
    check(!media.allocate_miles_2d_sample(driver) && !media.register_miles_3d_sample(driver, first_positional),
          "Miles 2D and 3D allocation exceeded the shared sample capacity");
    const auto initialized = media.miles_sample_state(driver, handles.front(), ordinary);
    check(initialized && initialized->status == 2 && initialized->playback_rate == 11025u &&
              media.init_miles_2d_sample(driver, handles.front()),
          "Miles did not initialize ordinary samples in the native unloaded state");

    constexpr std::size_t reused_slot = 27;
    check(media.release_miles_sample(driver, handles[reused_slot], ordinary) &&
              media.register_miles_3d_sample(driver, first_positional),
          "Miles did not share an available ordinary slot with the 3D provider");
    const auto state = media.miles_sample_state(driver, first_positional, positional);
    check(state && state->status == 2 && !state->playback_rate && !media.allocate_miles_2d_sample(driver) &&
              !media.init_miles_2d_sample(driver, first_positional) &&
              !media.release_miles_sample(driver, first_positional, ordinary) &&
              media.miles_3d_sample_allocations(driver)[reused_slot] == first_positional,
          "Miles accepted a 3D handle as an ordinary sample or lost its slot ownership");
    try {
        static_cast<void>(media.register_miles_3d_sample(driver, first_positional + 4));
        check(false, "Miles published an overlapping 3D allocation");
    } catch (const std::invalid_argument&) {
        check(media.miles_3d_sample_allocations(driver)[reused_slot] == first_positional,
              "Rejected Miles allocation disturbed the live sample");
    }
    check(media.release_miles_sample(driver, first_positional, positional) &&
              !media.release_miles_sample(driver, first_positional, positional) &&
              media.allocate_miles_2d_sample(driver) == handles[reused_slot],
          "Miles did not release the 3D wrapper exactly once or recycle the underlying 2D slot");

    for (const auto handle : handles) {
        check(media.release_miles_sample(driver, handle, ordinary), "Miles could not release its remaining 2D slots");
    }
    for (std::uint32_t index = 0; index < handles.size(); ++index) {
        handles[index] = first_positional + index * 40;
        check(media.register_miles_3d_sample(driver, handles[index]), "Miles 3D allocation failed before capacity");
    }
    check(media.miles_3d_sample_allocations(driver) == handles && !media.allocate_miles_2d_sample(driver) &&
              !media.register_miles_3d_sample(driver, first_positional + 64 * 40),
          "Miles 3D capacity or slot-order cleanup snapshot differs from the guest pool");
    std::array<std::int16_t, 16> silence;
    silence.fill(1234);
    media.render_headless(silence);
    check(std::ranges::all_of(silence, [](auto sample) { return sample == 0; }),
          "Allocating an unloaded Miles sample queued PCM");
    for (const auto handle : handles) {
        check(media.release_miles_sample(driver, handle, positional), "Miles could not retire a live 3D handle");
    }
    check(media.close_miles_digital_driver(driver) && !media.miles_sample_state(driver, handles.front(), positional),
          "A Miles 3D handle survived its owning digital driver");
    std::puts("PASS: Miles shared 64-voice pool, 680-byte 2D slots, 40-byte 3D ownership and unloaded status");
}

void miles_pcm_wave_streams() {
    constexpr std::array<std::uint8_t, 52> canonical{
        'R', 'I', 'F', 'F', 44, 0, 0, 0, 'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0, 0x22, 0x56, 0, 0, 0x44, 0xAC, 0, 0, 2, 0, 16, 0,
        'd', 'a', 't', 'a', 8, 0, 0, 0, 0x10, 0, 0xF0, 0xFF, 0x20, 0, 0xE0, 0xFF,
    };
    constexpr std::array<std::uint8_t, 10> ancillary{'J', 'U', 'N', 'K', 1, 0, 0, 0, 0x55, 0};
    const auto base = std::as_bytes(std::span(canonical));
    auto padded = std::vector<std::byte>(base.begin(), base.end());
    const auto junk = std::as_bytes(std::span(ancillary));
    padded.insert(padded.begin() + 36, junk.begin(), junk.end());
    const auto write_dword = [](std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    const auto align_riff_extent = [&](std::vector<std::byte>& bytes) {
        write_dword(bytes, 4, static_cast<std::uint32_t>(bytes.size() - 8));
    };
    align_riff_extent(padded);

    const auto inspected = inspect_miles_pcm_wave(padded);
    check(inspected && inspected->format.rate == 22050 && inspected->format.channels == 1 &&
              inspected->format.bits == 16 && inspected->data_offset == 54 && inspected->data_bytes == 8 &&
              std::ranges::equal(std::span<const std::byte>(padded).subspan(inspected->data_offset, inspected->data_bytes),
                                 base.subspan(44)),
          "Miles RIFF parsing lost the native PCM format or payload after a padded chunk");

    Fixture guest;
    auto& media = *guest.media;
    constexpr auto driver = Fixture::data;
    constexpr auto stream_a = Fixture::data + 0x200;
    constexpr auto stream_b = Fixture::data + 0x400;
    constexpr auto output_pool = Fixture::arena_base + 0x4000;
    check(!media.open_miles_pcm_stream(driver, stream_a, padded), "Miles opened a stream without a live driver");
    media.open_miles_digital_driver(driver, {22050, 2, 16}, 32768, output_pool);
    media.set_miles_fast_2d_provider(driver, Fixture::data + 0x100);

    const auto reject_wave = [&](std::span<const std::byte> bytes) {
        check(!inspect_miles_pcm_wave(bytes) && !media.open_miles_pcm_stream(driver, stream_a, bytes) &&
                  !media.miles_pcm_stream_info(driver, stream_a),
              "Miles accepted invalid RIFF framing or left a stream registered");
    };
    reject_wave(base.first(11));
    reject_wave(base.first(base.size() - 1));
    for (const auto& [offset, value] : {std::pair{4u, 0xFFFFFFFFu}, std::pair{16u, 18u},
                                       std::pair{20u, 0x00010003u}, std::pair{28u, 1u},
                                       std::pair{32u, 0x00100004u}, std::pair{40u, 7u},
                                       std::pair{40u, 0xFFFFFFFFu}}) {
        auto corrupt = std::vector<std::byte>(base.begin(), base.end());
        write_dword(corrupt, offset, value);
        reject_wave(corrupt);
    }
    auto corrupt = padded;
    corrupt.erase(corrupt.begin() + 45); // Drop the odd ancillary chunk's pad byte.
    align_riff_extent(corrupt);
    reject_wave(corrupt);
    corrupt.assign(base.begin(), base.end());
    std::rotate(corrupt.begin() + 12, corrupt.begin() + 36, corrupt.end());
    reject_wave(corrupt); // Data before the PCM format.
    corrupt.assign(base.begin(), base.end());
    corrupt.insert(corrupt.end(), base.begin() + 36, base.end());
    align_riff_extent(corrupt);
    reject_wave(corrupt); // Duplicate data chunk.

    check(media.open_miles_pcm_stream(driver, stream_a, padded) &&
              media.open_miles_pcm_stream(driver, stream_b, base) &&
              !media.open_miles_pcm_stream(driver, stream_a, base),
          "Miles PCM stream registration or duplicate rejection failed");
    padded.clear(); // The live stream owns its format and PCM independently of the source bytes.
    const auto live = media.miles_pcm_stream_info(driver, stream_a);
    check(live && live->format.rate == 22050 && live->data_offset == 54 && live->data_bytes == 8 &&
              !media.miles_pcm_stream_info(driver + 4, stream_a) &&
              !media.release_miles_sample(driver, output_pool, Win32MilesSampleKind::ordinary),
          "Miles changed a live stream's configuration or exposed its reserved ordinary slot");

    for (std::uint32_t index = 2; index < win32_miles_sample_capacity; ++index) {
        check(media.allocate_miles_2d_sample(driver) == output_pool + index * 680,
              "Miles streams did not reserve the two lowest ordinary voice slots");
    }
    check(!media.miles_pcm_stream_slot_available(driver) && !media.allocate_miles_2d_sample(driver) &&
              !media.open_miles_pcm_stream(driver, stream_b + 4, base) &&
              !media.register_miles_3d_sample(driver, Fixture::arena_base + 0x10000),
          "Miles streams did not participate in the shared 64-voice limit");

    std::array<std::int16_t, 16> rendered;
    rendered.fill(1234);
    media.render_headless(rendered);
    check(std::ranges::all_of(rendered, [](auto sample) { return sample == 0; }), "Opening Miles streams submitted PCM");
    check(!media.close_miles_pcm_stream(driver + 4, stream_b) && media.close_miles_pcm_stream(driver, stream_b) &&
              !media.close_miles_pcm_stream(driver, stream_b) && media.miles_pcm_stream_info(driver, stream_a) &&
              media.miles_pcm_stream_slot_available(driver) && media.allocate_miles_2d_sample(driver) == output_pool + 680,
          "Miles stream close did not restore exactly its owned slot");
    check(media.release_miles_sample(driver, output_pool + 680, Win32MilesSampleKind::ordinary) &&
              media.open_miles_pcm_stream(driver, stream_b, base) && media.close_miles_digital_driver(driver) &&
              !media.miles_pcm_stream_info(driver, stream_a) && !media.miles_pcm_stream_info(driver, stream_b),
          "Miles could not reopen a retired stream or clean its streams up with their owning driver");
    std::puts("PASS: Miles bounded PCM RIFF decoding, silent streams, shared voice capacity and reopen");
}

void miles_fast_2d_listeners() {
    Fixture guest;
    auto& media = *guest.media;
    constexpr auto driver = Fixture::data;
    constexpr auto provider = Fixture::data + 0x100;
    constexpr auto listener_a = Fixture::data + 0x400;
    constexpr auto listener_b = Fixture::data + 0x480;
    constexpr auto listener_c = Fixture::data + 0x500;
    constexpr auto output_pool = Fixture::arena_base + 0x4000;
    media.open_miles_digital_driver(driver, {22050, 2, 16}, 32768, output_pool);
    check(!media.register_miles_listener(driver, listener_a), "Miles opened a listener before attaching its provider");
    media.set_miles_fast_2d_provider(driver, provider);
    check(media.register_miles_listener(driver, listener_a) && media.register_miles_listener(driver, listener_b) &&
              !media.register_miles_listener(driver, listener_a + 4) && !media.register_miles_listener(driver, provider) &&
              !media.register_miles_listener(driver, output_pool) &&
              media.miles_listener_allocations(driver) == std::vector{listener_a, listener_b},
          "Miles listener allocations lost identity or allowed aliasing with owned memory");
    check(media.allocate_miles_2d_sample(driver) == output_pool,
          "Miles listener ownership reserved an ordinary voice slot");
    check(!media.release_miles_listener(driver + 4, listener_a) && media.release_miles_listener(driver, listener_a) &&
              !media.release_miles_listener(driver, listener_a) &&
              media.miles_listener_allocations(driver) == std::vector{listener_b} &&
              media.release_miles_listener(driver, listener_b) && media.register_miles_listener(driver, listener_c),
          "Miles listener close retired the wrong wrapper or failed to reopen after release");
    media.set_miles_fast_2d_provider(driver, 0);
    check(media.miles_listener_allocations(driver).empty() && !media.register_miles_listener(driver, listener_a),
          "Retired Miles provider state remained addressable");
    media.set_miles_fast_2d_provider(driver, provider);
    check(media.register_miles_listener(driver, listener_a) && media.close_miles_digital_driver(driver) &&
              media.miles_listener_allocations(driver).empty(),
          "Miles driver retirement retained a listener or an old provider scope");
    std::puts("PASS: Miles listener identity, provider ownership and ordinary-slot independence");
}

std::uint32_t make_sound(Fixture& guest, std::uint32_t bytes) {
    check(guest.call("DirectSoundCreate8", {0, out, 0}) == DS_OK, "DirectSoundCreate8 failed");
    const auto sound = guest.get(out);
    check(guest.method(sound, 6, {0, DSSCL_NORMAL}) == DS_OK, "SetCooperativeLevel failed");
    constexpr auto caps = Fixture::data + 0x260;
    guest.put(caps, 96);
    check(guest.method(sound, 4, {caps}) == DS_OK && guest.get(caps + 8) == 8000 &&
          guest.get(caps + 12) == 192000, "DirectSound capability marshaling failed");

    guest.put(format, 0x00020001); // PCM, stereo
    guest.put(format + 4, 48000);
    guest.put(format + 8, 192000);
    guest.put(format + 12, 0x00100004); // 16 bits, four bytes per frame
    guest.put(format + 16, 0);
    guest.put(desc, 36);
    guest.put(desc + 4, DSBCAPS_GETCURRENTPOSITION2);
    guest.put(desc + 8, bytes);
    guest.put(desc + 16, format);
    check(guest.method(sound, 3, {desc, out, 0}) == DS_OK, "CreateSoundBuffer failed");
    check(guest.method(sound, 2, {}) == 0, "Release of DirectSound did not reach zero");
    return guest.get(out);
}

void sound_wrap(Fixture& guest) {
    const auto buffer = make_sound(guest, 12);
    const auto first_ptr = lock_out;
    const auto first_size = lock_out + 4;
    const auto second_ptr = lock_out + 8;
    const auto second_size = lock_out + 12;
    check(guest.method(buffer, 11, {8, 8, first_ptr, first_size, second_ptr, second_size, 0}) == DS_OK,
          "Wrapped lock failed");
    const auto first = guest.get(first_ptr);
    const auto second = guest.get(second_ptr);
    check(first == second + 8 && guest.get(first_size) == 4 && guest.get(second_size) == 4,
          "Lock did not return two 32-bit guest spans");
    check(guest.method(buffer, 11, {0, 4, first_ptr, first_size, 0, 0, 0}) ==
          static_cast<std::uint32_t>(DSERR_INVALIDCALL), "A second lock succeeded");
    constexpr std::array<std::int16_t, 2> a{3000, -3000};
    constexpr std::array<std::int16_t, 2> b{1000, -1000};
    guest.copy(first, std::span<const std::int16_t>(a));
    guest.copy(second, std::span<const std::int16_t>(b));
    check(guest.method(buffer, 19, {first, 4, second + 1, 4}) == static_cast<std::uint32_t>(DSERR_INVALIDPARAM),
          "Unlock accepted a pointer other than the one returned by Lock");
    check(guest.method(buffer, 19, {first, 4, second, 4}) == DS_OK, "Unlock failed");
    check(guest.method(buffer, 13, {8}) == DS_OK &&
          guest.method(buffer, 12, {0, 0, DSBPLAY_LOOPING}) == DS_OK, "Looping playback did not start");
    std::array<std::int16_t, 4> first_pull{};
    guest.media->render_headless(first_pull);
    check(first_pull == std::array<std::int16_t, 4>{3000, -3000, 1000, -1000}, "PCM wraparound samples mismatch");
    check(guest.method(buffer, 4, {out, out + 4}) == DS_OK && guest.get(out) == 4 && guest.get(out + 4) == 4,
          "Playback position did not wrap in bytes");
    std::array<std::int16_t, 4> second_pull{};
    guest.media->render_headless(second_pull);
    check(second_pull == std::array<std::int16_t, 4>{0, 0, 3000, -3000}, "Looping PCM order mismatch");
    check(guest.method(buffer, 18, {}) == DS_OK, "Stop failed");
    guest.media->render_headless(second_pull);
    check(std::ranges::all_of(second_pull, [](auto sample) { return sample == 0; }), "Stopped buffer rendered samples");
    check(guest.method(buffer, 2, {}) == 0, "Release of sound buffer did not reach zero");

    PcmRing ring(PcmFormat{}, 16);
    ring.play(false);
    std::array<float, 4> mixed{};
    ring.mix(mixed, 0);
    check(ring.play_cursor() == 0 && ring.write_cursor() == 8, "Submitted PCM incorrectly advanced the play cursor");
    ring.retire(1);
    check(ring.play_cursor() == 4 && ring.write_cursor() == 8, "Retired frame was not reflected in playback position");
}


void wave_playback(Fixture& guest) {
    constexpr auto header1 = Fixture::data + 0x120;
    constexpr auto header2 = Fixture::data + 0x140;
    constexpr auto audio1 = Fixture::data + 0x1a0;
    constexpr auto audio2 = Fixture::data + 0x1b0;
    guest.put(format, 0x00020001);
    guest.put(format + 4, 48000);
    guest.put(format + 8, 192000);
    guest.put(format + 12, 0x00100004);
    guest.put(format + 16, 0);
    check(guest.call("waveOutGetNumDevs", {}) == 1 &&
          guest.call("waveOutOpen", {0, WAVE_MAPPER, format, 0, 0, WAVE_FORMAT_QUERY}) == MMSYSERR_NOERROR &&
          guest.call("waveOutOpen", {out, WAVE_MAPPER, format, 0, 0, CALLBACK_NULL}) == MMSYSERR_NOERROR,
          "WinMM waveOutOpen failed");
    const auto wave = guest.get(out);
    check(guest.call("waveOutPause", {0}) == MMSYSERR_INVALHANDLE &&
          guest.call("waveOutRestart", {0}) == MMSYSERR_INVALHANDLE, "Pause or restart accepted an invalid handle");
    check(guest.call("waveOutPause", {wave}) == MMSYSERR_NOERROR &&
          guest.call("waveOutPause", {wave}) == MMSYSERR_NOERROR, "Pausing an empty waveform queue failed");

    constexpr std::array<std::int16_t, 4> first{111, -111, 222, -222};
    constexpr std::array<std::int16_t, 4> second{333, -333, 444, -444};
    guest.copy(audio1, std::span<const std::int16_t>(first));
    guest.copy(audio2, std::span<const std::int16_t>(second));
    guest.put(header1, audio1);
    guest.put(header2, audio2);
    guest.put(header1 + 4, 8);
    guest.put(header2 + 4, 8);
    guest.put(header1 + 16, WHDR_DONE);
    check(guest.call("waveOutUnprepareHeader", {wave, header1, 32}) == MMSYSERR_NOERROR &&
          guest.get(header1) == audio1 && guest.get(header1 + 4) == 8 && guest.get(header1 + 16) == WHDR_DONE,
          "Unpreparing a fresh waveform header was not a no-op");
    check(guest.call("waveOutUnprepareHeader", {wave, header1, 31}) == MMSYSERR_INVALPARAM &&
          guest.call("waveOutUnprepareHeader", {wave, 0, 32}) == MMSYSERR_INVALPARAM &&
          guest.get(header1 + 16) == WHDR_DONE, "Unprepare skipped header size or pointer validation");
    check(guest.call("waveOutWrite", {wave, header1, 32}) == WAVERR_UNPREPARED,
          "WinMM accepted an unprepared x86 WAVEHDR");
    for (auto header : {header1, header2}) {
        guest.put(header + 16, 0);
        check(guest.call("waveOutPrepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.get(header + 16) == WHDR_PREPARED &&
              guest.call("waveOutWrite", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.get(header + 16) == (WHDR_PREPARED | WHDR_INQUEUE), "WinMM prepare or queue failed");
    }
    check(guest.call("waveOutClose", {wave}) == WAVERR_STILLPLAYING, "WinMM closed a queued waveform");
    check(guest.call("waveOutUnprepareHeader", {wave, header1, 32}) == WAVERR_STILLPLAYING &&
          guest.get(header1 + 16) == (WHDR_PREPARED | WHDR_INQUEUE), "WinMM unprepared a queued waveform header");

    std::array<std::int16_t, 6> mixed{};
    guest.media->render_headless(mixed);
    check(mixed == std::array<std::int16_t, 6>{}, "A waveform queued while paused rendered audio");
    guest.put(out, TIME_SAMPLES);
    check(guest.call("waveOutGetPosition", {wave, out, 12}) == MMSYSERR_NOERROR && guest.get(out + 4) == 0 &&
          guest.get(header1 + 16) == (WHDR_PREPARED | WHDR_INQUEUE), "Paused waveform position or queue advanced");
    check(guest.call("waveOutRestart", {wave}) == MMSYSERR_NOERROR &&
          guest.call("waveOutRestart", {wave}) == MMSYSERR_NOERROR, "Restarting a waveform queue failed");
    guest.media->render_headless(mixed);
    check(mixed == std::array<std::int16_t, 6>{111, -111, 222, -222, 333, -333},
          "Waveform queue did not render contiguous PCM");
    guest.put(out, TIME_SAMPLES);
    check(guest.call("waveOutGetPosition", {wave, out, 12}) == MMSYSERR_NOERROR && guest.get(out) == TIME_SAMPLES &&
          guest.get(out + 4) == 3 && guest.get(header1 + 16) == (WHDR_PREPARED | WHDR_DONE) &&
          guest.get(header2 + 16) == (WHDR_PREPARED | WHDR_INQUEUE), "WinMM position or x86 header completion failed");

    std::array<std::int16_t, 2> final{};
    check(guest.call("waveOutPause", {wave}) == MMSYSERR_NOERROR, "Pausing during a waveform failed");
    guest.media->render_headless(final);
    guest.put(out, TIME_SAMPLES);
    check(final == std::array<std::int16_t, 2>{} &&
          guest.call("waveOutGetPosition", {wave, out, 12}) == MMSYSERR_NOERROR && guest.get(out + 4) == 3 &&
          guest.get(header2 + 16) == (WHDR_PREPARED | WHDR_INQUEUE), "Pausing did not preserve the remaining waveform");
    check(guest.call("waveOutRestart", {wave}) == MMSYSERR_NOERROR, "Restarting a partial waveform failed");
    guest.media->render_headless(final);
    guest.service();
    check(final == std::array<std::int16_t, 2>{444, -444} &&
          guest.get(header2 + 16) == (WHDR_PREPARED | WHDR_DONE), "Waveform completion service did not publish DONE");
    check(guest.call("waveOutPause", {wave}) == MMSYSERR_NOERROR &&
          guest.call("waveOutWrite", {wave, header1, 32}) == MMSYSERR_NOERROR, "Queuing for reset failed");
    check(guest.call("waveOutReset", {wave}) == MMSYSERR_NOERROR, "WinMM reset failed");
    guest.put(out, TIME_BYTES);
    check(guest.call("waveOutGetPosition", {wave, out, 12}) == MMSYSERR_NOERROR && guest.get(out + 4) == 0,
          "WinMM reset did not reset playback position");
    check(guest.get(header1 + 16) == (WHDR_PREPARED | WHDR_DONE) &&
          guest.call("waveOutWrite", {wave, header1, 32}) == MMSYSERR_NOERROR, "Reset did not release the paused header");
    std::array<std::int16_t, 4> after_reset{};
    guest.media->render_headless(after_reset);
    check(after_reset == first, "A new waveform did not start automatically after reset");
    for (auto header : {header1, header2}) {
        check(guest.call("waveOutUnprepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.get(header + 16) == WHDR_DONE, "WinMM unprepare did not clear PREPARED");
        check(guest.call("waveOutUnprepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.get(header + 16) == WHDR_DONE, "Repeating waveform unprepare was not a no-op");
    }
    check(guest.call("waveOutClose", {wave}) == MMSYSERR_NOERROR, "Completed waveform could not close");
}

void rejected_audio_packets(Fixture& guest) {
    constexpr std::array<std::int16_t, 10> sound{100, -100, 200, -200, 300, -300, 400, -400, 500, -500};
    const auto buffer = make_sound(guest, 20);
    check(guest.method(buffer, 11, {0, 20, lock_out, lock_out + 4, 0, 0, 0}) == DS_OK,
          "Could not lock PCM for packet rejection test");
    const auto samples = guest.get(lock_out);
    guest.copy(samples, std::span<const std::int16_t>(sound));
    check(guest.method(buffer, 19, {samples, 20, 0, 0}) == DS_OK && guest.method(buffer, 12, {0, 0, 0}) == DS_OK,
          "Could not start DirectSound PCM for packet rejection test");

    check(guest.call("waveOutOpen", {out, WAVE_MAPPER, format, 0, 0, CALLBACK_NULL}) == MMSYSERR_NOERROR,
          "Could not open waveform device for packet rejection test");
    const auto wave = guest.get(out);
    constexpr auto first_header = Fixture::data + 0x120;
    constexpr auto second_header = Fixture::data + 0x140;
    constexpr auto audio = Fixture::data + 0x1a0;
    constexpr std::array<std::int16_t, 8> waveform{10, -10, 20, -20, 30, -30, 40, -40};
    guest.copy(audio, std::span<const std::int16_t>(waveform));
    for (const auto header : {first_header, second_header}) {
        guest.put(header, audio + (header == first_header ? 0 : 8));
        guest.put(header + 4, 8);
        check(guest.call("waveOutPrepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.call("waveOutWrite", {wave, header, 32}) == MMSYSERR_NOERROR,
              "Could not queue waveform packets for submission test");
    }
    const auto sound_cursors = [&](std::uint32_t play, std::uint32_t write) {
        return guest.method(buffer, 4, {out, out + 4}) == DS_OK && guest.get(out) == play && guest.get(out + 4) == write;
    };
    const auto wave_position = [&](std::uint32_t frames, std::uint32_t first, std::uint32_t second) {
        guest.put(out, TIME_SAMPLES);
        return guest.call("waveOutGetPosition", {wave, out, 12}) == MMSYSERR_NOERROR && guest.get(out + 4) == frames &&
               guest.get(first_header + 16) == (WHDR_PREPARED | first) &&
               guest.get(second_header + 16) == (WHDR_PREPARED | second);
    };

    std::array<std::int16_t, 4> mixed{};
    guest.media->render_headless_packet(mixed, 0, true);
    check(mixed == std::array<std::int16_t, 4>{110, -110, 220, -220} && sound_cursors(0, 8) &&
          wave_position(0, WHDR_INQUEUE, WHDR_INQUEUE), "An accepted packet advanced the play position before retirement");
    for (int attempt = 0; attempt < 2; ++attempt) {
        guest.media->render_headless_packet(mixed, 0, false);
        check(mixed == std::array<std::int16_t, 4>{330, -330, 440, -440} && sound_cursors(8, 8) &&
              wave_position(2, WHDR_DONE, WHDR_INQUEUE), "Rejecting a packet discarded prior retirement or consumed new samples");
    }
    guest.media->render_headless_packet(mixed, 0, true);
    check(mixed == std::array<std::int16_t, 4>{330, -330, 440, -440} && sound_cursors(8, 16) &&
          wave_position(2, WHDR_DONE, WHDR_INQUEUE), "Audio did not resume from the rejected packet's first sample");

    guest.media->render_headless_packet(mixed, 1, false);
    check(mixed == std::array<std::int16_t, 4>{500, -500, 0, 0} && sound_cursors(12, 16) &&
          wave_position(3, WHDR_DONE, WHDR_INQUEUE), "Partial padding retired unaccepted samples or dropped a valid retirement");
    guest.media->render_headless_packet(mixed, 1, true);
    check(mixed == std::array<std::int16_t, 4>{500, -500, 0, 0} && sound_cursors(12, 0) &&
          wave_position(3, WHDR_DONE, WHDR_INQUEUE), "The one-shot DirectSound buffer did not resume after rejection");
    guest.media->render_headless_packet({}, 0, true);
    check(sound_cursors(0, 0) && wave_position(4, WHDR_DONE, WHDR_DONE) &&
          guest.call("waveOutClose", {wave}) == MMSYSERR_NOERROR, "Resumed packets did not finish retiring");
    std::puts("PASS: rejected render packets keep earlier DirectSound and waveOut retirement");
}

void replacement_endpoint(Fixture& guest, bool default_changed) {
    const auto write_sound = [&](std::uint32_t buffer, std::uint32_t offset, std::span<const std::int16_t> input) {
        const auto bytes = static_cast<std::uint32_t>(input.size_bytes());
        check(guest.method(buffer, 11, {offset, bytes, lock_out, lock_out + 4, 0, 0, 0}) == DS_OK,
              "Could not lock DirectSound PCM during endpoint replacement test");
        const auto locked = guest.get(lock_out);
        guest.copy(locked, input);
        check(guest.method(buffer, 19, {locked, bytes, 0, 0}) == DS_OK,
              "Could not unlock DirectSound PCM during endpoint replacement test");
    };
    constexpr std::array<std::int16_t, 10> active_samples{100, -100, 200, -200, 300, -300, 400, -400, 500, -500};
    constexpr std::array<std::int16_t, 8> stopped_samples{1000, -1000, 1000, -1000, 1000, -1000, 1000, -1000};
    const auto active_sound = make_sound(guest, static_cast<std::uint32_t>(sizeof(active_samples)));
    const auto stopped_sound = make_sound(guest, static_cast<std::uint32_t>(sizeof(stopped_samples)));
    write_sound(active_sound, 0, active_samples);
    write_sound(stopped_sound, 0, stopped_samples);
    check(guest.method(active_sound, 12, {0, 0, 0}) == DS_OK && guest.method(stopped_sound, 12, {0, 0, 0}) == DS_OK,
          "Could not start DirectSound PCM for endpoint replacement test");

    const auto open_wave = [&] {
        check(guest.call("waveOutOpen", {out, WAVE_MAPPER, format, 0, 0, CALLBACK_NULL}) == MMSYSERR_NOERROR,
              "Could not open waveform device for endpoint replacement test");
        return guest.get(out);
    };
    const auto active_wave = open_wave();
    const auto reset_wave = open_wave();
    constexpr auto first_header = Fixture::data + 0x120;
    constexpr auto second_header = Fixture::data + 0x140;
    constexpr auto reset_header = Fixture::data + 0x160;
    constexpr auto audio = Fixture::data + 0x1a0;
    constexpr std::array<std::int16_t, 10> waveform{10, -10, 20, -20, 30, -30, 40, -40, 50, -50};
    constexpr std::array<std::int16_t, 8> reset_samples{2000, -2000, 2000, -2000, 2000, -2000, 2000, -2000};
    guest.copy(audio, std::span<const std::int16_t>(waveform));
    guest.copy(audio + 20, std::span<const std::int16_t>(reset_samples));
    const auto queue_wave = [&](std::uint32_t wave, std::uint32_t header, std::uint32_t data, std::uint32_t bytes) {
        guest.put(header, data);
        guest.put(header + 4, bytes);
        check(guest.call("waveOutPrepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.call("waveOutWrite", {wave, header, 32}) == MMSYSERR_NOERROR,
              "Could not queue waveform PCM for endpoint replacement test");
    };
    queue_wave(active_wave, first_header, audio, 4);
    queue_wave(active_wave, second_header, audio + 4, 16);
    queue_wave(reset_wave, reset_header, audio + 20, 16);
    const auto sound_cursors = [&](std::uint32_t buffer, std::uint32_t play, std::uint32_t write) {
        return guest.method(buffer, 4, {out, out + 4}) == DS_OK && guest.get(out) == play && guest.get(out + 4) == write;
    };
    const auto wave_position = [&](std::uint32_t wave, std::uint32_t frames) {
        guest.put(out, TIME_SAMPLES);
        return guest.call("waveOutGetPosition", {wave, out, 12}) == MMSYSERR_NOERROR && guest.get(out + 4) == frames;
    };

    std::array<std::int16_t, 6> mixed{};
    guest.media->render_headless_packet(mixed, 0, true, 11);
    check(mixed == std::array<std::int16_t, 6>{3110, -3110, 3220, -3220, 3330, -3330}, "Unexpected original endpoint mix");
    struct InvalidatedEndpoint {
        unsigned queries{};
        unsigned acquisitions{};
        unsigned releases{};
        wasapi::PumpStatus read_padding(std::uint32_t& padding) {
            padding = 2;
            return queries++ == 0 ? wasapi::PumpStatus::active : wasapi::PumpStatus::reopen;
        }
        wasapi::AcquiredPacket acquire(std::uint32_t frames) {
            check(frames == 1, "Old endpoint did not request its single available frame");
            ++acquisitions;
            return {wasapi::AcquireStatus::retry};
        }
        wasapi::PumpStatus release(std::uint32_t, bool) {
            ++releases;
            return wasapi::PumpStatus::failed;
        }
    } old_endpoint;
    wasapi::RenderPackets old_stream;
    old_stream.begin_stream(11);
    unsigned observations{};
    unsigned renders{};
    const auto pump_old = [&](bool replace) {
        return old_stream.pump(old_endpoint, 3,
            [&](std::span<std::int16_t>, std::uint32_t, const wasapi::SubmitPacket&) { ++renders; },
            [&](std::uint32_t padding, std::uint64_t generation) {
                guest.media->observe_headless_padding(padding, generation);
                ++observations;
            }, replace);
    };
    if (default_changed) {
        check(pump_old(true) == wasapi::PumpStatus::reopen && old_endpoint.queries == 1 && !old_endpoint.acquisitions,
              "Announced replacement kept acquiring packets on the still-valid old endpoint");
    } else {
        check(pump_old(false) == wasapi::PumpStatus::active && pump_old(false) == wasapi::PumpStatus::reopen &&
              old_endpoint.acquisitions == 1, "Old endpoint did not recover after acquisition failure and invalidation");
    }
    check(observations == 1 && !old_endpoint.releases && !renders,
          "Old endpoint failed to publish one valid padding observation before replacement");
    check(sound_cursors(active_sound, 4, 12) && wave_position(active_wave, 1) &&
          guest.get(first_header + 16) == (WHDR_PREPARED | WHDR_DONE) &&
          guest.get(second_header + 16) == (WHDR_PREPARED | WHDR_INQUEUE), "Old endpoint did not confirm exactly one frame");

    constexpr std::array<std::int16_t, 2> edit{900, -900};
    write_sound(active_sound, 4, edit);
    check(guest.method(stopped_sound, 18, {}) == DS_OK && guest.call("waveOutReset", {reset_wave}) == MMSYSERR_NOERROR,
          "Could not stop or reset audio queued on the old endpoint");

    std::array<std::int16_t, 4> replacement{};
    constexpr std::array<std::int16_t, 4> expected{920, -920, 330, -330};
    guest.media->render_headless_packet(replacement, 0, false, 12);
    check(replacement == expected && sound_cursors(active_sound, 4, 4) && sound_cursors(stopped_sound, 4, 4) &&
          wave_position(active_wave, 1) && wave_position(reset_wave, 0) &&
          guest.get(reset_header + 16) == (WHDR_PREPARED | WHDR_DONE),
          "Replacement retired old frames, resurrected stopped or reset audio, or ignored a PCM edit");
    guest.media->render_headless_packet(replacement, 0, true, 12);
    check(replacement == expected && sound_cursors(active_sound, 4, 12) && wave_position(active_wave, 1),
          "Replacement did not retry the unconfirmed tail from the last retired frame");
    guest.media->render_headless_packet(replacement, 1, true, 12);
    check(replacement == std::array<std::int16_t, 4>{440, -440, 550, -550} && sound_cursors(active_sound, 8, 0) &&
          wave_position(active_wave, 2), "Replacement padding did not advance exactly one replacement frame");
    guest.media->render_headless_packet({}, 0, true, 12);
    check(sound_cursors(active_sound, 0, 0) && wave_position(active_wave, 5) && wave_position(reset_wave, 0) &&
          guest.get(first_header + 16) == (WHDR_PREPARED | WHDR_DONE) &&
          guest.get(second_header + 16) == (WHDR_PREPARED | WHDR_DONE) &&
          guest.call("waveOutClose", {active_wave}) == MMSYSERR_NOERROR &&
          guest.call("waveOutClose", {reset_wave}) == MMSYSERR_NOERROR, "Replacement playback did not finish cleanly");
    std::puts(default_changed ? "PASS: default endpoint handoff retires known playback before switching from a valid endpoint" :
              "PASS: replacement audio endpoint re-renders only unconfirmed and still-active PCM");
}

void wave_reset_fault_preserves_queue() {
    Fixture guest;
    guest.put(format, 0x00020001);
    guest.put(format + 4, 48000);
    guest.put(format + 8, 192000);
    guest.put(format + 12, 0x00100004);
    check(guest.call("waveOutOpen", {out, 0, format, 0, 0, 0}) == MMSYSERR_NOERROR,
          "Could not open waveform for reset fault test");
    const auto wave = guest.get(out);
    constexpr auto header1 = Fixture::data + 0x120;
    constexpr auto header2 = Fixture::separate_header;
    constexpr auto audio = Fixture::data + 0x1a0;
    constexpr auto position = Fixture::data + 0x1c0;
    constexpr std::array<std::int16_t, 4> packet{111, -111, 222, -222};
    guest.copy(audio, std::span<const std::int16_t>(packet));
    for (const auto header : {header1, header2}) {
        guest.put(header, audio);
        guest.put(header + 4, sizeof(packet));
        check(guest.call("waveOutPrepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.call("waveOutWrite", {wave, header, 32}) == MMSYSERR_NOERROR,
              "Could not queue waveform reset test packet");
    }
    std::array<std::int16_t, 2> frame{};
    guest.media->render_headless(frame);
    check(frame == std::array<std::int16_t, 2>{111, -111} &&
          guest.call("waveOutPause", {wave}) == MMSYSERR_NOERROR, "Could not pause a partially played waveform");
    guest.set_separate_header_writable(false);
    check(guest.call("waveOutReset", {wave}) == MMSYSERR_INVALPARAM, "Reset accepted a read-only queued header");
    guest.set_separate_header_writable(true);
    for (const auto header : {header1, header2}) {
        check(guest.get(header + 16) == (WHDR_PREPARED | WHDR_INQUEUE), "Failed reset changed WAVEHDR flags");
    }
    guest.put(position, TIME_BYTES);
    check(guest.call("waveOutGetPosition", {wave, position, 12}) == MMSYSERR_NOERROR &&
          guest.get(position + 4) == 4, "Failed reset changed the retired cursor");
    check(guest.call("waveOutClose", {wave}) == WAVERR_STILLPLAYING, "Failed reset emptied the waveform queue");
    guest.media->render_headless(frame);
    check(frame == std::array<std::int16_t, 2>{}, "Failed reset resumed the paused waveform");
    check(guest.call("waveOutReset", {wave}) == MMSYSERR_NOERROR, "Reset retry failed");
    for (const auto header : {header1, header2}) {
        check(guest.get(header + 16) == (WHDR_PREPARED | WHDR_DONE), "Reset retry did not complete both headers");
    }
    check(guest.call("waveOutGetPosition", {wave, position, 12}) == MMSYSERR_NOERROR &&
          guest.get(position + 4) == 0, "Successful reset did not zero the retired cursor");
    check(guest.call("waveOutClose", {wave}) == MMSYSERR_NOERROR, "Could not close the reset waveform");
}

void wave_close_fault_preserves_headers() {
    for (const auto read_only_first : {true, false}) {
        Fixture guest;
        guest.put(format, 0x00020001);
        guest.put(format + 4, 48000);
        guest.put(format + 8, 192000);
        guest.put(format + 12, 0x00100004);
        check(guest.call("waveOutOpen", {out, 0, format, 0, 0, 0}) == MMSYSERR_NOERROR,
              "Could not open waveform for close fault test");
        const auto wave = guest.get(out);
        constexpr auto writable = Fixture::data + 0x120;
        constexpr auto read_only = Fixture::separate_header;
        constexpr auto audio = Fixture::data + 0x1a0;
        const auto headers = read_only_first ? std::array{read_only, writable} : std::array{writable, read_only};
        for (const auto header : headers) {
            guest.put(header, audio);
            guest.put(header + 4, 4);
            check(guest.call("waveOutPrepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR,
                  "Could not prepare waveform close test header");
        }
        guest.set_separate_header_writable(false);
        check(guest.call("waveOutClose", {wave}) == MMSYSERR_INVALPARAM, "Close accepted a read-only prepared header");
        guest.set_separate_header_writable(true);
        for (const auto header : headers) {
            check(guest.get(header + 16) == WHDR_PREPARED, "Failed close partially unprepared a waveform");
        }
        check(guest.call("waveOutClose", {wave}) == MMSYSERR_NOERROR, "Waveform close could not be retried");
        for (const auto header : headers) {
            check(guest.get(header + 16) == 0, "Close retry did not unprepare both headers");
        }
    }
}

void wave_completion_fault_preserves_headers() {
    constexpr auto writable = Fixture::data + 0x120;
    constexpr auto read_only = Fixture::separate_header;
    constexpr auto audio = Fixture::data + 0x1a0;
    constexpr auto position = Fixture::data + 0x1c0;
    for (const auto headers : {std::array{read_only, writable}, std::array{writable, read_only}}) {
        Fixture guest;
        guest.put(format, 0x00020001);
        guest.put(format + 4, 48000);
        guest.put(format + 8, 192000);
        guest.put(format + 12, 0x00100004);
        check(guest.call("waveOutOpen", {out, 0, format, 0, 0, 0}) == MMSYSERR_NOERROR,
              "Could not open waveform for completion fault test");
        const auto wave = guest.get(out);
        for (const auto header : headers) {
            guest.put(header, audio);
            guest.put(header + 4, 4);
            check(guest.call("waveOutPrepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
                  guest.call("waveOutWrite", {wave, header, 32}) == MMSYSERR_NOERROR,
                  "Could not queue waveform completion test header");
        }
        std::array<std::int16_t, 4> frames{};
        guest.media->render_headless(frames);
        guest.put(position, TIME_BYTES);
        guest.put(position + 4, 0xffffffff);
        guest.set_separate_header_writable(false);
        check(guest.call("waveOutGetPosition", {wave, position, 12}) == MMSYSERR_INVALPARAM,
              "Position accepted a read-only completed header");
        for (const auto header : headers) {
            check(guest.get(header + 16) == (WHDR_PREPARED | WHDR_INQUEUE),
                  "Failed position query partially published waveform completion");
        }
        check(guest.get(position + 4) == 0xffffffff, "Failed position query modified its output");
        guest.set_separate_header_writable(true);
        check(guest.call("waveOutGetPosition", {wave, position, 12}) == MMSYSERR_NOERROR &&
              guest.get(position + 4) == 8, "Position retry lost retired waveform bytes");
        for (const auto header : headers) {
            check(guest.get(header + 16) == (WHDR_PREPARED | WHDR_DONE),
                  "Position retry did not publish both waveform completions");
        }
        check(guest.call("waveOutClose", {wave}) == MMSYSERR_NOERROR, "Could not close the completed waveform");
    }
}

void wave_position_units(Fixture& guest) {
    // Use stereo PCM at 32 kHz so both byte alignment and conversion from the 48 kHz render clock matter.
    guest.put(format, 0x00020001);
    guest.put(format + 4, 32000);
    guest.put(format + 8, 128000);
    guest.put(format + 12, 0x00100004);
    guest.put(format + 16, 0);
    check(guest.call("waveOutOpen", {out, WAVE_MAPPER, format, 0, 0, CALLBACK_NULL}) == MMSYSERR_NOERROR,
          "Resampled waveform device failed to open");
    const auto wave = guest.get(out);

    constexpr auto position = Fixture::data + 0x150;
    constexpr std::uint32_t mmtime_size = 12;
    constexpr std::uint32_t sentinel = 0xbadc0ffe;
    const auto verify_position = [&](std::uint32_t samples, std::uint32_t bytes, std::uint32_t milliseconds) {
        constexpr std::array<std::uint32_t, 3> units{TIME_SAMPLES, TIME_BYTES, TIME_MS};
        const std::array values{samples, bytes, milliseconds};
        guest.put(position + mmtime_size, sentinel);
        for (std::size_t index = 0; index < units.size(); ++index) {
            guest.put(position, units[index]);
            guest.put(position + 4, sentinel);
            const auto result = guest.call("waveOutGetPosition", {wave, position, mmtime_size});
            if (result != MMSYSERR_NOERROR || guest.get(position) != units[index] ||
                guest.get(position + 4) != values[index]) {
                std::fprintf(stderr, "Expected position %u for unit %#x, got %u, unit %#x, result %#x\n",
                             values[index], units[index], guest.get(position + 4), guest.get(position), result);
                throw std::runtime_error("Waveform reported an incorrect guest playback position");
            }
            check(guest.get(position + mmtime_size) == sentinel, "WinMM wrote past the guest MMTIME structure");
        }
    };

    verify_position(0, 0, 0);
    constexpr std::array headers{Fixture::data + 0x100, Fixture::data + 0x120};
    constexpr std::array buffers{Fixture::data + 0x500, Fixture::data + 0x600};
    constexpr std::array frames{48u, 64u};
    for (std::size_t index = 0; index < headers.size(); ++index) {
        const auto header = headers[index];
        guest.put(header, buffers[index]);
        guest.put(header + 4, frames[index] * 4);
        check(guest.call("waveOutPrepareHeader", {wave, header, 32}) == MMSYSERR_NOERROR &&
              guest.call("waveOutWrite", {wave, header, 32}) == MMSYSERR_NOERROR,
              "Could not queue resampled waveform buffers");
    }

    std::array<std::int16_t, 144> audio{};
    const auto render = [&](std::size_t count) { guest.media->render_headless(std::span(audio).first(2 * count)); };
    render(47);
    verify_position(31, 124, 0);
    check(guest.call("waveOutPause", {wave}) == MMSYSERR_NOERROR, "Could not pause the resampled waveform");
    render(60);
    verify_position(31, 124, 0);
    check(guest.call("waveOutRestart", {wave}) == MMSYSERR_NOERROR, "Could not resume the resampled waveform");
    render(1);
    verify_position(32, 128, 1);
    render(24);
    verify_position(48, 192, 1);
    render(25);
    verify_position(64, 256, 2);
    render(71);
    verify_position(112, 448, 3);

    for (auto header : headers) {
        check(guest.call("waveOutWrite", {wave, header, 32}) == MMSYSERR_NOERROR,
              "Could not requeue completed waveform headers");
    }
    render(11);
    verify_position(119, 476, 3);
    guest.put(position, TIME_SMPTE);
    guest.put(position + 4, sentinel);
    check(guest.call("waveOutGetPosition", {wave, position, mmtime_size - 1}) == MMSYSERR_INVALPARAM &&
          guest.get(position) == TIME_SMPTE && guest.get(position + 4) == sentinel,
          "A short MMTIME request changed guest output");
    check(guest.call("waveOutGetPosition", {wave, position, mmtime_size}) == MMSYSERR_NOERROR &&
          guest.get(position) == TIME_BYTES && guest.get(position + 4) == 476 &&
          guest.get(position + mmtime_size) == sentinel,
          "Unsupported position format did not fall back to the current byte count");
    check(guest.call("waveOutReset", {wave}) == MMSYSERR_NOERROR, "Could not reset the resampled waveform");
    verify_position(0, 0, 0);
    for (auto header : headers) {
        check(guest.get(header + 16) == (WHDR_PREPARED | WHDR_DONE),
              "Reset did not retire both the partial waveform and the queued waveform");
    }
    render(24);
    verify_position(0, 0, 0);
    check(guest.call("waveOutWrite", {wave, headers.back(), 32}) == MMSYSERR_NOERROR,
          "Could not requeue the second waveform after reset");
    render(3);
    verify_position(2, 8, 0);
    check(guest.call("waveOutClose", {wave}) == WAVERR_STILLPLAYING &&
          guest.call("waveOutReset", {wave}) == MMSYSERR_NOERROR, "Closing a partial waveform did not require reset");
    check(guest.call("waveOutClose", {wave}) == MMSYSERR_NOERROR, "Could not close the resampled waveform");
    check(guest.call("waveOutGetPosition", {wave, position, mmtime_size}) == MMSYSERR_INVALHANDLE,
          "Closed waveform handle still returned a playback position");
}

void configure_device(Fixture& guest, std::uint32_t device, std::uint32_t bytes, std::uint32_t hwnd,
                      std::uint32_t cooperative = DISCL_NONEXCLUSIVE | DISCL_FOREGROUND) {
    const auto entries = Fixture::data + 0x400;
    const bool keyboard = bytes == 256;
    const auto count = keyboard ? 256u : bytes - 9;
    guest.put(desc, 24);
    guest.put(desc + 4, 16);
    guest.put(desc + 8, DIDF_RELAXIS);
    guest.put(desc + 12, bytes);
    guest.put(desc + 16, count);
    guest.put(desc + 20, entries);
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto offset = keyboard ? index : index < 3 ? index * 4 : index + 9;
        const auto kind = keyboard || index >= 3 ? DIDFT_BUTTON : DIDFT_AXIS;
        guest.put(entries + 16 * index + 4, offset);
        guest.put(entries + 16 * index + 8, kind);
    }
    check(guest.method(device, 13, {hwnd, cooperative}) == DI_OK,
          "SetCooperativeLevel failed for a DirectInput device");
    check(guest.method(device, 11, {desc}) == DI_OK && guest.method(device, 7, {}) == DI_OK,
          "SetDataFormat or Acquire failed");
}

void post(Fixture& guest, std::uint32_t hwnd, std::uint32_t message, std::uint32_t wparam, std::uint32_t lparam) {
    const auto msg = Fixture::data + 0x320;
    check(guest.call("PostMessageA", {hwnd, message, wparam, lparam}) &&
          guest.call("PeekMessageA", {msg, hwnd, 0, 0, PM_REMOVE}), "Synthetic input post or peek failed");
    static_cast<void>(guest.call("DispatchMessageA", {msg}));
}

void input_transitions(Fixture& guest) {
    const auto hwnd = guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    check(hwnd != 0, "Synthetic input window did not create");
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "DirectInput8Create failed");
    const auto input = guest.get(out);

    guest.copy(format, std::span(&GUID_SysKeyboard, 1));
    check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Keyboard device did not create");
    const auto key = guest.get(out);
    const auto state = Fixture::data + 0x180;
    check(guest.method(key, 9, {256, state}) == static_cast<std::uint32_t>(DIERR_NOTACQUIRED),
          "Keyboard was polled before acquisition");
    configure_device(guest, key, 256, hwnd);
    const auto key_down = [&](auto id) { return guest.byte(state + id) == 0x80; };

    post(guest, hwnd, WM_KEYDOWN, 'A', 0x001e0001);
    post(guest, hwnd, WM_KEYDOWN, 'A', 0x401e0002);
    post(guest, hwnd, WM_SYSKEYDOWN, VK_RMENU, 0x01380001);
    check(guest.method(key, 9, {256, state}) == DI_OK && key_down(DIK_A) && key_down(DIK_RMENU) &&
          !key_down(DIK_LMENU), "Scan code, autorepeat or extended-key mapping failed");
    post(guest, hwnd, WM_KEYUP, 'A', 0xc01e0001);
    check(guest.method(key, 9, {256, state}) == DI_OK && !key_down(DIK_A) && key_down(DIK_RMENU),
          "Key-up cleared the wrong keys");
    post(guest, hwnd, WM_KILLFOCUS, 0, 0);
    check(guest.method(key, 9, {256, state}) == DI_OK && !key_down(DIK_RMENU),
          "Focus loss left a key pressed");
    post(guest, hwnd, WM_SETFOCUS, 0, 0);

    guest.copy(format, std::span(&GUID_SysMouse, 1));
    check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Mouse device did not create");
    const auto mouse = guest.get(out);
    configure_device(guest, mouse, 20, hwnd);
    const auto xy = [](std::int16_t x, std::int16_t y) {
        return std::uint32_t{static_cast<std::uint16_t>(x)} | (std::uint32_t{static_cast<std::uint16_t>(y)} << 16);
    };
    post(guest, hwnd, WM_MOUSEMOVE, 0, xy(9, 8));
    post(guest, hwnd, WM_MOUSEMOVE, 0, xy(-1, 13));
    post(guest, hwnd, WM_MOUSEWHEEL, 0xff880000u, 0);
    post(guest, hwnd, WM_LBUTTONDOWN, 0, 0);
    post(guest, hwnd, WM_XBUTTONDOWN, 0x00020000u, 0);
    guest.put(state + 20, 0xfedcba98);
    check(guest.method(mouse, 9, {20, state}) == DI_OK && guest.get(state) == 0xfffffff6u &&
          guest.get(state + 4) == 5 && guest.get(state + 8) == 0xffffff88u &&
          guest.byte(state + 12) == 0x80 && guest.byte(state + 16) == 0x80 && guest.get(state + 20) == 0xfedcba98,
          "DIMOUSESTATE2 was not serialized as signed deltas and button bytes");
    check(guest.method(mouse, 9, {20, state}) == DI_OK && guest.get(state) == 0 &&
          guest.get(state + 4) == 0 && guest.get(state + 8) == 0 && guest.byte(state + 12) == 0x80,
          "Mouse deltas were not consumed independently of button state");
    post(guest, hwnd, WM_LBUTTONUP, 0, 0);
    post(guest, hwnd, WM_ACTIVATEAPP, 0, 0);
    check(guest.method(mouse, 9, {20, state}) == static_cast<std::uint32_t>(DIERR_INPUTLOST),
          "Foreground mouse stayed acquired after application deactivation");
    post(guest, hwnd, WM_ACTIVATEAPP, 1, 0);
    check(guest.method(mouse, 7, {}) == DI_OK, "Foreground mouse could not reacquire after activation");
    check(guest.method(mouse, 9, {20, state}) == DI_OK && guest.byte(state + 12) == 0 && guest.byte(state + 16) == 0,
          "Button release or focus clearing failed");
    check(guest.method(mouse, 8, {}) == DI_OK &&
          guest.method(mouse, 9, {20, state}) == static_cast<std::uint32_t>(DIERR_NOTACQUIRED),
          "Polling an unacquired mouse should fail");
}

void alt_tab_input_focus(Fixture& guest) {
    const auto make_window = [&] {
        return guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    };
    const auto main = make_window();
    const auto other = make_window();
    check(main && other && main != other, "Could not create two guest input windows");
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "Could not create focus DirectInput");
    const auto input = guest.get(out);
    const auto create = [&](const GUID& id) {
        guest.copy(format, std::span(&id, 1));
        check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not create a focus-test device");
        return guest.get(out);
    };
    const auto keyboard = create(GUID_SysKeyboard);
    const auto mouse = create(GUID_SysMouse);
    post(guest, main, WM_ACTIVATE, WA_ACTIVE, 0);
    configure_device(guest, keyboard, 256, main);
    configure_device(guest, mouse, 20, main);
    constexpr auto keys = Fixture::data + 0x181;
    constexpr auto pointer = Fixture::data + 0x2b1;
    constexpr auto lost = static_cast<std::uint32_t>(DIERR_INPUTLOST);
    constexpr auto priority = static_cast<std::uint32_t>(DIERR_OTHERAPPHASPRIO);
    constexpr auto sentinel = 0x231f4a6du;
    const auto require_lost = [&](std::uint32_t device, std::uint32_t size, std::uint32_t output) {
        guest.put(output, sentinel);
        check(guest.method(device, 9, {size, output}) == lost && guest.get(output) == sentinel,
              "Foreground input loss changed the guest state buffer");
    };

    post(guest, main, WM_KEYDOWN, 'A', 0x001e0001);
    post(guest, main, WM_LBUTTONDOWN, 0, 0);
    post(guest, other, WM_KILLFOCUS, 0, 0);
    post(guest, other, WM_ACTIVATE, WA_INACTIVE, 0);
    check(guest.method(keyboard, 9, {256, keys}) == DI_OK && guest.byte(keys + DIK_A) == 0x80 &&
          guest.method(mouse, 9, {20, pointer}) == DI_OK && guest.byte(pointer + 12) == 0x80,
          "An unrelated window lost the active window's held input");

    post(guest, main, WM_ACTIVATEAPP, 0, 0);
    post(guest, main, WM_ACTIVATE, WA_INACTIVE, 0);
    post(guest, main, WM_KILLFOCUS, 0, 0);
    require_lost(keyboard, 256, keys);
    require_lost(mouse, 20, pointer);
    post(guest, main, WM_SETFOCUS, 0, 0);
    check(guest.method(keyboard, 7, {}) == priority && guest.method(mouse, 7, {}) == priority,
          "A stray focus message allowed foreground acquisition in an inactive application");
    post(guest, main, WM_KEYDOWN, 'B', 0x00300001);
    post(guest, main, WM_RBUTTONDOWN, 0, 0);
    post(guest, main, WM_MOUSEWHEEL, 0x00780000, 0);
    post(guest, main, WM_MOUSEMOVE, 0, 0x00280032);
    post(guest, main, WM_ACTIVATEAPP, 1, 0);
    require_lost(keyboard, 256, keys);
    require_lost(mouse, 20, pointer);
    check(guest.method(keyboard, 7, {}) == DI_OK && guest.method(mouse, 7, {}) == DI_OK,
          "Foreground devices could not reacquire after Alt-Tab");
    check(guest.method(keyboard, 9, {256, keys}) == DI_OK && !guest.byte(keys + DIK_A) && !guest.byte(keys + DIK_B) &&
          guest.method(mouse, 9, {20, pointer}) == DI_OK && !guest.get(pointer + 8) &&
          !guest.byte(pointer + 12) && !guest.byte(pointer + 13), "Inactive input leaked into the reacquired devices");
    post(guest, main, WM_MOUSEMOVE, 0, 0xfff90005);
    check(guest.method(mouse, 9, {20, pointer}) == DI_OK && !guest.get(pointer) && !guest.get(pointer + 4),
          "The first mouse sample after Alt-Tab used the inactive coordinate baseline");
    post(guest, main, WM_MOUSEMOVE, 0, 0xfff60008);
    check(guest.method(mouse, 9, {20, pointer}) == DI_OK && guest.get(pointer) == 3 &&
          guest.get(pointer + 4) == 0xfffffffdu, "Foreground relative motion did not resume");

    post(guest, other, WM_MOVE, 0, 0xff4c001e);
    post(guest, main, WM_MOUSEMOVE, 0, 0xfff4000a);
    check(guest.method(mouse, 9, {20, pointer}) == DI_OK && guest.get(pointer) == 2 &&
          guest.get(pointer + 4) == 0xfffffffeu, "Another window's move interrupted foreground mouse polling");
    post(guest, main, WM_MOVE, 0, 0xffe401ed);
    post(guest, main, WM_MOUSEMOVE, 0, 0xffb4002a);
    check(guest.method(mouse, 9, {20, pointer}) == DI_OK && !guest.get(pointer) && !guest.get(pointer + 4),
          "A moved client generated artificial mouse motion");
    post(guest, main, WM_MOUSEMOVE, 0, 0xffb50027);
    check(guest.method(mouse, 9, {20, pointer}) == DI_OK && guest.get(pointer) == 0xfffffffdu &&
          guest.get(pointer + 4) == 1, "Mouse polling did not resume with the new coordinates");

    post(guest, other, WM_SIZE, SIZE_MINIMIZED, 0);
    check(guest.method(keyboard, 9, {256, keys}) == DI_OK && guest.method(mouse, 9, {20, pointer}) == DI_OK,
          "Minimizing an unrelated window dropped foreground access");
    post(guest, main, WM_SIZE, SIZE_MINIMIZED, 0);
    require_lost(keyboard, 256, keys);
    require_lost(mouse, 20, pointer);
    post(guest, main, WM_SIZE, SIZE_RESTORED, 0x00fb016f);
    check(guest.method(keyboard, 7, {}) == priority && guest.method(mouse, 7, {}) == priority,
          "Resize alone allowed a minimized window to regain foreground access");
    post(guest, main, WM_ACTIVATE, WA_ACTIVE, 0);
    check(guest.method(keyboard, 7, {}) == DI_OK && guest.method(mouse, 7, {}) == DI_OK,
          "The restored active window could not reacquire input");

    post(guest, main, WM_ACTIVATE, 0x00010000u | WA_ACTIVE, 0);
    require_lost(keyboard, 256, keys);
    require_lost(mouse, 20, pointer);
    post(guest, other, WM_ACTIVATE, WA_CLICKACTIVE, 0);
    check(guest.method(keyboard, 7, {}) == priority && guest.method(mouse, 7, {}) == priority,
          "A different active window could acquire devices bound to a minimized window");
    post(guest, other, WM_KEYDOWN, 'D', 0x00200001);
    post(guest, main, WM_ACTIVATE, WA_ACTIVE, 0);
    check(guest.method(keyboard, 7, {}) == DI_OK && guest.method(mouse, 7, {}) == DI_OK &&
          guest.method(keyboard, 9, {256, keys}) == DI_OK && !guest.byte(keys + DIK_D),
          "Another virtual window's key state leaked when the original window returned");

    const auto background = create(GUID_SysKeyboard);
    configure_device(guest, background, 256, main, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
    post(guest, main, WM_ACTIVATEAPP, 0, 0);
    post(guest, main, WM_KEYDOWN, 'C', 0x002e0001);
    require_lost(keyboard, 256, keys);
    check(guest.method(background, 9, {256, keys}) == DI_OK && guest.byte(keys + DIK_C) == 0x80,
          "A background acquisition lost explicitly dispatched input");
    std::puts("PASS: guest Alt-Tab, minimized windows, foreground reacquisition and background input");
}

void seeded_input_bursts(Fixture& guest) {
    constexpr unsigned seed = 0x44494e30;
    constexpr unsigned burst_count = 128;
    constexpr std::uint32_t key_state = Fixture::data + 0x181;
    constexpr std::uint32_t mouse_state = Fixture::data + 0x2b3;
    constexpr std::uint32_t msg = Fixture::data + 0x321;
    constexpr std::uint32_t guard = 0x6abe247c;
    constexpr std::uint8_t poison = 0xa5;
    constexpr auto not_acquired = static_cast<std::uint32_t>(DIERR_NOTACQUIRED);
    const auto hwnd = guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    check(hwnd != 0, "Could not create a synthetic input window");
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "DirectInput8Create failed");
    const auto input = guest.get(out);
    const auto create = [&](const GUID& id, unsigned bytes) {
        guest.copy(format, std::span(&id, 1));
        check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not create a synthetic input device");
        const auto device = guest.get(out);
        configure_device(guest, device, bytes, hwnd);
        return device;
    };
    const auto keyboard = create(GUID_SysKeyboard, 256);
    const auto mouse = create(GUID_SysMouse, 20);

    std::mt19937 random(seed);
    const auto choose = [&](unsigned limit) { return static_cast<unsigned>(random() % limit); };
    struct Message {
        std::uint32_t type;
        std::uint32_t wparam;
        std::uint32_t lparam;
    };
    struct Key {
        std::uint32_t vk;
        std::uint32_t message_bits;
        std::uint32_t index;
    };
    constexpr std::array keys{
        Key{'A', 0x001e0000, DIK_A}, Key{'W', 0x00110000, DIK_W}, Key{'D', 0x00200000, DIK_D},
        Key{VK_RCONTROL, 0x011d0000, DIK_RCONTROL}, Key{VK_RMENU, 0x01380000, DIK_RMENU},
    };
    constexpr std::array<std::uint32_t, 5> button_down{
        WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN, WM_XBUTTONDOWN, WM_XBUTTONDOWN,
    };
    constexpr std::array<std::uint32_t, 5> button_up{
        WM_LBUTTONUP, WM_RBUTTONUP, WM_MBUTTONUP, WM_XBUTTONUP, WM_XBUTTONUP,
    };
    std::array<std::uint8_t, 256> expected_keys{};
    std::array<std::uint8_t, 8> expected_buttons{};
    std::array<std::int32_t, 3> delta{};
    std::optional<std::array<std::int32_t, 2>> previous;
    const auto pack = [](std::int32_t x, std::int32_t y) {
        return std::uint32_t{static_cast<std::uint16_t>(x)} | (std::uint32_t{static_cast<std::uint16_t>(y)} << 16);
    };
    std::array<std::uint8_t, 256> filler;
    filler.fill(poison);
    const auto poll = [&](std::uint32_t device, std::uint32_t address, std::uint32_t bytes, std::uint32_t expected) {
        guest.put(address - 4, guard);
        guest.put(address + bytes, guard);
        guest.copy(address, std::span<const std::uint8_t>(filler).first(bytes));
        check(guest.method(device, 9, {bytes, address}) == expected,
              "Unexpected immediate DirectInput result");
        check(guest.get(address - 4) == guard && guest.get(address + bytes) == guard,
              "DirectInput wrote outside the guest state buffer");
        if (expected != DI_OK) {
            for (unsigned index = 0; index < bytes; ++index) {
                check(guest.byte(address + index) == poison, "An unacquired device modified the guest state buffer");
            }
        }
    };

    unsigned messages = 0;
    unsigned focus_losses = 0;
    unsigned reacquisitions = 0;
    for (unsigned burst = 0; burst < burst_count; ++burst) {
        try {
            const bool cycle_acquire = burst % 11 == 6;
            bool app_deactivated = false;
            if (cycle_acquire) {
                check(guest.method(keyboard, 8, {}) == DI_OK && guest.method(mouse, 8, {}) == DI_OK,
                      "Could not unacquire the input devices");
            }
            std::vector<Message> queue;
            const auto count = 3 + choose(19);
            for (unsigned index = 0; index < count; ++index) {
                if (burst % 9 == 4 && index == count / 2) {
                    app_deactivated = focus_losses % 2 != 0;
                    if (app_deactivated) {
                        queue.push_back({WM_ACTIVATEAPP, 0, 0});
                        queue.push_back({WM_ACTIVATEAPP, 1, 0});
                    } else {
                        queue.push_back({WM_KILLFOCUS, 0, 0});
                        queue.push_back({WM_SETFOCUS, 0, 0});
                    }
                    ++focus_losses;
                    expected_keys.fill(0);
                    expected_buttons.fill(0);
                    delta.fill(0);
                    previous.reset();
                    continue;
                }
                const auto action = choose(7);
                if (action < 2) {
                    const auto& key = keys[choose(static_cast<unsigned>(keys.size()))];
                    const bool down = choose(2) != 0;
                    const auto type = static_cast<std::uint32_t>(key.vk == VK_RMENU
                        ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (down ? WM_KEYDOWN : WM_KEYUP));
                    const auto repeat = expected_keys[key.index] ? 0x40000000u : 0u;
                    queue.push_back({type, key.vk, key.message_bits | repeat | (down ? 1u : 0x80000001u)});
                    expected_keys[key.index] = down ? 0x80 : 0;
                } else if (action < 4) {
                    const std::array location{static_cast<std::int32_t>(choose(65536)) - 32768,
                                              static_cast<std::int32_t>(choose(65536)) - 32768};
                    queue.push_back({WM_MOUSEMOVE, 0, pack(location[0], location[1])});
                    if (previous) {
                        delta[0] += location[0] - (*previous)[0];
                        delta[1] += location[1] - (*previous)[1];
                    }
                    previous = location;
                } else if (action == 4) {
                    constexpr std::array wheel{-240, -120, 120, 240};
                    const auto movement = wheel[choose(static_cast<unsigned>(wheel.size()))];
                    queue.push_back({WM_MOUSEWHEEL, pack(0, movement), 0});
                    delta[2] += movement;
                } else {
                    const auto button = choose(static_cast<unsigned>(button_down.size()));
                    const bool down = choose(2) != 0;
                    queue.push_back({down ? button_down[button] : button_up[button],
                                     button < 3 ? 0 : pack(0, static_cast<std::int32_t>(button) - 2), 0});
                    expected_buttons[button] = down ? 0x80 : 0;
                }
            }
            for (const auto& message : queue) {
                check(guest.call("PostMessageA", {hwnd, message.type, message.wparam, message.lparam}) != 0,
                      "Could not post a seeded input message");
            }
            guest.put(msg - 4, guard);
            guest.put(msg + 28, guard);
            for (const auto& message : queue) {
                check(guest.call("PeekMessageA", {msg, hwnd, 0, 0, PM_REMOVE}) != 0 &&
                      guest.get(msg) == hwnd && guest.get(msg + 4) == message.type &&
                      guest.get(msg + 8) == message.wparam && guest.get(msg + 12) == message.lparam,
                      "Guest input queue lost FIFO ordering or changed a message");
                check(guest.get(msg - 4) == guard && guest.get(msg + 28) == guard,
                      "PeekMessageA overwrote the guest MSG buffer guard");
                static_cast<void>(guest.call("DispatchMessageA", {msg}));
                ++messages;
            }
            check(guest.call("PeekMessageA", {msg, hwnd, 0, 0, PM_REMOVE}) == 0, "Input queue did not drain");
            if (cycle_acquire || app_deactivated) {
                const auto expected = cycle_acquire ? not_acquired : static_cast<std::uint32_t>(DIERR_INPUTLOST);
                poll(keyboard, key_state, 256, expected);
                poll(mouse, mouse_state, 20, expected);
                check(guest.method(keyboard, 7, {}) == DI_OK && guest.method(mouse, 7, {}) == DI_OK,
                      "Could not reacquire the input devices");
                delta.fill(0);
                ++reacquisitions;
            }
            poll(keyboard, key_state, 256, DI_OK);
            for (unsigned index = 0; index < expected_keys.size(); ++index) {
                check(guest.byte(key_state + index) == expected_keys[index], "Keyboard state differs from posted input");
            }
            for (unsigned sample = 0; sample < 2; ++sample) {
                poll(mouse, mouse_state, 20, DI_OK);
                for (unsigned axis = 0; axis < delta.size(); ++axis) {
                    check(guest.get(mouse_state + 4 * axis) == std::bit_cast<std::uint32_t>(delta[axis]),
                          "Mouse movement differs from posted input or did not reset after read");
                }
                for (unsigned button = 0; button < expected_buttons.size(); ++button) {
                    check(guest.byte(mouse_state + 12 + button) == expected_buttons[button],
                          "Mouse button state differs from posted input");
                }
                delta.fill(0);
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "DirectInput seed 0x%08x, burst %u: %s\n", seed, burst, error.what());
            throw;
        }
    }
    std::printf("PASS: DirectInput seed 0x%08x, %u bursts, %u FIFO messages, %u focus losses, %u reacquisitions\n",
                seed, burst_count, messages, focus_losses, reacquisitions);
}

void buffered_input_devices(Fixture& guest, ManualWin32Clock* recording_clock) {
    constexpr auto property = Fixture::data + 0x140;
    constexpr auto records = Fixture::data + 0x181;
    constexpr auto count_field = Fixture::data + 0x2e1;
    constexpr auto msg = Fixture::data + 0x321;
    constexpr std::uint32_t buffer_size_property = 1;
    constexpr std::uint32_t sentinel = 0x6abc70de;
    const auto hwnd = guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    check(hwnd != 0, "Could not create a window for buffered input");
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "DirectInput8Create failed");
    const auto input = guest.get(out);
    const auto read_events = [&](std::uint32_t device, std::uint32_t count, std::uint32_t destination,
                                 std::uint32_t flags, std::uint32_t stride = 20) {
        guest.put(count_field, count);
        return guest.method(device, 10, {stride, destination, count_field, flags});
    };
    const auto pending = [&](std::uint32_t device, std::uint32_t flags, std::uint32_t result, unsigned count) {
        check(read_events(device, INFINITE, 0, flags) == result && guest.get(count_field) == count,
              "Unexpected buffered input count or overflow status");
    };
    const auto create = [&](const GUID& guid, unsigned format_bytes, unsigned buffer_slots) {
        guest.copy(format, std::span(&guid, 1));
        check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not create a buffered device");
        const auto device = guest.get(out);
        configure_device(guest, device, format_bytes, hwnd, DISCL_EXCLUSIVE | DISCL_FOREGROUND);
        check(read_events(device, 1, records, 0) == static_cast<std::uint32_t>(DIERR_NOTBUFFERED),
              "A default DirectInput device exposed a buffer");
        check(guest.method(device, 8, {}) == DI_OK, "Could not unacquire the device for buffer setup");
        guest.put(property, 20);
        guest.put(property + 4, 16);
        guest.put(property + 8, 0);
        guest.put(property + 12, DIPH_DEVICE);
        guest.put(property + 16, buffer_slots);
        check(guest.method(device, 6, {buffer_size_property, property}) == DI_OK, "Could not set input buffer size");
        guest.put(property + 16, sentinel);
        check(guest.method(device, 5, {buffer_size_property, property}) == DI_OK &&
              guest.get(property + 16) == buffer_slots, "Input buffer size did not round-trip");
        check(read_events(device, 1, records, 0) == static_cast<std::uint32_t>(DIERR_NOTACQUIRED),
              "An unacquired device exposed buffered input");
        check(guest.method(device, 7, {}) == DI_OK, "Could not acquire the buffered device");
        check(guest.method(device, 6, {buffer_size_property, property}) == static_cast<std::uint32_t>(DIERR_ACQUIRED),
              "A device changed input buffer capacity while acquired");
        return device;
    };
    const auto keyboard = create(GUID_SysKeyboard, 256, 4);
    const auto second_keyboard = create(GUID_SysKeyboard, 256, 8);
    const auto mouse = create(GUID_SysMouse, 20, 16);
    const auto dispatch = [&](std::uint32_t time, std::uint32_t type, std::uint32_t wparam, std::uint32_t lparam) {
        if (recording_clock) {
            recording_clock->advance(std::chrono::milliseconds{time} - recording_clock->elapsed());
        }
        check(guest.call("PostMessageA", {hwnd, type, wparam, lparam}) != 0 &&
              guest.call("PeekMessageA", {msg, hwnd, 0, 0, PM_REMOVE}) != 0,
              "Could not queue the buffered input message");
        static_cast<void>(guest.call("DispatchMessageA", {msg}));
    };
    const auto event = [&](std::uint32_t address, unsigned offset, std::uint32_t value, unsigned time,
                           bool with_app_data = true) {
        check(guest.get(address) == offset && guest.get(address + 4) == value && guest.get(address + 8) == time &&
              (!with_app_data || guest.get(address + 16) == 0xffffffffu), "Buffered guest event payload differs");
        return guest.get(address + 12);
    };

    dispatch(10, WM_KEYDOWN, 'A', 0x001e0001);
    dispatch(11, WM_KEYDOWN, 'A', 0x401e0002);
    dispatch(12, WM_MOUSEMOVE, 0, 0);
    dispatch(13, WM_MOUSEMOVE, 0, 0xfff90005);
    dispatch(14, WM_KEYDOWN, 'B', 0x00300001);
    dispatch(15, WM_MOUSEWHEEL, 0xff880000, 0);
    dispatch(16, WM_XBUTTONDOWN, 0x00020000, 0);
    dispatch(17, WM_KEYUP, 'A', 0xc01e0001);
    dispatch(18, WM_KEYDOWN, 'W', 0x00110001);
    pending(keyboard, DIGDD_PEEK, DI_BUFFEROVERFLOW, 3);
    check(read_events(keyboard, 3, 0xfffffff0u, 0) == static_cast<std::uint32_t>(E_POINTER) &&
          guest.get(count_field) == 3, "A rejected event output changed the guest count");
    pending(keyboard, DIGDD_PEEK, DI_BUFFEROVERFLOW, 3);
    guest.put(records - 4, sentinel);
    guest.put(records + 40, sentinel);
    check(read_events(keyboard, 2, records, DIGDD_PEEK) == DI_BUFFEROVERFLOW && guest.get(count_field) == 2,
          "Reading keyboard events with PEEK lost overflow information");
    const auto press_a = event(records, DIK_A, 0x80, 10);
    const auto press_b = event(records + 20, DIK_B, 0x80, 14);
    check(guest.get(records - 4) == sentinel && guest.get(records + 40) == sentinel,
          "A buffered read wrote beyond the requested records");
    check(read_events(keyboard, 1, records, 0) == DI_BUFFEROVERFLOW && guest.get(count_field) == 1 &&
          event(records, DIK_A, 0x80, 10) == press_a, "PEEK consumed the oldest keyboard event");
    pending(keyboard, DIGDD_PEEK, DI_OK, 2);
    guest.put(records + 32, sentinel);
    check(read_events(keyboard, 2, records, 0, 16) == DI_OK && guest.get(count_field) == 2 &&
          event(records, DIK_B, 0x80, 14, false) == press_b && guest.get(records + 32) == sentinel,
          "The 16-byte keyboard event layout or FIFO order differs");
    static_cast<void>(event(records + 16, DIK_A, 0, 17, false));
    pending(keyboard, DIGDD_PEEK, DI_OK, 0);
    check(read_events(second_keyboard, 8, records, 0) == DI_OK && guest.get(count_field) == 4,
          "Two exclusive keyboard requests did not receive independent buffers through the virtual fallback");
    check(event(records, DIK_A, 0x80, 10) == press_a && event(records + 20, DIK_B, 0x80, 14) == press_b,
          "The virtual fallback changed replicated keyboard event metadata");
    static_cast<void>(event(records + 60, DIK_W, 0x80, 18));

    check(read_events(mouse, 8, records, 0) == DI_OK && guest.get(count_field) == 4,
          "Buffered mouse omitted motion, wheel, or button events");
    const auto diagonal = event(records, DIMOFS_X, 5, 13);
    check(press_a < diagonal && diagonal < press_b && event(records + 20, DIMOFS_Y, 0xfffffff9, 13) == diagonal,
          "Mouse axes from one message did not share a sequence between keyboard events");
    static_cast<void>(event(records + 40, DIMOFS_Z, 0xffffff88, 15));
    static_cast<void>(event(records + 60, 16, 0x80, 16));

    dispatch(19, WM_KEYUP, 'W', 0xc0110001);
    dispatch(20, WM_LBUTTONDOWN, 0, 0);
    pending(keyboard, DIGDD_PEEK, DI_OK, 1);
    pending(mouse, DIGDD_PEEK, DI_OK, 1);
    dispatch(21, WM_ACTIVATEAPP, 0, 0);
    constexpr auto lost = static_cast<std::uint32_t>(DIERR_INPUTLOST);
    for (const auto device : {keyboard, second_keyboard, mouse}) {
        check(read_events(device, 1, records, 0) == lost && guest.get(count_field) == 1,
              "Buffered foreground acquisition did not report input loss");
    }
    dispatch(22, WM_ACTIVATEAPP, 1, 0);
    for (const auto device : {keyboard, second_keyboard, mouse}) {
        check(guest.method(device, 7, {}) == DI_OK, "Buffered foreground device could not reacquire");
    }
    pending(keyboard, DIGDD_PEEK, DI_OK, 0);
    pending(mouse, DIGDD_PEEK, DI_OK, 0);
    dispatch(22, WM_LBUTTONDOWN, 0, 0);
    pending(mouse, 0, DI_OK, 1);
    pending(mouse, DIGDD_PEEK, DI_OK, 0);

    dispatch(23, WM_KEYDOWN, 'A', 0x001e0001);
    check(guest.method(keyboard, 8, {}) == DI_OK, "Could not unacquire the buffered keyboard");
    dispatch(24, WM_KEYUP, 'A', 0xc01e0001);
    check(read_events(keyboard, 1, records, 0) == static_cast<std::uint32_t>(DIERR_NOTACQUIRED) &&
          guest.get(count_field) == 1, "An unacquired buffered read did not fail without modifying count");
    pending(second_keyboard, 0, DI_OK, 2);
    check(guest.method(keyboard, 7, {}) == DI_OK, "Could not reacquire the buffered keyboard");
    pending(keyboard, DIGDD_PEEK, DI_OK, 0);
}

struct InputTrace final : Win32Trace {
    bool playback() const noexcept override { return replay; }

    TraceResult observe(std::string_view api, std::span<const std::uint32_t> args,
                        const std::function<TraceResult()>& live) override {
        if (!replay) {
            auto result = live();
            entries.push_back({std::string(api), {args.begin(), args.end()}, result});
            return result;
        }
        const auto& entry = entries.at(cursor++);
        check(api == entry.api && std::ranges::equal(args, entry.args), "Input trace playback sequence differs");
        return entry.result;
    }

    struct Entry {
        std::string api;
        std::vector<std::uint32_t> args;
        TraceResult result;
    };
    std::vector<Entry> entries;
    std::size_t cursor{};
    bool replay{};
};

void directinput_device_info() {
    Fixture guest(true, {}, [] { return std::optional{Win32GamepadState{}}; });
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK,
          "Could not create DirectInput for identity queries");
    const auto input = guest.get(out);
    struct ExpectedDevice {
        const GUID* guid;
        std::uint32_t type;
        std::string_view name;
        std::uint32_t axes, buttons, povs;
    };
    constexpr std::array devices{
        ExpectedDevice{&GUID_SysKeyboard, DI8DEVTYPE_KEYBOARD, "System Keyboard", 0, 256, 0},
        ExpectedDevice{&GUID_SysMouse, DI8DEVTYPE_MOUSE, "System Mouse", 3, 5, 0},
        ExpectedDevice{&win32_gamepad_instance, DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8),
                       "Virtual XInput Gamepad", 5, 10, 1},
    };
    constexpr auto memory_end = Fixture::memory_base + Fixture::memory_size;
    constexpr auto data = Fixture::data + 0x181;
    constexpr std::uint32_t sentinel = 0x7d6c5b4a;
    for (const auto& device : devices) {
        guest.copy(format, std::span(device.guid, 1));
        check(guest.method(input, 5, {format}) == DI_OK, "GetDeviceStatus rejected a registered virtual input device");
        check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not open the expected virtual input device");
        const auto object = guest.get(out);
        for (const std::uint32_t size : {560u, 580u}) {
            guest.put(data - 4, sentinel);
            guest.put(data, size);
            guest.put(data + size, sentinel);
            check(guest.method(object, 15, {data}) == DI_OK && guest.get(data) == size &&
                  guest.get<GUID>(data + 4) == *device.guid && guest.get<GUID>(data + 20) == *device.guid &&
                  guest.get(data + 36) == device.type && guest.get(data - 4) == sentinel &&
                  guest.get(data + size) == sentinel, "GetDeviceInfo wrote an invalid ANSI identity or exceeded its buffer");
            for (const auto name : {data + 40, data + 300}) {
                for (std::uint32_t index = 0; index < device.name.size(); ++index) {
                    check(guest.byte(name + index) == static_cast<unsigned char>(device.name[index]),
                          "GetDeviceInfo wrote an unexpected device name");
                }
                check(guest.byte(name + static_cast<std::uint32_t>(device.name.size())) == 0 && guest.byte(name + 259) == 0,
                      "GetDeviceInfo wrote an unterminated ANSI device name");
            }
            if (size == 580) {
                check(guest.get<GUID>(data + 560) == GUID{} && guest.get(data + 576) == 0,
                      "GetDeviceInfo advertised unsupported force-feedback driver or HID metadata");
            }
        }
        for (const std::uint32_t size : {24u, 44u}) {
            const auto caps = memory_end - size;
            guest.put(caps, size);
            check(guest.method(object, 3, {caps}) == DI_OK && guest.get(caps) == size &&
                  (guest.get(caps + 4) & (DIDC_ATTACHED | DIDC_EMULATED)) == (DIDC_ATTACHED | DIDC_EMULATED) &&
                  guest.get(caps + 8) == device.type && guest.get(caps + 12) == device.axes &&
                  guest.get(caps + 16) == device.buttons && guest.get(caps + 20) == device.povs,
                  "GetCapabilities wrote an invalid result at the guest memory boundary");
        }
        for (const auto [slot, valid_size] : {std::pair{3u, 44u}, std::pair{15u, 580u}}) {
            guest.put(data, valid_size - 1);
            guest.put(data + 4, sentinel);
            check(guest.method(object, slot, {data}) == static_cast<std::uint32_t>(DIERR_INVALIDPARAM) &&
                  guest.get(data + 4) == sentinel, "DirectInput changed an invalid-size output buffer");
            guest.put(memory_end - 4, valid_size);
            check(guest.method(object, slot, {memory_end - 4}) == static_cast<std::uint32_t>(E_POINTER) &&
                  guest.get(memory_end - 4) == valid_size &&
                  guest.method(object, slot, {0}) == static_cast<std::uint32_t>(E_POINTER),
                  "DirectInput accepted an unmapped guest output buffer");
        }
        check(guest.method(object, 2, {}) == 0, "Could not release a DirectInput device after identity queries");
    }
    constexpr GUID unknown{0x3e6939e2, 0x31c3, 0x41b4, {0x84, 0x46, 0x93, 0xf9, 0x45, 0x00, 0xb1, 0x80}};
    for (const auto* guid : {&GUID_NULL, &unknown}) {
        guest.copy(format, std::span(guid, 1));
        check(guest.method(input, 5, {format}) == static_cast<std::uint32_t>(DIERR_DEVICENOTREG),
              "GetDeviceStatus returned the wrong result for an unregistered GUID");
    }
    check(guest.method(input, 2, {}) == 0, "Could not release DirectInput after identity queries");
    std::puts("PASS: DirectInput registration status, ANSI device identity, capability sizes and guest output bounds");
}

void directinput_device_properties() {
    Fixture guest(true, {}, [] { return std::optional{Win32GamepadState{}}; });
    const auto hwnd = guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK,
          "Could not create DirectInput for axis property queries");
    const auto input = guest.get(out);
    const auto open = [&](const GUID& guid) {
        guest.copy(format, std::span(&guid, 1));
        check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not create an axis property fixture device");
        return guest.get(out);
    };
    const auto keyboard = open(GUID_SysKeyboard);
    const auto mouse = open(GUID_SysMouse);
    const auto gamepad = open(win32_gamepad_instance);
    constexpr auto property = Fixture::data + 0x140;
    constexpr auto selector = 2u; // 32-bit DIPROP_AXISMODE special GUID reference.
    constexpr auto sentinel = 0x7d6c5b4au;
    guest.put(property, 20);
    guest.put(property + 4, 16);
    guest.put(property + 8, 0);
    guest.put(property + 12, DIPH_DEVICE);
    guest.put(property + 20, sentinel);
    const auto expect_mode = [&](std::uint32_t device, std::uint32_t mode) {
        guest.put(property + 16, sentinel);
        check(guest.method(device, 5, {selector, property}) == DI_OK && guest.get(property + 16) == mode &&
              guest.get(property + 20) == sentinel, "Axis mode query reported the wrong value or overwrote adjacent memory");
    };
    for (const auto device : {keyboard, mouse, gamepad}) { expect_mode(device, DIPROPAXISMODE_ABS); }
    configure_device(guest, keyboard, 256, hwnd);
    configure_device(guest, mouse, 20, hwnd);
    expect_mode(keyboard, DIPROPAXISMODE_REL);
    expect_mode(mouse, DIPROPAXISMODE_REL);

    constexpr auto gain_property = 7u; // 32-bit DIPROP_FFGAIN special GUID reference.
    const auto expect_gain = [&](std::uint32_t device, std::uint32_t gain) {
        guest.put(property + 16, sentinel);
        check(guest.method(device, 5, {gain_property, property}) == DI_OK && guest.get(property + 16) == gain &&
              guest.get(property + 20) == sentinel, "Input gain query returned the wrong value or overwrote adjacent memory");
    };
    for (const auto device : {keyboard, mouse, gamepad}) { expect_gain(device, DI_FFNOMINALMAX); }
    guest.put(property + 16, 2500);
    check(guest.method(keyboard, 6, {gain_property, property}) == DI_OK, "An acquired keyboard rejected nominal gain");
    guest.put(property + 16, 0xffff);
    check(guest.method(mouse, 6, {gain_property, property}) == DI_OK, "An acquired mouse rejected maximum native gain");
    expect_gain(keyboard, 2500);
    expect_gain(mouse, 0xffff);
    expect_gain(gamepad, DI_FFNOMINALMAX);
    guest.put(property + 16, 0x10000);
    check(guest.method(mouse, 6, {gain_property, property}) == static_cast<std::uint32_t>(DIERR_INVALIDPARAM),
          "The mouse accepted gain above the native limit");
    expect_gain(mouse, 0xffff);
    guest.put(property + 16, 0);
    check(guest.method(mouse, 6, {gain_property, property}) == DI_OK, "The mouse rejected zero gain");
    expect_gain(mouse, 0);
    guest.put(property + 8, 1);
    guest.put(property + 16, sentinel);
    check(guest.method(mouse, 5, {gain_property, property}) == static_cast<std::uint32_t>(DIERR_INVALIDPARAM) &&
          guest.get(property + 16) == sentinel, "An invalid device gain header modified guest output");
    guest.put(property + 8, 0);

    guest.put(property + 16, DIPROPAXISMODE_ABS);
    check(guest.method(keyboard, 6, {selector, property}) == static_cast<std::uint32_t>(DIERR_ACQUIRED),
          "An acquired keyboard accepted an axis mode write");
    check(guest.method(keyboard, 8, {}) == DI_OK && guest.method(mouse, 8, {}) == DI_OK,
          "Could not unacquire the axis property fixture devices");
    check(guest.method(keyboard, 6, {selector, property}) == DI_PROPNOEFFECT,
          "Keyboard mode switch did not report an axis-free device");
    expect_mode(keyboard, DIPROPAXISMODE_ABS);
    check(guest.method(mouse, 6, {selector, property}) == static_cast<std::uint32_t>(DIERR_INVALIDPARAM),
          "The relative virtual mouse accepted an unimplemented absolute mode");
    expect_mode(mouse, DIPROPAXISMODE_REL);
    guest.put(property + 16, DIPROPAXISMODE_REL);
    check(guest.method(gamepad, 6, {selector, property}) == static_cast<std::uint32_t>(DIERR_INVALIDPARAM),
          "The absolute virtual gamepad accepted an unimplemented relative mode");
    expect_mode(gamepad, DIPROPAXISMODE_ABS);
    guest.put(property + 12, DIPH_BYOFFSET);
    guest.put(property + 16, sentinel);
    check(guest.method(mouse, 5, {selector, property}) == static_cast<std::uint32_t>(DIERR_INVALIDPARAM) &&
          guest.get(property + 16) == sentinel, "Invalid axis property selection modified guest output");
    for (const auto device : {keyboard, mouse, gamepad, input}) {
        check(guest.method(device, 2, {}) == 0, "Could not release an axis property fixture device");
    }
    std::puts("PASS: DirectInput device axis modes, acquisition guards and validated guest queries");
    std::puts("PASS: DirectInput per-device gain, acquired writes and native range checks");
}

void directinput_enumeration_inventory() {
    std::optional<Win32GamepadState> pad;
    std::uint32_t polls{};
    Fixture guest(true, {}, [&] {
        ++polls;
        return pad;
    });
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "Could not open enumeration factory");
    const auto input = guest.get(out);
    const auto validate = [](const Win32InputEnumeration& plan, std::initializer_list<GUID> expected) {
        check(plan.status == DI_OK && plan.count == expected.size(), "Unexpected synthetic input inventory");
        std::size_t index{};
        for (const auto& guid : expected) {
            DIDEVICEINSTANCEA instance{};
            std::memcpy(&instance, plan.devices[index++].data(), sizeof(instance));
            check(instance.dwSize == sizeof(instance) && instance.guidInstance == guid &&
                      instance.guidProduct == guid && instance.tszInstanceName[0],
                  "Enumeration published an incorrect device identity");
        }
    };
    validate(guest.plan_input_enumeration(input, DI8DEVCLASS_ALL, DIEDFL_ALLDEVICES),
             {GUID_SysKeyboard, GUID_SysMouse, win32_gamepad_instance});
    validate(guest.plan_input_enumeration(input, DI8DEVTYPE_MOUSE, DIEDFL_ATTACHEDONLY), {GUID_SysMouse});
    validate(guest.plan_input_enumeration(input, DI8DEVCLASS_GAMECTRL, DIEDFL_FORCEFEEDBACK), {});
    check(polls == 0, "Enumeration probed attachment for an installed inventory or an unrelated device class");
    validate(guest.plan_input_enumeration(input, DI8DEVCLASS_ALL, DIEDFL_ATTACHEDONLY), {GUID_SysKeyboard, GUID_SysMouse});
    pad = Win32GamepadState{};
    validate(guest.plan_input_enumeration(input, DI8DEVTYPE_GAMEPAD, DIEDFL_ATTACHEDONLY), {win32_gamepad_instance});
    pad.reset();
    validate(guest.plan_input_enumeration(input, DI8DEVCLASS_GAMECTRL, DIEDFL_ATTACHEDONLY), {});
    check(polls == 3 && guest.method(input, 2, {}) == 0, "Attachment was not sampled once per relevant enumeration");
    std::puts("PASS: DirectInput virtual enumeration and injected attachment filters");
}

void directinput_gamepad(Fixture& guest, std::optional<Win32GamepadState>& source) {
    const auto hwnd = guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "Could not create gamepad DirectInput");
    const auto input = guest.get(out);
    guest.copy(format, std::span(&win32_gamepad_instance, 1));
    check(guest.method(input, 5, {format}) == DI_OK && guest.method(input, 3, {format, out, 0}) == DI_OK,
          "The known gamepad instance could not be opened");
    const auto gamepad = guest.get(out);
    constexpr auto caps = Fixture::data + 0x2a0;
    guest.put(caps, 44);
    check(guest.method(gamepad, 3, {caps}) == DI_OK &&
          (guest.get(caps + 8) & 0xff) == DI8DEVTYPE_GAMEPAD && guest.get(caps + 12) == 5 &&
          guest.get(caps + 16) == 10 && guest.get(caps + 20) == 1, "Unexpected virtual gamepad capabilities");
    check(guest.method(gamepad, 13, {hwnd, DISCL_NONEXCLUSIVE | DISCL_FOREGROUND}) == DI_OK,
          "Could not set gamepad cooperative mode");

    constexpr auto entries = Fixture::data + 0x400;
    constexpr auto output = Fixture::data + 0x181;
    constexpr std::uint32_t sentinel = 0x5483f19e;
    for (const auto bytes : {80u, 272u}) {
        unsigned objects = 0;
        const auto add_object = [&](std::uint32_t offset, std::uint32_t type) {
            const auto address = entries + 16 * objects++;
            guest.put(address + 4, offset);
            guest.put(address + 8, type);
        };
        for (unsigned offset = 0; offset < 48; offset += 4) {
            add_object(offset, offset < 32 ? DIDFT_ABSAXIS : DIDFT_POV);
        }
        const auto button_end = bytes == 80 ? 80u : 176u;
        for (unsigned offset = 48; offset < button_end; ++offset) {
            add_object(offset, DIDFT_PSHBUTTON);
        }
        for (unsigned offset = button_end; offset < bytes; offset += 4) {
            add_object(offset, DIDFT_ABSAXIS);
        }
        guest.put(desc, 24);
        guest.put(desc + 4, 16);
        guest.put(desc + 8, DIDF_ABSAXIS);
        guest.put(desc + 12, bytes);
        guest.put(desc + 16, objects);
        guest.put(desc + 20, entries);
        guest.put(entries + 4, 1);
        check(guest.method(gamepad, 11, {desc}) == static_cast<std::uint32_t>(DIERR_INVALIDPARAM),
              "A gamepad format accepted a misaligned axis");
        guest.put(entries + 4, 0);
        check(guest.method(gamepad, 11, {desc}) == DI_OK &&
              guest.method(gamepad, 9, {bytes, output}) == static_cast<std::uint32_t>(DIERR_NOTACQUIRED) &&
              guest.method(gamepad, 7, {}) == DI_OK, "Could not configure and acquire the gamepad");

        source = Win32GamepadState{-32768, 32767, 32767, -32768, 255, 0,
                                   XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_START |
                                   XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_RIGHT};
        guest.put(output - 4, sentinel);
        guest.put(output + bytes, sentinel);
        check(guest.method(gamepad, 25, {}) == DI_NOEFFECT && guest.method(gamepad, 9, {bytes, output}) == DI_OK,
              "Gamepad state polling failed");
        constexpr std::array axes{0u, 0u, 65535u, 65535u, 65535u, 0u, 0u, 0u};
        for (unsigned index = 0; index < axes.size(); ++index) {
            check(guest.get(output + 4 * index) == axes[index], "Gamepad axis mapping differs");
        }
        check(guest.get(output + 32) == 4500 && guest.get(output + 36) == INFINITE &&
              guest.get(output + 40) == INFINITE && guest.get(output + 44) == INFINITE,
              "Gamepad diagonal POV or unused hats differ");
        for (unsigned index = 48; index < bytes; ++index) {
            const auto pressed = index == 48 || index == 53 || index == 55;
            check(guest.byte(output + index) == (pressed ? 0x80u : 0u), "Gamepad buttons or unsupported fields differ");
        }
        check(guest.get(output - 4) == sentinel && guest.get(output + bytes) == sentinel,
              "Gamepad poll overwrote guest buffer guards");

        source = Win32GamepadState{.right_trigger = 255};
        check(guest.method(gamepad, 9, {bytes, output}) == DI_OK &&
              guest.get(output + 8) == 0 && guest.get(output + 32) == INFINITE && guest.byte(output + 48) == 0,
              "Updated gamepad did not release its inputs or map the other trigger");
        source.reset();
        guest.put(output, sentinel);
        check(guest.method(gamepad, 9, {bytes, output}) == static_cast<std::uint32_t>(DIERR_INPUTLOST) &&
              guest.get(output) == sentinel, "Disconnected gamepad changed guest state");
        check(guest.method(gamepad, 8, {}) == DI_OK, "Could not unacquire the gamepad");
    }
}

void replay_gamepad() {
    Fixture headless_without_gamepad;
    headless_without_gamepad.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(headless_without_gamepad.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK,
          "Could not create headless DirectInput without a gamepad source");
    const auto no_gamepad = headless_without_gamepad.get(out);
    headless_without_gamepad.copy(format, std::span(&win32_gamepad_instance, 1));
    check(headless_without_gamepad.method(no_gamepad, 5, {format}) == static_cast<std::uint32_t>(DIERR_DEVICENOTREG),
          "GetDeviceStatus reported a gamepad without a registered input source");
    check(headless_without_gamepad.method(no_gamepad, 3, {format, out, 0}) ==
          static_cast<std::uint32_t>(DIERR_DEVICENOTREG) && !headless_without_gamepad.get(out),
          "Headless mode exposed a gamepad without an injected source");

    InputTrace trace;
    unsigned polls = 0;
    std::optional<Win32GamepadState> source;
    Fixture recording(true, {.trace = &trace}, [&] {
        ++polls;
        return source;
    });
    directinput_gamepad(recording, source);
    check(polls == 6 && trace.entries.size() == 8, "Unexpected number of gamepad polls or recorded reads");
    trace.replay = true;
    Fixture playback(true, {.trace = &trace}, []() -> std::optional<Win32GamepadState> {
        throw std::runtime_error("Gamepad replay polled the live controller");
    });
    directinput_gamepad(playback, source);
    check(trace.cursor == trace.entries.size(), "Gamepad replay did not consume all recorded polls");
    std::puts("PASS: DirectInput gamepad axes, buttons, POV, disconnect, 80/272-byte layouts and replay");
}

void custom_gamepad(Fixture& guest, std::optional<Win32GamepadState>& source, std::uint32_t packet_bytes) {
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "Could not create custom DirectInput");
    const auto input = guest.get(out);
    guest.copy(format, std::span(&win32_gamepad_instance, 1));
    check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not open the gamepad for custom mapping");
    const auto gamepad = guest.get(out);
    constexpr auto entries = Fixture::data + 0x400;
    constexpr auto output = Fixture::data + 0x181;
    constexpr auto events = Fixture::data + 0x270;
    constexpr auto count_field = Fixture::data + 0x2e1;
    constexpr auto property = Fixture::data + 0x140;
    constexpr auto guid_area = Fixture::data + 0x600;
    constexpr auto optional = 0x80000000u;
    constexpr auto invalid = static_cast<std::uint32_t>(DIERR_INVALIDPARAM);
    constexpr std::uint32_t sentinel = 0x7a9ce231;
    struct Mapping {
        const GUID* guid;
        std::uint32_t offset;
        std::uint32_t type;
        std::uint32_t aspect{};
    };
    const std::array mappings{
        Mapping{&GUID_Button, 7, DIDFT_BUTTON | DIDFT_MAKEINSTANCE(1)},
        Mapping{&GUID_POV, 8, DIDFT_POV | DIDFT_ANYINSTANCE},
        Mapping{&GUID_XAxis, 12, DIDFT_AXIS | DIDFT_ANYINSTANCE},
        Mapping{&GUID_RyAxis, 16, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(4)},
        Mapping{nullptr, 2, DIDFT_BUTTON | DIDFT_ANYINSTANCE},
        Mapping{&GUID_RzAxis, 20, DIDFT_AXIS | DIDFT_ANYINSTANCE | optional},
        Mapping{&GUID_POV, 24, DIDFT_POV | DIDFT_MAKEINSTANCE(1) | optional},
        // Extended joystick descriptors can share a position with an unavailable motion aspect.
        Mapping{&GUID_XAxis, 12, DIDFT_AXIS | DIDFT_ANYINSTANCE | optional, DIDOI_ASPECTVELOCITY},
    };
    for (unsigned index = 0; index < mappings.size(); ++index) {
        const auto wire = entries + 16 * index;
        const auto& mapping = mappings[index];
        const auto guest_guid = mapping.guid ? guid_area + 16 * index : 0;
        if (mapping.guid) { guest.copy(guest_guid, std::span(mapping.guid, 1)); }
        guest.put(wire, guest_guid);
        guest.put(wire + 4, mapping.offset);
        guest.put(wire + 8, mapping.type);
        guest.put(wire + 12, mapping.aspect);
    }
    guest.put(desc, 24);
    guest.put(desc + 4, 16);
    guest.put(desc + 8, DIDF_ABSAXIS);
    guest.put(desc + 12, packet_bytes);
    guest.put(desc + 16, static_cast<std::uint32_t>(mappings.size()));
    guest.put(desc + 20, entries);
    check(guest.method(gamepad, 11, {desc}) == DI_OK, "Custom GUID and instance format was rejected");

    const auto reject_change = [&](std::uint32_t address, std::uint32_t value, std::uint32_t result) {
        const auto saved = guest.get(address);
        guest.put(address, value);
        check(guest.method(gamepad, 11, {desc}) == result, "Malformed custom gamepad format was accepted");
        guest.put(address, saved);
    };
    reject_change(entries + 4, 9, invalid); // Byte button overlaps a DWORD POV field.
    reject_change(entries + 2 * 16 + 4, 13, invalid);
    reject_change(entries + 2 * 16 + 4, packet_bytes, invalid);
    reject_change(entries + 2 * 16, 0xfffffff0u, static_cast<std::uint32_t>(E_POINTER));
    reject_change(entries + 4 * 16 + 8, DIDFT_BUTTON | DIDFT_MAKEINSTANCE(1), invalid);
    reject_change(entries + 5 * 16 + 8, DIDFT_AXIS | DIDFT_ANYINSTANCE, invalid);
    reject_change(desc + 12, packet_bytes + 1, invalid);
    reject_change(desc + 12, 1028, invalid);

    guest.put(property, 20);
    guest.put(property + 4, 16);
    guest.put(property + 12, DIPH_DEVICE);
    guest.put(property + 16, 12);
    check(guest.method(gamepad, 6, {1, property}) == DI_OK && guest.method(gamepad, 7, {}) == DI_OK &&
          guest.method(gamepad, 11, {desc}) == static_cast<std::uint32_t>(DIERR_ACQUIRED),
          "Custom gamepad did not preserve the acquired format");
    source = Win32GamepadState{};
    check(guest.method(gamepad, 25, {}) == DI_OK, "Initial custom gamepad Poll failed");
    source = Win32GamepadState{.left_x = 1200, .right_y = -32768, .buttons = XINPUT_GAMEPAD_B |
                               XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_DOWN};
    guest.put(output - 4, sentinel);
    guest.put(output + packet_bytes, sentinel);
    check(guest.method(gamepad, 9, {packet_bytes + 4, output}) == invalid &&
          guest.get(output + packet_bytes) == sentinel, "Mismatched custom state size touched the guard");
    check(guest.method(gamepad, 9, {packet_bytes, output}) == DI_OK &&
          guest.byte(output + 2) == 0 && guest.byte(output + 7) == 0x80 &&
          guest.get(output + 8) == 22500 && guest.get(output + 12) == 33968 && guest.get(output + 16) == 65535 &&
          guest.get(output + 20) == 0 && guest.get(output + 24) == INFINITE &&
          guest.get(output - 4) == sentinel && guest.get(output + packet_bytes) == sentinel,
          "Custom state lost its original offsets, neutral placeholders, or guest buffer guards");
    check(guest.method(gamepad, 25, {}) == DI_OK, "Custom gamepad change Poll failed");
    guest.put(count_field, 8);
    guest.put(events + 80, sentinel);
    check(guest.method(gamepad, 10, {20, events, count_field, 0}) == DI_OK && guest.get(count_field) == 4 &&
          guest.get(events + 80) == sentinel, "Custom buffered events changed the output size");
    constexpr std::array offsets{12u, 16u, 8u, 7u};
    constexpr std::array values{33968u, 65535u, 22500u, 0x80u};
    for (unsigned index = 0; index < offsets.size(); ++index) {
        const auto event = events + 20 * index;
        check(guest.get(event) == offsets[index] && guest.get(event + 4) == values[index],
              "Custom buffered event did not use its configured guest offset");
    }
}

void replay_custom_gamepad() {
    for (const auto size : {28u, 80u}) {
        InputTrace trace;
        std::optional<Win32GamepadState> source;
        Fixture recording(true, {.trace = &trace}, [&] { return source; });
        custom_gamepad(recording, source, size);
        trace.replay = true;
        Fixture playback(true, {.trace = &trace}, []() -> std::optional<Win32GamepadState> {
            throw std::runtime_error("Custom gamepad replay polled the live provider");
        });
        custom_gamepad(playback, source, size);
        check(trace.cursor == trace.entries.size(), "Custom gamepad replay did not consume its trace");
    }
    std::puts("PASS: validated custom gamepad format, remapped state and buffered events, replay");
}

void buffered_gamepad(Fixture& guest, std::optional<Win32GamepadState>& source) {
    const auto hwnd = guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "Could not create buffered DirectInput");
    const auto input = guest.get(out);
    const auto create = [&](const GUID& id) {
        guest.copy(format, std::span(&id, 1));
        check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not create a device for gamepad buffering");
        return guest.get(out);
    };
    const auto gamepad = create(win32_gamepad_instance);
    const auto keyboard = create(GUID_SysKeyboard);
    configure_device(guest, keyboard, 256, hwnd);
    check(guest.method(keyboard, 8, {}) == DI_OK, "Could not prepare the keyboard buffer");

    // Only these mapped controls may enter the gamepad buffer.
    struct ObjectFormat {
        std::uint32_t offset;
        std::uint32_t type;
    };
    constexpr std::array objects{
        ObjectFormat{0, DIDFT_ABSAXIS}, ObjectFormat{32, DIDFT_POV},
        ObjectFormat{48, DIDFT_PSHBUTTON}, ObjectFormat{49, DIDFT_PSHBUTTON},
    };
    constexpr auto entries = Fixture::data + 0x400;
    for (unsigned index = 0; index < objects.size(); ++index) {
        guest.put(entries + 16 * index + 4, objects[index].offset);
        guest.put(entries + 16 * index + 8, objects[index].type);
    }
    guest.put(desc, 24);
    guest.put(desc + 4, 16);
    guest.put(desc + 8, DIDF_ABSAXIS);
    guest.put(desc + 12, 80);
    guest.put(desc + 16, static_cast<std::uint32_t>(objects.size()));
    guest.put(desc + 20, entries);
    check(guest.method(gamepad, 11, {desc}) == DI_OK, "Could not configure buffered gamepad controls");
    constexpr auto caps = Fixture::data + 0x2a0;
    guest.put(caps, 44);
    check(guest.method(gamepad, 3, {caps}) == DI_OK && (guest.get(caps + 4) & DIDC_POLLEDDATAFORMAT),
          "Buffered gamepad did not advertise polling");

    constexpr auto property = Fixture::data + 0x140;
    guest.put(property, 20);
    guest.put(property + 4, 16);
    guest.put(property + 8, 0);
    guest.put(property + 12, DIPH_DEVICE);
    guest.put(property + 16, 4);
    for (const auto device : {gamepad, keyboard}) {
        check(guest.method(device, 6, {1, property}) == DI_OK && guest.method(device, 7, {}) == DI_OK,
              "Could not configure and acquire a buffered input device");
    }
    constexpr auto output = Fixture::data + 0x181;
    constexpr auto count_field = Fixture::data + 0x2e1;
    constexpr std::uint32_t sentinel = 0x2abcf031;
    const auto read = [&](std::uint32_t device, std::uint32_t requested, std::uint32_t destination,
                          std::uint32_t flags, std::uint32_t stride = 20) {
        guest.put(count_field, requested);
        return guest.method(device, 10, {stride, destination, count_field, flags});
    };
    const auto pending = [&](std::uint32_t status, unsigned expected) {
        check(read(gamepad, INFINITE, 0, DIGDD_PEEK) == status && guest.get(count_field) == expected,
              "Unexpected buffered gamepad count or overflow status");
    };
    const auto poll = [&] {
        check(guest.method(gamepad, 25, {}) == DI_OK, "Buffered gamepad Poll failed");
    };
    source = Win32GamepadState{};
    poll();
    pending(DI_OK, 0);
    source = Win32GamepadState{.left_x = 100, .right_trigger = 255, .buttons = XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_DPAD_UP};
    poll();
    poll();
    pending(DI_OK, 3);
    guest.put(output - 4, sentinel);
    guest.put(output, sentinel);
    guest.put(output + 60, sentinel);
    check(read(gamepad, 8, output, DIGDD_PEEK) == DI_OK && guest.get(count_field) == 3 &&
          guest.get(output - 4) == sentinel && guest.get(output + 60) == sentinel,
          "Buffered gamepad wrote past the actual returned events");
    constexpr std::array offsets{0u, 32u, 48u};
    constexpr std::array values{32868u, 0u, 0x80u};
    const auto sequence = guest.get(output + 12);
    const auto time = guest.get(output + 8);
    for (unsigned index = 0; index < offsets.size(); ++index) {
        const auto address = output + index * 20;
        check(guest.get(address) == offsets[index] && guest.get(address + 4) == values[index] &&
              guest.get(address + 8) == time && guest.get(address + 12) == sequence,
              "Buffered gamepad controls changed order, timestamp, sequence, or value");
    }
    source = Win32GamepadState{.left_x = 200, .buttons = XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_DPAD_LEFT};
    poll();
    pending(DI_BUFFEROVERFLOW, 3);

    post(guest, hwnd, WM_KEYDOWN, 'A', 0x001e0001);
    check(read(keyboard, 1, output, 0) == DI_OK && guest.get(count_field) == 1 &&
          guest.get(output) == DIK_A && guest.get(output + 12) > sequence,
          "Interleaved keyboard buffer did not preserve the shared sequence");
    check(read(gamepad, 1, output, 0) == DI_BUFFEROVERFLOW && guest.get(output) == 0 &&
          guest.get(output + 4) == values[0], "Overflow or PEEK lost the oldest gamepad event");
    guest.put(output + 32, sentinel);
    check(read(gamepad, 2, output, 0, 16) == DI_OK && guest.get(count_field) == 2 &&
          guest.get(output) == 32 && guest.get(output + 16) == 48 && guest.get(output + 32) == sentinel,
          "Legacy buffered gamepad records were truncated or out of order");
    poll();
    pending(DI_OK, 0);

    source->buttons = XINPUT_GAMEPAD_DPAD_LEFT;
    poll();
    pending(DI_OK, 1);
    source.reset();
    constexpr auto lost = static_cast<std::uint32_t>(DIERR_INPUTLOST);
    check(guest.method(gamepad, 25, {}) == lost && read(gamepad, 5, output, 0) == lost &&
          guest.get(count_field) == 5, "Disconnect did not invalidate the buffered gamepad");
    source = Win32GamepadState{.buttons = XINPUT_GAMEPAD_A};
    poll();
    pending(DI_OK, 0);
    check(guest.method(gamepad, 8, {}) == DI_OK, "Could not unacquire buffered gamepad");
    constexpr auto no_acquire = static_cast<std::uint32_t>(DIERR_NOTACQUIRED);
    check(guest.method(gamepad, 25, {}) == no_acquire && read(gamepad, 1, output, 0) == no_acquire,
          "Unacquired gamepad exposed buffered input");
}

void select_xinput_slots() {
    std::array<std::optional<Win32GamepadState>, XUSER_MAX_COUNT> slots{};
    std::vector<std::uint32_t> reads;
    Fixture guest(true, {}, {}, [&](std::uint32_t slot) {
        reads.push_back(slot);
        return slots.at(slot);
    });
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "Could not create slot test input");
    const auto input = guest.get(out);
    check(guest.plan_input_enumeration(input, DI8DEVCLASS_GAMECTRL, DIEDFL_ATTACHEDONLY).count == 0 &&
              reads == std::vector<std::uint32_t>{0, 1, 2, 3},
          "An empty XInput inventory did not check all four slots");
    slots[3] = Win32GamepadState{.buttons = XINPUT_GAMEPAD_A};
    const auto attached = guest.plan_input_enumeration(input, DI8DEVCLASS_GAMECTRL, DIEDFL_ATTACHEDONLY);
    check(attached.status == DI_OK && attached.count == 1, "Slot 3 did not attach the virtual gamepad");
    DIDEVICEINSTANCEA instance{};
    std::memcpy(&instance, attached.devices[0].data(), sizeof(instance));
    check(instance.guidInstance == win32_gamepad_instance, "Host slot changed the virtual gamepad identity");

    constexpr auto entries = Fixture::data + 0x400;
    guest.put(entries + 4, 48);
    guest.put(entries + 8, DIDFT_PSHBUTTON);
    guest.put(desc, 24);
    guest.put(desc + 4, 16);
    guest.put(desc + 8, DIDF_ABSAXIS);
    guest.put(desc + 12, 80);
    guest.put(desc + 16, 1);
    guest.put(desc + 20, entries);
    constexpr auto property = Fixture::data + 0x600;
    guest.put(property, 20);
    guest.put(property + 4, 16);
    guest.put(property + 16, 4);
    const auto create = [&] {
        guest.copy(format, std::span(&win32_gamepad_instance, 1));
        check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not create the virtual slot gamepad");
        const auto device = guest.get(out);
        check(guest.method(device, 11, {desc}) == DI_OK && guest.method(device, 6, {1, property}) == DI_OK &&
                  guest.method(device, 7, {}) == DI_OK,
              "Could not configure the virtual slot gamepad");
        return device;
    };
    const auto first = create();
    const auto second = create();
    constexpr auto packet = Fixture::data + 0x700;
    constexpr auto count = Fixture::data + 0x800;
    constexpr auto event = count + 4;
    const auto lost = static_cast<std::uint32_t>(DIERR_INPUTLOST);
    const auto read_data = [&](std::uint32_t device, std::uint32_t flags = 0) {
        guest.put(count, 1);
        return guest.method(device, 10, {20, event, count, flags});
    };
    reads.clear();
    check(guest.method(first, 25, {}) == DI_OK && reads == std::vector<std::uint32_t>{0, 1, 2, 3} &&
              guest.method(second, 25, {}) == DI_OK,
          "Initial polling did not bind the first connected slot");
    slots[0] = Win32GamepadState{.buttons = XINPUT_GAMEPAD_A};
    slots[1] = Win32GamepadState{};
    slots[3] = Win32GamepadState{};
    reads.clear();
    check(guest.method(first, 25, {}) == DI_OK && guest.method(second, 25, {}) == DI_OK &&
              reads == std::vector<std::uint32_t>{3, 3} &&
              guest.method(first, 9, {80, packet}) == DI_OK && guest.get<std::uint8_t>(packet + 48) == 0,
          "A lower slot stole the still-connected controller");
    check(read_data(first, DIGDD_PEEK) == DI_OK && guest.get(count) == 1 &&
              read_data(second, DIGDD_PEEK) == DI_OK && guest.get(count) == 1,
          "The original controller did not queue an event for both guest devices");
    slots[3].reset();
    check(guest.plan_input_enumeration(input, DI8DEVCLASS_GAMECTRL, DIEDFL_ATTACHEDONLY).count == 1,
          "Attached-only enumeration lost the available replacement");
    reads.clear();
    guest.put(event, 0x12345678);
    check(guest.method(first, 25, {}) == lost && reads == std::vector<std::uint32_t>{3, 0} &&
              read_data(first) == lost && read_data(second) == lost && guest.get(count) == 1 &&
              guest.get(event) == 0x12345678 && guest.method(first, 25, {}) == DI_OK &&
              read_data(first) == DI_OK && guest.get(count) == 0 &&
              guest.method(first, 9, {80, packet}) == DI_OK && guest.get<std::uint8_t>(packet + 48) == 0x80,
          "Replacement did not report loss, discard both FIFOs, or select the lowest available slot");
    slots[0] = Win32GamepadState{};
    check(guest.method(first, 25, {}) == DI_OK && read_data(first) == DI_OK && guest.get(count) == 1 &&
              guest.get(event) == 48 && guest.get(event + 4) == 0 && guest.method(second, 25, {}) == DI_OK &&
              read_data(second) == DI_OK && guest.get(count) == 0,
          "A replacement did not establish independent baselines for both guest devices");
    slots.fill(std::nullopt);
    check(guest.method(first, 25, {}) == lost && guest.method(first, 25, {}) == lost,
          "Total controller removal did not keep the virtual device lost");
    slots[0] = Win32GamepadState{.buttons = XINPUT_GAMEPAD_A};
    check(guest.method(first, 25, {}) == DI_OK && read_data(first) == DI_OK && guest.get(count) == 0 &&
              guest.method(first, 9, {80, packet}) == DI_OK && guest.get<std::uint8_t>(packet + 48) == 0x80,
          "Reconnect in the same slot did not establish a fresh baseline");
    std::puts("PASS: XInput slot scan, sticky selection, replacement loss and FIFO reset");
}

void replay_buffered_gamepad() {
    InputTrace trace;
    std::optional<Win32GamepadState> source;
    Fixture recording(true, {.trace = &trace}, [&] { return source; });
    buffered_gamepad(recording, source);
    trace.replay = true;
    Fixture playback(true, {.trace = &trace}, []() -> std::optional<Win32GamepadState> {
        throw std::runtime_error("Buffered gamepad replay polled the live source");
    });
    buffered_gamepad(playback, source);
    check(trace.cursor == trace.entries.size(), "Buffered gamepad replay did not consume its recorded events");

    const auto event = std::ranges::find_if(trace.entries, [](const auto& entry) {
        return entry.api == "dinput8.dll!IDirectInputDevice8A::GetDeviceData" && entry.result.writes.size() == 2;
    });
    check(event != trace.entries.end(), "Buffered gamepad recording omitted event output");
    ++event->result.writes[1].address;
    trace.cursor = 0;
    Fixture altered(true, {.trace = &trace}, []() -> std::optional<Win32GamepadState> {
        throw std::runtime_error("Altered gamepad replay polled the live source");
    });
    bool rejected = false;
    try {
        buffered_gamepad(altered, source);
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()) != "Invalid buffered gamepad replay event output") {
            throw;
        }
        rejected = true;
    }
    check(rejected && altered.get(Fixture::data + 0x181) == 0x2abcf031 && altered.get(Fixture::data + 0x2e1) == 8,
          "A changed replay address wrote guest bytes or count before failing");
    std::puts("PASS: buffered gamepad controls, queue overflow, interleaving, disconnect and replay");
}

void replay_legacy_buffered_input() {
    InputTrace trace;
    trace.replay = true;
    Fixture guest(true, {.trace = &trace});
    const auto hwnd = guest.call("CreateWindowExA", {0, 1, 0, 0, 0, 0, 320, 200, 0, 0, 0, 0});
    guest.copy(format, std::span(&IID_IDirectInput8A, 1));
    check(guest.call("DirectInput8Create", {0, 0x800, format, out, 0}) == DI_OK, "Could not create legacy replay input");
    const auto input = guest.get(out);
    guest.copy(format, std::span(&GUID_SysKeyboard, 1));
    check(guest.method(input, 3, {format, out, 0}) == DI_OK, "Could not create legacy replay keyboard");
    const auto keyboard = guest.get(out);
    configure_device(guest, keyboard, 256, hwnd);
    constexpr auto data = Fixture::data + 0x181;
    constexpr auto count = Fixture::data + 0x2e1;
    constexpr std::uint32_t unsupported = static_cast<std::uint32_t>(E_NOTIMPL);
    constexpr std::uint32_t sentinel = 0x6abc70de;
    guest.put(count, 1);
    guest.put(data, sentinel);
    // A version 1 report from before buffering contains this result and no guest writes.
    trace.entries.push_back({"dinput8.dll!IDirectInputDevice8A::GetDeviceData", {keyboard, 20, data, count, 0},
                             {unsupported, 0x4321, {}}});
    check(guest.method(keyboard, 10, {20, data, count, 0}) == unsupported && trace.cursor == 1 &&
          guest.get(count) == 1 && guest.get(data) == sentinel, "Legacy GetDeviceData replay changed result or guest bytes");
    std::puts("PASS: legacy unsupported DirectInput buffered replay preserves result and guest memory");
}

void replay_buffered_input() {
    InputTrace trace;
    const auto recording_clock = std::make_shared<ManualWin32Clock>();
    Fixture recording(true, {.clock = recording_clock, .trace = &trace});
    buffered_input_devices(recording, recording_clock.get());
    check(!trace.entries.empty(), "Buffered input test did not record the source messages");
    trace.replay = true;
    const auto playback_clock = std::make_shared<ManualWin32Clock>(500ms);
    Fixture playback(true, {.clock = playback_clock, .trace = &trace});
    buffered_input_devices(playback, nullptr);
    check(trace.cursor == trace.entries.size() && playback_clock->elapsed() == 500ms,
          "Buffered input replay did not consume the recorded messages independently of the live clock");
    std::puts("PASS: DirectInput buffered keyboard and mouse, exclusive fallback, overflow, and timestamped replay");
}

void silent_wasapi() {
    Fixture guest(false);
    const auto buffer = make_sound(guest, 192000);
    check(guest.method(buffer, 12, {0, 0, DSBPLAY_LOOPING}) == DS_OK, "WASAPI default render endpoint could not start");
    for (int attempt = 0; attempt < 50; ++attempt) {
        std::this_thread::sleep_for(20ms);
        check(guest.method(buffer, 4, {out, out + 4}) == DS_OK, "WASAPI cursor query failed");
        if (guest.get(out) && guest.get(out + 4)) {
            check(guest.method(buffer, 18, {}) == DS_OK, "WASAPI playback could not stop");
            return;
        }
    }
    throw std::runtime_error("WASAPI did not retire rendered frames");
}

void silent_wasapi_underrun() {
    constexpr std::uint32_t frame_bytes = WasapiOutput::channels * sizeof(std::int16_t);
    PcmRing ring({WasapiOutput::sample_rate, WasapiOutput::channels, 16}, WasapiOutput::sample_rate * frame_bytes);
    ring.play(true);
    std::vector<float> mixed;
    std::uint64_t submitted{};
    std::uint64_t stall_at{};
    std::uint64_t first_resumed_position{};
    std::uint32_t callbacks{};
    std::uint32_t resumed{};
    bool finished{};
    std::promise<void> completion;
    auto result = completion.get_future();
    WasapiOutput output([&](std::span<std::int16_t> samples, std::uint32_t padding) {
        std::ranges::fill(samples, std::int16_t{});
        if (finished) { return; }
        try {
            ++callbacks;
            const auto retired = submitted - std::min<std::uint64_t>(submitted, padding);
            const auto previous = ring.played_bytes();
            ring.retire(retired);
            check(ring.played_bytes() >= previous && ring.played_bytes() == retired * frame_bytes &&
                  ring.play_cursor() == ring.played_bytes() % ring.size(), "WASAPI retirement rewound or skipped the PCM cursor");

            const auto frames = static_cast<std::uint32_t>(samples.size() / WasapiOutput::channels);
            if (stall_at) {
                if (++resumed == 1) {
                    // Only the stalled callback's packet can still be queued here.
                    check(retired >= stall_at, "WASAPI carried pre-stall frames across the underrun");
                    first_resumed_position = ring.played_bytes();
                }
            } else if (callbacks >= 3 && padding) {
                stall_at = submitted;
                const auto capacity = frames + padding;
                const auto buffer_time = std::chrono::ceil<std::chrono::milliseconds>(
                    std::chrono::duration<std::uint32_t, std::ratio<1, WasapiOutput::sample_rate>>(capacity));
                check(buffer_time < 1s, "WASAPI endpoint buffer is too long for the underrun diagnostic");
                std::this_thread::sleep_for(buffer_time + 100ms);
                std::printf("WASAPI stalled for %lld ms with %u queued frames in a %u-frame buffer\n",
                            static_cast<long long>((buffer_time + 100ms).count()), padding, capacity);
            }

            mixed.assign(samples.size(), 0.f);
            check(ring.mix(mixed, submitted) == frames, "WASAPI diagnostic did not submit a full packet");
            submitted += frames;
            if (resumed >= 4 && ring.played_bytes() > first_resumed_position) {
                std::printf("WASAPI resumed %u callbacks and retired %llu further PCM bytes\n", resumed,
                            static_cast<unsigned long long>(ring.played_bytes() - first_resumed_position));
                finished = true;
                completion.set_value();
            }
        } catch (...) {
            finished = true;
            completion.set_exception(std::current_exception());
        }
    });
    check(output.start(), "WASAPI default render endpoint could not start for the underrun diagnostic");
    check(result.wait_for(4s) == std::future_status::ready, "WASAPI did not resume after the render callback stall");
    result.get();
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--wasapi") {
            silent_wasapi();
            std::puts("PASS: silent WASAPI playback and cursor advancement");
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--wasapi-underrun") {
            silent_wasapi_underrun();
            std::puts("PASS: silent WASAPI underrun recovery and monotonic PCM cursor");
            return 0;
        }
        miles_redist_directory();
        miles_memory_hooks();
        miles_digital_driver();
        miles_shared_sample_pool();
        miles_pcm_wave_streams();
        miles_fast_2d_listeners();
        Fixture guest;
        sound_wrap(guest);
        Fixture waveform;
        wave_playback(waveform);
        wave_reset_fault_preserves_queue();
        wave_close_fault_preserves_headers();
        wave_completion_fault_preserves_headers();
        Fixture rejected;
        rejected_audio_packets(rejected);
        Fixture replacement;
        replacement_endpoint(replacement, false);
        Fixture new_default;
        replacement_endpoint(new_default, true);
        Fixture positions;
        wave_position_units(positions);
        input_transitions(guest);
        Fixture focus;
        alt_tab_input_focus(focus);
        Fixture input_bursts;
        seeded_input_bursts(input_bursts);
        replay_buffered_input();
        replay_legacy_buffered_input();
        directinput_device_info();
        directinput_device_properties();
        directinput_enumeration_inventory();
        replay_gamepad();
        replay_custom_gamepad();
        replay_buffered_gamepad();
        select_xinput_slots();
        check(guest.call("timeGetDevCaps", {out, 8}) == TIMERR_NOERROR && guest.get(out) <= guest.get(out + 4),
              "WinMM timer capability marshaling failed");
        std::puts("PASS: multimedia guest ABI, PCM wraparound, waveform position units and DirectInput transitions");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Multimedia test failed: %s\n", error.what());
        return 1;
    }
}
