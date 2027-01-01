#include "speech.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <sapi.h>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace qilin::platform::speech {
namespace {

// (Written out: sapi.lib and uuid.lib needn't be there.)
constexpr GUID kVoiceClass = {0x96749377, 0x3391, 0x11D2, {0x9E, 0xE3, 0x00, 0xC0, 0x4F, 0x79, 0x73, 0x96}};
constexpr GUID kVoice = {0x6C44DF74, 0x72B9, 0x4992, {0xA1, 0xEC, 0xEF, 0x99, 0x6E, 0x04, 0x22, 0xD4}};
constexpr GUID kStreamClass = {0x715D9C59, 0x4442, 0x11D2, {0x96, 0x05, 0x00, 0xC0, 0x4F, 0x8E, 0xE6, 0x28}};
constexpr GUID kStream = {0x12E3CCA9, 0x7518, 0x44C5, {0xA5, 0xE7, 0xBA, 0x5A, 0x79, 0xCB, 0x92, 0x9E}};
constexpr GUID kWaveFormat = {0xC31ADBAE, 0x527F, 0x4FF5, {0xA2, 0x30, 0xF6, 0x2B, 0xB6, 0x1F, 0xF7, 0x0C}};

constexpr DWORD kSpeakFlags = SPF_ASYNC | SPF_PURGEBEFORESPEAK | SPF_IS_XML;

// SAPI's own markup picks a voice of that language, where one is installed.
std::wstring marked(const std::string& words, size_t language) {
    static constexpr const wchar_t* kIds[] = {L"409", L"407", L"40C", L"C0A", L"410"};
    std::string plain;
    for (const char ch : words) {
        if (ch == '<') plain += "&lt;";
        else if (ch == '>') plain += "&gt;";
        else if (ch == '&') plain += "&amp;";
        else plain += ch;
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, plain.data(), int(plain.size()), nullptr, 0);
    std::wstring wide(size_t(size > 0 ? size : 0), L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0, plain.data(), int(plain.size()), wide.data(), size);
    return language < std::size(kIds) ? std::wstring(L"<lang langid=\"") + kIds[language] + L"\">" + wide + L"</lang>" : wide;
}

struct Speaker {
    std::mutex lock;
    std::condition_variable wake;
    std::wstring next;
    bool asked = false, ends = false;
    std::thread thread;

    void work() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ISpVoice* voice = nullptr;
        if (SUCCEEDED(CoCreateInstance(kVoiceClass, nullptr, CLSCTX_ALL, kVoice, reinterpret_cast<void**>(&voice))) && voice) {
            std::unique_lock held(lock);
            for (;;) {
                wake.wait(held, [&] { return asked || ends; });
                if (ends) break;
                asked = false;
                const std::wstring words = std::exchange(next, {});
                held.unlock();
                (void)voice->Speak(words.c_str(), kSpeakFlags, nullptr);
                held.lock();
            }
            held.unlock();
            (void)voice->Speak(nullptr, SPF_PURGEBEFORESPEAK, nullptr);
            voice->Release();
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }
};
Speaker& speaker() {
    static auto& s = *new Speaker;  // (no thread is waited for as the process ends)
    return s;
}
}  // namespace

bool available() { return true; }
bool screen_reader() {
    BOOL on = FALSE;
    return SystemParametersInfoW(SPI_GETSCREENREADER, 0, &on, 0) && on;
}
void say(const std::string& words, size_t language) {
    Speaker& s = speaker();
    {
        const std::lock_guard held(s.lock);
        s.next = marked(words, language), s.asked = true, s.ends = false;
    }
    if (!s.thread.joinable()) s.thread = std::thread([&s] { s.work(); });
    s.wake.notify_one();
}
void silence() {
    Speaker& s = speaker();
    if (!s.thread.joinable()) return;
    {
        const std::lock_guard held(s.lock);
        s.ends = true;
    }
    s.wake.notify_one();
    s.thread.join();
    s.thread = {};
}

size_t spoken_bytes(const std::string& words, size_t language) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    size_t bytes = 0;
    ISpVoice* voice = nullptr;
    ISpStream* stream = nullptr;
    IStream* memory = nullptr;
    WAVEFORMATEX format{WAVE_FORMAT_PCM, 1, 22050, 44100, 2, 16, 0};
    if (SUCCEEDED(CoCreateInstance(kVoiceClass, nullptr, CLSCTX_ALL, kVoice, reinterpret_cast<void**>(&voice))) &&
        SUCCEEDED(CoCreateInstance(kStreamClass, nullptr, CLSCTX_ALL, kStream, reinterpret_cast<void**>(&stream))) &&
        SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &memory)) && SUCCEEDED(stream->SetBaseStream(memory, kWaveFormat, &format)) &&
        SUCCEEDED(voice->SetOutput(stream, FALSE)) && SUCCEEDED(voice->Speak(marked(words, language).c_str(), kSpeakFlags & ~DWORD(SPF_ASYNC), nullptr))) {
        STATSTG stat{};
        if (SUCCEEDED(memory->Stat(&stat, STATFLAG_NONAME))) bytes = size_t(stat.cbSize.QuadPart);
    }
    if (voice) voice->Release();
    if (stream) stream->Release();
    if (memory) memory->Release();
    if (SUCCEEDED(com)) CoUninitialize();
    return bytes;
}

}  // namespace qilin::platform::speech
#else
namespace qilin::platform::speech {
bool available() { return false; }
bool screen_reader() { return false; }
void say(const std::string&, size_t) {}
void silence() {}
size_t spoken_bytes(const std::string&, size_t) { return 0; }
}  // namespace qilin::platform::speech
#endif
