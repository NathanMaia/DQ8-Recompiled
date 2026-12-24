// The launcher's command line and the lines it prints: what each option asks
// for, the progress and status text, what a tool check reports, and where the
// settings and the workspace are kept.
#pragma once

#include "launcher_pipeline.h"
#include "launcher_tools.h"

#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace dq8::launcher {

// The exit status for --play when there is no finished build to start.
inline constexpr int kExitNotBuilt = 40;

// What the command line asked for. Under --play, unknown arguments are game
// arguments, and so is everything after "--".
struct CommandLine {
    std::string repo, disc, workspace, snapshotDir, previewDir;
    int jobs = 0; // 0 is the default
    bool smoke = false, build = false, prepare = false, play = false, help = false;
    std::vector<std::string> gameArgs;
    std::string error; // the usage text when the arguments do not make sense
};
// Takes the arguments without the program's name. "--name value" and
// "--name=value" both work.
CommandLine parseCommandLine(const std::vector<std::string> &args);

// "progress 0.250 Copy the disc's files": a step's progress line. The fraction
// is clamped to 0..1, shown with three decimals or as 0 and 1; line breaks in
// `text` go.
std::string progressLine(double fraction, const std::string &text);
// "wrong-input <id> <reason>" on one line: an input the launcher refuses.
std::string wrongInputLine(const std::string &id, const std::string &reason);
// The status line of a --prepare run: the running step with its detail and
// time left, else the last finished step, else "Starting".
std::string prepareStatus(const std::array<StageState, kStageCount> &stages);
// The lines that tell a player what is missing: the report's instructions, its
// install command, then the tools still missing. Optional tools are left out.
std::vector<std::string> toolProblemLines(const ToolReport &report);
// The exit status for the game's own exit code: on POSIX a signal (a negative
// code) reads as 128 plus its number, as a shell reports it.
int guestExitStatus(int code);

// The data folder from RecompLauncher's value for it (nullptr when unset). A
// value of only spaces is no folder.
std::filesystem::path recompLauncherData(const char *value);
// launcher.ini in the data folder, or in the preferences folder without one.
std::filesystem::path launcherIniPath(const std::filesystem::path &data, const std::filesystem::path &prefFolder);
// The workspace: the command line's, else the data folder's, else the saved
// one's, else `fallback`.
std::string workspaceFor(const std::string &cli, const std::filesystem::path &data, const std::string &saved,
                         const std::string &fallback);

} // namespace dq8::launcher
