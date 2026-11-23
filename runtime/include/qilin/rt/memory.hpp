// The guest's 32-bit address space, reserved flat in the host's 64-bit one:
// guest address a is host address base() + a. Only committed ranges (MEM1,
// MEM2, and in tests a scratch window) are backed; touching anything else
// faults, which is how the runtime fails loudly on a stray access.
//
// Runtime code: no std::format here (macOS 10.15, see CMakeLists.txt).
#pragma once

#include <cstdint>
#include <vector>

namespace qilin::rt {

class GuestMemory {
public:
    GuestMemory() = default;
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    bool reserve();                                // 4 GB of address space, nothing backed
    bool commit(uint32_t address, uint32_t size);  // back a range with zeroed, writable memory
    uint8_t* base() const { return base_; }

    // The guest pages (4 KB, by address) from `lo` to `hi` written since the
    // last call that covered them, found by the host's own tracking (Windows:
    // write watching; the time it takes goes by the range). False if the
    // host can't tell (then nothing is known of what was written).
    bool take_written_pages(std::vector<uint32_t>& pages, uint32_t lo = 0, uint32_t hi = 0xFFFFFFFFu);

private:
    uint8_t* base_ = nullptr;
    [[maybe_unused]] bool watched_ = false;  // the reservation tracks writes (Windows)
};

}  // namespace qilin::rt
