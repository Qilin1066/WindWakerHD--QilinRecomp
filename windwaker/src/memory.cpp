// coreinit's memory: the address map a program sees, the heaps (expanded,
// frame and unit), the default heap's allocator functions, the system
// allocator, and the cache operations.
//
// The heaps are native. What a heap keeps (its free and used blocks) is on the
// host; in guest memory each heap has its header, of Cafe OS's size, with the
// fields a program might read (its tag, where its data starts and ends, its
// flags), and each block of an expanded heap is preceded by space for its
// header, so the sizes a program sees left free come out as the console's
// would, near enough (docs/runtime.md).
#include "memory.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "cafe.hpp"
#include "kernel.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

constexpr uint32_t kExpTag = 0x45585048, kFrmTag = 0x46524D48, kUnitTag = 0x554E5448;  // 'EXPH', 'FRMH', 'UNTH'
constexpr uint32_t kExpHeader = 0x54, kFrmHeader = 0x4C, kUnitHeader = 0x48, kBlockHeader = 0x14, kFrmState = 0x10;
constexpr uint32_t kZeroAllocated = 1;

uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }
uint32_t align_down(uint32_t v, uint32_t a) { return v & ~(a - 1); }
bool power_of_two(uint32_t a) { return a && !(a & (a - 1)); }

struct Block {
    uint32_t start = 0, end = 0;  // what it occupies, its header and any padding included
    uint32_t size = 0;            // what was asked for, rounded up to 4
    uint16_t group = 0;
    bool from_tail = false;
};

struct FrmState {
    uint32_t tag, head, tail, at;  // `at`: where the record sits in the heap
};

struct Heap {
    enum Kind { Exp, Frm, Unit } kind = Exp;
    uint32_t handle = 0, start = 0, end = 0;  // the data area [start, end)
    uint32_t flags = 0;
    // Expanded heaps.
    std::map<uint32_t, uint32_t> free;  // start -> end
    std::map<uint32_t, Block> used;     // payload address -> block
    uint16_t mode = 0, group = 0;
    // Frame heaps.
    uint32_t head = 0, tail = 0;
    std::vector<FrmState> states;
    // Unit heaps.
    uint32_t unit = 0;
    std::vector<uint32_t> free_units;  // a stack: the last freed is the next given
    uint32_t units = 0;
};

std::recursive_mutex g_heap_mutex;
std::map<uint32_t, Heap> g_heaps;  // by handle
uint32_t g_base[9] = {};           // MEMGetBaseHeapHandle: 0 MEM1, 1 MEM2, 8 the foreground bucket
Layout g_layout;

void write_header(const Heap& h, uint32_t tag) {
    std::memset(rt::guest_ptr(h.handle), 0, h.kind == Heap::Exp ? kExpHeader : h.kind == Heap::Frm ? kFrmHeader : kUnitHeader);
    rt::poke32(h.handle + 0x00, tag);
    rt::poke32(h.handle + 0x18, h.start);
    rt::poke32(h.handle + 0x1C, h.end);
    rt::poke32(h.handle + 0x30, h.flags);
}

Heap* heap_at(uint32_t handle) {
    const auto it = g_heaps.find(handle);
    return it == g_heaps.end() ? nullptr : &it->second;
}

Heap& heap_arg(rt::Cpu& c, uint32_t handle, Heap::Kind kind, const char* function) {
    Heap* h = heap_at(handle);
    if (!h || h->kind != kind) rt::fatal(&c, "%s on %08X, which isn't a heap of that kind", function, handle);
    return *h;
}

// A new heap's handle and data area, from the memory [start, start + size)
// it is made in; 0 if it doesn't fit.
uint32_t place(uint32_t start, uint32_t size, uint32_t header, uint32_t& data_start, uint32_t& data_end) {
    const uint32_t handle = align_up(start, 4);
    const uint64_t end = uint64_t{start} + size;
    if (handle + uint64_t{header} >= end) return 0;
    data_start = align_up(handle + header, 4);
    data_end = align_down(static_cast<uint32_t>(std::min<uint64_t>(end, 0xFFFFFFFFu)), 4);
    if (data_start >= data_end) return 0;
    for (const auto& [other, h] : g_heaps)
        if (handle < h.end && h.handle < data_end && !(h.handle <= handle && handle < h.end) && !(handle <= h.handle && h.end <= data_end))
            rt::fatal(nullptr, "a heap at %08X-%08X that overlaps heap %08X-%08X without containing it", handle, data_end, h.handle, h.end);
    return handle;
}

// ---------------------------------------------------------------- expanded heaps

uint32_t exp_create(uint32_t start, uint32_t size, uint32_t flags) {
    uint32_t data_start = 0, data_end = 0;
    const uint32_t handle = place(start, size, kExpHeader, data_start, data_end);
    if (!handle) return 0;
    Heap h;
    h.kind = Heap::Exp;
    h.handle = handle;
    h.start = data_start;
    h.end = data_end;
    h.flags = flags;
    h.free[data_start] = data_end;
    write_header(h, kExpTag);
    g_heaps[handle] = std::move(h);
    return handle;
}

// Where a block of `size` would go in the free range [lo, hi): its payload, or 0.
uint32_t fit(uint32_t lo, uint32_t hi, uint32_t size, int32_t align) {
    if (align >= 0) {
        const uint64_t payload = align_up(lo + kBlockHeader, static_cast<uint32_t>(align));
        return payload + size <= hi ? static_cast<uint32_t>(payload) : 0;
    }
    if (uint64_t{size} + kBlockHeader > hi - lo) return 0;
    const uint32_t payload = align_down(hi - size, static_cast<uint32_t>(-align));
    return payload >= lo + kBlockHeader ? payload : 0;
}

uint32_t exp_alloc(Heap& h, uint32_t size, int32_t align) {
    if (align == 0) align = 4;
    const uint32_t a = static_cast<uint32_t>(align < 0 ? -align : align);
    if (!power_of_two(a)) return 0;
    if (a < 4) align = align < 0 ? -4 : 4;
    size = align_up(std::max<uint32_t>(size, 1), 4);
    // From the head: the first range that fits, or (nearest-size mode) the
    // smallest. From the tail: the last that fits.
    auto chosen = h.free.end();
    uint32_t payload = 0;
    if (align > 0) {
        for (auto it = h.free.begin(); it != h.free.end(); ++it) {
            const uint32_t p = fit(it->first, it->second, size, align);
            if (!p) continue;
            if (chosen == h.free.end() || (h.mode == 1 && it->second - it->first < chosen->second - chosen->first)) {
                chosen = it;
                payload = p;
            }
            if (h.mode == 0) break;
        }
    } else {
        for (auto it = h.free.rbegin(); it != h.free.rend(); ++it) {
            if (const uint32_t p = fit(it->first, it->second, size, align)) {
                chosen = std::prev(it.base());
                payload = p;
                break;
            }
        }
    }
    if (chosen == h.free.end()) return 0;
    const uint32_t lo = chosen->first, hi = chosen->second;
    h.free.erase(chosen);
    Block b;
    b.size = size;
    b.group = h.group;
    b.from_tail = align < 0;
    if (align > 0) {
        b.start = lo;
        b.end = payload + size;
        if (hi - b.end <= kBlockHeader) b.end = hi;  // too small a remainder to be a block: give it away
        else h.free[b.end] = hi;
    } else {
        b.start = payload - kBlockHeader;
        b.end = hi;
        if (b.start - lo <= kBlockHeader) b.start = lo;
        else h.free[lo] = b.start;
    }
    h.used[payload] = b;
    if (h.flags & kZeroAllocated) std::memset(rt::guest_ptr(payload), 0, size);
    return payload;
}

void give_back(Heap& h, uint32_t lo, uint32_t hi) {
    auto next = h.free.lower_bound(lo);
    if (next != h.free.end() && next->first == hi) {
        hi = next->second;
        next = h.free.erase(next);
    }
    if (next != h.free.begin()) {
        auto prev = std::prev(next);
        if (prev->second == lo) {
            prev->second = hi;
            return;
        }
    }
    h.free[lo] = hi;
}

bool exp_free(Heap& h, uint32_t payload) {
    const auto it = h.used.find(payload);
    if (it == h.used.end()) return false;
    const Block b = it->second;
    h.used.erase(it);
    give_back(h, b.start, b.end);
    return true;
}

uint32_t exp_allocatable(const Heap& h, int32_t align) {
    if (align == 0) align = 4;
    const uint32_t a = std::max<uint32_t>(4, static_cast<uint32_t>(align < 0 ? -align : align));
    uint32_t best = 0;
    for (const auto& [lo, hi] : h.free) {
        const uint32_t payload = align_up(lo + kBlockHeader, a);
        if (payload < hi) best = std::max(best, align_down(hi - payload, 4));
    }
    return best;
}

// Takes [lo, hi) out of the heap's free memory, as a block in use: the
// program's own data, which the console's loader allocates from the default heap.
bool exp_reserve(Heap& h, uint32_t lo, uint32_t hi) {
    lo = align_down(lo, 4);
    hi = align_up(hi, 4);
    auto it = h.free.upper_bound(lo);
    if (it == h.free.begin()) return false;
    --it;
    if (it->first + kBlockHeader > lo || it->second < hi) return false;
    const uint32_t flo = it->first, fhi = it->second;
    h.free.erase(it);
    Block b;
    b.start = lo - kBlockHeader;
    b.end = hi;
    b.size = hi - lo;
    if (b.start - flo > kBlockHeader) h.free[flo] = b.start;
    else b.start = flo;
    if (fhi - hi > kBlockHeader) h.free[hi] = fhi;
    else b.end = fhi;
    h.used[lo] = b;
    return true;
}

// MEMHeapHandle MEMCreateExpHeapEx(void* start, uint32_t size, uint16_t flags)
void MEMCreateExpHeapEx(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    if (!rt::mapped(c.r[3], c.r[4])) rt::fatal(&c, "MEMCreateExpHeapEx over %08X+%X, which isn't all memory", c.r[3], c.r[4]);
    c.r[3] = exp_create(c.r[3], c.r[4], c.r[5] & 0xFFFF);
}
void MEMDestroyExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    heap_arg(c, c.r[3], Heap::Exp, "MEMDestroyExpHeap");
    g_heaps.erase(c.r[3]);
}
// void* MEMAllocFromExpHeapEx(MEMHeapHandle, uint32_t size, int32_t align)
void MEMAllocFromExpHeapEx(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = exp_alloc(heap_arg(c, c.r[3], Heap::Exp, "MEMAllocFromExpHeapEx"), c.r[4], static_cast<int32_t>(c.r[5]));
}
void MEMFreeToExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    if (c.r[4] == 0) return;
    if (!exp_free(heap_arg(c, c.r[3], Heap::Exp, "MEMFreeToExpHeap"), c.r[4]))
        rt::fatal(&c, "MEMFreeToExpHeap(%08X, %08X): not a block of that heap", c.r[3], c.r[4]);
}
void MEMGetAllocatableSizeForExpHeapEx(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = exp_allocatable(heap_arg(c, c.r[3], Heap::Exp, "MEMGetAllocatableSizeForExpHeapEx"), static_cast<int32_t>(c.r[4]));
}
// The free memory, less a block header for each free range.
void MEMGetTotalFreeSizeForExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    uint32_t total = 0;
    for (const auto& [lo, hi] : heap_arg(c, c.r[3], Heap::Exp, "MEMGetTotalFreeSizeForExpHeap").free)
        if (hi - lo > kBlockHeader) total += hi - lo - kBlockHeader;
    c.r[3] = total;
}
const Block& block_arg(rt::Cpu& c, Heap& h, uint32_t payload, const char* function) {
    const auto it = h.used.find(payload);
    if (it == h.used.end()) rt::fatal(&c, "%s(%08X): not a block of heap %08X", function, payload, h.handle);
    return it->second;
}
// The heap a block belongs to: the innermost expanded heap holding it.
Heap& heap_of_block(rt::Cpu& c, uint32_t payload, const char* function) {
    Heap* found = nullptr;
    for (auto& [handle, h] : g_heaps)
        if (h.kind == Heap::Exp && h.used.contains(payload) && (!found || h.start >= found->start)) found = &h;
    if (!found) rt::fatal(&c, "%s(%08X): not a block of any expanded heap", function, payload);
    return *found;
}
void MEMGetSizeForMBlockExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = block_arg(c, heap_of_block(c, c.r[3], "MEMGetSizeForMBlockExpHeap"), c.r[3], "MEMGetSizeForMBlockExpHeap").size;
}
void MEMGetGroupIDForMBlockExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = block_arg(c, heap_of_block(c, c.r[3], "MEMGetGroupIDForMBlockExpHeap"), c.r[3], "MEMGetGroupIDForMBlockExpHeap").group;
}
void MEMGetAllocDirForMBlockExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = block_arg(c, heap_of_block(c, c.r[3], "MEMGetAllocDirForMBlockExpHeap"), c.r[3], "MEMGetAllocDirForMBlockExpHeap").from_tail;
}
// uint32_t MEMResizeForMBlockExpHeap(MEMHeapHandle, void* block, uint32_t size): the new size, or 0.
void MEMResizeForMBlockExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Exp, "MEMResizeForMBlockExpHeap");
    const uint32_t payload = c.r[4];
    const uint32_t size = align_up(std::max<uint32_t>(c.r[5], 1), 4);
    const auto it = h.used.find(payload);
    if (it == h.used.end()) rt::fatal(&c, "MEMResizeForMBlockExpHeap(%08X): not a block of heap %08X", payload, h.handle);
    Block& b = it->second;
    const uint32_t old_end = b.end;
    if (size <= b.end - payload) {  // shrinking, or growing into its own slack
        const uint32_t new_end = payload + size;
        if (old_end - new_end > kBlockHeader) {
            b.end = new_end;
            give_back(h, new_end, old_end);
        }
        b.size = size;
        c.r[3] = size;
        return;
    }
    const auto next = h.free.find(b.end);
    if (next == h.free.end() || payload + uint64_t{size} > next->second) {
        c.r[3] = 0;
        return;
    }
    const uint32_t free_end = next->second;
    h.free.erase(next);
    b.end = payload + size;
    if (free_end - b.end > kBlockHeader) h.free[b.end] = free_end;
    else b.end = free_end;
    if (h.flags & kZeroAllocated) std::memset(rt::guest_ptr(payload + b.size), 0, size - b.size);
    b.size = size;
    c.r[3] = size;
}
void MEMSetAllocModeForExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Exp, "MEMSetAllocModeForExpHeap");
    const uint32_t old = h.mode;
    h.mode = static_cast<uint16_t>(c.r[4] & 1);
    c.r[3] = old;
}
void MEMGetAllocModeForExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = heap_arg(c, c.r[3], Heap::Exp, "MEMGetAllocModeForExpHeap").mode;
}
void MEMSetGroupIDForExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Exp, "MEMSetGroupIDForExpHeap");
    const uint32_t old = h.group;
    h.group = static_cast<uint16_t>(c.r[4]);
    rt::poke16(h.handle + 0x50, h.group);
    c.r[3] = old;
}
void MEMGetGroupIDForExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = heap_arg(c, c.r[3], Heap::Exp, "MEMGetGroupIDForExpHeap").group;
}
// uint32_t MEMAdjustExpHeap(MEMHeapHandle): gives the free memory at its end
// back, and returns the heap's new size (from its handle).
void MEMAdjustExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Exp, "MEMAdjustExpHeap");
    if (!h.free.empty() && h.free.rbegin()->second == h.end) {
        h.end = h.free.rbegin()->first;
        h.free.erase(std::prev(h.free.end()));
        rt::poke32(h.handle + 0x1C, h.end);
    }
    c.r[3] = h.end - h.handle;
}
// void MEMVisitAllocatedForExpHeap(MEMHeapHandle, visitor(block, heap, param), param)
void MEMVisitAllocatedForExpHeap(rt::Cpu& c) {
    std::vector<uint32_t> blocks;
    const uint32_t handle = c.r[3], visitor = c.r[4], param = c.r[5];
    {
        const std::lock_guard lock(g_heap_mutex);
        for (const auto& [payload, b] : heap_arg(c, handle, Heap::Exp, "MEMVisitAllocatedForExpHeap").used) blocks.push_back(payload);
    }
    for (const uint32_t payload : blocks) {
        c.r[3] = payload;
        c.r[4] = handle;
        c.r[5] = param;
        rt::call(c, visitor);
    }
}
// BOOL MEMCheckExpHeap(MEMHeapHandle, flags): the native heap is consistent by construction.
void MEMCheckExpHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    heap_arg(c, c.r[3], Heap::Exp, "MEMCheckExpHeap");
    c.r[3] = 1;
}

// ---------------------------------------------------------------- frame heaps

uint32_t frm_create(uint32_t start, uint32_t size, uint32_t flags) {
    uint32_t data_start = 0, data_end = 0;
    const uint32_t handle = place(start, size, kFrmHeader, data_start, data_end);
    if (!handle) return 0;
    Heap h;
    h.kind = Heap::Frm;
    h.handle = handle;
    h.start = h.head = data_start;
    h.end = h.tail = data_end;
    h.flags = flags;
    write_header(h, kFrmTag);
    rt::poke32(handle + 0x40, h.head);
    rt::poke32(handle + 0x44, h.tail);
    g_heaps[handle] = std::move(h);
    return handle;
}

void frm_put(const Heap& h) {
    rt::poke32(h.handle + 0x40, h.head);
    rt::poke32(h.handle + 0x44, h.tail);
    rt::poke32(h.handle + 0x48, h.states.empty() ? 0 : h.states.back().at);
}

uint32_t frm_alloc(Heap& h, uint32_t size, int32_t align) {
    if (align == 0) align = 4;
    const uint32_t a = std::max<uint32_t>(4, static_cast<uint32_t>(align < 0 ? -align : align));
    if (!power_of_two(a)) return 0;
    size = align_up(std::max<uint32_t>(size, 1), 4);
    uint32_t p;
    if (align > 0) {
        p = align_up(h.head, a);
        if (uint64_t{p} + size > h.tail) return 0;
        h.head = p + size;
    } else {
        if (size > h.tail - h.head) return 0;
        p = align_down(h.tail - size, a);
        if (p < h.head) return 0;
        h.tail = p;
    }
    if (h.flags & kZeroAllocated) std::memset(rt::guest_ptr(p), 0, size);
    frm_put(h);
    return p;
}

void MEMCreateFrmHeapEx(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    if (!rt::mapped(c.r[3], c.r[4])) rt::fatal(&c, "MEMCreateFrmHeapEx over %08X+%X, which isn't all memory", c.r[3], c.r[4]);
    c.r[3] = frm_create(c.r[3], c.r[4], c.r[5] & 0xFFFF);
}
void MEMDestroyFrmHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    heap_arg(c, c.r[3], Heap::Frm, "MEMDestroyFrmHeap");
    g_heaps.erase(c.r[3]);
}
void MEMAllocFromFrmHeapEx(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = frm_alloc(heap_arg(c, c.r[3], Heap::Frm, "MEMAllocFromFrmHeapEx"), c.r[4], static_cast<int32_t>(c.r[5]));
}
// void MEMFreeToFrmHeap(MEMHeapHandle, MEMFrmHeapFreeMode): 1 the head, 2 the tail, 3 both.
void MEMFreeToFrmHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Frm, "MEMFreeToFrmHeap");
    if (c.r[4] & 1) h.head = h.start;
    if (c.r[4] & 2) h.tail = h.end;
    // A state recorded in memory now free is gone.
    std::erase_if(h.states, [&](const FrmState& s) { return s.at >= h.head && s.at < h.tail; });
    frm_put(h);
}
// BOOL MEMRecordStateForFrmHeap(MEMHeapHandle, uint32_t tag): the record takes
// 16 bytes from the head, as on the console.
void MEMRecordStateForFrmHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Frm, "MEMRecordStateForFrmHeap");
    const uint32_t at = frm_alloc(h, kFrmState, 4);
    if (!at) {
        c.r[3] = 0;
        return;
    }
    // The state recorded is the heap's after the record itself: freeing back
    // to it keeps the record's 16 bytes (until the whole head is freed).
    const uint32_t head = h.head, tail = h.tail;
    h.states.push_back({c.r[4], head, tail, at});
    rt::poke32(at, c.r[4]);
    rt::poke32(at + 4, head);
    rt::poke32(at + 8, tail);
    rt::poke32(at + 12, h.states.size() > 1 ? h.states[h.states.size() - 2].at : 0);
    frm_put(h);
    c.r[3] = 1;
}
// BOOL MEMFreeByStateToFrmHeap(MEMHeapHandle, uint32_t tag): back to the state
// recorded with that tag (0: the latest), and that record is gone.
void MEMFreeByStateToFrmHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Frm, "MEMFreeByStateToFrmHeap");
    auto it = h.states.end();
    for (auto s = h.states.rbegin(); s != h.states.rend(); ++s) {
        if (c.r[4] == 0 || s->tag == c.r[4]) {
            it = std::prev(s.base());
            break;
        }
    }
    if (it == h.states.end()) {
        c.r[3] = 0;
        return;
    }
    h.head = it->head;
    h.tail = it->tail;
    h.states.erase(it, h.states.end());
    frm_put(h);
    c.r[3] = 1;
}
void MEMGetAllocatableSizeForFrmHeapEx(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    const Heap& h = heap_arg(c, c.r[3], Heap::Frm, "MEMGetAllocatableSizeForFrmHeapEx");
    const int32_t align = static_cast<int32_t>(c.r[4]);
    const uint32_t a = std::max<uint32_t>(4, static_cast<uint32_t>(align < 0 ? -align : align));
    const uint32_t p = align_up(h.head, a);
    c.r[3] = p < h.tail ? align_down(h.tail - p, 4) : 0;
}
// uint32_t MEMAdjustFrmHeap(MEMHeapHandle): the heap ends at its head (only
// if nothing is allocated from the tail); returns its new size.
void MEMAdjustFrmHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Frm, "MEMAdjustFrmHeap");
    if (h.tail != h.end) {
        c.r[3] = 0;
        return;
    }
    h.end = h.tail = h.head;
    rt::poke32(h.handle + 0x1C, h.end);
    frm_put(h);
    c.r[3] = h.end - h.handle;
}
// uint32_t MEMResizeForMBlockFrmHeap(MEMHeapHandle, void* block, uint32_t size):
// only the last block from the head can change size.
void MEMResizeForMBlockFrmHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Frm, "MEMResizeForMBlockFrmHeap");
    const uint32_t p = c.r[4], size = align_up(std::max<uint32_t>(c.r[5], 1), 4);
    if (p < h.start || p >= h.head || uint64_t{p} + size > h.tail) {
        c.r[3] = 0;
        return;
    }
    h.head = p + size;
    frm_put(h);
    c.r[3] = size;
}

// ---------------------------------------------------------------- unit heaps

// MEMHeapHandle MEMCreateUnitHeapEx(void* start, uint32_t size, uint32_t unit, int32_t align, uint16_t flags)
void MEMCreateUnitHeapEx(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    const uint32_t start = c.r[3], size = c.r[4];
    const uint32_t align = std::max<uint32_t>(4, c.r[6]);
    if (!power_of_two(align)) {
        c.r[3] = 0;
        return;
    }
    if (!rt::mapped(start, size)) rt::fatal(&c, "MEMCreateUnitHeapEx over %08X+%X, which isn't all memory", start, size);
    uint32_t data_start = 0, data_end = 0;
    const uint32_t handle = place(start, size, kUnitHeader, data_start, data_end);
    const uint32_t unit = align_up(std::max<uint32_t>(c.r[5], 4), align);
    if (!handle) {
        c.r[3] = 0;
        return;
    }
    Heap h;
    h.kind = Heap::Unit;
    h.handle = handle;
    h.start = align_up(data_start, align);
    h.end = data_end;
    h.flags = c.r[7] & 0xFFFF;
    h.unit = unit;
    h.units = h.start < h.end ? (h.end - h.start) / unit : 0;
    for (uint32_t i = h.units; i-- > 0;) h.free_units.push_back(h.start + i * unit);
    write_header(h, kUnitTag);
    rt::poke32(handle + 0x44, unit);
    g_heaps[handle] = std::move(h);
    c.r[3] = handle;
}
void MEMDestroyUnitHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    heap_arg(c, c.r[3], Heap::Unit, "MEMDestroyUnitHeap");
    g_heaps.erase(c.r[3]);
}
void MEMAllocFromUnitHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Unit, "MEMAllocFromUnitHeap");
    if (h.free_units.empty()) {
        c.r[3] = 0;
        return;
    }
    const uint32_t p = h.free_units.back();
    h.free_units.pop_back();
    if (h.flags & kZeroAllocated) std::memset(rt::guest_ptr(p), 0, h.unit);
    c.r[3] = p;
}
void MEMFreeToUnitHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    Heap& h = heap_arg(c, c.r[3], Heap::Unit, "MEMFreeToUnitHeap");
    const uint32_t p = c.r[4];
    if (p == 0) return;
    if (p < h.start || p >= h.start + h.units * h.unit || (p - h.start) % h.unit)
        rt::fatal(&c, "MEMFreeToUnitHeap(%08X, %08X): not a unit of that heap", h.handle, p);
    h.free_units.push_back(p);
}
void MEMCountFreeBlockForUnitHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = static_cast<uint32_t>(heap_arg(c, c.r[3], Heap::Unit, "MEMCountFreeBlockForUnitHeap").free_units.size());
}
// uint32_t MEMCalcHeapSizeForUnitHeap(uint32_t unit, uint32_t count, int32_t align):
// the memory a unit heap of `count` units needs, its header and alignment included.
void MEMCalcHeapSizeForUnitHeap(rt::Cpu& c) {
    const uint32_t align = std::max<uint32_t>(4, c.r[5]);
    const uint32_t unit = align_up(std::max<uint32_t>(c.r[3], 4), align);
    c.r[3] = kUnitHeader + (align - 4) + unit * c.r[4];
}

// ---------------------------------------------------------------- any heap

void MEMGetBaseHeapHandle(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = c.r[3] < std::size(g_base) ? g_base[c.r[3]] : 0;
}
void MEMSetBaseHeapHandle(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    if (c.r[3] >= std::size(g_base)) rt::fatal(&c, "MEMSetBaseHeapHandle(%u): no such arena", c.r[3]);
    const uint32_t old = g_base[c.r[3]];
    g_base[c.r[3]] = c.r[4];
    c.r[3] = old;
}
// MEMBaseHeapType MEMGetArena(MEMHeapHandle): which base heap it is (9 if none).
void MEMGetArena(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    uint32_t arena = 9;
    for (uint32_t i = 0; i < std::size(g_base); ++i)
        if (g_base[i] && g_base[i] == c.r[3]) arena = i;
    c.r[3] = arena;
}
// The innermost heap whose data area holds the address (0 if none).
uint32_t contain(uint32_t a) {
    const Heap* found = nullptr;
    for (const auto& [handle, h] : g_heaps)
        if (a >= h.start && a < h.end && (!found || h.start >= found->start)) found = &h;
    return found ? found->handle : 0;
}
void MEMFindContainHeap(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = contain(c.r[3]);
}

// The default heap's functions, as the variables MEMAllocFromDefaultHeap,
// MEMAllocFromDefaultHeapEx and MEMFreeToDefaultHeap hold them: on MEM2's
// base heap, which must be an expanded heap.
Heap& default_heap(rt::Cpu& c) {
    Heap* h = heap_at(g_base[1]);
    if (!h || h->kind != Heap::Exp) rt::fatal(&c, "the default heap (MEM2's base heap, %08X) isn't an expanded heap", g_base[1]);
    return *h;
}
void default_alloc(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = exp_alloc(default_heap(c), c.r[3], 4);
}
void default_alloc_ex(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = exp_alloc(default_heap(c), c.r[3], static_cast<int32_t>(c.r[4]));
}
void default_free(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    if (c.r[3] && !exp_free(default_heap(c), c.r[3])) rt::fatal(&c, "MEMFreeToDefaultHeap(%08X): not a block of the default heap", c.r[3]);
}

// The system's own allocator (OSAllocFromSystem): an expanded heap of the runtime's.
uint32_t g_system_heap = 0;
void OSAllocFromSystem(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    c.r[3] = exp_alloc(*heap_at(g_system_heap), c.r[3], static_cast<int32_t>(c.r[4]));
}
void OSFreeToSystem(rt::Cpu& c) {
    const std::lock_guard lock(g_heap_mutex);
    if (c.r[3] && !exp_free(*heap_at(g_system_heap), c.r[3])) rt::fatal(&c, "OSFreeToSystem(%08X): not a block it gave", c.r[3]);
}

// ---------------------------------------------------------------- the address map

// BOOL OSGetMemBound(OSMemoryType, uint32_t* start, uint32_t* size): 1 MEM1, 2 MEM2.
void OSGetMemBound(rt::Cpu& c) {
    uint32_t start = 0, size = 0;
    if (c.r[3] == 1) start = g_layout.mem1, size = g_layout.mem1_size;
    else if (c.r[3] == 2) start = g_layout.mem2, size = g_layout.mem2_size;
    else rt::fatal(&c, "OSGetMemBound(%u): no such memory", c.r[3]);
    if (c.r[4]) rt::poke32(c.r[4], start);
    if (c.r[5]) rt::poke32(c.r[5], size);
    c.r[3] = 0;  // 0: success
}
// BOOL OSGetForegroundBucket(uint32_t* start, uint32_t* size), and its free area.
void OSGetForegroundBucket(rt::Cpu& c) {
    if (c.r[3]) rt::poke32(c.r[3], g_layout.foreground);
    if (c.r[4]) rt::poke32(c.r[4], g_layout.foreground_size);
    c.r[3] = 1;
}
void OSGetForegroundBucketFreeArea(rt::Cpu& c) { OSGetForegroundBucket(c); }

void OSBlockMove(rt::Cpu& c) {
    if (c.r[5] && (!rt::mapped(c.r[3], c.r[5]) || !rt::mapped(c.r[4], c.r[5])))
        rt::fatal(&c, "OSBlockMove(%08X, %08X, %X) outside memory", c.r[3], c.r[4], c.r[5]);
    std::memmove(rt::guest_ptr(c.r[3]), rt::guest_ptr(c.r[4]), c.r[5]);
}
void OSBlockSet(rt::Cpu& c) {
    if (c.r[5] && !rt::mapped(c.r[3], c.r[5])) rt::fatal(&c, "OSBlockSet(%08X, %X) outside memory", c.r[3], c.r[5]);
    std::memset(rt::guest_ptr(c.r[3]), static_cast<int>(c.r[4] & 0xFF), c.r[5]);
}
// memcpy, memmove, memset as coreinit exports them: the destination back in r3.
void memcpy_(rt::Cpu& c) {
    const uint32_t d = c.r[3];
    OSBlockMove(c);
    c.r[3] = d;
}
void memset_(rt::Cpu& c) {
    const uint32_t d = c.r[3];
    OSBlockSet(c);
    c.r[3] = d;
}

// The caches: the host's memory is coherent, and whatever the runtime does for
// the GPU reads and writes the guest's memory itself, so storing, flushing and
// invalidating change nothing a program can see. Zeroing a range does.
void cache_nop(rt::Cpu&) {}
void DCZeroRange(rt::Cpu& c) {
    const uint32_t lo = c.r[3] & ~31u, hi = (c.r[3] + c.r[4] + 31) & ~31u;
    if (hi > lo) {
        if (!rt::mapped(lo, hi - lo)) rt::fatal(&c, "DCZeroRange(%08X, %X) outside memory", c.r[3], c.r[4]);
        std::memset(rt::guest_ptr(lo), 0, hi - lo);
    }
}
// BOOL OSIsAddressValid(uint32_t)
void OSIsAddressValid(rt::Cpu& c) { c.r[3] = rt::mapped(c.r[3], 1); }

const rt::NativeEntry kMemory[] = {
    {"coreinit", "MEMCreateExpHeapEx", MEMCreateExpHeapEx},
    {"coreinit", "MEMDestroyExpHeap", MEMDestroyExpHeap},
    {"coreinit", "MEMAllocFromExpHeapEx", MEMAllocFromExpHeapEx},
    {"coreinit", "MEMFreeToExpHeap", MEMFreeToExpHeap},
    {"coreinit", "MEMGetAllocatableSizeForExpHeapEx", MEMGetAllocatableSizeForExpHeapEx},
    {"coreinit", "MEMGetTotalFreeSizeForExpHeap", MEMGetTotalFreeSizeForExpHeap},
    {"coreinit", "MEMGetSizeForMBlockExpHeap", MEMGetSizeForMBlockExpHeap},
    {"coreinit", "MEMGetGroupIDForMBlockExpHeap", MEMGetGroupIDForMBlockExpHeap},
    {"coreinit", "MEMGetAllocDirForMBlockExpHeap", MEMGetAllocDirForMBlockExpHeap},
    {"coreinit", "MEMResizeForMBlockExpHeap", MEMResizeForMBlockExpHeap},
    {"coreinit", "MEMSetAllocModeForExpHeap", MEMSetAllocModeForExpHeap},
    {"coreinit", "MEMGetAllocModeForExpHeap", MEMGetAllocModeForExpHeap},
    {"coreinit", "MEMSetGroupIDForExpHeap", MEMSetGroupIDForExpHeap},
    {"coreinit", "MEMGetGroupIDForExpHeap", MEMGetGroupIDForExpHeap},
    {"coreinit", "MEMAdjustExpHeap", MEMAdjustExpHeap},
    {"coreinit", "MEMVisitAllocatedForExpHeap", MEMVisitAllocatedForExpHeap},
    {"coreinit", "MEMCheckExpHeap", MEMCheckExpHeap},
    {"coreinit", "MEMCreateFrmHeapEx", MEMCreateFrmHeapEx},
    {"coreinit", "MEMDestroyFrmHeap", MEMDestroyFrmHeap},
    {"coreinit", "MEMAllocFromFrmHeapEx", MEMAllocFromFrmHeapEx},
    {"coreinit", "MEMFreeToFrmHeap", MEMFreeToFrmHeap},
    {"coreinit", "MEMRecordStateForFrmHeap", MEMRecordStateForFrmHeap},
    {"coreinit", "MEMFreeByStateToFrmHeap", MEMFreeByStateToFrmHeap},
    {"coreinit", "MEMGetAllocatableSizeForFrmHeapEx", MEMGetAllocatableSizeForFrmHeapEx},
    {"coreinit", "MEMAdjustFrmHeap", MEMAdjustFrmHeap},
    {"coreinit", "MEMResizeForMBlockFrmHeap", MEMResizeForMBlockFrmHeap},
    {"coreinit", "MEMCreateUnitHeapEx", MEMCreateUnitHeapEx},
    {"coreinit", "MEMDestroyUnitHeap", MEMDestroyUnitHeap},
    {"coreinit", "MEMAllocFromUnitHeap", MEMAllocFromUnitHeap},
    {"coreinit", "MEMFreeToUnitHeap", MEMFreeToUnitHeap},
    {"coreinit", "MEMCountFreeBlockForUnitHeap", MEMCountFreeBlockForUnitHeap},
    {"coreinit", "MEMCalcHeapSizeForUnitHeap", MEMCalcHeapSizeForUnitHeap},
    {"coreinit", "MEMGetBaseHeapHandle", MEMGetBaseHeapHandle},
    {"coreinit", "MEMSetBaseHeapHandle", MEMSetBaseHeapHandle},
    {"coreinit", "MEMGetArena", MEMGetArena},
    {"coreinit", "MEMFindContainHeap", MEMFindContainHeap},
    {"coreinit", "OSAllocFromSystem", OSAllocFromSystem},
    {"coreinit", "OSFreeToSystem", OSFreeToSystem},
    {"coreinit", "OSGetMemBound", OSGetMemBound},
    {"coreinit", "OSGetForegroundBucket", OSGetForegroundBucket},
    {"coreinit", "OSGetForegroundBucketFreeArea", OSGetForegroundBucketFreeArea},
    {"coreinit", "OSBlockMove", OSBlockMove},
    {"coreinit", "OSBlockSet", OSBlockSet},
    {"coreinit", "memcpy", memcpy_},
    {"coreinit", "memmove", memcpy_},
    {"coreinit", "memset", memset_},
    {"coreinit", "DCFlushRange", cache_nop},
    {"coreinit", "DCFlushRangeNoSync", cache_nop},
    {"coreinit", "DCStoreRange", cache_nop},
    {"coreinit", "DCStoreRangeNoSync", cache_nop},
    {"coreinit", "DCInvalidateRange", cache_nop},
    {"coreinit", "ICInvalidateRange", cache_nop},
    {"coreinit", "DCZeroRange", DCZeroRange},
    {"coreinit", "OSMemoryBarrier", cache_nop},
    {"coreinit", "OSIsAddressValid", OSIsAddressValid},
};

}  // namespace

void init_memory(const Layout& layout) {
    g_layout = layout;
    rt::map(layout.mem2, layout.mem2_size);
    rt::map(layout.mem1, layout.mem1_size);
    rt::map(layout.foreground, layout.foreground_size);
    const std::lock_guard lock(g_heap_mutex);
    const uint32_t sys = kernel::system_alloc(layout.system_heap_size, 64);
    g_system_heap = exp_create(sys, layout.system_heap_size, 0);
}

void create_default_heaps() {
    const std::lock_guard lock(g_heap_mutex);
    g_base[1] = exp_create(g_layout.mem2, g_layout.mem2_size, 0);
    g_base[0] = frm_create(g_layout.mem1, g_layout.mem1_size, 0);
    g_base[8] = frm_create(g_layout.foreground, g_layout.foreground_size, 0);
}

void set_base_heaps(uint32_t mem1, uint32_t foreground, uint32_t mem2) {
    const std::lock_guard lock(g_heap_mutex);
    g_base[0] = mem1;
    g_base[8] = foreground;
    g_base[1] = mem2;
}

void reserve_program_data(uint32_t lo, uint32_t hi) {
    const std::lock_guard lock(g_heap_mutex);
    const uint32_t handle = contain(lo);
    Heap* h = heap_at(handle);
    if (!h) return;  // outside every heap: nothing to keep it from
    if (h->kind != Heap::Exp || !exp_reserve(*h, lo, hi))
        rt::fatal(nullptr, "the program's data (%08X-%08X) can't be kept out of heap %08X", lo, hi, handle);
}

void provide_memory() {
    rt::provide(kMemory);
    // The default heap's functions are variables of coreinit's: their values,
    // where the program imports them.
    rt::provide_data_u32("coreinit", "MEMAllocFromDefaultHeap", rt::native_address(default_alloc, "MEMAllocFromDefaultHeap"));
    rt::provide_data_u32("coreinit", "MEMAllocFromDefaultHeapEx", rt::native_address(default_alloc_ex, "MEMAllocFromDefaultHeapEx"));
    rt::provide_data_u32("coreinit", "MEMFreeToDefaultHeap", rt::native_address(default_free, "MEMFreeToDefaultHeap"));
}

uint32_t base_heap(uint32_t arena) {
    const std::lock_guard lock(g_heap_mutex);
    return arena < std::size(g_base) ? g_base[arena] : 0;
}

}  // namespace windwaker
