#include "latte.hpp"

#include <format>

namespace qilin::latte {

namespace {

uint32_t le32(std::span<const uint8_t> b, size_t at) {
    return uint32_t(b[at]) | uint32_t(b[at + 1]) << 8 | uint32_t(b[at + 2]) << 16 | uint32_t(b[at + 3]) << 24;
}
uint32_t bits(uint32_t w, unsigned lo, unsigned n) { return (w >> lo) & ((1u << n) - 1); }
bool bit(uint32_t w, unsigned b) { return (w >> b) & 1; }
int8_t sext(uint32_t v, unsigned n) { return static_cast<int8_t>(static_cast<int32_t>(v << (32 - n)) >> (32 - n)); }

constexpr const char* kCfNames[32] = {
    "NOP", "TEX", "VTX", "VTX_TC", "LOOP_START", "LOOP_END", "LOOP_START_DX10", "LOOP_START_NO_AL",
    "LOOP_CONTINUE", "LOOP_BREAK", "JUMP", "PUSH", "PUSH_ELSE", "ELSE", "POP", "POP_JUMP",
    "POP_PUSH", "POP_PUSH_ELSE", "CALL", "CALL_FS", "RETURN", "EMIT_VERTEX", "EMIT_CUT_VERTEX", "CUT_VERTEX",
    "KILL", nullptr, "WAIT_ACK", nullptr, nullptr, nullptr, nullptr, nullptr,
};
constexpr const char* kCfAluNames[16] = {
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    "ALU", "ALU_PUSH_BEFORE", "ALU_POP_AFTER", "ALU_POP2_AFTER", nullptr, "ALU_CONTINUE", "ALU_BREAK", "ALU_ELSE_AFTER",
};
const char* export_name(uint8_t inst) {
    switch (inst) {
    case kCfMemStream0: return "MEM_STREAM0";
    case kCfMemStream1: return "MEM_STREAM1";
    case kCfMemStream2: return "MEM_STREAM2";
    case kCfMemStream3: return "MEM_STREAM3";
    case kCfMemScratch: return "MEM_SCRATCH";
    case kCfMemReduction: return "MEM_REDUCTION";
    case kCfMemRing: return "MEM_RING";
    case kCfExport: return "EXPORT";
    case kCfExportDone: return "EXPORT_DONE";
    case kCfMemExport: return "MEM_EXPORT";
    default: return nullptr;
    }
}

constexpr const char* kOp2Names[127] = {
    "ADD", "MUL", "MUL_IEEE", "MAX", "MIN", "MAX_DX10", "MIN_DX10", "FREXP_64",
    "SETE", "SETGT", "SETGE", "SETNE", "SETE_DX10", "SETGT_DX10", "SETGE_DX10", "SETNE_DX10",
    "FRACT", "TRUNC", "CEIL", "RNDNE", "FLOOR", "MOVA", "MOVA_FLOOR", "ADD_64",
    "MOVA_INT", "MOV", "NOP", "MUL_64", "FLT64_TO_FLT32", "FLT32_TO_FLT64", "PRED_SETGT_UINT", "PRED_SETGE_UINT",
    "PRED_SETE", "PRED_SETGT", "PRED_SETGE", "PRED_SETNE", "PRED_SET_INV", "PRED_SET_POP", "PRED_SET_CLR", "PRED_SET_RESTORE",
    "PRED_SETE_PUSH", "PRED_SETGT_PUSH", "PRED_SETGE_PUSH", "PRED_SETNE_PUSH", "KILLE", "KILLGT", "KILLGE", "KILLNE",
    "AND_INT", "OR_INT", "XOR_INT", "NOT_INT", "ADD_INT", "SUB_INT", "MAX_INT", "MIN_INT",
    "MAX_UINT", "MIN_UINT", "SETE_INT", "SETGT_INT", "SETGE_INT", "SETNE_INT", "SETGT_UINT", "SETGE_UINT",
    "KILLGT_UINT", "KILLGE_UINT", "PRED_SETE_INT", "PRED_SETGT_INT", "PRED_SETGE_INT", "PRED_SETNE_INT", "KILLE_INT", "KILLGT_INT",
    "KILLGE_INT", "KILLNE_INT", "PRED_SETE_PUSH_INT", "PRED_SETGT_PUSH_INT", "PRED_SETGE_PUSH_INT", "PRED_SETNE_PUSH_INT",
    "PRED_SETLT_PUSH_INT", "PRED_SETLE_PUSH_INT",
    "DOT4", "DOT4_IEEE", "CUBE", "MAX4", nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    "MOVA_GPR_INT", "EXP_IEEE", "LOG_CLAMPED", "LOG_IEEE", "RECIP_CLAMPED", "RECIP_FF", "RECIP_IEEE", "RECIPSQRT_CLAMPED",
    "RECIPSQRT_FF", "RECIPSQRT_IEEE", "SQRT_IEEE", "FLT_TO_INT", "INT_TO_FLT", "UINT_TO_FLT", "SIN", "COS",
    "ASHR_INT", "LSHR_INT", "LSHL_INT", "MULLO_INT", "MULHI_INT", "MULLO_UINT", "MULHI_UINT", "RECIP_INT",
    "RECIP_UINT", "FLT_TO_UINT", "LDEXP_64", "FRACT_64", "PRED_SETGT_64", "PRED_SETE_64", "PRED_SETGE_64",
};
constexpr const char* kOp3Names[32] = {
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    "MULADD_64", "MULADD_64_M2", "MULADD_64_M4", "MULADD_64_D2", "MUL_LIT", "MUL_LIT_M2", "MUL_LIT_M4", "MUL_LIT_D2",
    "MULADD", "MULADD_M2", "MULADD_M4", "MULADD_D2", "MULADD_IEEE", "MULADD_IEEE_M2", "MULADD_IEEE_M4", "MULADD_IEEE_D2",
    "CNDE", "CNDGT", "CNDGE", nullptr, "CNDE_INT", "CNDGT_INT", "CNDGE_INT", nullptr,
};
constexpr const char* kTexNames[32] = {
    "VTX_FETCH", "VTX_SEMANTIC", "MEM", "LD", "GET_TEXTURE_RESINFO", "GET_NUMBER_OF_SAMPLES", "GET_COMP_TEX_LOD",
    "GET_GRADIENTS_H", "GET_GRADIENTS_V", "GET_LERP", "KEEP_GRADIENTS", "SET_GRADIENTS_H", "SET_GRADIENTS_V", nullptr,
    "SET_CUBEMAP_INDEX", "FETCH4", "SAMPLE", "SAMPLE_L", "SAMPLE_LB", "SAMPLE_LZ", "SAMPLE_G", "SAMPLE_G_L",
    "SAMPLE_G_LB", "SAMPLE_G_LZ", "SAMPLE_C", "SAMPLE_C_L", "SAMPLE_C_LB", "SAMPLE_C_LZ", "SAMPLE_C_G", "SAMPLE_C_G_L",
    "SAMPLE_C_G_LB", "SAMPLE_C_G_LZ",
};

// The transcendental unit's own instructions (it alone runs them): OP2
// 96-121 but for the integer shifts (ASHR_INT, LSHR_INT, LSHL_INT, 112-114),
// which R700-class chips such as Latte run on the vector units too (the
// game's shaders read a shift's result as PV in the next group).
bool trans_only(const Alu& a) { return !a.op3 && a.inst >= 96 && a.inst <= 121 && (a.inst < 112 || a.inst > 114); }

Cf decode_cf(uint32_t w0, uint32_t w1) {
    Cf c;
    c.barrier = bit(w1, 31);
    c.whole_quad = bit(w1, 30);
    if (bits(w1, 26, 4) >= 8) {
        c.format = CfFormat::Alu;
        c.inst = static_cast<uint8_t>(bits(w1, 26, 4));
        c.addr = bits(w0, 0, 22);
        c.kcache[0] = {static_cast<uint8_t>(bits(w0, 22, 4)), static_cast<uint8_t>(bits(w0, 30, 2)),
                       static_cast<uint8_t>(bits(w1, 2, 8))};
        c.kcache[1] = {static_cast<uint8_t>(bits(w0, 26, 4)), static_cast<uint8_t>(bits(w1, 0, 2)),
                       static_cast<uint8_t>(bits(w1, 10, 8))};
        c.count = bits(w1, 18, 7) + 1;
        c.alt_const = bit(w1, 25);
        return c;
    }
    c.inst = static_cast<uint8_t>(bits(w1, 23, 7));
    c.end_of_program = bit(w1, 21);
    c.valid_pixel = bit(w1, 22);
    if (c.inst >= 32) {
        c.format = CfFormat::Export;
        c.array_base = static_cast<uint16_t>(bits(w0, 0, 13));
        c.type = static_cast<uint8_t>(bits(w0, 13, 2));
        c.rw_gpr = static_cast<uint8_t>(bits(w0, 15, 7));
        c.rw_rel = bit(w0, 22);
        c.index_gpr = static_cast<uint8_t>(bits(w0, 23, 7));
        c.elem_size = static_cast<uint8_t>(bits(w0, 30, 2));
        c.count = bits(w1, 17, 4) + 1;  // the burst count
        c.buf = c.inst != kCfExport && c.inst != kCfExportDone;
        if (c.buf) {
            c.array_size = static_cast<uint16_t>(bits(w1, 0, 12));
            c.comp_mask = static_cast<uint8_t>(bits(w1, 12, 4));
        } else {
            for (unsigned i = 0; i < 4; ++i) c.sel[i] = static_cast<uint8_t>(bits(w1, 3 * i, 3));
        }
        return c;
    }
    c.format = CfFormat::Normal;
    c.addr = w0;
    c.pop_count = static_cast<uint8_t>(bits(w1, 0, 3));
    c.cf_const = static_cast<uint8_t>(bits(w1, 3, 5));
    c.cond = static_cast<uint8_t>(bits(w1, 8, 2));
    c.count = (bits(w1, 10, 3) | bits(w1, 19, 1) << 3) + 1;
    c.call_count = static_cast<uint8_t>(bits(w1, 13, 6));
    return c;
}

Alu decode_alu(uint32_t w0, uint32_t w1) {
    Alu a;
    for (unsigned s = 0; s < 2; ++s) {
        const unsigned at = s * 13;
        a.src[s].sel = static_cast<uint16_t>(bits(w0, at, 9));
        a.src[s].rel = bit(w0, at + 9);
        a.src[s].chan = static_cast<uint8_t>(bits(w0, at + 10, 2));
        a.src[s].neg = bit(w0, at + 12);
    }
    a.index_mode = static_cast<uint8_t>(bits(w0, 26, 3));
    a.pred_sel = static_cast<uint8_t>(bits(w0, 29, 2));
    a.last = bit(w0, 31);
    a.op3 = bits(w1, 15, 3) != 0;
    if (a.op3) {
        a.src[2].sel = static_cast<uint16_t>(bits(w1, 0, 9));
        a.src[2].rel = bit(w1, 9);
        a.src[2].chan = static_cast<uint8_t>(bits(w1, 10, 2));
        a.src[2].neg = bit(w1, 12);
        a.inst = static_cast<uint16_t>(bits(w1, 13, 5));
        a.write_mask = true;  // OP3 always writes
    } else {
        a.src[0].abs = bit(w1, 0);
        a.src[1].abs = bit(w1, 1);
        a.update_exec_mask = bit(w1, 2);
        a.update_pred = bit(w1, 3);
        a.write_mask = bit(w1, 4);
        a.omod = static_cast<uint8_t>(bits(w1, 5, 2));
        a.inst = static_cast<uint16_t>(bits(w1, 7, 11));
    }
    a.bank_swizzle = static_cast<uint8_t>(bits(w1, 18, 3));
    a.dst_gpr = static_cast<uint8_t>(bits(w1, 21, 7));
    a.dst_rel = bit(w1, 28);
    a.dst_chan = static_cast<uint8_t>(bits(w1, 29, 2));
    a.clamp = bit(w1, 31);
    return a;
}

}  // namespace

const char* cf_name(const Cf& cf) {
    switch (cf.format) {
    case CfFormat::Alu: return cf.inst < 16 ? kCfAluNames[cf.inst] : nullptr;
    case CfFormat::Export: return export_name(cf.inst);
    case CfFormat::Normal: return cf.inst < 32 ? kCfNames[cf.inst] : nullptr;
    }
    return nullptr;
}
const char* alu_name(const Alu& a) {
    if (a.op3) return a.inst < 32 ? kOp3Names[a.inst] : nullptr;
    return a.inst < 127 ? kOp2Names[a.inst] : nullptr;
}
const char* tex_name(uint8_t inst) { return inst < 32 ? kTexNames[inst] : nullptr; }

std::expected<Program, std::string> decode(std::span<const uint8_t> code) {
    Program p;
    if (code.size() % 8) return std::unexpected(std::format("a program of {} bytes, not whole 64-bit words", code.size()));
    const size_t slots = code.size() / 8;
    for (size_t i = 0;; ++i) {
        if (i >= slots) return std::unexpected("the control flow runs off the end without END_OF_PROGRAM");
        const Cf cf = decode_cf(le32(code, 8 * i), le32(code, 8 * i + 4));
        if (!cf_name(cf)) return std::unexpected(std::format("CF {}: instruction {} isn't one", i, cf.inst));
        p.cf.push_back(cf);
        if (cf.end_of_program) break;
    }
    for (size_t i = 0; i < p.cf.size(); ++i) {
        const Cf& cf = p.cf[i];
        Clause clause;
        clause.cf = i;
        if (cf.format == CfFormat::Alu) {
            size_t at = cf.addr, end = size_t(cf.addr) + cf.count;
            if (end > slots) return std::unexpected(std::format("CF {}: its ALU clause runs past the end", i));
            while (at < end) {
                AluGroup g;
                bool literal = false;
                std::array<bool, 4> vector_used{};
                for (;;) {
                    if (at >= end) return std::unexpected(std::format("CF {}: an ALU group runs past its clause", i));
                    if (g.insts.size() == 5) return std::unexpected(std::format("CF {}: an ALU group of more than five", i));
                    Alu a = decode_alu(le32(code, 8 * at), le32(code, 8 * at + 4));
                    ++at;
                    if (!alu_name(a))
                        return std::unexpected(std::format("CF {}: ALU {} {} isn't one", i, a.op3 ? "OP3" : "OP2", a.inst));
                    for (unsigned s = 0; s < (a.op3 ? 3u : 2u); ++s)
                        if (a.src[s].sel == kSrcLiteral) {
                            literal = true;
                            g.literal_count = std::max<uint8_t>(g.literal_count, static_cast<uint8_t>(a.src[s].chan + 1));
                        }
                    if (trans_only(a) || vector_used[a.dst_chan]) {
                        a.unit = 4;
                    } else {
                        a.unit = a.dst_chan;
                        vector_used[a.dst_chan] = true;
                    }
                    const bool last = a.last;
                    g.insts.push_back(a);
                    if (last) break;
                }
                if (literal) {
                    const size_t words = g.literal_count <= 2 ? 1 : 2;
                    if (at + words > end) return std::unexpected(std::format("CF {}: literals run past the clause", i));
                    for (uint8_t k = 0; k < g.literal_count; ++k) g.literals[k] = le32(code, 8 * at + 4 * k);
                    at += words;
                }
                clause.alu.push_back(std::move(g));
            }
        } else if (cf.format == CfFormat::Normal && (cf.inst == kCfTex || cf.inst == kCfVtx || cf.inst == kCfVtxTc)) {
            const size_t start = size_t(cf.addr) * 8, bytes = size_t(cf.count) * 16;
            if (start + bytes > code.size()) return std::unexpected(std::format("CF {}: its fetch clause runs past the end", i));
            for (uint32_t k = 0; k < cf.count; ++k) {
                const size_t o = start + 16 * k;
                const uint32_t w0 = le32(code, o), w1 = le32(code, o + 4), w2 = le32(code, o + 8);
                if (cf.inst == kCfTex) {
                    Tex t;
                    t.inst = static_cast<uint8_t>(bits(w0, 0, 5));
                    if (!tex_name(t.inst)) return std::unexpected(std::format("CF {}: TEX instruction {} isn't one", i, t.inst));
                    t.bc_frac_mode = bit(w0, 5);
                    t.fetch_whole_quad = bit(w0, 7);
                    t.resource = static_cast<uint8_t>(bits(w0, 8, 8));
                    t.src_gpr = static_cast<uint8_t>(bits(w0, 16, 7));
                    t.src_rel = bit(w0, 23);
                    t.alt_const = bit(w0, 24);
                    t.dst_gpr = static_cast<uint8_t>(bits(w1, 0, 7));
                    t.dst_rel = bit(w1, 7);
                    for (unsigned c = 0; c < 4; ++c) t.dst_sel[c] = static_cast<uint8_t>(bits(w1, 9 + 3 * c, 3));
                    t.lod_bias = sext(bits(w1, 21, 7), 7);
                    for (unsigned c = 0; c < 4; ++c) t.coord_normalized[c] = bit(w1, 28 + c);
                    for (unsigned c = 0; c < 3; ++c) t.offset[c] = sext(bits(w2, 5 * c, 5), 5);
                    t.sampler = static_cast<uint8_t>(bits(w2, 15, 5));
                    for (unsigned c = 0; c < 4; ++c) t.src_sel[c] = static_cast<uint8_t>(bits(w2, 20 + 3 * c, 3));
                    if (std::string_view(tex_name(t.inst)) == "VTX_FETCH") {
                        // The vertex fetch's encoding (R700 ISA: VTX_WORD0-2).
                        t.src_sel[0] = static_cast<uint8_t>(bits(w0, 24, 2));
                        t.vtx_offset = static_cast<uint16_t>(bits(w2, 0, 16));
                    }
                    clause.tex.push_back(t);
                } else {
                    Vtx v;
                    v.inst = static_cast<uint8_t>(bits(w0, 0, 5));
                    if (v.inst > 2) return std::unexpected(std::format("CF {}: VTX instruction {} isn't one", i, v.inst));
                    v.fetch_type = static_cast<uint8_t>(bits(w0, 5, 2));
                    v.fetch_whole_quad = bit(w0, 7);
                    v.buffer = static_cast<uint8_t>(bits(w0, 8, 8));
                    v.src_gpr = static_cast<uint8_t>(bits(w0, 16, 7));
                    v.src_rel = bit(w0, 23);
                    v.src_sel_x = static_cast<uint8_t>(bits(w0, 24, 2));
                    v.mega_fetch_count = static_cast<uint8_t>(bits(w0, 26, 6));
                    if (v.inst == 1) v.semantic = static_cast<uint8_t>(bits(w1, 0, 8));
                    else v.dst_gpr = static_cast<uint8_t>(bits(w1, 0, 7)), v.dst_rel = bit(w1, 7);
                    for (unsigned c = 0; c < 4; ++c) v.dst_sel[c] = static_cast<uint8_t>(bits(w1, 9 + 3 * c, 3));
                    v.use_const_fields = bit(w1, 21);
                    v.data_format = static_cast<uint8_t>(bits(w1, 22, 6));
                    v.num_format = static_cast<uint8_t>(bits(w1, 28, 2));
                    v.format_comp_signed = bit(w1, 30);
                    v.srf_mode = bit(w1, 31);
                    v.offset = static_cast<uint16_t>(bits(w2, 0, 16));
                    v.endian_swap = static_cast<uint8_t>(bits(w2, 16, 2));
                    v.const_buf_no_stride = bit(w2, 18);
                    v.mega_fetch = bit(w2, 19);
                    v.alt_const = bit(w2, 20);
                    clause.vtx.push_back(v);
                }
            }
        } else {
            continue;
        }
        p.clauses.push_back(std::move(clause));
    }
    return p;
}

namespace {

std::string src_text(const AluSrc& s, const AluGroup& g) {
    std::string r;
    if (s.sel < 128) r = std::format("R{}", s.sel);
    else if (s.sel < 160) r = std::format("KC0[{}]", s.sel - kSrcKcache0);
    else if (s.sel < 192) r = std::format("KC1[{}]", s.sel - kSrcKcache1);
    else if (s.sel >= 256) r = std::format("C{}", s.sel - kSrcConstFile);
    else
        switch (s.sel) {
        case kSrc0: r = "0"; break;
        case kSrc1: r = "1.0"; break;
        case kSrc1Int: r = "1"; break;
        case kSrcM1Int: r = "-1"; break;
        case kSrcHalf: r = "0.5"; break;
        case kSrcLiteral: r = std::format("{:#010x}", g.literals[s.chan]); break;
        case kSrcPv: r = "PV"; break;
        case kSrcPs: r = "PS"; break;
        default: r = std::format("?{}", s.sel);
        }
    if (s.rel) r += "[AR]";
    if (s.sel < 192 || s.sel >= 256 || s.sel == kSrcPv) r += std::format(".{}", "xyzw"[s.chan]);
    if (s.abs) r = "|" + r + "|";
    if (s.neg) r = "-" + r;
    return r;
}

}  // namespace

std::string disassemble(const Program& p) {
    std::string out;
    size_t next_clause = 0;
    for (size_t i = 0; i < p.cf.size(); ++i) {
        const Cf& cf = p.cf[i];
        out += std::format("{:02} {}", i, cf_name(cf));
        if (cf.format == CfFormat::Export)
            out += std::format(" type {} base {} R{}{} burst {}", cf.type, cf.array_base, cf.rw_gpr, cf.rw_rel ? "[AR]" : "",
                               cf.count);
        else if (cf.format == CfFormat::Alu)
            out += std::format(" @{} count {} kcache {}:{}/{} {}:{}/{}", cf.addr, cf.count, cf.kcache[0].bank, cf.kcache[0].addr,
                               cf.kcache[0].mode, cf.kcache[1].bank, cf.kcache[1].addr, cf.kcache[1].mode);
        else
            out += std::format(" @{} count {} pop {} cond {}", cf.addr, cf.count, cf.pop_count, cf.cond);
        if (cf.end_of_program) out += " END";
        out += '\n';
        if (next_clause < p.clauses.size() && p.clauses[next_clause].cf == i) {
            const Clause& c = p.clauses[next_clause++];
            for (const AluGroup& g : c.alu)
                for (const Alu& a : g.insts) {
                    out += std::format("     {} {}", "xyzwt"[a.unit], alu_name(a));
                    if (a.write_mask) out += std::format(" R{}.{}", a.dst_gpr, "xyzw"[a.dst_chan]);
                    else out += " ____";
                    for (unsigned s = 0; s < (a.op3 ? 3u : 2u); ++s) out += ", " + src_text(a.src[s], g);
                    if (a.clamp) out += " clamp";
                    if (a.last) out += " ;";
                    out += '\n';
                }
            for (const Tex& t : c.tex) {
                const bool vtx = std::string_view(tex_name(t.inst)) == "VTX_FETCH";
                out += std::format("     {} R{}.{}{}{}{}, R{}{}{}, t{} s{}\n", tex_name(t.inst), t.dst_gpr, "xyzw01?_"[t.dst_sel[0]],
                                   "xyzw01?_"[t.dst_sel[1]], "xyzw01?_"[t.dst_sel[2]], "xyzw01?_"[t.dst_sel[3]], t.src_gpr,
                                   vtx ? std::string(".") + "xyzw"[t.src_sel[0] & 3] : "",
                                   vtx && t.vtx_offset ? std::format(" +{}", t.vtx_offset) : "", t.resource, t.sampler);
            }
            for (const Vtx& v : c.vtx)
                out += std::format("     VFETCH R{}, R{}.{}, b{} fmt {} +{}\n", v.dst_gpr, v.src_gpr, "xyzw"[v.src_sel_x], v.buffer,
                                   v.data_format, v.offset);
        }
    }
    return out;
}

}  // namespace qilin::latte
