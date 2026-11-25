#include "boot.hpp"

#include <algorithm>
#include <cstring>

#include "kernel.hpp"
#include "qilin/rt/report.hpp"

namespace windwaker {

using namespace qilin;

namespace {

// The program's MEM2 ends here: the 1 GB a Wii U game is given, from 0x10000000.
constexpr uint32_t kMem2End = 0x50000000u;

}  // namespace

Loaded load_program(const Rpx& rpx, uint32_t mem1_size) {
    Loaded l;
    l.entry = rpx.entry;
    l.sda = rpx.info.sda_base;
    l.sda2 = rpx.info.sda2_base;
    l.stack_size = (rpx.info.stack_size + 0xFFFFu) & ~0xFFFFu;
    if (l.stack_size == 0) rt::fatal(nullptr, "the executable asks for no stack");
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (const RpxSection& s : rpx.sections) {
        if (!(s.flags & kShfAlloc) || s.size == 0) continue;
        const bool program = (s.type == kShtProgbits || s.type == kShtNobits) && s.address < 0xC0000000u;
        if (!program && s.type != kShtRplImports) continue;
        rt::map(s.address, s.size);
        if (program && !s.data.empty()) std::memcpy(rt::guest_ptr(s.address), s.data.data(), s.data.size());
        if (program && !s.code()) {
            lo = std::min(lo, s.address);
            hi = std::max(hi, s.end());
        }
    }
    for (const RpxExport& e : rpx.exports)
        if (e.name == "__preinit_user" && !e.data) l.preinit = e.value;
    if (hi == 0) lo = hi = 0x10000000u;  // no data at all
    if (lo < 0x10000000u || hi > kMem2End)
        rt::fatal(nullptr, "the executable's data (%08X-%08X) isn't where a Wii U program's is (from 0x10000000)", lo, hi);
    l.data_lo = lo;
    l.data_hi = hi;
    // MEM2 starts a little below the data, so the default heap's header and
    // the data's own block header (memory.cpp) fit before it.
    l.layout.mem2 = (lo & ~0xFFFFu) - 0x10000u;
    l.layout.mem2_size = kMem2End - l.layout.mem2;
    if (mem1_size) l.layout.mem1_size = mem1_size;
    init_memory(l.layout);
    return l;
}

uint32_t run_program(const Loaded& l) {
    rt::Cpu c = rt::new_cpu();
    kernel::init_context(c);
    const uint32_t thread = kernel::system_alloc(kernel::kThreadSize, 8);
    const uint32_t stack = kernel::system_alloc(l.stack_size, 16);
    kernel::set_small_data(l.sda2, l.sda);
    kernel::adopt_main(c, thread, stack, stack + l.stack_size);
    // A first frame whose back chain is null, as the ABI ends a stack.
    c.r[1] = stack + l.stack_size - 16;
    rt::poke32(c.r[1], 0);
    c.r[2] = l.sda2;
    c.r[13] = l.sda;
    try {
        if (l.preinit) {
            const uint32_t handles = kernel::system_alloc(12, 4);
            c.r[3] = handles;
            c.r[4] = handles + 4;
            c.r[5] = handles + 8;
            c.lr = 0;
            rt::call(c, l.preinit);
            set_base_heaps(rt::peek32(handles), rt::peek32(handles + 4), rt::peek32(handles + 8));
            rt::log("the program made its own heaps (__preinit_user): MEM1 %08X, foreground %08X, MEM2 %08X",
                    rt::peek32(handles), rt::peek32(handles + 4), rt::peek32(handles + 8));
        } else {
            create_default_heaps();
        }
        reserve_program_data(l.data_lo, l.data_hi);
        c.r[1] = stack + l.stack_size - 16;
        c.r[3] = 0;  // argc
        c.r[4] = 0;  // argv
        c.lr = 0;
        rt::call(c, l.entry);
        return c.r[3];
    } catch (const kernel::ThreadExit& e) {
        return e.value;
    }
}

}  // namespace windwaker
