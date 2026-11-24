#include "lift.hpp"
#include "idle.hpp"

#include <algorithm>
#include <format>
#include <map>

namespace qilin {

using ppc::Insn;
using ppc::Op;

std::string fn_name(uint32_t address) { return std::format("fn_{:08X}", address); }

namespace {

constexpr unsigned kXer = 1, kLr = 8, kCtr = 9, kGqr0 = 912;
// The Espresso's user-mode copies of the GQRs (UGQR0-7): the same registers,
// which a Wii U program sets itself (the 750's GQRs at 912 are the supervisor's).
constexpr unsigned kUgqr0 = 896;
constexpr unsigned gqr_index(unsigned spr) { return spr >= kGqr0 ? spr - kGqr0 : spr - kUgqr0; }

// The mask rlwinm and friends build from MB and ME (IBM bit numbering).
uint32_t rot_mask(unsigned mb, unsigned me) {
    const uint32_t from = 0xFFFFFFFFu >> mb;
    const uint32_t to = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
    return mb <= me ? (from & to) : (from | to);
}

std::string hex(uint32_t v) { return std::format("0x{:08X}u", v); }

// " + 16u" or " - 16u": an offset added to an address, as a reader would write it.
std::string plus(int32_t v) {
    return v < 0 ? std::format(" - {}u", 0u - static_cast<uint32_t>(v)) : std::format(" + {}u", static_cast<uint32_t>(v));
}

}  // namespace

bool in_slice(const Insn& in, std::string* why) {
    auto no = [&](std::string w) {
        if (why) *why = std::move(w);
        return false;
    };
    if (!in.valid()) return no("an invalid word");
    const ppc::Spec& s = ppc::spec(in.op);
    if (s.flags & ppc::kPaired) {
        if (in.op == Op::dcbz_l) return no("locked cache (dcbz_l)");
        if ((s.flags & ppc::kRc) && in.rc()) return no(std::format("paired-single record form ({}.)", s.name));
    }
    if (s.flags & ppc::kFloat) {
        switch (in.op) {
        case Op::mffs: case Op::mtfsf: case Op::mtfsfi: case Op::mtfsb0: case Op::mtfsb1: case Op::mcrfs:
            return no(std::format("FPSCR access ({})", s.name));
        default: break;
        }
        if ((s.flags & ppc::kRc) && in.rc()) return no(std::format("floating-point record form ({}.)", s.name));
    }
    if (s.flags & ppc::kPrivileged) return no(std::format("privileged ({})", s.name));
    if ((s.flags & ppc::kOe) && in.oe()) return no(std::format("overflow-enable form ({}o)", s.name));
    switch (in.op) {
    case Op::lswx: case Op::stswx: return no("string load/store by XER's count");
    case Op::sc: return no("system call");
    case Op::mftb: return no("time base");
    case Op::eciwx: case Op::ecowx: return no("external control");
    case Op::mfspr: case Op::mtspr: {
        const unsigned n = in.spr();
        if (n == kXer || n == kLr || n == kCtr || (n >= kGqr0 && n < kGqr0 + 8) || (n >= kUgqr0 && n < kUgqr0 + 8)) return true;
        return no(std::format("special-purpose register {}", n));
    }
    default: return true;
    }
}

namespace {

class Emitter {
public:
    explicit Emitter(const LiftInput& f) : f_(f) {
        for (const auto& [a, in] : f.insns) present_.insert(a);
        for (const JumpTable& t : f.jtabs) tables_[t.at] = &t;
    }

    Lifted run() {
        Lifted out;
        for (const auto& [a, in] : f_.insns) {
            std::string why;
            if (!in_slice(in, &why)) {
                out.why = why;
                out.why_at = a;
                return out;
            }
        }
        // Labels: every branch target inside the function.
        for (const auto& [a, in] : f_.insns) {
            if ((in.op == Op::b || in.op == Op::bc) && !(in.lk() && f_.not_calls.contains(a))) {
                const uint32_t t = in.branch_target(a);
                if (present_.contains(t) && !in.lk()) labels_.insert(t);
            }
            if (auto it = tables_.find(a); it != tables_.end())
                for (uint32_t t : it->second->targets) labels_.insert(t);
        }
        std::string body;
        for (size_t k = 0; k < f_.insns.size(); ++k) {
            const auto& [a, in] = f_.insns[k];
            if (labels_.contains(a)) body += std::format("L_{:08X}:\n", a);
            std::string line;
            // A vector helper's call that may work in place: the result's floats kept, and mended after.
            const auto fix = in.op == Op::b && in.lk() ? f_.stepped_calls.find(a) : f_.stepped_calls.end();
            if (fix != f_.stepped_calls.end()) {
                const SteppedCall& sc = fix->second;
                const std::string same = sc.in_b ? std::format("(sv_ea == {} || sv_ea == {})", R(sc.in_a), R(sc.in_b)) : std::format("sv_ea == {}", R(sc.in_a));
                body += std::format("    {{ const uint32_t sv_ea = {}; const bool sv_on = g_stepped_fix && {}; uint32_t sv[3] = {{}};\n"
                                    "    if (sv_on) [[unlikely]] {{ sv[0] = read32(m, sv_ea); sv[1] = read32(m, sv_ea + 4); sv[2] = read32(m, sv_ea + 8); }}\n",
                                    R(sc.out), same);
            }
            if (!insn(a, in, line)) {
                out.why = error_;
                out.why_at = a;
                return out;
            }
            body += line;
            if (fix != f_.stepped_calls.end()) body += std::format("    if (sv_on) [[unlikely]] g_stepped_fix(c, sv_ea, sv, 3, {}u); }}\n", fix->second.code);
            const bool last = k + 1 == f_.insns.size();
            const uint32_t next = last ? 0 : f_.insns[k + 1].first;
            if (!Cfg::is_terminator(in) && !(tables_.contains(a)) && (last || next != a + 4)) {
                // Execution continues past this instruction into code that isn't the next one we have.
                if (f_.falls_into == a + 4) {
                    body += std::format("    {} {}(c); return;\n", sync_out(), fn_name(a + 4));
                    callees_.insert(a + 4);
                } else {
                    out.why = std::format("execution runs on to {:08X}", a + 4);
                    out.why_at = a;
                    return out;
                }
            }
        }
        out.code = std::format("void {}(Cpu& c) {{\n{}{}}}\n", fn_name(f_.start), prologue(body), body);
        out.ok = true;
        return out;
    }

private:
    // Register uses, recorded as the body is emitted: R, F, P, CR and the
    // specials' plain names read a register; W, FW, PW, CRW and the ...W
    // names also mark it written. Only registers the function writes are
    // written back to the Cpu at calls and returns: one it only reads still
    // holds the Cpu's value there (read at the entry, and again after every
    // call that may change it). CA is always taken as written.
    std::string R(unsigned n) {
        gprs_.insert(n);
        return std::format("r{}", n);
    }
    std::string W(unsigned n) {
        wgprs_.insert(n);
        return R(n);
    }
    std::string RA0(unsigned n) { return n == 0 ? "0u" : R(n); }
    std::string F(unsigned n) {  // an FPR's ps0
        fprs_.insert(n);
        return std::format("f{}", n);
    }
    std::string FW(unsigned n) {
        wfprs_.insert(n);
        return F(n);
    }
    std::string P(unsigned n) {  // an FPR's ps1
        ps1s_.insert(n);
        return std::format("p{}", n);
    }
    std::string PW(unsigned n) {
        wps1s_.insert(n);
        return P(n);
    }
    std::string CR(unsigned n) {
        crs_.insert(n);
        return std::format("cr{}", n);
    }
    std::string CRW(unsigned n) {
        wcrs_.insert(n);
        return CR(n);
    }
    std::string SO() { return use("so"); }
    std::string SOW() { return use_w("so"); }
    std::string OVW() { return use_w("ov"); }
    std::string CA() { return use_w("ca"); }
    std::string LR() { return use("lr"); }
    std::string LRW() { return use_w("lr"); }
    std::string CTR() { return use("ctr"); }
    std::string CTRW() { return use_w("ctr"); }
    std::string use(const char* n) {
        specials_.insert(n);
        return n;
    }
    std::string use_w(const char* n) {
        wspecials_.insert(n);
        return use(n);
    }

    std::string prologue(const std::string& body) {
        std::string p;
        if (body.find("(m, ") != std::string::npos || body.find("(c, m, ") != std::string::npos) p += "    const Mem m = c.mem;\n";
        for (unsigned n : gprs_) p += std::format("    uint32_t r{0} = c.r[{0}];\n", n);
        for (unsigned n : crs_) p += std::format("    uint32_t cr{0} = (c.cr >> {1}) & 15u;\n", n, 28 - 4 * n);
        for (unsigned n : fprs_) p += std::format("    double f{0} = c.ps0[{0}];\n", n);
        for (unsigned n : ps1s_) p += std::format("    double p{0} = c.ps1[{0}];\n", n);
        if (specials_.contains("lr")) p += "    uint32_t lr = c.lr;\n";
        if (specials_.contains("ctr")) p += "    uint32_t ctr = c.ctr;\n";
        if (specials_.contains("so")) p += "    uint32_t so = c.xer_so;\n";
        if (specials_.contains("ov")) p += "    uint32_t ov = c.xer_ov;\n";
        if (specials_.contains("ca")) p += "    uint32_t ca = c.xer_ca;\n";
        return p;
    }
    // Written back before anything outside the function can see the state
    // (calls, returns, traps); read again after a call. The text is a
    // placeholder until the function's uses are known.
    std::string sync_out() { return "@OUT@"; }
    std::string sync_in() { return "@IN@"; }
    std::string sync_in_volatile() { return "@INV@"; }  // after a call to a function that keeps the ABI
    // Before a direct call to a function that keeps the ABI: the callee-saved
    // registers (r14-r31, f14-f31, CR2-CR4) aren't written back. The callee
    // saves and restores whatever the Cpu holds for them, and they aren't read
    // back after the call (@INV@), so this function's own values stay right.
    // Nothing else reads them as values: a native function or an override
    // reads only the arguments, and longjmp can't work in lifted code anyway
    // (a lifted function returns to its host caller, whatever LR says).
    // Indirect calls, tail calls and returns write everything back.
    std::string sync_out_abi() { return "@OUTA@"; }

public:
    std::string expand(const std::string& code) const {
        // in_v: only what a callee keeping the ABI may change; out_a: what it may read.
        std::string out_s, out_a, in_s, in_v;
        auto volatile_gpr = [](unsigned n) { return n == 0 || (n >= 3 && n <= 12); };
        auto saved_cr = [](unsigned n) { return n >= 2 && n <= 4; };
        for (unsigned n : gprs_) {
            if (wgprs_.contains(n)) {
                out_s += std::format("c.r[{0}] = r{0}; ", n);
                if (n < 14) out_a += std::format("c.r[{0}] = r{0}; ", n);
            }
            in_s += std::format("r{0} = c.r[{0}]; ", n);
            if (volatile_gpr(n)) in_v += std::format("r{0} = c.r[{0}]; ", n);
        }
        for (unsigned n : fprs_) {
            if (wfprs_.contains(n)) {
                out_s += std::format("c.ps0[{0}] = f{0}; ", n);
                if (n < 14) out_a += std::format("c.ps0[{0}] = f{0}; ", n);
            }
            in_s += std::format("f{0} = c.ps0[{0}]; ", n);
            if (n < 14) in_v += std::format("f{0} = c.ps0[{0}]; ", n);
        }
        for (unsigned n : ps1s_) {
            if (wps1s_.contains(n)) {
                out_s += std::format("c.ps1[{0}] = p{0}; ", n);
                if (n < 14) out_a += std::format("c.ps1[{0}] = p{0}; ", n);
            }
            in_s += std::format("p{0} = c.ps1[{0}]; ", n);
            if (n < 14) in_v += std::format("p{0} = c.ps1[{0}]; ", n);
        }
        // What follows is read back after any call (CR2-CR4 not after one keeping the ABI).
        if (!crs_.empty()) {
            uint32_t keep = 0xFFFFFFFFu, keep_a = 0xFFFFFFFFu;
            std::string merged, merged_a;
            for (unsigned n : crs_) {
                const std::string read = std::format("cr{0} = (c.cr >> {1}) & 15u; ", n, 28 - 4 * n);
                in_s += read;
                if (!saved_cr(n)) in_v += read;
                if (!wcrs_.contains(n)) continue;
                keep &= ~(15u << (28 - 4 * n));
                merged += std::format(" | (cr{} << {})", n, 28 - 4 * n);
                if (saved_cr(n)) continue;
                keep_a &= ~(15u << (28 - 4 * n));
                merged_a += std::format(" | (cr{} << {})", n, 28 - 4 * n);
            }
            if (!merged.empty()) out_s += std::format("c.cr = (c.cr & {}){}; ", hex(keep), merged);
            if (!merged_a.empty()) out_a += std::format("c.cr = (c.cr & {}){}; ", hex(keep_a), merged_a);
        }
        std::string specials_out, specials_in;
        for (const char* s : {"lr", "ctr"})
            if (specials_.contains(s)) {
                if (wspecials_.contains(s)) specials_out += std::format("c.{0} = {0}; ", s);
                specials_in += std::format("{0} = c.{0}; ", s);
            }
        for (const char* s : {"so", "ov", "ca"})
            if (specials_.contains(s)) {
                if (wspecials_.contains(s)) specials_out += std::format("c.xer_{0} = {0}; ", s);
                specials_in += std::format("{0} = c.xer_{0}; ", s);
            }
        out_s += specials_out;
        out_a += specials_out;
        in_s += specials_in;
        in_v += specials_in;  // (the CR fields a callee may change are in it already)
        std::string r = code;
        for (auto [ph, with] : {std::pair{std::string("@OUTA@"), out_a}, std::pair{std::string("@OUT@"), out_s},
                                std::pair{std::string("@INV@"), in_v}, std::pair{std::string("@IN@"), in_s}})
            for (size_t p; (p = r.find(ph)) != std::string::npos;) r.replace(p, ph.size(), with);
        return r;
    }

private:
    // The condition of a bc/bclr/bcctr, after decrementing CTR if BO says so.
    std::string condition(const Insn& in, std::string& pre) {
        const unsigned bo = in.rd(), bi = in.ra();
        std::vector<std::string> parts;
        if (!(bo & 4)) {
            pre += std::format("{0} -= 1u; ", CTRW());
            parts.push_back((bo & 2) ? "ctr == 0u" : "ctr != 0u");
        }
        if (!(bo & 0x10)) {
            const unsigned m = 8u >> (bi & 3);
            const std::string field = CR(bi >> 2);
            parts.push_back((bo & 8) ? std::format("({} & {}u)", field, m) : std::format("!({} & {}u)", field, m));
        }
        if (parts.empty()) return "true";
        std::string c = parts[0];
        for (size_t k = 1; k < parts.size(); ++k) c += " && " + parts[k];
        return c;
    }

    // A transfer to `target` that leaves the function: a tail call.
    bool tail_to(uint32_t target, std::string& out) {
        if (!f_.is_function || !f_.is_function(target)) {
            error_ = std::format("branch to {:08X}, which is neither in the function nor a function", target);
            return false;
        }
        callees_.insert(target);
        out = std::format("{} {}(c); return;", sync_out(), fn_name(target));
        return true;
    }
    // A poll loop's back edge calls hooks->idle (idle.hpp).
    bool idle_loop(uint32_t pc, uint32_t target) const {
        if (!f_.pure_call) return false;
        return poll_loop(f_.insns, target, pc, f_.pure_call);
    }
    std::string idle_then(uint32_t target) {
        return std::format("{{ {} c.hooks->idle(c); {} goto L_{:08X}; }}", sync_out(), sync_in(), target);
    }

    std::string call_to(uint32_t target) {
        callees_.insert(target);
        const bool abi = f_.keeps_abi && f_.keeps_abi(target);
        return abi ? std::format("{} {}(c); {}", sync_out_abi(), fn_name(target), sync_in_volatile())
                   : std::format("{} {}(c); {}", sync_out(), fn_name(target), sync_in());
    }

    // A paired result: each half computed from the old values, then both written.
    bool pair(std::string& out, unsigned d, const std::string& v0, const std::string& v1) {
        out = std::format("    {{ const double t0 = {}; const double t1 = {}; {} = t0; {} = t1; }}\n", v0, v1, FW(d), PW(d));
        return true;
    }

    // A single-precision result: both halves of the FPR (Broadway with paired singles on).
    bool fill(std::string& out, unsigned d, const std::string& value) {
        out = std::format("    {{ const double t = {}; {} = t; {} = t; }}\n", value, FW(d), PW(d));
        return true;
    }

    std::string trap(uint32_t pc, const char* why) {
        return std::format("{} c.hooks->trap(c, {}, \"{}\");", sync_out(), hex(pc), why);
    }

    bool insn(uint32_t pc, const Insn& in, std::string& out) {
        const unsigned d = in.rd(), a = in.ra(), b = in.rb();
        const bool record_form = (ppc::spec(in.op).flags & ppc::kRc) && in.rc();
        auto line = [&](std::string s) { out = "    " + s + "\n"; };
        // The result register, then the record form on it.
        auto arith = [&](unsigned dst, std::string expr) {
            std::string s = std::format("{} = {};", W(dst), expr);
            if (record_form) s += std::format(" {} = record(r{}, {});", CRW(0), dst, SO());
            line(s);
        };
        // An imported variable's address is the runtime's, not the linked one:
        // its halves are taken from rt::import_address at run time.
        const auto ref = f_.data_refs.find(pc);
        auto ref_value = [&]() {
            return std::format("(::qilin::rt::import_address(0x{:08X}u) + {}u)", ref->second.import,
                               static_cast<uint32_t>(ref->second.addend));
        };
        auto low_ref = [&]() { return std::format("static_cast<uint32_t>(static_cast<int16_t>({} & 0xFFFFu))", ref_value()); };
        if (ref != f_.data_refs.end()) {
            if (ref->second.high) {
                if (in.op != Op::addis) {
                    error_ = "the high half of an imported variable's address in something other than addis";
                    return false;
                }
                arith(d, std::format("{} + (({} + 0x8000u) & 0xFFFF0000u)", RA0(a), ref_value()));
                return true;
            }
            if (in.op == Op::addi) {
                arith(d, std::format("{} + {}", RA0(a), low_ref()));
                return true;
            }
            switch (in.op) {  // the loads and stores whose address is ea_d's
            case Op::lbz: case Op::lhz: case Op::lha: case Op::lwz: case Op::stb: case Op::sth: case Op::stw:
            case Op::lfs: case Op::lfd: case Op::stfs: case Op::stfd: break;
            default:
                error_ = std::format("the low half of an imported variable's address in {}", ppc::spec(in.op).name);
                return false;
            }
        }
        auto ea_d = [&]() {
            if (ref != f_.data_refs.end()) return std::format("{} + {}", RA0(a), low_ref());
            return a ? R(a) + plus(in.simm()) : std::format("{}u", static_cast<uint32_t>(in.simm()));
        };
        auto ea_x = [&]() { return std::format("{} + {}", RA0(a), R(b)); };
        // What a store writes: through the runtime if it is a stepped store.
        const auto stepped_it = f_.stepped_stores.find(pc);
        auto stored = [&](const std::string& ea, const std::string& value) {
            if (stepped_it == f_.stepped_stores.end()) return value;
            return std::format("stepped(c, {}, {}, {}u)", ea, value, stepped_it->second);
        };
        switch (in.op) {
        // ---------------------------------------------------------------- integer arithmetic
        case Op::addi: arith(d, a ? R(a) + plus(in.simm()) : std::format("{}u", static_cast<uint32_t>(in.simm()))); return true;
        case Op::addis: arith(d, std::format("{} + {}u", RA0(a), static_cast<uint32_t>(in.simm()) << 16)); return true;
        case Op::add: arith(d, std::format("{} + {}", R(a), R(b))); return true;
        case Op::subf: arith(d, std::format("{} - {}", R(b), R(a))); return true;
        case Op::neg: arith(d, std::format("0u - {}", R(a))); return true;
        case Op::addic: arith(d, std::format("add_carry({}, {}u, 0u, {})", R(a), static_cast<uint32_t>(in.simm()), CA())); return true;
        case Op::addic_rc:
            line(std::format("{0} = add_carry({1}, {2}u, 0u, {3}); {4} = record({0}, {5});", W(d), R(a),
                             static_cast<uint32_t>(in.simm()), CA(), CRW(0), SO()));
            return true;
        case Op::addc: arith(d, std::format("add_carry({}, {}, 0u, {})", R(a), R(b), CA())); return true;
        case Op::adde: arith(d, std::format("add_carry({}, {}, {}, {})", R(a), R(b), CA(), CA())); return true;
        case Op::addme: arith(d, std::format("add_carry({}, 0xFFFFFFFFu, {}, {})", R(a), CA(), CA())); return true;
        case Op::addze: arith(d, std::format("add_carry({}, 0u, {}, {})", R(a), CA(), CA())); return true;
        case Op::subfc: arith(d, std::format("add_carry(~{}, {}, 1u, {})", R(a), R(b), CA())); return true;
        case Op::subfe: arith(d, std::format("add_carry(~{}, {}, {}, {})", R(a), R(b), CA(), CA())); return true;
        case Op::subfic: arith(d, std::format("add_carry(~{}, {}u, 1u, {})", R(a), static_cast<uint32_t>(in.simm()), CA())); return true;
        case Op::subfme: arith(d, std::format("add_carry(~{}, 0xFFFFFFFFu, {}, {})", R(a), CA(), CA())); return true;
        case Op::subfze: arith(d, std::format("add_carry(~{}, 0u, {}, {})", R(a), CA(), CA())); return true;
        case Op::mulli: arith(d, std::format("{} * {}u", R(a), static_cast<uint32_t>(in.simm()))); return true;
        case Op::mullw: arith(d, std::format("{} * {}", R(a), R(b))); return true;
        case Op::mulhw: arith(d, std::format("mulhw({}, {})", R(a), R(b))); return true;
        case Op::mulhwu: arith(d, std::format("mulhwu({}, {})", R(a), R(b))); return true;
        case Op::divw: arith(d, std::format("divw({}, {})", R(a), R(b))); return true;
        case Op::divwu: arith(d, std::format("divwu({}, {})", R(a), R(b))); return true;
        // ---------------------------------------------------------------- compare
        case Op::cmp: line(std::format("{} = compare_signed(static_cast<int32_t>({}), static_cast<int32_t>({}), {});", CRW(in.crfd()), R(a), R(b), SO())); return true;
        case Op::cmpl: line(std::format("{} = compare_unsigned({}, {}, {});", CRW(in.crfd()), R(a), R(b), SO())); return true;
        case Op::cmpi: line(std::format("{} = compare_signed(static_cast<int32_t>({}), {}, {});", CRW(in.crfd()), R(a), in.simm(), SO())); return true;
        case Op::cmpli: line(std::format("{} = compare_unsigned({}, {}u, {});", CRW(in.crfd()), R(a), in.uimm(), SO())); return true;
        // ---------------------------------------------------------------- logical (rA = op(rS, ...))
        case Op::and_: arith(a, std::format("{} & {}", R(d), R(b))); return true;
        case Op::andc: arith(a, std::format("{} & ~{}", R(d), R(b))); return true;
        case Op::or_: arith(a, std::format("{} | {}", R(d), R(b))); return true;
        case Op::orc: arith(a, std::format("{} | ~{}", R(d), R(b))); return true;
        case Op::xor_: arith(a, std::format("{} ^ {}", R(d), R(b))); return true;
        case Op::nor: arith(a, std::format("~({} | {})", R(d), R(b))); return true;
        case Op::nand: arith(a, std::format("~({} & {})", R(d), R(b))); return true;
        case Op::eqv: arith(a, std::format("~({} ^ {})", R(d), R(b))); return true;
        case Op::andi_rc: line(std::format("{0} = {1} & {2}u; {3} = record({0}, {4});", W(a), R(d), in.uimm(), CRW(0), SO())); return true;
        case Op::andis_rc: line(std::format("{0} = {1} & {2}u; {3} = record({0}, {4});", W(a), R(d), in.uimm() << 16, CRW(0), SO())); return true;
        case Op::ori: arith(a, std::format("{} | {}u", R(d), in.uimm())); return true;
        case Op::oris: arith(a, std::format("{} | {}u", R(d), in.uimm() << 16)); return true;
        case Op::xori: arith(a, std::format("{} ^ {}u", R(d), in.uimm())); return true;
        case Op::xoris: arith(a, std::format("{} ^ {}u", R(d), in.uimm() << 16)); return true;
        case Op::cntlzw: arith(a, std::format("static_cast<uint32_t>(std::countl_zero({}))", R(d))); return true;
        case Op::extsb: arith(a, std::format("static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>({})))", R(d))); return true;
        case Op::extsh: arith(a, std::format("static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>({})))", R(d))); return true;
        // ---------------------------------------------------------------- rotate and shift
        case Op::rlwinm: arith(a, std::format("std::rotl({}, {}) & {}", R(d), b, hex(rot_mask(in.mb(), in.me())))); return true;
        case Op::rlwnm: arith(a, std::format("std::rotl({}, static_cast<int>({} & 31u)) & {}", R(d), R(b), hex(rot_mask(in.mb(), in.me())))); return true;
        case Op::rlwimi: {
            const uint32_t m = rot_mask(in.mb(), in.me());
            arith(a, std::format("(std::rotl({}, {}) & {}) | ({} & {})", R(d), b, hex(m), R(a), hex(~m)));
            return true;
        }
        case Op::slw: arith(a, std::format("slw({}, {})", R(d), R(b))); return true;
        case Op::srw: arith(a, std::format("srw({}, {})", R(d), R(b))); return true;
        case Op::sraw: arith(a, std::format("sraw({}, {}, {})", R(d), R(b), CA())); return true;
        case Op::srawi: arith(a, std::format("sraw({}, {}u, {})", R(d), b, CA())); return true;
        // ---------------------------------------------------------------- loads and stores
        case Op::lbz: arith(d, std::format("read8(m, {})", ea_d())); return true;
        case Op::lhz: arith(d, std::format("read16(m, {})", ea_d())); return true;
        case Op::lha: arith(d, std::format("static_cast<uint32_t>(static_cast<int16_t>(read16(m, {})))", ea_d())); return true;
        case Op::lwz: arith(d, std::format("read32(m, {})", ea_d())); return true;
        case Op::lbzx: arith(d, std::format("read8(m, {})", ea_x())); return true;
        case Op::lhzx: arith(d, std::format("read16(m, {})", ea_x())); return true;
        case Op::lhax: arith(d, std::format("static_cast<uint32_t>(static_cast<int16_t>(read16(m, {})))", ea_x())); return true;
        case Op::lwzx: arith(d, std::format("read32(m, {})", ea_x())); return true;
        case Op::lhbrx: arith(d, std::format("std::byteswap(static_cast<uint16_t>(read16(m, {})))", ea_x())); return true;
        case Op::lwbrx: arith(d, std::format("std::byteswap(read32(m, {}))", ea_x())); return true;
        case Op::lbzu: case Op::lhzu: case Op::lhau: case Op::lwzu:
        case Op::lbzux: case Op::lhzux: case Op::lhaux: case Op::lwzux: {
            const bool x = in.op == Op::lbzux || in.op == Op::lhzux || in.op == Op::lhaux || in.op == Op::lwzux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            std::string load;
            switch (in.op) {
            case Op::lbzu: case Op::lbzux: load = "read8(m, ea)"; break;
            case Op::lhzu: case Op::lhzux: load = "read16(m, ea)"; break;
            case Op::lhau: case Op::lhaux: load = "static_cast<uint32_t>(static_cast<int16_t>(read16(m, ea)))"; break;
            default: load = "read32(m, ea)"; break;
            }
            line(std::format("{{ const uint32_t ea = {}; {} = {}; {} = ea; }}", ea, W(d), load, W(a)));
            return true;
        }
        case Op::stb: line(std::format("write8(m, {}, {});", ea_d(), stored(ea_d(), R(d)))); return true;
        case Op::sth: line(std::format("write16(m, {}, {});", ea_d(), stored(ea_d(), R(d)))); return true;
        case Op::stw: line(std::format("write32(m, {}, {});", ea_d(), stored(ea_d(), R(d)))); return true;
        case Op::stbx: line(std::format("write8(m, {}, {});", ea_x(), stored(ea_x(), R(d)))); return true;
        case Op::sthx: line(std::format("write16(m, {}, {});", ea_x(), stored(ea_x(), R(d)))); return true;
        case Op::stwx: line(std::format("write32(m, {}, {});", ea_x(), stored(ea_x(), R(d)))); return true;
        case Op::sthbrx: line(std::format("write16(m, {}, std::byteswap(static_cast<uint16_t>({})));", ea_x(), R(d))); return true;
        case Op::stwbrx: line(std::format("write32(m, {}, std::byteswap({}));", ea_x(), R(d))); return true;
        case Op::stbu: case Op::sthu: case Op::stwu: case Op::stbux: case Op::sthux: case Op::stwux: {
            const bool x = in.op == Op::stbux || in.op == Op::sthux || in.op == Op::stwux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            const char* w = (in.op == Op::stbu || in.op == Op::stbux) ? "write8" : (in.op == Op::sthu || in.op == Op::sthux) ? "write16" : "write32";
            line(std::format("{{ const uint32_t ea = {}; {}(m, ea, {}); {} = ea; }}", ea, w, R(d), W(a)));
            return true;
        }
        case Op::lmw: {
            std::string s = std::format("{{ const uint32_t ea = {};", ea_d());
            for (unsigned r = d; r < 32; ++r) s += std::format(" {} = read32(m, ea + {}u);", W(r), 4 * (r - d));
            line(s + " }");
            return true;
        }
        case Op::stmw: {
            std::string s = std::format("{{ const uint32_t ea = {};", ea_d());
            for (unsigned r = d; r < 32; ++r) s += std::format(" write32(m, ea + {}u, {});", 4 * (r - d), R(r));
            line(s + " }");
            return true;
        }
        // Load/store string immediate: NB bytes (0: 32) from rA (or 0), four
        // to a register from rD on, wrapping from r31 to r0; a last register's
        // unfilled low bytes are zeroed. Green Hills copies small structures so.
        case Op::lswi: case Op::stswi: {
            const unsigned nb = in.rb() ? in.rb() : 32;
            std::string s = std::format("{{ const uint32_t ea = {};", RA0(a));
            for (unsigned k = 0; k * 4 < nb; ++k) {
                const unsigned r = (d + k) % 32, bytes = std::min(4u, nb - 4 * k);
                if (in.op == Op::lswi) {
                    std::string v;
                    for (unsigned i = 0; i < bytes; ++i)
                        v += std::format("{}(read8(m, ea + {}u) << {})", i ? " | " : "", 4 * k + i, 24 - 8 * i);
                    s += std::format(" {} = {};", W(r), v);
                } else {
                    for (unsigned i = 0; i < bytes; ++i)
                        s += std::format(" write8(m, ea + {}u, static_cast<uint8_t>({} >> {}));", 4 * k + i, R(r), 24 - 8 * i);
                }
            }
            line(s + " }");
            return true;
        }
        case Op::lwarx:
            line(std::format("{} = lwarx(c, {});", W(d), ea_x()));
            return true;
        case Op::stwcx_rc:
            line(std::format("{} = (stwcx(c, {}, {}) ? 2u : 0u) | {};", CRW(0), ea_x(), R(d), SO()));
            return true;
        case Op::dcbz: line(std::format("zero_block(c, {});", ea_x())); return true;
        case Op::dcbf: case Op::dcbst: case Op::dcbt: case Op::dcbtst: case Op::icbi:
        case Op::sync: case Op::isync: case Op::eieio:
            line("/* cache or ordering hint: nothing to do on a coherent host */");
            return true;
        // ---------------------------------------------------------------- condition register
        case Op::crand: case Op::crandc: case Op::creqv: case Op::crnand:
        case Op::crnor: case Op::cror: case Op::crorc: case Op::crxor: {
            auto bit = [&](unsigned n) { return std::format("(({} >> {}u) & 1u)", CR(n >> 2), 3 - (n & 3)); };
            const std::string x = bit(a), y = bit(b);
            std::string v;
            switch (in.op) {
            case Op::crand: v = x + " & " + y; break;
            case Op::crandc: v = x + " & (" + y + " ^ 1u)"; break;
            case Op::creqv: v = "(" + x + " ^ " + y + ") ^ 1u"; break;
            case Op::crnand: v = "(" + x + " & " + y + ") ^ 1u"; break;
            case Op::crnor: v = "(" + x + " | " + y + ") ^ 1u"; break;
            case Op::cror: v = x + " | " + y; break;
            case Op::crorc: v = x + " | (" + y + " ^ 1u)"; break;
            default: v = x + " ^ " + y; break;
            }
            const unsigned sh = 3 - (d & 3);
            const std::string f = CRW(d >> 2);
            line(std::format("{{ const uint32_t v = {}; {} = ({} & {}u) | (v << {}u); }}", v, f, f, 15u & ~(1u << sh), sh));
            return true;
        }
        case Op::mcrf: line(std::format("{} = {};", CRW(in.crfd()), CR(in.crfs()))); return true;
        case Op::mcrxr:
            line(std::format("{} = ({} << 3) | ({} << 2) | ({} << 1); {} = 0u; {} = 0u; {} = 0u;", CRW(in.crfd()), SOW(), OVW(), CA(), SOW(), OVW(), CA()));
            return true;
        case Op::mfcr: {
            std::string v;
            for (unsigned n = 0; n < 8; ++n) v += std::format("{}({} << {})", n ? " | " : "", CR(n), 28 - 4 * n);
            line(std::format("{} = {};", W(d), v));
            return true;
        }
        case Op::mtcrf: {
            std::string s;
            for (unsigned n = 0; n < 8; ++n)
                if (in.crm() & (0x80u >> n)) s += std::format("{} = ({} >> {}) & 15u; ", CRW(n), R(d), 28 - 4 * n);
            line(s.empty() ? "/* mtcrf with an empty mask */" : s);
            return true;
        }
        // ---------------------------------------------------------------- special-purpose registers
        case Op::mfspr: {
            const unsigned n = in.spr();
            if (n == kLr) line(std::format("{} = {};", W(d), LR()));
            else if (n == kCtr) line(std::format("{} = {};", W(d), CTR()));
            else if (n == kXer) {
                line(std::format("{} = ({} << 31) | ({} << 30) | ({} << 29) | (c.xer_bc & 0x7Fu);", W(d), SO(), OVW(), CA()));
            } else line(std::format("{} = c.gqr[{}];", W(d), gqr_index(n)));
            return true;
        }
        case Op::mtspr: {
            const unsigned n = in.spr();
            if (n == kLr) line(std::format("{} = {};", LRW(), R(d)));
            else if (n == kCtr) line(std::format("{} = {};", CTRW(), R(d)));
            else if (n == kXer)
                line(std::format("{0} = {4} >> 31; {1} = ({4} >> 30) & 1u; {2} = ({4} >> 29) & 1u; c.xer_bc = {4} & 0x7Fu;", SOW(), OVW(), CA(), "", R(d)));
            else line(std::format("c.gqr[{}] = {};", gqr_index(n), R(d)));
            return true;
        }
        // ---------------------------------------------------------------- traps
        case Op::tw: case Op::twi: {
            const unsigned to = d;
            const std::string x = R(a), y = in.op == Op::tw ? R(b) : std::format("{}u", static_cast<uint32_t>(in.simm()));
            if (to == 31) {
                line(trap(pc, "unconditional trap"));
                return true;
            }
            std::vector<std::string> c;
            if (to & 16) c.push_back(std::format("static_cast<int32_t>({}) < static_cast<int32_t>({})", x, y));
            if (to & 8) c.push_back(std::format("static_cast<int32_t>({}) > static_cast<int32_t>({})", x, y));
            if (to & 4) c.push_back(std::format("{} == {}", x, y));
            if (to & 2) c.push_back(std::format("{} < {}", x, y));
            if (to & 1) c.push_back(std::format("{} > {}", x, y));
            std::string cond = c.empty() ? "false" : c[0];
            for (size_t k = 1; k < c.size(); ++k) cond += " || " + c[k];
            line(std::format("if ({}) {{ {} }}", cond, trap(pc, "conditional trap")));
            return true;
        }
        // ---------------------------------------------------------------- branches
        case Op::b: {
            const uint32_t t = in.branch_target(pc);
            if (in.lk()) {
                if (f_.not_calls.contains(pc)) {
                    line(std::format("{} = {};", LRW(), hex(pc + 4)));
                    return true;
                }
                if (f_.undefined_calls.contains(pc)) {  // the program checks for it first: never reached
                    line(trap(pc, "call to a weak function the program doesn't define"));
                    return true;
                }
                if (!f_.is_function || !f_.is_function(t)) {
                    error_ = std::format("call to {:08X}, which isn't a known function", t);
                    return false;
                }
                line(std::format("{} = {}; {}", LRW(), hex(pc + 4), call_to(t)));
                return true;
            }
            if (present_.contains(t)) {
                line(idle_loop(pc, t) ? idle_then(t) : std::format("goto L_{:08X};", t));
                return true;
            }
            std::string s;
            if (!tail_to(t, s)) return false;
            line(s);
            return true;
        }
        case Op::bc: {
            const uint32_t t = in.branch_target(pc);
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                pre += std::format("{} = {}; ", LRW(), hex(pc + 4));
                if (t == pc + 4) {  // the get-PC idiom: only LR changes
                    line(pre);
                    return true;
                }
                if (!f_.is_function || !f_.is_function(t)) {
                    error_ = std::format("conditional call to {:08X}, which isn't a known function", t);
                    return false;
                }
                line(std::format("{}if ({}) {{ {} }}", pre, cond, call_to(t)));
                return true;
            }
            if (present_.contains(t)) {
                if (idle_loop(pc, t)) line(std::format("{}if ({}) {}", pre, cond, idle_then(t)));
                else line(std::format("{}if ({}) goto L_{:08X};", pre, cond, t));
                return true;
            }
            std::string s;
            if (!tail_to(t, s)) return false;
            line(std::format("{}if ({}) {{ {} }}", pre, cond, s));
            return true;
        }
        case Op::bclr: {
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                line(std::format("{{ const uint32_t t = {0}; {1}{0} = {2}; if ({3}) {{ {4} c.hooks->call(c, t & ~3u); {5} }} }}", LRW(), pre,
                                 hex(pc + 4), cond, sync_out(), sync_in()));
                return true;
            }
            line(cond == "true" ? std::format("{}{} return;", pre, sync_out()) : std::format("{}if ({}) {{ {} return; }}", pre, cond, sync_out()));
            return true;
        }
        case Op::bcctr: {
            if (auto it = tables_.find(pc); it != tables_.end()) {
                std::string s = std::format("switch ({}) {{", CTR());
                for (uint32_t t : it->second->targets) s += std::format(" case {}: goto L_{:08X};", hex(t), t);
                // The return after the trap (which doesn't come back) keeps
                // the default from running on into the first case's label:
                // Clang 22 crashes on that shape (a switch of gotos whose
                // default falls out of it), found on the game's code.
                s += std::format(" default: {} return; }}", trap(pc, "switch to an address outside its table"));
                line(s);
                return true;
            }
            std::string pre;
            const std::string cond = condition(in, pre);
            if (in.lk()) {
                line(std::format("{}{} = {}; if ({}) {{ {} c.hooks->call(c, {} & ~3u); {} }}", pre, LRW(), hex(pc + 4), cond, sync_out(), CTR(), sync_in()));
                return true;
            }
            line(std::format("{}if ({}) {{ {} c.hooks->call(c, {} & ~3u); return; }}", pre, cond, sync_out(), CTR()));
            return true;
        }
        // ---------------------------------------------------------------- floating point (rt::fp)
        case Op::fadd: line(std::format("{} = fp::flush(fp::add({}, {}));", FW(d), F(a), F(b))); return true;
        case Op::fsub: line(std::format("{} = fp::flush(fp::sub({}, {}));", FW(d), F(a), F(b))); return true;
        case Op::fmul: line(std::format("{} = fp::flush(fp::mul({}, {}));", FW(d), F(a), F(in.rc_reg()))); return true;
        case Op::fdiv: line(std::format("{} = fp::flush(fp::div({}, {}));", FW(d), F(a), F(b))); return true;
        case Op::fadds: return fill(out, d, std::format("fp::single(fp::add({}, {}))", F(a), F(b)));
        case Op::fsubs: return fill(out, d, std::format("fp::single(fp::sub({}, {}))", F(a), F(b)));
        case Op::fmuls: return fill(out, d, std::format("fp::single(fp::mul({}, fp::round25({})))", F(a), F(in.rc_reg())));
        case Op::fdivs: return fill(out, d, std::format("fp::single(fp::div({}, {}))", F(a), F(b)));
        case Op::fmadd: case Op::fmsub: case Op::fnmadd: case Op::fnmsub: {
            const bool sub = in.op == Op::fmsub || in.op == Op::fnmsub, neg = in.op == Op::fnmadd || in.op == Op::fnmsub;
            const std::string v = std::format("fp::flush(fp::madd({}, {}, {}, {}))", F(a), F(in.rc_reg()), F(b), sub);
            line(std::format("{} = {};", FW(d), neg ? "fp::neg_unless_nan(" + v + ")" : v));
            return true;
        }
        case Op::fmadds: case Op::fmsubs: case Op::fnmadds: case Op::fnmsubs: {
            const bool sub = in.op == Op::fmsubs || in.op == Op::fnmsubs, neg = in.op == Op::fnmadds || in.op == Op::fnmsubs;
            const std::string v = std::format("fp::single(fp::madd_single({}, {}, {}, {}))", F(a), F(in.rc_reg()), F(b), sub);
            return fill(out, d, neg ? "fp::neg_unless_nan(" + v + ")" : v);
        }
        case Op::frsp: return fill(out, d, std::format("fp::single({})", F(b)));
        case Op::fres: return fill(out, d, std::format("fp::estimate_reciprocal({})", F(b)));
        case Op::frsqrte: line(std::format("{} = fp::estimate_rsqrt({});", FW(d), F(b))); return true;
        case Op::fctiw: line(std::format("{} = fp::to_int({}, false);", FW(d), F(b))); return true;
        case Op::fctiwz: line(std::format("{} = fp::to_int({}, true);", FW(d), F(b))); return true;
        case Op::fmr: line(std::format("{} = {};", FW(d), F(b))); return true;
        case Op::fneg: line(std::format("{} = fp::from_bits(fp::bits({}) ^ fp::kSign);", FW(d), F(b))); return true;
        case Op::fabs: line(std::format("{} = fp::from_bits(fp::bits({}) & ~fp::kSign);", FW(d), F(b))); return true;
        case Op::fnabs: line(std::format("{} = fp::from_bits(fp::bits({}) | fp::kSign);", FW(d), F(b))); return true;
        case Op::fsel: line(std::format("{} = {} >= -0.0 ? {} : {};", FW(d), F(a), F(in.rc_reg()), F(b))); return true;
        case Op::fcmpu: case Op::fcmpo: line(std::format("{} = fp::compare({}, {});", CRW(in.crfd()), F(a), F(b))); return true;
        // FP loads and stores: lfs fills both halves (the manual's bit conversion), lfd only ps0.
        case Op::lfs: return fill(out, d, std::format("fp::load_single(read32(m, {}))", ea_d()));
        case Op::lfsx: return fill(out, d, std::format("fp::load_single(read32(m, {}))", ea_x()));
        case Op::lfd: line(std::format("{} = fp::from_bits(read64(m, {}));", FW(d), ea_d())); return true;
        case Op::lfdx: line(std::format("{} = fp::from_bits(read64(m, {}));", FW(d), ea_x())); return true;
        case Op::lfsu: case Op::lfsux: case Op::lfdu: case Op::lfdux: {
            const bool x = in.op == Op::lfsux || in.op == Op::lfdux, s1 = in.op == Op::lfsu || in.op == Op::lfsux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            if (s1)
                line(std::format("{{ const uint32_t ea = {}; const double t = fp::load_single(read32(m, ea)); {} = t; {} = t; {} = ea; }}", ea, FW(d), PW(d), W(a)));
            else
                line(std::format("{{ const uint32_t ea = {}; {} = fp::from_bits(read64(m, ea)); {} = ea; }}", ea, FW(d), W(a)));
            return true;
        }
        case Op::stfs: line(std::format("write32(m, {}, {});", ea_d(), stored(ea_d(), std::format("fp::store_single({})", F(d))))); return true;
        case Op::stfsx: line(std::format("write32(m, {}, {});", ea_x(), stored(ea_x(), std::format("fp::store_single({})", F(d))))); return true;
        case Op::stfd: line(std::format("write64(m, {}, fp::bits({}));", ea_d(), F(d))); return true;
        case Op::stfdx: line(std::format("write64(m, {}, fp::bits({}));", ea_x(), F(d))); return true;
        case Op::stfiwx: line(std::format("write32(m, {}, static_cast<uint32_t>(fp::bits({})));", ea_x(), F(d))); return true;
        case Op::stfsu: case Op::stfsux: case Op::stfdu: case Op::stfdux: {
            const bool x = in.op == Op::stfsux || in.op == Op::stfdux, s1 = in.op == Op::stfsu || in.op == Op::stfsux;
            const std::string ea = x ? std::format("{} + {}", R(a), R(b)) : R(a) + plus(in.simm());
            line(std::format("{{ const uint32_t ea = {}; {}; {} = ea; }}", ea,
                             s1 ? std::format("write32(m, ea, fp::store_single({}))", F(d)) : std::format("write64(m, ea, fp::bits({}))", F(d)), W(a)));
            return true;
        }
        // ---------------------------------------------------------------- paired singles
        case Op::psq_l: case Op::psq_lu: case Op::psq_lx: case Op::psq_lux:
        case Op::psq_st: case Op::psq_stu: case Op::psq_stx: case Op::psq_stux: {
            const bool x = in.op == Op::psq_lx || in.op == Op::psq_lux || in.op == Op::psq_stx || in.op == Op::psq_stux;
            const bool u = in.op == Op::psq_lu || in.op == Op::psq_lux || in.op == Op::psq_stu || in.op == Op::psq_stux;
            const bool load = in.op == Op::psq_l || in.op == Op::psq_lu || in.op == Op::psq_lx || in.op == Op::psq_lux;
            const unsigned i = x ? in.psqx_i() : in.psq_i(), w = x ? in.psqx_w() : in.psq_w();
            const std::string base = u ? R(a) : RA0(a);
            const std::string ea = x ? (base == "0u" ? R(b) : std::format("{} + {}", base, R(b)))
                                     : (base == "0u" ? std::format("{}u", static_cast<uint32_t>(in.psq_d())) : base + plus(in.psq_d()));
            std::string s = std::format("{{ const uint32_t ea = {}; ", ea);
            // A stepped store: what was there kept, and mended by the runtime after.
            const bool mend = !load && stepped_it != f_.stepped_stores.end();
            if (mend) s += "uint32_t sv[2] = {}; const bool sv_on = g_stepped_fix != nullptr; if (sv_on) [[unlikely]] { sv[0] = read32(m, ea); sv[1] = read32(m, ea + 4); } ";
            s += load ? std::format("psq_load(c, m, ea, {}, {}, {}, {});", i, w != 0, FW(d), PW(d))
                      : std::format("psq_store(c, m, ea, {}, {}, {}, {});", i, w != 0, F(d), P(d));
            if (mend) s += std::format(" if (sv_on) [[unlikely]] g_stepped_fix(c, ea, sv, {}, {}u);", w != 0 ? 1 : 2, stepped_it->second);
            if (u) s += std::format(" {} = ea;", W(a));
            line(s + " }");
            return true;
        }
        case Op::ps_add: return pair(out, d, std::format("fp::single(fp::add({}, {}))", F(a), F(b)), std::format("fp::single(fp::add({}, {}))", P(a), P(b)));
        case Op::ps_sub: return pair(out, d, std::format("fp::single(fp::sub({}, {}))", F(a), F(b)), std::format("fp::single(fp::sub({}, {}))", P(a), P(b)));
        case Op::ps_div: return pair(out, d, std::format("fp::single(fp::div({}, {}))", F(a), F(b)), std::format("fp::single(fp::div({}, {}))", P(a), P(b)));
        case Op::ps_mul: {
            const unsigned cr = in.rc_reg();
            return pair(out, d, std::format("fp::single(fp::mul({}, fp::round25({})))", F(a), F(cr)),
                        std::format("fp::single(fp::mul({}, fp::round25({})))", P(a), P(cr)));
        }
        case Op::ps_muls0: case Op::ps_muls1: {
            const std::string cv = in.op == Op::ps_muls0 ? F(in.rc_reg()) : P(in.rc_reg());
            return pair(out, d, std::format("fp::single(fp::mul({}, fp::round25({})))", F(a), cv),
                        std::format("fp::single(fp::mul({}, fp::round25({})))", P(a), cv));
        }
        case Op::ps_madd: case Op::ps_msub: case Op::ps_nmadd: case Op::ps_nmsub:
        case Op::ps_madds0: case Op::ps_madds1: {
            const bool sub = in.op == Op::ps_msub || in.op == Op::ps_nmsub, neg = in.op == Op::ps_nmadd || in.op == Op::ps_nmsub;
            const unsigned cr = in.rc_reg();
            const std::string c0 = in.op == Op::ps_madds1 ? P(cr) : F(cr), c1 = in.op == Op::ps_madds0 ? F(cr) : P(cr);
            auto one = [&](const std::string& x, const std::string& cv, const std::string& y) {
                const std::string v = std::format("fp::single(fp::madd_single({}, {}, {}, {}))", x, cv, y, sub);
                return neg ? "fp::neg_unless_nan(" + v + ")" : v;
            };
            return pair(out, d, one(F(a), c0, F(b)), one(P(a), c1, P(b)));
        }
        case Op::ps_sum0:
            return pair(out, d, std::format("fp::single(fp::add({}, {}))", F(a), P(b)), std::format("fp::single({})", P(in.rc_reg())));
        case Op::ps_sum1:
            return pair(out, d, std::format("fp::single({})", F(in.rc_reg())), std::format("fp::single(fp::add({}, {}))", F(a), P(b)));
        case Op::ps_merge00: return pair(out, d, F(a), F(b));
        case Op::ps_merge01: return pair(out, d, F(a), P(b));
        case Op::ps_merge10: return pair(out, d, P(a), F(b));
        case Op::ps_merge11: return pair(out, d, P(a), P(b));
        case Op::ps_mr: return pair(out, d, F(b), P(b));
        case Op::ps_neg: return pair(out, d, std::format("fp::from_bits(fp::bits({}) ^ fp::kSign)", F(b)), std::format("fp::from_bits(fp::bits({}) ^ fp::kSign)", P(b)));
        case Op::ps_abs: return pair(out, d, std::format("fp::from_bits(fp::bits({}) & ~fp::kSign)", F(b)), std::format("fp::from_bits(fp::bits({}) & ~fp::kSign)", P(b)));
        case Op::ps_nabs: return pair(out, d, std::format("fp::from_bits(fp::bits({}) | fp::kSign)", F(b)), std::format("fp::from_bits(fp::bits({}) | fp::kSign)", P(b)));
        case Op::ps_sel: {
            const unsigned cr = in.rc_reg();
            return pair(out, d, std::format("{} >= -0.0 ? {} : {}", F(a), F(cr), F(b)), std::format("{} >= -0.0 ? {} : {}", P(a), P(cr), P(b)));
        }
        case Op::ps_res: return pair(out, d, std::format("fp::estimate_reciprocal({})", F(b)), std::format("fp::estimate_reciprocal({})", P(b)));
        case Op::ps_rsqrte:
            return pair(out, d, std::format("fp::single(fp::estimate_rsqrt({}))", F(b)), std::format("fp::single(fp::estimate_rsqrt({}))", P(b)));
        case Op::ps_cmpu0: case Op::ps_cmpo0: line(std::format("{} = fp::compare({}, {});", CRW(in.crfd()), F(a), F(b))); return true;
        case Op::ps_cmpu1: case Op::ps_cmpo1: line(std::format("{} = fp::compare({}, {});", CRW(in.crfd()), P(a), P(b))); return true;
        default:
            error_ = std::format("{} isn't handled by the lifter", ppc::spec(in.op).name);
            return false;
        }
    }

    const LiftInput& f_;
    std::set<uint32_t> present_, labels_, callees_;
    std::map<uint32_t, const JumpTable*> tables_;
    std::set<unsigned> gprs_, crs_, fprs_, ps1s_, wgprs_, wcrs_, wfprs_, wps1s_;
    std::set<std::string> specials_, wspecials_;
    std::string error_;
};

}  // namespace

Lifted lift(const LiftInput& f) {
    Emitter e(f);
    Lifted out = e.run();
    if (out.ok) out.code = e.expand(out.code);
    return out;
}

LiftInput lift_input(const Cfg& cfg, const Function& f, const std::map<uint32_t, uint32_t>* stepped, const std::map<uint32_t, SteppedCall>* calls) {
    LiftInput in;
    in.start = f.start;
    for (uint32_t a : f.insns) {
        const Insn i = cfg.insn(a);
        in.insns.emplace_back(a, i);
        if (stepped)
            if (const auto it = stepped->find(a); it != stepped->end()) in.stepped_stores.insert(*it);
        if (calls)
            if (const auto it = calls->find(a); it != calls->end()) in.stepped_calls.insert(*it);
        if (i.op == Op::b && i.lk() && i.branch_target(a) == a + 4) in.not_calls.insert(a);
        if (cfg.image().branches_to_undefined_at.contains(a)) in.undefined_calls.insert(a);
        if (auto it = cfg.image().data_refs.find(a); it != cfg.image().data_refs.end()) in.data_refs.emplace(a, it->second);
    }
    in.jtabs = f.jtabs;
    in.falls_into = f.falls_into;
    const auto& fs = cfg.functions();
    in.is_function = [&fs](uint32_t a) { return fs.contains(a); };
    in.pure_call = [&cfg](uint32_t target, RegEffects& e) {
        const FunctionInsns code = [&cfg](uint32_t start) {
            std::vector<std::pair<uint32_t, Insn>> v;
            const auto it = cfg.functions().find(start);
            if (it != cfg.functions().end())
                for (uint32_t a : it->second.insns) v.emplace_back(a, cfg.insn(a));
            return v;
        };
        return pure_function(target, code, e);
    };
    return in;
}

}  // namespace qilin
