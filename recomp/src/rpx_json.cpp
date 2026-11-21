// `qilin info` output. Developer tool code: std::format is fine here.
#include <format>
#include <string>

#include "rpx.hpp"

namespace qilin {

std::string to_json(const Rpx& rpx) {
    const KnownBuild* build = known_build(rpx.sha256);
    std::string j = "{\n";
    j += std::format("  \"sha256\": \"{}\",\n", rpx.sha256);
    if (build)
        j += std::format("  \"build\": {{\"title_id\": \"{}\", \"version\": {}, \"title\": \"{}\"}},\n", build->title_id,
                         build->version, build->title);
    else
        j += "  \"build\": null,\n";
    j += std::format("  \"file_size\": {},\n", rpx.file_size);
    j += std::format("  \"elf_type\": \"0x{:04X}\",\n", rpx.elf_type);
    j += std::format("  \"entry\": \"0x{:08X}\",\n", rpx.entry);
    const RpxFileInfo& f = rpx.info;
    j += std::format("  \"file_info\": {{\"text_size\": {}, \"data_size\": {}, \"load_size\": {}, \"temp_size\": {}, "
                     "\"sda_base\": \"0x{:08X}\", \"sda2_base\": \"0x{:08X}\", \"stack_size\": {}, \"heap_size\": {}, "
                     "\"flags\": \"0x{:X}\", \"min_version\": \"0x{:X}\", \"compression_level\": {}, "
                     "\"cafe_sdk_version\": {}, \"cafe_sdk_revision\": {}, \"tags\": [",
                     f.text_size, f.data_size, f.load_size, f.temp_size, f.sda_base, f.sda2_base, f.stack_size,
                     f.heap_size, f.flags, f.min_version, f.compression_level, f.cafe_sdk_version,
                     f.cafe_sdk_revision);
    for (size_t i = 0; i < f.tags.size(); ++i) {
        std::string tag;
        for (const char c : f.tags[i])  // tags are the linker's own text: keep to what JSON takes as it is
            tag += (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) ? '?' : c;
        j += std::format("{}\"{}\"", i ? ", " : "", tag);
    }
    j += "]},\n";
    uint64_t code = 0, data = 0, bss = 0;
    j += "  \"sections\": [\n";
    for (size_t i = 1; i < rpx.sections.size(); ++i) {
        const RpxSection& s = rpx.sections[i];
        if ((s.flags & kShfAlloc) && s.address < 0xC0000000u)
            (s.code() ? code : s.type == kShtNobits ? bss : data) += s.size;
        j += std::format("    {{\"index\": {}, \"name\": \"{}\", \"type\": \"0x{:X}\", \"flags\": \"0x{:X}\", "
                         "\"address\": \"0x{:08X}\", \"size\": {}, \"stored\": {}, \"align\": {}, \"crc32\": \"{:08x}\"}}{}\n",
                         s.index, s.name, s.type, s.flags, s.address, s.size, s.type == kShtNobits ? 0 : s.file_size,
                         s.align, s.crc, i + 1 < rpx.sections.size() ? "," : "");
    }
    j += "  ],\n";
    j += "  \"imports\": [\n";
    for (size_t i = 0; i < rpx.imports.size(); ++i) {
        const RpxImport& m = rpx.imports[i];
        j += std::format("    {{\"library\": \"{}\", \"kind\": \"{}\", \"count\": {}, \"named\": {}}}{}\n", m.library,
                         m.data ? "data" : "functions", m.count, m.names.size(), i + 1 < rpx.imports.size() ? "," : "");
    }
    j += "  ],\n";
    j += std::format("  \"exports\": {},\n  \"symbols\": {},\n", rpx.exports.size(), rpx.symbols.size());
    j += "  \"relocations\": {";
    for (size_t i = 0; i < rpx.relocation_counts.size(); ++i) {
        const auto& [type, count] = rpx.relocation_counts[i];
        const std::string_view name = relocation_name(type);
        j += std::format("{}\"{}\": {}", i ? ", " : "", name.empty() ? std::format("type {}", type) : std::string(name),
                         count);
    }
    j += "},\n";
    j += std::format("  \"code_bytes\": {},\n  \"data_bytes\": {},\n  \"bss_bytes\": {}\n}}\n", code, data, bss);
    return j;
}

}  // namespace qilin
