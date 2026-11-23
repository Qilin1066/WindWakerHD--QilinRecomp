// The true unlocked frame rate: overrides of the game's own functions
// (frame_rate.cpp, docs/frame-loop.md).
#pragma once

namespace windwaker {

// After the program is loaded, before it runs: the overrides, if the
// program is the build they were written for.
void install_frame_rate(const char* program_sha256);

}  // namespace windwaker
