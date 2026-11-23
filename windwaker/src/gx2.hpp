// GX2's recorded work, for the renderer (renderer.cpp, with the window).
//
// gx2.cpp records each drawing call as a Command: its name and arguments as
// the game passed them, and, for the calls that copy values on the console
// (the uniform registers), those values as they were at the call. At each
// GX2SwapScanBuffers the frame's commands go to the renderer, on the
// program's thread: guest memory (buffers, textures, shader structures)
// is read then, as the console's GPU reads it while the program waits for
// the swap.
#pragma once

#include <cstdint>
#include <vector>

namespace windwaker::gx2 {

struct Command {
    const char* name;      // the GX2 function's name (a string literal: compare by content)
    uint32_t r[8];         // r3-r10
    double f[8];           // f1-f8
    uint32_t stack[5];     // integer arguments 9-13, from the caller's stack (the calls that take them)
    // Copied at the call, as the console's GX2 encodes them into its
    // command buffer then (a structure may be on the program's stack):
    // GX2Set*UniformReg's values, then the structures the call was given
    // (colour and depth buffers, surfaces, textures, samplers, shaders),
    // word by word as read from guest memory. Kept in the frame's words (or
    // a display list's), from data_at: one buffer for the frame, not one
    // for each of its thousands of commands. `data` points there once the
    // frame is handed over.
    uint32_t data_at = 0, data_size = 0;
    const uint32_t* data = nullptr;
    static constexpr uint32_t kNone = ~0u;
    uint32_t structs[2] = {kNone, kNone};  // where in `data` each structure starts (kNone: none passed)

    // Word `offset` (bytes, a multiple of 4) of structure `which`.
    uint32_t word(int which, uint32_t offset) const { return data[structs[which] + offset / 4]; }
    bool has(int which) const { return structs[which] != kNone; }
};

struct Frame {
    std::vector<Command> commands;
    std::vector<uint32_t> words;  // the commands' copied words (Command::data_at)
    uint64_t number = 0;
    // The scan buffers' sizes (the television's by its render mode; the
    // GamePad's is 854x480) and whether each is shown.
    uint32_t tv_width = 1280, tv_height = 720;
    bool tv_enabled = false, drc_enabled = false;
};

// Called with each frame at its swap (null: the clears' colours only, as
// headless tests check them).
// `capture`, before it on the same thread: what the frame reads of the
// game's memory kept, so GX2DrawDone needn't wait for the drawing (false:
// it must, the frame writes the game's memory).
void set_renderer(void (*render)(const Frame&), bool (*capture)(const Frame&));

// The drawing calls recorded since the program started (for finding which
// of the game's functions draw: frame_rate.cpp).
uint64_t commands_recorded();

// A fetch shader's attribute streams (GX2AttribStream, 0x20 bytes each, as
// the game gave them, big-endian), by the fetch shader's address; empty if
// it isn't one GX2InitFetchShaderEx made.
std::vector<uint8_t> fetch_streams(uint32_t fetch_shader);

}  // namespace windwaker::gx2
