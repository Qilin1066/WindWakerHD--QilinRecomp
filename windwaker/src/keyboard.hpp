// The software keyboard (swkbd: naming Link, writing a Tingle Bottle), on
// the player's own keyboard: the game side (offline.cpp's swkbd calls) opens
// a request; the window's settings menu shows it and types into it (SDL's
// text input, which also raises a touch keyboard where there is one), and
// says OK (Enter) or cancel (Esc). Text is UTF-8 here; the game's is UTF-16.
#pragma once

#include <cstdint>
#include <string>

namespace windwaker::keyboard {

enum class Decision : uint8_t { None, Ok, Cancel };

struct Request {
    bool open = false;
    std::string text, hint;
    uint32_t max_length = 0;  // in UTF-16 units; 0: no limit
    bool password = false;
    uint64_t serial = 0;      // a new number each time one opens
};

// The game's side.
void open(std::string text, std::string hint, uint32_t max_length, bool password);
void close();
std::string text();
void set_text(std::string text);
Decision decision();

// The window's side.
Request current();
void submit(const std::string& text, Decision d);  // the text so far, and Enter or Esc if pressed

// UTF-16 (big-endian, NUL-ended, as in the game's memory) to and from UTF-8.
std::string from_guest_utf16(uint32_t address, uint32_t max_units = 1024);
// Writes `s` as UTF-16 big-endian with a NUL, at most `max_units` units before it.
void to_guest_utf16(const std::string& s, uint32_t address, uint32_t max_units);
size_t utf16_length(const std::string& s);

}  // namespace windwaker::keyboard
