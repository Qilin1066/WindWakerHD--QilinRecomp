// Latte's shader microcode: the GPU's programs as the game's files hold them,
// decoded for the build-time translation (docs/graphics.md).
//
// Latte is of AMD's R700 family; the encodings here are those of AMD's
// published "R700-Family Instruction Set Architecture" (2009, revised 2011),
// chapter 10, written from its tables. A program is a list of control-flow
// (CF) instructions, 64 bits each, from its start; ALU clauses (64-bit
// instructions in groups of up to five, the last marked, any literals after
// the group), texture-fetch and vertex-fetch clauses (128-bit instructions)
// are elsewhere in the program, where their CF instruction points. Words
// are little-endian, as the console's GPU reads them.
//
// Tool code: build time only.
#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace qilin::latte {

// ---- Control flow

enum class CfFormat : uint8_t { Normal, Alu, Export };

// CF_INST of CF_WORD1 (7 bits, [29:23]).
enum CfInst : uint8_t {
    kCfNop = 0, kCfTex = 1, kCfVtx = 2, kCfVtxTc = 3, kCfLoopStart = 4, kCfLoopEnd = 5, kCfLoopStartDx10 = 6,
    kCfLoopStartNoAl = 7, kCfLoopContinue = 8, kCfLoopBreak = 9, kCfJump = 10, kCfPush = 11, kCfPushElse = 12,
    kCfElse = 13, kCfPop = 14, kCfPopJump = 15, kCfPopPush = 16, kCfPopPushElse = 17, kCfCall = 18, kCfCallFs = 19,
    kCfReturn = 20, kCfEmitVertex = 21, kCfEmitCutVertex = 22, kCfCutVertex = 23, kCfKill = 24, kCfWaitAck = 26,
};
// CF_INST of CF_ALU_WORD1 (4 bits, [29:26]).
enum CfAluInst : uint8_t {
    kCfAlu = 8, kCfAluPushBefore = 9, kCfAluPopAfter = 10, kCfAluPop2After = 11, kCfAluContinue = 13,
    kCfAluBreak = 14, kCfAluElseAfter = 15,
};
// CF_INST of CF_ALLOC_EXPORT_WORD1 (7 bits).
enum CfExportInst : uint8_t {
    kCfMemStream0 = 32, kCfMemStream1 = 33, kCfMemStream2 = 34, kCfMemStream3 = 35, kCfMemScratch = 36,
    kCfMemReduction = 37, kCfMemRing = 38, kCfExport = 39, kCfExportDone = 40, kCfMemExport = 58,
};

struct KCache {
    uint8_t bank = 0, mode = 0;  // mode: 0 none, 1 lock 1 (16 constants), 2 lock 2 (32), 3 loop index
    uint8_t addr = 0;            // in units of 16 constants
};

struct Cf {
    CfFormat format = CfFormat::Normal;
    uint8_t inst = 0;
    bool end_of_program = false, barrier = false, whole_quad = false, valid_pixel = false;
    // Normal
    uint32_t addr = 0;  // in 64-bit units from the program's start (ALU: also)
    uint8_t pop_count = 0, cf_const = 0, cond = 0, call_count = 0;
    uint32_t count = 0;  // Normal: instructions (TEX/VTX), ALU: slots, Export: burst count, each already + 1
    // ALU
    std::array<KCache, 2> kcache{};
    bool alt_const = false;
    // Export
    uint16_t array_base = 0;
    uint8_t type = 0, rw_gpr = 0, index_gpr = 0, elem_size = 0;
    bool rw_rel = false;
    bool buf = false;              // the BUF form (memory writes) rather than SWIZ (exports)
    uint16_t array_size = 0;
    uint8_t comp_mask = 0;
    std::array<uint8_t, 4> sel{};  // SWIZ: 0-3 x-w, 4 zero, 5 one, 7 masked
};

// ---- ALU

// SRC_SEL values beyond the GPRs (0-127), kcache (128-191) and constant
// file (256-511).
enum : uint16_t {
    kSrcKcache0 = 128, kSrcKcache1 = 160, kSrcConstFile = 256,
    kSrc1DblL = 244, kSrc1DblM = 245, kSrcHalfDblL = 246, kSrcHalfDblM = 247,
    kSrc0 = 248, kSrc1 = 249, kSrc1Int = 250, kSrcM1Int = 251, kSrcHalf = 252, kSrcLiteral = 253,
    kSrcPv = 254, kSrcPs = 255,
};

struct AluSrc {
    uint16_t sel = 0;
    uint8_t chan = 0;
    bool rel = false, neg = false, abs = false;
};

struct Alu {
    bool op3 = false;
    uint16_t inst = 0;  // OP2: 11 bits; OP3: 5 bits
    std::array<AluSrc, 3> src{};
    uint8_t dst_gpr = 0, dst_chan = 0, omod = 0, index_mode = 0, pred_sel = 0, bank_swizzle = 0;
    bool dst_rel = false, clamp = false, write_mask = false, update_exec_mask = false, update_pred = false;
    bool last = false;
    uint8_t unit = 0;  // 0-3 x-w, 4 trans: the slot it runs in, from the group's order and channels
};

struct AluGroup {
    std::vector<Alu> insts;
    std::array<uint32_t, 4> literals{};
    uint8_t literal_count = 0;
};

// ---- Fetches

struct Tex {
    uint8_t inst = 0, resource = 0, sampler = 0, src_gpr = 0, dst_gpr = 0;
    bool src_rel = false, dst_rel = false, fetch_whole_quad = false, bc_frac_mode = false, alt_const = false;
    std::array<uint8_t, 4> dst_sel{}, src_sel{};
    int8_t lod_bias = 0;  // 7-bit signed, in 1/2 units... kept raw (sign-extended)
    std::array<bool, 4> coord_normalized{};
    std::array<int8_t, 3> offset{};  // 5-bit signed, half-texels
    // VTX_FETCH in a texture clause has the vertex fetch's encoding: its
    // source component (word 0, bits 24-25: in src_sel[0]) and a byte offset
    // (word 2, bits 0-15).
    uint16_t vtx_offset = 0;
};

struct Vtx {
    uint8_t inst = 0, fetch_type = 0, buffer = 0, src_gpr = 0, src_sel_x = 0, mega_fetch_count = 0;
    bool src_rel = false, fetch_whole_quad = false;
    uint8_t dst_gpr = 0, semantic = 0;  // dst_gpr for GPR fetches, semantic for VTX_SEMANTIC
    bool dst_rel = false, use_const_fields = false, format_comp_signed = false, srf_mode = false;
    std::array<uint8_t, 4> dst_sel{};
    uint8_t data_format = 0, num_format = 0;
    uint16_t offset = 0;
    uint8_t endian_swap = 0;
    bool const_buf_no_stride = false, mega_fetch = false, alt_const = false;
};

// ---- A program

struct Clause {
    size_t cf = 0;  // the CF instruction that starts it
    std::vector<AluGroup> alu;
    std::vector<Tex> tex;
    std::vector<Vtx> vtx;
};

struct Program {
    std::vector<Cf> cf;
    std::vector<Clause> clauses;  // in the order the CF list names them
};

// Decodes a whole program: every CF instruction up to the one that ends
// it, and every clause they start. Anything outside the program, a field
// with a reserved value or an instruction this decoder doesn't know is an
// error naming where.
std::expected<Program, std::string> decode(std::span<const uint8_t> microcode);

// Names, for the disassembly and statistics.
const char* cf_name(const Cf& cf);
const char* alu_name(const Alu& alu);
const char* tex_name(uint8_t inst);
std::string disassemble(const Program& p);

}  // namespace qilin::latte
