// Changes made to the game's own code before it is analysed and lifted:
// one instruction word for another, each for a build the executable's
// SHA-256 names, each checked against the word it replaces (a mismatch
// stops the tools, naming it). Only where the owner chose a behaviour the
// game doesn't offer (docs/runtime.md, "Patches").
#pragma once

#include <cstdint>

namespace qilin {

class Image;

struct Patch {
    uint32_t address, expect, value;
    const char* why;
};

// Applies the patches for the image's build (none for a build without
// any); throws std::runtime_error naming a patch whose word isn't the one expected.
// Returns how many were applied.
int apply_patches(Image& image);

}  // namespace qilin
