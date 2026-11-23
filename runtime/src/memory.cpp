#include "qilin/rt/memory.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX  // MinGW defines it already
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace qilin::rt {

namespace {
constexpr uint64_t kSpace = uint64_t{1} << 32;
}

GuestMemory::~GuestMemory() {
    if (!base_) return;
#if defined(_WIN32)
    VirtualFree(base_, 0, MEM_RELEASE);
#else
    munmap(base_, kSpace);
#endif
}

bool GuestMemory::reserve() {
    if (base_) return true;
#if defined(_WIN32)
    // With the writes to it tracked (take_written_pages), if Windows allows.
    void* p = VirtualAlloc(nullptr, kSpace, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
    watched_ = p != nullptr;
    if (!p) p = VirtualAlloc(nullptr, kSpace, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) return false;
#else
    void* p = mmap(nullptr, kSpace, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return false;
#endif
    base_ = static_cast<uint8_t*>(p);
    return true;
}

bool GuestMemory::commit(uint32_t address, uint32_t size) {
    if (!base_ || size == 0 || uint64_t{address} + size > kSpace) return false;
#if defined(_WIN32)
    return VirtualAlloc(base_ + address, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    // mprotect needs page-aligned bounds.
    const uint64_t page = 4096, lo = address & ~(page - 1), hi = (uint64_t{address} + size + page - 1) & ~(page - 1);
    return mprotect(base_ + lo, hi - lo, PROT_READ | PROT_WRITE) == 0;
#endif
}

bool GuestMemory::take_written_pages(std::vector<uint32_t>& pages, uint32_t lo, uint32_t hi) {
    pages.clear();
#if defined(_WIN32)
    if (!base_ || !watched_) return false;
    if (hi <= lo) return true;
    std::vector<PVOID> at(65536);
    uint8_t* const end = base_ + (uint64_t(hi) + 4095) / 4096 * 4096;
    for (uint8_t* from = base_ + (lo & ~4095u);;) {
        ULONG_PTR count = at.size();
        DWORD granularity = 0;
        const uint64_t left = uint64_t(end - from);
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, from, SIZE_T(left), at.data(), &count, &granularity) != 0) return false;
        for (ULONG_PTR i = 0; i < count; ++i) pages.push_back(uint32_t(static_cast<uint8_t*>(at[i]) - base_));
        if (count < at.size()) return true;
        from = static_cast<uint8_t*>(at[count - 1]) + granularity;  // more than fitted: on from the last
    }
#else
    (void)lo, (void)hi;
    return false;
#endif
}

}  // namespace qilin::rt
