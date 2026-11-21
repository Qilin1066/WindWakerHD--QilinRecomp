// The game's executable, however the player holds their copy: the .rpx
// itself, a dump's folder (the one holding code/), or a .wua archive.
// Runtime code: no std::format.
#pragma once

#include <expected>
#include <filesystem>
#include <memory>
#include <string>

#include "rpx.hpp"
#include "wua.hpp"

namespace qilin {

// `title` picks a top-level folder of a .wua that holds more than one title
// with an executable; empty: there must be exactly one.
std::expected<Rpx, std::string> load_game_rpx(const std::filesystem::path& game, const std::string& title = {});

// Where the title's files are: in a .wua (under the title's own folder), or
// in a dump's folder (holding code/, content/ and meta/). Exactly one of
// `wua` and `folder` is set.
struct GameFiles {
    std::shared_ptr<Wua> wua;
    std::string title;             // the .wua's folder for the title: "<title id>_v<version>"
    std::filesystem::path folder;  // the dump's folder
};
std::expected<GameFiles, std::string> open_game_files(const std::filesystem::path& game, const std::string& title = {});

}  // namespace qilin
