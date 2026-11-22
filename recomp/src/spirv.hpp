// A small SPIR-V module builder: ids, the module's sections in the order the
// specification requires, cached types and constants, and instructions as
// words. Written from the SPIR-V 1.6 specification (Khronos); the opcode and
// enum values used are listed below, by name, from its tables. Tool code:
// the build's shader translation (latte_spirv.cpp) emits through it.
#pragma once

#include <cstdint>
#include <initializer_list>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace qilin::spirv {

using Id = uint32_t;

// Opcodes (the specification's section 3.52), those used.
enum Op : uint16_t {
    OpNop = 0, OpName = 5, OpExtension = 10, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14,
    OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17, OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21,
    OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25, OpTypeSampler = 26, OpTypeSampledImage = 27,
    OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33,
    OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43, OpConstantComposite = 44, OpConstantNull = 46, OpFunction = 54,
    OpFunctionParameter = 55, OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpDecorate = 71,
    OpMemberDecorate = 72, OpVectorShuffle = 79, OpCompositeConstruct = 80, OpCompositeExtract = 81,
    OpCompositeInsert = 82, OpSampledImage = 86, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
    OpImageSampleDrefImplicitLod = 89, OpImageSampleDrefExplicitLod = 90, OpImageFetch = 95, OpImageGather = 96,
    OpImage = 100, OpImageQuerySizeLod = 103, OpImageQueryLevels = 106, OpConvertFToU = 109, OpConvertFToS = 110, OpConvertSToF = 111, OpConvertUToF = 112,
    OpBitcast = 124, OpSNegate = 126, OpFNegate = 127, OpIAdd = 128, OpFAdd = 129, OpISub = 130, OpFSub = 131,
    OpIMul = 132, OpFMul = 133, OpUDiv = 134, OpFDiv = 136, OpUMulExtended = 151, OpSMulExtended = 152,
    OpDot = 148, OpIsNan = 156, OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169,
    OpIEqual = 170, OpINotEqual = 171, OpUGreaterThan = 172, OpSGreaterThan = 173, OpUGreaterThanEqual = 174,
    OpSGreaterThanEqual = 175, OpULessThan = 176, OpSLessThan = 177, OpFOrdEqual = 180, OpFUnordNotEqual = 183,
    OpFOrdNotEqual = 182, OpFOrdLessThan = 184, OpFOrdGreaterThan = 186, OpFOrdGreaterThanEqual = 190,
    OpShiftRightLogical = 194, OpShiftRightArithmetic = 195, OpShiftLeftLogical = 196, OpBitwiseOr = 197,
    OpBitwiseXor = 198, OpBitwiseAnd = 199, OpNot = 200, OpBitFieldSExtract = 202, OpBitFieldUExtract = 203, OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248,
    OpBranch = 249, OpBranchConditional = 250, OpReturn = 253, OpReturnValue = 254, OpTerminateInvocation = 4416,
};

// GLSL.std.450 extended instructions used.
enum GlslOp : uint32_t {
    GlslRound = 1, GlslRoundEven = 2, GlslTrunc = 3, GlslFAbs = 4, GlslFloor = 8, GlslCeil = 9, GlslFract = 10, GlslSin = 13,
    GlslCos = 14, GlslExp2 = 29, GlslLog2 = 30, GlslSqrt = 31, GlslInverseSqrt = 32, GlslFMin = 37, GlslUMin = 38,
    GlslSMin = 39, GlslFMax = 40, GlslUMax = 41, GlslSMax = 42, GlslFClamp = 43, GlslFma = 50, GlslNMin = 79,
    GlslUnpackHalf2x16 = 62, GlslNMax = 80,
};

enum StorageClass : uint32_t {
    Input = 1, Uniform = 2, Output = 3, PushConstant = 9, Private = 6, Function = 7, StorageBuffer = 12,
    UniformConstant = 0, PhysicalStorageBuffer = 5349,
};
enum Decoration : uint32_t {
    Block = 2, ArrayStride = 6, BuiltIn = 11, NonWritable = 24, Location = 30, Binding = 33, DescriptorSet = 34,
    Offset = 35,
};
// Memory operands (on OpLoad and OpStore).
enum MemoryOperand : uint32_t { MemAligned = 2 };
enum BuiltInKind : uint32_t { Position = 0, PointSize = 1, VertexIndex = 42, InstanceIndex = 43, FragCoord = 15, FragDepth = 22 };
enum ExecutionModel : uint32_t { Vertex = 0, Fragment = 4 };
enum ExecutionMode : uint32_t { OriginUpperLeft = 7, DepthReplacing = 12 };
enum Dim : uint32_t { Dim2D = 1, Dim3D = 2, DimCube = 3 };

class Module {
public:
    Id id() { return next_++; }

    // Types and constants, made once each.
    Id t_void();
    Id t_bool();
    Id t_uint();
    Id t_int();
    Id t_float();
    Id t_vec(Id component, uint32_t n);
    Id t_ptr(StorageClass sc, Id type);
    Id t_func(Id ret, std::initializer_list<Id> params = {});
    Id t_array(Id element, uint32_t n);  // the length as a uint constant
    Id t_runtime_array(Id element);
    Id t_struct(std::initializer_list<Id> members);  // not cached: each a new type
    Id t_image(Id sampled, Dim dim, bool depth, bool arrayed);
    Id t_sampled_image(Id image);
    Id c_uint(uint32_t v);
    Id c_int(int32_t v);
    Id c_float_bits(uint32_t bits);
    Id c_bool(bool v);
    Id c_null(Id type);  // the type's zero (OpConstantNull)
    Id c_composite(Id type, std::initializer_list<Id> parts);
    Id c_array(Id element, const std::vector<uint32_t>& values);  // an array of uint constants
    Id glsl() { return glsl_; }

    // Sections.
    void capability(uint32_t cap) { emit(caps_, OpCapability, {cap}); }
    void name(Id target, std::string_view n);
    void decorate(Id target, Decoration d, std::initializer_list<uint32_t> args = {});
    void member_decorate(Id type, uint32_t member, Decoration d, std::initializer_list<uint32_t> args = {});
    Id global(Id ptr_type, StorageClass sc);  // a module-scope OpVariable
    Id global(Id ptr_type, StorageClass sc, Id initialiser);
    // PhysicalStorageBuffer64 addressing (buffer device addresses), with its capability.
    void physical_addresses();
    void entry_point(ExecutionModel m, Id fn, std::string_view n, std::span<const Id> interface);
    void execution_mode(Id fn, ExecutionMode mode) { emit(modes_, OpExecutionMode, {fn, mode}); }

    // Function bodies: instructions in order. A result-producing op returns its id.
    Id op(Op o, Id type, std::initializer_list<uint32_t> operands);
    void op_void(Op o, std::initializer_list<uint32_t> operands);
    Id ext(Id type, GlslOp g, std::initializer_list<Id> operands);
    Id local(Id ptr_type);           // an OpVariable in the function's first block
    Id local(Id ptr_type, Id init);  // ... starting with a constant's value
    Id label();
    void begin_function(Id fn, Id ret, Id fn_type);
    // With parameters: their ids, in order.
    std::vector<Id> begin_function(Id fn, Id ret, Id fn_type, std::initializer_list<Id> param_types);
    void end_function();

    // The finished module.
    std::vector<uint32_t> words();

private:
    static void emit(std::vector<uint32_t>& to, Op o, std::initializer_list<uint32_t> operands);
    static void emit_string(std::vector<uint32_t>& to, std::string_view s);

    Id next_ = 1;
    Id glsl_ = 0;
    bool physical_ = false;
    std::vector<uint32_t> caps_, exts_, imports_, entries_, modes_, debug_, annotations_, types_, globals_, code_;
    std::vector<uint32_t> fn_vars_;  // the current function's OpVariables, put at its first block's start
    size_t fn_start_ = 0, fn_first_block_ = 0;
    std::map<std::vector<uint32_t>, Id> cache_;  // types and constants by (opcode, operands)
    Id cached(Op o, std::initializer_list<uint32_t> operands);
    Id constant(Op o, Id type, std::initializer_list<uint32_t> value);

public:
    Module();
};

}  // namespace qilin::spirv
