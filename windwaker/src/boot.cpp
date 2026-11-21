#include "boot.hpp"

#include <algorithm>
#include <cstring>

#include "qilin/rt/report.hpp"

namespace windwaker {

using namespace qilin;

Loaded load_program(const Rpx& rpx) {
    Loaded l;
    l.entry = rpx.entry;
    uint32_t data_end = 0;
    for (const RpxSection& s : rpx.sections) {
        if (!(s.flags & kShfAlloc) || s.address >= 0xC0000000u || s.size == 0) continue;
        if (s.type != kShtProgbits && s.type != kShtNobits) continue;
        rt::map(s.address, s.size);
        if (!s.data.empty()) std::memcpy(rt::guest_ptr(s.address), s.data.data(), s.data.size());
        if (!s.code()) data_end = std::max(data_end, s.end());
    }
    if (data_end == 0) rt::fatal(nullptr, "the executable has no data sections: nowhere to put the stack");
    // The main thread's stack. On the console it comes from the system's own
    // memory; here it sits after the program's data, a guard gap apart (the
    // gap is unmapped, so running off the stack's end faults).
    const uint32_t size = (rpx.info.stack_size + 0xFFFFu) & ~0xFFFFu;
    if (size == 0) rt::fatal(nullptr, "the executable asks for no stack");
    l.stack_low = ((data_end + 0xFFFFu) & ~0xFFFFu) + 0x10000u;
    l.stack_high = l.stack_low + size;
    rt::map(l.stack_low, size);
    return l;
}

uint32_t run_program(const Rpx& rpx, const Loaded& loaded) {
    rt::Cpu c = rt::new_cpu();
    rt::set_thread_cpu(&c);
    // A first frame whose back chain is null, as the ABI ends a stack.
    c.r[1] = loaded.stack_high - 16;
    rt::poke32(c.r[1], 0);
    // The small-data bases, which the file information records (zero when the
    // program has none; its own start-up code sets them again either way).
    c.r[2] = rpx.info.sda2_base;
    c.r[13] = rpx.info.sda_base;
    c.r[3] = 0;  // argc
    c.r[4] = 0;  // argv
    rt::call(c, loaded.entry);
    rt::set_thread_cpu(nullptr);
    return c.r[3];
}

}  // namespace windwaker
