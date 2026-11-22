#include "spirv.hpp"

#include <bit>
#include <cstring>

namespace qilin::spirv {

Module::Module() {
    capability(1);  // Shader
    glsl_ = id();
    imports_.push_back(0);
    imports_.push_back(glsl_);
    emit_string(imports_, "GLSL.std.450");
    imports_[0] = (static_cast<uint32_t>(imports_.size()) << 16) | OpExtInstImport;
}

void Module::emit(std::vector<uint32_t>& to, Op o, std::initializer_list<uint32_t> operands) {
    to.push_back((static_cast<uint32_t>(operands.size() + 1) << 16) | o);
    to.insert(to.end(), operands.begin(), operands.end());
}

void Module::emit_string(std::vector<uint32_t>& to, std::string_view s) {
    const size_t words = s.size() / 4 + 1;  // always room for the terminating NUL
    const size_t at = to.size();
    to.resize(at + words, 0);
    std::memcpy(&to[at], s.data(), s.size());
}

Id Module::cached(Op o, std::initializer_list<uint32_t> operands) {
    std::vector<uint32_t> key{o};
    key.insert(key.end(), operands.begin(), operands.end());
    if (auto it = cache_.find(key); it != cache_.end()) return it->second;
    const Id r = id();
    types_.push_back((static_cast<uint32_t>(operands.size() + 2) << 16) | o);
    types_.push_back(r);
    types_.insert(types_.end(), operands.begin(), operands.end());
    cache_.emplace(std::move(key), r);
    return r;
}

Id Module::t_void() { return cached(OpTypeVoid, {}); }
Id Module::t_bool() { return cached(OpTypeBool, {}); }
Id Module::t_uint() { return cached(OpTypeInt, {32, 0}); }
Id Module::t_int() { return cached(OpTypeInt, {32, 1}); }
Id Module::t_float() { return cached(OpTypeFloat, {32}); }
Id Module::t_vec(Id component, uint32_t n) { return cached(OpTypeVector, {component, n}); }
Id Module::t_ptr(StorageClass sc, Id type) { return cached(OpTypePointer, {sc, type}); }
Id Module::t_func(Id ret, std::initializer_list<Id> params) {
    std::vector<uint32_t> key{OpTypeFunction, ret};
    key.insert(key.end(), params.begin(), params.end());
    if (auto it = cache_.find(key); it != cache_.end()) return it->second;
    const Id r = id();
    types_.push_back((static_cast<uint32_t>(params.size() + 3) << 16) | OpTypeFunction);
    types_.push_back(r);
    types_.push_back(ret);
    types_.insert(types_.end(), params.begin(), params.end());
    cache_.emplace(std::move(key), r);
    return r;
}
Id Module::t_array(Id element, uint32_t n) { return cached(OpTypeArray, {element, c_uint(n)}); }
Id Module::t_runtime_array(Id element) {
    // Not cached: an array stride decoration belongs to each.
    const Id r = id();
    emit(types_, OpTypeRuntimeArray, {r, element});
    return r;
}
Id Module::t_struct(std::initializer_list<Id> members) {
    const Id r = id();
    types_.push_back((static_cast<uint32_t>(members.size() + 2) << 16) | OpTypeStruct);
    types_.push_back(r);
    types_.insert(types_.end(), members.begin(), members.end());
    return r;
}
Id Module::t_image(Id sampled, Dim dim, bool depth, bool arrayed) {
    return cached(OpTypeImage, {sampled, dim, depth ? 1u : 0u, arrayed ? 1u : 0u, 0, 1, 0});  // sampled, format Unknown
}
Id Module::t_sampled_image(Id image) { return cached(OpTypeSampledImage, {image}); }
// Constants: unlike types, the result type comes before the result id.
Id Module::constant(Op o, Id type, std::initializer_list<uint32_t> value) {
    std::vector<uint32_t> key{o, type};
    key.insert(key.end(), value.begin(), value.end());
    if (auto it = cache_.find(key); it != cache_.end()) return it->second;
    const Id r = id();
    types_.push_back((static_cast<uint32_t>(value.size() + 3) << 16) | o);
    types_.push_back(type);
    types_.push_back(r);
    types_.insert(types_.end(), value.begin(), value.end());
    cache_.emplace(std::move(key), r);
    return r;
}
Id Module::c_null(Id type) { return constant(OpConstantNull, type, {}); }
Id Module::c_uint(uint32_t v) { return constant(OpConstant, t_uint(), {v}); }
Id Module::c_int(int32_t v) { return constant(OpConstant, t_int(), {static_cast<uint32_t>(v)}); }
Id Module::c_float_bits(uint32_t bits) { return constant(OpConstant, t_float(), {bits}); }
Id Module::c_bool(bool v) { return constant(v ? OpConstantTrue : OpConstantFalse, t_bool(), {}); }
Id Module::c_composite(Id type, std::initializer_list<Id> parts) {
    std::vector<uint32_t> key{OpConstantComposite, type};
    key.insert(key.end(), parts.begin(), parts.end());
    if (auto it = cache_.find(key); it != cache_.end()) return it->second;
    const Id r = id();
    types_.push_back((static_cast<uint32_t>(parts.size() + 3) << 16) | OpConstantComposite);
    types_.push_back(type);
    types_.push_back(r);
    types_.insert(types_.end(), parts.begin(), parts.end());
    cache_.emplace(std::move(key), r);
    return r;
}

Id Module::c_array(Id element, const std::vector<uint32_t>& values) {
    const Id type = t_array(element, static_cast<uint32_t>(values.size()));
    std::vector<Id> parts;
    for (const uint32_t v : values) parts.push_back(c_uint(v));
    std::vector<uint32_t> key{OpConstantComposite, type};
    key.insert(key.end(), parts.begin(), parts.end());
    if (auto it = cache_.find(key); it != cache_.end()) return it->second;
    const Id r = id();
    types_.push_back((static_cast<uint32_t>(parts.size() + 3) << 16) | OpConstantComposite);
    types_.push_back(type);
    types_.push_back(r);
    types_.insert(types_.end(), parts.begin(), parts.end());
    cache_.emplace(std::move(key), r);
    return r;
}

void Module::name(Id target, std::string_view n) {
    const size_t at = debug_.size();
    debug_.push_back(OpName);
    debug_.push_back(target);
    emit_string(debug_, n);
    debug_[at] = (static_cast<uint32_t>(debug_.size() - at) << 16) | OpName;
}
void Module::decorate(Id target, Decoration d, std::initializer_list<uint32_t> args) {
    annotations_.push_back((static_cast<uint32_t>(args.size() + 3) << 16) | OpDecorate);
    annotations_.push_back(target);
    annotations_.push_back(d);
    annotations_.insert(annotations_.end(), args.begin(), args.end());
}
void Module::member_decorate(Id type, uint32_t member, Decoration d, std::initializer_list<uint32_t> args) {
    annotations_.push_back((static_cast<uint32_t>(args.size() + 4) << 16) | OpMemberDecorate);
    annotations_.push_back(type);
    annotations_.push_back(member);
    annotations_.push_back(d);
    annotations_.insert(annotations_.end(), args.begin(), args.end());
}
Id Module::global(Id ptr_type, StorageClass sc) {
    const Id r = id();
    emit(globals_, OpVariable, {ptr_type, r, sc});
    return r;
}
Id Module::global(Id ptr_type, StorageClass sc, Id initialiser) {
    const Id r = id();
    emit(globals_, OpVariable, {ptr_type, r, sc, initialiser});
    return r;
}
void Module::physical_addresses() {
    if (physical_) return;
    physical_ = true;
    capability(5347);  // PhysicalStorageBufferAddresses
}
void Module::entry_point(ExecutionModel m, Id fn, std::string_view n, std::span<const Id> interface) {
    const size_t at = entries_.size();
    entries_.push_back(OpEntryPoint);
    entries_.push_back(m);
    entries_.push_back(fn);
    emit_string(entries_, n);
    entries_.insert(entries_.end(), interface.begin(), interface.end());
    entries_[at] = (static_cast<uint32_t>(entries_.size() - at) << 16) | OpEntryPoint;
}

Id Module::op(Op o, Id type, std::initializer_list<uint32_t> operands) {
    const Id r = id();
    code_.push_back((static_cast<uint32_t>(operands.size() + 3) << 16) | o);
    code_.push_back(type);
    code_.push_back(r);
    code_.insert(code_.end(), operands.begin(), operands.end());
    return r;
}
void Module::op_void(Op o, std::initializer_list<uint32_t> operands) { emit(code_, o, operands); }
Id Module::ext(Id type, GlslOp g, std::initializer_list<Id> operands) {
    const Id r = id();
    code_.push_back((static_cast<uint32_t>(operands.size() + 5) << 16) | OpExtInst);
    code_.push_back(type);
    code_.push_back(r);
    code_.push_back(glsl_);
    code_.push_back(g);
    code_.insert(code_.end(), operands.begin(), operands.end());
    return r;
}
Id Module::local(Id ptr_type) {
    const Id r = id();
    emit(fn_vars_, OpVariable, {ptr_type, r, Function});
    return r;
}
Id Module::local(Id ptr_type, Id init) {
    const Id r = id();
    emit(fn_vars_, OpVariable, {ptr_type, r, Function, init});
    return r;
}
Id Module::label() {
    const Id r = id();
    emit(code_, OpLabel, {r});
    return r;
}
void Module::begin_function(Id fn, Id ret, Id fn_type) {
    fn_start_ = code_.size();
    emit(code_, OpFunction, {ret, fn, 0, fn_type});
    label();
    fn_first_block_ = code_.size();
    fn_vars_.clear();
}
std::vector<Id> Module::begin_function(Id fn, Id ret, Id fn_type, std::initializer_list<Id> param_types) {
    fn_start_ = code_.size();
    emit(code_, OpFunction, {ret, fn, 0, fn_type});
    std::vector<Id> params;
    for (const Id t : param_types) {
        const Id p = id();
        emit(code_, OpFunctionParameter, {t, p});
        params.push_back(p);
    }
    label();
    fn_first_block_ = code_.size();
    fn_vars_.clear();
    return params;
}
void Module::end_function() {
    emit(code_, OpFunctionEnd, {});
    code_.insert(code_.begin() + static_cast<std::ptrdiff_t>(fn_first_block_), fn_vars_.begin(), fn_vars_.end());
    fn_vars_.clear();
}

std::vector<uint32_t> Module::words() {
    std::vector<uint32_t> w{0x07230203u, 0x00010600u, 0, next_, 0};  // SPIR-V 1.6 (Vulkan 1.3)
    for (const auto* part : {&caps_, &exts_, &imports_})
        w.insert(w.end(), part->begin(), part->end());
    w.push_back((3u << 16) | OpMemoryModel);
    w.push_back(physical_ ? 5348u : 0u);  // PhysicalStorageBuffer64, or Logical
    w.push_back(1);  // GLSL450
    for (const auto* part : {&entries_, &modes_, &debug_, &annotations_, &types_, &globals_, &code_})
        w.insert(w.end(), part->begin(), part->end());
    return w;
}

}  // namespace qilin::spirv
