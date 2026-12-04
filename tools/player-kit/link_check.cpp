// Stands in for the code `qilin lift` and `qilin shaders --cpp` make from the
// player's own copy of the game (an empty program, no shaders), so that the
// game's program (windwaker/src/main.cpp and everything it links) links
// without it: the player kit's checks link it with the kit's archives as the
// launcher links the lifted code (CMake's windwakerhd_kit_link_check, and
// tools/player-kit/check-macos.sh and check-ios-kit.sh). Started with no
// game, the program stops at once with its usage (exit 2).
#include <cstdint>
#include <span>

#include "qilin/rt/system.hpp"

namespace qilin::gen {
extern const ::qilin::rt::Program kProgram;
extern const ::qilin::rt::Program kProgram = {{}, {}, ""};
}  // namespace qilin::gen

namespace windwaker {
std::span<const uint8_t> built_in_shaders() { return {}; }
}  // namespace windwaker
