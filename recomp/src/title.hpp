// The game's executable, however the player holds their copy: the .rpx
// itself, a dump's folder (the one holding code/), or a .wua archive.
// Runtime code: no std::format.
#pragma once

#include <expected>
#include <filesystem>
#include <string>

#include "rpx.hpp"

namespace qilin {

// `title` picks a top-level folder of a .wua that holds more than one title
// with an executable; empty: there must be exactly one.
std::expected<Rpx, std::string> load_game_rpx(const std::filesystem::path& game, const std::string& title = {});

}  // namespace qilin
