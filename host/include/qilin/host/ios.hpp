// iPadOS and iOS (QILIN_IOS builds only, CMakeLists.txt): what the system
// needs that the desktops don't, as the other Qilin recomps' ports have it
// (Toy Commander's, Ridge Racer 7's, Mario Kart Double Dash's). The game's
// side is in windwaker/src/main.cpp (the game from Documents, the self
// test); the kit and the app are tools/player-kit/ios*. docs/platforms.md
// has the design.
//
// Runtime code: no std::format.
#pragma once

#include <cstddef>
#include <filesystem>

namespace qilin::host::ios {

// First thing in main: SDL's hints for a full-screen game (landscape, the
// home indicator hidden and the screen's edges kept for the game), SDL's
// video (for messages before the window opens), the data folder made, and
// stderr moved into it as windwakerhd.log (the last start's is
// windwakerhd.old.log, as on the desktops), unless QILIN_LOG=console.
// Returns the log's path (empty: stderr kept).
std::filesystem::path start();

// QILIN_IOS_SELFTEST=1 (CI, in the Simulator): the start-up runs as far as
// it can without the game, logging instead of showing messages, then opens
// the window and draws with MoltenVK (self_test_display).
bool self_test();

// The app's Documents folder: what the Files app shows as On My iPad, The
// Wind Waker HD. The game (its .wua, or its extracted folder) goes there.
std::filesystem::path documents();

// A message with one button, waited for. In the self test: logged only.
void tell(const char* title, const char* text);
// A message with two buttons: true for `yes`. In the self test: logged, false.
bool ask(const char* title, const char* text, const char* yes, const char* no);
// For rt::on_fatal and the host's die(): what stopped the game, shown before
// the app ends (nobody sees an app's stderr).
void show_fatal(const char* message);

// The main thread's stack is 1 MB on iOS; the desktops give the window's
// thread 8 MB or more (16 MB on Windows). The game's own threads have 16 MB
// stacks of their own already (kernel.cpp), but the window's thread, which
// runs the start-up and the settings menu, is given room as on a desktop all
// the same: runs body(arg) on a stack of `bytes` of its own, still on the
// main thread (UIKit's and SDL's), and returns what it returns. body must
// not throw.
int run_on_big_stack(int (*body)(void*), void* arg, size_t bytes);

// The self test's second half: the window, MoltenVK's device and a few
// frames presented. Ends the program (exit code 0), or through die().
[[noreturn]] void self_test_display();

}  // namespace qilin::host::ios
