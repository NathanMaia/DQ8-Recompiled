// What a release carries beside the launcher (tools/launcher/payload.py): the
// source tree, the tools and libraries the build needs, and the sources CMake
// would otherwise clone, so a player needs nothing but a C++ compiler. Absent
// when the launcher runs from a checkout.
#pragma once

#include "launcher_process.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dq8::launcher {

struct Payload {
    std::filesystem::path root;
    std::string version;  // the source tree's git describe
    std::string platform; // "macos-arm64"
    std::filesystem::path source, fetch, deps;
    std::filesystem::path python, cmakeBin, ninjaBin, pkgconf;
    // ps2_recomp, built from `source`; empty when the payload has none, or no
    // longer has it, and the launcher builds it then.
    std::filesystem::path recompiler;
    // The HD art upscaler (realesrgan-ncnn-vulkan) from paths.upscaler, and its
    // models folder, which sits beside it. Empty when the payload has no upscaler,
    // or no longer has the file: the HD art is then unavailable, not the payload.
    std::filesystem::path upscaler, models;
    std::vector<std::pair<std::string, std::string>> versions; // {"CMake", "4.4.4"}
    std::vector<std::string> fetched;                          // "glslang-src"
};

// The payload beside the executable (in the app bundle's Resources on macOS).
std::optional<Payload> findPayload();
std::optional<Payload> loadPayload(const std::filesystem::path &root, std::string &error);

// The workspace's copy of the source tree, which builds and runs the game.
std::filesystem::path unpackedSource(const std::filesystem::path &workspace);

// Children find the payload's tools first, and pkg-config its libraries.
ChildEnvironment payloadEnvironment(const Payload &payload, const std::filesystem::path &repo);
// For both CMake configures: the libraries, Python, pkg-config, and every
// fetched source in place of its git clone.
std::vector<std::string> payloadCMakeArgs(const Payload &payload, const std::filesystem::path &repo);

// Windows opens no path of 260 characters or more, and makes no folder of 248
// or more; 0 where paths have no such limit.
#if defined(_WIN32)
inline constexpr size_t kPathLimit = 260u;
#else
inline constexpr size_t kPathLimit = 0u;
#endif

// The path furthest past `limit` once dir's tree sits under `at`, and by how
// many characters; `over` is 0 when all of them fit.
struct PathOverflow {
    std::filesystem::path path;
    size_t over = 0u;
};
PathOverflow pathOverflow(const std::filesystem::path &dir, const std::filesystem::path &at, size_t limit);
// Whether the payload's own files and their copies under repo all fit `limit`;
// error names the folder to shorten when they do not.
bool payloadFits(const Payload &payload, const std::filesystem::path &repo, size_t limit, std::string &error);

// Copies the source tree, fetched sources and libraries into repo unless this
// version is there already, keeping repo/build. The copies are dated when they
// were made. Refuses a folder it did not make, such as a git checkout, and one
// too long for Windows' paths.
enum class Unpacked : uint8_t { Copied, AlreadyThere, Failed };
// progress(done, total) in bytes; false cancels. The HD art tools are optional: when only their copy fails, the
// unpack still succeeds and hdArtProblem gets the reason.
Unpacked unpackPayload(const Payload &payload, const std::filesystem::path &repo,
                       const std::function<bool(uint64_t, uint64_t)> &progress, std::string &error,
                       std::string *hdArtProblem = nullptr);
// Copies an AppImage release's HD art tools under build/hdart-tools. False, with the reason, when it could not;
// the partial copy is removed.
bool installHdArtTools(const Payload &payload, const std::filesystem::path &repo,
                       const std::function<bool(uint64_t, uint64_t)> &progress, std::string &error);
// A process with an argument (its program included) under folder; 0 when none. Linux only, where AppImages are.
long processRunningFrom(const std::filesystem::path &folder);

// Gives the files under dirs dated after now, outside .git, now's time. A clock
// set back leaves such files, and so does unzipping a release west of UTC with
// a tool that reads the zip's DOS times, the CI runner's UTC, as local time.
// Among CMake's inputs they kept build.ninja older however often CMake wrote
// it: ninja regenerated it 100 times, some 40 minutes for the game, then gave up.
struct FutureFiles {
    uint64_t count = 0u;
    std::chrono::seconds ahead{0}; // the furthest ahead one
    // Dated after now, but their time could not be set.
    uint64_t failed = 0u;
    std::filesystem::path firstFailed;
};
FutureFiles settleFutureFiles(const std::vector<std::filesystem::path> &dirs);

// The HD art generator's locator: hdart-tools.txt beside the game's settings.ini, which
// src/ui/hdart_job.h reads. It is rewritten at each start. A release gives its own Python,
// script and upscaler. Run from an AppImage, with `unpacked` (the unpacked source), it names the
// copies unpackPayload made instead, and says NotConfigured until they are there. A checkout gives
// the system's Python, and its upscaler only where it has one at tools/upscaler; without one it
// writes nothing, and says NotConfigured. Defined in launcher_tools.cpp.
enum class HdArtTools : uint8_t { Written, NotConfigured, Failed };
HdArtTools writeHdArtTools(const std::filesystem::path &settingsFile, const Payload *payload,
                           const std::filesystem::path &checkout, std::string &error,
                           const std::filesystem::path &unpacked = {});
// An AppImage's own mount, where the payload is, goes away when the launcher closes, and a generator may
// outlive it. So an AppImage release copies its HD art tools under build/hdart-tools of the unpacked
// source (unpackPayload), and the locator names those copies. The AppImage runtime sets APPIMAGE.
bool runsFromAppImage();
std::filesystem::path hdArtToolsFolder(const std::filesystem::path &repo);
struct HdArtCopies {
    std::filesystem::path python, upscaler, models; // where the locator names them, inside the copies
    bool ready = false;                              // unpackPayload finished copying this payload's version
};
HdArtCopies hdArtCopies(const Payload &payload, const std::filesystem::path &repo);
// Whether the HD art tools the build names are in place: an AppImage's copies, which a build made before they
// existed does not have until the pipeline runs again. Not an AppImage, or no payload: nothing to copy, so true.
bool hdArtToolsReady(const Payload *payload, const std::filesystem::path &repo);
// The first file called `name` in the folders of searchPath (PATH's form, with the platform's
// separator), as a full path; empty when none. Windows' Store alias for python.exe is skipped,
// since it opens the Store and runs nothing.
std::filesystem::path findProgram(const std::string &name, const std::string &searchPath);

} // namespace dq8::launcher
