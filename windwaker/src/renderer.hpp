// The renderer: GX2's recorded frames (gx2.hpp) carried out on Vulkan 1.3.
//
// Each frame is recorded into a command buffer and submitted on the
// program's thread, at its swap (gx2::set_renderer), while the program
// waits, as it waits for the console's GPU; the window shows the two
// pictures it made from the main thread (latest()). docs/graphics.md has
// the design and what's carried out so far.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "gx2.hpp"
#include "qilin/host/display.hpp"

namespace windwaker {

class Renderer {
public:
    // `shader_file`: the build's translated shaders (shader_blob.hpp);
    // `cache_file`: where the pipelines made are kept between runs (Vulkan's
    // pipeline cache; the driver ignores one from another GPU or driver).
    // `built_in`: the same shaders built into the program instead (the
    // player kit's builds, qilin shaders --cpp), read in place of the file.
    Renderer(qilin::host::Gpu& gpu, const std::filesystem::path& shader_file, const std::filesystem::path& cache_file,
             std::span<const uint8_t> built_in = {});
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // The enhancements, from the settings (any thread; taken up as the next
    // frame starts). A new scale remakes the render targets (their
    // contents start again, as after a load).
    struct Options {
        float scale = 1.0f;     // the internal resolution: the game's own times this (0.5-4)
        uint32_t anisotropy = 1;  // texture filtering's least: 1 (the game's own), 2, 4, 8, 16
        float shadow = 1.0f;      // the shadow maps' size, times the game's (on its own, not times `scale`)
        float light = 1.0f;       // the light and ambient-occlusion buffers', times `scale`
        float lod_bias = 0.0f;    // added to the game's compressed textures' LOD bias
        float bloom = 1.0f;       // the bloom's strength, times the game's
        bool interpolate = false;  // pictures between the game's frames, one a refresh (docs/graphics.md)
        float interpolate_delay = 0.25f;  // how far behind its newest frame they are, in frames (1: all between; less: sooner, carried on past it)
        bool operator==(const Options&) const = default;
    };
    void set_options(const Options& o);

    // Save the next frame (each draw's state and shaders, every colour
    // buffer and texture it used, as with QILIN_DUMP_FRAME) into `folder`,
    // made if it isn't there. For bug reports: F9.
    void dump_next(const std::filesystem::path& folder);

    // Keep a copy of what `frame` will read of the game's memory (vertex and
    // index data, uniform blocks), for render() to read in its place, so the
    // game may go on writing its memory while the frame is drawn. False if
    // the frame also writes the game's memory (a copy between surfaces in
    // memory): then the game must wait for render() to finish. Before
    // render(), on the same thread.
    bool capture(const gx2::Frame& frame);

    // Carry out a frame (on the GPU thread).
    void render(const gx2::Frame& frame);

    // Carry out part of the frame being recorded, before its swap (on the
    // GPU thread; gx2::set_renderer): render() then does the rest.
    void part(gx2::Frame& part);

    // The television's and the GamePad's pictures as of the last frame
    // drawn (for Display::present_image/present_images), and its number;
    // 0 before the first.
    struct Pictures {
        qilin::host::Display::Drawn tv, drc;
        uint64_t frame = 0;
        uint64_t draws = 0;  // draws carried out in it
        uint64_t picture = 0;  // which picture: one a frame, or with interpolation more (0 before the first)
        float between = 1.0f;  // how far it is from the frame before to `frame` (1: the frame itself)
    };
    Pictures latest() const;
    // The picture to show at the refresh at `when`: the latest of those due
    // by then (with interpolation each picture is due at a refresh; without,
    // as soon as it's made). Pictures older than it are let go.
    Pictures due(std::chrono::steady_clock::time_point when);
    // A picture of these, as last shown, read back as RGBA8 (F9's capture
    // for a report; the bytes as stored, sRGB or not). On the main thread,
    // after it was presented, while it is still the one on the screen. Waits
    // for the GPU. False (and the log says why) if it can't be read.
    bool read_back(const qilin::host::Display::Drawn& picture, std::vector<uint8_t>& rgba);

    // The display's refreshes, for interpolation's timing: when one happened
    // (a present just returned) and how far apart they are.
    void set_refresh(std::chrono::steady_clock::time_point at, double period_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace windwaker
