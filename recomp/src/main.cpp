// qilin: Sid Meier's Pirates! static recompiler.
//
// <game> is your copy: the folder it is installed in, or its Pirates!.exe.
// The program and the libraries game.hpp lists are lifted into one C++
// program, each at a guest address of its own.
//
//   qilin info     <game> [--json out.json]   headers, sections, imports, exports, resources, SHA-256
//   qilin imports  <game>                     the functions it imports, by module and name
//   qilin cfg      <game> [--json out.json]   function discovery + control flow, summary
//   qilin align    <game>                     how directly-called functions are aligned, per code section
//   qilin suspects <game>                     kept functions with problems, for review
//   qilin insns    <game> [--linear] [-o out] instruction listing for the LLVM cross-check
//   qilin image    <game> <out.bin>           flat guest image (for the differential tests)
//   qilin coverage <game> [--list]            byte accounting: code / tables / padding / unknown
//       these read the program, or with --module binkw32.dll that library beside it
//   qilin lift     <game> --out <dir> [--module m] [--range lo-hi] [--only addr[,addr...]] [--inline n]
//                                             lift to C++ (generated code: never commit it);
//                                             without --module, every module game.hpp lists
//   qilin identify <folder> --json [--build <title>]
//                                             what the player's folder holds, as one JSON object
//                                             (identify.hpp): exit 0 the supported build,
//                                             3 another program or release, 2 unreadable
//
// Every command refuses a file other than the supported one (game.hpp's
// SHA-256) unless given --any-build, which reads any PE32 file named, with
// none of game.hpp's facts. Exit status is non-zero on any error; nothing
// fails silently.
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "cfg.hpp"
#include "command_line.hpp"
#include "decoder.hpp"
#include "game.hpp"
#include "game_file.hpp"
#include "identify.hpp"
#include "image.hpp"
#include "json.hpp"
#include "lifter.hpp"
#include "path.hpp"
#include "sha256.hpp"

#ifndef QILIN_VERSION
#define QILIN_VERSION "unknown"
#endif

using namespace qilin;
using game::ModuleFacts;
using game::NotLifted;
using game::Range;

namespace {

struct Failure {
    std::string message;
    int code = 1;
};

// A module as read: the file's bytes, the image at the address it is lifted
// for, and what game.hpp says of it (--any-build: nothing).
struct Module {
    const ModuleFacts* facts;
    std::string name, hash;
    bool supported = false;
    std::vector<uint8_t> file;
    Image image;
};

const ModuleFacts kNoFacts;

int usage() {
    std::print(stderr,
               "qilin " QILIN_VERSION "\n"
               "usage (<game>: the folder the game is installed in, or its Pirates!.exe):\n"
               "  qilin info     <game> [--json out.json]\n"
               "  qilin imports  <game>\n"
               "  qilin cfg      <game> [--json out.json]\n"
               "  qilin align    <game>\n"
               "  qilin suspects <game>\n"
               "  qilin insns    <game> [--linear] [-o out.txt]\n"
               "  qilin image    <game> <out.bin>\n"
               "  qilin coverage <game> [--list]   (exit 3 while any lifted byte is unaccounted for)\n"
               "  qilin lift     <game> --out <dir> [--range lo-hi] [--only addr[,addr...]] [--inline n]\n"
               "  qilin identify <folder> --json [--build <title>]\n"
               "  qilin --version | --help\n"
               "  --module <file>: a library beside the program (lift: that one only)\n"
               "  --any-build: read a file that is not the supported one\n"
               "exit status: 0 done, 1 an error, 2 a usage error, 3 a check failed, 4 not the supported build\n");
    return 2;
}

std::optional<std::string_view> opt(std::span<const std::string_view> a, std::string_view name) {
    for (size_t i = 0; i + 1 < a.size(); ++i)
        if (a[i] == name) return a[i + 1];
    return std::nullopt;
}
bool flag(std::span<const std::string_view> a, std::string_view name) { return std::ranges::contains(a, name); }

std::optional<uint32_t> parse_hex(std::string_view s) {
    if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
    uint32_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

// Addresses with commas between them; nullopt if any isn't one.
std::optional<std::vector<uint32_t>> parse_addresses(std::string_view s) {
    std::vector<uint32_t> out;
    for (size_t at = 0; at <= s.size();) {
        const size_t comma = std::min(s.find(',', at), s.size());
        const auto v = parse_hex(s.substr(at, comma - at));
        if (!v) return std::nullopt;
        out.push_back(*v);
        at = comma + 1;
    }
    return out;
}

std::optional<uint32_t> parse_dec(std::string_view s) {
    uint32_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 10);
    if (ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

constexpr std::array<std::string_view, 9> kCommands = {"info", "imports", "cfg", "align", "suspects", "insns", "lift", "image", "coverage"};

std::optional<std::string> validate_command(std::string_view command, std::span<const std::string_view> args) {
    if (!std::ranges::contains(kCommands, command)) return "unknown command: " + std::string(command);
    std::set<std::string_view> seen;
    size_t positional = 0;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto a = args[i];
        const bool takes_value = a == "--out" || a == "--json" || a == "--range" || a == "--only" || a == "--inline" || a == "-o" || a == "--module";
        const bool allowed = a == "--any-build" || a == "--module" ||
            (a == "--json" && (command == "info" || command == "cfg")) ||
            ((a == "--out" || a == "--range" || a == "--only" || a == "--inline") && command == "lift") ||
            ((a == "-o" || a == "--linear") && command == "insns") || (a == "--list" && command == "coverage");
        if (a.starts_with('-')) {
            if (!allowed) return "unsupported option for " + std::string(command) + ": " + std::string(a);
            if (!seen.insert(a).second) return "duplicate option: " + std::string(a);
            if (takes_value) {
                if (++i >= args.size() || args[i].empty() || args[i].starts_with('-')) return "missing value for " + std::string(a);
                if (a == "--inline" && !parse_dec(args[i])) return "invalid inline limit";
                if (a == "--only" && !parse_addresses(args[i])) return "invalid function address";
                if (a == "--range") {
                    const auto dash = args[i].find('-');
                    const auto lo = parse_hex(args[i].substr(0, dash));
                    const auto hi = dash == std::string_view::npos ? std::nullopt : parse_hex(args[i].substr(dash + 1));
                    if (!lo || !hi || *lo >= *hi) return "range must have increasing hexadecimal bounds";
                }
            }
        } else if (command != "image" || a.empty() || ++positional > 1) return "unexpected positional argument";
    }
    if (command == "lift" && !seen.contains("--out")) return "--out is required";
    if (command == "image" && positional != 1) return "image requires one output path";
    if (command == "lift" && seen.contains("--range") && seen.contains("--only")) return "--range and --only are mutually exclusive";
    return {};
}

// The game's own files that were read: an output path naming one of them
// (`qilin info Pirates!.exe --json Pirates!.exe`) is refused rather than
// written over.
std::vector<std::filesystem::path> g_inputs;
void refuse_input(const std::filesystem::path& out) {
    for (const std::filesystem::path& in : g_inputs) {
        std::error_code ec;
        if (std::filesystem::equivalent(out, in, ec))
            throw Failure{"refusing to write over the game's own file " + qilin::utf8_path(out) + ": choose another output path"};
    }
}

// A file whose text is unchanged is left alone, so a build after an update
// recompiles only what the update changed.
void write_file(const std::filesystem::path& path, std::string_view s) {
    refuse_input(path);
    {
        std::ifstream old(path, std::ios::binary | std::ios::ate);
        if (old && old.tellg() == std::streamoff(s.size())) {
            old.seekg(0);
            std::array<char, 16384> bytes;
            std::string_view remaining = s;
            while (!remaining.empty()) {
                const size_t size = std::min(bytes.size(), remaining.size());
                if (!old.read(bytes.data(), std::streamsize(size)) ||
                    std::string_view(bytes.data(), size) != remaining.substr(0, size))
                    break;
                remaining.remove_prefix(size);
            }
            if (remaining.empty() && old) return;
        }
    }
    std::ofstream f(path, std::ios::binary);
    if (!f) throw Failure{"cannot write " + qilin::utf8_path(path)};
    // The last bytes reach the file at the close: a full disk shows there or
    // in the write, and a cut-off generated file would otherwise fail later,
    // in the compiler.
    f.write(s.data(), std::streamsize(s.size()));
    f.close();
    if (!f) throw Failure{"cannot finish writing " + qilin::utf8_path(path) + " (is the disk full?)"};
}

using File = std::unique_ptr<FILE, int (*)(FILE*)>;
File open_out(std::optional<std::string_view> path) {
    if (!path) return File(stdout, [](FILE*) { return 0; });
    refuse_input(qilin::native_path(*path));  // (before "wb" empties it)
#ifdef _WIN32
    FILE* f = _wfopen(qilin::native_path(*path).c_str(), L"wb");
#else
    FILE* f = std::fopen(std::string(*path).c_str(), "wb");
#endif
    if (!f) throw Failure{std::format("cannot write {}", *path)};
    return File(f, &std::fclose);
}

// One line per instruction: "addr len bytes mnemonic<TAB>intel text".
void emit(FILE* out, const Decoder& dec, const Insn& i) {
    std::string hex;
    for (uint8_t b : dec.bytes(i)) std::format_to(std::back_inserter(hex), "{:02x}", b);
    std::println(out, "{:08x} {} {} {}\t{}", i.addr, i.len, hex, Decoder::mnemonic_name(i.mnem), dec.format(i));
}

// Whether lifted text uses what guest.hpp leaves out under QILIN_LIFTED_SCALAR:
// MMX and packed SSE. (One missed here wouldn't compile.)
bool uses_vectors(std::string_view text) {
    static constexpr std::string_view kVectors[] = {"rt::mmx::", "rt::addps", "rt::subps", "rt::mulps", "rt::divps", "rt::minps", "rt::maxps", "rt::shufps"};
    return std::ranges::any_of(kVectors, [&](std::string_view name) { return text.contains(name); });
}

// Indirect calls (about 13,700 sites in the game, most of them C++ virtual
// calls) look their target up at run time. A binary search of the sorted
// table takes about 14 dependent, badly predicted steps; this is an
// open-addressed hash of the same entries (Fibonacci hashing, linear
// probing, at most half full), so a lookup is usually one probe. Written
// into table.cpp with the lookup itself, and with dispatch_miss, which an
// indirect call site's own cache (gen::dispatch in guest.hpp) calls when it
// misses.
std::string dispatch_table(std::span<const uint32_t> fns) {
    int bits = 1;
    while ((size_t(1) << bits) < 2 * fns.size()) ++bits;
    const uint32_t slots = uint32_t(1) << bits, mask = slots - 1;
    auto home = [&](uint32_t a) { return uint32_t(a * 0x9E3779B1u) >> (32 - bits); };
    std::vector<uint32_t> slot(slots, 0);
    uint32_t longest = 0;
    for (uint32_t a : fns) {
        uint32_t h = home(a), probes = 1;
        while (slot[h]) h = (h + 1) & mask, ++probes;
        slot[h] = a;
        longest = std::max(longest, probes);
    }
    std::string out = std::format(
        "\n// Indirect calls: an open-addressed hash of the same entries ({} slots, Fibonacci\n"
        "// hashing, linear probing; the longest lookup of a lifted function takes {} probes).\n"
        "namespace {{\nconst Entry kSlots[] = {{\n",
        slots, longest);
    for (uint32_t h = 0; h < slots; ++h) {
        if (slot[h]) out += std::format("    {{0x{:08X}u, {}}},\n", slot[h], Lifter::name(slot[h]));
        else out += "    {},\n";
    }
    out += std::format(
        "}};\n}}  // namespace\n"
        "const Entry* lookup(uint32_t addr) {{\n"
        "    for (uint32_t h = (addr * 0x9E3779B1u) >> {}u;; h = (h + 1u) & 0x{:X}u) {{\n"
        "        const Entry& e = kSlots[h];\n"
        "        if (!e.fn) return nullptr;  // an empty slot: not lifted\n"
        "        if (e.addr == addr) return &e;\n"
        "    }}\n"
        "}}\n"
        "// An indirect call site's cache missed (gen::dispatch in guest.hpp).\n"
        "void dispatch_miss(qilin::rt::Context& c, uint32_t target, DispatchCache& cache) {{\n"
        "    if (const Entry* e = lookup(target)) {{\n"
        "        cache.store(e);\n"
        "        e->fn(c);\n"
        "    }} else if (const Entry* native = qilin::rt::native_entry(target)) {{\n"
        "        cache.store(native);\n"
        "        native->fn(c);\n"
        "    }} else {{\n"
        "        qilin::rt::call_unlifted(c, target);\n"
        "    }}\n"
        "}}\n",
        32 - bits, mask);
    return out;
}

// Functions lift independently of one another, so `qilin lift` works on
// several at once: each thread has a decoder of its own (Decoder::decode
// fills a cache) and a Lifter on it, and the caller puts the results
// together in the functions' order, so the output doesn't depend on the
// threads. The first worker is the calling thread's.
struct LiftWorker {
    std::unique_ptr<Decoder> own;  // none for the first, which uses the command's
    Lifter lifter;
};

std::vector<LiftWorker> lift_workers(const Image& image, Decoder& dec, const Conventions& conv, bool one) {
    std::vector<LiftWorker> workers;
    workers.push_back({nullptr, Lifter(dec, &conv)});
    const unsigned threads = one ? 1u : std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    while (workers.size() < threads) {
        auto own = std::make_unique<Decoder>(image);
        Lifter lifter(*own, &conv);
        workers.push_back({std::move(own), std::move(lifter)});
    }
    return workers;
}

// work(worker, k) for every k below n. What one throws is thrown here, once
// all have stopped. Where no thread can be started std::async runs its share
// when it is waited for, by when the calling thread has done it all.
template <typename Work>
void share(std::vector<LiftWorker>& workers, size_t n, const Work& work) {
    std::atomic<size_t> next{0};
    auto run = [&](LiftWorker& w) {
        try {
            for (size_t k; (k = next.fetch_add(1)) < n;) work(w, k);
        } catch (...) {
            next = n;
            throw;
        }
    };
    std::vector<std::future<void>> others;
    for (size_t j = 1; j < workers.size() && j < n; ++j) others.push_back(std::async(run, std::ref(workers[j])));
    std::exception_ptr failed;
    auto keep = [&](auto&& f) {
        try {
            f();
        } catch (...) {
            if (!failed) failed = std::current_exception();
        }
    };
    keep([&] { run(workers.front()); });
    for (auto& o : others) keep([&] { o.get(); });
    if (failed) std::rethrow_exception(failed);
}

// One module on its way through `qilin lift`.
struct ModuleLift {
    const Module* module;
    Decoder dec;
    Cfg cfg;
    Conventions conv;
    std::vector<LiftWorker> workers;
    std::vector<Function> lifted;  // by address
    std::set<uint32_t> landing_entries;  // where the runtime enters functions of conv.landings

    explicit ModuleLift(const Module& m)
        : module(&m), dec(m.image), cfg(m.image, dec, module_config(m)), conv(m.facts->conventions) {}

    static CfgConfig module_config(const Module& m);
};

// The functions the runtime can land in the middle of, and where: those with
// exception handlers, and those that call setjmp, after the call.
void find_landings(ModuleLift& l) {
    const auto& fns = l.cfg.functions();
    l.landing_entries.insert(l.cfg.handler_entries().begin(), l.cfg.handler_entries().end());
    const auto setjmp_slot = [&](const Insn& i) {
        if (i.nops < 1 || i.op[0].kind != Operand::Kind::Mem || i.op[0].base != ZYDIS_REGISTER_NONE || i.op[0].index != ZYDIS_REGISTER_NONE) return false;
        const Import* import = l.module->image.import_at(uint32_t(i.op[0].disp));
        return import && (import->name == "_setjmp3" || import->name == "_setjmp");
    };
    std::set<uint32_t> thunks;
    for (const auto& [a, fn] : fns)
        if (fn.insns.size() == 1)
            if (const Insn* i = l.dec.decode(a); i && i->is_jmp() && setjmp_slot(*i)) thunks.insert(a);
    for (const auto& [a, fn] : fns)
        for (uint32_t at : fn.insns)
            if (const Insn* i = l.dec.decode(at); i && i->is_call())
                if (const auto t = i->rel_target(); t ? thunks.contains(*t) : setjmp_slot(*i)) l.landing_entries.insert(i->end());
    for (uint32_t t : l.landing_entries) {
        bool found = false;
        for (const auto& [a, fn] : fns)
            if (t >= fn.lo && t < fn.hi && std::ranges::binary_search(fn.insns, t)) l.conv.landings.insert(a), found = true;
        if (!found) throw Failure{std::format("{:08X}, where an exception handler or a setjmp goes on, is no function's code", t), 3};
    }
}

// The analysis' settings for a module: game.hpp's, and for any image that
// data pointers may point anywhere in its code and that what it exports is a
// function.
CfgConfig ModuleLift::module_config(const Module& m) {
    CfgConfig c = m.facts->cfg;
    uint32_t lo = UINT32_MAX, hi = 0;
    for (const Section& s : m.image.sections)
        if (s.code) lo = std::min(lo, s.va), hi = std::max(hi, s.file_end());
    if (!c.dataptr_hi && lo < hi) c.dataptr_lo = lo, c.dataptr_hi = hi;
    if (c.text_regions.empty())
        for (const Section& s : m.image.sections)
            if (s.code) c.text_regions.push_back({s.name, s.va, s.file_end(), true});
    for (const Export& e : m.image.exports)
        if (e.address && m.image.code_section_at(e.address)) c.entries.push_back(e.address);
    c.entries.insert(c.entries.end(), m.image.tls.callbacks.begin(), m.image.tls.callbacks.end());
    std::ranges::sort(c.entries);
    c.entries.erase(std::unique(c.entries.begin(), c.entries.end()), c.entries.end());
    return c;
}

// game.hpp's entries must each be a function's entry. One that isn't would
// be left out of the lift without a word, so each is named: an address
// inside another function (a label of it, not an entry), or not code.
std::vector<std::string> check_entries(const Cfg& cfg, const CfgConfig& config) {
    std::vector<std::string> out;
    for (uint32_t a : config.entries) {
        if (cfg.functions().contains(a)) continue;
        std::string where = "no function's code";
        for (auto& [s0, fn] : cfg.functions())
            if (a >= fn.lo && a < fn.hi && std::ranges::binary_search(fn.insns, a)) {
                where = std::format("an instruction of the function at {:08X}", s0);
                break;
            }
        out.push_back(std::format("{:08X} (an export, or one of game.hpp's entries) isn't a function's entry: it is {}", a, where));
    }
    return out;
}

// build.cpp: what was lifted, for the loader and the reports.
std::string build_source(std::span<const Module> modules, std::span<const std::unique_ptr<ModuleLift>> lifts) {
    std::string s = "// Generated by qilin lift.\n#define QILIN_LIFTED_SCALAR 1\n#include \"guest.hpp\"\n\nnamespace qilin::gen {\n"
                    "extern const BuildModule kModules[] = {\n";
    const auto text = [](std::string_view t) {
        std::string q;
        append_json_string(q, t);  // (a C++ literal too: names and hashes are ASCII)
        return q;
    };
    for (const Module& m : modules) s += std::format("    {{{}, 0x{:08X}u, \"{}\"}},\n", text(m.name), m.image.base, m.hash);
    s += std::format("}};\nextern const size_t kModuleCount = {};\nextern const BuildRegion kBuildRegions[] = {{\n", modules.size());
    size_t regions = 0;
    for (const auto& l : lifts)
        for (const CoverageRegion& r : l->cfg.coverage()) {
            s += std::format("    {{{}, 0x{:08X}u, 0x{:08X}u}},\n", text(r.name), r.lo, r.hi);
            ++regions;
        }
    if (!regions) s += "    {\"\", 0u, 0u},\n";
    const game::BuildDescription* build = game::find_build(modules.front().hash);
    s += std::format("}};\nextern const size_t kBuildRegionCount = {};\nextern const char kBuildName[] = {};\n}}  // namespace qilin::gen\n",
                     regions, text(build ? build->name : ""));
    return s;
}

int cmd_lift(std::span<const Module> modules, std::span<const std::string_view> args) {
    std::vector<Range> ranges;
    if (auto r = opt(args, "--range")) {
        const auto dash = r->find('-');
        ranges = {{*parse_hex(r->substr(0, dash)), *parse_hex(r->substr(dash + 1))}};
    }
    std::vector<uint32_t> only;
    if (auto o = opt(args, "--only")) only = *parse_addresses(*o);
    const auto wanted = [&](uint32_t a) {
        if (!only.empty()) return std::ranges::contains(only, a);
        return ranges.empty() || (a >= ranges[0].lo && a < ranges[0].hi);
    };

    // The output folder first: a path that can't be one is said before the analysis.
    const std::string_view outdir = *opt(args, "--out");
    const std::filesystem::path dir = native_path(outdir);
    {
        std::error_code ec;
        if (std::filesystem::exists(dir, ec) && !std::filesystem::is_directory(dir, ec))
            throw Failure{std::format("--out {} is a file, not a folder", outdir)};
        std::filesystem::create_directories(dir, ec);
        if (ec) throw Failure{std::format("cannot make the output folder {}: {}", outdir, ec.message())};
    }

    std::vector<std::unique_ptr<ModuleLift>> lifts;
    for (const Module& m : modules) lifts.push_back(std::make_unique<ModuleLift>(m));
    {
        std::vector<std::future<void>> runs;  // (each has a decoder of its own)
        for (auto& l : lifts) runs.push_back(std::async([&l] { l->cfg.run(); }));
        for (auto& r : runs) r.get();
    }
    std::vector<std::string> bad;
    for (const auto& l : lifts) {
        for (std::string& b : check_entries(l->cfg, ModuleLift::module_config(*l->module))) bad.push_back(l->module->name + ": " + b);
        for (const auto* set : {&l->conv.stack_glue, &l->conv.returns_past_caller, &l->conv.before_entry, &l->conv.after_return})
            for (uint32_t a : *set)
                if (!l->cfg.functions().contains(a)) bad.push_back(std::format("no function starts at {:08X}, which game.hpp's conventions name", a));
    }
    // --only names functions' entries, or they wouldn't be lifted (and the
    // output would hold none of them without a word).
    for (uint32_t a : only)
        if (std::ranges::none_of(lifts, [&](const auto& l) { return l->cfg.functions().contains(a); }))
            bad.push_back(std::format("--only {:08X}: no function starts there (`qilin cfg --json` lists them)", a));
    if (!bad.empty()) {
        for (const auto& b : bad) std::println(stderr, "qilin: error: {}", b);
        return 3;
    }
    for (auto& l : lifts) find_landings(*l);
    for (auto& l : lifts) l->workers = lift_workers(l->module->image, l->dec, l->conv, !only.empty());

    // Two passes: the first finds what lifts and what each function's code
    // references (Lifter::Refs); the second writes them with the registers
    // a direct callee can't touch kept in the caller's locals over the call.
    std::vector<uint32_t> done;
    std::set<uint32_t> called;  // direct call and tail-call targets of lifted code
    std::map<std::string, int> buckets;
    std::string failures, skipped;
    size_t total = 0, failed = 0, left_out = 0;
    // For the difftest, one address per line: entries inside a lifted
    // function (secondary.txt), and targets only ever jumped to
    // (tail_only.txt). Those that run in another function's frame can't be
    // given that frame by a trial.
    std::string secondary;
    std::set<uint32_t> direct_calls, tail_targets;
    std::unordered_map<uint32_t, Lifter::Refs> refs;
    using First = std::expected<Lifter::Refs, LiftFailure>;
    const auto first_pass = [](Lifter& l, const Function& fn) -> First {
        Lifter::Refs ref;
        if (auto r = l.lift(fn, &ref); !r) return std::unexpected(std::move(r.error()));
        return ref;
    };
    const auto not_lifted = [](const ModuleLift& l, uint32_t a) -> const NotLifted* {
        for (const NotLifted& n : l.module->facts->not_lifted)
            if (a >= n.lo && a < n.hi) return &n;
        return nullptr;
    };
    const auto add_lifted = [&](ModuleLift& l, const Function& fn, First&& r) {
        ++total;
        if (!r) {
            if (const NotLifted* n = not_lifted(l, fn.start)) {
                skipped += std::format("{:08X} {} ({})\n", fn.start, n->why, r.error().message());
                ++left_out;
                return;
            }
            failures += r.error().message() + '\n';
            buckets[r.error().category()]++;
            ++failed;
            return;
        }
        l.lifted.push_back(fn);
        refs[fn.start] = std::move(*r);
        done.push_back(fn.start);
        for (const auto* set : {&fn.calls, &fn.tails}) called.insert(set->begin(), set->end());
        direct_calls.insert(fn.calls.begin(), fn.calls.end());
        tail_targets.insert(fn.tails.begin(), fn.tails.end());
    };
    for (auto& l : lifts) {
        const auto& fns = l->cfg.functions();
        std::vector<const Function*> todo;
        for (const auto& [a, fn] : fns) {
            if (!wanted(a)) continue;
            todo.push_back(&fn);
        }
        std::vector<First> results(todo.size());
        share(l->workers, todo.size(), [&](LiftWorker& w, size_t k) { results[k] = first_pass(w.lifter, *todo[k]); });
        for (size_t k = 0; k < todo.size(); ++k) add_lifted(*l, *todo[k], std::move(results[k]));
        if (!only.empty() || !ranges.empty()) continue;

        // Entries inside a function: game.hpp's, those the runtime lands at
        // (the catch and __except blocks, where a catch goes on, a setjmp's
        // return), and jumps into the middle of a lifted function (shared exits
        // such as `call __SEH_epilog; ret`). Each gets a function of its own
        // from there to the containing function's end.
        std::set<uint32_t> tried;  // each such entry once: one that doesn't lift is reported, not tried again
        const auto add_inside = [&](uint32_t t) {
            if (fns.contains(t) || refs.contains(t) || !tried.insert(t).second) return false;
            auto fn = l->cfg.entry_inside(t);
            if (!fn) return false;
            First r = first_pass(l->workers.front().lifter, *fn);
            if (r) secondary += std::format("{:08x}\n", t);
            add_lifted(*l, *fn, std::move(r));
            return true;
        };
        for (uint32_t t : l->module->facts->cfg.secondary_entries) add_inside(t);
        for (uint32_t t : l->landing_entries) add_inside(t);
        for (bool more = true; more;) {
            more = false;
            for (uint32_t t : std::vector<uint32_t>(called.begin(), called.end())) more |= add_inside(t);
        }
        std::ranges::sort(l->lifted, {}, &Function::start);
    }
    std::ranges::sort(done);

    const std::unordered_map<uint32_t, uint32_t> touched = Lifter::close(refs);
    // What each function adds to esp, where proven: a direct call to one
    // computes esp after it instead of reading it back.
    std::unordered_map<uint32_t, uint32_t> pops;
    // Small leaves run in their callers (Lifter::Inline): each file gets a
    // copy of those its functions call, ahead of them.
    // --inline n: leaves of at most n instructions (0: none).
    const size_t inline_max = opt(args, "--inline") ? *parse_dec(*opt(args, "--inline")) : Lifter::kInlineMaxInsns;
    std::unordered_map<uint32_t, Lifter::Inline> inl;
    for (auto& l : lifts) {
        Lifter& lifter = l->workers.front().lifter;
        for (LiftWorker& w : l->workers) w.lifter.set_touched(&touched);
        pops.merge(lifter.stack_effects(l->lifted));
    }
    for (auto& l : lifts) {
        for (LiftWorker& w : l->workers) w.lifter.set_stack(&pops);
        for (const Function& fn : l->lifted) {
            if (!Lifter::inlinable(fn, refs.at(fn.start), &l->conv, inline_max)) continue;
            auto r = l->workers.front().lifter.lift_inline(fn);
            if (!r) {
                std::println(stderr, "qilin: error: {:08X} lifted, then not as a leaf to run inline: {}", fn.start, r.error().message());
                return 3;
            }
            inl.emplace(fn.start, std::move(*r));
        }
    }

    std::string chunk;
    std::set<uint32_t> chunk_callees, chunk_inl;  // what the chunk's functions call by name, and run inline
    int nchunk = 0;
    size_t in_chunk = 0, inline_sites = 0;
    std::set<uint32_t> inlined_any;
    const auto flush = [&] {
        if (chunk.empty()) return;
        std::string copies;
        for (const uint32_t a : chunk_inl) copies += inl.at(a).text + '\n';
        chunk = copies + chunk;
        // Nearly every file is without vector operations, and compiles sooner
        // without their headers; and each declares the functions it calls
        // (functions.hpp has the whole game's, to compile in every file).
        std::string declared;
        for (const uint32_t a : chunk_callees) declared += std::format("void {}(qilin::rt::Context&);\n", Lifter::name(a));
        if (!declared.empty()) declared += '\n';
        write_file(dir / Lifter::chunk_name(nchunk++),
                   std::string("// Generated by qilin lift. Do not edit, do not commit.\n") +
                   (uses_vectors(chunk) ? "" : "#define QILIN_LIFTED_SCALAR 1\n") +
                   "#include \"guest.hpp\"\n" + (chunk.contains("rt::resumable<") ? "#include \"guest_unwind.hpp\"\n\n" : "\n") +
                   "namespace qilin::gen {\nnamespace rt = qilin::rt;\n\n" + declared + chunk + "}  // namespace qilin::gen\n");
        chunk_callees.clear();
        chunk_inl.clear();
        chunk.clear();
        in_chunk = 0;
    };
    // A file ends at 200 functions or 2 MB of text, whichever comes first:
    // Direct3DX's and the video library's functions are long, and a compiler's
    // memory goes by the file. (kit/game.txt's compile_memory_mb counts on it.)
    // A few files' worth of functions at a time, so that the text of only
    // those is in memory.
    constexpr size_t kFileFunctions = 200, kFileBytes = size_t(2) << 20, kAtOnce = 8 * kFileFunctions;
    struct Second {
        std::expected<std::string, LiftFailure> text;
        Lifter::Refs used;
    };
    for (auto& l : lifts) {
        for (LiftWorker& w : l->workers) w.lifter.set_inline(&inl);
        // Written in the order of their addresses, but the busy ones first.
        std::vector<const Function*> order;
        for (const Function& f : l->lifted) order.push_back(&f);
        const auto busy = [](const Function* f) {
            return std::ranges::find(game::kBusyFunctions, f->start) - std::begin(game::kBusyFunctions);
        };
        std::ranges::stable_sort(order, {}, busy);
        std::vector<Second> second;
        for (size_t n = 0; n < l->lifted.size(); ++n) {
            if (n % kAtOnce == 0) {
                second.assign(std::min(kAtOnce, l->lifted.size() - n), {});
                share(l->workers, second.size(),
                      [&](LiftWorker& w, size_t k) { second[k].text = w.lifter.lift(*order[n + k], &second[k].used); });
            }
            auto& [text, used] = second[n % kAtOnce];
            if (!text) {
                std::println(stderr, "qilin: error: {:08X} lifted, then not with its callees' registers known: {}",
                             order[n]->start, text.error().message());
                return 3;
            }
            chunk_inl.insert(used.inlined.begin(), used.inlined.end());
            chunk_callees.insert(used.callees.begin(), used.callees.end());
            inlined_any.insert(used.inlined.begin(), used.inlined.end());
            inline_sites += used.inlined.size();
            chunk += *text + '\n';
            if (++in_chunk == kFileFunctions || chunk.size() >= kFileBytes) flush();
        }
        flush();  // (a module's functions are in files of its own)
    }
    // Chunks a bigger lift wrote before (into the same folder) go, or they'd
    // be built too: lifted_NNN.cpp with any number of digits (past 999
    // chunks the names grow a digit).
    {
        std::error_code ec;
        std::vector<std::filesystem::path> stale;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec))
            if (const auto k = Lifter::chunk_index(utf8_path(e.path().filename())); k && *k >= nchunk) stale.push_back(e.path());
        for (const auto& path : stale)
            if (std::error_code rm; !std::filesystem::remove(path, rm) && rm)
                throw Failure{std::format("cannot remove the stale chunk {}: {}", utf8_path(path), rm.message())};
    }

    // Targets without a lifted body get a stub that forwards to
    // rt::call_unlifted, so every direct call links.
    std::vector<uint32_t> stubs;
    std::ranges::set_difference(called, done, std::back_inserter(stubs));
    std::string decls = "// Generated by qilin lift.\n#pragma once\n#include \"guest.hpp\"\n\nnamespace qilin::gen {\n";
    for (uint32_t a : done) decls += std::format("void {}(qilin::rt::Context&);\n", Lifter::name(a));
    decls += "// Stubs: no lifted body.\n";
    for (uint32_t a : stubs) decls += std::format("void {}(qilin::rt::Context&);\n", Lifter::name(a));
    decls += "}  // namespace qilin::gen\n";
    write_file(dir / "functions.hpp", decls);
    std::string stub_src = "// Generated by qilin lift.\n#define QILIN_LIFTED_SCALAR 1\n#include \"functions.hpp\"\n\nnamespace qilin::gen {\n";
    for (uint32_t a : stubs)
        stub_src += std::format("void {}(qilin::rt::Context& c) {{ static constinit qilin::rt::UnliftedSite site{{0x{:08X}u}}; "
                                "qilin::rt::call_unlifted(c, site); }}\n", Lifter::name(a), a);
    stub_src += "}  // namespace qilin::gen\n";
    write_file(dir / "stubs.cpp", stub_src);

    // The function table, sorted by address, and the hash indirect calls use.
    std::string table = "// Generated by qilin lift.\n#define QILIN_LIFTED_SCALAR 1\n#include \"functions.hpp\"\n\nnamespace qilin::gen {\n";
    table += "extern const Entry kFunctions[] = {\n";
    for (uint32_t a : done) table += std::format("    {{0x{:08X}u, {}}},\n", a, Lifter::name(a));
    table += std::format("    {{0u, nullptr}}}};\nextern const size_t kFunctionCount = {};\n", done.size());
    table += dispatch_table(done);
    table += "}  // namespace qilin::gen\n";
    write_file(dir / "table.cpp", table);
    write_file(dir / "build.cpp", build_source(modules, lifts));
    write_file(dir / "failures.txt", failures);
    write_file(dir / "not_lifted.txt", skipped);
    write_file(dir / "secondary.txt", secondary);
    std::string tail_only;
    for (uint32_t t : tail_targets)
        if (!direct_calls.contains(t) && std::ranges::binary_search(done, t)) tail_only += std::format("{:08x}\n", t);
    write_file(dir / "tail_only.txt", tail_only);
    // What the difftest's call stand-ins and its coverage need of each
    // function: the registers its callees and it can touch (Lifter::Refs),
    // what it adds to esp if proven (else -1), whether it runs inline, its
    // code as ranges, and its jump tables' targets.
    std::string facts;
    for (const auto& l : lifts)
        for (const Function& fn : l->lifted) {
            const auto p = pops.find(fn.start);
            facts += std::format("{:08x} {:x} {} {}", fn.start, touched.at(fn.start),
                                 p == pops.end() ? -1 : int(p->second), inl.contains(fn.start) ? 'i' : '-');
            for (size_t k = 0; k < fn.insns.size();) {
                const uint32_t lo = fn.insns[k];
                uint32_t hi = lo;
                while (k < fn.insns.size() && fn.insns[k] == hi) hi = l->dec.decode(fn.insns[k++])->end();
                if (hi == lo) hi = l->dec.decode(fn.insns[k++])->end();  // (an instruction inside another)
                facts += std::format(" {:x}-{:x}", lo, hi);
            }
            for (const JumpTable& t : fn.jtabs) {
                facts += std::format(" j{:x}", t.at);
                for (const uint32_t x : t.targets) facts += std::format(",{:x}", x);
            }
            for (const RegisterJump& t : fn.rjmps) {
                facts += std::format(" j{:x}", t.at);
                for (const uint32_t x : t.targets) facts += std::format(",{:x}", x);
            }
            facts += '\n';
        }
    write_file(dir / "functions.txt", facts);
    // The build's facts the difftest needs (tools/difftest/settings.py), so
    // that it never keeps a copy of game.hpp's: the modules, their code
    // sections, the hand-written conventions.
    {
        JsonWriter j(true);
        j.begin_object().key("modules").begin_array();
        for (const Module& m : modules)
            j.begin_object().kv("name", m.name).kv("lo", m.image.base).kv("hi", m.image.image_end()).end_object();
        j.end_array().key("code").begin_array();
        for (const Module& m : modules)
            for (const Section& sec : m.image.sections)
                if (sec.code) j.begin_object().kv("name", sec.name).kv("lo", sec.va).kv("hi", sec.end()).end_object();
        j.end_array().key("libraries").begin_array().end_array();
        const auto addrs = [&](std::string_view name, auto member) {
            j.key(name).begin_array();
            for (const auto& l : lifts)
                for (uint32_t addr : l->conv.*member) j.value(addr);
            j.end_array();
        };
        const auto masks = [&](std::string_view name, auto member) {
            j.key(name).begin_array();
            for (const auto& l : lifts)
                for (auto [addr, mask] : l->conv.*member) j.begin_array().value(addr).value(mask).end_array();
            j.end_array();
        };
        addrs("stack_glue", &Conventions::stack_glue);
        addrs("returns_past_caller", &Conventions::returns_past_caller);
        masks("flags_in", &Conventions::flags_in);
        masks("flags_out", &Conventions::flags_out);
        j.end_object();
        write_file(dir / "conventions.json", j.str() + '\n');
    }

    std::println("lifted {} of {} functions ({} call targets without a lifted body get stubs)", done.size(), total, stubs.size());
    for (const auto& l : lifts) std::println("  {}: {} at {:08X}", l->module->name, l->lifted.size(), l->module->image.base);
    if (left_out) std::println("  {} more aren't lifted, for the reasons in not_lifted.txt", left_out);
    std::println("  {} small leaves run inline at {} calls ({} could)", inlined_any.size(), inline_sites, inl.size());
    std::println("  {} functions return with esp moved by a proven amount", pops.size());
    std::println("  {} files", nchunk);
    std::vector<std::pair<int, std::string>> rs;
    for (auto& [w, n] : buckets) rs.emplace_back(n, w);
    std::ranges::sort(rs, std::greater{});
    for (auto& [n, w] : rs | std::views::take(25)) std::println("  {:5}  {}", n, w);
    // The supported build lifts whole: a function that stops doing so is an
    // error, unless game.hpp says why it isn't lifted.
    if (failed && modules.front().supported && only.empty() && ranges.empty()) {
        std::println(stderr, "qilin: error: {} functions don't lift (failures.txt), and game.hpp gives no reason for them", failed);
        return 3;
    }
    return 0;
}

// The launcher's contract (identify.hpp): JSON whatever happens, and only
// exit codes 0, 3 and 2.
int cmd_identify(int argc, char** argv) {
    std::optional<std::string> path, build;
    bool json = false;
    std::string problem;
    for (int i = 2; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--json") json = true;
        else if (a == "--build" && i + 1 < argc) build = argv[++i];
        else if (a == "--build") {
            if (problem.empty()) problem = "identify: --build needs a build's title";
        }
        else if (!a.starts_with("-") && !path) path = std::string(a);
        else if (problem.empty()) problem = std::format("identify: unexpected argument {}", a);
    }
    if (problem.empty() && (!path || path->empty())) problem = "identify takes one folder";
    if (problem.empty() && !json) problem = "identify needs --json";
    Identity id;
    if (!problem.empty()) {
        id.message = problem;
    } else {
        try {
            id = identify(native_path(*path), build.value_or(""));
        } catch (const std::exception& e) {
            id = Identity{};
            id.message = std::format("The recompiler failed: {}.", e.what());
        }
    }
    std::print("{}", to_json(id));
    std::fflush(stdout);
    return id.code;
}

// The modules a command reads: the program, the one --module names, or with
// `all` every one game.hpp lists.
std::vector<Module> load_modules(const std::string& path, std::span<const std::string_view> args, bool all) {
    const bool any_build = flag(args, "--any-build");
    const auto executable = find_executable(native_path(path));
    if (!executable) throw Failure{executable.error()};
    const auto read = [&](const std::filesystem::path& p, const ModuleFacts* facts) {
        g_inputs.push_back(p);
        auto bytes = read_module_file(p);
        if (!bytes) throw Failure{bytes.error()};
        const std::string hash = sha256_hex(*bytes);
        bool supported = facts && hash == facts->sha256;
        if (!supported)  // named directly: a library by its own path
            for (const ModuleFacts& m : game::modules())
                if (m.sha256 == hash) facts = &m, supported = true;
        if (!supported && !any_build)
            throw Failure{std::format("{} is not the supported build of {}.\n  its SHA-256: {}\n  {}: {}", utf8_path(p), game::kTitle, hash,
                                      facts ? facts->file : game::kExecutable, facts ? facts->sha256 : game::kBuilds[0].sha256), 4};
        if (any_build) supported = false;
        auto image = Image::parse(*bytes, supported ? facts->base : 0);
        if (!image) throw Failure{utf8_path(p) + ": " + image.error()};
        return Module{supported ? facts : &kNoFacts, utf8_path(p.filename()), hash, supported, std::move(*bytes), std::move(*image)};
    };
    const auto library = [&](std::string_view name, const ModuleFacts* facts) {
        const auto found = find_in_folder(executable->parent_path(), name);
        if (!found) throw Failure{found.error()};
        if (found->empty()) throw Failure{std::format("{} isn't beside {}", name, utf8_path(executable->filename()))};
        return read(*found, facts);
    };
    std::vector<Module> out;
    if (const auto name = opt(args, "--module")) {
        out.push_back(library(*name, nullptr));
        return out;
    }
    out.push_back(read(*executable, nullptr));
    if (all && out.front().supported && out.front().facts == &game::modules().front())
        for (const ModuleFacts& m : game::modules() | std::views::drop(1)) out.push_back(library(m.file, &m));
    return out;
}

int run(std::string_view cmd, const std::string& path, std::span<const std::string_view> args) {
    const std::vector<Module> modules = load_modules(path, args, cmd == "lift");
    if (cmd == "lift") return cmd_lift(modules, args);
    const Module& module = modules.front();
    const Image& image = module.image;
    if (cmd == "info") {
        const std::string js = image.to_json();
        if (auto p = opt(args, "--json")) write_file(native_path(*p), js);
        std::println("{}", js);
        std::println("file size: {} bytes", module.file.size());
        std::println("sha256: {}", module.hash);
        std::println("build: {}", module.supported ? "the supported build" : "NOT the supported build");
        return 0;
    }
    if (cmd == "imports") {
        std::map<std::string, size_t> counts;
        for (const Import& i : image.imports) {
            std::println("{:08x}  {}  {}", i.slot, i.module, i.name);
            ++counts[i.module];
        }
        for (const auto& [name, n] : counts) std::println("{:5}  {}", n, name);
        std::println("{} imports from {} modules", image.imports.size(), counts.size());
        return 0;
    }
    if (cmd == "image") {
        std::string_view output;
        for (size_t k = 0; k < args.size(); ++k) {
            if (args[k] == "--module") ++k;
            else if (!args[k].starts_with('-')) output = args[k];
        }
        write_file(native_path(output), std::string_view(reinterpret_cast<const char*>(image.image().data()), image.image().size()));
        std::println("base {:08x} size {}", image.base, image.image().size());
        return 0;
    }
    Decoder dec(image);
    if (cmd == "align") {
        // Where directly-called functions start, modulo 16, per code section:
        // what game.hpp's aligned regions are drawn from.
        Cfg cfg(image, dec, ModuleLift::module_config(module));
        cfg.run();
        std::set<uint32_t> called;
        for (auto& [a, fn] : cfg.functions()) called.insert(fn.calls.begin(), fn.calls.end());
        std::map<std::string, std::array<uint32_t, 16>> hist;
        for (uint32_t t : called)
            if (const Section* sec = image.code_section_at(t)) ++hist[sec->name][t % 16];
        std::println("{:<10} {:>7}  {:>7} {:>7} {:>7}  {}", "section", "called", "16", "8", "4", "by address modulo 16");
        for (auto& [name, h] : hist) {
            uint32_t n = 0, a8 = 0, a4 = 0;
            std::string mods;
            for (uint32_t m = 0; m < 16; ++m) {
                n += h[m];
                if (m % 8 == 0) a8 += h[m];
                if (m % 4 == 0) a4 += h[m];
                mods += std::format(" {}", h[m]);
            }
            std::println("{:<10} {:>7}  {:>6}% {:>6}% {:>6}% {}", name, n, percent(h[0], n, 1), percent(a8, n, 1), percent(a4, n, 1), mods);
        }
        return 0;
    }
    if (cmd == "cfg") {
        Cfg cfg(image, dec, ModuleLift::module_config(module));
        cfg.run();
        std::print("{}", cfg.summary());
        if (auto p = opt(args, "--json")) write_file(native_path(*p), cfg.to_json());
        return 0;
    }
    if (cmd == "suspects") {
        Cfg cfg(image, dec, ModuleLift::module_config(module));
        cfg.run();
        for (auto& s : cfg.suspects()) {
            const Section* sec = image.code_section_at(s.start);
            std::println("{:08x} {:<8} {}", s.start, sec ? sec->name : "?", s.why);
        }
        for (uint32_t c : cfg.conflicts()) std::println("{:08x} call target inside another instruction", c);
        return 0;
    }
    if (cmd == "insns") {
        File out = open_out(opt(args, "-o"));
        if (flag(args, "--linear")) {
            // Linear sweep of every code section; undecodable bytes are listed as "bad"
            // with up to 15 following bytes (within the section) so a checker can confirm.
            Insn ins;
            for (auto& s : image.sections) {
                if (!s.code) continue;
                for (uint32_t a = s.va, end = s.file_end(); a < end;) {
                    if (dec.decode_uncached(a, ins) && ins.end() <= end) {
                        emit(out.get(), dec, ins);
                        a = ins.end();
                    } else {
                        std::string hex;
                        for (uint32_t k = 0; k < 15 && a + k < end; ++k) std::format_to(std::back_inserter(hex), "{:02x}", image.u8(a + k));
                        std::println(out.get(), "{:08x} 0 {} bad\t(bad)", a, hex);
                        a += 1;
                    }
                }
            }
        } else {
            Cfg cfg(image, dec, ModuleLift::module_config(module));
            cfg.run();
            for (uint32_t a : cfg.all_instructions()) emit(out.get(), dec, *dec.decode(a));
        }
        // A full disk or a closed pipe: said, not a listing cut short in silence.
        if (std::fflush(out.get()) != 0 || std::ferror(out.get())) throw Failure{std::format("cannot write {}", opt(args, "-o").value_or("the listing"))};
        return 0;
    }
    if (cmd == "coverage") {
        Cfg cfg(image, dec, ModuleLift::module_config(module));
        cfg.run();
        const bool list = flag(args, "--list");
        std::println("{:<12} {:>7} {:>9} {:>8} {:>8} {:>8}  {:>8}", "region", "lifted", "code", "tables", "padding", "UNKNOWN", "accounted");
        uint64_t lifted_unknown = 0;
        for (auto& r : cfg.coverage()) {
            const uint64_t total = r.code + r.table + r.padding + r.unknown;
            std::println("{:<12} {:>7} {:>9} {:>8} {:>8} {:>8}  {:>8}%", r.name, r.lifted ? "yes" : "no", r.code, r.table,
                         r.padding, r.unknown, percent(total - r.unknown, total, 3));
            if (r.lifted) lifted_unknown += r.unknown;
            if (list && r.lifted)
                for (auto& g : r.unknown_spans) std::println("    unknown {:08x} +{}", g.addr, g.size);
        }
        std::println("unknown bytes in lifted regions: {}", lifted_unknown);
        return lifted_unknown ? 3 : 0;
    }
    return usage();
}

}  // namespace

int main(int argc, char** argv) {
    const qilin::CommandLine command_line(argc, argv);
    argc = command_line.count(); argv = command_line.values();
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h" || std::string_view(argv[1]) == "help")) {
        usage();
        return 0;
    }
    if (argc == 2 && (std::string_view(argv[1]) == "--version" || std::string_view(argv[1]) == "version")) {
        std::println("qilin {}", QILIN_VERSION);
        return 0;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "identify") return cmd_identify(argc, argv);
    if (argc == 2) {
        // What's wrong, then how it's used.
        const std::string_view command = argv[1];
        if (!std::ranges::contains(kCommands, command)) std::println(stderr, "qilin: unknown command: {}", command);
        else std::println(stderr, "qilin: {} needs the game: its folder, or its Pirates!.exe", command);
    }
    if (argc < 3) return usage();
    const std::vector<std::string_view> args(argv + 3, argv + argc);
    if (std::ranges::contains(kCommands, std::string_view(argv[1])) && std::string_view(argv[2]).starts_with('-')) {
        std::println(stderr, "qilin: the game comes right after the command, before {}: qilin {} <game> [options]", argv[2], argv[1]);
        return 2;
    }
    if (const auto error = validate_command(argv[1], args)) {
        std::println(stderr, "qilin: {}", *error);
        return 2;
    }
    try {
        const int code = run(argv[1], argv[2], args);
        // Standard output that couldn't be written (a full disk, a closed
        // pipe) is a failure, not a success with half the output.
        if (std::fflush(stdout) != 0 || std::ferror(stdout)) {
            std::println(stderr, "qilin: error: cannot write the output");
            return 1;
        }
        return code;
    } catch (const Failure& f) {
        std::println(stderr, "qilin: error: {}", f.message);
        return f.code;
    } catch (const std::exception& e) {
        // std::print throws when standard output fails (a pipe its reader
        // closed, `| head`): that's the output, not qilin, going wrong.
        if (std::ferror(stdout)) std::println(stderr, "qilin: error: cannot write the output ({})", e.what());
        else std::println(stderr, "qilin: internal error: {}", e.what());
    }
    return 1;
}
