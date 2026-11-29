#include "title.hpp"

#include <algorithm>
#include <vector>

#include "wua.hpp"

namespace qilin {

namespace {

namespace fs = std::filesystem;

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

bool ends_with_nocase(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() &&
           std::equal(suffix.begin(), suffix.end(), s.end() - static_cast<std::ptrdiff_t>(suffix.size()),
                      [](char x, char y) { return x == lower(y); });
}

bool has_extension(const fs::path& path, std::string_view extension) {
    const auto ext = path.extension().u8string();
    return ends_with_nocase(std::string_view(reinterpret_cast<const char*>(ext.data()), ext.size()), extension);
}

// The executable in a .wua: <title>/code/<name>.rpx, exactly one.
std::expected<const Wua::Entry*, std::string> find_rpx(const Wua& wua, const std::string& title) {
    std::vector<const Wua::Entry*> found;
    for (const Wua::Entry& e : wua.entries()) {
        if (!e.file || !ends_with_nocase(e.path, ".rpx")) continue;
        const size_t first = e.path.find('/'), last = e.path.rfind('/');
        if (first == e.path.npos || e.path.find('/', first + 1) != last) continue;  // not <title>/<folder>/<file>
        if (!ends_with_nocase(e.path.substr(0, last), "/code")) continue;
        if (!title.empty() && e.path.substr(0, first) != title) continue;
        found.push_back(&e);
    }
    if (found.empty()) return std::unexpected(std::string("no <title>/code/*.rpx inside"));
    if (found.size() > 1) {
        std::string list;
        for (const Wua::Entry* e : found) list += "\n  " + e->path;
        return std::unexpected("more than one executable; choose its folder with --title:" + list);
    }
    return found[0];
}

std::expected<Rpx, std::string> from_wua(const fs::path& path, const std::string& title) {
    auto wua = Wua::open(path);
    if (!wua) return std::unexpected(wua.error());
    auto rpx = find_rpx(*wua, title);
    if (!rpx) return std::unexpected(rpx.error());
    auto bytes = wua->read(**rpx);
    if (!bytes) return std::unexpected(bytes.error());
    return Rpx::parse(*bytes);
}

}  // namespace

std::expected<GameFiles, std::string> open_game_files(const fs::path& game, const std::string& title) {
    GameFiles files;
    std::error_code ec;
    if (fs::is_directory(game, ec)) {
        // The dump's folder, or its code/ folder.
        files.folder = fs::is_directory(game / "code", ec) ? game : game.parent_path();
        return files;
    }
    if (has_extension(game, ".wua")) {
        auto wua = Wua::open(game);
        if (!wua) return std::unexpected(wua.error());
        auto rpx = find_rpx(*wua, title);
        if (!rpx) return std::unexpected(rpx.error());
        files.title = (*rpx)->path.substr(0, (*rpx)->path.find('/'));
        files.wua = std::make_shared<Wua>(std::move(*wua));
        return files;
    }
    // The .rpx itself: its folder is code/, in a dump's folder.
    files.folder = game.parent_path().parent_path();
    return files;
}

std::expected<Rpx, std::string> load_game_rpx(const fs::path& game, const std::string& title) {
    std::error_code ec;
    if (fs::is_directory(game, ec)) {
        // A dump's folder (code/, content/, meta/), or code/ itself.
        fs::path code = game / "code";
        if (!fs::is_directory(code, ec)) code = game;
        std::vector<fs::path> found;
        for (fs::directory_iterator it(code, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec) && has_extension(it->path(), ".rpx"))
                found.push_back(it->path());
        if (found.size() != 1) {
            const auto name = code.u8string();
            return std::unexpected("expected one .rpx in " + std::string(name.begin(), name.end()) +
                                   ", found " + std::to_string(found.size()));
        }
        return Rpx::load(found[0]);
    }
    if (has_extension(game, ".wua")) return from_wua(game, title);
    return Rpx::load(game);
}

}  // namespace qilin
