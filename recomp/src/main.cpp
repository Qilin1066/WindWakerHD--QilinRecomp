// qilin: The Wind Waker HD (Wii U) static recompiler (work in progress).
//
// <game> is the game's executable however you have it: the .rpx itself, a
// folder that holds code/ (a dump's layout), or a .wua archive.
//
//   qilin identify <game> --json           whether the launcher can use this copy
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
//   qilin lift    <game> -o <dir> [--files n]   every function as C++ (or a stub saying why not),
//                                            every imported function as a thunk; keep out of git
//   qilin wua     <file.wua>                 what a .wua archive holds
//   qilin extract <file.wua> -o <folder> [--only prefix]
//                                            its files (or those under a prefix) written out
//   qilin shaders <game> -o <file> [--cpp <file.cpp>]
//                                            every shader translated, for the game's build; --cpp
//                                            also a C++ file that builds them into the game
//
// --title picks a title when a .wua holds more than one with an executable.
// Listings are one line per word: address, word, text ("0200310c 4e800020 bclr 20,lt,0").
// Exit status is non-zero on any error; nothing fails silently.
#include <algorithm>
#include <atomic>
#include <array>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#endif
#include <vector>

#include <zstd.h>

#include "assets.hpp"
#include "bytes.hpp"
#include "cfg.hpp"
#include "decoder.hpp"
#include <cctype>
#include <cstdlib>
#include "image.hpp"
#include "patches.hpp"
#include "latte.hpp"
#include "latte_spirv.hpp"
#include "lift.hpp"
#include "rpx.hpp"
#include "shader_abi.hpp"
#include "sha256.hpp"
#include "shader_blob.hpp"
#include "title.hpp"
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
               "  qilin identify <game> --json\n"
               "  qilin info    <game> [--json out.json]\n"
               "  qilin imports <game>\n"
               "  qilin symbols <game> [-o out.txt]\n"
               "  qilin insns   <game> [-o out.txt]\n"
               "  qilin disasm  <words.bin> [--base addr] [-o out.txt]\n"
               "  qilin profile <game>\n"
               "  qilin cfg     <game> [--json out.json]\n"
               "  qilin coverage <game> [--list]\n"
               "  qilin suspects <game>\n"
               "  qilin lift    <game> -o <dir> [--files n]\n"
               "  qilin wua     <file.wua>\n"
               "  qilin extract <file.wua> -o <folder> [--only prefix]\n"
               "  qilin assets  <content folder> [--list] [--check <QILIN_SHADER_DUMP folder>] [--decode] [--show <hash>] [--spirv <folder>]\n"
               "  qilin shaders <game> -o <file> [--cpp <file.cpp>]   (every shader translated, for the game's build)\n"
               "  qilin latte   <program file>   (Latte microcode, little-endian, as the frame dump writes it)\n"
               "  qilin --version\n"
               "options: --title <folder in the .wua>\n");
    return 2;
}

struct Args {
    std::string command, input;
    std::optional<std::string> out, json, title, only, check, show, spirv, cpp;
    uint32_t base = 0, files = 0;
    bool list = false, decode = false;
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
        else if (arg == "--check") a.check = value();
        else if (arg == "--show") a.show = value();
        else if (arg == "--spirv") a.spirv = value();
        else if (arg == "--cpp") a.cpp = value();
        else if (arg == "--decode") a.decode = true;
        else if (arg == "--list") a.list = true;
        else if (arg == "--files") a.files = parse_u32(value());
        else if (arg.starts_with("-")) throw Failure{std::format("unknown option {}", arg)};
        else if (a.input.empty()) a.input = arg;
        else throw Failure{std::format("unexpected argument {}", arg)};
    }
    if (a.input.empty()) throw Failure{"missing input file"};
    return a;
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

Rpx load_game(const Args& a) {
    auto rpx = load_game_rpx(a.input, a.title.value_or(""));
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

int cmd_identify(const char* input) {
    std::filesystem::path path = input;
#ifdef _WIN32
    int argc = 0;
    if (auto argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        if (argc >= 3) path = argv[2];
        LocalFree(argv);
    }
#endif
    const auto rpx = load_game_rpx(path);
    if (!rpx) {
        std::println(stderr, "{}", rpx.error());
        std::println(R"({{"ok": false, "title": "", "id": "", "version": "", "message": "The recompiler could not read that copy."}})");
        return 2;
    }
    const KnownBuild* build = known_build(rpx->sha256);
    if (!build) {
        std::println(R"({{"ok": false, "title": "", "id": "", "version": "", "message": "This build supports Wind Waker HD for Europe and Australia."}})");
        return 3;
    }
    std::println(R"({{"ok": true, "title": "{}", "id": "{}", "version": "{}", "message": "Found {}."}})",
                 build->title, build->title_id, build->version, build->title);
    return 0;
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
        Image image(rpx);
        apply_patches(image);
        return image;
    } catch (const ImageError& e) {
        throw Failure{std::format("{}: {}", a.input, e.what())};
    } catch (const std::runtime_error& e) {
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
    std::println("{} imports; relocated branches that go through code of the program: {}; with a target the instruction does not encode: {}",
                 image.imports.size(), image.branches_through_code, image.branch_mismatches.size());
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
        const uint64_t words = c.code + c.padding + c.dead + c.data + c.unknown;
        // Code as a share of the words that are instructions (padding and data apart).
        std::println("{} {:08X}-{:08X}: {} words: code {} ({} of the instructions), padding {}, dead {}, data {}, unknown {} ({}) in {} spans",
                     c.section, c.lo, c.hi, words, c.code, percent(c.code, words - c.padding - c.data, 3), c.padding, c.dead, c.data,
                     c.unknown, percent(c.unknown, words, 3), c.unknown_spans.size());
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

// A C++ string literal holding s.
std::string cpp_string(std::string_view s) {
    std::string q = "\"";
    for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\') q += '\\', q += static_cast<char>(ch);
        else if (ch < 0x20 || ch >= 0x7F) q += std::format("\\{:03o}", ch);
        else q += static_cast<char>(ch);
    }
    return q + "\"";
}

// Every function, lifted to C++ if the lifter covers all of it, else a stub
// that traps with the reason; every imported function as a thunk into the
// runtime's registry. Writes functions.hpp, lifted_NNN.cpp, table.cpp and
// unlifted.txt into the -o directory.
int cmd_lift(const Args& a) {
    if (!a.out) throw Failure{"lift needs -o <directory>"};
    const Image image = load_image(a);
    if (!image.branch_mismatches.empty())
        throw Failure{std::format("{}: {} branches whose relocation gives another target than the instruction (the first at "
                                  "{:08X}, to {:08X}): the lifter does not read branch targets from relocations yet",
                                  a.input, image.branch_mismatches.size(), image.branch_mismatches[0].first,
                                  image.branch_mismatches[0].second)};
    Cfg cfg(image);
    cfg.run();
    const fs::path dir = *a.out;
    fs::create_directories(dir);
    // A file whose text is unchanged is left alone, so a build after an update
    // recompiles only what the update changed.
    auto write = [&](const std::string& name, const std::string& text) {
        {
            std::ifstream old(dir / name, std::ios::binary);
            if (old && std::string(std::istreambuf_iterator<char>(old), {}) == text) return;
        }
        std::ofstream f(dir / name, std::ios::binary);
        if (!(f << text)) throw Failure{std::format("cannot write {}", (dir / name).string())};
    };

    const auto& functions = cfg.functions();
    for (const ImageImport& m : image.imports)
        if (functions.contains(m.address)) throw Failure{std::format("import {} is at the address of a function", m.name)};
    // With --files n: n files of about the same number of instructions (the
    // compiler's time and memory go by the code, not by the count of
    // functions); without, 400 functions a file.
    size_t total_insns = 0;
    for (const auto& [start, f] : functions) total_insns += f.insns.size();
    const size_t per_file = a.files ? std::max<size_t>(1, (total_insns + a.files - 1) / a.files) : 0;
    size_t chunk_insns = 0;
    std::string header =
        "// Generated by qilin lift from the game's executable: do not edit, do not commit.\n"
        "#pragma once\n#include \"qilin/rt/system.hpp\"\n\nnamespace qilin::gen {\n"
        "extern const ::qilin::rt::Program kProgram;\n\n";
    // The function table: lifted functions and import thunks, by address.
    std::map<uint32_t, std::string> table;
    std::set<uint32_t> overridable;  // lifted functions: each has an override slot (rt::override_function)
    std::string imports_table, thunks = "// Imported functions: each is a thunk into the runtime's registry.\n";
    size_t import_functions = 0;
    for (const ImageImport& m : image.imports) {
        imports_table += std::format("    {{0x{:08X}u, {}, {}, {}}},\n", m.address, cpp_string(m.library), cpp_string(m.name),
                                     m.data ? "true" : "false");
        if (m.data) continue;
        ++import_functions;
        // The import's name and library are in table.cpp, not here: every
        // lifted file includes this header, so it holds only what they need
        // (a change elsewhere doesn't rebuild the whole game).
        header += std::format("void {}(::qilin::rt::Cpu& c);\n", fn_name(m.address));
        // By the import's index in the table: the runtime finds its native code without a search.
        thunks += std::format("void {}(Cpu& c) {{ ::qilin::rt::call_import(c, {}u); }}  // {}\n", fn_name(m.address),
                              &m - image.imports.data(), m.name);
        table[m.address] = fn_name(m.address);
    }
    // The functions that don't keep the calling convention, so that a call
    // to one is followed by reading every register back: one with no stack
    // frame of its own that writes a callee-saved register (r13-r31,
    // f14-f31: the compiler's restore routines, longjmp), or that branches
    // on into one. Every other function, and every import (the runtime's
    // native code leaves the guest's callee-saved registers alone), keeps
    // them, and a call to it is followed by reading back only the volatile
    // ones.
    std::set<uint32_t> breaks_abi;
    {
        auto reg = [](std::string_view t, char kind) -> int {
            if (t.size() < 2 || t[0] != kind || !std::isdigit(static_cast<unsigned char>(t[1]))) return -1;
            return std::atoi(std::string(t.substr(1)).c_str());
        };
        for (const auto& [start, f] : functions) {
            bool frame = false, writes = false;
            for (uint32_t pc : f.insns) {
                const std::string d = ppc::disasm(cfg.insn(pc), pc);
                const size_t sp = d.find(' ');
                const std::string op = d.substr(0, sp);
                const std::string args = sp == std::string::npos ? std::string() : d.substr(sp + 1);
                const std::string first = args.substr(0, args.find(','));
                if ((op == "stwu" || op == "stwux") && first == "r1") frame = true;
                if (op == "lmw") writes = true;
                // An update form's base register (d(rA), or rA in an indexed form).
                const bool memory = op.starts_with("l") || op.starts_with("st") || op.starts_with("psq_");
                if (memory && (op.ends_with("u") || op.ends_with("ux"))) {
                    const size_t open = args.find('(');
                    const std::string base = open != std::string::npos ? args.substr(open + 1, args.find(')') - open - 1)
                                                                       : args.substr(args.find(',') + 1, args.find(',', args.find(',') + 1) - args.find(',') - 1);
                    const int n = reg(base, 'r');
                    if (n >= 13) writes = true;
                }
                // The destination, for everything but stores, compares, branches, traps and moves to special registers.
                const bool no_dest = op.starts_with("st") || op.starts_with("psq_st") || op.starts_with("cmp") || op.starts_with("b") ||
                                     op.starts_with("tw") || op.starts_with("mt") || op.starts_with("dcb") || op.starts_with("icb");
                if (!no_dest) {
                    if (const int n = reg(first, 'r'); n >= 13) writes = true;
                    if (const int n = reg(first, 'f'); n >= 14) writes = true;
                }
            }
            if (!frame && writes) breaks_abi.insert(start);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [start, f] : functions) {
                if (breaks_abi.contains(start)) continue;
                bool into = f.falls_into && breaks_abi.contains(f.falls_into);
                for (uint32_t t : f.tails) into = into || breaks_abi.contains(t);
                if (into) breaks_abi.insert(start), changed = true;
            }
        }
        std::println("{} of {} functions don't keep the calling convention (calls to them read every register back)", breaks_abi.size(),
                     functions.size());
        if (const char* e = std::getenv("QILIN_LIST_ABI"); e && *e)
            for (uint32_t b : breaks_abi) std::println("  breaks the calling convention: {}", fn_name(b));
    }
    // Small leaf functions (no calls of their own, at most 32 instructions,
    // keeping the calling convention: accessors, vector and matrix helpers):
    // each file that calls one gets a copy of its own to call, which the
    // compiler can inline, so the call's writing and reading back of the
    // registers mostly goes. The copy checks the function's override as the
    // function does.
    std::map<uint32_t, std::string> leaves;  // the copy's definition, by address
    for (const auto& [start, f] : functions) {
        if (!f.calls.empty() || !f.tails.empty() || !f.icalls.empty() || !f.itails.empty() || !f.jtabs.empty() || f.falls_into ||
            f.insns.size() > 32 || breaks_abi.contains(start))
            continue;
        LiftInput input = lift_input(cfg, f);
        const Lifted l = lift(input);
        if (!l.ok) continue;
        const std::string open = std::format("void {}(Cpu& c) {{\n", fn_name(start));
        if (!l.code.starts_with(open)) continue;
        leaves[start] = std::format("static inline void {}_i(Cpu& c) {{\n", fn_name(start)) +
                        std::format("    if (const GuestOverride o = ov_{}) [[unlikely]]\n        if (run_override(c, o, 0x{:08X}u)) return;\n",
                                    fn_name(start), start) +
                        l.code.substr(open.size()) + "\n";
    }
    // A file's calls of small leaves made to its own copies of them, which go at its top.
    auto inline_leaves = [&](std::string& code) {
        std::set<uint32_t> used;
        std::string out;
        out.reserve(code.size());
        size_t from = 0;
        for (size_t at; (at = code.find("fn_", from)) != std::string::npos;) {
            const size_t end = at + 3 + 8;
            out.append(code, from, end > code.size() ? code.size() - from : end - from);
            from = std::min(end, code.size());
            if (end + 4 > code.size() || code.compare(end, 4, "(c);") != 0) continue;
            uint32_t callee = 0;
            bool hex = true;
            for (size_t i = at + 3; i < end; ++i) {
                const char ch = code[i];
                hex = hex && std::isxdigit(static_cast<unsigned char>(ch));
                callee = callee * 16 + uint32_t(std::isdigit(static_cast<unsigned char>(ch)) ? ch - '0' : (ch | 0x20) - 'a' + 10);
            }
            if (!hex || !leaves.contains(callee)) continue;
            out += "_i";
            used.insert(callee);
        }
        out.append(code, from, std::string::npos);
        std::string copies;
        for (uint32_t leaf : used) copies += leaves.at(leaf);
        code = copies + out;
    };
    std::println("{} small leaf functions copied into the files that call them", leaves.size());
    std::string chunk, unlifted;
    std::map<std::string, size_t> reasons;
    size_t lifted = 0, stubs = 0, lifted_insns = 0, n = 0, files = 0;
    auto flush = [&] {
        if (chunk.empty() && !a.files) return;
        inline_leaves(chunk);
        write(std::format("lifted_{:03}.cpp", files++),
              "// Generated by qilin lift: do not edit, do not commit.\n#include \"functions.hpp\"\n\n"
              "namespace qilin::gen {\nusing namespace ::qilin::rt;\n\n" + chunk + "}  // namespace qilin::gen\n");
        chunk.clear();
    };
    for (const auto& [start, f] : functions) {
        header += std::format("void {}(::qilin::rt::Cpu& c);\n", fn_name(start));
        table[start] = fn_name(start);
        LiftInput input = lift_input(cfg, f);
        input.keeps_abi = [&](uint32_t t) {
            if (functions.contains(t)) return !breaks_abi.contains(t);
            const ImageImport* m = image.import_at(t);
            return m && !m->data;
        };
        input.is_function = [&](uint32_t t) {
            if (functions.contains(t)) return true;
            const ImageImport* m = image.import_at(t);
            return m && !m->data;
        };
        const Lifted l = lift(input);
        if (l.ok) {
            // The override slot, and its check at the function's entry (one
            // load and a branch not taken unless the runtime set an override).
            const std::string open = std::format("void {}(Cpu& c) {{\n", fn_name(start));
            if (!l.code.starts_with(open)) throw Failure{std::format("{}: the lifted code doesn't start as expected", fn_name(start))};
            header += std::format("extern ::qilin::rt::GuestOverride ov_{};\n", fn_name(start));
            chunk += std::format("GuestOverride ov_{} = nullptr;\n", fn_name(start)) + open +
                     std::format("    if (const GuestOverride o = ov_{}) [[unlikely]]\n        if (run_override(c, o, 0x{:08X}u)) return;\n",
                                 fn_name(start), start) +
                     l.code.substr(open.size()) + "\n";
            overridable.insert(start);
            ++lifted;
            lifted_insns += f.insns.size();
        } else {
            chunk += std::format("void {}(Cpu& c) {{ c.hooks->trap(c, 0x{:08X}u, \"not lifted: {} at {:08X}\"); }}\n\n",
                                 fn_name(start), start, l.why, l.why_at);
            unlifted += std::format("{:08X} {} at {:08X}\n", start, l.why, l.why_at);
            ++reasons[l.why];
            ++stubs;
        }
        ++n;
        chunk_insns += f.insns.size();
        if (a.files ? chunk_insns >= per_file && files + 1 < a.files : n % 400 == 0) {
            flush();
            chunk_insns = 0;
        }
    }
    if (!chunk.empty()) flush();
    while (a.files && files < a.files) flush();  // empty files, so the build's list of them is fixed
    if (a.files && files != a.files) throw Failure{std::format("{} functions don't fit {} files", n, a.files)};
    header += "}  // namespace qilin::gen\n";
    std::string t = "// Generated by qilin lift: every function and import, by address.\n#include \"functions.hpp\"\n\n"
                    "namespace qilin::rt {\nvoid call_import(Cpu& c, uint32_t index);  // system.cpp\n}\n\n"
                    "namespace qilin::gen {\nusing namespace ::qilin::rt;\n\n" + thunks + "\nnamespace {\nconst FunctionEntry kFunctions[] = {\n";
    for (const auto& [address, name] : table)
        t += std::format("    {{0x{:08X}u, {}, {}}},\n", address, name, overridable.contains(address) ? "&ov_" + name : std::string("nullptr"));
    t += "};\n";
    // An array can't be empty: a program with no imports gets one unused entry.
    t += "const ImportEntry kImports[] = {\n" + imports_table + (image.imports.empty() ? "    {0u, \"\", \"\", true},\n" : "") + "};\n";
    t += std::format("}}  // namespace\n\nextern const Program kProgram = {{\n    {{kFunctions, {}}},\n    {{kImports, {}}},\n    {},\n}};\n"
                     "}}  // namespace qilin::gen\n",
                     table.size(), image.imports.size(), cpp_string(image.sha256));
    write("functions.hpp", header);
    write("table.cpp", t);
    write("unlifted.txt", unlifted);

    size_t insns = 0;
    for (const auto& [start, f] : functions) insns += f.insns.size();
    std::println("{} functions: {} lifted ({}), {} stubs; {} of {} instructions lifted ({}); {} imported functions; {} files",
                 n, lifted, percent(lifted, n, 1), stubs, lifted_insns, insns, percent(lifted_insns, insns, 1),
                 import_functions, files + 3);
    std::vector<std::pair<size_t, std::string>> by;
    for (const auto& [why, k] : reasons) by.emplace_back(k, why);
    std::ranges::sort(by, std::greater{});
    for (size_t k = 0; k < by.size() && k < 15; ++k) std::println("  {:6} {}", by[k].first, by[k].second);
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

// What a content folder holds, unpacked as deep as it goes: files counted by
// their first four bytes, Yaz0 and SARC opened, GX2 shader files' blocks
// counted. --list names every file that holds shaders. For planning the
// build-time translation; the output describes the game, so it isn't kept
// in the repository.
int cmd_assets(const Args& a) {
    namespace fs = std::filesystem;
    struct Kind {
        uint64_t count = 0, bytes = 0;
    };
    std::map<std::string, Kind> kinds;
    std::map<uint32_t, Kind> blocks;
    std::vector<std::string> shader_files, errors;
    uint64_t disk_files = 0, disk_bytes = 0;
    // Distinct programs by their microcode's FNV-1a hash (the one
    // QILIN_SHADER_DUMP names its files by), and how many times each kind
    // turns up.
    std::map<uint64_t, assets::ShaderKind> programs;
    std::array<uint64_t, 3> instances{};
    auto fnv1a = [](std::span<const uint8_t> b) {
        uint64_t h = 0xCBF29CE484222325ull;
        for (uint8_t x : b) h = (h ^ x) * 0x100000001B3ull;
        return h;
    };
    // --decode: each distinct program decoded as Latte microcode, and what
    // it uses counted; --show <hash>: one program's disassembly.
    std::map<std::string, uint64_t> uses;
    std::map<std::string, std::string> decode_errors;  // the first program each error is seen in
    size_t decoded = 0, translated = 0;
    std::map<std::string, size_t> translate_errors;  // --spirv: why programs weren't translated, and how many
    if (a.spirv) fs::create_directories(*a.spirv);
    std::string shown;
    auto add_program = [&](const assets::Shader& sh) {
        const uint64_t h = fnv1a(sh.program);
        ++instances[static_cast<size_t>(sh.kind)];
        if (!programs.emplace(h, sh.kind).second || (!a.decode && !a.show && !a.spirv)) return;
        const std::string name = std::format("{:016x}", h);
        auto p = latte::decode(sh.program);
        if (!p) {
            decode_errors.emplace(p.error(), name);
            return;
        }
        ++decoded;
        if (a.show && *a.show == name) shown = latte::disassemble(*p);
        if (a.spirv && sh.kind != assets::ShaderKind::Geometry) {
            const auto stage = sh.kind == assets::ShaderKind::Vertex ? latte::Stage::Vertex : latte::Stage::Pixel;
            const auto info = latte::shader_info(stage, sh.header.data(), sh.header.size(), sh.little_endian);
            auto words = latte::to_spirv(*p, info);
            if (!words) {
                ++translate_errors[words.error()];
                // The program, for qilin latte: what isn't translated yet, to look at.
                std::ofstream(fs::path(*a.spirv) / std::format("{}.{}.untranslated.bin", name, stage == latte::Stage::Vertex ? "vs" : "ps"),
                              std::ios::binary)
                    .write(reinterpret_cast<const char*>(sh.program.data()), static_cast<std::streamsize>(sh.program.size()));
                return;
            }
            ++translated;
            const auto file = fs::path(*a.spirv) / std::format("{}.{}.spv", name, stage == latte::Stage::Vertex ? "vs" : "ps");
            std::ofstream(file, std::ios::binary)
                .write(reinterpret_cast<const char*>(words->data()), static_cast<std::streamsize>(words->size() * 4));
        }
        for (const latte::Cf& cf : p->cf) ++uses[std::format("CF {}", latte::cf_name(cf))];
        for (const latte::Clause& c : p->clauses) {
            for (const latte::AluGroup& g : c.alu)
                for (const latte::Alu& x : g.insts) ++uses[std::format("ALU {}", latte::alu_name(x))];
            for (const latte::Tex& t : c.tex) ++uses[std::format("TEX {}", latte::tex_name(t.inst))];
            for (const latte::Vtx& v : c.vtx) ++uses[std::format("VTX {} fmt {}", v.inst, v.data_format)];
        }
    };

    std::function<void(const std::string&, std::span<const uint8_t>, int)> visit =
        [&](const std::string& where, std::span<const uint8_t> data, int depth) {
            const std::string m = assets::magic(data);
            auto& k = kinds[m];
            ++k.count;
            k.bytes += data.size();
            if (depth > 8) {
                errors.push_back(std::format("{}: nested too deeply", where));
                return;
            }
            if (m == "Yaz0") {
                auto out = assets::yaz0_decode(data);
                if (!out) return errors.push_back(std::format("{}: {}", where, out.error()));
                visit(where + " (unpacked)", *out, depth + 1);
            } else if (m == "SARC") {
                auto files = assets::sarc_files(data);
                if (!files) return errors.push_back(std::format("{}: {}", where, files.error()));
                for (const auto& f : *files)
                    visit(where + "/" + (f.name.empty() ? std::format("#{:08X}", f.hash) : f.name), f.data, depth + 1);
            } else if (m == "Gfx2") {
                auto list = assets::gfx2_blocks(data);
                if (!list) return errors.push_back(std::format("{}: {}", where, list.error()));
                for (const auto& b : *list) {
                    auto& kb = blocks[b.type];
                    ++kb.count;
                    kb.bytes += b.data.size();
                }
                auto found = assets::gfx2_shaders(data);
                if (!found) return errors.push_back(std::format("{}: {}", where, found.error()));
                if (!found->empty()) shader_files.push_back(where);
                for (const auto& sh : *found) add_program(sh);
            } else if (m == "BAHS") {
                auto found = assets::bahs_shaders(data);
                if (!found) return errors.push_back(std::format("{}: {}", where, found.error()));
                shader_files.push_back(where);
                for (const auto& sh : *found) add_program(sh);
            } else {
                // GX2's shader files kept inside others (a model's embedded files).
                const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
                for (size_t at = text.find("Gfx2", 4); at != std::string_view::npos; at = text.find("Gfx2", at + 4)) {
                    auto found = assets::gfx2_shaders(data.subspan(at));
                    if (!found) continue;  // the four letters by chance
                    shader_files.push_back(std::format("{} (at {:#x})", where, at));
                    for (const auto& sh : *found) add_program(sh);
                }
            }
        };

    if (!fs::is_directory(a.input)) throw Failure{std::format("{}: not a folder", a.input)};
    std::vector<fs::path> paths;
    for (const auto& e : fs::recursive_directory_iterator(a.input))
        if (e.is_regular_file()) paths.push_back(e.path());
    std::ranges::sort(paths);
    for (const auto& path : paths) {
        std::ifstream in(path, std::ios::binary);
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), {});
        if (!in.good() && !in.eof()) throw Failure{std::format("{}: can't read", path.string())};
        ++disk_files;
        disk_bytes += data.size();
        visit(fs::relative(path, a.input).generic_string(), data, 0);
    }

    std::println("{} files on disk, {} bytes", disk_files, disk_bytes);
    std::println("\nby their first four bytes (every level, packed and unpacked):");
    std::vector<std::pair<std::string, Kind>> sorted(kinds.begin(), kinds.end());
    std::ranges::sort(sorted, [](const auto& x, const auto& y) { return x.second.bytes > y.second.bytes; });
    for (const auto& [m, k] : sorted) std::println("  {:<10} {:>7} files {:>12} bytes", m, k.count, k.bytes);
    if (!blocks.empty()) {
        std::println("\nGX2 shader files' blocks, by type:");
        for (const auto& [t, k] : blocks) std::println("  type {:>2}  {:>6} blocks {:>10} bytes", t, k.count, k.bytes);
    }
    std::array<uint64_t, 3> distinct{};
    for (const auto& [h, k] : programs) ++distinct[static_cast<size_t>(k)];
    std::println("\n{} files hold shaders (Gfx2 files, alone or inside others, and BAHS archives)", shader_files.size());
    std::println("  programs: {} vertex, {} pixel, {} geometry; distinct: {} vertex, {} pixel, {} geometry", instances[0],
                 instances[1], instances[2], distinct[0], distinct[1], distinct[2]);
    if (a.list)
        for (const auto& f : shader_files) std::println("  {}", f);
    if (a.decode) {
        std::println("\ndecoded {} of {} distinct programs; {} kinds of error", decoded, programs.size(), decode_errors.size());
        for (const auto& [e, first] : decode_errors) std::println("  {} (first in {})", e, first);
        for (const auto& [what, n] : uses) std::println("  {:<28} {:>9}", what, n);
    }
    if (a.spirv) {
        std::println("\ntranslated {} programs to SPIR-V in {}; not yet: {}", translated, *a.spirv, programs.size() - translated);
        for (const auto& [e, n] : translate_errors) std::println("  {:>6}  {}", n, e);
    }
    if (a.show) {
        if (shown.empty()) errors.push_back(std::format("{}: no such program (or it doesn't decode)", *a.show));
        else std::print("\n{}", shown);
    }
    if (a.check) {
        // Every program a run dumped should be among those found here.
        size_t checked = 0;
        for (const auto& e : fs::directory_iterator(*a.check)) {
            std::ifstream in(e.path(), std::ios::binary);
            const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
            ++checked;
            if (!programs.contains(fnv1a(bytes)))
                errors.push_back(std::format("{}: a program the game used that isn't in the files", e.path().filename().string()));
        }
        std::println("checked {} dumped programs against them", checked);
    }
    for (const auto& e : errors) std::println(stderr, "qilin: {}", e);
    return errors.empty() ? 0 : 1;
}

// The game's shaders, every one found in its files (alone or in archives,
// as deep as they're packed), each with the file it came from.
void for_each_shader(const std::string& where, std::span<const uint8_t> data, int depth,
                     const std::function<void(const assets::Shader&)>& found, std::vector<std::string>& errors) {
    const std::string m = assets::magic(data);
    if (depth > 8) return errors.push_back(std::format("{}: nested too deeply", where));
    if (m == "Yaz0") {
        auto out = assets::yaz0_decode(data);
        if (!out) return errors.push_back(std::format("{}: {}", where, out.error()));
        for_each_shader(where, *out, depth + 1, found, errors);
    } else if (m == "SARC") {
        auto files = assets::sarc_files(data);
        if (!files) return errors.push_back(std::format("{}: {}", where, files.error()));
        for (const auto& f : *files) for_each_shader(where + "/" + f.name, f.data, depth + 1, found, errors);
    } else if (m == "Gfx2") {
        auto list = assets::gfx2_shaders(data);
        if (!list) return errors.push_back(std::format("{}: {}", where, list.error()));
        for (const auto& sh : *list) found(sh);
    } else if (m == "BAHS") {
        auto list = assets::bahs_shaders(data);
        if (!list) return errors.push_back(std::format("{}: {}", where, list.error()));
        for (const auto& sh : *list) found(sh);
    } else {
        const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
        for (size_t at = text.find("Gfx2", 4); at != std::string_view::npos; at = text.find("Gfx2", at + 4))
            if (auto list = assets::gfx2_shaders(data.subspan(at)))
                for (const auto& sh : *list) found(sh);
    }
}

// qilin shaders --cpp: the C++ file that builds the shader file `blob`
// (whose bytes are `bytes`) into the game, as
// windwaker::built_in_shaders() (windwaker/src/main.cpp, the player kit's
// builds). The bytes are the assembler's (.incbin of the file, by its full
// path): a 57 MB array written out as C++ would take the compiler far
// longer. Mach-O (macOS, iPadOS) and ELF.
void write_built_in_shaders(const std::string& cpp, const std::string& blob, std::span<const uint8_t> bytes) {
    namespace fs = std::filesystem;
    const std::string path = fs::absolute(blob).generic_string();
    for (const char c : path)
        if (c == '"' || c == '\\' || c == '\n' || c == '\r')
            throw Failure{std::format("{}: the path can't be given to the assembler (a quote, backslash or line break in it)", path)};
    const std::string text = std::format(
        "// Generated by qilin shaders --cpp: the translated shaders, built into the game\n"
        "// (the player kit's builds). Do not edit, do not commit.\n"
        "// {}: {} bytes, SHA-256 {}\n"
        "#include <cstddef>\n#include <cstdint>\n#include <span>\n\n"
        "#if defined(__APPLE__)\n"
        "__asm__(\".const\\n.private_extern _qilin_built_in_shaders\\n.globl _qilin_built_in_shaders\\n.p2align 4\\n\"\n"
        "        \"_qilin_built_in_shaders:\\n.incbin \\\"{}\\\"\\n\");\n"
        "#elif defined(__ELF__)\n"
        "__asm__(\".pushsection .rodata\\n.globl qilin_built_in_shaders\\n.hidden qilin_built_in_shaders\\n.p2align 4\\n\"\n"
        "        \"qilin_built_in_shaders:\\n.incbin \\\"{}\\\"\\n.popsection\\n\");\n"
        "#else\n#error \"the built-in shaders are for Mach-O and ELF builds\"\n#endif\n\n"
        "extern \"C\" const unsigned char qilin_built_in_shaders[];\n\n"
        "namespace windwaker {{\n"
        "std::span<const uint8_t> built_in_shaders() {{ return {{qilin_built_in_shaders, size_t{{{}}}}}; }}\n"
        "}}  // namespace windwaker\n",
        fs::path(blob).filename().generic_string(), bytes.size(), qilin::sha256_hex(bytes), path, path, bytes.size());
    {
        std::ifstream old(cpp, std::ios::binary);
        if (old && std::string(std::istreambuf_iterator<char>(old), {}) == text) return;  // unchanged: left alone
    }
    std::ofstream f(cpp, std::ios::binary);
    if (!(f << text)) throw Failure{std::format("cannot write {}", cpp)};
}

// qilin shaders <game> -o <file>: every vertex and pixel program in the
// game's content translated to SPIR-V, keyed as the runtime looks them up
// (shader_abi::key), and stored compressed (shader_blob.hpp). <game>: a
// dump's folder (its content/), a content folder, the .wua, or the .rpx in
// a dump's code/ (its dump's content). Programs that can't be translated yet
// are listed; the game stops if it uses one.
//
// --cpp <file.cpp>: also a C++ file that builds the file written into the
// game (the player kit's builds, where nothing can be put beside the
// executable: an iPad app is signed as it was built). It names the file by
// its full path for the assembler's .incbin, and holds its size and SHA-256,
// so a build that caches objects by their sources makes it again when the
// shaders change.
int cmd_shaders(const Args& a) {
    namespace fs = std::filesystem;
    if (!a.out) throw Failure{"shaders needs -o <file>"};
    std::vector<std::string> errors;
    std::set<uint64_t> seen;
    std::vector<std::pair<uint64_t, std::vector<uint32_t>>> modules;  // in the order found
    std::map<std::string, size_t> not_translated;
    size_t programs = 0;
    auto add = [&](const assets::Shader& sh) {
        if (sh.kind == assets::ShaderKind::Geometry) return;
        const bool pixel = sh.kind == assets::ShaderKind::Pixel;
        const uint8_t* h = sh.header.data();
        const size_t size = sh.header.size();
        auto word = [&](size_t at) -> uint32_t {
            if (at + 4 > size) return 0;
            return sh.little_endian ? uint32_t(h[at]) | uint32_t(h[at + 1]) << 8 | uint32_t(h[at + 2]) << 16 | uint32_t(h[at + 3]) << 24
                                    : uint32_t(h[at]) << 24 | uint32_t(h[at + 1]) << 16 | uint32_t(h[at + 2]) << 8 | uint32_t(h[at + 3]);
        };
        const shader_abi::Interface f = shader_abi::interface_of(pixel, word);
        const uint64_t key = shader_abi::key(sh.program.data(), sh.program.size(), f);
        if (!seen.insert(key).second) return;
        ++programs;
        auto p = latte::decode(sh.program);
        if (!p) return void(++not_translated[p.error()]);
        auto words = latte::to_spirv(*p, latte::shader_info(f));
        if (!words) return void(++not_translated[words.error()]);
        modules.emplace_back(key, std::move(*words));
    };
    auto visit_file = [&](const std::string& where, std::span<const uint8_t> data) { for_each_shader(where, data, 0, add, errors); };

    fs::path in = a.input;
    // The executable in an extracted copy (code/<name>.rpx): that copy, whose content/ has the shaders.
    if (!fs::is_directory(in) && lower(in.extension().string()) == ".rpx") {
        const fs::path dump = fs::absolute(in).parent_path().parent_path();
        if (fs::is_directory(dump / "content")) in = dump;
    }
    if (fs::is_directory(in)) {
        const fs::path content = fs::is_directory(in / "content") ? in / "content" : in;
        std::vector<fs::path> paths;
        for (const auto& e : fs::recursive_directory_iterator(content))
            if (e.is_regular_file()) paths.push_back(e.path());
        std::ranges::sort(paths);
        for (const auto& path : paths) {
            std::ifstream f(path, std::ios::binary);
            const std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), {});
            visit_file(fs::relative(path, content).generic_string(), data);
        }
    } else if (lower(in.extension().string()) == ".wua") {
        Wua wua = open_wua(a.input);
        std::vector<uint8_t> data;
        for (const Wua::Entry& e : wua.entries()) {
            if (!e.file || lower(e.path).find("/content/") == std::string::npos) continue;
            data.resize(static_cast<size_t>(e.size));
            if (auto ok = wua.read(e, 0, data); !ok) throw Failure{std::format("{}: {}", a.input, ok.error())};
            visit_file(e.path, data);
        }
    } else {
        throw Failure{std::format("{}: the shaders are in the game's content: give a dump's folder or the .wua", a.input)};
    }
    if (modules.empty()) throw Failure{std::format("{}: no shaders found", a.input)};

    // Chunks of up to 1 MB (shader_blob.hpp), in the order found; compressed on every thread.
    std::vector<shader_blob::Entry> entries;
    std::vector<std::vector<uint8_t>> raw(1);
    for (const auto& [key, words] : modules) {
        const size_t bytes = words.size() * 4;
        if (bytes > shader_blob::kChunkBytes) throw Failure{std::format("a module of {} bytes: more than a chunk", bytes)};
        if (raw.back().size() + bytes > shader_blob::kChunkBytes) raw.emplace_back();
        auto& c = raw.back();
        entries.push_back({key, static_cast<uint32_t>(raw.size() - 1), static_cast<uint32_t>(c.size()), static_cast<uint32_t>(bytes)});
        const auto* p = reinterpret_cast<const uint8_t*>(words.data());
        c.insert(c.end(), p, p + bytes);
    }
    std::vector<std::vector<uint8_t>> packed(raw.size());
    std::vector<std::string> pack_errors(raw.size());
    {
        std::atomic<size_t> next{0};
        std::vector<std::thread> workers;  // (not jthread: macOS x64's library has none)
        const unsigned n = std::max(1u, std::thread::hardware_concurrency());
        for (unsigned t = 0; t < n; ++t)
            workers.emplace_back([&] {
                ZSTD_CCtx* cx = ZSTD_createCCtx();
                for (size_t i; (i = next++) < raw.size();) {
                    ZSTD_CCtx_reset(cx, ZSTD_reset_session_and_parameters);
                    ZSTD_CCtx_setParameter(cx, ZSTD_c_compressionLevel, 19);
                    ZSTD_CCtx_setParameter(cx, ZSTD_c_windowLog, 24);
                    packed[i].resize(ZSTD_compressBound(raw[i].size()));
                    const size_t got = ZSTD_compress2(cx, packed[i].data(), packed[i].size(), raw[i].data(), raw[i].size());
                    if (ZSTD_isError(got)) pack_errors[i] = ZSTD_getErrorName(got);
                    else packed[i].resize(got);
                }
                ZSTD_freeCCtx(cx);
            });
        for (std::thread& t : workers) t.join();
    }
    for (const auto& e : pack_errors)
        if (!e.empty()) throw Failure{std::format("compressing the shaders: {}", e)};

    std::ranges::sort(entries, {}, &shader_blob::Entry::key);
    std::vector<uint8_t> out;
    auto put32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    auto put64 = [&](uint64_t v) { put32(static_cast<uint32_t>(v)), put32(static_cast<uint32_t>(v >> 32)); };
    put32(shader_blob::kMagic), put32(shader_blob::kVersion), put32(static_cast<uint32_t>(entries.size())), put32(static_cast<uint32_t>(raw.size()));
    for (const auto& e : entries) put64(e.key), put32(e.chunk), put32(e.offset), put32(e.bytes);
    uint64_t at = out.size() + raw.size() * 16;
    for (size_t i = 0; i < raw.size(); ++i) {
        put64(at), put32(static_cast<uint32_t>(packed[i].size())), put32(static_cast<uint32_t>(raw[i].size()));
        at += packed[i].size();
    }
    for (const auto& p : packed) out.insert(out.end(), p.begin(), p.end());
    {
        std::ofstream f(*a.out, std::ios::binary);
        f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
        if (!f) throw Failure{std::format("cannot write {}", *a.out)};
    }
    if (a.cpp) write_built_in_shaders(*a.cpp, *a.out, out);
    uint64_t total = 0;
    for (const auto& r : raw) total += r.size();
    std::println("{} of {} programs translated ({} MB) into {} chunks: {} ({:.1f} MB)", modules.size(), programs, total >> 20, raw.size(),
                 *a.out, double(out.size()) / 1048576.0);
    for (const auto& [why, n] : not_translated) std::println("  not translated yet: {:>5}  {}", n, why);
    for (const auto& e : errors) std::println(stderr, "qilin: {}", e);
    return errors.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::println("qilin " QILIN_VERSION);
        return 0;
    }
    if (argc < 3) return usage();
    try {
        if (std::string_view(argv[1]) == "identify") {
            if (argc != 4 || std::string_view(argv[3]) != "--json") return usage();
            return cmd_identify(argv[2]);
        }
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
        if (a.command == "lift") return cmd_lift(a);
        if (a.command == "wua") return cmd_wua(a);
        if (a.command == "extract") return cmd_extract(a);
        if (a.command == "assets") return cmd_assets(a);
        if (a.command == "shaders") return cmd_shaders(a);
        if (a.command == "latte") {
            std::ifstream f(a.input, std::ios::binary);
            if (!f) throw Failure{std::format("cannot open {}", a.input)};
            const std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), {});
            auto p = latte::decode(data);
            if (!p) throw Failure{std::format("{}: {}", a.input, p.error())};
            std::print("{}", latte::disassemble(*p));
            return 0;
        }
        return usage();
    } catch (const Failure& f) {
        std::println(stderr, "qilin: {}", f.message);
        return 1;
    } catch (const std::exception& e) {
        std::println(stderr, "qilin: internal error: {}", e.what());
        return 1;
    }
}
