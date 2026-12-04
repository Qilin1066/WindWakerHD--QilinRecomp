// The settings menu over the game, as the other Qilin recomps have it: F1 or
// Escape (a controller: Back and Start together, which alone are the
// GamePad's - and +) open and close it. It has Controls, Display and Game
// pages; while it's open the game is paused (kernel.hpp), and closing it
// saves the settings. A hint says how to open it for the first seconds of a
// run.
//
// Controls are set by pressing them: Add on a GamePad control's row, then
// the key, the pad's button or a click. The picture's settings show at once
// (Look at the picture hides the menu until any key or button); the
// internal resolution and the graphics device wait for the next start.
//
// F3 switches the frame times, top left. F9 saves the next frame for the
// renderer's own look (frames/, renderer.hpp) and captures the next frames
// shown for a report: the pictures as PNG, the log and the settings, in one
// tar in the data folder's captures/ (from Mario Kart: Double Dash!!'s and
// Ridge Racer 7's).
//
// Dear ImGui (MIT) with its SDL3 backend for input and its Vulkan backend
// drawing over the picture (display.hpp's overlay). Everything here runs on
// the main thread. Runtime code: no std::format.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "qilin/host/display.hpp"
#include "settings.hpp"

namespace windwaker {

class Menu {
public:
    // Without a window there is no menu (ok() is false); the game runs as before.
    Menu(qilin::host::Display& display, Settings& settings, std::filesystem::path folder);
    ~Menu();
    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;

    bool ok() const { return ok_; }
    // Open and showing: the main loop shows the paused picture under it
    // (present_again) and gives the game no input.
    bool is_open() const { return open_; }
    // Open, or opening (the game asked to pause): the game's pause is the menu's.
    bool holds_pause() const { return open_ || opening_; }
    // The game's software keyboard is showing: typing goes to it, not to the GamePad.
    bool keyboard_active() const { return keyboard_active_; }
    // Once per pass of the main loop, after the display's poll: opens once
    // the game has parked, builds the menu's (or the hint's) drawing.
    void tick();
    bool quit_requested() const { return quit_; }
    // Text shown in the window's corner for a while (what the settings file had wrong, at the start).
    void notify(const std::string& text, uint64_t ms = 20000);
    // F9 was pressed (once each press): save the next frame, into dump_folder().
    bool take_dump_request() { return std::exchange(dump_requested_, false); }
    std::filesystem::path dump_folder() const { return folder_ / "frames"; }
    // Whether the controls changed since the last call (the main loop's
    // table of them is rebuilt).
    bool take_controls_changed();
    // The internal resolution the game runs at (a change waits for the next start).
    void set_running_scale(unsigned scale) { running_scale_ = scale; }
    // Lines under the frame-time graph (where the time goes), from the main loop.
    void set_frame_details(std::vector<std::string> lines) { frame_details_ = std::move(lines); }
    bool frame_times_shown() const;
    // F9's capture for a report (captures/capture-<date>-<time>.tar in the
    // data folder: the next frames as PNG, the log so far, the settings and
    // what the program knows of the machine). The source gives the game's
    // last picture as RGBA8, or false when there is none yet; the main loop
    // calls frame_shown() after each new one is shown.
    void set_frame_source(std::function<bool(std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height)> source) {
        frame_source_ = std::move(source);
    }
    void frame_shown();

private:
    bool handle(const void* sdl_event);
    void toggle();
    void close();
    void draw_menu();
    void controls_page();
    void display_page();
    void game_page();
    void draw_hint();
    void draw_banner();
    void draw_keyboard();
    void draw_frame_times();
    void bind(const Binding& b);
    void take_capture_frame();
    void finish_capture();

    qilin::host::Display& display_;
    Settings& s_;
    std::filesystem::path folder_;
    bool dump_requested_ = false;
    bool ok_ = false, opening_ = false, open_ = false, quit_ = false, close_asked_ = false;
    bool sdl_backend_ = false, vulkan_backend_ = false;
    bool hint_ = false, drawn_ = false, peek_ = false, controls_changed_ = false;
    // The software keyboard (keyboard.hpp): the text being typed, and which request it is.
    bool keyboard_active_ = false, keyboard_focus_ = false, keyboard_place_ = false;
    uint64_t keyboard_serial_ = 0;
    std::string keyboard_text_;
    std::vector<std::string> frame_details_;
    uint64_t hint_until_ = 0;  // SDL ticks (ms)
    std::string banner_;  // notify()'s text, until banner_until_
    uint64_t banner_until_ = 0;
    uint64_t opening_since_ = 0;
    // Setting a control by pressing it.
    int capture_ = -1;          // the Control being set, or -1
    uint64_t capture_until_ = 0;
    uint32_t capture_held_ = 0;  // the pad's buttons held when it began (they don't count)
    bool wait_release_ = false;  // after a pad button was taken: gamepad navigation back once it's let go
    std::string note_;           // said under the table (what moved where)
    unsigned running_scale_ = 1;
    // F9: the frames still to take, and those taken (PNG); where the capture
    // went is said through notify() (the banner).
    std::function<bool(std::vector<uint8_t>&, uint32_t&, uint32_t&)> frame_source_;
    unsigned frames_wanted_ = 0;
    std::vector<std::vector<uint8_t>> frames_;
    // When F9 was pressed, and the frames shown by then: with no new frame a
    // second later (the game stuck), the picture as it is, once.
    uint64_t capture_asked_ms_ = 0, frames_shown_ = 0, capture_asked_frame_ = 0;
    bool capture_stuck_ = false;
};

}  // namespace windwaker
