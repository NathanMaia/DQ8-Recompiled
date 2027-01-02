// The launcher's folder layout: where the logs go, how a workspace an older launcher left behind is tidied, and how
// a finished build's outputs are cleared so the next build starts from what it must. None of it reads or writes the
// player's files: Extracted_Usa and its saves (mc0, mc1) are never touched.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace dq8::launcher {

// Where the logs go: workspace/logs when a payload is in use, since the workspace then holds the player's files; the
// workspace itself in a checkout, where developers have always found them.
std::filesystem::path logsFolder(const std::filesystem::path &workspace, bool hasPayload);

// Brings a workspace an older launcher left in its layout up to date. It acts only when repo holds the owner marker,
// so a checkout's workspace is never touched:
//   - creates workspace/logs;
//   - moves dq8.log, dq8.previous.log, launcher.log, launcher-vcvars.log and launcher-step.bat from the workspace's
//     root into it, replacing the ones there. An older version may write the root again, so the root's file is the newer
//     one; a file in logs that is newer stays, and the root's stays where it is. Only regular files move, never links;
//   - removes workspace/mods/movies, then workspace/mods, each only when empty, with remove() and never remove_all.
//     A link or junction is left alone.
// A failing item is skipped and the rest go on. Returns a summary for the log, one line per item; empty when the
// marker is missing.
std::string tidyWorkspace(const std::filesystem::path &workspace, const std::filesystem::path &repo);

// What cleanBuild did.
struct CleanResult {
    uint64_t bytes = 0u;               // freed
    uint64_t files = 0u;               // deleted
    std::vector<std::string> failures; // what could not be deleted, and why; a link left in place is not a failure
    // A stamp stayed, so nothing after it was deleted. The build's next run starts over from the stamps.
    bool stopped = false;
    // `cancelled` asked it to stop. Running it again carries on from the same state.
    bool cancelled = false;
};

// Clears the outputs of the game's build, keeping what the next build need not make again. It acts only when the owner
// marker, the launcher's build marker and the game's executable are all there, and never on macOS. In order:
//   1. the stamps, which tell a build that it is done: build/generated/launcher-translated.txt, build/game/.ninja_log,
//      .ninja_deps, CMakeCache.txt and the ffmpeg_external-stamp folder. One that stays stops the run at once;
//   2. build/generated, whole, then removed;
//   3. build/game by the rules: its CMake files and compiler or linker outputs (by extension, in any case), anywhere
//      under it. Under CMakeFiles and _deps (but not within ffmpeg_external), every file that is not kept goes too,
//      .exe included. Elsewhere libraries, archives, settings, the game's executable and unknown files stay;
//   4. ffmpeg-prefix's tmp, src/ffmpeg_external and src/ffmpeg_external-build, but only when ffmpeg (.exe) is already
//      beside the game's executable;
//   5. the folders left empty inside build/game, deepest first. build/game itself stays.
// Never followed: a link or junction stays where it is, and nothing is deleted from a folder that does not resolve
// inside build/. build/deps, build/fetch and build/hdart-tools are outside what it touches.
// Interrupting it and running it again reaches the same state, and a second complete run does nothing. `cancelled`,
// when given, is asked before each deletion; true stops the run there.
CleanResult cleanBuild(const std::filesystem::path &repo, const std::function<bool()> &cancelled = {});

} // namespace dq8::launcher
