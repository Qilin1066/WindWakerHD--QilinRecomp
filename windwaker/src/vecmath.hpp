// The game's matrix library, natively (vecmath.cpp): the lifted functions
// replaced where a native version gives the same results.
#pragma once

namespace windwaker {

// After the program is loaded, before it runs: the replacements, if the
// program is the build they were written for and its code uses the host's
// floating point (QILIN_FAST_FP: the replacements give its results, bit for
// bit). QILIN_NATIVE_MATH=0 leaves the lifted code; QILIN_NATIVE_MATH=check
// runs both and logs where they differ.
void install_native_math(const char* program_sha256, bool fast_fp);

}  // namespace windwaker
