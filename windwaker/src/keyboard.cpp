#include "keyboard.hpp"

#include <mutex>

#include "qilin/rt/system.hpp"

namespace windwaker::keyboard {

using namespace qilin;

namespace {

std::mutex g_mutex;
Request g_request;
Decision g_decision = Decision::None;

// UTF-8 to code points, and back; malformed bytes become U+FFFD.
std::u32string decode(const std::string& s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        const size_t n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + n > s.size()) {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        char32_t c = n == 1 ? b : b & (0x7Fu >> n);
        for (size_t k = 1; k < n; ++k) c = (c << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
        out.push_back(c);
        i += n;
    }
    return out;
}
void encode(char32_t c, std::string& out) {
    if (c < 0x80) {
        out.push_back(static_cast<char>(c));
    } else if (c < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (c >> 6)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else if (c < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (c >> 12)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (c >> 18)));
        out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
    }
}

}  // namespace

void open(std::string text, std::string hint, uint32_t max_length, bool password) {
    const std::lock_guard g(g_mutex);
    const uint64_t serial = g_request.serial + 1;
    g_request = {true, std::move(text), std::move(hint), max_length, password, serial};
    g_decision = Decision::None;
}
void close() {
    const std::lock_guard g(g_mutex);
    g_request.open = false;
    g_decision = Decision::None;
}
std::string text() {
    const std::lock_guard g(g_mutex);
    return g_request.text;
}
void set_text(std::string t) {
    const std::lock_guard g(g_mutex);
    g_request.text = std::move(t);
}
Decision decision() {
    const std::lock_guard g(g_mutex);
    return g_decision;
}
Request current() {
    const std::lock_guard g(g_mutex);
    return g_request;
}
void submit(const std::string& t, Decision d) {
    const std::lock_guard g(g_mutex);
    if (!g_request.open) return;
    g_request.text = t;
    if (d != Decision::None) g_decision = d;
}

size_t utf16_length(const std::string& s) {
    size_t n = 0;
    for (char32_t c : decode(s)) n += c >= 0x10000 ? 2 : 1;
    return n;
}

std::string from_guest_utf16(uint32_t address, uint32_t max_units) {
    std::string out;
    if (!address) return out;
    for (uint32_t i = 0; i < max_units; ++i) {
        char32_t c = rt::peek16(address + 2 * i);
        if (c == 0) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < max_units) {
            const char32_t lo = rt::peek16(address + 2 * (i + 1));
            if (lo >= 0xDC00 && lo < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        encode(c, out);
    }
    return out;
}

void to_guest_utf16(const std::string& s, uint32_t address, uint32_t max_units) {
    uint32_t n = 0;
    for (char32_t c : decode(s)) {
        if (c >= 0x10000) {
            if (n + 2 > max_units) break;
            c -= 0x10000;
            rt::poke16(address + 2 * n++, static_cast<uint16_t>(0xD800 + (c >> 10)));
            rt::poke16(address + 2 * n++, static_cast<uint16_t>(0xDC00 + (c & 0x3FF)));
        } else {
            if (n + 1 > max_units) break;
            rt::poke16(address + 2 * n++, static_cast<uint16_t>(c));
        }
    }
    rt::poke16(address + 2 * n, 0);
}

}  // namespace windwaker::keyboard
