// The renderer: GX2's recorded frames (gx2.hpp) carried out on Vulkan 1.3.
//
// Each frame is recorded into a command buffer and submitted on the
// program's thread, at its swap (gx2::set_renderer), while the program
// waits, as it waits for the console's GPU; the window shows the two
// pictures it made from the main thread (latest()). docs/graphics.md has
// the design and what's carried out so far.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include "gx2.hpp"
#include "qilin/host/display.hpp"

namespace windwaker {

class Renderer {
public:
    // `shader_file`: the build's translated shaders (shader_blob.hpp);
    // `cache_file`: where the pipelines made are kept between runs (Vulkan's
    // pipeline cache; the driver ignores one from another GPU or driver).
    Renderer(qilin::host::Gpu& gpu, const std::string& shader_file, const std::string& cache_file);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // The enhancements, from the settings (any thread; taken up as the next
    // frame starts). A new scale or MSAA remakes the render targets (their
    // contents start again, as after a load).
    struct Options {
        float scale = 1.0f;     // the internal resolution: the game's own times this (0.5-4)
        uint32_t msaa = 1;      // samples a pixel: 1, 2, 4 or 8 (fewer where the GPU can't)
        uint32_t anisotropy = 1;  // texture filtering's least: 1 (the game's own), 2, 4, 8, 16
        float shadow = 1.0f;      // the shadow maps' size, times the game's (on its own, not times `scale`)
        float light = 1.0f;       // the light and ambient-occlusion buffers', times `scale`
        float lod_bias = 0.0f;    // added to the game's compressed textures' LOD bias
        float bloom = 1.0f;       // the bloom's strength, times the game's
        unsigned frame_rate = 30; // pictures a second: 30 (the game's own), 60, or 0 (as many as are shown); above 30, interpolated
        bool operator==(const Options&) const = default;
    };
    void set_options(const Options& o);

    // Save the next frame (each draw's state and shaders, every colour
    // buffer and texture it used, as with QILIN_DUMP_FRAME) into `folder`,
    // made if it isn't there. For bug reports: F9.
    void dump_next(const std::filesystem::path& folder);

    // Carry out a game frame (on the GPU thread, gx2.cpp).
    void render(gx2::Frame&& frame);

    // Interpolating (frame_rate above 30): make a picture between the last
    // two game frames, if one is due (the last one shown, the frame rate
    // allowing). 1: one was made; 2: not yet (try again soon); 0: none until
    // the next game frame. On the GPU thread, between game frames.
    int render_between();

    // The window has shown picture `picture` (Pictures::frame): the next
    // one between game frames can be made.
    void shown(uint64_t picture);

    // The television's and the GamePad's pictures as of the last frame
    // drawn (for Display::present_image/present_images), and its number;
    // 0 before the first.
    struct Pictures {
        qilin::host::Display::Drawn tv, drc;
        uint64_t frame = 0;  // counts the pictures made (game frames and, interpolating, those between)
        uint64_t draws = 0;  // draws carried out in it
    };
    Pictures latest() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace windwaker
