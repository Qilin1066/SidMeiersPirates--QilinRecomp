// The runtime's registry of natives, guest memory's bookkeeping, and the
// stop that names what went wrong (host.hpp).
//
// Runtime code: no std::format.
#include "host.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "build_line.hpp"
#include "clock.hpp"
#include "fatal.hpp"
#include "strf.hpp"
#include "trouble.hpp"

namespace qilin::host {
namespace {

// A native function with a guest address. Entries never move and are never
// taken away, so a call site may keep a pointer to one.
struct Native {
    gen::Entry entry{};  // its address and function, as a lifted one has
    std::string module;  // "kernel32" for an import, "" for a callback
    std::string name;
    uint32_t tag = 0;
    bool tagged = false, missing = false;
};
constexpr uint32_t kNativeStep = 16;
constexpr size_t kMaxNatives = 1 << 16;
static_assert(uint64_t(kMaxNatives) * kNativeStep <= kNativeHi - kNativeLo);

struct Variable {
    uint32_t bytes = 0;
    DataInit init = nullptr;
    uint32_t address = 0;  // once the loader has asked for it
};

struct Registry {
    std::mutex mu;
    std::array<std::atomic<Native*>, kMaxNatives> natives{};
    size_t count = 1;  // 0 is no native
    std::unordered_map<std::string, uint32_t> imports;  // "kernel32!CreateFileA", "oleaut32!#8": the address
    std::unordered_map<std::string, Variable> variables;
    struct Wrap {
        const char* name = nullptr;
        HleFn fn = nullptr;
        uint32_t address = 0;  // once a module has asked for it
    };
    std::unordered_map<std::string, Wrap> wraps;  // before a lifted module's export
    std::unordered_map<std::string, uint32_t> callbacks;  // by name, function and tag
    std::unordered_map<uint32_t, Native> hle;  // at addresses in the program
};
Registry& reg() {
    static Registry* r = new Registry;  // (never destroyed: other threads may still call natives at exit)
    return *r;
}

// "KERNEL32.dll" and "kernel32": "kernel32".
std::string module_key(std::string_view module) {
    std::string k(module);
    for (char& ch : k) ch = char(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
    if (k.ends_with(".dll")) k.resize(k.size() - 4);
    return k;
}
std::string import_key(std::string_view module, std::string_view name) {
    return module_key(module) + "!" + std::string(name);
}
void missing_import(rt::Context& c);

// Under the lock.
uint32_t add_native(Registry& r, std::string module, std::string name, HleFn fn) {
    if (r.count >= kMaxNatives) rt::trap(0, "more native functions than there are addresses for");
    auto* n = new Native;
    n->entry = {kNativeLo + kNativeStep * uint32_t(r.count), fn};
    n->module = std::move(module);
    n->name = std::move(name);
    n->missing = fn == missing_import;
    r.natives[r.count].store(n, std::memory_order_release);
    ++r.count;
    return n->entry.addr;
}
Native* native_at(uint32_t address) {
    if (address < kNativeLo || address >= kNativeHi || address % kNativeStep) return nullptr;
    const size_t k = (address - kNativeLo) / kNativeStep;
    return k < kMaxNatives ? reg().natives[k].load(std::memory_order_acquire) : nullptr;
}

thread_local rt::Context* g_current = nullptr;
thread_local uint32_t t_tag = 0;
thread_local uint32_t t_target = 0;  // the native being called, for missing_import
std::atomic<void (*)(const char*)> g_at_stop{nullptr};

void missing_import(rt::Context& c) {
    const Native* n = native_at(t_target);
    static std::string why;
    why = strf("the game called %s %s, which the runtime doesn't have; called from %s", n ? n->module.c_str() : "?",
               n ? n->name.c_str() : "?", describe(ld32(c, c.esp)).c_str());
    rt::trap(t_target, why.c_str());
}

}  // namespace

// ------------------------------------------------------------ registration

void register_hle(uint32_t guest_addr, const char* name, HleFn fn) {
    Registry& r = reg();
    const std::lock_guard lock(r.mu);
    Native& n = r.hle[guest_addr];
    n.entry = {guest_addr, fn};
    n.name = name;
}
size_t hle_count() { return reg().hle.size() + reg().imports.size(); }

void register_import(const char* module, const char* name, HleFn fn) {
    Registry& r = reg();
    const std::lock_guard lock(r.mu);
    uint32_t& at = r.imports[import_key(module, name)];
    if (at) {  // again: the later one counts, and the address handed out stays
        native_at(at)->entry.fn = fn;
        native_at(at)->missing = false;
        return;
    }
    at = add_native(r, module_key(module), name, fn);
}
void register_import(const char* module, uint32_t ordinal, HleFn fn) {
    register_import(module, strf("#%u", unsigned(ordinal)).c_str(), fn);
}
void register_wrap(const char* module, const char* name, HleFn fn) {
    Registry& r = reg();
    const std::lock_guard lock(r.mu);
    Registry::Wrap& w = r.wraps[import_key(module, name)];
    w.name = name, w.fn = fn;
}
void register_import_data(const char* module, const char* name, uint32_t bytes, DataInit init) {
    Registry& r = reg();
    const std::lock_guard lock(r.mu);
    r.variables[import_key(module, name)] = {bytes, init, 0};
}

uint32_t import_address(std::string_view module, std::string_view name) {
    if (const Module* m = module.empty() ? nullptr : module_named(module))
        for (const Module::Export& e : m->exports)
            if (name.starts_with('#') ? strf("#%u", unsigned(e.ordinal)) == name : e.name == name) return e.address;
    Registry& r = reg();
    const std::string key = import_key(module, name);
    DataInit init = nullptr;
    uint32_t at = 0;
    {
        const std::lock_guard lock(r.mu);
        if (const auto f = r.imports.find(key); f != r.imports.end()) return native_at(f->second)->missing ? 0 : f->second;
        const auto v = r.variables.find(key);
        if (v == r.variables.end()) return 0;
        if (v->second.address) return v->second.address;
        at = v->second.address = guest_alloc(v->second.bytes);
        init = v->second.init;
    }
    if (init) {
        rt::Context* c = current_context();
        if (!c) rt::trap(0, "an imported variable set up before the runtime has a context");
        init(*c, at);
    }
    return at;
}

uint32_t import_slot(std::string_view module, std::string_view name) {
    const uint32_t there = import_address(module, name);
    Registry& r = reg();
    const std::lock_guard lock(r.mu);
    // (Under virtual time nothing stands between the modules: a run's memory is the same with and without.)
    if (const auto wrap = r.wraps.find(import_key(module, name)); there && wrap != r.wraps.end() && !clock::is_virtual()) {
        Registry::Wrap& w = wrap->second;
        if (!w.address) w.address = add_native(r, module_key(module), w.name, w.fn);
        return w.address;
    }
    if (there) return there;
    uint32_t& at = r.imports[import_key(module, name)];
    if (!at) at = add_native(r, module_key(module), std::string(name), missing_import);
    return at;
}

bool module_known(std::string_view module) {
    if (module_named(module)) return true;
    Registry& r = reg();
    const std::lock_guard lock(r.mu);
    const std::string prefix = module_key(module) + "!";
    for (const auto& [key, at] : r.imports)
        if (key.starts_with(prefix) && !native_at(at)->missing) return true;
    for (const auto& [key, v] : r.variables)
        if (key.starts_with(prefix)) return true;
    return false;
}

namespace {
uint32_t callback(const char* name, HleFn fn, uint32_t tag, bool tagged) {
    Registry& r = reg();
    const std::string key =
        strf("%s/%llx/%d/%x", name, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fn)), int(tagged), unsigned(tag));
    const std::lock_guard lock(r.mu);
    uint32_t& at = r.callbacks[key];
    if (at) return at;
    at = add_native(r, "", name, fn);
    native_at(at)->tag = tag;
    native_at(at)->tagged = tagged;
    return at;
}
}  // namespace
uint32_t native_callback(const char* name, HleFn fn) { return callback(name, fn, 0, false); }
uint32_t native_callback(const char* name, HleFn fn, uint32_t tag) { return callback(name, fn, tag, true); }
uint32_t native_tag() { return t_tag; }

uint32_t native_vtable(rt::Context& c, const NativeMethod* methods, size_t count) {
    if (!count || count > 256) rt::trap(0, "a virtual table of no methods, or of more than 256");
    const uint32_t at = guest_alloc(uint32_t(4 * count));
    for (size_t k = 0; k < count; ++k) st32(c, at + uint32_t(4 * k), native_callback(methods[k].name, methods[k].fn));
    return at;
}

// ------------------------------------------------------------ arguments

uint32_t arg(const rt::Context& c, int i) { return ld32(c, c.esp + 4u + 4u * uint32_t(i)); }
float arg_float(const rt::Context& c, int i) { return std::bit_cast<float>(arg(c, i)); }
double arg_double(const rt::Context& c, int i) { return std::bit_cast<double>(uint64_t(arg(c, i)) | uint64_t(arg(c, i + 1)) << 32); }

void ret(rt::Context& c, uint32_t eax, uint32_t arg_bytes) {
    c.ret_to = ld32(c, c.esp);
    c.esp += 4u + arg_bytes;
    c.eax = eax;
}
void ret64(rt::Context& c, uint64_t edx_eax, uint32_t arg_bytes) {
    c.edx = uint32_t(edx_eax >> 32);
    ret(c, uint32_t(edx_eax), arg_bytes);
}
void ret_float(rt::Context& c, double st0, uint32_t arg_bytes) {
    if (c.ftag & 0x80u) rt::trap(ld32(c, c.esp), "the x87 stack is full at a native function's return");
    c.ftop = (c.ftop - 1u) & 7u;
    c.ftag = rt::tag_rotl(c.ftag, 1u) | 1u;
    c.st[c.ftop] = st0;
    ret(c, c.eax, arg_bytes);
}
double pop_st0(rt::Context& c) {
    if (!(c.ftag & 1u)) rt::trap(ld32(c, c.esp), "a native function found the x87 stack empty");
    const double v = c.st[c.ftop & 7u];
    c.ftag = rt::tag_rotr(c.ftag & ~1u, 1u);
    c.ftop = (c.ftop + 1u) & 7u;
    return v;
}

std::string guest_string(const rt::Context& c, uint32_t a) {
    std::string s;
    if (a)
        while (const uint8_t ch = ld8(c, a++)) s += char(ch);
    return s;
}
std::u16string guest_wide(const rt::Context& c, uint32_t a) {
    std::u16string s;
    for (; a; a += 2) {
        const uint16_t ch = ld16(c, a);
        if (!ch) break;
        s += char16_t(ch);
    }
    return s;
}

// ------------------------------------------------------------ guest memory

void VirtualMemory::init(uint8_t* ram, uint32_t lo, uint32_t hi, bool host_backed) {
    ram_ = ram;
    lo_ = lo;
    hi_ = hi;
    host_backed_ = host_backed;
    regions_.clear();
    used_.clear();
    reserved_ = committed_ = 0;
    committed_pages_.assign((uint64_t(1) << 32) / kPage / 64, 0);
    if (host_backed && lo <= kViewsLo && hi >= kViewsHi) used_[kViewsLo] = kViewsHi;  // (map_guest_file's)
}

uint32_t VirtualMemory::reserve(uint32_t base, uint32_t size, uint32_t protect, bool top_down, uint32_t align, uint32_t lowest,
                               uint32_t highest) {
    if (!size || hi_ <= lo_ || !align || (align & (align - 1))) return 0;
    // A fixed base is rounded down to 64 KB, and the reservation still covers
    // every page of [base, base + size): 0x51001 + 0x1000 is 0x50000..0x53000.
    const uint64_t first = base ? base & ~(kGranularity - 1) : 0;
    const uint64_t end = (uint64_t(base) + size + kPage - 1) & ~uint64_t(kPage - 1);
    const uint64_t bytes = base ? end - first : end;
    if (bytes > uint64_t(hi_) - lo_) return 0;
    const uint64_t lim_lo = std::max<uint64_t>(lo_, lowest), lim_hi = std::min<uint64_t>(hi_, uint64_t(highest) + 1);
    if (lim_hi <= lim_lo || bytes > lim_hi - lim_lo) return 0;
    uint64_t at = 0;
    bool found = false;
    if (base) {
        at = first;
        const auto next = used_.upper_bound(uint32_t(at));
        found = at >= lim_lo && at + bytes <= lim_hi && (next == used_.end() || next->first >= at + bytes) &&
                (next == used_.begin() || std::prev(next)->second <= at);
    } else if (!top_down) {
        // The lowest place, at the alignment asked for (a smaller one than
        // 64 KB leaves no 64 KB gap), in the gap before each extent in use
        // and after the last.
        uint64_t gap = lim_lo;
        const auto fits = [&](uint64_t end_of_gap) {
            at = (gap + align - 1) & ~uint64_t(align - 1);
            return at + bytes <= std::min(end_of_gap, lim_hi);
        };
        for (auto it = used_.begin(); it != used_.end() && !found; ++it)
            if (!(found = fits(it->first))) gap = std::max<uint64_t>(gap, it->second);
        found = found || fits(lim_hi);
    } else {
        // The highest: the gap after each extent, from the last, and before the first.
        uint64_t gap = lim_hi;
        const auto fits = [&](uint64_t start_of_gap) {
            if (gap < bytes) return false;
            at = (gap - bytes) & ~uint64_t(align - 1);
            return at >= std::max(start_of_gap, lim_lo);
        };
        for (auto it = used_.rbegin(); it != used_.rend() && !found; ++it)
            if (!(found = fits(it->second))) gap = std::min<uint64_t>(gap, it->first);
        found = found || fits(lim_lo);
    }
    if (!found) return 0;
    regions_[uint32_t(at)] = Region{uint32_t(bytes), protect, std::vector<uint32_t>(size_t(bytes / kPage), 0)};
    reserved_ += bytes;
    // Joined to the extents it touches.
    uint32_t from = uint32_t(at), to = uint32_t(at + bytes);
    auto next = used_.upper_bound(from);
    if (next != used_.end() && next->first == to) to = next->second, next = used_.erase(next);
    if (next != used_.begin() && std::prev(next)->second == from) std::prev(next)->second = to;
    else used_.emplace_hint(next, from, to);
    return uint32_t(at);
}

const std::pair<const uint32_t, VirtualMemory::Region>* VirtualMemory::find(uint32_t addr) const {
    auto it = regions_.upper_bound(addr);
    if (it == regions_.begin()) return nullptr;
    --it;
    return addr - it->first < it->second.size ? &*it : nullptr;
}

void VirtualMemory::mark(uint64_t from, uint64_t to, bool committed) {
    for (uint64_t page = from / kPage; page < to / kPage; ++page) {
        uint64_t& bits = committed_pages_[size_t(page / 64)];
        const uint64_t bit = uint64_t(1) << page % 64;
        bits = committed ? bits | bit : bits & ~bit;
    }
}

bool VirtualMemory::commit(uint32_t base, uint32_t size, uint32_t protect) {
    if (!size) return false;
    const uint32_t first = base & ~(kPage - 1);
    const uint64_t end = (uint64_t(base) + size + kPage - 1) & ~uint64_t(kPage - 1);
    const auto* r = find(first);
    if (!r || end > uint64_t(r->first) + r->second.size || end == first) return false;
    auto& pages = const_cast<Region&>(r->second).page_protect;
    // What comes new from the host is zeros: left untouched, it costs no memory
    // until the game uses it (its threads' stacks, most of them never).
    for (uint64_t a = first; host_backed_ && a < end; a += kPage) {
        uint32_t& p = pages[size_t((a - r->first) / kPage)];
        if (!p && guest_page_new(uint32_t(a))) p = 4, committed_ += kPage;
    }
    if (host_backed_) commit_guest_pages(first, uint32_t(end - first));
    for (uint64_t a = first; a < end; a += kPage) {
        uint32_t& p = pages[size_t((a - r->first) / kPage)];
        if (!p) std::memset(ram_ + a, 0, kPage), committed_ += kPage;
        p = protect ? protect : 4;
    }
    mark(first, end, true);
    return true;
}

bool VirtualMemory::decommit(uint32_t base, uint32_t size) {
    const uint32_t first = base & ~(kPage - 1);
    const auto* r = find(first);
    if (!r || (!size && base != r->first)) return false;  // size 0: the whole reservation, from its base only
    const uint64_t end = size ?(uint64_t(base) + size + kPage - 1) & ~uint64_t(kPage - 1) : uint64_t(r->first) + r->second.size;
    if (end > uint64_t(r->first) + r->second.size) return false;
    auto& pages = const_cast<Region&>(r->second).page_protect;
    for (uint64_t a = first; a < end; a += kPage)
        if (std::exchange(pages[size_t((a - r->first) / kPage)], 0u)) committed_ -= kPage;
    mark(first, end, false);
    if (host_backed_) free_guest_pages(first, uint32_t(end - first));
    return true;
}

bool VirtualMemory::release(uint32_t base, bool keep) {
    const auto it = regions_.find(base);
    if (it == regions_.end()) return false;
    if (host_backed_) free_guest_pages(base, it->second.size, keep);
    const uint32_t end = base + it->second.size;
    for (const uint32_t p : it->second.page_protect) committed_ -= p ? kPage : 0;
    mark(base, uint64_t(base) + it->second.size, false);
    reserved_ -= it->second.size;
    regions_.erase(it);
    // Out of the extent it was in: what is left on either side.
    const auto in = std::prev(used_.upper_bound(base));
    const uint32_t in_end = in->second;
    if (in->first == base) used_.erase(in);
    else in->second = base;
    if (end < in_end) used_[end] = in_end;
    return true;
}

uint32_t VirtualMemory::region_size(uint32_t base) const {
    const auto it = regions_.find(base);
    return it == regions_.end() ? 0 : it->second.size;
}

std::optional<VirtualMemory::Info> VirtualMemory::query(uint32_t addr) const {
    if (addr < lo_ || addr >= hi_) return std::nullopt;
    const uint32_t page = addr & ~(kPage - 1);
    if (const auto* r = find(page)) {
        const auto& pages = r->second.page_protect;
        size_t k = (page - r->first) / kPage;
        const uint32_t p = pages[k];
        size_t e = k;
        while (e < pages.size() && (pages[e] != 0) == (p != 0) && (!p || pages[e] == p)) ++e;
        return Info{page, r->first, r->second.protect, uint32_t((e - k) * kPage), p ? kMemCommit : kMemReserve, p, kMemPrivate};
    }
    // Free: up to the next reservation or the end of the range.
    const auto next = regions_.upper_bound(page);
    const uint32_t end = next == regions_.end() ? hi_ : next->first;
    return Info{page, 0, 0, end - page, kMemFree, 1, 0};  // PAGE_NOACCESS
}

VirtualMemory& vm() {
    static VirtualMemory v;
    return v;
}

uint32_t guest_alloc(uint32_t bytes, uint32_t align) {
    static uint32_t at = 0, left = 0;  // what is left of the piece in use
    align = std::max<uint32_t>(align, 4);
    const auto whole = [](uint32_t n) {
        const uint32_t a = vm().reserve(0, n, 4, true);
        if (!a || !vm().commit(a, n, 4)) rt::trap(0, "the game's address space has no room for the runtime's own objects");
        return a;
    };
    if (bytes > 0x8000) return whole(bytes);
    uint32_t pad = (align - at % align) % align;
    if (pad + bytes > left) {
        at = whole(0x10000);
        left = 0x10000;
        pad = 0;
    }
    const uint32_t a = at + pad;
    at += pad + bytes;
    left -= pad + bytes;
    return a;
}

// ------------------------------------------------------------ modules

namespace {
std::vector<Module>& module_list() {
    static std::vector<Module> m;
    return m;
}
}  // namespace
const std::vector<Module>& modules() { return module_list(); }
void add_module(Module m) { module_list().push_back(std::move(m)); }
const Module* module_named(std::string_view name) {
    if (name.empty()) return module_list().empty() ? nullptr : &module_list().front();
    const std::string key = module_key(name);
    for (const Module& m : module_list())
        if (module_key(m.name) == key) return &m;
    return nullptr;
}

// ------------------------------------------------------------ reports

std::string describe(uint32_t a) {
    if (const Native* n = native_at(a)) return n->module.empty() ? n->name : n->module + " " + n->name;
    for (const Module& m : module_list())
        for (const Module::Section& s : m.sections)
            if (a >= s.lo && a < s.hi) return strf("%s %s %08X", m.name.c_str(), s.name.c_str(), unsigned(a));
    if (a == kReturnSentinel) return "the runtime";
    return strf("%08X", unsigned(a));
}

void set_current(rt::Context* c) { g_current = c; }
rt::Context* current_context() { return g_current; }
void at_stop(void (*action)(const char* why)) { g_at_stop.store(action); }
void run_at_stop(const char* why) {
    if (const auto action = g_at_stop.exchange(nullptr)) action(why);
}

namespace {
std::atomic<uint64_t> g_frames_shown{0};
std::vector<void (*)(rt::Context&)>& idle_hooks() {
    static std::vector<void (*)(rt::Context&)> v;
    return v;
}
}  // namespace
uint64_t frames_shown() { return g_frames_shown.load(std::memory_order_relaxed); }
void frame_shown() { g_frames_shown.fetch_add(1, std::memory_order_relaxed); }

void add_idle_hook(void (*hook)(rt::Context&)) { idle_hooks().push_back(hook); }
void idle(rt::Context& c) {
    static auto last = clock::now();
    const auto now = clock::now();
    if (now - last < std::chrono::milliseconds(16)) return;
    last = now;
    for (auto hook : idle_hooks()) hook(c);
}

}  // namespace qilin::host

namespace qilin::rt {

namespace {
// QILIN_TRACE_HLE=1 logs every native call: caller, arguments, result.
bool trace_hle() {
    static const bool trace = [] {
        const char* v = std::getenv("QILIN_TRACE_HLE");
        return v && *v && *v != '0';
    }();
    return trace;
}

void run_native(Context& c, const host::Native& n) {
    host::g_last_call.store(n.name.c_str(), std::memory_order_relaxed);
    host::t_target = n.entry.addr;
    // (put back when a longjmp or a caught exception passes through too)
    struct Tag {
        uint32_t was;
        explicit Tag(uint32_t tag) : was(std::exchange(host::t_tag, tag)) {}
        ~Tag() { host::t_tag = was; }
        Tag(const Tag&) = delete;
        Tag& operator=(const Tag&) = delete;
    } const tagged(n.tag);
    if (trace_hle()) [[unlikely]]
        std::fprintf(stderr, "%08X %s %s(%08X %08X %08X %08X %08X)\n", host::ld32(c, c.esp), n.module.c_str(), n.name.c_str(),
                     host::arg(c, 0), host::arg(c, 1), host::arg(c, 2), host::arg(c, 3), host::arg(c, 4));
    n.entry.fn(c);
    if (trace_hle()) [[unlikely]] std::fprintf(stderr, "  %s = %08X\n", n.name.c_str(), c.eax);
}
}  // namespace

const gen::Entry* native_entry(uint32_t target) {
    if (trace_hle()) return nullptr;
    const host::Native* n = host::native_at(target);
    return n && !n->tagged && !n->missing ? &n->entry : nullptr;
}

void call_unlifted(Context& c, uint32_t target) {
    if (const host::Native* n = host::native_at(target)) return run_native(c, *n);
    const auto& hle = host::reg().hle;
    if (const auto it = hle.find(target); it != hle.end()) return run_native(c, it->second);
    static std::string why;
    why = strf("no function at %s, called from %s", host::describe(target).c_str(), host::describe(host::ld32(c, c.esp)).c_str());
    trap(target, why.c_str());
}

// The same for the one target of a direct call's stub, looked up once.
void call_unlifted(Context& c, UnliftedSite& site) {
    if (const auto* known = static_cast<const host::Native*>(site.known.load())) return run_native(c, *known);
    const auto& hle = host::reg().hle;
    if (const auto it = hle.find(site.target); it != hle.end()) {
        site.known.store(&it->second);
        return run_native(c, it->second);
    }
    call_unlifted(c, site.target);
}

[[noreturn]] void trap(uint32_t guest_addr, const char* why) {
    static std::atomic<bool> stopping{false};
    if (stopping.exchange(true)) {
        std::fprintf(stderr, "qilin: stopped again at %08X: %s\n", guest_addr, why);
        std::_Exit(3);
    }
    qilin::finish_log();
    say_build_line(stderr);
    std::fprintf(stderr, "qilin: stopped at %08X: %s\n", guest_addr, why);
    if (const Context* c = host::g_current)
        std::fprintf(stderr, "  eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X\n", c->eax, c->ecx, c->edx,
                     c->ebx, c->esp, c->ebp, c->esi, c->edi);
    const std::string_view report = host::trouble_report();
    std::fwrite(report.data(), 1, report.size(), stderr);
    std::fflush(stderr);
    host::run_at_stop(why);
    qilin::report_fatal(why);
    std::_Exit(3);  // other guest threads may be blocked: no static destructors
}

}  // namespace qilin::rt
