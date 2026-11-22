#include "latte_spirv.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <map>
#include <optional>

#include "shader_abi.hpp"
#include "spirv.hpp"

namespace qilin::latte {

namespace {

using namespace spirv;

namespace abi = shader_abi;

Id legacy_mul(Module& m, Id f, Id a, Id b);

struct Failure {
    std::string what;
};

class Translator {
public:
    Translator(const Program& p, const ShaderInfo& info) : p_(p), info_(info) {}
    std::vector<uint32_t> run();

private:
    const Program& p_;
    const ShaderInfo& info_;
    Module m_;
    Id u_ = 0, i_ = 0, f_ = 0, b_ = 0, uv4_ = 0, fv4_ = 0, fv2_ = 0, fv3_ = 0, iv2_ = 0, iv3_ = 0, uv2_ = 0;
    Id push_ = 0, rec_ = 0;              // the push constants, and this stage's record's address (main's)
    Id vertex_index_ = 0, instance_index_ = 0, fetch_fn_ = 0;
    Id regs_ = 0, ar_ = 0, pred_ = 0, active_ = 0, stack_ = 0, sp_ = 0;
    std::vector<Id> interface_;
    std::map<std::pair<uint32_t, bool>, Id> textures_;  // by (resource, depth)
    std::map<uint32_t, Id> inputs_, outputs_;  // by location
    Id position_ = 0, frag_depth_ = 0;
    bool kills_ = false;

    static Failure fail(std::string w) { return Failure{std::move(w)}; }
    Id cu(uint32_t v) { return m_.c_uint(v); }
    Id cf(float v) { return m_.c_float_bits(std::bit_cast<uint32_t>(v)); }
    Id as_f(Id u) { return m_.op(OpBitcast, f_, {u}); }
    Id as_u(Id x) { return m_.op(OpBitcast, u_, {x}); }
    Id as_i(Id u) { return m_.op(OpBitcast, i_, {u}); }
    Id load(Id type, Id ptr) { return m_.op(OpLoad, type, {ptr}); }

    // Registers: one variable each (GPR and channel) in a program that never
    // indexes them; otherwise the whole file as an array.
    bool indexed_regs_ = false;
    std::map<uint32_t, Id> reg_vars_;
    // What the program reads: the constant file, and which uniform banks.
    bool uses_const_file_ = false;
    uint32_t banks_used_ = 0;
    Id rec_ptr_ = 0, const_ptr_ = 0;
    std::array<Id, 16> bank_ptr_{}, bank_last_{};
    Id psb_words_ = 0, psb_vec4s_ = 0;  // pointer types: to a run of uints, of uvec4s
    void scan();

    Id reg_ptr(uint32_t gpr, uint32_t chan, bool rel) {
        if (!indexed_regs_) {
            if (rel) throw fail("an indexed register in a program scanned as not indexing them");
            const uint32_t key = gpr * 4 + chan;
            if (auto it = reg_vars_.find(key); it != reg_vars_.end()) return it->second;
            // Zero until written: a program may read a register it never
            // wrote, and an uninitialised variable is undefined (NVIDIA's
            // driver gave such reads garbage: black patches, missing parts).
            const Id var = m_.local(m_.t_ptr(Function, u_), cu(0));
            reg_vars_[key] = var;
            return var;
        }
        Id index = cu(gpr);
        if (rel) index = m_.op(OpIAdd, u_, {index, as_u(load(i_, ar_))});
        return m_.op(OpAccessChain, m_.t_ptr(Function, u_), {regs_, index, cu(chan)});
    }
    Id read_reg(uint32_t gpr, uint32_t chan, bool rel = false) { return load(u_, reg_ptr(gpr, chan, rel)); }
    void write_reg(uint32_t gpr, uint32_t chan, bool rel, Id v) { m_.op_void(OpStore, {reg_ptr(gpr, chan, rel), v}); }

    // GPU memory by address (shader_abi.hpp): a uvec2, low word first.
    Id addr_add(Id base, Id bytes) {
        const Id lo = m_.op(OpCompositeExtract, u_, {base, 0}), hi = m_.op(OpCompositeExtract, u_, {base, 1});
        const Id nlo = m_.op(OpIAdd, u_, {lo, bytes});
        const Id carry = m_.op(OpSelect, u_, {m_.op(OpULessThan, b_, {nlo, lo}), cu(1), cu(0)});
        return m_.op(OpCompositeConstruct, uv2_, {nlo, m_.op(OpIAdd, u_, {hi, carry})});
    }
    Id load_at(Id addr) {
        const Id ptr = m_.op(OpBitcast, m_.t_ptr(PhysicalStorageBuffer, u_), {addr});
        return m_.op(OpLoad, u_, {ptr, MemAligned, 4});
    }
    // Typed pointers to GPU memory: a run of uints (a record), or of uvec4s
    // (constants), from an address.
    void pointer_types() {
        auto run_of = [&](Id element, uint32_t stride) {
            const Id arr = m_.t_runtime_array(element);
            m_.decorate(arr, ArrayStride, {stride});
            const Id st = m_.t_struct({arr});
            m_.decorate(st, Block);
            m_.member_decorate(st, 0, Offset, {0});
            return m_.t_ptr(PhysicalStorageBuffer, st);
        };
        psb_words_ = run_of(u_, 4);
        psb_vec4s_ = run_of(uv4_, 16);
    }
    Id words_at(Id addr) { return m_.op(OpBitcast, psb_words_, {addr}); }
    Id vec4s_at(Id addr) { return m_.op(OpBitcast, psb_vec4s_, {addr}); }
    Id word(Id words, Id index) {
        return m_.op(OpLoad, u_, {m_.op(OpAccessChain, m_.t_ptr(PhysicalStorageBuffer, u_), {words, cu(0), index}), MemAligned, 4});
    }
    Id rec_word_at(Id rec, Id w) { return word(words_at(rec), w); }
    Id rec_word(Id rec, uint32_t w) { return word(rec == rec_ ? rec_ptr_ : words_at(rec), cu(w)); }
    Id rec_addr(Id rec, uint32_t w) {
        return m_.op(OpCompositeConstruct, uv2_, {rec_word(rec, w), rec_word(rec, w + 1)});
    }
    Id vec4_chan(Id vec4s, Id index, uint32_t chan) {
        return m_.op(OpLoad, u_, {m_.op(OpAccessChain, m_.t_ptr(PhysicalStorageBuffer, u_), {vec4s, cu(0), index, cu(chan)}), MemAligned, 4});
    }
    // This stage's record's address, from the push constants.
    Id record() {
        if (!push_) {
            const Id st = m_.t_struct({uv2_, uv2_});
            m_.decorate(st, Block);
            m_.member_decorate(st, 0, Offset, {0});
            m_.member_decorate(st, 1, Offset, {8});
            push_ = m_.global(m_.t_ptr(PushConstant, st), PushConstant);
            interface_.push_back(push_);
        }
        const Id ptr = m_.op(OpAccessChain, m_.t_ptr(PushConstant, uv2_), {push_, cu(info_.stage == Stage::Pixel ? 1 : 0)});
        return load(uv2_, ptr);
    }
    // A constant: from the constant file (GX2Set*UniformReg's; 256 vec4s),
    // or a uniform block's bank, clamped to its size.
    Id const_read(Id index, uint32_t chan) {
        if (!const_ptr_) throw fail("a constant file read the scan didn't find");
        return vec4_chan(const_ptr_, m_.op(OpBitwiseAnd, u_, {index, cu(255)}), chan);
    }
    Id bank_read(uint32_t bank, Id index, uint32_t chan) {
        if (bank >= 16 || !bank_ptr_[bank]) throw fail(std::format("a read of uniform bank {} the scan didn't find", bank));
        return vec4_chan(bank_ptr_[bank], m_.ext(u_, GlslUMin, {index, bank_last_[bank]}), chan);
    }
    // At the start of main: the pointers to what the program reads.
    void constant_pointers() {
        rec_ptr_ = words_at(rec_);
        if (uses_const_file_) const_ptr_ = vec4s_at(rec_addr(rec_, abi::kConstFile));
        for (uint32_t b = 0; b < 16; ++b) {
            if (!(banks_used_ & (1u << b))) continue;
            bank_ptr_[b] = vec4s_at(rec_addr(rec_, abi::kBanks + 2 * b));
            bank_last_[b] = m_.op(OpISub, u_, {rec_word(rec_, abi::kBankSizes + b), cu(1)});
        }
    }
    void make_fetch();
    // The CF program, from instruction `begin` to before `end` (a loop's body is a range of its own).
    std::map<size_t, const Clause*> clause_of_;
    std::vector<Id> loops_;  // the enclosing loops' "broken out" flags, innermost last
    void cf_range(size_t begin, size_t end);
    void loop(size_t start, size_t end);
    // The legacy multiply as functions (float, and on registers' bits), made
    // before main: one call at each use instead of six instructions.
    Id lmul_f_ = 0, lmul_u_ = 0;
    void make_helpers() {
        lmul_f_ = m_.id();
        {
            const std::vector<Id> p = m_.begin_function(lmul_f_, f_, m_.t_func(f_, {f_, f_}), {f_, f_});
            m_.op_void(OpReturnValue, {legacy_mul(m_, f_, p[0], p[1])});
            m_.end_function();
        }
        lmul_u_ = m_.id();
        {
            const std::vector<Id> p = m_.begin_function(lmul_u_, u_, m_.t_func(u_, {u_, u_}), {u_, u_});
            m_.op_void(OpReturnValue, {as_u(m_.op(OpFunctionCall, f_, {lmul_f_, as_f(p[0]), as_f(p[1])}))});
            m_.end_function();
        }
    }
    Id lmul(Id a, Id b) { return m_.op(OpFunctionCall, f_, {lmul_f_, a, b}); }

    Id texture(uint32_t resource, bool depth) {
        const auto key = std::pair{resource, depth};
        if (auto it = textures_.find(key); it != textures_.end()) return it->second;
        const Id img = m_.t_image(f_, Dim2D, depth, true);
        const Id var = m_.global(m_.t_ptr(UniformConstant, m_.t_sampled_image(img)), UniformConstant);
        m_.decorate(var, DescriptorSet, {info_.stage == Stage::Pixel ? 1u : 0u});
        m_.decorate(var, Binding, {(depth ? abi::kBindingDepthTexture : abi::kBindingTexture) + resource});
        interface_.push_back(var);
        textures_[key] = var;
        return var;
    }

    Id io(std::map<uint32_t, Id>& map, StorageClass sc, uint32_t location) {
        if (auto it = map.find(location); it != map.end()) return it->second;
        const Id var = m_.global(m_.t_ptr(sc, fv4_), sc);
        m_.decorate(var, Location, {location});
        interface_.push_back(var);
        map[location] = var;
        return var;
    }
    Id builtin(StorageClass sc, Id type, BuiltInKind kind) {
        const Id var = m_.global(m_.t_ptr(sc, type), sc);
        m_.decorate(var, BuiltIn, {kind});
        interface_.push_back(var);
        return var;
    }

    // if (cond) { body() }
    template <class F>
    void if_then(Id cond, F body) {
        const Id then = m_.id(), merge = m_.id();
        m_.op_void(OpSelectionMerge, {merge, 0});
        m_.op_void(OpBranchConditional, {cond, then, merge});
        m_.op_void(OpLabel, {then});
        body();
        m_.op_void(OpBranch, {merge});
        m_.op_void(OpLabel, {merge});
    }

    // The active-mask stack.
    void push() {
        const Id sp = load(u_, sp_);
        m_.op_void(OpStore, {m_.op(OpAccessChain, m_.t_ptr(Function, b_), {stack_, sp}), load(b_, active_)});
        m_.op_void(OpStore, {sp_, m_.op(OpIAdd, u_, {sp, cu(1)})});
    }
    void pop(uint32_t n) {
        if (!n) return;
        const Id sp = m_.op(OpISub, u_, {load(u_, sp_), cu(n)});
        m_.op_void(OpStore, {sp_, sp});
        m_.op_void(OpStore, {active_, load(b_, m_.op(OpAccessChain, m_.t_ptr(Function, b_), {stack_, sp}))});
    }
    void else_() {
        const Id sp = m_.op(OpISub, u_, {load(u_, sp_), cu(1)});
        const Id parent = load(b_, m_.op(OpAccessChain, m_.t_ptr(Function, b_), {stack_, sp}));
        m_.op_void(OpStore, {active_, m_.op(OpLogicalAnd, b_, {parent, m_.op(OpLogicalNot, b_, {load(b_, active_)})})});
    }

    Id src(const AluSrc& s, const AluGroup& g, const std::array<Id, 4>& pv, Id ps, const Cf& cf);
    void alu_clause(const Cf& cf, const Clause& c);
    Id alu_result(const Alu& a, const std::vector<Id>& srcs, const AluGroup& g, const std::vector<std::vector<Id>>& all,
                  size_t index, Id& pred_cond, bool& has_pred, Id& kill_cond);
    void tex_clause(const Clause& c);
    void vtx_clause(const Clause& c);
    void export_(const Cf& cf);
    // Latte's fixed-function alpha test, on the first colour's alpha.
    void alpha_test(Id alpha) {
        const Id flags = rec_word(rec_, abi::kFlags);
        const Id on = m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {flags, cu(abi::kFlagAlphaTest)}), cu(0)});
        const Id func = m_.op(OpBitwiseAnd, u_, {flags, cu(7)});
        const Id ref = as_f(rec_word(rec_, abi::kAlphaRef));
        // NEVER, LESS, EQUAL, LEQUAL, GREATER, NOTEQUAL, GEQUAL, ALWAYS
        const Id tests[8] = {m_.c_bool(false), m_.op(OpFOrdLessThan, b_, {alpha, ref}), m_.op(OpFOrdEqual, b_, {alpha, ref}),
                             m_.op(OpLogicalNot, b_, {m_.op(OpFOrdGreaterThan, b_, {alpha, ref})}),
                             m_.op(OpFOrdGreaterThan, b_, {alpha, ref}), m_.op(OpFUnordNotEqual, b_, {alpha, ref}),
                             m_.op(OpFOrdGreaterThanEqual, b_, {alpha, ref}), m_.c_bool(true)};
        Id pass = tests[7];
        for (uint32_t i = 0; i < 7; ++i) pass = m_.op(OpSelect, b_, {m_.op(OpIEqual, b_, {func, cu(i)}), tests[i], pass});
        const Id kill = m_.op(OpLogicalAnd, b_, {on, m_.op(OpLogicalNot, b_, {pass})});
        const Id then = m_.id(), merge = m_.id();
        m_.op_void(OpSelectionMerge, {merge, 0});
        m_.op_void(OpBranchConditional, {kill, then, merge});
        m_.op_void(OpLabel, {then});
        m_.op_void(OpTerminateInvocation, {});
        m_.op_void(OpLabel, {merge});
    }
    void call_fs();
};

Id Translator::src(const AluSrc& s, const AluGroup& g, const std::array<Id, 4>& pv, Id ps, const Cf& clause_cf) {
    Id v;
    if (s.sel < 128) {
        v = read_reg(s.sel, s.chan, s.rel);
    } else if (s.sel < 192) {
        const KCache& k = clause_cf.kcache[s.sel < 160 ? 0 : 1];
        const uint32_t i = (s.sel - (s.sel < 160 ? kSrcKcache0 : kSrcKcache1));
        if (k.mode == 0) throw fail("a kcache read with the bank unlocked");
        Id index = cu(k.addr * 16u + i);
        if (s.rel) index = m_.op(OpIAdd, u_, {index, as_u(load(i_, ar_))});
        v = bank_read(k.bank, index, s.chan);
    } else if (s.sel >= 256) {
        Id index = cu(s.sel - kSrcConstFile);
        if (s.rel) index = m_.op(OpIAdd, u_, {index, as_u(load(i_, ar_))});
        v = const_read(index, s.chan);
    } else {
        switch (s.sel) {
        case kSrc0: v = cu(0); break;
        case kSrc1: v = cu(0x3F800000); break;
        case kSrc1Int: v = cu(1); break;
        case kSrcM1Int: v = cu(0xFFFFFFFF); break;
        case kSrcHalf: v = cu(0x3F000000); break;
        case kSrcLiteral: v = cu(g.literals[s.chan]); break;
        case kSrcPv: v = pv[s.chan]; break;
        case kSrcPs: v = ps; break;
        default: throw fail(std::format("ALU source {}", s.sel));
        }
    }
    if (s.abs) v = m_.op(OpBitwiseAnd, u_, {v, cu(0x7FFFFFFF)});
    if (s.neg) v = m_.op(OpBitwiseXor, u_, {v, cu(0x80000000)});
    return v;
}

// The non-IEEE ("legacy") multiply: zero times anything, even infinity or
// NaN, is zero, as Latte's MUL and MULADD give (the _IEEE forms don't).
Id legacy_mul(Module& m, Id f, Id a, Id b) {
    const Id bt = m.t_bool();
    const Id zero = m.c_float_bits(0);
    const Id az = m.op(OpFOrdEqual, bt, {a, zero}), bz = m.op(OpFOrdEqual, bt, {b, zero});
    const Id either = m.op(OpLogicalOr, bt, {az, bz});
    return m.op(OpSelect, f, {either, zero, m.op(OpFMul, f, {a, b})});
}

Id Translator::alu_result(const Alu& a, const std::vector<Id>& s, const AluGroup& g, const std::vector<std::vector<Id>>& all,
                          size_t index, Id& pred_cond, bool& has_pred, Id& kill_cond) {
    const std::string_view name = alu_name(a);
    auto F = [&](size_t k) { return as_f(s[k]); };
    auto I = [&](size_t k) { return as_i(s[k]); };
    auto fres = [&](Id x) { return as_u(x); };
    auto b2f = [&](Id c) { return m_.op(OpSelect, u_, {c, cu(0x3F800000), cu(0)}); };
    auto b2i = [&](Id c) { return m_.op(OpSelect, u_, {c, cu(0xFFFFFFFF), cu(0)}); };
    auto glsl = [&](GlslOp op, std::initializer_list<Id> xs) { return m_.ext(f_, op, xs); };
    auto set_pred = [&](Id c) {
        pred_cond = c;
        has_pred = true;
        return b2f(c);
    };
    if (a.op3) {
        if (name == "MULADD" || name == "MULADD_M2" || name == "MULADD_M4" || name == "MULADD_D2") {
            Id r = m_.op(OpFAdd, f_, {lmul(F(0), F(1)), F(2)});
            if (name == "MULADD_M2") r = m_.op(OpFMul, f_, {r, cf(2)});
            if (name == "MULADD_M4") r = m_.op(OpFMul, f_, {r, cf(4)});
            if (name == "MULADD_D2") r = m_.op(OpFMul, f_, {r, cf(0.5f)});
            return fres(r);
        }
        if (name == "MULADD_IEEE") return fres(m_.op(OpFAdd, f_, {m_.op(OpFMul, f_, {F(0), F(1)}), F(2)}));
        if (name == "CNDE" || name == "CNDGT" || name == "CNDGE") {
            const Op cmp = name == "CNDE" ? OpFOrdEqual : name == "CNDGT" ? OpFOrdGreaterThan : OpFOrdGreaterThanEqual;
            return m_.op(OpSelect, u_, {m_.op(cmp, b_, {F(0), cf(0)}), s[1], s[2]});
        }
        if (name == "CNDE_INT" || name == "CNDGT_INT" || name == "CNDGE_INT") {
            const Op cmp = name == "CNDE_INT" ? OpIEqual : name == "CNDGT_INT" ? OpSGreaterThan : OpSGreaterThanEqual;
            return m_.op(OpSelect, u_, {m_.op(cmp, b_, {I(0), m_.c_int(0)}), s[1], s[2]});
        }
        throw fail(std::format("ALU {}", name));
    }
    if (name == "ADD") return fres(m_.op(OpFAdd, f_, {F(0), F(1)}));
    if (name == "MUL") return m_.op(OpFunctionCall, u_, {lmul_u_, s[0], s[1]});
    if (name == "MUL_IEEE") return fres(m_.op(OpFMul, f_, {F(0), F(1)}));
    if (name == "MAX" || name == "MAX_DX10") return fres(glsl(GlslNMax, {F(0), F(1)}));
    if (name == "MIN" || name == "MIN_DX10") return fres(glsl(GlslNMin, {F(0), F(1)}));
    if (name == "SETE") return b2f(m_.op(OpFOrdEqual, b_, {F(0), F(1)}));
    if (name == "SETGT") return b2f(m_.op(OpFOrdGreaterThan, b_, {F(0), F(1)}));
    if (name == "SETGE") return b2f(m_.op(OpFOrdGreaterThanEqual, b_, {F(0), F(1)}));
    if (name == "SETNE") return b2f(m_.op(OpFUnordNotEqual, b_, {F(0), F(1)}));
    if (name == "SETE_DX10") return b2i(m_.op(OpFOrdEqual, b_, {F(0), F(1)}));
    if (name == "SETGT_DX10") return b2i(m_.op(OpFOrdGreaterThan, b_, {F(0), F(1)}));
    if (name == "SETGE_DX10") return b2i(m_.op(OpFOrdGreaterThanEqual, b_, {F(0), F(1)}));
    if (name == "SETNE_DX10") return b2i(m_.op(OpFUnordNotEqual, b_, {F(0), F(1)}));
    if (name == "SETE_INT") return b2i(m_.op(OpIEqual, b_, {s[0], s[1]}));
    if (name == "SETNE_INT") return b2i(m_.op(OpINotEqual, b_, {s[0], s[1]}));
    if (name == "SETGT_INT") return b2i(m_.op(OpSGreaterThan, b_, {I(0), I(1)}));
    if (name == "SETGE_INT") return b2i(m_.op(OpSGreaterThanEqual, b_, {I(0), I(1)}));
    if (name == "SETGT_UINT") return b2i(m_.op(OpUGreaterThan, b_, {s[0], s[1]}));
    if (name == "SETGE_UINT") return b2i(m_.op(OpUGreaterThanEqual, b_, {s[0], s[1]}));
    if (name == "FRACT") return fres(glsl(GlslFract, {F(0)}));
    if (name == "TRUNC") return fres(glsl(GlslTrunc, {F(0)}));
    if (name == "CEIL") return fres(glsl(GlslCeil, {F(0)}));
    if (name == "FLOOR") return fres(glsl(GlslFloor, {F(0)}));
    if (name == "RNDNE") return fres(glsl(GlslRoundEven, {F(0)}));
    if (name == "MOV") return s[0];
    if (name == "NOP") return cu(0);
    if (name == "MOVA_FLOOR" || name == "MOVA_INT") {
        const Id v = name == "MOVA_INT" ? as_i(s[0]) : m_.op(OpConvertFToS, i_, {glsl(GlslFloor, {F(0)})});
        m_.op_void(OpStore, {ar_, v});
        return s[0];
    }
    if (name.starts_with("PRED_SET")) {
        const bool is_int = name.ends_with("_INT");
        Id c;
        if (name.starts_with("PRED_SETE")) c = is_int ? m_.op(OpIEqual, b_, {s[0], s[1]}) : m_.op(OpFOrdEqual, b_, {F(0), F(1)});
        else if (name.starts_with("PRED_SETNE")) c = is_int ? m_.op(OpINotEqual, b_, {s[0], s[1]}) : m_.op(OpFUnordNotEqual, b_, {F(0), F(1)});
        else if (name.starts_with("PRED_SETGT")) c = is_int ? m_.op(OpSGreaterThan, b_, {I(0), I(1)}) : m_.op(OpFOrdGreaterThan, b_, {F(0), F(1)});
        else if (name.starts_with("PRED_SETGE")) c = is_int ? m_.op(OpSGreaterThanEqual, b_, {I(0), I(1)}) : m_.op(OpFOrdGreaterThanEqual, b_, {F(0), F(1)});
        else throw fail(std::format("ALU {}", name));
        return set_pred(c);
    }
    if (name == "KILLE_INT" || name == "KILLGT" || name == "KILLGE" || name == "KILLE" || name == "KILLNE") {
        if (info_.stage != Stage::Pixel) throw fail("a kill in a vertex shader");
        Id c;
        if (name == "KILLE_INT") c = m_.op(OpIEqual, b_, {s[0], s[1]});
        else if (name == "KILLE") c = m_.op(OpFOrdEqual, b_, {F(0), F(1)});
        else if (name == "KILLNE") c = m_.op(OpFUnordNotEqual, b_, {F(0), F(1)});
        else if (name == "KILLGT") c = m_.op(OpFOrdGreaterThan, b_, {F(0), F(1)});
        else c = m_.op(OpFOrdGreaterThanEqual, b_, {F(0), F(1)});
        kill_cond = kill_cond ? m_.op(OpLogicalOr, b_, {kill_cond, c}) : c;
        return b2f(c);
    }
    if (name == "AND_INT") return m_.op(OpBitwiseAnd, u_, {s[0], s[1]});
    if (name == "OR_INT") return m_.op(OpBitwiseOr, u_, {s[0], s[1]});
    if (name == "XOR_INT") return m_.op(OpBitwiseXor, u_, {s[0], s[1]});
    if (name == "NOT_INT") return m_.op(OpNot, u_, {s[0]});
    if (name == "ADD_INT") return m_.op(OpIAdd, u_, {s[0], s[1]});
    if (name == "SUB_INT") return m_.op(OpISub, u_, {s[0], s[1]});
    if (name == "LSHL_INT") return m_.op(OpShiftLeftLogical, u_, {s[0], m_.op(OpBitwiseAnd, u_, {s[1], cu(31)})});
    if (name == "LSHR_INT") return m_.op(OpShiftRightLogical, u_, {s[0], m_.op(OpBitwiseAnd, u_, {s[1], cu(31)})});
    if (name == "ASHR_INT") return m_.op(OpShiftRightArithmetic, u_, {s[0], m_.op(OpBitwiseAnd, u_, {s[1], cu(31)})});
    if (name == "MULLO_INT" || name == "MULLO_UINT") return m_.op(OpIMul, u_, {s[0], s[1]});
    if (name == "MAX_INT") return as_u(m_.ext(i_, GlslSMax, {I(0), I(1)}));
    if (name == "MIN_INT") return as_u(m_.ext(i_, GlslSMin, {I(0), I(1)}));
    if (name == "MAX_UINT") return m_.ext(u_, GlslUMax, {s[0], s[1]});
    if (name == "MIN_UINT") return m_.ext(u_, GlslUMin, {s[0], s[1]});
    if (name == "FLT_TO_INT") return as_u(m_.op(OpConvertFToS, i_, {glsl(GlslTrunc, {F(0)})}));
    if (name == "FLT_TO_UINT") return m_.op(OpConvertFToU, u_, {glsl(GlslTrunc, {F(0)})});
    if (name == "INT_TO_FLT") return fres(m_.op(OpConvertSToF, f_, {I(0)}));
    if (name == "UINT_TO_FLT") return fres(m_.op(OpConvertUToF, f_, {s[0]}));
    if (name == "EXP_IEEE") return fres(glsl(GlslExp2, {F(0)}));
    if (name == "LOG_IEEE" || name == "LOG_CLAMPED") {
        Id r = glsl(GlslLog2, {F(0)});
        if (name == "LOG_CLAMPED") r = glsl(GlslNMax, {r, cf(-3.40282347e38f)});  // log of 0 is -FLT_MAX, not -inf
        return fres(r);
    }
    if (name == "RECIP_IEEE" || name == "RECIP_CLAMPED" || name == "RECIP_FF")
        return fres(m_.op(OpFDiv, f_, {cf(1), F(0)}));
    if (name == "RECIPSQRT_IEEE" || name == "RECIPSQRT_CLAMPED" || name == "RECIPSQRT_FF")
        return fres(glsl(GlslInverseSqrt, {F(0)}));
    if (name == "SQRT_IEEE") return fres(glsl(GlslSqrt, {F(0)}));
    // SIN and COS take the angle in turns (the argument times 2*pi), as the R700 ISA gives.
    if (name == "SIN") return fres(glsl(GlslSin, {m_.op(OpFMul, f_, {F(0), cf(6.2831853f)})}));
    if (name == "COS") return fres(glsl(GlslCos, {m_.op(OpFMul, f_, {F(0), cf(6.2831853f)})}));
    if (name == "DOT4" || name == "DOT4_IEEE") {
        // The four vector slots' products, summed; each slot gets the sum.
        Id sum = 0;
        for (size_t k = 0; k < g.insts.size(); ++k) {
            if (std::string_view(alu_name(g.insts[k])) != name || g.insts[k].unit > 3) continue;
            const Id x = as_f(all[k][0]), y = as_f(all[k][1]);
            const Id prod = name == "DOT4" ? lmul(x, y) : m_.op(OpFMul, f_, {x, y});
            sum = sum ? m_.op(OpFAdd, f_, {sum, prod}) : prod;
        }
        (void)index;
        return fres(sum);
    }
    if (name == "CUBE") {
        // The four slots read (z, y), (z, x), (x, z), (y, z): the vector is
        // x = slot z's first source, y = slot w's, z = slot x's.
        const Alu* slots[4] = {};
        size_t at[4] = {};
        for (size_t k = 0; k < g.insts.size(); ++k)
            if (std::string_view(alu_name(g.insts[k])) == "CUBE" && g.insts[k].unit < 4) slots[g.insts[k].unit] = &g.insts[k], at[g.insts[k].unit] = k;
        for (const Alu* sl : slots)
            if (!sl) throw fail("a CUBE without all four slots");
        const Id x = as_f(all[at[2]][0]), y = as_f(all[at[3]][0]), z = as_f(all[at[0]][0]);
        const Id ax = glsl(GlslFAbs, {x}), ay = glsl(GlslFAbs, {y}), az = glsl(GlslFAbs, {z});
        const Id zmajor = m_.op(OpLogicalAnd, b_, {m_.op(OpFOrdGreaterThanEqual, b_, {az, ax}), m_.op(OpFOrdGreaterThanEqual, b_, {az, ay})});
        const Id ymajor = m_.op(OpFOrdGreaterThanEqual, b_, {ay, ax});
        const Id zneg = m_.op(OpFOrdLessThan, b_, {z, cf(0)}), yneg = m_.op(OpFOrdLessThan, b_, {y, cf(0)}), xneg = m_.op(OpFOrdLessThan, b_, {x, cf(0)});
        const Id nx = m_.op(OpFNegate, f_, {x}), ny = m_.op(OpFNegate, f_, {y}), nz = m_.op(OpFNegate, f_, {z});
        auto sel = [&](Id c, Id t, Id e) { return m_.op(OpSelect, f_, {c, t, e}); };
        const Id ma = sel(zmajor, z, sel(ymajor, y, x));
        const Id sc = sel(zmajor, sel(zneg, nx, x), sel(ymajor, x, sel(xneg, z, nz)));
        const Id tc = sel(zmajor, ny, sel(ymajor, sel(yneg, nz, z), ny));
        const Id face = sel(zmajor, sel(zneg, cf(5), cf(4)), sel(ymajor, sel(yneg, cf(3), cf(2)), sel(xneg, cf(1), cf(0))));
        const Id outs[4] = {tc, sc, m_.op(OpFMul, f_, {ma, cf(2)}), face};
        return fres(outs[a.unit]);
    }
    throw fail(std::format("ALU {}", name));
}

void Translator::alu_clause(const Cf& clause_cf, const Clause& c) {
    std::array<Id, 4> pv{cu(0), cu(0), cu(0), cu(0)};
    Id ps = cu(0);
    Id exec_cond = 0;
    for (const AluGroup& g : c.alu) {
        // Every source first, then every write: a group reads the registers as they were.
        std::vector<std::vector<Id>> srcs(g.insts.size());
        for (size_t k = 0; k < g.insts.size(); ++k)
            for (unsigned i = 0; i < (g.insts[k].op3 ? 3u : 2u); ++i) srcs[k].push_back(src(g.insts[k].src[i], g, pv, ps, clause_cf));
        std::array<Id, 4> next_pv = pv;
        Id next_ps = ps;
        struct Write {
            const Alu* a;
            Id value;
        };
        std::vector<Write> writes;
        Id kill_cond = 0;
        for (size_t k = 0; k < g.insts.size(); ++k) {
            const Alu& a = g.insts[k];
            Id pred_cond = 0;
            bool has_pred = false;
            Id r = alu_result(a, srcs[k], g, srcs, k, pred_cond, has_pred, kill_cond);
            if (a.omod) {
                const float scale = a.omod == 1 ? 2.0f : a.omod == 2 ? 4.0f : 0.5f;
                r = as_u(m_.op(OpFMul, f_, {as_f(r), cf(scale)}));
            }
            if (a.clamp) r = as_u(m_.ext(f_, GlslFClamp, {as_f(r), cf(0), cf(1)}));
            if (has_pred) {
                if (a.update_pred) m_.op_void(OpStore, {pred_, pred_cond});
                if (a.update_exec_mask) exec_cond = pred_cond;
            }
            if (a.unit < 4) next_pv[a.unit] = r;
            else next_ps = r;
            if (a.write_mask) writes.push_back({&a, r});
        }
        for (const Write& w : writes) {
            Id v = w.value;
            if (w.a->pred_sel >= 2) {  // 2: when the predicate is false, 3: when true
                const Id pred = load(b_, pred_);
                const Id old = read_reg(w.a->dst_gpr, w.a->dst_chan, w.a->dst_rel);
                v = w.a->pred_sel == 3 ? m_.op(OpSelect, u_, {pred, v, old}) : m_.op(OpSelect, u_, {pred, old, v});
            }
            write_reg(w.a->dst_gpr, w.a->dst_chan, w.a->dst_rel, v);
        }
        if (kill_cond) {
            kills_ = true;
            const Id then = m_.id(), merge = m_.id();
            m_.op_void(OpSelectionMerge, {merge, 0});
            m_.op_void(OpBranchConditional, {kill_cond, then, merge});
            m_.op_void(OpLabel, {then});
            m_.op_void(OpTerminateInvocation, {});
            m_.op_void(OpLabel, {merge});
        }
        pv = next_pv;
        ps = next_ps;
    }
    if (exec_cond) m_.op_void(OpStore, {active_, m_.op(OpLogicalAnd, b_, {load(b_, active_), exec_cond})});
}

void Translator::tex_clause(const Clause& c) {
    for (const Tex& t : c.tex) {
        const std::string_view name = tex_name(t.inst);
        auto coord = [&](uint32_t i) -> Id {
            const uint8_t sel = t.src_sel[i];
            if (sel == 4) return cf(0);
            if (sel == 5) return cf(1);
            if (sel > 5) throw fail("a texture coordinate select of 6 or 7");
            return as_f(read_reg(t.src_gpr, sel, t.src_rel));
        };
        Id result = 0;  // a vec4 of floats, or uvec4 for VTX_FETCH
        bool bits = false;
        if (name == "VTX_FETCH") {
            // A uniform read from a texture clause: the buffer is resource
            // (128 up are the uniform blocks); the index is the source's x.
            if (t.resource < 128 || t.resource > 143) throw fail(std::format("VTX_FETCH from buffer {}", t.resource));
            if (t.vtx_offset % 16) throw fail(std::format("VTX_FETCH at byte offset {}", t.vtx_offset));
            Id index = read_reg(t.src_gpr, t.src_sel[0] & 3, t.src_rel);
            if (t.vtx_offset) index = m_.op(OpIAdd, u_, {index, cu(t.vtx_offset / 16u)});
            const uint32_t bank = t.resource - 128u;
            result = m_.op(OpCompositeConstruct, uv4_,
                           {bank_read(bank, index, 0), bank_read(bank, index, 1), bank_read(bank, index, 2), bank_read(bank, index, 3)});
            bits = true;
        } else if (name == "SET_CUBEMAP_INDEX") {
            continue;  // the array slice of a cube array: not with 2D textures yet
        } else if (name == "GET_TEXTURE_RESINFO") {
            const Id type = m_.t_image(f_, Dim2D, false, true);
            const Id img = m_.op(OpImage, type, {load(m_.t_sampled_image(type), texture(t.resource, false))});
            const Id size = m_.op(OpImageQuerySizeLod, iv3_, {img, m_.c_int(0)});
            Id w = m_.op(OpCompositeExtract, i_, {size, 0}), h = m_.op(OpCompositeExtract, i_, {size, 1});
            if (t.resource < 32) {  // a render target's size in the game's pixels (its own divided by the scale)
                const Id scaled =
                    m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {rec_word(rec_, abi::kScaledUnits), cu(1u << t.resource)}), cu(0)});
                const Id scale = as_f(rec_word(rec_, abi::kScale));
                auto down = [&](Id v) {
                    const Id d = m_.ext(f_, GlslRound, {m_.op(OpFDiv, f_, {m_.op(OpConvertSToF, f_, {v}), scale})});
                    return m_.op(OpSelect, i_, {scaled, m_.op(OpConvertFToS, i_, {d}), v});
                };
                w = down(w), h = down(h);
            }
            const Id layers = m_.op(OpCompositeExtract, i_, {size, 2}), levels = m_.op(OpImageQueryLevels, i_, {img});
            result = m_.op(OpCompositeConstruct, uv4_, {as_u(w), as_u(h), as_u(layers), as_u(levels)});
            bits = true;
        } else {
            const bool depth = name.starts_with("SAMPLE_C");
            const Id sampled_type = m_.t_sampled_image(m_.t_image(f_, Dim2D, depth, true));
            const Id tex = load(sampled_type, texture(t.resource, depth));
            // (s, t, slice): a cube's s and t from Latte's [1, 2] to [0, 1] (the record says which units hold cubes).
            Id s0 = coord(0), t0 = coord(1);
            if (t.resource < 32) {
                const Id cube = m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {rec_word(rec_, abi::kCubes), cu(1u << t.resource)}), cu(0)});
                s0 = m_.op(OpSelect, f_, {cube, m_.op(OpFSub, f_, {s0, cf(1.0f)}), s0});
                t0 = m_.op(OpSelect, f_, {cube, m_.op(OpFSub, f_, {t0, cf(1.0f)}), t0});
            }
            // A volume's z (0 to 1 across its depth) as the nearest of its
            // slices, which are the array's layers; only where the record says
            // the unit holds one (a uniform branch: other draws skip it).
            Id z = coord(2);
            if (t.resource < 32 && name != "LD") {
                const Id zv = m_.local(m_.t_ptr(Function, f_));
                m_.op_void(OpStore, {zv, z});
                const Id volume =
                    m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {rec_word(rec_, abi::kVolumes), cu(1u << t.resource)}), cu(0)});
                if_then(volume, [&] {
                    const Id img = m_.op(OpImage, m_.t_image(f_, Dim2D, depth, true), {tex});
                    const Id layers = m_.op(OpCompositeExtract, i_, {m_.op(OpImageQuerySizeLod, iv3_, {img, m_.c_int(0)}), 2});
                    const Id n = m_.op(OpConvertSToF, f_, {layers});
                    const Id slice = m_.ext(f_, GlslFloor, {m_.op(OpFMul, f_, {z, n})});
                    m_.op_void(OpStore, {zv, m_.ext(f_, GlslFClamp, {slice, cf(0), m_.op(OpFSub, f_, {n, cf(1)})})});
                });
                z = load(f_, zv);
            }
            const Id uv = m_.op(OpCompositeConstruct, fv3_, {s0, t0, z});
            if (name == "SAMPLE" && info_.stage == Stage::Pixel) {
                result = m_.op(OpImageSampleImplicitLod, fv4_, {tex, uv});
            } else if (name == "SAMPLE" || name == "SAMPLE_LZ") {
                result = m_.op(OpImageSampleExplicitLod, fv4_, {tex, uv, 2 /* Lod */, cf(0)});
            } else if (name == "SAMPLE_L") {
                result = m_.op(OpImageSampleExplicitLod, fv4_, {tex, uv, 2, coord(3)});
            } else if (name == "SAMPLE_LB") {
                result = info_.stage == Stage::Pixel ? m_.op(OpImageSampleImplicitLod, fv4_, {tex, uv, 1 /* Bias */, coord(3)})
                                                     : m_.op(OpImageSampleExplicitLod, fv4_, {tex, uv, 2, cf(0)});
            } else if (name == "SAMPLE_C" || name == "SAMPLE_C_LZ" || name == "SAMPLE_C_L") {
                const Id r = info_.stage == Stage::Pixel && name == "SAMPLE_C"
                                 ? m_.op(OpImageSampleDrefImplicitLod, f_, {tex, uv, coord(3)})
                                 : m_.op(OpImageSampleDrefExplicitLod, f_, {tex, uv, coord(3), 2, cf(0)});
                result = m_.op(OpCompositeConstruct, fv4_, {r, r, r, r});
            } else if (name == "FETCH4") {
                result = m_.op(OpImageGather, fv4_, {tex, uv, cu(0)});
            } else if (name == "LD") {
                const Id img = m_.op(OpImage, m_.t_image(f_, Dim2D, false, true), {tex});
                const Id xy = m_.op(OpCompositeConstruct, iv3_,
                                    {as_i(read_reg(t.src_gpr, t.src_sel[0] & 3, t.src_rel)), as_i(read_reg(t.src_gpr, t.src_sel[1] & 3, t.src_rel)),
                                     as_i(read_reg(t.src_gpr, t.src_sel[2] & 3, t.src_rel))});
                // On a render target (drawn at the internal scale), the game's
                // texel coordinates times the scale.
                Id coords = xy;
                if (t.resource < 32) {
                    const Id scaled = m_.op(OpINotEqual, b_,
                                            {m_.op(OpBitwiseAnd, u_, {rec_word(rec_, abi::kScaledUnits), cu(1u << t.resource)}), cu(0)});
                    const Id scale = as_f(rec_word(rec_, abi::kScale));
                    auto up = [&](uint32_t e) {
                        const Id v = m_.op(OpCompositeExtract, i_, {xy, e});
                        const Id s = m_.op(OpConvertFToS, i_, {m_.op(OpFMul, f_, {m_.op(OpConvertSToF, f_, {v}), scale})});
                        return m_.op(OpSelect, i_, {scaled, s, v});
                    };
                    coords = m_.op(OpCompositeConstruct, iv3_, {up(0), up(1), m_.op(OpCompositeExtract, i_, {xy, 2})});
                }
                result = m_.op(OpImageFetch, fv4_, {img, coords, 2, as_i(read_reg(t.src_gpr, t.src_sel[3] & 3, t.src_rel))});
            } else {
                throw fail(std::format("TEX {}", name));
            }
        }
        for (uint32_t i = 0; i < 4; ++i) {
            const uint8_t sel = t.dst_sel[i];
            if (sel == 7) continue;
            Id v;
            if (sel < 4) v = m_.op(OpCompositeExtract, bits ? u_ : f_, {result, sel});
            else if (sel == 4) v = bits ? cu(0) : cf(0);
            else if (sel == 5) v = bits ? cu(1) : cf(1);
            else throw fail("a texture destination select of 6");
            write_reg(t.dst_gpr, i, t.dst_rel, bits ? v : as_u(v));
        }
    }
}

void Translator::export_(const Cf& x) {
    for (uint32_t k = 0; k < x.count; ++k) {
        const uint32_t base = x.array_base + k, gpr = x.rw_gpr + k;
        Id comps[4];
        for (uint32_t i = 0; i < 4; ++i) {
            const uint8_t sel = x.sel[i];
            if (sel < 4) comps[i] = as_f(read_reg(gpr, sel, x.rw_rel));
            else comps[i] = sel == 5 ? cf(1) : cf(0);
        }
        const Id v = m_.op(OpCompositeConstruct, fv4_, {comps[0], comps[1], comps[2], comps[3]});
        if (info_.stage == Stage::Vertex) {
            if (x.type == 1 && base == 60) {
                if (!position_) position_ = builtin(Output, fv4_, Position);
                // Clip-space z from -w..w to Vulkan's 0..w, unless the game set half-z.
                const Id half = m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {rec_word(rec_, abi::kFlags), cu(abi::kFlagHalfZ)}), cu(0)});
                const Id z = m_.op(OpFMul, f_, {m_.op(OpFAdd, f_, {comps[2], comps[3]}), cf(0.5f)});
                const Id pos = m_.op(OpCompositeConstruct, fv4_, {comps[0], comps[1], m_.op(OpSelect, f_, {half, comps[2], z}), comps[3]});
                m_.op_void(OpStore, {position_, pos});
            } else if (x.type == 1) {
                continue;  // point size, edge flags, clip distances: not yet
            } else if (x.type == 2) {
                if (base >= 32) throw fail(std::format("a vertex parameter export to {}", base));
                m_.op_void(OpStore, {io(outputs_, Output, info_.param_semantics[base] & 31u), v});
            } else {
                throw fail(std::format("a vertex export of type {}", x.type));
            }
        } else {
            if (x.type != 0) throw fail(std::format("a pixel export of type {}", x.type));
            if (base == 61) {
                if (!frag_depth_) frag_depth_ = builtin(Output, f_, FragDepth);
                m_.op_void(OpStore, {frag_depth_, comps[0]});
            } else if (base < 8) {
                if (base == 0) alpha_test(comps[3]);
                // Red, green and blue times the record's colour scale (1, but for an effect the settings scale).
                // Selected, not multiplied, when it's 1: an integer target's bits pass through untouched.
                const Id cs = as_f(rec_word(rec_, abi::kColourScale));
                const Id one = m_.op(OpFOrdEqual, b_, {cs, cf(1.0f)});
                auto times = [&](Id c) { return m_.op(OpSelect, f_, {one, c, m_.op(OpFMul, f_, {c, cs})}); };
                const Id scaled = m_.op(OpCompositeConstruct, fv4_, {times(comps[0]), times(comps[1]), times(comps[2]), comps[3]});
                m_.op_void(OpStore, {io(outputs_, Output, base), scaled});
            } else {
                throw fail(std::format("a pixel export to {}", base));
            }
        }
    }
}

void Translator::call_fs() {
    // The fetch shader fills R1 up with the vertex's attributes, by
    // semantic: here each is decoded from the game's data, as the record's
    // attribute for that register describes it (the renderer matches the
    // fetch shader's streams to the semantics).
    for (size_t i = 0; i < info_.vertex_semantics.size(); ++i) {
        if (info_.vertex_semantics[i] == 0xFF) continue;
        const Id v = m_.op(OpFunctionCall, uv4_, {fetch_fn_, cu(abi::kAttribs + abi::kAttribWords * static_cast<uint32_t>(i))});
        for (uint32_t c = 0; c < 4; ++c) write_reg(static_cast<uint32_t>(i + 1), c, false, m_.op(OpCompositeExtract, u_, {v, c}));
    }
}

// uvec4 fetch(uint entry): one vertex attribute, from the game's data in
// its own format and byte order (shader_abi.hpp's attribute), as Latte's
// vertex fetch gives it: converted by the format's flags, filled to four
// components (0, 0, 0, 1) and put through the destination select.
void Translator::make_fetch() {
    // By GX2AttribType (0-19; 20: not one): components, the default swap
    // unit (0 none, 1 16-bit, 2 32-bit), the kind (0 integer, 1 float32,
    // 2 float16, 3 an unsigned small float), and each component's width
    // and bit offset in the (swapped) bytes.
    static constexpr uint32_t kTypes = 21;
    static constexpr uint32_t count[kTypes] = {1, 2, 1, 1, 2, 1, 1, 2, 2, 3, 4, 4, 2, 2, 4, 4, 3, 3, 4, 4, 0};
    static constexpr uint32_t unit[kTypes] = {0, 0, 1, 1, 0, 2, 2, 1, 1, 2, 0, 2, 2, 2, 1, 1, 2, 2, 2, 2, 0};
    static constexpr uint32_t kind[kTypes] = {0, 0, 0, 2, 0, 0, 1, 0, 2, 3, 0, 0, 0, 1, 0, 2, 0, 1, 0, 1, 0};
    static constexpr uint32_t width[kTypes][4] = {
        {8}, {4, 4}, {16}, {16}, {8, 8}, {32}, {32}, {16, 16}, {16, 16}, {11, 11, 10}, {8, 8, 8, 8}, {10, 10, 10, 2},
        {32, 32}, {32, 32}, {16, 16, 16, 16}, {16, 16, 16, 16}, {32, 32, 32}, {32, 32, 32}, {32, 32, 32, 32}, {32, 32, 32, 32}, {}};
    std::vector<uint32_t> widths, offsets;
    for (uint32_t t = 0; t < kTypes; ++t) {
        uint32_t at = 0;
        for (uint32_t c = 0; c < 4; ++c) {
            widths.push_back(width[t][c]);
            offsets.push_back(at);
            at += width[t][c];
        }
    }
    const Id t_count = m_.c_array(u_, std::vector<uint32_t>(std::begin(count), std::end(count)));
    const Id t_unit = m_.c_array(u_, std::vector<uint32_t>(std::begin(unit), std::end(unit)));
    const Id t_kind = m_.c_array(u_, std::vector<uint32_t>(std::begin(kind), std::end(kind)));
    const Id t_width = m_.c_array(u_, widths);
    const Id t_offset = m_.c_array(u_, offsets);
    auto private_table = [&](Id constant, uint32_t n) {
        return m_.global(m_.t_ptr(Private, m_.t_array(u_, n)), Private, constant);
    };
    const Id v_count = private_table(t_count, kTypes), v_unit = private_table(t_unit, kTypes), v_kind = private_table(t_kind, kTypes);
    const Id v_width = private_table(t_width, kTypes * 4), v_offset = private_table(t_offset, kTypes * 4);
    for (const Id v : {v_count, v_unit, v_kind, v_width, v_offset}) interface_.push_back(v);
    auto at = [&](Id table_var, Id index) { return load(u_, m_.op(OpAccessChain, m_.t_ptr(Private, u_), {table_var, index})); };

    fetch_fn_ = m_.id();
    const std::vector<Id> params = m_.begin_function(fetch_fn_, uv4_, m_.t_func(uv4_, {u_}), {u_});
    const Id e = params[0];
    const Id rec = record();
    auto word = [&](uint32_t k) { return rec_word_at(rec, m_.op(OpIAdd, u_, {e, cu(k)})); };
    const Id base = m_.op(OpCompositeConstruct, uv2_, {word(0), word(1)});
    const Id size = word(2), stride = word(3), offset = word(4), fmt = word(5), mask = word(6), endian = word(7), divisor = word(8);
    const Id vi = as_u(load(i_, vertex_index_)), ii = as_u(load(i_, instance_index_));
    const Id by_vertex = m_.op(OpIEqual, b_, {divisor, cu(0)});
    const Id index = m_.op(OpSelect, u_, {by_vertex, vi, m_.op(OpUDiv, u_, {ii, m_.ext(u_, GlslUMax, {divisor, cu(1)})})});
    Id byte = m_.op(OpIAdd, u_, {offset, m_.op(OpIMul, u_, {index, stride})});
    byte = m_.ext(u_, GlslUMin, {byte, size});
    const Id aligned = addr_add(base, m_.op(OpBitwiseAnd, u_, {byte, cu(~3u)}));
    const Id sh = m_.op(OpIMul, u_, {m_.op(OpBitwiseAnd, u_, {byte, cu(3)}), cu(8)});
    Id w[5];
    for (uint32_t k = 0; k < 5; ++k) w[k] = load_at(addr_add(aligned, cu(4 * k)));
    const Id unaligned = m_.op(OpINotEqual, b_, {sh, cu(0)});
    const Id back = m_.op(OpISub, u_, {cu(32), sh});
    const Id type = m_.ext(u_, GlslUMin, {m_.op(OpBitwiseAnd, u_, {fmt, cu(63)}), cu(kTypes - 1)});
    const Id swap = m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {endian, cu(3)}), at(v_unit, type), endian});
    Id x[4];
    for (uint32_t k = 0; k < 4; ++k) {
        // The 16 bytes from the attribute's first, in memory order.
        const Id joined = m_.op(OpBitwiseOr, u_, {m_.op(OpShiftRightLogical, u_, {w[k], sh}), m_.op(OpShiftLeftLogical, u_, {w[k + 1], back})});
        Id v = m_.op(OpSelect, u_, {unaligned, joined, w[k]});
        // Swapped by 16-bit or 32-bit units.
        const Id s16 = m_.op(OpBitwiseOr, u_, {m_.op(OpBitwiseAnd, u_, {m_.op(OpShiftRightLogical, u_, {v, cu(8)}), cu(0x00FF00FF)}),
                                               m_.op(OpBitwiseAnd, u_, {m_.op(OpShiftLeftLogical, u_, {v, cu(8)}), cu(0xFF00FF00)})});
        const Id s32 = m_.op(OpBitwiseOr, u_, {m_.op(OpShiftRightLogical, u_, {s16, cu(16)}), m_.op(OpShiftLeftLogical, u_, {s16, cu(16)})});
        v = m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {swap, cu(1)}), s16, m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {swap, cu(2)}), s32, v})});
        x[k] = v;
    }
    const Id n = at(v_count, type), k_ = at(v_kind, type);
    const Id integer = m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {fmt, cu(0x100)}), cu(0)});
    const Id is_signed = m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {fmt, cu(0x200)}), cu(0)});
    const Id scaled = m_.op(OpINotEqual, b_, {m_.op(OpBitwiseAnd, u_, {fmt, cu(0x800)}), cu(0)});
    const Id one = m_.op(OpSelect, u_, {integer, cu(1), cu(0x3F800000)});
    Id comp[4];
    for (uint32_t c = 0; c < 4; ++c) {
        const Id slot = m_.op(OpIAdd, u_, {m_.op(OpIMul, u_, {type, cu(4)}), cu(c)});
        const Id wd = at(v_width, slot), off = at(v_offset, slot);
        const Id wi = m_.op(OpShiftRightLogical, u_, {off, cu(5)});
        Id src = x[3];
        for (uint32_t k = 3; k-- > 0;) src = m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {wi, cu(k)}), x[k], src});
        const Id bit = m_.op(OpBitwiseAnd, u_, {off, cu(31)});
        const Id raw = m_.op(OpBitFieldUExtract, u_, {src, bit, wd});
        const Id sraw = as_u(m_.op(OpBitFieldSExtract, i_, {as_i(src), bit, wd}));
        // float16
        const Id half = as_u(m_.op(OpCompositeExtract, f_, {m_.ext(fv2_, GlslUnpackHalf2x16, {raw}), 0}));
        // an unsigned 11- or 10-bit float (5-bit exponent)
        const Id mbits = m_.op(OpISub, u_, {wd, cu(5)});
        const Id ex = m_.op(OpShiftRightLogical, u_, {raw, mbits});
        const Id man = m_.op(OpBitFieldUExtract, u_, {raw, cu(0), mbits});
        const Id normal = m_.op(OpBitwiseOr, u_, {m_.op(OpShiftLeftLogical, u_, {m_.op(OpIAdd, u_, {ex, cu(112)}), cu(23)}),
                                                  m_.op(OpShiftLeftLogical, u_, {man, m_.op(OpISub, u_, {cu(23), mbits})})});
        const Id inf = m_.op(OpBitwiseOr, u_, {cu(0x7F800000), m_.op(OpShiftLeftLogical, u_, {man, m_.op(OpISub, u_, {cu(23), mbits})})});
        const Id denorm_scale = m_.op(OpSelect, f_, {m_.op(OpIEqual, b_, {wd, cu(11)}), cf(1.0f / 1048576.0f), cf(1.0f / 524288.0f)});
        const Id denorm = as_u(m_.op(OpFMul, f_, {m_.op(OpConvertUToF, f_, {man}), denorm_scale}));
        const Id small = m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {ex, cu(0)}), denorm,
                                              m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {ex, cu(31)}), inf, normal})});
        // integers: as they are, scaled to float, or normalised
        const Id maxu = m_.op(OpShiftRightLogical, u_, {cu(0xFFFFFFFFu), m_.op(OpISub, u_, {cu(32), m_.ext(u_, GlslUMax, {wd, cu(1)})})});
        const Id as_int = m_.op(OpSelect, u_, {is_signed, sraw, raw});
        const Id as_scaled = m_.op(OpSelect, u_, {is_signed, as_u(m_.op(OpConvertSToF, f_, {as_i(sraw)})), as_u(m_.op(OpConvertUToF, f_, {raw}))});
        const Id unorm = as_u(m_.op(OpFDiv, f_, {m_.op(OpConvertUToF, f_, {raw}), m_.op(OpConvertUToF, f_, {maxu})}));
        const Id snorm = as_u(m_.ext(f_, GlslFMax, {m_.op(OpFDiv, f_, {m_.op(OpConvertSToF, f_, {as_i(sraw)}),
                                                                       m_.op(OpConvertUToF, f_, {m_.op(OpShiftRightLogical, u_, {maxu, cu(1)})})}),
                                                    cf(-1.0f)}));
        const Id integral = m_.op(OpSelect, u_, {integer, as_int, m_.op(OpSelect, u_, {scaled, as_scaled, m_.op(OpSelect, u_, {is_signed, snorm, unorm})})});
        Id v = m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {k_, cu(1)}), raw,
                                    m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {k_, cu(2)}), half,
                                                         m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {k_, cu(3)}), small, integral})})});
        const Id missing = c == 3 ? one : cu(0);
        comp[c] = m_.op(OpSelect, u_, {m_.op(OpULessThan, b_, {cu(c), n}), v, missing});
    }
    Id out[4];
    for (uint32_t d = 0; d < 4; ++d) {
        const Id sel = m_.op(OpBitFieldUExtract, u_, {mask, cu(24 - 8 * d), cu(8)});
        Id v = m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {sel, cu(5)}), one, cu(0)});
        for (uint32_t k = 4; k-- > 0;) v = m_.op(OpSelect, u_, {m_.op(OpIEqual, b_, {sel, cu(k)}), comp[k], v});
        out[d] = v;
    }
    m_.op_void(OpReturnValue, {m_.op(OpCompositeConstruct, uv4_, {out[0], out[1], out[2], out[3]})});
    m_.end_function();
}

void Translator::scan() {
    for (const Cf& cf : p_.cf)
        if (cf.format == CfFormat::Export && cf.rw_rel) indexed_regs_ = true;
    for (const Clause& c : p_.clauses) {
        const Cf& cf = p_.cf[c.cf];
        for (const AluGroup& g : c.alu)
            for (const Alu& a : g.insts) {
                if (a.dst_rel) indexed_regs_ = true;
                const uint32_t n = a.op3 ? 3 : 2;
                for (uint32_t i = 0; i < n; ++i) {
                    const AluSrc& src = a.src[i];
                    if (src.sel < 128 && src.rel) indexed_regs_ = true;
                    if (src.sel >= 256) uses_const_file_ = true;
                    if (src.sel >= 128 && src.sel < 192) {
                        const KCache& k = cf.kcache[src.sel < 160 ? 0 : 1];
                        if (k.mode != 0) banks_used_ |= 1u << (k.bank & 15);
                    }
                }
            }
        for (const Tex& t : c.tex) {
            if (t.src_rel || t.dst_rel) indexed_regs_ = true;
            if (t.resource >= 128 && t.resource < 144) banks_used_ |= 1u << (t.resource - 128);
        }
    }
}

void Translator::cf_range(size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i) {
        const Cf& cf = p_.cf[i];
        const auto ci = clause_of_.find(i);
        const Clause* clause = ci == clause_of_.end() ? nullptr : ci->second;
        if (cf.format == CfFormat::Alu) {
            if (cf.inst == kCfAluPushBefore) push();
            if ((cf.inst == kCfAluBreak || cf.inst == kCfAluContinue) && loops_.empty())
                throw fail(std::format("CF {} outside a loop", cf_name(cf)));
            // ALU_BREAK and ALU_CONTINUE: the invocations the clause's predicate
            // turns off leave the loop, or this pass of it.
            const Id was = cf.inst == kCfAluBreak ? load(b_, active_) : 0;
            if_then(load(b_, active_), [&] { alu_clause(cf, *clause); });
            if (cf.inst == kCfAluBreak) {
                const Id left = m_.op(OpLogicalAnd, b_, {was, m_.op(OpLogicalNot, b_, {load(b_, active_)})});
                m_.op_void(OpStore, {loops_.back(), m_.op(OpLogicalOr, b_, {load(b_, loops_.back()), left})});
            }
            if (cf.inst == kCfAluPopAfter) pop(1);
            if (cf.inst == kCfAluPop2After) pop(2);
            if (cf.inst == kCfAluElseAfter) else_();
        } else if (cf.format == CfFormat::Export) {
            if (cf.inst != kCfExport && cf.inst != kCfExportDone) throw fail(std::format("CF {}", cf_name(cf)));
            export_(cf);
        } else {
            switch (cf.inst) {
            case kCfNop: break;
            case kCfTex: if_then(load(b_, active_), [&] { tex_clause(*clause); }); break;
            case kCfCallFs:
                if (info_.stage != Stage::Vertex) throw fail("CALL_FS outside a vertex shader");
                call_fs();
                break;
            case kCfPush: push(); break;
            case kCfPop: pop(cf.pop_count); break;
            // JUMP and ELSE skip ahead when no invocation is active, popping
            // their count as they do: what the clauses they skip would have
            // popped. Run straight through (each clause guarded), those
            // clauses push and pop for themselves, so neither pops here.
            case kCfElse: else_(); break;
            case kCfJump: break;
            case kCfLoopStartDx10: {
                // Its address is the instruction after its LOOP_END.
                const size_t after = cf.addr;
                if (after <= i + 1 || after > end || p_.cf[after - 1].inst != kCfLoopEnd || p_.cf[after - 1].format != CfFormat::Normal)
                    throw fail(std::format("LOOP_START_DX10 at {} without its LOOP_END", i));
                loop(i + 1, after - 1);
                i = after - 1;  // past the LOOP_END
                break;
            }
            case kCfLoopBreak:
            case kCfLoopContinue:
                if (loops_.empty()) throw fail(std::format("CF {} outside a loop", cf_name(cf)));
                if (cf.inst == kCfLoopBreak)
                    m_.op_void(OpStore, {loops_.back(), m_.op(OpLogicalOr, b_, {load(b_, loops_.back()), load(b_, active_)})});
                m_.op_void(OpStore, {active_, m_.c_bool(false)});
                break;
            default: throw fail(std::format("CF {}", cf_name(cf)));
            }
        }
    }
}

// A DX10 loop (no counter: it runs until every invocation breaks): the
// active state pushed; each invocation goes round while active; at the
// end of each pass (LOOP_END) those not broken out, and active outside the
// loop, go round again; the state popped after. A cap on passes keeps a
// loop that never breaks from hanging the GPU.
void Translator::loop(size_t body, size_t end) {
    push();
    const Id broken = m_.local(m_.t_ptr(Function, b_));
    const Id passes = m_.local(m_.t_ptr(Function, u_));
    m_.op_void(OpStore, {broken, m_.c_bool(false)});
    m_.op_void(OpStore, {passes, cu(0)});
    loops_.push_back(broken);
    const Id header = m_.id(), check = m_.id(), inside = m_.id(), cont = m_.id(), merge = m_.id();
    m_.op_void(OpBranch, {header});
    m_.op_void(OpLabel, {header});
    m_.op_void(OpLoopMerge, {merge, cont, 0});
    m_.op_void(OpBranch, {check});
    m_.op_void(OpLabel, {check});
    const Id go = m_.op(OpLogicalAnd, b_, {load(b_, active_), m_.op(OpULessThan, b_, {load(u_, passes), cu(4096)})});
    m_.op_void(OpBranchConditional, {go, inside, merge});
    m_.op_void(OpLabel, {inside});
    cf_range(body, end);
    m_.op_void(OpBranch, {cont});
    m_.op_void(OpLabel, {cont});
    // LOOP_END: active again unless broken out, or inactive where the loop began.
    const Id sp = m_.op(OpISub, u_, {load(u_, sp_), cu(1)});
    const Id outer = load(b_, m_.op(OpAccessChain, m_.t_ptr(Function, b_), {stack_, sp}));
    m_.op_void(OpStore, {active_, m_.op(OpLogicalAnd, b_, {outer, m_.op(OpLogicalNot, b_, {load(b_, broken)})})});
    m_.op_void(OpStore, {passes, m_.op(OpIAdd, u_, {load(u_, passes), cu(1)})});
    m_.op_void(OpBranch, {header});
    m_.op_void(OpLabel, {merge});
    loops_.pop_back();
    pop(1);
}

std::vector<uint32_t> Translator::run() {
    scan();
    u_ = m_.t_uint(), i_ = m_.t_int(), f_ = m_.t_float(), b_ = m_.t_bool();
    uv4_ = m_.t_vec(u_, 4), fv4_ = m_.t_vec(f_, 4), fv2_ = m_.t_vec(f_, 2), fv3_ = m_.t_vec(f_, 3);
    iv2_ = m_.t_vec(i_, 2), iv3_ = m_.t_vec(i_, 3), uv2_ = m_.t_vec(u_, 2);
    m_.capability(50);  // ImageQuery (GET_TEXTURE_RESINFO)
    m_.physical_addresses();
    pointer_types();
    make_helpers();
    if (info_.stage == Stage::Vertex) {
        vertex_index_ = builtin(Input, i_, VertexIndex);
        instance_index_ = builtin(Input, i_, InstanceIndex);
        make_fetch();
    }
    const Id fn = m_.id(), void_ = m_.t_void();
    m_.begin_function(fn, void_, m_.t_func(void_));
    rec_ = record();
    constant_pointers();
    if (indexed_regs_) regs_ = m_.local(m_.t_ptr(Function, m_.t_array(uv4_, 128)), m_.c_null(m_.t_array(uv4_, 128)));
    ar_ = m_.local(m_.t_ptr(Function, i_));
    pred_ = m_.local(m_.t_ptr(Function, b_));
    active_ = m_.local(m_.t_ptr(Function, b_));
    stack_ = m_.local(m_.t_ptr(Function, m_.t_array(b_, 32)), m_.c_null(m_.t_array(b_, 32)));
    sp_ = m_.local(m_.t_ptr(Function, u_));
    m_.op_void(OpStore, {ar_, m_.c_int(0)});
    m_.op_void(OpStore, {pred_, m_.c_bool(false)});
    m_.op_void(OpStore, {active_, m_.c_bool(true)});
    m_.op_void(OpStore, {sp_, cu(0)});
    if (info_.stage == Stage::Vertex) {
        // R0: the vertex's index in x, the instance's in w.
        const Id vi = vertex_index_, ii = instance_index_;
        write_reg(0, 0, false, as_u(load(i_, vi)));
        write_reg(0, 1, false, cu(0));
        write_reg(0, 2, false, cu(0));
        write_reg(0, 3, false, as_u(load(i_, ii)));
        // The point size (GX2SetPointSize), for points; other primitives ignore it.
        const Id point_size = builtin(Output, f_, PointSize);
        m_.op_void(OpStore, {point_size, as_f(rec_word(rec_, abi::kPointSize))});
    } else {
        for (size_t i = 0; i < info_.pixel_semantics.size(); ++i) {
            const Id v = m_.op(OpBitcast, uv4_, {load(fv4_, io(inputs_, Input, info_.pixel_semantics[i] & 31u))});
            for (uint32_t c = 0; c < 4; ++c) write_reg(static_cast<uint32_t>(i), c, false, m_.op(OpCompositeExtract, u_, {v, c}));
        }
        if (info_.position != 0xFF) {
            // The pixel's position: x and y in the game's pixels (the target's
            // divided by the internal scale), z, and 1/w.
            const Id fc = load(fv4_, builtin(Input, fv4_, FragCoord));
            const Id scale = as_f(rec_word(rec_, abi::kScale));
            for (uint32_t c = 0; c < 4; ++c) {
                Id v = m_.op(OpCompositeExtract, f_, {fc, c});
                if (c < 2) v = m_.op(OpFDiv, f_, {v, scale});
                write_reg(info_.position, c, false, as_u(v));
            }
        }
    }
    for (const Clause& c : p_.clauses) clause_of_[c.cf] = &c;
    cf_range(0, p_.cf.size());
    m_.op_void(OpReturn, {});
    m_.end_function();
    m_.entry_point(info_.stage == Stage::Vertex ? Vertex : Fragment, fn, "main", interface_);
    if (info_.stage == Stage::Pixel) {
        m_.execution_mode(fn, OriginUpperLeft);
        if (frag_depth_) m_.execution_mode(fn, DepthReplacing);
    }
    (void)kills_;
    return m_.words();
}

}  // namespace

ShaderInfo shader_info(Stage stage, const uint8_t* h, size_t size, bool little_endian) {
    auto word = [&](size_t at) -> uint32_t {
        if (at + 4 > size) return 0;
        return little_endian ? uint32_t(h[at]) | uint32_t(h[at + 1]) << 8 | uint32_t(h[at + 2]) << 16 | uint32_t(h[at + 3]) << 24
                             : uint32_t(h[at]) << 24 | uint32_t(h[at + 1]) << 16 | uint32_t(h[at + 2]) << 8 | uint32_t(h[at + 3]);
    };
    return shader_info(abi::interface_of(stage == Stage::Pixel, word));
}

ShaderInfo shader_info(const abi::Interface& f) {
    ShaderInfo info;
    info.stage = f.pixel ? Stage::Pixel : Stage::Vertex;
    info.param_semantics = f.params;
    std::vector<uint8_t>& sem = f.pixel ? info.pixel_semantics : info.vertex_semantics;
    sem.assign(f.semantics.begin(), f.semantics.begin() + f.inputs);
    info.position = f.pixel ? f.position : 0xFF;
    return info;
}

std::expected<std::vector<uint32_t>, std::string> to_spirv(const Program& p, const ShaderInfo& info) {
    try {
        Translator t(p, info);
        return t.run();
    } catch (const Failure& f) {
        return std::unexpected(f.what);
    }
}

}  // namespace qilin::latte
