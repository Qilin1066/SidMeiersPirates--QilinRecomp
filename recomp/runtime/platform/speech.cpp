#include "speech.hpp"

#include <algorithm>
#include <atomic>

#include "log.hpp"

namespace qilin::platform::speech {
namespace {
std::atomic<bool> g_heard{true};
std::atomic<int> g_speed{0};
std::atomic<uint32_t> g_volume{100};
}  // namespace
void set_heard(bool on) { g_heard = on; }
void set_voice(int speed, uint32_t volume) { g_speed = std::clamp(speed, -10, 10), g_volume = std::min(volume, 100u); }
static bool unheard(const std::string& words) {
    if (g_heard) return false;
    qilin::log_out("qilin_run: aloud: %s\n", words.c_str());
    return true;
}
}  // namespace qilin::platform::speech

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <sapi.h>

#include <chrono>
#include <condition_variable>
#include <deque>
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

constexpr DWORD kSpeakFlags = SPF_ASYNC | SPF_IS_XML;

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
    std::deque<std::wstring> next;
    bool purges = false, ends = false;
    std::atomic<bool> busy{false};
    std::thread thread;

    void work() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ISpVoice* voice = nullptr;
        if (SUCCEEDED(CoCreateInstance(kVoiceClass, nullptr, CLSCTX_ALL, kVoice, reinterpret_cast<void**>(&voice))) && voice) {
            std::unique_lock held(lock);
            for (;;) {
                // (While it speaks it is asked now and then whether it still does.)
                const auto asked = [&] { return !next.empty() || ends; };
                if (busy) wake.wait_for(held, std::chrono::milliseconds(60), asked);
                else wake.wait(held, asked);
                if (ends) break;
                if (next.empty()) {
                    if (voice->WaitUntilDone(0) == S_OK) busy = false;
                    continue;
                }
                const std::wstring words = std::move(next.front());
                next.pop_front();
                const DWORD purge = std::exchange(purges, false) ? DWORD(SPF_PURGEBEFORESPEAK) : 0;
                busy = true;
                held.unlock();
                (void)voice->SetRate(g_speed);
                (void)voice->SetVolume(USHORT(g_volume));
                (void)voice->Speak(words.c_str(), kSpeakFlags | purge, nullptr);
                held.lock();
            }
            held.unlock();
            busy = false;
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
bool speaking() { return speaker().busy; }
void say(const std::string& words, size_t language, bool after) {
    if (unheard(words)) return;
    Speaker& s = speaker();
    {
        const std::lock_guard held(s.lock);
        if (!after) s.next.clear(), s.purges = true;
        s.next.push_back(marked(words, language)), s.ends = false;
    }
    if (!s.thread.joinable()) s.thread = std::thread([&s] { s.work(); });
    s.wake.notify_one();
}
void silence() {
    Speaker& s = speaker();
    if (!s.thread.joinable()) return;
    {
        const std::lock_guard held(s.lock);
        s.ends = true, s.next.clear();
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
#elif (defined(__APPLE__) && !defined(QILIN_IOS)) || (defined(__linux__) && !defined(__ANDROID__))
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <deque>
#include <string>
#include <vector>

extern char** environ;

namespace qilin::platform::speech {
namespace {
#if defined(__APPLE__)
constexpr const char* kProgram = "/usr/bin/say";
#else
constexpr const char* kProgram = "/usr/bin/spd-say";
#endif
// One program at a time, which lasts as long as it speaks; what comes after it waits here. On the game's thread.
pid_t g_child = 0;
std::deque<std::vector<std::string>> g_next;

void begin(std::vector<std::string> args) {
    std::vector<char*> argv;
    for (std::string& each : args) argv.push_back(each.data());
    argv.push_back(nullptr);
    if (posix_spawn(&g_child, kProgram, nullptr, nullptr, argv.data(), environ) != 0) g_child = 0;
}
void stop() {
    g_next.clear();
    if (g_child > 0) (void)kill(g_child, SIGTERM), (void)waitpid(g_child, nullptr, 0);
    g_child = 0;
}
std::vector<std::string> command(const std::string& words, size_t language) {
#if defined(__APPLE__)
    (void)language;  // (the voice chosen in the system's settings)
    const std::string loud = "[[volm " + std::to_string(double(g_volume) / 100) + "]] ";
    return {kProgram, "-r", std::to_string(175 + 15 * g_speed), "--", loud + words};
#else
    static constexpr const char* kCodes[] = {"en", "de", "fr", "es", "it"};
    return {kProgram, "-w", "-l", language < std::size(kCodes) ? kCodes[language] : "en", "-r", std::to_string(10 * g_speed), "-i", std::to_string(int(g_volume) - 100), "--", words};
#endif
}
}  // namespace

bool available() {
    static const bool there = access(kProgram, X_OK) == 0;
    return there;
}
bool screen_reader() { return false; }
bool speaking() {
    if (g_child > 0 && waitpid(g_child, nullptr, WNOHANG) != 0) {
        g_child = 0;
        if (!g_next.empty()) begin(std::move(g_next.front())), g_next.pop_front();
    }
    return g_child > 0;
}
void say(const std::string& words, size_t language, bool after) {
    if (unheard(words) || !available()) return;
    if (after && speaking()) return g_next.push_back(command(words, language));
#if !defined(__APPLE__)
    if (g_child > 0) begin({kProgram, "-S"}), (void)waitpid(g_child, nullptr, 0), g_child = 0;  // (the service goes on without its program)
#endif
    stop();
    begin(command(words, language));
}
void silence() { stop(); }
size_t spoken_bytes(const std::string&, size_t) { return 0; }
}  // namespace qilin::platform::speech
#else
namespace qilin::platform::speech {
bool available() { return false; }
bool screen_reader() { return false; }
bool speaking() { return false; }
void say(const std::string& words, size_t, bool) { (void)unheard(words); }
void silence() {}
size_t spoken_bytes(const std::string&, size_t) { return 0; }
}  // namespace qilin::platform::speech
#endif
