# The game's details for the packaging scripts (sourced), as the other Qilin recomps' games.sh (Ridge Racer 7's, Toy
# Commander's). Everything game-specific in the macOS download comes from here: the README templates' @NAME@ places
# (fill) and kit/game.txt (write_game_txt), which is all the launcher knows about the game
# (tools/player-kit/launcher/ADOPTING.md).
#
# `game` is the per-user data folder's name, qilin/windwakerhd, which the game itself uses (host/src/paths.cpp): the
# launcher's remembered copy and build cache sit beside the player's saves and settings.
game=windwakerhd
REPO="Qilin1066/WindWakerHD--QilinRecomp"
TITLE="The Wind Waker HD"; PACKAGE="WindWakerHD--QilinRecomp"; EXE="windwakerhd.exe"; BOOT="cking.rpx"
BUILD_TITLE="The Wind Waker HD (Europe/Australia)"; PRODUCT="WUP-P-BCZP"; DISC_VERSION="0"
RELEASE="the Europe/Australia release, WUP-P-BCZP, title version 0 (no update applied)"
STUDIO="Nintendo, Wii U, 2013"
FULL_TITLE="The Legend of Zelda: The Wind Waker HD"
# How many files the lifted code is spread over (qilin lift --files) and what one compile needs at its peak: see
# write_game_txt.
LIFT_FILES=64
COMPILE_MEMORY_MB=3000
# Fills a template's @NAME@ places with the game's details.
fill() {
    sed -e "s|@GAME@|$game|g" -e "s|@FULL_TITLE@|$FULL_TITLE|g" -e "s|@TITLE@|$TITLE|g" -e "s|@PACKAGE@|$PACKAGE|g" -e "s|@EXE@|$EXE|g" \
        -e "s|@BOOT@|$BOOT|g" -e "s|@BUILD_TITLE@|$BUILD_TITLE|g" -e "s|@RELEASE@|$RELEASE|g" -e "s|@STUDIO@|$STUDIO|g" \
        -e "s|@REPO@|$REPO|g" -e "s|@COMPILE_MEMORY_MB@|$COMPILE_MEMORY_MB|g" "$1"
}
# Writes kit/game.txt, one name=value a line:
#   write_game_txt <file> <exe> <compiler> [<compiler_args>]
# Every key is written, the launcher's defaults too, so the file says the whole story: the game's names, the data it
# builds from (the player's copy: a .wua, or the cking.rpx in an extracted copy's code folder, beside its content
# folder; `qilin identify` checks it is the supported build), how it is recompiled, what a compile needs, how the game
# starts (windwakerhd <copy>), and where releases are published (tags vX.Y.Z).
#
# The steps, as CMake builds the game (QILIN_GAME):
#   1. qilin lift: the game's executable to C++ in work/gen, in 64 files of about the same number of instructions;
#   2. qilin shaders: the game's shaders, translated to SPIR-V into work/windwakerhd.shaders, and --cpp
#      work/gen/shaders.cpp, which builds that file into the game (on the Mac and the iPad alike: an iPad app can't
#      have files put beside it after it is signed).
# Both write the same text every time for the same copy, so a second build recompiles nothing (qilin lift leaves
# unchanged files alone; shaders.cpp names the shaders by their SHA-256).
#
# compile_memory_mb: the lifted files are about 4.5 MB of C++ each (290 MB in 64), and CMake's Windows build allows a
# gigabyte or more a file (CMakeLists.txt, QILIN_MSVC_JOBS); 3000 leaves room for Apple's clang, whose peak on these
# files hasn't been measured, and for a larger file after a lifter change.
#
# old_files: none. Before this download the game was built only in a clone of the source (Play Wind Waker HD.bat,
# tools/build-windwakerhd.ps1, which build into build-clang or build-game there), never into a download folder.
write_game_txt() {
    {
        printf 'game=%s\ntitle=%s\nexe=%s\nboot=%s\n' "$game" "$TITLE" "$2" "$BOOT"
        printf 'build=%s\nproduct=%s\ndisc_version=%s\nrelease=%s\n' "$BUILD_TITLE" "$PRODUCT" "$DISC_VERSION" "$RELEASE"
        printf 'package=%s\nrepo=%s\nrelease_tag_prefix=v\nrelease_asset_prefix=%s-\n' "$PACKAGE" "$REPO" "$PACKAGE"
        printf 'input=file\ninput_extensions=wua;rpx\ninput_noun=game\n'
        printf 'input_hint=Choose your copy of the game: its .wua, or the cking.rpx in the code folder of an extracted copy (with its content folder beside code).\n'
        printf 'identify={qilin} identify {input} --json\n'
        printf 'step.1={qilin} lift {input} -o {gen} --files %s\n' "$LIFT_FILES"
        printf 'step.2={qilin} shaders {input} -o {work}/windwakerhd.shaders --cpp {gen}/shaders.cpp\n'
        printf 'compile_memory_mb=%s\nbuild_space_mb=4096\ncache_mb=2048\nrun_args={input}\n' "$COMPILE_MEMORY_MB"
        printf '# Nothing from before the launcher is in a download folder (the .bat files build in a clone of the source).\n'
        printf 'old_files=\nold_input_file=\n'
        printf 'compiler=%s\n' "$3"
        if [ -n "${4:-}" ]; then printf 'compiler_args=%s\n' "$4"; fi
    } > "$1"
}
