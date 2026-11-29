#include "build.hpp"
#include "input.hpp"
#include "json.hpp"
#include "kit_text.hpp"
#include "platform.hpp"
#include "update.hpp"

#include <windows.h>

#include <array>
#include <cstring>

namespace qilin::launcher {
namespace fs = std::filesystem;

namespace {

fs::path powershell() {
    return from_utf8(environment("SystemRoot")) / "System32/WindowsPowerShell/v1.0/powershell.exe";
}

const fs::path source = from_utf8(WINDWAKER_LAUNCHER_SOURCE_DIR);

std::string line(const fs::path& file) {
    const auto text = read_file(file);
    if (!text) return {};
    std::string_view value = *text;
    if (value.starts_with("\xEF\xBB\xBF")) value.remove_prefix(3);
    return std::string(trim(value));
}

bool same_file(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec);
}

fs::path remembered_game(const Kit& kit) {
    const std::string selected = line(kit.disc_file());
    if (!selected.empty()) return from_utf8(selected);
    for (const char* name : {"build-clang", "build-game"}) {
        const std::string previous = line(source / name / "game-path.txt");
        if (!previous.empty()) return from_utf8(previous);
    }
    return {};
}

fs::path built_game(const fs::path& input) {
    for (const char* name : {"build-clang", "build-game"}) {
        const fs::path dir = source / name;
        if (!same_file(from_utf8(line(dir / "game-path.txt")), input)) continue;
        std::error_code ec;
        for (const auto& executable : {dir / "Release/windwakerhd.exe", dir / "windwakerhd.exe"})
            if (fs::is_regular_file(executable, ec)) return executable;
    }
    return {};
}

fs::path git_exe() {
    std::array<wchar_t, 32768> path{};
    const DWORD size = SearchPathW(nullptr, L"git.exe", nullptr, static_cast<DWORD>(path.size()), path.data(), nullptr);
    if (size > 0 && size < path.size()) return fs::path(path.data());
    return from_utf8(environment("ProgramFiles")) / "Git/cmd/git.exe";
}

std::expected<std::string, std::string> git(const Kit& kit, std::vector<std::string> args) {
    std::error_code ec;
    fs::create_directories(kit.work, ec);
    if (ec) return std::unexpected("Can't create " + show(kit.work) + ".");
    auto command = tool(git_exe(), std::move(args), source, kit.work / "git-output.txt");
    command.err = kit.work / "git-errors.txt";
    const auto result = run(command);
    if (!result) return std::unexpected("Git could not start: " + result.error() + ".");
    if (*result != 0) return std::unexpected("Git failed: " + tail(command.err, 6));
    return line(command.out);
}

}  // namespace

bool input_name_ok(const Kit&, const fs::path& input) {
    std::error_code ec;
    if (fs::is_directory(input, ec)) return true;
    const auto extension = show(input.extension());
    return _stricmp(extension.c_str(), ".wua") == 0 || _stricmp(extension.c_str(), ".rpx") == 0;
}

InputCheck check_input(const Kit& kit, const fs::path& input) {
    InputCheck result;
    std::error_code ec;
    if (!fs::exists(input, ec) || !input_name_ok(kit, input)) {
        result.message = "Choose a .wua or an extracted Wii U game folder.";
        return result;
    }
    if (_stricmp(show(input.extension()).c_str(), ".wua") != 0) {
        const fs::path dump = fs::is_directory(input / "code", ec) ? input
                           : fs::is_directory(input, ec) ? input.parent_path() : input.parent_path().parent_path();
        if (!fs::is_directory(dump / "content", ec)) {
            result.message = "The extracted game must include its content folder.";
            return result;
        }
    }

    fs::create_directories(kit.work, ec);
    if (ec) {
        result.message = "Can't create " + show(kit.work) + ".";
        return result;
    }
    auto command = tool(from_utf8(WINDWAKER_LAUNCHER_QILIN), {"identify", show(input), "--json"},
                        source, kit.work / "identify.json");
    command.err = kit.work / "identify.log";
    const auto status = run(command);
    const auto parsed = json::parse(read_file(command.out).value_or(""));
    if (!status || !parsed || (*status != 0 && *status != 2 && *status != 3) ||
        parsed->bool_or("ok", *status != 0) != (*status == 0)) {
        result.message = "The game check failed. See identify.log.";
        return result;
    }
    result.ok = *status == 0;
    result.message = std::string(parsed->string_or("message", kit.title));
    return result;
}

std::expected<std::string, std::string> build_identity(const Kit& kit) {
    if (line(kit.disc_file()).empty()) {
        const auto input = remembered_game(kit);
        if (!input.empty() && fs::exists(input)) {
            if (const auto saved = write_file(kit.disc_file(), show(input)); !saved)
                return std::unexpected(saved.error());
        }
    }
    return git(kit, {"rev-parse", "HEAD"});
}

bool up_to_date(const Kit& kit, const std::string& identity) {
    const auto input = remembered_game(kit);
    const auto recorded = read_file(kit.work / "source-revision.txt");
    return !input.empty() && !built_game(input).empty() && (!recorded || trim(*recorded) == identity);
}

std::expected<void, std::string> build_game(const Kit& kit, const fs::path& input, BuildProgress& progress,
                                           const std::atomic<bool>& cancel, const BuildOptions& options) {
    if (cancel) return std::unexpected("The build was stopped.");
    progress.stage = Stage::Recompiling;
    progress.total = 1;
    auto command = tool(powershell(),
                        {"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File",
                         show(source / "tools/build-windwakerhd.ps1"), "-Game", show(input)},
                        source, kit.build_log());
    if (!options.use_cache) command.args.push_back("-Clean");
    const auto status = run(command);
    if (cancel) return std::unexpected("The build was stopped.");
    if (!status || *status != 0 || built_game(input).empty())
        return std::unexpected("Building Wind Waker HD failed. See build.log.");
    const auto revision = build_identity(kit);
    if (!revision) return std::unexpected(revision.error());
    const auto recorded = write_file(kit.work / "source-revision.txt", *revision);
    if (!recorded) return recorded;
    progress.done = 1;
    progress.stage = Stage::Done;
    return {};
}

std::expected<Command, std::string> game_command(const Kit& kit, const fs::path& input) {
    const auto executable = built_game(input);
    if (executable.empty()) return std::unexpected("Build the game for this copy first.");
    Command command = tool(executable, {show(input)}, executable.parent_path(), kit.run_log());
    command.err = kit.run_errors();
    command.build_tool = false;
    return command;
}

std::expected<UpdateCheck, std::string> check_for_update(const Kit& kit) {
    if (const auto fetched = git(kit, {"fetch", "--quiet"}); !fetched) return std::unexpected(fetched.error());
    const auto head = git(kit, {"rev-parse", "HEAD"});
    if (!head) return std::unexpected(head.error());
    const auto upstream = git(kit, {"rev-parse", "@{upstream}"});
    if (!upstream) return std::unexpected(upstream.error());
    if (*head == *upstream) return UpdateCheck{std::nullopt, "Your source checkout is up to date."};
    const auto ancestor = git(kit, {"merge-base", "HEAD", *upstream});
    if (!ancestor || *ancestor != *head)
        return std::unexpected("The checkout can't be updated with a fast-forward. Review your Git branch.");
    Release next;
    next.tag = *upstream;
    return UpdateCheck{next, "A source update is available. The launcher will rebuild the game after applying it."};
}

std::expected<fs::path, std::string> install_update(const Kit& kit, const Release& release, UpdateProgress& progress,
                                                   const std::atomic<bool>& cancel) {
    if (cancel) return std::unexpected("The update was stopped.");
    progress.unpacking = true;
    const auto updated = git(kit, {"merge", "--ff-only", release.tag});
    if (!updated) return std::unexpected(updated.error());
    const auto marked = write_file(kit.work / "source-revision.txt", "rebuild");
    if (!marked) return std::unexpected(marked.error());
    return kit.launcher;
}

void clean_after_update(const Kit&) {}

bool start_detached(const fs::path& executable, const fs::path& cwd) {
    // Wait until the program holding the single-instance lock has exited.
    auto command = tool(powershell(), {"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File",
        show(source / "tools/restart-windwaker-launcher.ps1"), show(executable), std::to_string(GetCurrentProcessId())}, cwd, {});
    command.build_tool = false;
    return Process::start(command).has_value();
}

std::string show_bytes(std::uintmax_t bytes) {
    return std::to_string(bytes / (1024 * 1024)) + " MiB";
}

}  // namespace qilin::launcher
