// Widescreen beyond 16:9 (widescreen.cpp): the game told its television is
// wider, before it starts.
#pragma once

#include <cstdint>

namespace windwaker {

// For the build `program_sha256` names (the EU release): the game's full
// render size made aspect x 1080 wide and its three 16:9 aspect ratios made
// `aspect`, in guest memory, before the program runs (it reads them at start).
// Anything at 16:9 or narrower, or another build, leaves the game as it is.
// Returns the aspect the game was given (16:9 if left).
float install_widescreen(const char* program_sha256, float aspect);

// MEM1's size for the build `program_sha256` names: 64 MB for the EU release,
// whose render targets' pool is patched to that size (recomp/src/patches.cpp)
// so wider targets fit; 0 (the console's 32 MB) for anything else.
uint32_t mem1_size(const char* program_sha256);

}  // namespace windwaker
