// The address map a program sees, and the heaps (memory.cpp).
#pragma once

#include <cstdint>

namespace windwaker {

// Where things are. MEM2 is the program's own memory: its data and the
// default heap. MEM1 is the 32 MB of fast memory beside the GPU, the
// foreground bucket 40 MB the system lends the program in the foreground.
struct Layout {
    uint32_t mem2 = 0, mem2_size = 0;
    uint32_t mem1 = 0xF4000000u, mem1_size = 32u << 20;  // the game's build: 64 (widescreen.hpp's mem1_size)
    uint32_t foreground = 0xE0000000u, foreground_size = 40u << 20;
    uint32_t system_heap_size = 4u << 20;  // OSAllocFromSystem's, in the runtime's own memory
};

// Backs the memory and makes the system's own heap.
void init_memory(const Layout& layout);
// The heaps Cafe OS makes for a program that doesn't make its own: an
// expanded heap over MEM2, frame heaps over MEM1 and the foreground bucket.
void create_default_heaps();
// The heaps a program's __preinit_user made instead.
void set_base_heaps(uint32_t mem1, uint32_t foreground, uint32_t mem2);
// Keeps the program's data out of the heap that holds it, as the console's
// loader does (it allocates the data from the default heap).
void reserve_program_data(uint32_t lo, uint32_t hi);
uint32_t base_heap(uint32_t arena);  // 0 MEM1, 1 MEM2, 8 the foreground bucket

}  // namespace windwaker
