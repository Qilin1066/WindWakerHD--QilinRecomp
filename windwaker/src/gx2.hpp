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
    // The game memory the call has the GPU read (a vertex buffer, a uniform
    // block, a list of indices): address << 32 | size, or 0.
    uint64_t reads = 0;
    static constexpr uint32_t kNone = ~0u;
    uint32_t structs[2] = {kNone, kNone};  // where in `data` each structure starts (kNone: none passed)

    // Word `offset` (bytes, a multiple of 4) of structure `which`.
    uint32_t word(int which, uint32_t offset) const { return data[structs[which] + offset / 4]; }
    bool has(int which) const { return structs[which] != kNone; }
};

// What a frame reads of the game's memory, copied as the frame is recorded
// (on the console the GPU may read a buffer as soon as a draw that uses it
// is issued, so the game leaves it alone from then on until GX2DrawDone),
// so the game needn't wait for the frame to be drawn. Sorted by key.
struct FrameMemory {
    std::vector<uint64_t> keys;  // address << 32 | size, sorted
    std::vector<size_t> at;      // where each is in `bytes` (SIZE_MAX: not memory)
    std::vector<uint8_t> bytes;
    bool kept = false;  // complete: the frame reads nothing else of the game's memory
    const uint8_t* find(uint32_t address, uint32_t size) const;
};

struct Frame {
    std::vector<Command> commands;
    std::vector<uint32_t> words;  // the commands' copied words (Command::data_at)
    uint64_t number = 0;
    // The scan buffers' sizes (the television's by its render mode; the
    // GamePad's is 854x480) and whether each is shown.
    uint32_t tv_width = 1280, tv_height = 720;
    bool tv_enabled = false, drc_enabled = false;
    FrameMemory memory;  // kept as it was recorded, when it could be
    // How many of `commands` the renderer was given already, as parts
    // (set_renderer's `part`), while the game recorded them: it carries out
    // the rest. (A part is a Frame too: the commands recorded since the last
    // part, their words, and the frame's number and sizes.)
    size_t streamed = 0;
};

// Called with each frame at its swap (null: the clears' colours only, as
// headless tests check them).
// `capture`, before it on the same thread: what the frame reads of the
// game's memory kept, so GX2DrawDone needn't wait for the drawing (false:
// it must, the frame writes the game's memory).
// `part` (or null), on the same thread, while the renderer has nothing
// else to do: the frame being recorded so far, in parts, before its swap,
// so most of a frame is carried out by the time it's handed over. The
// game issues three quarters of a frame's commands some 11 ms before its
// swap (calling its display lists). A part's memory is the game's own, as
// it is then: on the console the GPU may read what a command uses as soon
// as it's issued, so the game leaves that alone until GX2DrawDone.
void set_renderer(void (*render)(const Frame&), bool (*capture)(const Frame&), void (*part)(Frame&) = nullptr);

// Whether the program has handed the renderer's thread another frame it
// hasn't started on (the renderer stops making pictures between frames for it).
bool frame_waiting();

// On the renderer's thread, while it waits for the GPU (making pictures
// between frames): the frame being recorded's next part, if a part's worth
// is waiting (false if not, or without parts), for it to carry out then.
bool next_part(Frame& part);

// The television picture's aspect ratio, when the game is told it is wider
// than 16:9 (widescreen.cpp): each frame's tv_width is then its height times
// it, the size the game's wider render targets are shown at.
void set_tv_aspect(float aspect);


// A fetch shader's attribute streams (GX2AttribStream, 0x20 bytes each, as
// the game gave them, big-endian), by the fetch shader's address; empty if
// it isn't one GX2InitFetchShaderEx made.
std::vector<uint8_t> fetch_streams(uint32_t fetch_shader);

}  // namespace windwaker::gx2
