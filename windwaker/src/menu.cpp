// The settings menu (menu.hpp). Runtime code: no std::format.
#include "menu.hpp"

#include <cmath>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <string>
#include <system_error>
#include <vector>

#include "kernel.hpp"
#include "keyboard.hpp"
#include "qilin/host/capture.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/system.hpp"

#ifndef WINDWAKERHD_VERSION
#define WINDWAKERHD_VERSION "?"
#endif

namespace windwaker {
namespace host = qilin::host;

namespace {

constexpr uint64_t kHintMs = 8000;     // how long the hint shows at the start
constexpr uint64_t kCaptureMs = 6000;  // how long a control waits to be pressed
#if defined(QILIN_IOS)
constexpr const char* kHint = "Back + Start on the controller (or Esc): settings";
#else
constexpr const char* kHint = "F1 or Esc (controller: Back + Start): settings";
#endif
constexpr uint64_t kBannerMs = 6000;    // how long a capture's file name shows
constexpr unsigned kCaptureFrames = 4;  // F9: this many pictures in a row
constexpr const char* kLanguages[] = {"english", "french", "german", "spanish", "italian"};
constexpr const char* kLanguageLabels[] = {"English", "French", "German", "Spanish", "Italian"};
constexpr const char* kTvSound[] = {"mono", "stereo", "surround"};
constexpr const char* kTvSoundLabels[] = {"Mono", "Stereo", "Surround"};
// The menu waits this long for the game to stop at a switch point (kernel.hpp)
// before it opens over a game that hasn't.
constexpr uint64_t kParkWaitMs = 1000;

// ImGui's Vulkan backend loads its functions through volk's loader.
VkInstance g_instance = VK_NULL_HANDLE;
PFN_vkVoidFunction load(const char* name, void*) { return vkGetInstanceProcAddr(g_instance, name); }
void check(VkResult r) {
    if (r < 0) qilin::rt::log("settings menu: Vulkan error %d", int(r));
}

uint32_t lowest_bit(uint32_t v) { return v & (~v + 1); }

// Where the menu draws: the window less what the system covers on an iPad
// (its rounded corners, the home indicator's strip: SDL's safe area), in
// ImGui's coordinates (the window's). The whole window on a desktop.
void usable_area(SDL_Window* window, ImVec2& pos, ImVec2& size) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    pos = vp->WorkPos, size = vp->WorkSize;
#if defined(QILIN_IOS)
    SDL_Rect safe{};
    if (!window || !SDL_GetWindowSafeArea(window, &safe) || safe.w <= 0 || safe.h <= 0) return;
    const float x0 = std::max(pos.x, vp->Pos.x + float(safe.x)), y0 = std::max(pos.y, vp->Pos.y + float(safe.y));
    const float x1 = std::min(pos.x + size.x, vp->Pos.x + float(safe.x + safe.w));
    const float y1 = std::min(pos.y + size.y, vp->Pos.y + float(safe.y + safe.h));
    if (x1 > x0 && y1 > y0) pos = ImVec2(x0, y0), size = ImVec2(x1 - x0, y1 - y0);
#else
    (void)window;
#endif
}

}  // namespace

Menu::Menu(host::Display& display, Settings& settings, std::filesystem::path folder)
    : display_(display), s_(settings), folder_(std::move(folder)) {
    auto* window = static_cast<SDL_Window*>(display.sdl_window());
    if (!window) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the settings file is the only file
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    // 1.25x, as the other recomps have it, times the display's own scale.
    float dpi = SDL_GetWindowDisplayScale(window);
#if defined(QILIN_IOS)
    // UIKit's window is in points already: the display's scale is mostly
    // its pixel density, which ImGui's framebuffer scale covers.
    if (const float density = SDL_GetWindowPixelDensity(window); density > 0.0f) dpi /= density;
    if (dpi < 1.0f) dpi = 1.0f;
#endif
    if (!(dpi > 0.0f)) dpi = 1.0f;
    ImGui::GetStyle().ScaleAllSizes(1.25f * dpi);
    ImGui::GetStyle().FontScaleMain = 1.25f;
    ImGui::GetStyle().FontScaleDpi = dpi;

    sdl_backend_ = ImGui_ImplSDL3_InitForVulkan(window);
    // Every controller works the menu, not only the first one SDL lists
    // (which can be a virtual pad, or a wheel's base).
    if (sdl_backend_) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
    host::Gpu& gpu = display.gpu();
    g_instance = gpu.instance;
    if (!sdl_backend_ || !ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_3, load)) {
        qilin::rt::log("the settings menu can't start (its SDL or Vulkan side)");
        return;
    }
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = gpu.instance;
    ii.PhysicalDevice = gpu.physical;
    ii.Device = gpu.device;
    ii.QueueFamily = gpu.family;
    ii.Queue = gpu.queue;
    ii.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLER_POOL_SIZE;
    ii.MinImageCount = std::max(2u, display.swap_image_count());
    ii.ImageCount = ii.MinImageCount;
    ii.UseDynamicRendering = true;
    static VkFormat format;  // the backend keeps a pointer to it
    format = display.swap_format();
    VkPipelineRenderingCreateInfoKHR& pr = ii.PipelineInfoMain.PipelineRenderingCreateInfo;
    pr = {};
    pr.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
    pr.colorAttachmentCount = 1, pr.pColorAttachmentFormats = &format;
    ii.CheckVkResultFn = check;
    vulkan_backend_ = ImGui_ImplVulkan_Init(&ii);
    if (!vulkan_backend_) {
        qilin::rt::log("the settings menu can't start (its Vulkan side)");
        return;
    }
    display.set_overlay([this](VkCommandBuffer cb) {
        // Its font texture's uploads submit to the queue.
        const std::lock_guard q(qilin::host::queue_mutex());
        if (drawn_) ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    });
    display.set_event_hook([this](const void* e) { return handle(e); });
    ok_ = true;
    hint_ = true;
    hint_until_ = SDL_GetTicks() + kHintMs;
    qilin::rt::log("%s", kHint);
}

Menu::~Menu() {
    display_.set_overlay(nullptr);
    display_.set_event_hook(nullptr);
    if (vulkan_backend_) {
        const std::lock_guard q(qilin::host::queue_mutex());
        vkDeviceWaitIdle(display_.gpu().device);
        ImGui_ImplVulkan_Shutdown();
    }
    if (sdl_backend_) ImGui_ImplSDL3_Shutdown();
    if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
}

void Menu::notify(const std::string& text, uint64_t ms) {
    if (!ok_) return;
    banner_ = text;
    banner_until_ = SDL_GetTicks() + ms;
}

bool Menu::take_controls_changed() {
    const bool was = controls_changed_;
    controls_changed_ = false;
    return was;
}

bool Menu::handle(const void* event) {
    const SDL_Event& e = *static_cast<const SDL_Event*>(event);
    if (!ok_) return false;
    // Not while another program's window has the keyboard: controllers send their events whichever window has it, so
    // Back and Start pressed in another program would open this menu and pause the game.
    if (!display_.focused() && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP ||
        e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
        e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_WHEEL ||
        e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
        e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION || e.type == SDL_EVENT_TEXT_INPUT)) return false;
    // Looking at the picture: any key or button brings the menu back.
    if (peek_ && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)) {
        peek_ = false;
        return true;
    }
    // Setting a control: the key pressed (pad buttons and clicks are read in tick).
    if (capture_ >= 0 && e.type == SDL_EVENT_KEY_DOWN) {
        if (!e.key.repeat) {
            const char* name = SDL_GetScancodeName(e.key.scancode);
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                capture_ = -1, wait_release_ = true, note_.clear();
            } else if (name && *name && !key_reserved(name)) {
                bind({Binding::kKey, 0, name});
            }
        }
        return true;
    }
    const bool shown = open_ || opening_;
    // The game's keyboard showing (and no menu over it): keys and text go to
    // it; Esc cancels it; F1 still opens the menu.
    if (keyboard_active_ && !shown) {
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && e.key.key == SDLK_ESCAPE) {
            keyboard::submit(keyboard_text_, keyboard::Decision::Cancel);
            return true;
        }
        if (!(e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_F1)) {
            ImGui_ImplSDL3_ProcessEvent(&e);
            switch (e.type) {
                case SDL_EVENT_KEY_DOWN:
                case SDL_EVENT_KEY_UP:
                case SDL_EVENT_TEXT_INPUT:
                case SDL_EVENT_TEXT_EDITING: return true;
                default: return false;
            }
        }
    }
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
            if (!e.key.repeat && (e.key.key == SDLK_F1 || e.key.key == SDLK_ESCAPE)) {
                toggle();
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F9) {  // the next frame, saved for a bug report (renderer.hpp)
                dump_requested_ = true;
                if (!frames_wanted_) {  // and a capture of the next frames, for a report
                    frames_wanted_ = kCaptureFrames, frames_.clear();
                    capture_asked_ms_ = SDL_GetTicks(), capture_asked_frame_ = frames_shown_;
                }
                return true;
            }
            if (!e.key.repeat && e.key.key == SDLK_F3) {  // the frame-time readout, kept in the settings
                s_.performance_overlay = !s_.performance_overlay;
                if (!save_settings(folder_, s_))
                    qilin::rt::log("the settings can't be saved to %s", qilin::utf8_path(settings_file(folder_)).c_str());
                return true;
            }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
            if (capture_ >= 0) break;
            // Back and Start together (alone they're the GamePad's - and +);
            // with the menu open, Start alone closes it too.
            SDL_Gamepad* pad = SDL_GetGamepadFromID(e.gbutton.which);
            const bool back = pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK);
            const bool start = pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START);
            if ((back && start) || (open_ && e.gbutton.button == SDL_GAMEPAD_BUTTON_START)) {
                toggle();
                return true;
            }
            break;
        }
        default: break;
    }
    if (open_) ImGui_ImplSDL3_ProcessEvent(&e);
    if (!shown) return false;
    switch (e.type) {  // the game doesn't see input while the menu is up
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
        case SDL_EVENT_TEXT_INPUT:
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: return true;
        default: return false;
    }
}

void Menu::toggle() {
    if (open_ || opening_) {
        close();
        return;
    }
    opening_ = true;
    opening_since_ = SDL_GetTicks();
    kernel::request_pause(true);  // the game's threads stop at their next switch point; tick() opens then
}

void Menu::close() {
    if (open_) {
        s_.fullscreen = display_.fullscreen();
        if (!save_settings(folder_, s_))
            qilin::rt::log("the settings can't be saved to %s", qilin::utf8_path(settings_file(folder_)).c_str());
    }
    open_ = opening_ = peek_ = false;
    capture_ = -1;
    drawn_ = false;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
    wait_release_ = false;
    kernel::request_pause(false);
}

void Menu::bind(const Binding& b) {
    note_.clear();
    for (unsigned c = 0; c < kControlCount; ++c) {
        auto& list = s_.controls[c];
        const auto it = std::find(list.begin(), list.end(), b);
        if (it == list.end()) continue;
        if (int(c) != capture_) note_ = binding_label(b) + " moved here from " + control_label(Control(c)) + ".";
        list.erase(it);
    }
    s_.controls[capture_].push_back(b);
    controls_changed_ = true;
    capture_ = -1;
    wait_release_ = true;
}

void Menu::tick() {
    if (!ok_) return;
    if (opening_) {
        const bool parked = kernel::parked();
        if (parked || SDL_GetTicks() - opening_since_ >= kParkWaitMs) {
            if (!parked) qilin::rt::log("the settings menu opened while the game is still running (it didn't stop within %llu ms)",
                                        static_cast<unsigned long long>(kParkWaitMs));
            opening_ = false, open_ = true, hint_ = false;
            ImGui::GetIO().ClearInputKeys();
        }
    }
    ImGuiIO& io = ImGui::GetIO();
    if (open_ && capture_ >= 0) {
        // A pad button or a click pressed since it began sets the control.
        const uint32_t held = display_.buttons();
        const uint32_t fresh = held & ~capture_held_;
        capture_held_ &= held;  // let go, a button counts again
        if (fresh) {
            const uint32_t bit = lowest_bit(fresh);
            bind(bit == host::kPadClick ? Binding{Binding::kMouse, 0, {}} : Binding{Binding::kPad, bit, {}});
        } else if (SDL_GetTicks() >= capture_until_) {
            capture_ = -1, wait_release_ = true;
            note_ = "Nothing was pressed: unchanged.";
        }
    }
    // The mouse and the pad's navigation come back once the press that set a control is let go.
    if (wait_release_ && display_.buttons() == 0) {
        io.ConfigFlags = (io.ConfigFlags | ImGuiConfigFlags_NavEnableGamepad) & ~ImGuiConfigFlags_NoMouse;
        wait_release_ = false;
    }
    // F9 with the game parked under the menu: its picture, once. With the game
    // showing no new frame a second after F9 (stuck: what a report most
    // needs), the picture as it is, with the log so far.
    if (frames_wanted_ && (open_ || (SDL_GetTicks() - capture_asked_ms_ > 1000 && frames_shown_ == capture_asked_frame_))) {
        capture_stuck_ = !open_;
        if (capture_stuck_) qilin::rt::log("F9: the game has shown no new frame since it was pressed: capturing the picture as it is");
        take_capture_frame();
        finish_capture();
        capture_stuck_ = false;
    }
    if (open_) {
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        if (!peek_) draw_menu();
        ImGui::Render();
        drawn_ = true;
        display_.set_picture(picture_of(s_));  // shown at once, under the menu
        if (close_asked_ || quit_) {
            close_asked_ = false;
            if (quit_) {
                s_.fullscreen = display_.fullscreen();
                if (!save_settings(folder_, s_))
                    qilin::rt::log("the settings can't be saved to %s", qilin::utf8_path(settings_file(folder_)).c_str());
            } else {
                close();
            }
        }
        return;
    }
    // The game's keyboard: drawn over the running game while it's open.
    const keyboard::Request kb = keyboard::current();
    keyboard_active_ = kb.open;
    if (kb.open) {
        if (kb.serial != keyboard_serial_) {
            keyboard_serial_ = kb.serial;
            keyboard_text_ = kb.text;
            keyboard_focus_ = true;
            ImGui::GetIO().ClearInputKeys();
        }
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        draw_keyboard();
        if (s_.performance_overlay) draw_frame_times();
        ImGui::Render();
        drawn_ = true;
        return;
    }
    if (hint_ && SDL_GetTicks() >= hint_until_) hint_ = false;
    if (!banner_.empty() && SDL_GetTicks() >= banner_until_) banner_.clear();
    if (hint_ || s_.performance_overlay || !banner_.empty()) {
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        if (hint_) draw_hint();
        if (!banner_.empty()) draw_banner();
        if (s_.performance_overlay) draw_frame_times();
        ImGui::Render();
        drawn_ = true;
        return;
    }
    drawn_ = false;
}

void Menu::frame_shown() {
    ++frames_shown_;
    if (!ok_ || !frames_wanted_) return;
    take_capture_frame();
    if (--frames_wanted_ == 0) finish_capture();
}

void Menu::take_capture_frame() {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    if (frame_source_ && frame_source_(rgba, w, h) && !rgba.empty()) frames_.push_back(host::png_rgb(rgba.data(), w, h));
}

// captures/capture-<date>-<time>.tar in the data folder: the pictures, the
// log so far, the settings, and what the program knows of the machine (from
// Mario Kart: Double Dash!!'s and Ridge Racer 7's).
void Menu::finish_capture() {
    frames_wanted_ = 0;
    std::fflush(nullptr);  // the log, as far as it has got
    char stamp[32] = "unknown";
    const std::time_t now = std::time(nullptr);
    if (const std::tm* local = std::localtime(&now)) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", local);
    const std::filesystem::path dir = folder_ / "captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string name = std::string("capture-") + stamp;
    const std::filesystem::path file = dir / (name + ".tar");
    host::TarWriter tar(file);
    for (size_t i = 0; i < frames_.size(); ++i)
        tar.add(name + "/frame_" + std::to_string(i + 1) + ".png", frames_[i].data(), frames_[i].size());
    const std::string settings = settings_text(s_);
    tar.add(name + "/windwakerhd.ini", settings.data(), settings.size());
    tar.add_file(name + "/windwakerhd.log", folder_ / "windwakerhd.log");  // (main.cpp's open_log)
    std::string info = std::string("The Wind Waker HD QilinRecomp ") + WINDWAKERHD_VERSION + "\n";
    info += "graphics device: " + display_.device_name() + "\n";
    info += "internal resolution: " + std::to_string(running_scale_) + "% of the game's 1920x1080\n";
    const host::FrameTimes::Summary ft = display_.frame_times().summary();
    char line[192];
    std::snprintf(line, sizeof line, "frame times: %.1f fps (%.2f ms), 1%% low %.1f, 0.1%% low %.1f, worst %.1f ms over %u frames\n", ft.fps,
                  ft.average_ms, ft.low1_fps, ft.low01_fps, ft.worst_ms, unsigned(ft.frames));
    info += line;
    for (const std::string& detail : frame_details_) info += detail + "\n";
    info += "frames captured: " + std::to_string(frames_.size()) +
            (open_            ? " (the settings menu was open: the paused picture)\n"
             : capture_stuck_ ? " (the game showed no new frame for a second after F9: stuck? the picture as it was)\n"
                              : "\n");
    info += "frames shown so far: " + std::to_string(frames_shown_) + "\n";
    tar.add(name + "/info.txt", info.data(), info.size());
    const bool ok = tar.close();
    frames_.clear();
    const std::string said = ok ? "Captured for a report: " + qilin::utf8_path(file) : "The capture couldn't be written to " + qilin::utf8_path(file);
    notify(said, kBannerMs);
    qilin::rt::log("%s", said.c_str());
}

bool Menu::frame_times_shown() const { return s_.performance_overlay; }

// F3: how evenly frames reach the screen, top left. The lows are the frame
// rates of the slowest 1% and 0.1% of frames over the last 20 s.
void Menu::draw_frame_times() {
    const host::FrameTimes& t = display_.frame_times();
    const host::FrameTimes::Summary s = t.summary();
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(ImVec2(at.x + 8.0f, at.y + 8.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##frame times", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    if (s.frames == 0) {
        ImGui::TextUnformatted("frame times: waiting for frames");
    } else {
        ImGui::Text("%.1f fps  %.2f ms", s.fps, s.average_ms);
        ImGui::Text("1%% low %.1f  0.1%% low %.1f", s.low1_fps, s.low01_fps);
        ImGui::Text("worst %.1f ms", s.worst_ms);
        const std::vector<float> recent = t.recent(240);
        ImGui::PlotLines("##ft", recent.data(), int(recent.size()), 0, nullptr, 0.0f, 50.0f, ImVec2(240.0f, 48.0f));
    }
    for (const std::string& line : frame_details_) ImGui::TextUnformatted(line.c_str());
    ImGui::End();
}

// The game's software keyboard: what it asks for (its hint), the text as
// typed on the player's keyboard (or a touch keyboard SDL brings up), and
// OK and Cancel. The game's limit on length is kept to.
void Menu::draw_keyboard() {
    const keyboard::Request kb = keyboard::current();
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(ImVec2(at.x + size.x * 0.5f, at.y + size.y * 0.75f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.9f);
    ImGui::Begin("##keyboard", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(kb.hint.empty() ? "The game asks for text" : kb.hint.c_str());
    char buffer[2048];
    std::snprintf(buffer, sizeof buffer, "%s", keyboard_text_.c_str());
    // Focused when it opens, with the cursor after the game's text (focusing
    // selects it all, which the first key would replace); text past the
    // game's limit is cut as it's typed or pasted.
    struct Edit {
        uint32_t max;
        bool place;
    } edit{kb.max_length, false};
    if (keyboard_focus_) {
        ImGui::SetKeyboardFocusHere();
        keyboard_focus_ = false;
        keyboard_place_ = true;
    }
    edit.place = keyboard_place_;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 24.0f);
    const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackAlways |
                                      ImGuiInputTextFlags_CallbackEdit | (kb.password ? ImGuiInputTextFlags_Password : 0);
    const bool entered = ImGui::InputText("##text", buffer, sizeof buffer, flags, [](ImGuiInputTextCallbackData* d) {
        const auto* e = static_cast<const Edit*>(d->UserData);
        if (d->EventFlag == ImGuiInputTextFlags_CallbackEdit && e->max) {
            int end = d->BufTextLen;
            while (end > 0 && keyboard::utf16_length(std::string(d->Buf, static_cast<size_t>(end))) > e->max) {
                --end;
                while (end > 0 && (static_cast<unsigned char>(d->Buf[end]) & 0xC0) == 0x80) --end;  // a whole character
            }
            if (end < d->BufTextLen) d->DeleteChars(end, d->BufTextLen - end);
        }
        if (d->EventFlag == ImGuiInputTextFlags_CallbackAlways && e->place) {
            d->CursorPos = d->SelectionStart = d->SelectionEnd = d->BufTextLen;
        }
        return 0;
    }, &edit);
    if (keyboard_place_ && ImGui::IsItemActive()) keyboard_place_ = false;
    keyboard_text_ = buffer;
    if (kb.max_length) ImGui::Text("%zu / %u", keyboard::utf16_length(keyboard_text_), kb.max_length);
    const bool ok = ImGui::Button("OK (Enter)") || entered;
    ImGui::SameLine();
    const bool cancel = ImGui::Button("Cancel (Esc)");
    ImGui::End();
    keyboard::submit(keyboard_text_, ok ? keyboard::Decision::Ok : cancel ? keyboard::Decision::Cancel : keyboard::Decision::None);
}

void Menu::draw_hint() {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    const float pad = 12.0f;
    ImGui::SetNextWindowPos(ImVec2(at.x + pad, at.y + size.y - pad), ImGuiCond_Always, ImVec2(0, 1));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(kHint);
    ImGui::End();
}

// notify()'s text, top right (the frame times are top left, the hint bottom left).
void Menu::draw_banner() {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    const float pad = 12.0f;
    ImGui::SetNextWindowPos(ImVec2(at.x + size.x - pad, at.y + pad), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##banner", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(banner_.c_str());
    ImGui::End();
}

void Menu::draw_menu() {
    ImVec2 at, size;
    usable_area(static_cast<SDL_Window*>(display_.sdl_window()), at, size);
    ImGui::SetNextWindowPos(at);
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("The Wind Waker HD - settings (the game is paused)");
    // Close and Quit, top right on every page (Quit was at the bottom of the Game page, easy to miss).
    const ImGuiStyle& st = ImGui::GetStyle();
    const float buttons = ImGui::CalcTextSize("Close (Esc)").x + ImGui::CalcTextSize("Quit the game").x + 4 * st.FramePadding.x + st.ItemSpacing.x;
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - buttons + ImGui::GetCursorPosX());
    if (ImGui::Button("Close (Esc)")) close_asked_ = true;  // tick() closes it, once the frame is built
    ImGui::SameLine();
    if (ImGui::Button("Quit the game")) quit_ = true;
    ImGui::Separator();
    if (ImGui::BeginTabBar("pages")) {
        if (ImGui::BeginTabItem("Controls")) {
            controls_page();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Display")) {
            display_page();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Game")) {
            game_page();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    if (!banner_.empty() && SDL_GetTicks() < banner_until_) ImGui::TextWrapped("%s", banner_.c_str());  // (F9's capture, said)
    ImGui::End();
}

void Menu::controls_page() {
    const bool pro = s_.controller == Controller::pro;
    ImGui::SeparatorText("The controller the game is given");
    int which = int(s_.controller);
    ImGui::RadioButton("Wii U Pro Controller (the game on the television alone)", &which, int(Controller::pro));
    ImGui::SameLine();
    ImGui::RadioButton("Wii U GamePad (its screen, touch and motion too)", &which, int(Controller::gamepad));
    s_.controller = Controller(which);
    ImGui::TextDisabled("The game asks at Controller Selection: press A there. Changing this mid-game is the same as");
    ImGui::TextDisabled("unplugging one and picking up the other.");
    const char* plays = pro ? "the Pro Controller" : "the GamePad";
    ImGui::SeparatorText("Controllers");
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (n == 0) ImGui::TextDisabled("None connected: the keyboard plays %s.", plays);
    for (int i = 0; i < n; ++i) {
        const char* name = SDL_GetGamepadNameForID(ids[i]);
        ImGui::BulletText("%s%s%s%s", name ? name : "A controller", i == 0 ? " (plays " : "", i == 0 ? plays : "", i == 0 ? ")" : "");
    }
    SDL_free(ids);
    ImGui::Checkbox("Rumble", &s_.rumble);
    if (pro) ImGui::BeginDisabled();  // the Pro Controller has no motion sensors
    ImGui::SeparatorText("Motion (the game aims by turning the GamePad)");
    int motion = int(s_.motion);
#if defined(QILIN_IOS)
    // (No mouse to turn it with: the iPad itself, or a controller that has a gyroscope.)
    ImGui::RadioButton("A controller's gyroscope, or the iPad's", &motion, int(Motion::gyro));
#else
    ImGui::RadioButton("A controller's gyroscope", &motion, int(Motion::gyro));
    ImGui::SameLine();
    ImGui::RadioButton("The mouse, right button held", &motion, int(Motion::mouse));
#endif
    ImGui::SameLine();
    ImGui::RadioButton("Off", &motion, int(Motion::off));
    s_.motion = Motion(motion);
    if (s_.motion != Motion::off) {
        int speed = int(s_.motion_speed);
        if (ImGui::SliderInt("Speed", &speed, 25, 400, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.motion_speed = unsigned(speed);
    }
    if (s_.motion == Motion::gyro && !display_.has_gyro())
        ImGui::TextDisabled("(The controller in use has no gyroscope that SDL can read.)");
    if (pro) ImGui::EndDisabled();

    ImGui::SeparatorText(pro ? "The Pro Controller's controls (a controller's sticks are its sticks)"
                             : "The GamePad's controls (a controller's sticks are its sticks)");
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::BeginTable("bindings", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Button", ImGuiTableColumnFlags_WidthStretch, 0.28f);
        ImGui::TableSetupColumn("Pressed by (click one to remove it)", ImGuiTableColumnFlags_WidthStretch, 0.57f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.15f);
        ImGui::TableHeadersRow();
        for (unsigned c = 0; c < kControlCount; ++c) {
            ImGui::PushID(int(c));
            if (c == kButtonCount) {  // the stick directions, for keys
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("Keys for the sticks");
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(control_label(Control(c)));
            ImGui::TableNextColumn();
            if (capture_ == int(c)) {
                const uint64_t left = capture_until_ > SDL_GetTicks() ? (capture_until_ - SDL_GetTicks() + 999) / 1000 : 0;
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Press a key, a pad button or click... (Esc: cancel, %u s)",
                                   unsigned(left));
            } else {
                auto& list = s_.controls[c];
                if (list.empty()) ImGui::TextDisabled("unused");
                for (size_t i = 0; i < list.size(); ++i) {
                    ImGui::PushID(int(i));
                    if (i) ImGui::SameLine();
                    if (ImGui::SmallButton(binding_label(list[i]).c_str())) {
                        list.erase(list.begin() + std::ptrdiff_t(i));
                        controls_changed_ = true;
                        note_.clear();
                        ImGui::PopID();
                        break;
                    }
                    ImGui::PopID();
                }
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(capture_ >= 0);
            if (ImGui::SmallButton("Add")) {
                capture_ = int(c);
                capture_until_ = SDL_GetTicks() + kCaptureMs;
                capture_held_ = display_.buttons();
                note_.clear();
                // The mouse and the pad's navigation are the control's to take until it's set.
                io.ConfigFlags = (io.ConfigFlags & ~ImGuiConfigFlags_NavEnableGamepad) | ImGuiConfigFlags_NoMouse;
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!note_.empty()) ImGui::TextUnformatted(note_.c_str());
    if (ImGui::Button("Back to the defaults")) {
        const Settings d = default_settings();
        for (unsigned c = 0; c < kControlCount; ++c) s_.controls[c] = d.controls[c];
        controls_changed_ = true;
        note_.clear();
    }
    ImGui::TextDisabled("The face buttons are where they sit on the GamePad (its A is an Xbox pad's B). An input added to one control moves there from another.");
#if defined(QILIN_IOS)
    ImGui::TextDisabled("Back + Start on the controller (or Esc): this menu. Back + the right stick pressed in: the GamePad's picture swapped in.");
#else
    ImGui::TextDisabled("F1 or Esc (controller: Back + Start): this menu. F3: frame times. F9: capture frames for a report. F11 or Alt+Enter: full screen.");
#endif
}

void Menu::display_page() {
#if !defined(QILIN_IOS)  // iPadOS: the whole screen, always
    ImGui::SeparatorText("Window");
    bool full = display_.fullscreen();
    if (ImGui::Checkbox("Full screen (F11 or Alt+Enter)", &full)) {
        display_.set_fullscreen(full);
        s_.fullscreen = full;
    }
    {
        const std::string current = s_.monitor.empty() ? "The main display" : s_.monitor;
        if (ImGui::BeginCombo("Display", current.c_str())) {
            if (ImGui::Selectable("The main display", s_.monitor.empty())) {
                s_.monitor.clear();
                display_.move_to("");
            }
            const std::vector<std::string> names = display_.monitors();
            for (size_t i = 0; i < names.size(); ++i) {
                ImGui::PushID(int(i));
                if (ImGui::Selectable(names[i].c_str(), names[i] == s_.monitor)) {
                    s_.monitor = names[i];
                    display_.move_to(names[i]);
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    }
#endif

    ImGui::SeparatorText("Picture");
    int mode = int(s_.scaling);
    ImGui::RadioButton("Whole multiples (sharpest)", &mode, int(host::Scaling::integer));
    ImGui::SameLine();
    ImGui::RadioButton("Fit", &mode, int(host::Scaling::fit));
    ImGui::SameLine();
    ImGui::RadioButton("Fill the window", &mode, int(host::Scaling::stretch));
    s_.scaling = host::Scaling(mode);
    int look = int(s_.look);
    ImGui::RadioButton("Plain", &look, int(host::Look::plain));
    ImGui::SameLine();
    ImGui::RadioButton("CRT television", &look, int(host::Look::crt));
    s_.look = host::Look(look);
    if (s_.look == host::Look::crt) {
        int scan = int(s_.scanlines), mask = int(s_.mask);
        if (ImGui::SliderInt("Scanlines", &scan, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.scanlines = unsigned(scan);
        if (ImGui::SliderInt("Phosphor stripes", &mask, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.mask = unsigned(mask);
        ImGui::TextDisabled("The raster is the console's own lines: it shows best at Whole multiples, or a large window.");
    } else {
        ImGui::Checkbox("Smooth", &s_.smooth);
        ImGui::SameLine();
    }
    ImGui::Checkbox("Vsync", &s_.vsync);
    ImGui::Checkbox("Frame times (F3)", &s_.performance_overlay);
    ImGui::SeparatorText("Refresh rate");
    ImGui::Checkbox("Frame interpolation (a picture each refresh, between the game's 30)", &s_.interpolate);
    if (s_.interpolate && !s_.vsync) ImGui::TextDisabled("With vsync only.");
    if (s_.interpolate && s_.vsync) {
        int delay = int(s_.interpolation_delay);
        if (ImGui::SliderInt("Interpolation delay", &delay, 0, 100, "%d%% of a frame", ImGuiSliderFlags_AlwaysClamp))
            s_.interpolation_delay = unsigned(delay);
        ImGui::TextDisabled("100%%: all between the game's pictures, the smoothest. Less: sooner, carried on past its newest\n"
                            "(a little overshoot where things stop or turn).");
    }
#if !defined(QILIN_IOS)  // iPadOS: the display's own refresh, no modes to choose
    const bool was_match = s_.match_refresh, was_vrr = s_.variable_refresh;
    ImGui::Checkbox("Fullscreen at a multiple of 60 Hz (120 Hz on a 144 Hz monitor)", &s_.match_refresh);
    ImGui::Checkbox("Variable refresh (G-Sync, FreeSync: on in the driver too)", &s_.variable_refresh);
    if ((was_match != s_.match_refresh || was_vrr != s_.variable_refresh) && display_.fullscreen()) {
        display_.set_picture(picture_of(s_));
        display_.set_fullscreen(true);  // the mode for the new choice
    }
    if (!display_.mode_note().empty()) ImGui::TextWrapped("%s", display_.mode_note().c_str());
#endif
    ImGui::SeparatorText("The GamePad's screen");
    const bool pro = s_.controller == Controller::pro;
    if (pro) {
        ImGui::TextDisabled("Not shown: the game is given a Pro Controller, and plays on the television alone");
        ImGui::TextDisabled("(Controls page).");
        ImGui::BeginDisabled();
    }
    int screen = int(s_.gamepad_screen);
    ImGui::RadioButton("In a corner", &screen, int(GamePadScreen::inset));
    ImGui::SameLine();
#if defined(QILIN_IOS)
    // (One window on an iPad: no window of its own. No Tab on most: Back and the right stick swap too.)
    ImGui::RadioButton("Swapped in (Back + right stick, or Tab)", &screen, int(GamePadScreen::swap));
#else
    ImGui::RadioButton("A window of its own", &screen, int(GamePadScreen::window));
    ImGui::SameLine();
    ImGui::RadioButton("Swapped in (Tab)", &screen, int(GamePadScreen::swap));
#endif
    ImGui::SameLine();
    ImGui::RadioButton("Hidden", &screen, int(GamePadScreen::hidden));
    s_.gamepad_screen = GamePadScreen(screen);
    if (s_.gamepad_screen == GamePadScreen::inset) {
        int size = int(s_.gamepad_size);
        if (ImGui::SliderInt("Its size", &size, 10, 50, "%d%% of the width", ImGuiSliderFlags_AlwaysClamp)) s_.gamepad_size = unsigned(size);
    }
#if defined(QILIN_IOS)
    ImGui::TextDisabled("The map, the items and the menus the game puts on the GamePad (played with the controller).");
#else
    ImGui::TextDisabled("The map, the items and the menus the game puts on the GamePad: click or drag on it to touch it.");
#endif
    if (pro) ImGui::EndDisabled();
    if (ImGui::Button("Look at the picture")) peek_ = true;
    ImGui::SameLine();
    ImGui::TextDisabled("(any key or button comes back)");

    ImGui::SeparatorText("Enhancements");
    static constexpr const char* kPresets[] = {"original", "low-end", "desktop"};
    if (ImGui::BeginCombo("Preset", s_.preset.c_str())) {
        for (const char* p : kPresets)
            if (ImGui::Selectable(p, s_.preset == p)) apply_preset(s_, p);
        ImGui::EndCombo();
    }
    char label[96];
    ImGui::SeparatorText("Resolution");
    {
        static constexpr const char* kShapes[] = {"off", "auto", "21:9", "32:9"};
        static constexpr const char* kShapeLabels[] = {"Off (16:9, the game's)", "The screen's shape", "21:9", "32:9"};
        int at = -1;
        for (int i = 0; i < 4; ++i)
            if (s_.widescreen == kShapes[i]) at = i;
        if (ImGui::BeginCombo("Widescreen", at >= 0 ? kShapeLabels[at] : s_.widescreen.c_str())) {
            for (int i = 0; i < 4; ++i)
                if (ImGui::Selectable(kShapeLabels[i], i == at)) s_.widescreen = kShapes[i];
            ImGui::EndCombo();
        }
        ImGui::TextDisabled("Wider shows more to each side; the menus and the HUD stay in the middle. From the next start.");
    }
    bool automatic = s_.scale == 0;
    if (ImGui::Checkbox("Match the screen", &automatic)) s_.scale = automatic ? 0 : 100;
    ImGui::SameLine();
    ImGui::TextDisabled("(%u%% of the game's 1920x1080 now)", running_scale_);
    if (!automatic) {
        int scale = int(s_.scale);
        std::snprintf(label, sizeof label, scale == 100 ? "%d%% (the game's own)" : "%d%%", scale);
        if (ImGui::SliderInt("Internal resolution", &scale, 50, 400, label, ImGuiSliderFlags_AlwaysClamp))
            s_.scale = unsigned((scale + 2) / 5 * 5);  // in steps of 5%
    }
    ImGui::TextDisabled("Above 100%%: sharper and smoother. Below: faster (FSR brings it back up). The GPU's work grows with the square.");
    int shadows = int(s_.shadow_resolution);
    if (ImGui::SliderInt("Shadow resolution", &shadows, 50, 400, shadows == 100 ? "%d%% (the game's)" : "%d%%", ImGuiSliderFlags_AlwaysClamp))
        s_.shadow_resolution = unsigned((shadows + 12) / 25 * 25);
    int lights = int(s_.light_resolution);
    if (ImGui::SliderInt("Light and shadow-blur buffers", &lights, 100, 200, lights == 100 ? "%d%% (as the rest)" : "%d%%",
                         ImGuiSliderFlags_AlwaysClamp))
        s_.light_resolution = unsigned((lights + 12) / 25 * 25);
    ImGui::TextDisabled("More lessens the haloes of light round edges.");

    ImGui::SeparatorText("Anti-aliasing and upscaling");
    ImGui::Checkbox("FXAA (smooths the finished picture's edges)", &s_.fxaa);
    ImGui::Checkbox("AMD FSR 1 (upscales to the window, edges kept sharp)", &s_.fsr);
    if (s_.fsr) {
        int sharp = int(s_.fsr_sharpness);
        if (ImGui::SliderInt("FSR sharpening", &sharp, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.fsr_sharpness = unsigned(sharp);
        if (s_.look != host::Look::plain || s_.scaling == host::Scaling::integer)
            ImGui::TextDisabled("FSR works with the plain look, not integer scaling.");
    }

    ImGui::SeparatorText("Textures and effects");
    float lod = float(s_.lod_bias) / 4.0f;
    if (ImGui::SliderFloat("Texture LOD bias", &lod, -2.0f, 2.0f, lod == 0.0f ? "0 (the game's)" : "%+.2f", ImGuiSliderFlags_AlwaysClamp))
        s_.lod_bias = int(std::lround(lod * 4.0f));
    ImGui::TextDisabled("Below 0: sharper textures in the distance (they may shimmer).");
    int bloom = int(s_.bloom);
    if (ImGui::SliderInt("Bloom", &bloom, 0, 150, bloom == 100 ? "%d%% (the game's)" : "%d%%", ImGuiSliderFlags_AlwaysClamp))
        s_.bloom = unsigned(bloom);
    ImGui::TextDisabled("The glow round bright things: 80-90%% takes the edge off it.");
    const float limit = display_.gpu().max_anisotropy;
    ImGui::BeginDisabled(limit <= 1.0f);
    static constexpr unsigned kAniso[] = {1, 2, 4, 8, 16};
    std::snprintf(label, sizeof label, "%ux", s_.anisotropy);
    if (ImGui::BeginCombo("Anisotropic filtering", label)) {
        for (unsigned a : kAniso) {
            if (float(a) > limit && a > 1) continue;
            std::snprintf(label, sizeof label, a == 1 ? "%ux (the console's)" : "%ux", a);
            if (ImGui::Selectable(label, s_.anisotropy == a)) s_.anisotropy = a;
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (limit <= 1.0f) ImGui::TextDisabled("This GPU has no anisotropic filtering.");

    ImGui::SeparatorText("Graphics device");
    const std::string chosen = s_.gpu.empty() ? "The best one" : s_.gpu;
    if (ImGui::BeginCombo("Device", chosen.c_str())) {
        if (ImGui::Selectable("The best one", s_.gpu.empty())) s_.gpu.clear();
        for (const std::string& name : display_.gpu().usable)
            if (ImGui::Selectable(name.c_str(), name == s_.gpu)) s_.gpu = name;
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("In use: %s. A change takes effect the next time the game starts.", display_.device_name().c_str());
}

void Menu::game_page() {
    ImGui::SeparatorText("Sound");
    int volume = int(s_.volume);
    if (ImGui::SliderInt("Volume", &volume, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) s_.volume = unsigned(volume);
    ImGui::Checkbox("Silent while another window is in front", &s_.mute_unfocused);

    ImGui::SeparatorText("The Wii U's own settings (read the next time the game starts)");
    const auto combo = [](const char* label, std::string& value, const char* const* names, const char* const* labels, int n) {
        int at = 0;
        for (int i = 0; i < n; ++i)
            if (value == names[i]) at = i;
        if (ImGui::BeginCombo(label, labels[at])) {
            for (int i = 0; i < n; ++i)
                if (ImGui::Selectable(labels[i], i == at)) value = names[i];
            ImGui::EndCombo();
        }
    };
    combo("Language", s_.language, kLanguages, kLanguageLabels, 5);
    combo("TV sound", s_.tv_sound, kTvSound, kTvSoundLabels, 3);

    ImGui::SeparatorText("About");
    ImGui::TextWrapped("The Wind Waker HD QilinRecomp %s: a static recompilation, the game's own code compiled for this computer.",
                       WINDWAKERHD_VERSION);
    ImGui::TextWrapped("Graphics: Vulkan. Window, sound and input: SDL3 (zlib). Menu: Dear ImGui (MIT).");
    ImGui::TextWrapped("Settings file: %s", qilin::utf8_path(settings_file(folder_)).c_str());
    ImGui::TextWrapped("Saves and the pipeline cache: %s", qilin::utf8_path(folder_).c_str());
}

}  // namespace windwaker
