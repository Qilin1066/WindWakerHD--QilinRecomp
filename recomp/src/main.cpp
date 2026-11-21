// qilin: The Wind Waker HD (Wii U) static recompiler (work in progress).
//
// <game> is the game's executable however you have it: the .rpx itself, a
// folder that holds code/ (a dump's layout), or a .wua archive.
//
//   qilin info    <game> [--json out.json]   SHA-256, supported build, entry point, sections, imports
//   qilin imports <game>                     every library imported and each name taken from it
//   qilin symbols <game> [-o out.txt]        the symbol table
//   qilin insns   <game> [-o out.txt]        every word of the code sections, decoded
//                                            (for the binutils cross-check)
//   qilin disasm  <words.bin> [--base addr] [-o out.txt]
//                                            a file of big-endian words, decoded (encoding sweep)
//   qilin profile <game>                     instruction profile of the code sections
//   qilin cfg     <game> [--json out.json]   function discovery + control flow, summary
//   qilin coverage <game> [--list]           word accounting of the code: code / padding / dead / unknown
//   qilin suspects <game>                    functions with problems, for review
//   qilin wua     <file.wua>                 what a .wua archive holds
//   qilin extract <file.wua> -o <folder> [--only prefix]
//                                            its files (or those under a prefix) written out
//
// --title picks a title when a .wua holds more than one with an executable.
// Listings are one line per word: address, word, text ("0200310c 4e800020 bclr 20,lt,0").
// Exit status is non-zero on any error; nothing fails silently.
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bytes.hpp"
#include "cfg.hpp"
#include "decoder.hpp"
#include "image.hpp"
#include "rpx.hpp"
#include "wua.hpp"

#ifndef QILIN_VERSION
#define QILIN_VERSION "unknown"
#endif

using namespace qilin;
namespace fs = std::filesystem;

namespace {

struct Failure {
    std::string message;
};

int usage() {
    std::print(stderr,
               "qilin " QILIN_VERSION "\n"
               "usage (<game>: the .rpx, a folder holding code/, or a .wua):\n"
               "  qilin info    <game> [--json out.json]\n"
               "  qilin imports <game>\n"
               "  qilin symbols <game> [-o out.txt]\n"
               "  qilin insns   <game> [-o out.txt]\n"
               "  qilin disasm  <words.bin> [--base addr] [-o out.txt]\n"
               "  qilin profile <game>\n"
               "  qilin cfg     <game> [--json out.json]\n"
               "  qilin coverage <game> [--list]\n"
               "  qilin suspects <game>\n"
               "  qilin wua     <file.wua>\n"
               "  qilin extract <file.wua> -o <folder> [--only prefix]\n"
               "  qilin --version\n"
               "options: --title <folder in the .wua>\n");
    return 2;
}

struct Args {
    std::string command, input;
    std::optional<std::string> out, json, title, only;
    uint32_t base = 0;
    bool list = false;
};

uint32_t parse_u32(std::string_view s) {
    int radix = 10;
    if (s.starts_with("0x") || s.starts_with("0X")) {
        s.remove_prefix(2);
        radix = 16;
    }
    uint32_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, radix);
    if (ec != std::errc{} || end != s.data() + s.size()) throw Failure{std::format("not a number: {}", s)};
    return v;
}

Args parse_args(std::span<char*> argv) {
    Args a;
    a.command = argv[1];
    for (size_t i = 2; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argv.size()) throw Failure{std::format("{} needs a value", arg)};
            return argv[++i];
        };
        if (arg == "-o") a.out = value();
        else if (arg == "--json") a.json = value();
        else if (arg == "--base") a.base = parse_u32(value());
        else if (arg == "--title") a.title = value();
        else if (arg == "--only") a.only = value();
        else if (arg == "--list") a.list = true;
        else if (arg.starts_with("-")) throw Failure{std::format("unknown option {}", arg)};
        else if (a.input.empty()) a.input = arg;
        else throw Failure{std::format("unexpected argument {}", arg)};
    }
    if (a.input.empty()) throw Failure{"missing input file"};
    return a;
}

bool ends_with_nocase(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() &&
           std::ranges::equal(s.substr(s.size() - suffix.size()), suffix, [](char x, char y) {
               return (x >= 'A' && x <= 'Z' ? static_cast<char>(x + 32) : x) == y;
           });
}

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return s;
}

Wua open_wua(const std::string& path) {
    auto wua = Wua::open(path);
    if (!wua) throw Failure{std::format("{}: {}", path, wua.error())};
    return std::move(*wua);
}

// The .rpx of a .wua: code/<name>.rpx under a top-level title folder.
std::vector<uint8_t> rpx_from_wua(const Args& a) {
    Wua wua = open_wua(a.input);
    std::vector<const Wua::Entry*> found;
    for (const Wua::Entry& e : wua.entries()) {
        if (!e.file || !ends_with_nocase(e.path, ".rpx")) continue;
        const size_t first = e.path.find('/');
        if (first == e.path.npos || e.path.find('/', first + 1) != e.path.rfind('/')) continue;
        if (!ends_with_nocase(e.path.substr(0, e.path.rfind('/')), "/code")) continue;
        if (a.title && e.path.substr(0, first) != *a.title) continue;
        found.push_back(&e);
    }
    if (found.empty()) throw Failure{std::format("{}: no <title>/code/*.rpx inside", a.input)};
    if (found.size() > 1) {
        std::string list;
        for (const Wua::Entry* e : found) list += "\n  " + e->path;
        throw Failure{std::format("{}: more than one executable; choose its folder with --title:{}", a.input, list)};
    }
    auto bytes = wua.read(*found[0]);
    if (!bytes) throw Failure{std::format("{}: {}", a.input, bytes.error())};
    return std::move(*bytes);
}

Rpx load_game(const Args& a) {
    std::expected<Rpx, std::string> rpx = std::unexpected(std::string());
    std::error_code ec;
    if (fs::is_directory(a.input, ec)) {
        // A dump's folder (code/, content/, meta/), or code/ itself.
        fs::path code = fs::path(a.input) / "code";
        if (!fs::is_directory(code, ec)) code = a.input;
        std::vector<fs::path> found;
        for (const auto& entry : fs::directory_iterator(code))
            if (entry.is_regular_file() && ends_with_nocase(entry.path().filename().string(), ".rpx"))
                found.push_back(entry.path());
        if (found.size() != 1)
            throw Failure{std::format("{}: expected one .rpx in {}, found {}", a.input, code.string(), found.size())};
        rpx = Rpx::load(found[0]);
    } else if (ends_with_nocase(a.input, ".wua")) {
        rpx = Rpx::parse(rpx_from_wua(a));
    } else {
        rpx = Rpx::load(a.input);
    }
    if (!rpx) throw Failure{std::format("{}: {}", a.input, rpx.error())};
    return std::move(*rpx);
}

// stdout, or the -o file.
class Output {
public:
    explicit Output(const std::optional<std::string>& path) {
        if (!path) return;
        file_ = std::fopen(path->c_str(), "w");
        if (!file_) throw Failure{std::format("cannot write {}", *path)};
    }
    ~Output() {
        if (file_) std::fclose(file_);
    }
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;
    std::FILE* get() const { return file_ ? file_ : stdout; }

private:
    std::FILE* file_ = nullptr;
};

void list_words(std::FILE* out, std::span<const uint8_t> bytes, uint32_t base) {
    for (size_t i = 0; i + 4 <= bytes.size(); i += 4) {
        const uint32_t pc = base + static_cast<uint32_t>(i);
        const ppc::Insn in = ppc::decode(read_be32(bytes.data() + i));
        std::println(out, "{:08x} {:08x} {}", pc, in.word, ppc::disasm(in, pc));
    }
}

int cmd_info(const Args& a) {
    const Rpx rpx = load_game(a);
    const std::string json = to_json(rpx);
    if (a.json) {
        std::ofstream f(*a.json, std::ios::binary);
        if (!(f << json)) throw Failure{std::format("cannot write {}", *a.json)};
    } else {
        std::print("{}", json);
    }
    return 0;
}

int cmd_imports(const Args& a) {
    const Rpx rpx = load_game(a);
    size_t functions = 0, data = 0;
    for (const RpxImport& m : rpx.imports) {
        std::println("{} ({}): {} named, {} stated", m.library, m.data ? "data" : "functions", m.names.size(), m.count);
        for (const std::string& n : m.names) std::println("  {}", n);
        (m.data ? data : functions) += m.names.size();
    }
    std::println("{} import sections: {} functions, {} data", rpx.imports.size(), functions, data);
    return 0;
}

int cmd_symbols(const Args& a) {
    const Rpx rpx = load_game(a);
    Output out(a.out);
    static constexpr std::string_view types[] = {"none", "object", "func", "section", "file", "5", "tls"};
    static constexpr std::string_view bindings[] = {"local", "global", "weak"};
    for (const RpxSymbol& s : rpx.symbols) {
        const std::string_view section =
            s.section < rpx.sections.size() ? std::string_view(rpx.sections[s.section].name) : std::string_view("-");
        std::println(out.get(), "{:08x} {:8} {:7} {:6} {:20} {}", s.value, s.size,
                     s.type < std::size(types) ? types[s.type] : "?",
                     s.binding < std::size(bindings) ? bindings[s.binding] : "?", section, s.name);
    }
    return 0;
}

int cmd_insns(const Args& a) {
    const Rpx rpx = load_game(a);
    Output out(a.out);
    for (const RpxSection& s : rpx.sections)
        if (s.code()) list_words(out.get(), s.data, s.address);
    return 0;
}

int cmd_disasm(const Args& a) {
    std::ifstream f(a.input, std::ios::binary);
    if (!f) throw Failure{std::format("cannot open {}", a.input)};
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    if (bytes.size() % 4) throw Failure{std::format("{}: size is not a multiple of 4", a.input)};
    Output out(a.out);
    list_words(out.get(), bytes, a.base);
    return 0;
}

int cmd_profile(const Args& a) {
    const Rpx rpx = load_game(a);
    std::map<ppc::Op, uint64_t> counts;
    uint64_t words = 0;
    for (const RpxSection& s : rpx.sections) {
        if (!s.code()) continue;
        for (size_t o = 0; o + 4 <= s.data.size(); o += 4, ++words) ++counts[ppc::decode(read_be32(s.data.data() + o)).op];
    }
    std::vector<std::pair<ppc::Op, uint64_t>> sorted(counts.begin(), counts.end());
    std::ranges::sort(sorted, [](const auto& x, const auto& y) { return x.second > y.second; });
    std::println("{} words in code sections, {} distinct instructions", words,
                 sorted.size() - (counts.contains(ppc::Op::invalid) ? 1 : 0));
    uint64_t paired = 0, privileged = 0, floating = 0;
    for (const auto& [op, n] : sorted) {
        const ppc::Spec& s = ppc::spec(op);
        if (s.flags & ppc::kPaired) paired += n;
        if (s.flags & ppc::kPrivileged) privileged += n;
        if (s.flags & ppc::kFloat) floating += n;
        std::println("{:>10} {:6.3f}%  {}", n, 100.0 * double(n) / double(words),
                     op == ppc::Op::invalid ? std::string_view("(not an instruction)") : s.name);
    }
    std::println("floating point {}, paired single {}, privileged {}", floating, paired, privileged);
    return 0;
}

Image load_image(const Args& a) {
    const Rpx rpx = load_game(a);
    try {
        return Image(rpx);
    } catch (const ImageError& e) {
        throw Failure{std::format("{}: {}", a.input, e.what())};
    }
}

int cmd_cfg(const Args& a) {
    const Image image = load_image(a);
    Cfg cfg(image);
    cfg.run();
    std::print("{}", cfg.summary());
    std::println("from the executable's own tables: {} function symbols, {} relocated pointers in data ({} of them not already the linked value)",
                 image.function_symbols.size(), image.pointer_sites.size(), image.relocations_applied);
    if (a.json) {
        std::ofstream f(*a.json, std::ios::binary);
        if (!(f << cfg.to_json())) throw Failure{std::format("cannot write {}", *a.json)};
    }
    return 0;
}

int cmd_coverage(const Args& a) {
    const Image image = load_image(a);
    Cfg cfg(image);
    cfg.run();
    uint64_t unknown = 0;
    for (const Coverage& c : cfg.coverage()) {
        const uint64_t words = c.code + c.padding + c.dead + c.unknown;
        std::println("{} {:08X}-{:08X}: {} words: code {} ({}), padding {}, dead {}, unknown {} ({}) in {} spans", c.section,
                     c.lo, c.hi, words, c.code, percent(c.code, words, 3), c.padding, c.dead, c.unknown,
                     percent(c.unknown, words, 3), c.unknown_spans.size());
        if (a.list) {
            for (const auto& [lo, hi] : c.unknown_spans) std::println("  {:08X}-{:08X} ({} words)", lo, hi, (hi - lo) / 4);
            for (const auto& [lo, hi] : c.dead_spans) std::println("  dead {:08X}-{:08X} ({} words)", lo, hi, (hi - lo) / 4);
        }
        unknown += c.unknown;
    }
    return unknown ? 3 : 0;
}

int cmd_suspects(const Args& a) {
    const Image image = load_image(a);
    Cfg cfg(image);
    cfg.run();
    for (const Suspect& s : cfg.suspects()) std::println("{:08X} {}", s.start, s.why);
    std::string rejected;
    for (uint32_t r : cfg.rejected()) rejected += std::format(" {:08X}", r);
    std::println("{} suspects; rejected starts: {}{}", cfg.suspects().size(), cfg.rejected().size(), rejected);
    return 0;
}

int cmd_wua(const Args& a) {
    const Wua wua = open_wua(a.input);
    // Each top-level folder (a title), then its own folders with their totals.
    struct Total {
        uint64_t files = 0, bytes = 0;
    };
    std::map<std::string, Total> totals;
    uint64_t files = 0, bytes = 0;
    for (const Wua::Entry& e : wua.entries()) {
        if (!e.file) continue;
        ++files;
        bytes += e.size;
        const size_t first = e.path.find('/');
        const size_t second = first == e.path.npos ? first : e.path.find('/', first + 1);
        Total& t = totals[second == e.path.npos ? e.path.substr(0, first) : e.path.substr(0, second)];
        ++t.files;
        t.bytes += e.size;
    }
    for (const auto& [folder, t] : totals) std::println("{:12} bytes {:7} files  {}", t.bytes, t.files, folder);
    std::println("{} files, {} bytes; the archive is {} bytes", files, bytes, wua.file_size());
    return 0;
}

int cmd_extract(const Args& a) {
    if (!a.out) throw Failure{"extract needs -o <folder>"};
    Wua wua = open_wua(a.input);
    std::string only = a.only.value_or("");
    while (!only.empty() && only.back() == '/') only.pop_back();
    const fs::path root = *a.out;
    uint64_t files = 0, bytes = 0;
    std::vector<uint8_t> buffer(4u << 20);
    for (const Wua::Entry& e : wua.entries()) {
        if (!only.empty() && !lower(e.path).starts_with(lower(only) + "/")) continue;
        const fs::path to = root / fs::path(e.path);
        std::error_code ec;
        if (!e.file) {
            fs::create_directories(to, ec);
            if (ec) throw Failure{std::format("cannot create {}", to.string())};
            continue;
        }
        fs::create_directories(to.parent_path(), ec);
        std::ofstream f(to, std::ios::binary);
        if (!f) throw Failure{std::format("cannot write {}", to.string())};
        for (uint64_t at = 0; at < e.size;) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(buffer.size(), e.size - at));
            if (auto ok = wua.read(e, at, std::span(buffer).first(n)); !ok)
                throw Failure{std::format("{}: {}", a.input, ok.error())};
            f.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(n));
            at += n;
        }
        f.close();
        if (!f) throw Failure{std::format("cannot write {}", to.string())};
        ++files;
        bytes += e.size;
    }
    if (files == 0) throw Failure{std::format("{}: nothing under \"{}\"", a.input, only)};
    std::println("{} files, {} bytes written to {}", files, bytes, root.string());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::println("qilin " QILIN_VERSION);
        return 0;
    }
    if (argc < 3) return usage();
    try {
        const Args a = parse_args(std::span(argv, static_cast<size_t>(argc)));
        if (a.command == "info") return cmd_info(a);
        if (a.command == "imports") return cmd_imports(a);
        if (a.command == "symbols") return cmd_symbols(a);
        if (a.command == "insns") return cmd_insns(a);
        if (a.command == "disasm") return cmd_disasm(a);
        if (a.command == "profile") return cmd_profile(a);
        if (a.command == "cfg") return cmd_cfg(a);
        if (a.command == "coverage") return cmd_coverage(a);
        if (a.command == "suspects") return cmd_suspects(a);
        if (a.command == "wua") return cmd_wua(a);
        if (a.command == "extract") return cmd_extract(a);
        return usage();
    } catch (const Failure& f) {
        std::println(stderr, "qilin: {}", f.message);
        return 1;
    } catch (const std::exception& e) {
        std::println(stderr, "qilin: internal error: {}", e.what());
        return 1;
    }
}
