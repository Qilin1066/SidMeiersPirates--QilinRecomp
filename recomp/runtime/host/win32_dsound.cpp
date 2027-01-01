// DirectSound as Bink uses it for a film's sound: buffers the program writes round and round while they play. Each is
// a voice of the mixer's. The device and its primary buffer take what they are given and change nothing: the mix is
// always 48 kHz stereo.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>

#include "clock.hpp"
#include "miles.hpp"
#include "miles_mixer.hpp"
#include "strf.hpp"
#include "winhost.hpp"

namespace qilin::host::win {
namespace {

constexpr uint32_t kInvalidParameter = 0x80070057u, kNoInterface = 0x80004002u, kNoMemory = 0x8007000Eu,
                   kInvalidCall = 0x88780032u, kBadFormat = 0x88780064u;

struct Buffer {
    bool primary = false;
    uint32_t data = 0, bytes = 0, channels = 2, rate = 22050, bits = 16, flags = 0;
    int32_t volume = 0, pan = 0;
    bool looping = false;
    mixer::Voice voice = 0;
    uint32_t frame_bytes() const { return channels * bits / 8; }
};
std::map<uint32_t, Buffer> g_buffers;  // by the object's address: {table, count}

Buffer& buffer(const rt::Context& c) {
    const auto it = g_buffers.find(arg(c, 0));
    if (it == g_buffers.end()) stop(c, strf("DirectSound was given %08X, which isn't a buffer", arg(c, 0)));
    return it->second;
}
void set_levels(const Buffer& b) {
    const auto gain = [](int32_t hundredths) {
        return hundredths <= -10000 ? 0.0f : std::pow(10.0f, float(hundredths) / 2000.0f);
    };
    mixer::set_gains(b.voice, gain(b.volume + std::min(0, -b.pan)), gain(b.volume + std::min(0, b.pan)));
}
void put_format(rt::Context& c, uint32_t at, const Buffer& b) {
    st16(c, at, 1), st16(c, at + 2, uint16_t(b.channels));
    st32(c, at + 4, b.rate), st32(c, at + 8, b.rate * b.frame_bytes());
    st16(c, at + 12, uint16_t(b.frame_bytes())), st16(c, at + 14, uint16_t(b.bits));
    st16(c, at + 16, 0);
}

void no_interface(rt::Context& c) {
    st32(c, arg(c, 2), 0);
    ret(c, kNoInterface, 12);
}
void add_ref(rt::Context& c) {
    const uint32_t self = arg(c, 0), count = ld32(c, self + 4) + 1;
    st32(c, self + 4, count);
    ret(c, count, 4);
}
void buffer_release(rt::Context& c) {
    const uint32_t self = arg(c, 0), count = ld32(c, self + 4) - 1;
    buffer(c);
    st32(c, self + 4, count);
    if (!count) {
        const Buffer& b = g_buffers[self];
        mixer::remove_voice(b.voice);  // before its memory goes
        heap_free(b.data);
        g_buffers.erase(self);
        heap_free(self);
    }
    ret(c, count, 4);
}
void buffer_get_caps(rt::Context& c) {
    const Buffer& b = buffer(c);
    const uint32_t out = arg(c, 1);
    st32(c, out + 4, b.flags | 8);  // in software
    st32(c, out + 8, b.bytes);
    st32(c, out + 12, 0), st32(c, out + 16, 0);
    ret(c, 0, 8);
}
// What has been mixed has been played; it may be written again a little further on.
void buffer_get_position(rt::Context& c) {
    const Buffer& b = buffer(c);
    const uint32_t played = b.bytes ? mixer::position(b.voice) * b.frame_bytes() % b.bytes : 0;
    const bool on = mixer::state(b.voice) == mixer::State::playing;
    const uint32_t ahead = on ? b.rate * 15 / 1000 * b.frame_bytes() : 0;
    if (const uint32_t out = arg(c, 1)) st32(c, out, played);
    if (const uint32_t out = arg(c, 2)) st32(c, out, b.bytes ? (played + ahead) % b.bytes : 0);
    ret(c, 0, 12);
}
void buffer_get_format(rt::Context& c) {
    const Buffer& b = buffer(c);
    if (arg(c, 1) && arg(c, 2) >= 18) put_format(c, arg(c, 1), b);
    if (arg(c, 3)) st32(c, arg(c, 3), 18);
    ret(c, 0, 16);
}
void buffer_get_volume(rt::Context& c) { st32(c, arg(c, 1), uint32_t(buffer(c).volume)), ret(c, 0, 8); }
void buffer_get_pan(rt::Context& c) { st32(c, arg(c, 1), uint32_t(buffer(c).pan)), ret(c, 0, 8); }
void buffer_get_frequency(rt::Context& c) { st32(c, arg(c, 1), buffer(c).rate), ret(c, 0, 8); }
void buffer_get_status(rt::Context& c) {
    const Buffer& b = buffer(c);
    const bool on = b.primary || mixer::state(b.voice) == mixer::State::playing;
    st32(c, arg(c, 1), on ? (b.looping ? 5 : 1) : 0);
    ret(c, 0, 8);
}
void buffer_initialize(rt::Context& c) { ret(c, 0x8878000Au, 12); }  // DSERR_ALREADYINITIALIZED
// Lock(from, bytes, first*, first bytes*, second*, second bytes*, flags)
void buffer_lock(rt::Context& c) {
    const Buffer& b = buffer(c);
    uint32_t from = arg(c, 1), bytes = arg(c, 2);
    const uint32_t flags = arg(c, 7);
    if (b.primary) return ret(c, kInvalidCall, 32);
    if (flags & 1) from = (mixer::position(b.voice) + b.rate * 15 / 1000) * b.frame_bytes() % b.bytes;
    if (flags & 2) bytes = b.bytes;
    if (from >= b.bytes || bytes > b.bytes || !bytes) return ret(c, kInvalidParameter, 32);
    const uint32_t first = std::min(bytes, b.bytes - from), second = bytes - first;
    st32(c, arg(c, 3), b.data + from);
    st32(c, arg(c, 4), first);
    if (arg(c, 5)) st32(c, arg(c, 5), second ? b.data : 0);
    if (arg(c, 6)) st32(c, arg(c, 6), second);
    ret(c, 0, 32);
}
// Unlock(first, bytes, second, bytes): what has been written.
void buffer_unlock(rt::Context& c) {
    const Buffer& b = buffer(c);
    for (const int part : {1, 3})
        if (const uint32_t at = arg(c, part), bytes = arg(c, part + 1); at >= b.data && at - b.data < b.bytes && bytes)
            mixer::ring_written(b.voice, (at - b.data) / b.frame_bytes(), std::min(bytes, b.bytes) / b.frame_bytes());
    ret(c, 0, 20);
}
void buffer_play(rt::Context& c) {
    Buffer& b = buffer(c);
    b.looping = (arg(c, 3) & 1) != 0;
    if (!b.primary) {
        mixer::set_loops(b.voice, b.looping ? 0 : 1);
        mixer::resume(b.voice);
    }
    ret(c, 0, 16);
}
void buffer_set_position(rt::Context& c) {
    const Buffer& b = buffer(c);
    if (b.primary) return ret(c, kInvalidCall, 8);
    if (arg(c, 1) >= b.bytes) return ret(c, kInvalidParameter, 8);
    mixer::set_position(b.voice, arg(c, 1) / b.frame_bytes());
    ret(c, 0, 8);
}
void buffer_set_format(rt::Context& c) {
    if (!buffer(c).primary) return ret(c, kInvalidCall, 8);
    ret(c, 0, 8);
}
void buffer_set_volume(rt::Context& c) {
    Buffer& b = buffer(c);
    b.volume = std::clamp(int32_t(arg(c, 1)), -10000, 0);
    set_levels(b);
    ret(c, 0, 8);
}
void buffer_set_pan(rt::Context& c) {
    Buffer& b = buffer(c);
    b.pan = std::clamp(int32_t(arg(c, 1)), -10000, 10000);
    set_levels(b);
    ret(c, 0, 8);
}
void buffer_set_frequency(rt::Context& c) {
    Buffer& b = buffer(c);
    if (arg(c, 1)) b.rate = std::clamp(arg(c, 1), 100u, 200000u);
    mixer::set_rate(b.voice, b.rate);
    ret(c, 0, 8);
}
void buffer_stop(rt::Context& c) {
    mixer::stop(buffer(c).voice);
    ret(c, 0, 4);
}
void buffer_restore(rt::Context& c) { ret(c, 0, 4); }

uint32_t buffer_table(rt::Context& c) {
    static constexpr NativeMethod methods[] = {
        {"IDirectSoundBuffer::QueryInterface", no_interface},
        {"IDirectSoundBuffer::AddRef", add_ref},
        {"IDirectSoundBuffer::Release", buffer_release},
        {"IDirectSoundBuffer::GetCaps", buffer_get_caps},
        {"IDirectSoundBuffer::GetCurrentPosition", buffer_get_position},
        {"IDirectSoundBuffer::GetFormat", buffer_get_format},
        {"IDirectSoundBuffer::GetVolume", buffer_get_volume},
        {"IDirectSoundBuffer::GetPan", buffer_get_pan},
        {"IDirectSoundBuffer::GetFrequency", buffer_get_frequency},
        {"IDirectSoundBuffer::GetStatus", buffer_get_status},
        {"IDirectSoundBuffer::Initialize", buffer_initialize},
        {"IDirectSoundBuffer::Lock", buffer_lock},
        {"IDirectSoundBuffer::Play", buffer_play},
        {"IDirectSoundBuffer::SetCurrentPosition", buffer_set_position},
        {"IDirectSoundBuffer::SetFormat", buffer_set_format},
        {"IDirectSoundBuffer::SetVolume", buffer_set_volume},
        {"IDirectSoundBuffer::SetPan", buffer_set_pan},
        {"IDirectSoundBuffer::SetFrequency", buffer_set_frequency},
        {"IDirectSoundBuffer::Stop", buffer_stop},
        {"IDirectSoundBuffer::Unlock", buffer_unlock},
        {"IDirectSoundBuffer::Restore", buffer_restore},
    };
    static uint32_t at = 0;
    if (!at) at = native_vtable(c, methods, std::size(methods));
    return at;
}

// DSBUFFERDESC: {size, flags, bytes, reserved, format*}
void create_buffer(rt::Context& c) {
    const uint32_t description = arg(c, 1), out = arg(c, 2), format = ld32(c, description + 16);
    Buffer b;
    b.flags = ld32(c, description + 4);
    b.primary = (b.flags & 1) != 0;
    b.bytes = ld32(c, description + 8);
    st32(c, out, 0);
    if (!b.primary) {
        if (!format || b.bytes < 4 || b.bytes > 0x0FFFFFFF) return ret(c, kInvalidParameter, 16);
        b.channels = ld16(c, format + 2), b.rate = ld32(c, format + 4), b.bits = ld16(c, format + 14);
        if (ld16(c, format) != 1 || b.channels < 1 || b.channels > 2 || (b.bits != 8 && b.bits != 16) || !b.rate)
            return ret(c, kBadFormat, 16);
        b.data = heap_alloc(b.bytes);
        if (!b.data) return ret(c, kNoMemory, 16);
        std::memset(c.mem + b.data, b.bits == 8 ? 0x80 : 0, b.bytes);
    }
    b.voice = mixer::add_voice();
    if (!b.primary) {
        mixer::set_ring(b.voice, c.mem + b.data, b.bytes, b.channels, b.bits);
        mixer::set_rate(b.voice, b.rate);
    }
    const uint32_t self = heap_alloc(16);
    if (!self) stop(c, "no room for a DirectSound buffer");
    st32(c, self, buffer_table(c));
    st32(c, self + 4, 1);
    g_buffers[self] = b;
    st32(c, out, self);
    ret(c, 0, 16);
}
void device_release(rt::Context& c) {
    const uint32_t self = arg(c, 0), count = std::max(ld32(c, self + 4), 1u) - 1;
    st32(c, self + 4, count);  // the library's own: it stays
    ret(c, count, 4);
}
void device_get_caps(rt::Context& c) {
    const uint32_t out = arg(c, 1), size = ld32(c, out);
    if (size < 8 || size > 96) return ret(c, kInvalidParameter, 8);
    std::memset(range(c, out, size) + 4, 0, size - 4);
    st32(c, out + 4, 0xF5F);  // any rate; 8 and 16 bits, mono and stereo, in both kinds of buffer
    ret(c, 0, 8);
}
void device_duplicate(rt::Context& c) { stop(c, "IDirectSound::DuplicateSoundBuffer isn't implemented"); }
void device_get_speakers(rt::Context& c) { st32(c, arg(c, 1), 4), ret(c, 0, 8); }  // DSSPEAKER_STEREO
template <uint32_t Arguments>
void done(rt::Context& c) {
    ret(c, 0, 4 * Arguments);
}

// Bink shows a picture by the clock, which it starts with the sound: but that is heard only once it has come through
// what is queued for the device, 60 ms and more, and the lips were ahead of the voices. So its clock starts as much
// later. (BinkWait(film): whether the next picture must wait.)
uint32_t (*g_sound_delay)() = nullptr;
std::atomic<uint32_t> g_film_delay{0};
void film_wait(rt::Context& c) {
    constexpr uint32_t kBegan = 0x280, kTracks = 0x300;  // in the film: its clock's start, 0 before; how many sounds
    constexpr uint32_t kShown = 30, kMost = 600;         // what a picture takes to the screen; what the film can spare
    const uint32_t film = arg(c, 0);
    const uint32_t wait = call_guest(c, import_address("binkw32.dll", "_BinkWait@4"), {film});
    static uint32_t of = 0, began = 0;
    if (!clock::is_virtual() && film) {
        const uint32_t now = ld32(c, film + kBegan);
        if (now && ld32(c, film + kTracks) && (film != of || now != began)) {
            const uint32_t late = (g_sound_delay ? g_sound_delay() : 0) + g_film_delay;
            began = now + (late > kShown ? std::min(late - kShown, kMost) : 0);
            st32(c, film + kBegan, began);
        }
        of = film;
    }
    ret(c, wait, 4);
}

void direct_sound_create(rt::Context& c) {
    if (!direct_sound_object(c)) stop(c, "no room for DirectSound");
    mixer::catch_up();
    st32(c, arg(c, 1), direct_sound_object(c));
    ret(c, 0, 12);
}

}  // namespace

void set_sound_delay(uint32_t (*milliseconds)()) { g_sound_delay = milliseconds; }
void set_film_delay(uint32_t milliseconds) { g_film_delay = milliseconds; }

uint32_t direct_sound_object(rt::Context& c) {
    static constexpr NativeMethod methods[] = {
        {"IDirectSound::QueryInterface", no_interface},
        {"IDirectSound::AddRef", add_ref},
        {"IDirectSound::Release", device_release},
        {"IDirectSound::CreateSoundBuffer", create_buffer},
        {"IDirectSound::GetCaps", device_get_caps},
        {"IDirectSound::DuplicateSoundBuffer", device_duplicate},
        {"IDirectSound::SetCooperativeLevel", done<3>},
        {"IDirectSound::Compact", done<1>},
        {"IDirectSound::GetSpeakerConfig", device_get_speakers},
        {"IDirectSound::SetSpeakerConfig", done<2>},
        {"IDirectSound::Initialize", done<2>},
    };
    static uint32_t at = 0;
    if (!at) {
        at = guest_alloc(16);
        st32(c, at, native_vtable(c, methods, std::size(methods)));
        st32(c, at + 4, 1);
    }
    return at;
}

void register_direct_sound();
void register_direct_sound() {
    static constexpr Import imports[] = {{"DirectSoundCreate", direct_sound_create}};
    register_imports("dsound.dll", imports);
    register_wrap("binkw32.dll", "_BinkWait@4", film_wait);
}

}  // namespace qilin::host::win
