#include "accumulate.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <set>

namespace qilin {
namespace {

using ppc::Insn;
using ppc::Op;
using ppc::Opnd;

// What a register holds of a loaded value.
enum class Stage : uint8_t {
    none,
    value,    // the value as loaded (or a copy)
    updated,  // the value with something added, or scaled
    derived,  // made from it some other way: not a candidate, but what's added from it is an ease
};

struct Taint {
    Stage stage = Stage::none;
    UpdateWidth width = UpdateWidth::f32;
    UpdatePlace place = UpdatePlace::field;
    uint8_t base = 0, index = 0;
    int32_t offset = 0;
    uint32_t address = 0;
    uint32_t load_at = 0;
    bool added = false, scaled = false, eased = false, constant = true;
    int32_t by = 0;

    bool on() const { return stage != Stage::none; }
    bool main() const { return stage == Stage::value || stage == Stage::updated; }
    bool same_place(const Taint& o) const {
        if (place != o.place) return false;
        if (place == UpdatePlace::global) return address == o.address;
        if (place == UpdatePlace::field) return base == o.base && offset == o.offset;
        return base == o.base && index == o.index;
    }
    bool uses(unsigned r) const {
        if (!on() || place == UpdatePlace::global) return false;
        return base == r || (place == UpdatePlace::element && index == r);
    }
};

// What flows together: a value is kept if either path carries it (the
// updated one first).
Taint join(const Taint& a, const Taint& b) {
    if (!a.on()) return b;
    if (!b.on()) return a;
    const auto rank = [](Stage s) { return s == Stage::updated ? 3 : s == Stage::value ? 2 : 1; };
    Taint t = rank(a.stage) >= rank(b.stage) ? a : b;
    const Taint& o = rank(a.stage) >= rank(b.stage) ? b : a;
    if (o.stage == Stage::updated) {
        t.added |= o.added, t.scaled |= o.scaled, t.eased |= o.eased;
        if (!o.constant || o.by != t.by) t.constant = false;
    }
    return t;
}

// A register: up to two loaded values it may be carrying (a sum of two
// fields is either's update, until the store says which).
struct Reg {
    Taint t[2];
    bool on() const { return t[0].on() || t[1].on(); }
    bool main() const { return t[0].main() || t[1].main(); }
    bool has(const Taint& x) const { return (t[0].on() && t[0].same_place(x)) || (t[1].on() && t[1].same_place(x)); }
    void put(const Taint& x) {
        if (!x.on()) return;
        for (Taint& have : t)
            if (have.on() && have.same_place(x)) {
                have = join(have, x);
                return;
            }
        for (Taint& have : t)
            if (!have.on()) {
                have = x;
                return;
            }
        for (Taint& have : t)
            if (x.stage == Stage::updated && have.stage != Stage::updated) {
                have = x;
                return;
            }
    }
    void drop_uses(unsigned r) {
        for (Taint& have : t)
            if (have.uses(r)) have = {};
    }
};

struct State {
    bool live = false;
    Reg g[32], f[32];
    std::optional<uint32_t> k[32];  // a GPR's constant, when known (lis/addi: a global's address)

    void kill_g(unsigned r) {
        g[r] = {};
        k[r].reset();
        for (Reg& x : g) x.drop_uses(r);
        for (Reg& x : f) x.drop_uses(r);
    }
    void kill_f(unsigned r) { f[r] = {}; }
};

void join_into(State& into, const State& from) {
    if (!from.live) return;
    if (!into.live) {
        into = from;
        return;
    }
    for (unsigned r = 0; r < 32; ++r) {
        for (const Taint& x : from.g[r].t) into.g[r].put(x);
        for (const Taint& x : from.f[r].t) into.f[r].put(x);
        if (into.k[r] != from.k[r]) into.k[r].reset();
    }
}

Reg derived_from(const Reg& a, const Reg& b = {}) {
    Reg out;
    for (const Reg* r : {&a, &b})
        for (const Taint& x : r->t)
            if (x.on() && !out.on()) {
                out.t[0] = x;
                out.t[0].stage = Stage::derived;
            }
    return out;
}
// a + b (or a - b, where only a can be the value): each loaded value in it
// is a candidate, the rest what's added. What's added from the value itself
// makes it an ease.
Reg add_of(const Reg& a, const Reg& b, bool b_may_be_main = true) {
    Reg out;
    const auto take = [&](const Reg& from, const Reg& other) {
        for (const Taint& x : from.t) {
            if (!x.main()) continue;
            Taint u = x;
            u.stage = Stage::updated;
            u.added = true;
            u.constant = false;
            if (other.has(x)) u.eased = true;
            out.put(u);
        }
    };
    take(a, b);
    if (b_may_be_main) take(b, a);
    return out.on() ? out : derived_from(a, b);
}
// a scaled by b: an update when b has nothing of a value in it.
Reg scale_of(const Reg& a, const Reg& b) {
    const Reg* value = a.main() && !b.on() ? &a : b.main() && !a.on() ? &b : nullptr;
    if (!value) return derived_from(a, b);
    Reg out;
    for (const Taint& x : value->t) {
        if (!x.main()) continue;
        Taint u = x;
        u.stage = Stage::updated;
        u.scaled = true;
        u.constant = false;
        out.put(u);
    }
    return out;
}

bool is_call(const Insn& in) {
    return (in.op == Op::b || in.op == Op::bc || in.op == Op::bcctr || in.op == Op::bclr) && in.lk();
}

struct Scan {
    const Cfg& cfg;
    const Function& f;
    std::vector<Update> found;
    std::vector<std::pair<uint32_t, uint32_t>> loops;  // [target, branch] of each backward branch

    bool inside(uint32_t a) const { return a >= f.start && a < f.end; }

    void load(State& s, uint32_t pc, const Insn& in, UpdateWidth width, bool fp, bool indexed) { load(s, pc, in, width, fp, indexed, in.simm()); }
    void load(State& s, uint32_t pc, const Insn& in, UpdateWidth width, bool fp, bool indexed, int32_t disp) {
        Taint t;
        const unsigned ra = in.ra(), rd = in.rd();
        if (ra != 0 && ra != 1) {
            t.stage = Stage::value;
            t.width = width;
            t.load_at = pc;
            if (indexed) {
                t.place = UpdatePlace::element;
                t.base = static_cast<uint8_t>(ra), t.index = static_cast<uint8_t>(in.rb());
                if (in.rb() == 1) t = {};
            } else if (s.k[ra]) {
                t.place = UpdatePlace::global;
                t.address = *s.k[ra] + static_cast<uint32_t>(disp);
            } else {
                t.place = UpdatePlace::field;
                t.base = static_cast<uint8_t>(ra), t.offset = disp;
            }
        }
        if (fp) {
            s.kill_f(rd);
            s.f[rd].put(t);
        } else {
            s.kill_g(rd);
            if (!t.uses(rd)) s.g[rd].put(t);
        }
    }

    void store(const State& s, uint32_t pc, const Insn& in, UpdateWidth width, bool fp, bool indexed) { store(s, pc, in, width, fp, indexed, in.simm()); }
    void store(const State& s, uint32_t pc, const Insn& in, UpdateWidth width, bool fp, bool indexed, int32_t disp) {
        const Reg& reg = fp ? s.f[in.rd()] : s.g[in.rd()];
        for (const Taint& t : reg.t) store_of(s, pc, in, width, indexed, disp, t);
    }
    void store_of(const State& s, uint32_t pc, const Insn& in, UpdateWidth width, bool indexed, int32_t disp, const Taint& t) {
        if (t.stage != Stage::updated) return;
        const bool width_fits = t.width == width || (width == UpdateWidth::u16 && t.width == UpdateWidth::s16);
        if (!width_fits) return;
        const unsigned ra = in.ra();
        if (ra == 0 || ra == 1) return;
        Taint here;
        here.stage = Stage::value;
        if (indexed) {
            here.place = UpdatePlace::element, here.base = static_cast<uint8_t>(ra), here.index = static_cast<uint8_t>(in.rb());
        } else if (s.k[ra]) {
            here.place = UpdatePlace::global, here.address = *s.k[ra] + static_cast<uint32_t>(disp);
        } else {
            here.place = UpdatePlace::field, here.base = static_cast<uint8_t>(ra), here.offset = disp;
        }
        if (!t.same_place(here)) return;
        if (t.constant && t.by == 0 && !t.scaled) return;  // added and taken away again
        Update u;
        u.function = f.start, u.load_at = t.load_at, u.store_at = pc;
        u.width = t.width, u.place = t.place, u.base = t.base, u.index = t.index, u.offset = t.offset, u.address = t.address;
        u.added = t.added, u.scaled = t.scaled, u.eased = t.eased, u.constant = t.constant && !t.scaled, u.by = t.by;
        for (const auto& [lo, hi] : loops)
            if (t.load_at >= lo && t.load_at <= hi) u.in_loop = true;
        for (const Update& have : found)
            if (have.load_at == u.load_at && have.store_at == u.store_at) return;
        found.push_back(u);
    }

    // The registers an instruction with no rule of its own writes and reads,
    // from its operand list: the first operand is what it writes, unless it
    // stores, compares or branches.
    void other(State& s, const Insn& in) {
        const ppc::Spec& spec = ppc::spec(in.op);
        const auto reg_of = [&](Opnd o) -> int {
            switch (o) {
            case Opnd::rD: case Opnd::fD: return static_cast<int>(in.rd());
            case Opnd::rA: case Opnd::rA0: case Opnd::fA: case Opnd::d_rA0: case Opnd::psq_d_rA0: return static_cast<int>(in.ra());
            case Opnd::rB: case Opnd::fB: return static_cast<int>(in.rb());
            case Opnd::fC: return static_cast<int>(in.rc_reg());
            default: return -1;
            }
        };
        const auto is_f = [](Opnd o) { return o == Opnd::fD || o == Opnd::fA || o == Opnd::fB || o == Opnd::fC; };
        const auto is_g = [](Opnd o) { return o == Opnd::rD || o == Opnd::rA || o == Opnd::rA0 || o == Opnd::rB || o == Opnd::d_rA0 || o == Opnd::psq_d_rA0; };
        Reg from;
        const bool writes_first = !(spec.flags & (ppc::kStore | ppc::kBranch));
        for (size_t i = writes_first ? 1 : 0; i < std::size(spec.operands); ++i) {
            const Opnd o = spec.operands[i];
            const int r = reg_of(o);
            if (r < 0) continue;
            if (o == Opnd::rA0 && r == 0) continue;
            const Reg& t = is_f(o) ? s.f[r] : s.g[r];
            if (t.on() && !from.on()) from = derived_from(t);
        }
        if (writes_first) {
            const Opnd o = spec.operands[0];
            const int r = reg_of(o);
            if (r >= 0 && is_f(o)) {
                s.kill_f(static_cast<unsigned>(r));
                s.f[r] = from;
            } else if (r >= 0 && is_g(o)) {
                s.kill_g(static_cast<unsigned>(r));
                from.drop_uses(static_cast<unsigned>(r));
                s.g[r] = from;
            }
        }
        // Loads and stores with update write their base as well.
        switch (in.op) {
        case Op::lbzu: case Op::lbzux: case Op::lhau: case Op::lhaux: case Op::lhzu: case Op::lhzux: case Op::lwzu: case Op::lwzux:
        case Op::lfdu: case Op::lfdux: case Op::lfsu: case Op::lfsux: case Op::psq_lu: case Op::psq_lux:
        case Op::stbu: case Op::stbux: case Op::sthu: case Op::sthux: case Op::stwu: case Op::stwux:
        case Op::stfdu: case Op::stfdux: case Op::stfsu: case Op::stfsux: case Op::psq_stu: case Op::psq_stux:
            s.kill_g(in.ra());
            break;
        case Op::lmw:
            for (unsigned r = in.rd(); r < 32; ++r) s.kill_g(r);
            break;
        case Op::lswi: case Op::lswx:
            for (unsigned r = 0; r < 32; ++r) s.kill_g(r);
            break;
        default: break;
        }
    }

    void set_g(State& s, unsigned r, Reg t, std::optional<uint32_t> k = std::nullopt) {
        s.kill_g(r);
        t.drop_uses(r);
        s.g[r] = t;
        s.k[r] = k;
    }
    void set_f(State& s, unsigned r, const Reg& t) {
        s.kill_f(r);
        s.f[r] = t;
    }

    void step(State& s, uint32_t pc, const Insn& in) {
        if (is_call(in)) {
            // A call keeps r1, r2, r13 to r31 and f14 to f31.
            s.kill_g(0);
            for (unsigned r = 3; r <= 12; ++r) s.kill_g(r);
            for (unsigned r = 0; r <= 13; ++r) s.kill_f(r);
            return;
        }
        switch (in.op) {
        case Op::lbz: load(s, pc, in, UpdateWidth::u8, false, false); return;
        case Op::lha: load(s, pc, in, UpdateWidth::s16, false, false); return;
        case Op::lhz: load(s, pc, in, UpdateWidth::u16, false, false); return;
        case Op::lwz: load(s, pc, in, UpdateWidth::w32, false, false); return;
        case Op::lfs: load(s, pc, in, UpdateWidth::f32, true, false); return;
        case Op::lfd: load(s, pc, in, UpdateWidth::f64, true, false); return;
        case Op::lbzx: load(s, pc, in, UpdateWidth::u8, false, true); return;
        case Op::lhax: load(s, pc, in, UpdateWidth::s16, false, true); return;
        case Op::lhzx: load(s, pc, in, UpdateWidth::u16, false, true); return;
        case Op::lwzx: load(s, pc, in, UpdateWidth::w32, false, true); return;
        case Op::lfsx: load(s, pc, in, UpdateWidth::f32, true, true); return;
        case Op::lfdx: load(s, pc, in, UpdateWidth::f64, true, true); return;
        case Op::stb: store(s, pc, in, UpdateWidth::u8, false, false); return;
        case Op::sth: store(s, pc, in, UpdateWidth::u16, false, false); return;
        case Op::stw: store(s, pc, in, UpdateWidth::w32, false, false); return;
        case Op::stfs: store(s, pc, in, UpdateWidth::f32, true, false); return;
        case Op::stfd: store(s, pc, in, UpdateWidth::f64, true, false); return;
        case Op::stbx: store(s, pc, in, UpdateWidth::u8, false, true); return;
        case Op::sthx: store(s, pc, in, UpdateWidth::u16, false, true); return;
        case Op::stwx: store(s, pc, in, UpdateWidth::w32, false, true); return;
        case Op::stfsx: store(s, pc, in, UpdateWidth::f32, true, true); return;
        case Op::stfdx: store(s, pc, in, UpdateWidth::f64, true, true); return;

        // Paired singles: floats (the quantisation register 0's type, as the
        // game's compiler uses them), two at a time or one.
        case Op::psq_l:
            if (in.psq_i() != 0) break;
            load(s, pc, in, in.psq_w() ? UpdateWidth::f32 : UpdateWidth::pair, true, false, in.psq_d());
            return;
        case Op::psq_st:
            if (in.psq_i() != 0) break;
            store(s, pc, in, in.psq_w() ? UpdateWidth::f32 : UpdateWidth::pair, true, false, in.psq_d());
            return;
        case Op::ps_mr: set_f(s, in.rd(), Reg{s.f[in.rb()]}); return;
        case Op::ps_add: set_f(s, in.rd(), add_of(s.f[in.ra()], s.f[in.rb()])); return;
        case Op::ps_sub: set_f(s, in.rd(), add_of(s.f[in.ra()], s.f[in.rb()], false)); return;
        case Op::ps_mul: case Op::ps_muls0: case Op::ps_muls1: set_f(s, in.rd(), scale_of(s.f[in.ra()], s.f[in.rc_reg()])); return;
        case Op::ps_madd: case Op::ps_madds0: case Op::ps_madds1: case Op::ps_nmsub: {
            const Reg product = scale_of(s.f[in.ra()], s.f[in.rc_reg()]);
            set_f(s, in.rd(), add_of(s.f[in.rb()], product));
            return;
        }

        // Copies.
        case Op::fmr: case Op::frsp: set_f(s, in.rd(), Reg{s.f[in.rb()]}); return;
        case Op::or_:
            if (in.rd() == in.rb() && !in.rc()) {
                const std::optional<uint32_t> k = s.k[in.rd()];
                set_g(s, in.ra(), Reg{s.g[in.rd()]}, k);
                return;
            }
            break;
        case Op::extsh: case Op::extsb: set_g(s, in.ra(), Reg{s.g[in.rd()]}); return;
        case Op::rlwinm:
            if (((in.word >> 11) & 31) == 0) {  // no rotation: a mask (a 16-bit value kept as one)
                set_g(s, in.ra(), Reg{s.g[in.rd()]});
                return;
            }
            break;

        // Adding.
        case Op::addi: case Op::addis: case Op::addic: case Op::addic_rc: {
            const uint32_t imm = in.op == Op::addis ? static_cast<uint32_t>(in.simm()) << 16 : static_cast<uint32_t>(in.simm());
            const bool literal = (in.op == Op::addi || in.op == Op::addis) && in.ra() == 0;  // li, lis
            if (literal) {
                set_g(s, in.rd(), {}, imm);
                return;
            }
            Reg reg = s.g[in.ra()];
            std::optional<uint32_t> k = s.k[in.ra()];
            if (k) k = *k + imm;
            for (Taint& t : reg.t) {
                if (t.main()) {
                    t.stage = Stage::updated;
                    t.added = true;
                    t.by += static_cast<int32_t>(imm);
                } else if (t.on()) {
                    t.stage = Stage::derived;
                }
            }
            set_g(s, in.rd(), reg, k);
            return;
        }
        case Op::add: set_g(s, in.rd(), add_of(s.g[in.ra()], s.g[in.rb()])); return;
        case Op::subf: set_g(s, in.rd(), add_of(s.g[in.rb()], s.g[in.ra()], false)); return;  // rB - rA
        case Op::fadd: case Op::fadds: set_f(s, in.rd(), add_of(s.f[in.ra()], s.f[in.rb()])); return;
        case Op::fsub: case Op::fsubs: set_f(s, in.rd(), add_of(s.f[in.ra()], s.f[in.rb()], false)); return;

        // Scaling.
        case Op::fmul: case Op::fmuls: set_f(s, in.rd(), scale_of(s.f[in.ra()], s.f[in.rc_reg()])); return;
        case Op::fdiv: case Op::fdivs: {
            const Reg& a = s.f[in.ra()];
            const Reg& b = s.f[in.rb()];
            set_f(s, in.rd(), a.main() && !b.on() ? scale_of(a, b) : derived_from(a, b));
            return;
        }
        case Op::mullw: set_g(s, in.rd(), scale_of(s.g[in.ra()], s.g[in.rb()])); return;
        case Op::mulli: case Op::srawi: {
            const unsigned src = in.op == Op::mulli ? in.ra() : in.rd(), dst = in.op == Op::mulli ? in.rd() : in.ra();
            set_g(s, dst, scale_of(s.g[src], {}));
            return;
        }
        // a x c + b, and b - a x c.
        case Op::fmadd: case Op::fmadds: case Op::fnmsub: case Op::fnmsubs: {
            const Reg product = scale_of(s.f[in.ra()], s.f[in.rc_reg()]);
            set_f(s, in.rd(), add_of(s.f[in.rb()], product));
            return;
        }
        default: break;
        }
        other(s, in);
    }

    void run() {
        for (const uint32_t pc : f.insns) {
            const Insn in = cfg.insn(pc);
            if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
                const uint32_t target = in.branch_target(pc);
                if (inside(target) && target <= pc) loops.emplace_back(target, pc);
            }
        }
        std::map<uint32_t, State> pending;  // what forward branches bring to their targets
        State s;
        s.live = true;
        uint32_t expected = f.start;
        for (const uint32_t pc : f.insns) {
            if (pc != expected) s = {};
            expected = pc + 4;
            if (auto it = pending.find(pc); it != pending.end()) {
                join_into(s, it->second);
                pending.erase(it);
            }
            // Reached only by a branch back (a loop's body), or through a pointer: nothing known.
            if (!s.live) {
                s = {};
                s.live = true;
            }
            const Insn in = cfg.insn(pc);
            const auto bring = [&](uint32_t target) {
                if (inside(target) && target > pc) join_into(pending[target], s);
            };
            if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) bring(in.branch_target(pc));
            for (const JumpTable& t : f.jtabs)
                if (t.at == pc)
                    for (const uint32_t target : t.targets) bring(target);
            step(s, pc, in);
            if (Cfg::is_terminator(in)) s = {};
        }
    }
};

const char* width_name(UpdateWidth w) {
    switch (w) {
    case UpdateWidth::f32: return "float";
    case UpdateWidth::f64: return "double";
    case UpdateWidth::s16: return "s16";
    case UpdateWidth::u16: return "u16";
    case UpdateWidth::u8: return "u8";
    case UpdateWidth::w32: return "word";
    case UpdateWidth::pair: return "pair";
    }
    return "?";
}

// The function a method-table entry runs: through a `b` to another.
uint32_t through_thunk(const Cfg& cfg, uint32_t a) {
    for (int hops = 0; hops < 4 && cfg.in_text(a); ++hops) {
        const Insn in = cfg.insn(a);
        if (in.op != Op::b || in.lk()) break;
        a = in.branch_target(a);
    }
    return a;
}

}  // namespace

std::vector<Update> find_updates(const Cfg& cfg, const Function& f) {
    Scan scan{cfg, f, {}, {}};
    scan.run();
    return std::move(scan.found);
}

std::string describe(const Update& u) {
    std::string where;
    switch (u.place) {
    case UpdatePlace::field: where = std::format("r{}{}{:X}", u.base, u.offset < 0 ? "-" : "+", u.offset < 0 ? -u.offset : u.offset); break;
    case UpdatePlace::element: where = std::format("r{}[r{}]", u.base, u.index); break;
    case UpdatePlace::global: where = std::format("global {:08X}", u.address); break;
    }
    std::string how;
    if (u.constant) how = std::format("{:+}", u.by);
    else if (u.eased) how = u.scaled ? "eased, scaled" : "eased";
    else if (u.added && u.scaled) how = "scaled and added to";
    else if (u.scaled) how = "scaled";
    else how = "added to";
    return std::format("{:08X} to {:08X}  {:6} {:16} {}{}", u.load_at, u.store_at, width_name(u.width), where, how, u.in_loop ? " (in a loop)" : "");
}

std::vector<ProcessProfile> find_processes(const Cfg& cfg) {
    const Image& image = cfg.image();
    const auto method_table = [&](uint32_t t) {
        if (!image.mapped(t, 20) || image.text_section_at(t)) return false;
        unsigned functions = 0;
        for (uint32_t i = 0; i < 5; ++i) {
            const uint32_t m = image.u32(t + 4 * i);
            if (m == 0) continue;
            if (!cfg.in_text(m)) return false;
            ++functions;
        }
        return functions > 0;
    };
    // A profile, by its shape: at +8 a kind in the high half and nothing in
    // the low, at +0xC a method table, at +0x10 a size, at +0x1C a method table.
    std::vector<ProcessProfile> candidates;
    std::map<uint32_t, unsigned> leaf_tables;
    for (const uint32_t site : image.pointer_sites) {
        const uint32_t at = site - 0xC;
        if (site < 0xC || !image.mapped(at, 0x28) || image.text_section_at(at)) continue;
        const uint32_t kind = image.u32(at + 8), size = image.u32(at + 0x10);
        if ((kind & 0xFFFF) != 0 || size == 0 || size >= 0x100000) continue;
        const uint32_t leaf = image.u32(site), cls = image.u32(at + 0x1C);
        if (!method_table(leaf) || !method_table(cls)) continue;
        ProcessProfile p;
        p.at = at, p.kind = kind >> 16, p.size = size, p.leaf_methods = leaf, p.class_methods = cls;
        const uint32_t own = image.u32(at + 0x24);
        if (method_table(own)) {
            p.own_methods = own;
            for (uint32_t i = 0; i < 5; ++i)
                if (const uint32_t m = image.u32(own + 4 * i)) p.methods[i] = through_thunk(cfg, m);
        }
        candidates.push_back(p);
        ++leaf_tables[leaf];
    }
    // Every process shares the leaf's table: the one most profiles name.
    uint32_t leaf = 0;
    unsigned most = 0;
    for (const auto& [t, n] : leaf_tables)
        if (n > most) leaf = t, most = n;
    std::vector<ProcessProfile> out;
    for (const ProcessProfile& p : candidates)
        if (p.leaf_methods == leaf) out.push_back(p);
    std::sort(out.begin(), out.end(), [](const ProcessProfile& a, const ProcessProfile& b) { return a.kind < b.kind; });
    return out;
}

Owners owners(const Cfg& cfg, const std::vector<ProcessProfile>& processes) {
    const auto& fs = cfg.functions();
    std::map<uint32_t, std::set<unsigned>> reached;
    for (const ProcessProfile& p : processes) {
        std::vector<uint32_t> work;
        std::set<uint32_t> seen;
        // Its own table's functions as they stand (a thunk is a function too), and where they go.
        if (p.own_methods)
            for (uint32_t i = 0; i < 5; ++i)
                if (const uint32_t m = cfg.image().u32(p.own_methods + 4 * i)) work.push_back(m);
        for (const uint32_t m : p.methods)
            if (m) work.push_back(m);
        while (!work.empty()) {
            const uint32_t a = work.back();
            work.pop_back();
            const auto it = fs.find(a);
            if (it == fs.end() || !seen.insert(a).second) continue;
            reached[a].insert(p.kind);
            for (const uint32_t c : it->second.calls) work.push_back(c);
            for (const uint32_t c : it->second.tails) work.push_back(c);
            if (it->second.falls_into) work.push_back(it->second.falls_into);
        }
    }
    Owners o;
    for (const auto& [a, kinds] : reached) o.reached[a] = std::vector<unsigned>(kinds.begin(), kinds.end());
    // Between two functions one kind owns alone, with nothing of another's
    // between: that kind's too.
    int last = -1;
    std::vector<uint32_t> since;
    for (const auto& [a, fn] : fs) {
        const auto it = o.reached.find(a);
        if (it == o.reached.end()) {
            since.push_back(a);
            continue;
        }
        const int kind = it->second.size() == 1 ? static_cast<int>(it->second[0]) : -1;
        if (kind >= 0 && kind == last)
            for (const uint32_t between : since) o.near[between] = kind;
        since.clear();
        last = kind;
    }
    return o;
}

std::map<uint32_t, uint32_t> stepped_stores(const Cfg& cfg) {
    const std::vector<ProcessProfile> processes = find_processes(cfg);
    std::map<uint32_t, uint32_t> out;
    if (processes.empty()) return out;
    const Owners own = owners(cfg, processes);
    for (const auto& [a, f] : cfg.functions()) {
        uint32_t kind = 0;
        if (const auto r = own.reached.find(a); r != own.reached.end()) {
            if (r->second.size() > 8) continue;
            kind = r->second.size() == 1 ? r->second[0] : kSharedKind;
        } else if (const auto n = own.near.find(a); n != own.near.end()) {
            kind = static_cast<uint32_t>(n->second);
        } else {
            continue;
        }
        for (const Update& u : find_updates(cfg, f)) {
            const bool by_one = u.constant && (u.by == 1 || u.by == -1);
            uint32_t what = 0;  // rt::kStepped*
            switch (u.width) {
            case UpdateWidth::f32: case UpdateWidth::pair: what = 0; break;
            case UpdateWidth::s16: case UpdateWidth::u16: what = by_one ? 2 : 1; break;
            case UpdateWidth::u8:
                if (!by_one) continue;
                what = 3;
                break;
            case UpdateWidth::w32:
                if (!by_one) continue;
                what = 4;
                break;
            default: continue;
            }
            const uint32_t code = kind << 4 | what;
            // A store two updates end at (one a count, one not): the wider reading.
            const auto [it, fresh] = out.emplace(u.store_at, code);
            if (!fresh && (it->second & 15) != what) it->second = kind << 4 | std::min(it->second & 15, what);
        }
    }
    return out;
}

namespace {

// A vector helper (stepped_calls): the register its three floats are stored
// through and those its floats are loaded through, or nothing.
struct Helper {
    unsigned out = 0, in_a = 0, in_b = 0;
};
std::optional<Helper> vector_helper(const Cfg& cfg, const Function& f) {
    if (f.insns.size() < 3 || f.insns.size() > 14 || !f.calls.empty() || !f.tails.empty() || !f.icalls.empty() || !f.itails.empty() ||
        !f.jtabs.empty() || f.falls_into)
        return std::nullopt;
    Helper h;
    unsigned stored = 0;
    bool arithmetic = false;
    std::set<unsigned> ins;
    for (size_t k = 0; k < f.insns.size(); ++k) {
        const Insn in = cfg.insn(f.insns[k]);
        const bool last = k + 1 == f.insns.size();
        switch (in.op) {
        case Op::psq_l: case Op::lfs:
            if (in.ra() < 3 || in.ra() > 5 || (in.op == Op::psq_l && in.psq_i() != 0)) return std::nullopt;
            ins.insert(in.ra());
            break;
        case Op::psq_st: case Op::stfs:
            if (in.ra() < 3 || in.ra() > 5 || (in.op == Op::psq_st && in.psq_i() != 0)) return std::nullopt;
            if (h.out && h.out != in.ra()) return std::nullopt;
            h.out = in.ra();
            stored += in.op == Op::psq_st && !in.psq_w() ? 2 : 1;
            break;
        case Op::ps_add: case Op::ps_sub: case Op::fadds: case Op::fsubs: case Op::ps_mul: case Op::ps_muls0: case Op::ps_muls1: case Op::fmuls:
            arithmetic = true;
            break;
        case Op::bclr:
            if (!last || in.lk() || in.rd() != 20) return std::nullopt;
            break;
        default: return std::nullopt;
        }
    }
    ins.erase(h.out);  // one that works on its result's own floats is told by its other input
    if (!h.out || stored != 3 || !arithmetic || ins.empty() || ins.size() > 2) return std::nullopt;
    h.in_a = *ins.begin();
    h.in_b = ins.size() == 2 ? *ins.rbegin() : 0;
    return h;
}

// The kind whose code a function is, for the stepped stores: one kind's, or
// at most eight kinds' (kSharedKind); nothing for the rest of the program.
std::optional<uint32_t> stepped_owner(const Owners& own, uint32_t a) {
    if (const auto r = own.reached.find(a); r != own.reached.end()) {
        if (r->second.size() > 8) return std::nullopt;
        return r->second.size() == 1 ? r->second[0] : kSharedKind;
    }
    if (const auto n = own.near.find(a); n != own.near.end()) return static_cast<uint32_t>(n->second);
    return std::nullopt;
}

}  // namespace

std::map<uint32_t, SteppedCall> stepped_calls(const Cfg& cfg) {
    const std::vector<ProcessProfile> processes = find_processes(cfg);
    std::map<uint32_t, SteppedCall> out;
    if (processes.empty()) return out;
    std::map<uint32_t, Helper> helpers;
    for (const auto& [a, f] : cfg.functions())
        if (const auto h = vector_helper(cfg, f)) helpers.emplace(a, *h);
    if (helpers.empty()) return out;
    const Owners own = owners(cfg, processes);
    for (const auto& [a, f] : cfg.functions()) {
        if (helpers.contains(a)) continue;
        const std::optional<uint32_t> kind = stepped_owner(own, a);
        if (!kind) continue;
        for (const uint32_t pc : f.insns) {
            const Insn in = cfg.insn(pc);
            if (in.op != Op::b || !in.lk()) continue;
            const auto h = helpers.find(in.branch_target(pc));
            if (h == helpers.end()) continue;
            SteppedCall call;
            call.code = *kind << 4;  // floats
            call.out = static_cast<uint8_t>(h->second.out), call.in_a = static_cast<uint8_t>(h->second.in_a), call.in_b = static_cast<uint8_t>(h->second.in_b);
            out.emplace(pc, call);
        }
    }
    return out;
}

std::string updates_report(const Cfg& cfg) {
    const std::vector<ProcessProfile> processes = find_processes(cfg);
    const Owners own = owners(cfg, processes);
    std::map<unsigned, const ProcessProfile*> by_kind;
    for (const ProcessProfile& p : processes) by_kind[p.kind] = &p;

    struct Group {
        std::vector<Update> updates;
    };
    std::map<unsigned, Group> owned;                 // by kind
    std::map<uint32_t, std::vector<Update>> shared;  // by function, several kinds reaching it
    std::map<uint32_t, std::vector<Update>> rest;
    uint64_t total = 0;
    for (const auto& [a, f] : cfg.functions()) {
        std::vector<Update> found = find_updates(cfg, f);
        if (found.empty()) continue;
        total += found.size();
        const auto r = own.reached.find(a);
        const auto n = own.near.find(a);
        if (r != own.reached.end() && r->second.size() == 1) {
            auto& into = owned[r->second[0]].updates;
            into.insert(into.end(), found.begin(), found.end());
        } else if (r != own.reached.end()) {
            shared[a] = std::move(found);
        } else if (n != own.near.end()) {
            auto& into = owned[static_cast<unsigned>(n->second)].updates;
            into.insert(into.end(), found.begin(), found.end());
        } else {
            rest[a] = std::move(found);
        }
    }

    std::string out = std::format("{} updates in place (a value loaded, added to or scaled, stored back) in {} functions; {} process kinds\n",
                                  total, cfg.functions().size(), processes.size());
    const auto count = [](const std::vector<Update>& us) {
        unsigned timers = 0, steps = 0, eases = 0, scales = 0;
        for (const Update& u : us) {
            if (u.constant && (u.by == 1 || u.by == -1)) ++timers;
            else if (u.eased) ++eases;
            else if (u.scaled && !u.added) ++scales;
            else ++steps;
        }
        return std::format("{} steps, {} counts by one, {} eases, {} scalings", steps, timers, eases, scales);
    };
    const auto list = [&](const std::vector<Update>& us) {
        uint32_t function = 0;
        for (const Update& u : us) {
            if (u.function != function) out += std::format("  fn_{:08X}\n", function = u.function);
            out += "    " + describe(u) + "\n";
        }
    };

    out += "\n== By process kind (code only that kind's methods reach, or lying between such code)\n";
    for (const auto& [kind, g] : owned) {
        const ProcessProfile* p = by_kind.contains(kind) ? by_kind.at(kind) : nullptr;
        out += std::format("\nkind {} (object size {:X}, execute fn_{:08X}, draw fn_{:08X}): {}\n", kind, p ? p->size : 0, p ? p->methods[2] : 0,
                           p ? p->methods[4] : 0, count(g.updates));
        list(g.updates);
    }
    out += "\n== In code several kinds reach (most kinds first)\n";
    std::vector<std::pair<size_t, uint32_t>> order;
    for (const auto& [a, us] : shared) order.emplace_back(own.reached.at(a).size(), a);
    std::sort(order.begin(), order.end(), [](const auto& x, const auto& y) { return x.first != y.first ? x.first > y.first : x.second < y.second; });
    for (const auto& [kinds, a] : order) {
        std::string names;
        if (kinds <= 8)
            for (const unsigned k : own.reached.at(a)) names += std::format(" {}", k);
        out += std::format("\n{} kinds{}{}: {}\n", kinds, names.empty() ? "" : ":", names, count(shared.at(a)));
        list(shared.at(a));
    }
    out += "\n== In code no process's methods reach by direct calls\n";
    for (const auto& [a, us] : rest) list(us);
    return out;
}

}  // namespace qilin
