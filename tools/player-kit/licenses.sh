# The licences the macOS download carries besides MoltenVK's (sourced by package-macos.sh), as the other Qilin recomps'
# licenses.sh: project_licenses <LICENSES folder>, with $root (the source), $build (the build folder), $PACKAGE and
# $NOTO_OFL (Noto Sans's licence, fetched by the workflow) set.
#   <PACKAGE>/LICENSE.txt     this project (GPL-3.0)
#   SDL3/, Dear ImGui/, Vulkan-Headers/, volk/
#                             what the launcher and the game's runtime are built with
#   Zstandard/                its decoder reads the game's .wua and the translated shaders (BSD)
#   Noto Sans/                the font given to the game as the console's system font, built into the runtime (SIL
#                             Open Font Licence 1.1)
#   FidelityFX-FSR/           AMD FSR 1's shaders, compiled into the runtime (MIT; THIRD-PARTY-NOTICES.md)
# Each comes from the source CMake fetched (FETCHCONTENT_SOURCE_DIR_<NAME> if the build was given one).
project_licenses() {
    lic=$1
    source_of() {  # <FetchContent name, upper case> <its folder in _deps>
        dir=$(sed -n "s/^FETCHCONTENT_SOURCE_DIR_$1:PATH=//p" "$build/CMakeCache.txt")
        [ -n "$dir" ] || dir="$build/_deps/$2"
        printf '%s\n' "$dir"
    }
    mkdir -p "$lic/$PACKAGE" "$lic/SDL3" "$lic/Dear ImGui" "$lic/Vulkan-Headers" "$lic/volk" "$lic/Zstandard" "$lic/Noto Sans" \
             "$lic/FidelityFX-FSR"
    cp "$root/LICENSE" "$lic/$PACKAGE/LICENSE.txt"  # GPL-3.0
    cp "$(source_of SDL3 sdl3-src)/LICENSE.txt" "$lic/SDL3/LICENSE.txt"
    cp "$(source_of IMGUI imgui-src)/LICENSE.txt" "$lic/Dear ImGui/LICENSE.txt"
    cp "$(source_of VULKANHEADERS vulkanheaders-src)/LICENSE.md" "$lic/Vulkan-Headers/LICENSE.md"
    cp "$(source_of VOLK volk-src)/LICENSE.md" "$lic/volk/LICENSE.md"
    cp "$(source_of ZSTD zstd-src)/LICENSE" "$lic/Zstandard/LICENSE.txt"
    cp "${NOTO_OFL:?set NOTO_OFL to the Noto Sans OFL.txt}" "$lic/Noto Sans/OFL.txt"
    cat > "$lic/Noto Sans/ABOUT.txt" <<'EOF'
Noto Sans (Regular, hinted), from the Noto project
(https://github.com/notofonts/latin-greek-cyrillic), is built into the
game's runtime unchanged: the game asks the console for its standard
system font, and is given this one in its place. It is under the SIL Open
Font License, version 1.1 (OFL.txt here).
EOF
    cp "$root/THIRD-PARTY-NOTICES.md" "$lic/FidelityFX-FSR/THIRD-PARTY-NOTICES.md"
    for f in "$lic/$PACKAGE/LICENSE.txt" "$lic/SDL3/LICENSE.txt" "$lic/Dear ImGui/LICENSE.txt" "$lic/Vulkan-Headers/LICENSE.md" \
             "$lic/volk/LICENSE.md" "$lic/Zstandard/LICENSE.txt" "$lic/Noto Sans/OFL.txt" "$lic/FidelityFX-FSR/THIRD-PARTY-NOTICES.md"; do
        [ -s "$f" ] || { echo "no licence text: $f" >&2; exit 1; }
    done
    grep -q 'SIL Open Font License' "$lic/Noto Sans/OFL.txt" || { echo "Noto Sans's licence isn't the OFL: $NOTO_OFL" >&2; exit 1; }
}
