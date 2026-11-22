// The renderer: GX2's recorded frames (gx2.hpp) carried out on Vulkan 1.3.
//
// Each frame is recorded into a command buffer and submitted on the
// program's thread, at its swap (gx2::set_renderer), while the program
// waits, as it waits for the console's GPU; the window shows the two
// pictures it made from the main thread (latest()). docs/graphics.md has
// the design and what's carried out so far.
#pragma once

#include <cstdint>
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

    // Carry out a frame (on the program's thread).
    void render(const gx2::Frame& frame);

    // The television's and the GamePad's pictures as of the last frame
    // drawn (for Display::present_image/present_images), and its number;
    // 0 before the first.
    struct Pictures {
        qilin::host::Display::Drawn tv, drc;
        uint64_t frame = 0;
        uint64_t draws = 0;  // draws carried out in it
    };
    Pictures latest() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace windwaker
