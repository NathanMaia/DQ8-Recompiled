#include "launcher_pipeline.h"

#include "launcher_iso.h"
#include "launcher_json.h"
#include "launcher_layout.h"
#include "launcher_sha256.h"
#include "launcher_tools.h"
// The HD art jobs' header. The library's target does not name src as an include folder (only the window's does),
// and the header needs nothing but the standard library.
#include "../../src/ui/hdart_job.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <memory>
#include <sstream>
#include <string_view>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace dq8::launcher {
namespace {
constexpr const char *kVersion = "SLUS_212.07";
constexpr size_t kLogLines = 4000u;
using Clock = std::chrono::steady_clock;
// The longest path the translator writes, relative to the source tree: the folder
// build/generated/SLUS_212.07/ and the longest of its file names.
constexpr size_t kTranslatedPathLength = 107u;
constexpr const char *kFixSourceFolder =
    "Move the DQ8Recomp source folder to a shorter path, such as C:\\DQ8Recomp, then build again.";
constexpr const char *kFixGameFiles =
    "Choose a shorter folder for the game files on the Game folder page, such as C:\\DQ8Recomp, then build again.";
// ninja's separator between outputs and inputs, once its escapes are undone. No path holds it.
const std::string kNinjaColon(1, '\x01');

#if defined(_WIN32)
constexpr const char *kExe = ".exe";
#else
constexpr const char *kExe = "";
#endif

std::string readText(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

std::filesystem::path absolutePath(const std::filesystem::path &path) {
    std::error_code ec;
    std::filesystem::path full = std::filesystem::absolute(path, ec);
    return ec || full.empty() ? path : full;
}

// Keeps `path` as the worst so far when it is the longest past the limit. A path
// may end one character short of the limit, as pathOverflow counts them.
void measurePath(PathOverflow &worst, const std::filesystem::path &path, size_t limit) {
    const std::filesystem::path full = path.lexically_normal();
    const size_t length = full.native().size();
    const size_t room = limit - 1u;
    if (length > room && length - room > worst.over)
        worst = {full, length - room};
}

// The words of one ninja statement, with its escapes undone: "$ " is a space, "$:"
// a colon and "$$" a dollar. A colon that is not escaped comes out as kNinjaColon.
std::vector<std::string> ninjaWords(const std::string &statement) {
    std::vector<std::string> words;
    std::string word;
    bool open = false;
    const auto endWord = [&] {
        if (open)
            words.push_back(word);
        word.clear();
        open = false;
    };
    for (size_t i = 0u; i < statement.size(); ++i) {
        const char c = statement[i];
        const bool escaped = c == '$' && i + 1u < statement.size() &&
                             (statement[i + 1u] == ' ' || statement[i + 1u] == ':' || statement[i + 1u] == '$');
        if (escaped) {
            word += statement[++i];
            open = true;
        } else if (c == ' ') {
            endWord();
        } else if (c == ':') {
            endWord();
            words.push_back(kNinjaColon);
        } else {
            word += c;
            open = true;
        }
    }
    endWord();
    return words;
}

// One "build outputs: rule inputs | implicit || order-only" statement. Phony
// statements name no file, and order-only inputs are only ordering: both are skipped.
void measureStatement(PathOverflow &worst, const std::string &statement, const std::filesystem::path &build,
                      size_t limit) {
    if (statement.compare(0u, 6u, "build ") != 0)
        return;
    const std::vector<std::string> words = ninjaWords(statement.substr(6u));
    std::vector<std::string> paths;
    size_t at = 0u;
    for (; at < words.size() && words[at] != kNinjaColon; ++at)
        if (words[at] != "|")
            paths.push_back(words[at]);
    if (at == words.size())
        return; // no colon: not a statement
    ++at;
    if (at < words.size() && words[at] == "phony")
        return;
    for (++at; at < words.size() && words[at] != "||"; ++at)
        if (words[at] != "|")
            paths.push_back(words[at]);
    for (const std::string &path : paths)
        measurePath(worst, build / utf8Path(path), limit);
}

// Why the build stops at a path past Windows' limit: the longest one, how far past
// it is, and the fix in `fix`.
std::string tooLongMessage(const PathOverflow &found, const std::string &what, const char *fix) {
    return "Windows limits a path to " + std::to_string(kPathLimit) + " characters, and " + what + " would need " +
           std::to_string(found.over) + " more for " + pathUtf8(found.path) + ". " + fix;
}

bool loadHashes(const std::filesystem::path &repo, JsonValue &out, std::string &error) {
    const std::filesystem::path path = repo / "config" / kVersion / "hashes.json";
    const std::string text = readText(path);
    if (text.empty()) {
        error = "The source tree has no " + pathUtf8(path) + ".";
        return false;
    }
    return parseJson(text, out, error);
}

std::string thousands(uint64_t value) {
    std::string digits = std::to_string(value);
    for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3)
        digits.insert(static_cast<size_t>(i), ",");
    return digits;
}

std::string gigabytes(uint64_t bytes) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.2f GB", static_cast<double>(bytes) / 1e9);
    return text;
}

std::vector<std::string> pythonCommand() {
#if defined(_WIN32)
    return {"py", "-3"};
#else
    return {"python3"};
#endif
}

// Hashes a file in chunks; progress(done, total) returning false stops it.
std::string hashFile(const std::filesystem::path &path, const std::function<bool(uint64_t, uint64_t)> &progress) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    std::error_code ec;
    const uint64_t total = std::filesystem::file_size(path, ec);
    constexpr size_t kChunk = 8u << 20;
    std::unique_ptr<char[]> buffer(new char[kChunk]);
    Sha256 sha;
    uint64_t done = 0u;
    while (file) {
        file.read(buffer.get(), kChunk);
        const auto got = static_cast<size_t>(file.gcount());
        if (got == 0u)
            break;
        sha.update(buffer.get(), got);
        done += got;
        if (progress && !progress(done, total))
            return {};
    }
    return sha.finishHex();
}

// The recompiler reports ~32k unhandled instructions on a healthy run; they
// belong in the log, not in the status line where they read as failure, as
// does ninja's own chatter.
bool diagnostic(const std::string &text) {
    const size_t first = text.find_first_not_of(" \t");
    if (first == std::string::npos)
        return true;
    for (const std::string_view prefix : {"[error]", "[warning]", "Unknown ", "ninja: "})
        if (std::string_view(text).substr(first).starts_with(prefix))
            return true;
    return false;
}

// What translating reads. When none of it changed the corpus on disk is
// current, and translating again would rewrite all 12k files, so ninja would
// compile every one of them again.
std::string translationInputs(const std::filesystem::path &repo, const std::filesystem::path &recompiler,
                              const std::filesystem::path &extracted, const JsonValue &hashes) {
    std::vector<std::filesystem::path> files = {repo / "setup.py",
                                                repo / "thirdparty" / "PS2Recomp" / "tools" /
                                                    "vu_program_manifest.py"};
    for (const auto &[dir, pythonOnly] : {std::pair{repo / "config" / kVersion, false},
                                          std::pair{repo / "tools" / "mwo3", true}}) {
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            if (it->is_regular_file(ec) && (!pythonOnly || it->path().extension() == ".py"))
                files.push_back(it->path());
    }
    for (const auto &[name, entry] : hashes["files"].object)
        files.push_back(extracted / utf8Path(name));
    std::sort(files.begin(), files.end());
    // The recompiler by its bytes: an AppImage mounts it at another path on every run.
    std::string text = "ps2_recomp " + hashFile(recompiler, {}) + "\n";
    for (const std::filesystem::path &file : files) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(file, ec);
        const auto time = static_cast<long long>(std::filesystem::last_write_time(file, ec).time_since_epoch().count());
        text += pathUtf8(file) + "\n" + std::to_string(size) + " " + std::to_string(time) + "\n";
    }
    return text;
}
} // namespace

#if defined(_WIN32)
// MSVC's tools need vcvars64.bat's environment, so CMake runs from a batch
// file that calls it first; quoting through cmd.exe directly is fragile.
std::vector<std::string> withCompilerEnvironment(const std::vector<std::string> &args,
                                                 const std::filesystem::path &workspace,
                                                 ChildEnvironment &environment) {
    const std::string install = visualStudioInstallPath(environment);
    if (install.empty())
        return args;
    const std::filesystem::path script = workspace / "launcher-step.bat";
    const std::filesystem::path vcvarsLog = workspace / "launcher-vcvars.log";
    environment.set.emplace_back("DQ8_LAUNCHER_VCVARS", install + "\\VC\\Auxiliary\\Build\\vcvars64.bat");
    environment.set.emplace_back("DQ8_LAUNCHER_VCVARS_LOG", pathUtf8(vcvarsLog));
    // Binary: the lines carry their own \r\n, which text mode would double.
    std::ofstream bat(script, std::ios::binary | std::ios::trunc);
    // Keep vcvars64.bat's banner out of healthy logs, but print it if setup fails.
    // Clear inherited SDK variables so a stale developer prompt cannot bypass :no_sdk.
    bat << "@echo off\r\n"
           "set \"WindowsSdkDir=\"\r\n"
           "set \"WindowsSDKVersion=\"\r\n"
           "call \"%DQ8_LAUNCHER_VCVARS%\" >\"%DQ8_LAUNCHER_VCVARS_LOG%\" 2>&1 || goto :vcvars_failed\r\n"
           "if not defined WindowsSdkDir goto :no_sdk\r\n";
    // cmd.exe reads a batch file in the console's code page, never UTF-8, so
    // a path under a user folder with an accented name reached CMake
    // misspelled. Variables keep it whole: cmd.exe holds them as UTF-16.
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string name = "DQ8_LAUNCHER_ARG" + std::to_string(i);
        environment.set.emplace_back(name, args[i]);
        bat << "\"%" << name << "%\" ";
    }
    bat << "\r\nexit /b %ERRORLEVEL%\r\n"
           ":vcvars_failed\r\n"
           "echo Visual Studio's environment script failed: \"%DQ8_LAUNCHER_VCVARS%\"\r\n"
           "if exist \"%DQ8_LAUNCHER_VCVARS_LOG%\" type \"%DQ8_LAUNCHER_VCVARS_LOG%\"\r\n"
           "exit /b 1\r\n"
           ":no_sdk\r\n"
           "echo Visual Studio did not find a Windows SDK using \"%DQ8_LAUNCHER_VCVARS%\".\r\n"
           "if exist \"%DQ8_LAUNCHER_VCVARS_LOG%\" type \"%DQ8_LAUNCHER_VCVARS_LOG%\"\r\n"
           "echo Visual Studio has no Windows SDK: install it on the Tools page, or add a Windows 10 or 11 SDK in "
           "the Visual Studio Installer, then build again.\r\n"
           "exit /b 1\r\n";
    return {"cmd.exe", "/d", "/c", pathUtf8(script)};
}
#endif

const char *stageTitle(Stage stage) {
    switch (stage) {
    case Stage::CheckDisc: return "Check the disc";
    case Stage::ExtractDisc: return "Copy the disc's files";
    case Stage::UnpackSource: return "Unpack DQ8Recomp";
    case Stage::BuildRecompiler: return "Build the recompiler";
    case Stage::TranslateGame: return "Translate the game";
    case Stage::ConfigureGame: return "Prepare the build";
    case Stage::CompileGame: return "Compile the game";
    case Stage::Count: break;
    }
    return "";
}

const char *statusName(StageState::Status status) {
    switch (status) {
    case StageState::Status::Waiting: return "waiting";
    case StageState::Status::Running: return "running";
    case StageState::Status::Done: return "done";
    case StageState::Status::Failed: return "failed";
    case StageState::Status::Skipped: return "already done";
    }
    return "";
}

double overallProgress(const std::array<StageState, kStageCount> &stages) {
    double overall = 0.0;
    for (size_t i = 0; i < kStageCount; ++i) {
        const StageState &stage = stages[i];
        if (stage.status == StageState::Status::Done || stage.status == StageState::Status::Skipped)
            overall += kBuildStageWeight[i];
        else if (stage.status == StageState::Status::Running && stage.progress > 0.0)
            overall += kBuildStageWeight[i] * stage.progress;
    }
    return std::clamp(overall, 0.0, 1.0);
}

std::filesystem::path recompilerPath(const std::filesystem::path &repo) {
    return repo / "build" / "ps2recomp-standalone" / "ps2xRecomp" / (std::string("ps2_recomp") + kExe);
}

std::filesystem::path gamePath(const std::filesystem::path &repo) {
    return repo / "build" / "game" / "src" / "runtime" / (std::string("dq8") + kExe);
}

std::filesystem::path extractedDisc(const std::filesystem::path &workspace) { return workspace / "Extracted_Usa"; }

PathOverflow buildPathOverflow(const std::string &ninjaText, const std::filesystem::path &build, size_t limit) {
    PathOverflow worst;
    measurePath(worst, build, limit);
    // A statement goes on to the next line after a line that ends in an odd run of
    // dollars; that line's leading spaces are indentation, not part of it.
    std::string statement;
    bool continued = false;
    size_t at = 0u;
    while (at < ninjaText.size()) {
        size_t end = ninjaText.find('\n', at);
        if (end == std::string::npos)
            end = ninjaText.size();
        std::string line = ninjaText.substr(at, end - at);
        at = end + 1u;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (continued)
            line.erase(0u, line.find_first_not_of(' '));
        size_t dollars = 0u;
        while (dollars < line.size() && line[line.size() - 1u - dollars] == '$')
            ++dollars;
        continued = dollars % 2u == 1u;
        if (continued)
            line.pop_back();
        statement += line;
        if (!continued) {
            measureStatement(worst, statement, build, limit);
            statement.clear();
        }
    }
    return worst;
}

PathOverflow filesOverflow(const std::vector<std::filesystem::path> &files, size_t limit) {
    PathOverflow worst;
    for (const std::filesystem::path &file : files)
        measurePath(worst, file, limit);
    return worst;
}

namespace {
// A game folder moved whole keeps its build, so paths that move with it are
// written relative: the workspace to the source tree, the disc when inside it.
// Both start absolute, so a relative path does not depend on where the launcher
// stands when it reads the marker.
std::string builtText(const std::filesystem::path &repo, const BuiltFrom &from) {
    const auto absoluteOf = [](const std::filesystem::path &path) {
        std::error_code absoluteError;
        std::filesystem::path full = std::filesystem::absolute(path, absoluteError);
        return (absoluteError || full.empty()) ? path : full;
    };
    const std::filesystem::path workspaceAbs = absoluteOf(from.workspace), discAbs = absoluteOf(from.disc);
    std::error_code ec;
    std::filesystem::path workspace = std::filesystem::proximate(workspaceAbs, repo, ec);
    if (ec || workspace.empty())
        workspace = workspaceAbs;
    std::filesystem::path disc = std::filesystem::proximate(discAbs, workspaceAbs, ec);
    if (ec || disc.empty() || *disc.begin() == "..")
        disc = discAbs;
    return pathUtf8(workspace) + "\n" + from.version + "\n" + pathUtf8(disc) + "\n";
}
} // namespace

std::filesystem::path builtMarkerPath(const std::filesystem::path &repo) {
    return repo / "build" / "game" / "launcher-built.txt";
}

void markBuilt(const std::filesystem::path &repo, const BuiltFrom &from) {
    std::ofstream(builtMarkerPath(repo), std::ios::binary | std::ios::trunc) << builtText(repo, from);
}

bool launcherBuilt(const std::filesystem::path &repo, const BuiltFrom &from) {
    std::string marker = readText(builtMarkerPath(repo));
    // A marker written in text mode on Windows has \r\n line ends.
    std::erase(marker, '\r');
    std::error_code ec;
    return marker == builtText(repo, from) && std::filesystem::is_regular_file(gamePath(repo), ec) &&
           std::filesystem::is_regular_file(extractedDisc(from.workspace) / kVersion, ec);
}

void clearBuilt(const std::filesystem::path &repo) {
    std::error_code ec;
    std::filesystem::remove(builtMarkerPath(repo), ec);
}

namespace {
// Whether a generator is making HD art or HD movies in the workspace's game data: it holds its folder's lock, which
// packageBusy reads. These are the default folders; a texture folder that the settings name is not looked at.
bool hdGenerationBusy(const std::filesystem::path &workspace) {
    const std::filesystem::path mods = extractedDisc(workspace) / "mods";
    return hdart::packageBusy(pathUtf8(mods / "textures")) || hdart::packageBusy(pathUtf8(mods / "movies"));
}

// Megabytes, with thousands separators: "1,234 MB".
std::string megabytes(uint64_t bytes) { return thousands(bytes / 1000000u) + " MB"; }
} // namespace

bool reusableBuild(const std::filesystem::path &repo, const BuiltFrom &from, bool hasPayload, bool processorHasAvx2) {
#if defined(__APPLE__)
    (void)repo;
    (void)from;
    (void)hasPayload;
    (void)processorHasAvx2;
    return false;
#else
    if (!hasPayload)
        return false;
#if defined(_WIN32)
    if (!processorHasAvx2)
        return false;
#else
    (void)processorHasAvx2;
#endif
    // The workspace and the release are the marker's first two lines. The disc's line, the third, is the only one that
    // may differ; a marker that is the same as this build's is a build asked again, which is made again.
    const auto headOf = [](const std::string &text) {
        const size_t first = text.find('\n');
        const size_t second = first == std::string::npos ? std::string::npos : text.find('\n', first + 1u);
        return second == std::string::npos ? std::string() : text.substr(0u, second + 1u);
    };
    std::string marker = readText(builtMarkerPath(repo));
    // A marker written in text mode on Windows has \r\n line ends.
    std::erase(marker, '\r');
    const std::string now = builtText(repo, from);
    const std::string head = headOf(now);
    if (head.empty() || marker == now || !marker.starts_with(head) ||
        marker.find('\n', head.size()) != marker.size() - 1u)
        return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(gamePath(repo), ec) &&
           std::filesystem::is_regular_file(extractedDisc(from.workspace) / kVersion, ec);
#endif
}

std::vector<std::string> clearBuildFiles(const std::filesystem::path &repo, const std::filesystem::path &workspace,
                                         const std::function<bool()> &cancelled) {
    std::vector<std::string> lines;
    try {
        if (hdGenerationBusy(workspace)) {
            lines.push_back("HD art or HD movies are being made, so the build's files are kept for now. The next check "
                            "of the build clears them.");
            return lines;
        }
        // The marker goes when another launcher starts a build in this folder: what is left is that build's.
        const CleanResult result = cleanBuild(repo, [&] {
            std::error_code ec;
            return (cancelled && cancelled()) || !std::filesystem::exists(builtMarkerPath(repo), ec);
        });
        if (result.files > 0u)
            lines.push_back("Cleared " + megabytes(result.bytes) + " of the build's files, " + thousands(result.files) +
                            " files that the next build makes again.");
        for (const std::string &failure : result.failures)
            lines.push_back("Not cleared: " + failure);
        if (result.cancelled)
            lines.push_back("Clearing stopped. It carries on the next time the build is checked.");
    } catch (const std::exception &error) {
        lines.push_back(std::string("Clearing the build's files failed: ") + error.what());
    }
    return lines;
}

std::vector<std::string> gameCommand(const std::filesystem::path &game, const std::filesystem::path &workspace,
                                     const std::string &disc, const std::vector<std::string> &extra) {
    std::vector<std::string> args = {pathUtf8(game), pathUtf8(extractedDisc(workspace) / kVersion), "--iso=" + disc,
                                     "--gs=sdlgpu"};
    args.insert(args.end(), extra.begin(), extra.end());
    return args;
}

bool configuredWith(const std::filesystem::path &build, const std::string &compiler) {
    std::ifstream cache(build / "CMakeCache.txt");
    int named = 0;
    for (std::string line; std::getline(cache, line);) {
        if (!line.starts_with("CMAKE_C_COMPILER:") && !line.starts_with("CMAKE_CXX_COMPILER:"))
            continue;
        const std::filesystem::path path = utf8Path(line.substr(line.find('=') + 1));
        std::error_code ec;
        if (!path.is_absolute() || !std::filesystem::is_regular_file(path, ec) ||
            SDL_strcasecmp(pathUtf8(path.stem()).c_str(), compiler.c_str()) != 0)
            return false;
        ++named;
    }
    return named == 2;
}

bool cmakeCacheMoved(const std::filesystem::path &build) {
    constexpr std::string_view kKey = "CMAKE_CACHEFILE_DIR:INTERNAL=";
    std::ifstream cache(build / "CMakeCache.txt");
    for (std::string line; std::getline(cache, line);) {
        if (!line.starts_with(kKey))
            continue;
        std::string made = line.substr(kKey.size());
        if (!made.empty() && made.back() == '\r')
            made.pop_back();
        // The same folder, written another way.
        std::error_code ec;
        if (std::filesystem::equivalent(utf8Path(made), build, ec))
            return false;
        // Slashes, and a slash at the end, do not make another folder.
        const auto normalized = [](std::string path) {
            std::replace(path.begin(), path.end(), '\\', '/');
            while (path.size() > 1u && path.back() == '/')
                path.pop_back();
            return path;
        };
        const std::string here = normalized(pathUtf8(build)), there = normalized(made);
#if defined(_WIN32)
        return SDL_strcasecmp(there.c_str(), here.c_str()) != 0;
#else
        return there != here;
#endif
    }
    return false;
}

bool cacheUsesTools(const std::filesystem::path &build, const std::string &cmake, const std::string &ninja) {
    std::ifstream cache(build / "CMakeCache.txt");
    if (!cache)
        return true;
    // Slashes both ways, and one at the end, name the same file.
    const auto normalized = [](std::string path) {
        std::replace(path.begin(), path.end(), '\\', '/');
        while (path.size() > 1u && path.back() == '/')
            path.pop_back();
        return path;
    };
    std::string usedCmake, usedNinja;
    for (std::string line; std::getline(cache, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.starts_with("CMAKE_COMMAND:INTERNAL="))
            usedCmake = line.substr(line.find('=') + 1u);
        else if (line.starts_with("CMAKE_MAKE_PROGRAM:"))
            usedNinja = line.substr(line.find('=') + 1u);
    }
    if (usedCmake.empty() || usedNinja.empty())
        return false;
    const std::string wantedCmake = normalized(cmake), wantedNinja = normalized(ninja);
    const std::string gotCmake = normalized(usedCmake), gotNinja = normalized(usedNinja);
#if defined(_WIN32)
    return SDL_strcasecmp(gotCmake.c_str(), wantedCmake.c_str()) == 0 &&
           SDL_strcasecmp(gotNinja.c_str(), wantedNinja.c_str()) == 0;
#else
    return gotCmake == wantedCmake && gotNinja == wantedNinja;
#endif
}

std::vector<std::string> configureArguments(const std::filesystem::path &build, std::vector<std::string> args,
                                            const std::vector<std::string> &payloadArgs, const std::string &cmake,
                                            const std::string &ninja) {
    args.insert(args.end(), payloadArgs.begin(), payloadArgs.end());
    // A build folder moved since it was configured: CMake refuses its cache.
    bool fresh = cmakeCacheMoved(build);
#if defined(_WIN32)
    // Visual Studio's compiler, which Tools checks for. Otherwise the game's
    // CMake prefers any clang on PATH, and CMake a MinGW g++: an older clang
    // fails on Visual Studio's headers, a MinGW one on the payload's libraries.
    // A build made with another compiler, or with a cl an update removed,
    // starts over: CMake would switch compilers itself, then configure a
    // second time without any of these -D.
    // A cache made with another CMake or Ninja, such as a Cygwin one, starts over too.
    fresh = fresh || !configuredWith(build, "cl") || !cacheUsesTools(build, cmake, ninja);
    // Starting over forgets the compiler, so it is named again. A kept cache
    // already names it, and giving cl there again may look to CMake like a switch.
    if (fresh)
        args.insert(args.end(), {"-DCMAKE_C_COMPILER=cl", "-DCMAKE_CXX_COMPILER=cl"});
    // Ninja by its full path, so that the one the build runs is the one CMake caches.
    const auto hasMakeProgram = [](const std::string &arg) { return arg.starts_with("-DCMAKE_MAKE_PROGRAM="); };
    if (std::none_of(args.begin(), args.end(), hasMakeProgram)) {
        std::string slashed = ninja;
        std::replace(slashed.begin(), slashed.end(), '\\', '/');
        args.push_back("-DCMAKE_MAKE_PROGRAM=" + slashed);
    }
#else
    static_cast<void>(cmake);
    static_cast<void>(ninja);
#endif
    if (fresh)
        args.push_back("--fresh");
    return args;
}

std::vector<std::string> checkoutLibraryArguments(const std::filesystem::path &repo) {
    const std::filesystem::path deps = repo / "build" / "deps";
    std::error_code ec;
    if (!std::filesystem::is_directory(deps, ec))
        return {};
    std::string slashed = pathUtf8(deps);
    std::replace(slashed.begin(), slashed.end(), '\\', '/');
    return {"-DCMAKE_PREFIX_PATH=" + slashed};
}

// Whether this processor runs AVX2 and the operating system lets it run. An
// Arm processor has no AVX2, and other systems read the same from the compiler.
bool hostHasAvx2() {
#if defined(_WIN32)
#if defined(_M_X64) || defined(_M_IX86)
    return IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) != 0;
#else
    return false;
#endif
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
#else
    return false;
#endif
}

std::vector<std::string> gameConfigureCommand(const std::string &cmake, const std::filesystem::path &repo,
                                              const std::filesystem::path &build, bool processorHasAvx2) {
    return {cmake, "-S", pathUtf8(repo), "-B", pathUtf8(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
            "-DDQ8_LINK_GENERATED=ON", "-DDQ8_LINK_OVERLAYS=ON", "-DDQ8_GFX_ENABLE_SDLGPU=ON",
            processorHasAvx2 ? "-DPS2X_ENABLE_AVX2=ON" : "-DPS2X_ENABLE_AVX2=OFF"};
}

double compileCost(const std::string &file, uint64_t bytes) {
    // Tables such as register_functions.cpp are as large but quick.
    if (file.rfind("FUN_", 0) != 0u && file.rfind("gap_", 0) != 0u)
        return 1.0;
    const double scaled = static_cast<double>(bytes) / 450e3;
    return 1.0 + scaled * scaled * scaled;
}

std::string generatedKey(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    constexpr std::string_view kMarker = "build/generated/";
    const size_t at = path.rfind(kMarker);
    if (at == std::string::npos)
        return {};
    std::string key = path.substr(at + kMarker.size());
    for (const std::string_view suffix : {".obj", ".o"}) {
        if (key.size() > suffix.size() && key.ends_with(suffix)) {
            key.resize(key.size() - suffix.size());
            break;
        }
    }
    return key;
}

void CompilePlan::scan(const std::filesystem::path &generated, const std::filesystem::path &buildDir) {
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(generated, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code entryError;
        if (!it->is_regular_file(entryError) || it->path().extension() != ".cpp")
            continue;
        File file;
        file.cost = compileCost(pathUtf8(it->path().filename()), it->file_size(entryError));
        files[generatedKey(pathUtf8(std::filesystem::path("build/generated") /
                                    it->path().lexically_relative(generated)))] = file;
        total += file.cost;
    }
    // Compiled already: an object at least as new as its source.
    for (auto it = std::filesystem::recursive_directory_iterator(buildDir, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        const auto extension = it->path().extension();
        if (extension != ".o" && extension != ".obj")
            continue;
        const auto found = files.find(generatedKey(pathUtf8(it->path().lexically_relative(buildDir))));
        if (found == files.end() || found->second.compiled)
            continue;
        std::error_code timeError;
        const auto objectTime = it->last_write_time(timeError);
        const auto sourceTime = std::filesystem::last_write_time(generated / utf8Path(found->first), timeError);
        if (!timeError && objectTime >= sourceTime) {
            found->second.compiled = true;
            compiled += found->second.cost;
        }
    }
    for (const auto &[key, file] : files) {
        if (file.compiled)
            continue;
        ++pending;
        largeLeft += file.cost >= kLargeCompileCost ? 1u : 0u;
    }
}

bool CompilePlan::finish(const std::string &description) {
    const auto found = files.find(generatedKey(description));
    if (found == files.end())
        return false;
    if (!found->second.compiled) {
        found->second.compiled = true;
        compiled += found->second.cost;
        --pending;
        largeLeft -= found->second.cost >= kLargeCompileCost ? 1u : 0u;
    }
    return true;
}

void CompilePlan::forgetCompiled() {
    compiled = 0.0;
    pending = files.size();
    largeLeft = 0u;
    for (auto &[key, file] : files) {
        file.compiled = false;
        largeLeft += file.cost >= kLargeCompileCost ? 1u : 0u;
    }
}

bool parseNinjaProgress(const std::string &line, uint64_t &done, uint64_t &total) {
    if (line.size() < 5u || line[0] != '[')
        return false;
    char *end = nullptr;
    const unsigned long long first = std::strtoull(line.c_str() + 1, &end, 10);
    if (end == line.c_str() + 1 || *end != '/')
        return false;
    const char *second = end + 1;
    const unsigned long long last = std::strtoull(second, &end, 10);
    if (end == second || *end != ']')
        return false;
    done = first;
    total = last;
    return true;
}

DiscInfo inspectDisc(const std::filesystem::path &repo, const std::filesystem::path &disc) {
    DiscInfo info;
    IsoImage image;
    std::string error;
    if (!image.open(pathUtf8(disc), error)) {
        info.error = error;
        return info;
    }
    info.readable = true;
    info.volume = image.volumeId();
    info.size = image.imageSize();
    std::string cnf;
    if (const IsoEntry *entry = image.find("SYSTEM.CNF"); entry && image.read(*entry, cnf, error))
        info.executable = bootExecutable(cnf);
    JsonValue hashes;
    if (!loadHashes(repo, hashes, error)) {
        info.error = error;
        info.installProblem = true;
        return info;
    }
    const auto expected = static_cast<uint64_t>(hashes["iso"]["size"].number);
    info.supported = info.executable == kVersion && info.size == expected;
    if (info.executable.empty())
        info.error = "This disc image has no PlayStation 2 boot file.";
    else if (info.executable != kVersion)
        info.error = "This is " + info.executable + ". DQ8Recomp needs the North American release, SLUS_212.07.";
    else if (!info.supported)
        info.error = "This image is not the size of the known-good dump, so it may be damaged or modified.";
    return info;
}

Pipeline::~Pipeline() {
    cancel();
    if (m_thread.joinable())
        m_thread.join();
}

void Pipeline::start(const PipelineOptions &options, const ChildEnvironment &environment) {
    if (m_running.load())
        return;
    if (m_thread.joinable())
        m_thread.join();
    {
        std::lock_guard lock(m_mutex);
        m_stages = {};
        m_log.clear();
        m_error.clear();
    }
    ++m_logVersion;
    m_cancel = false;
    m_succeeded = false;
    m_running = true;
    m_thread = std::thread(&Pipeline::run, this, options, environment);
}

void Pipeline::cancel() { m_cancel = true; }

std::array<StageState, kStageCount> Pipeline::stages() const {
    std::lock_guard lock(m_mutex);
    return m_stages;
}

std::vector<std::string> Pipeline::log(size_t lines) const {
    std::lock_guard lock(m_mutex);
    const size_t first = m_log.size() > lines ? m_log.size() - lines : 0u;
    return {m_log.begin() + static_cast<std::ptrdiff_t>(first), m_log.end()};
}

std::string Pipeline::error() const {
    std::lock_guard lock(m_mutex);
    return m_error;
}

void Pipeline::set(Stage stage, double progress, const std::string &detail) {
    std::lock_guard lock(m_mutex);
    StageState &state = m_stages[static_cast<size_t>(stage)];
    state.progress = progress;
    state.detail = detail;
}

void Pipeline::skip(Stage stage, const std::string &detail) {
    std::lock_guard lock(m_mutex);
    StageState &state = m_stages[static_cast<size_t>(stage)];
    state.status = StageState::Status::Skipped;
    state.detail = detail;
}

void Pipeline::line(const std::string &text) {
    std::lock_guard lock(m_mutex);
    m_log.push_back(text);
    if (m_log.size() > kLogLines)
        m_log.pop_front();
    ++m_logVersion;
    if (!m_logFile.empty()) {
        std::ofstream file(m_logFile, std::ios::app);
        file << text << '\n';
    }
}

bool Pipeline::runStage(Stage stage, const std::function<bool()> &body) {
    if (m_cancel.load())
        return false;
    const auto index = static_cast<size_t>(stage);
    {
        std::lock_guard lock(m_mutex);
        m_stages[index].status = StageState::Status::Running;
        m_stages[index].startedMs = SDL_GetTicks();
    }
    line(std::string("== ") + stageTitle(stage));
    const auto started = Clock::now();
    const bool ok = body();
    std::lock_guard lock(m_mutex);
    StageState &state = m_stages[index];
    state.seconds = std::chrono::duration<double>(Clock::now() - started).count();
    state.remaining = -1.0;
    state.note.clear();
    if (ok) {
        if (state.status == StageState::Status::Running)
            state.status = StageState::Status::Done;
        state.progress = 1.0;
    } else {
        state.status = StageState::Status::Failed;
        if (m_error.empty())
            m_error = m_cancel.load() ? "Cancelled." : std::string(stageTitle(stage)) + " failed; see the log.";
    }
    return ok;
}

bool Pipeline::command(Stage stage, const std::vector<std::string> &args, CompilePlan *plan,
                       const std::function<void(const std::string &)> &watch) {
    std::string shown = "$";
    for (const std::string &arg : args)
        shown += " " + arg;
    line(shown);
    std::vector<std::string> run = args;
    ChildEnvironment environment = m_environment;
#if defined(_WIN32)
    if (!args.empty() && (args[0] == m_cmake || args[0] == m_ninja))
        run = withCompilerEnvironment(args, m_logFile.parent_path(), environment);
#endif
    // The rate is measured from a mark: the first step, the step 5% in (past
    // the precompiled headers and slowest libraries), then each large step,
    // after which only small ones remain at a steady pace.
    auto mark = Clock::now();
    uint64_t markDone = 0u, lastTotal = 0u;
    bool counting = false, upToDate = false, planChecked = false, warmedUp = false, finishing = false;
    // Steps other than translated files (libraries, links) count one unit each.
    double otherDone = 0.0;
    size_t pendingAtStart = plan ? plan->pending : 0u;
    std::string error, specificError;
    const int code = runProcess(
        run, environment,
        [&](const std::string &text) {
            line(text);
            if (text.starts_with("Visual Studio has no Windows SDK:") ||
                text.starts_with("Visual Studio's environment script failed:"))
                specificError = text;
            if (watch)
                watch(text);
            if (text == "ninja: no work to do.")
                upToDate = true;
            uint64_t done = 0u, total = 0u;
            if (!parseNinjaProgress(text, done, total) || total == 0u) {
                std::lock_guard lock(m_mutex);
                StageState &state = m_stages[static_cast<size_t>(stage)];
                if (state.progress < 0.0 && !diagnostic(text))
                    state.detail = text.size() > 96u ? text.substr(0, 93u) + "..." : text;
                return;
            }
            const auto now = Clock::now();
            if (!counting) {
                counting = true;
                mark = now;
                markDone = done;
            }
            if (!warmedUp && total > 2u && done * 20u >= total) {
                warmedUp = true;
                mark = now;
                markDone = done;
            }
            lastTotal = total;
            size_t largeLeft = 0u;
            double progress = static_cast<double>(done) / static_cast<double>(total);
            if (plan) {
                // ninja's own count says when a header change rebuilds files
                // whose objects look current (its first lines are CMake's).
                if (!planChecked && total > 2u) {
                    planChecked = true;
                    if (total > pendingAtStart + 2000u) {
                        plan->forgetCompiled();
                        pendingAtStart = plan->pending;
                    }
                }
                // Into a pipe, ninja prints a step's line when it finishes (only
                // a terminal gets it at the start too), so this step is done.
                const size_t close = text.find("] ");
                const size_t largeBefore = plan->largeLeft;
                if (close == std::string::npos || !plan->finish(text.substr(close + 2u)))
                    otherDone += 1.0;
                if (plan->largeLeft < largeBefore) {
                    mark = now;
                    markDone = done;
                }
                largeLeft = plan->largeLeft;
                const double others = std::max(otherDone, static_cast<double>(total) - static_cast<double>(pendingAtStart));
                progress = (plan->compiled + otherDone) / (plan->total + others);
                // Every translated file compiled and only the last steps left:
                // the runtime's VU1 programs (8 files of a few minutes each
                // with MSVC), the archives and the game's link. Each
                // prints nothing until it ends, so the count stops moving.
                if (!finishing && plan->pending == 0u && total - done <= 12u && done < total) {
                    finishing = true;
                    line("Finishing: the last steps print nothing until they end, which can take a long while.");
                    std::lock_guard lock(m_mutex);
                    m_stages[static_cast<size_t>(stage)].note =
                        "Almost done. The last steps, the largest files and then linking the game, show no progress "
                        "and can look stuck for a long while. They aren't: let them finish.";
                }
            }
            const double elapsed = std::chrono::duration<double>(now - mark).count();
            const double rate = elapsed > 5.0 ? static_cast<double>(done - markDone) / elapsed : 0.0;
            std::lock_guard lock(m_mutex);
            StageState &state = m_stages[static_cast<size_t>(stage)];
            state.progress = std::min(1.0, progress);
            state.detail = thousands(done) + " of " + thousands(total);
            if (largeLeft > 0u)
                state.detail += "  " + std::to_string(largeLeft) + (largeLeft == 1u ? " large file" : " large files") +
                                " left";
            // A count says nothing about how long the large files take.
            state.remaining = rate > 0.0 && largeLeft == 0u && warmedUp && !finishing
                                  ? static_cast<double>(total - done) / rate
                                  : -1.0;
        },
        m_cancel, error);
    if (code == 0) {
        // The last line of a build is "[122/123] Linking..."; say what it means.
        if (upToDate || counting)
            set(stage, 1.0, upToDate ? "Up to date" : thousands(lastTotal) + " of " + thousands(lastTotal));
        return true;
    }
    std::lock_guard lock(m_mutex);
    if (m_error.empty())
        m_error = !error.empty()         ? error
                  : !specificError.empty() ? specificError
                                         : std::string(stageTitle(stage)) + " failed; the log shows why.";
    return false;
}

void Pipeline::run(PipelineOptions options, ChildEnvironment environment) {
    m_environment = std::move(environment);
#if defined(_WIN32)
    // The CMake and Ninja the steps run, by full path: PATH is not asked, so a
    // Cygwin or MSYS copy on it is never run.
    const WindowsBuildTools tools = windowsBuildTools(m_environment, options.payload ? &*options.payload : nullptr);
    if (!tools.ready()) {
        std::lock_guard lock(m_mutex);
        m_error = "CMake and Ninja were not found outside Cygwin and MSYS. Visual Studio's C++ tools bring them "
                  "(the \"C++ CMake tools for Windows\" component); otherwise install CMake and Ninja, see Tools, "
                  "then build again.";
        m_running = false;
        return;
    }
    m_cmake = pathUtf8(tools.cmake.path);
    m_ninja = pathUtf8(tools.ninja.path);
#endif
    // The progress bar reads ninja's "[done/total]" prefix, whatever the user's taste.
    m_environment.set.emplace_back("NINJA_STATUS", "[%f/%t] ");
    // The log is read as UTF-8. Into a pipe, Python on Windows writes the ANSI
    // code page instead, and the translation's scripts stopped at the first
    // path outside it.
    m_environment.set.emplace_back("PYTHONUTF8", "1");
    // A release's Python would write __pycache__ into the installed folder.
    if (options.payload)
        m_environment.set.emplace_back("PYTHONDONTWRITEBYTECODE", "1");
    std::error_code ec;
    std::filesystem::create_directories(options.workspace, ec);
    // The log, and the batch files the compiler runs from, go to the logs folder: workspace/logs with a payload.
    const std::filesystem::path logs = logsFolder(options.workspace, options.payload.has_value());
    std::filesystem::create_directories(logs, ec);
    m_logFile = logs / "launcher.log";
    std::filesystem::remove(m_logFile, ec);
    const std::filesystem::path repo = options.repo;
    const std::filesystem::path extracted = extractedDisc(options.workspace);
    const std::string jobs = std::to_string(std::max(1, options.jobs));
    const std::optional<Payload> &payload = options.payload;
    // A finished build whose disc has moved can stand for this one (see reusableBuild). Decided before ExtractDisc
    // forgets the marker.
    const BuiltFrom from{options.workspace, payload ? payload->version : std::string(), options.disc};
    const bool reuse = reusableBuild(repo, from, payload.has_value(), hostHasAvx2());
    // The steps after the copy of the disc, for a reused build: done before, and the marker names this disc already.
    const auto builtBefore = [&](Stage stage) {
        skip(stage, "Built before");
        return true;
    };
    const std::filesystem::path recompiler =
        payload && !payload->recompiler.empty() ? payload->recompiler : recompilerPath(repo);
    // Both CMake configures use the payload's libraries and fetched sources.
    const std::vector<std::string> payloadArgs = payload ? payloadCMakeArgs(*payload, repo) : std::vector<std::string>{};
    const auto withConfigureArgs = [&](const std::filesystem::path &build, std::vector<std::string> args) {
        return configureArguments(build, std::move(args), payloadArgs, m_cmake, m_ninja);
    };
    // The workspace and the payload's CMake modules hold every input of the
    // CMake configures, which a file dated after now would keep regenerating.
    const auto settleTimes = [&] {
        std::vector<std::filesystem::path> dirs = {repo};
        if (payload)
            dirs.push_back(payload->cmakeBin.parent_path());
        const FutureFiles moved = settleFutureFiles(dirs);
        if (moved.count > 0u) {
            const long long minutes = std::max(1LL, static_cast<long long>(moved.ahead.count() / 60));
            line(thousands(moved.count) + " files were dated up to " +
                 (minutes >= 120 ? std::to_string(minutes / 60) + " hours" : std::to_string(minutes) + " minutes") +
                 " after this computer's clock; they now have its time.");
        }
        if (moved.failed > 0u)
            line(thousands(moved.failed) + " files dated after this computer's clock could not be changed, such as " +
                 pathUtf8(moved.firstFailed) + ". If ninja stops with \"still dirty after 100 tries\", this is why.");
        return true;
    };
    // Once CMake has written a build's build.ninja, every path the build reads or
    // writes is known. One past the limit would fail a compiler or ninja deep in the
    // build with little said, so the build stops here, and names the path.
    const auto buildFits = [&](const std::filesystem::path &buildDir) {
        if (kPathLimit == 0u)
            return true;
        const std::filesystem::path full = absolutePath(buildDir);
        const PathOverflow found = buildPathOverflow(readText(full / "build.ninja"), full, kPathLimit);
        if (found.over == 0u)
            return true;
        std::lock_guard lock(m_mutex);
        m_error = tooLongMessage(found, "the build", payload ? kFixGameFiles : kFixSourceFolder);
        return false;
    };
    JsonValue hashes;
    std::string error;
    // A payload's tree is not unpacked yet; its hashes are the same.
    if (!loadHashes(payload ? payload->source : repo, hashes, error)) {
        std::lock_guard lock(m_mutex);
        m_error = error;
        m_running = false;
        return;
    }

    const bool ok =
        // Every build hashes the whole image again: metadata cannot prove the
        // bytes are the ones checked last time, and it costs seconds.
        runStage(Stage::CheckDisc, [&] {
            uint64_t checked = 0u;
            const std::string sha = hashFile(options.disc, [&](uint64_t done, uint64_t total) {
                set(Stage::CheckDisc, total ? double(done) / double(total) : 0.0,
                    gigabytes(done) + " of " + gigabytes(total));
                checked = total;
                return !m_cancel.load();
            });
            if (sha.empty()) {
                if (!m_cancel.load()) {
                    std::lock_guard lock(m_mutex);
                    m_error = "The disc image could not be read. Check that the file is still there and not in use.";
                }
                return false;
            }
            if (sha != hashes["iso"]["sha256"].string) {
                std::lock_guard lock(m_mutex);
                m_error = "The disc image does not match the known-good dump. It may be damaged: dump the "
                          "disc again and retry.";
                return false;
            }
            set(Stage::CheckDisc, 1.0, gigabytes(checked) + " checked");
            return true;
        }) &&
        runStage(Stage::ExtractDisc, [&] {
            // The disc passed: from here the build changes what Play starts, so until it finishes there is
            // nothing to play. A reused build keeps its marker: Play needs this disc's path, which the marker does not
            // name until the unpacking step writes it.
            // Already there from an earlier run when every listed file has its size.
            bool present = true;
            for (const auto &[name, entry] : hashes["files"].object) {
                std::error_code sizeError;
                if (std::filesystem::file_size(extracted / utf8Path(name), sizeError) !=
                    static_cast<uint64_t>(entry["size"].number))
                    present = false;
            }
            // Files about to be copied are not there to play until the copy ends, even for a reused build.
            if (!reuse || !present)
                clearBuilt(repo);
            // Before a byte is copied: a file whose path is past the limit would stop the copy halfway.
            if (!present && kPathLimit != 0u) {
                const std::filesystem::path base = absolutePath(extracted);
                std::vector<std::filesystem::path> files;
                for (const auto &[name, entry] : hashes["files"].object)
                    files.push_back(base / utf8Path(name));
                const PathOverflow found = filesOverflow(files, kPathLimit);
                if (found.over > 0u) {
                    std::lock_guard lock(m_mutex);
                    m_error = tooLongMessage(found, "the disc's files", kFixGameFiles);
                    return false;
                }
            }
            uint64_t copied = 0u;
            if (!present) {
                IsoImage image;
                if (!image.open(pathUtf8(options.disc), error) ||
                    !image.extract(extracted,
                                   [&](uint64_t done, uint64_t total) {
                                       set(Stage::ExtractDisc, total ? double(done) / double(total) : 0.0,
                                           gigabytes(done) + " of " + gigabytes(total));
                                       copied = total;
                                       return !m_cancel.load();
                                   },
                                   error)) {
                    std::lock_guard lock(m_mutex);
                    m_error = error;
                    return false;
                }
            }
            // The small files are hashed too: they are what gets translated.
            for (const auto &[name, entry] : hashes["files"].object) {
                if (entry["size"].number > 64e6)
                    continue;
                if (hashFile(extracted / utf8Path(name), {}) != entry["sha256"].string) {
                    std::lock_guard lock(m_mutex);
                    m_error = name + " differs from the known-good dump.";
                    return false;
                }
            }
            if (!present) {
                set(Stage::ExtractDisc, 1.0, gigabytes(copied) + " copied");
                return true;
            }
            skip(Stage::ExtractDisc, "Copied before");
            return true;
        }) &&
        runStage(Stage::UnpackSource, [&] {
            if (reuse) {
                // The build stands for this disc: its marker names the disc now, and the steps up to the game are done.
                markBuilt(repo, from);
                return builtBefore(Stage::UnpackSource);
            }
            if (!payload) {
                skip(Stage::UnpackSource, "Using this checkout");
                return settleTimes();
            }
            std::string hdArtProblem;
            const Unpacked unpacked = unpackPayload(*payload, repo,
                                  [&](uint64_t done, uint64_t total) {
                                      set(Stage::UnpackSource, total ? double(done) / double(total) : 0.0,
                                          gigabytes(done) + " of " + gigabytes(total));
                                      return !m_cancel.load();
                                  },
                                  error, &hdArtProblem);
            if (!hdArtProblem.empty())
                line("The HD art tools were not copied; the game builds without them: " + hdArtProblem);
            switch (unpacked) {
            case Unpacked::AlreadyThere: skip(Stage::UnpackSource, "Unpacked before"); return settleTimes();
            case Unpacked::Copied:
                set(Stage::UnpackSource, 1.0, "Version " + payload->version);
                return settleTimes();
            case Unpacked::Failed: break;
            }
            std::lock_guard lock(m_mutex);
            m_error = error;
            return false;
        }) &&
        runStage(Stage::BuildRecompiler, [&] {
            if (reuse)
                return builtBefore(Stage::BuildRecompiler);
            // Built from this same source when the release was made.
            if (recompiler != recompilerPath(repo)) {
                skip(Stage::BuildRecompiler, "Comes with this release");
                return true;
            }
            const std::filesystem::path build = repo / "build" / "ps2recomp-standalone";
            const std::string dir = pathUtf8(build);
            // The project's icon, and what GCC 11 needs to compile it, as a
            // release's recompiler has (payload.py).
            std::string adjust = pathUtf8(repo / "cmake" / "Dq8Recompiler.cmake");
            std::replace(adjust.begin(), adjust.end(), '\\', '/');
            // The sources come from thirdparty/archives: this module runs before
            // PS2Recomp's first FetchContent_Declare, sse2neon's on ARM64 among them.
            std::string archives = pathUtf8(repo / "cmake" / "Dq8Archives.cmake");
            std::replace(archives.begin(), archives.end(), '\\', '/');
            const std::vector<std::string> configure = {
                m_cmake, "-S", pathUtf8(repo / "thirdparty" / "PS2Recomp"), "-B", dir, "-G", "Ninja",
                "-DCMAKE_BUILD_TYPE=Release", "-DPS2X_BUILD_RUNTIME=OFF", "-DPS2X_BUILD_STUDIO=OFF",
                "-DPS2X_BUILD_TEST=OFF", "-DCMAKE_PROJECT_PS2Recomp_INCLUDE=" + adjust,
                "-DCMAKE_PROJECT_INCLUDE_BEFORE=" + archives};
            if (!command(Stage::BuildRecompiler, withConfigureArgs(build, configure)) || !buildFits(build))
                return false;
            return command(Stage::BuildRecompiler, {m_ninja, "-C", dir, "-j", jobs, "ps2_recomp"});
        }) &&
        runStage(Stage::TranslateGame, [&] {
            if (reuse)
                return builtBefore(Stage::TranslateGame);
            // Kept under build/, so deleting build/ also forgets it.
            const std::filesystem::path generated = repo / "build" / "generated";
            const std::filesystem::path stampPath = generated / "launcher-translated.txt";
            const std::string inputs = translationInputs(repo, recompiler, extracted, hashes);
            std::error_code dirError;
            if (std::filesystem::is_directory(generated / kVersion, dirError) && readText(stampPath) == inputs) {
                skip(Stage::TranslateGame, "Translated before");
                return true;
            }
            std::filesystem::remove(stampPath, dirError);
            std::vector<std::string> args =
                payload ? std::vector<std::string>{pathUtf8(payload->python)} : pythonCommand();
            for (const std::string &arg : {pathUtf8(repo / "setup.py"), std::string("recompile"),
                                           std::string("--version"), std::string(kVersion),
                                           std::string("--extracted"), pathUtf8(extracted),
                                           std::string("--recompiler"), pathUtf8(recompiler)})
                args.push_back(arg);
            // Before the translator writes anything: its longest file would be past the limit.
            if (kPathLimit != 0u) {
                const std::filesystem::path full = absolutePath(repo);
                const size_t length = full.native().size() + 1u + kTranslatedPathLength;
                const size_t room = kPathLimit - 1u;
                if (length > room) {
                    const PathOverflow found{full / "build" / "generated" / kVersion, length - room};
                    std::lock_guard lock(m_mutex);
                    m_error = tooLongMessage(found, "the translated game files", payload ? kFixGameFiles : kFixSourceFolder);
                    return false;
                }
            }
            if (!command(Stage::TranslateGame, args))
                return false;
            // Binary, as readText reads it: Windows text mode would write \r\n.
            std::ofstream(stampPath, std::ios::binary | std::ios::trunc) << inputs;
            size_t files = 0u;
            for (const auto &entry : std::filesystem::directory_iterator(generated / kVersion, dirError))
                files += entry.path().extension() == ".cpp" ? 1u : 0u;
            set(Stage::TranslateGame, 1.0, thousands(files) + " files");
            return true;
        }) &&
        runStage(Stage::ConfigureGame, [&] {
            if (reuse)
                return builtBefore(Stage::ConfigureGame);
            const std::filesystem::path build = repo / "build" / "game";
            std::vector<std::string> args =
                withConfigureArgs(build, gameConfigureCommand(m_cmake, repo, build, hostHasAvx2()));
            // A release builds with its own tools: a ccache another project
            // had left on PATH went between cl and its precompiled header.
            if (payload)
                args.push_back("-DDQ8_COMPILER_CACHE=OFF");
#if defined(__APPLE__)
            // The app bundle the build makes starts the game from these.
            args.push_back("-DDQ8_MACOS_ELF=" + pathUtf8(extracted / kVersion));
            args.push_back("-DDQ8_MACOS_ISO=" + pathUtf8(options.disc));
#elif defined(_WIN32)
            // Without a payload, Windows takes SDL3 and FFmpeg from vcpkg (wiki: Building).
            if (const char *vcpkg = payload ? nullptr : SDL_getenv("VCPKG_ROOT")) {
                const std::filesystem::path toolchain =
                    utf8Path(vcpkg) / "scripts" / "buildsystems" / "vcpkg.cmake";
                std::error_code toolchainError;
                if (std::filesystem::is_regular_file(toolchain, toolchainError))
                    args.push_back("-DCMAKE_TOOLCHAIN_FILE=" + pathUtf8(toolchain));
            }
#endif
            // A checkout finds the SDL3 that build/deps holds, as a release's game does.
            if (!payload) {
                const std::vector<std::string> libraries = checkoutLibraryArguments(repo);
                args.insert(args.end(), libraries.begin(), libraries.end());
            }
            // Without SDL3 the game still builds, then cannot open its window.
            bool sdlgpu = false;
            if (!command(Stage::ConfigureGame, args, nullptr, [&](const std::string &text) {
                    sdlgpu = sdlgpu || text.find("SDL3 GPU backend enabled") != std::string::npos;
                }))
                return false;
            if (!buildFits(build))
                return false;
            if (!sdlgpu) {
                std::lock_guard lock(m_mutex);
                m_error = "The game's build did not find SDL3 3.2 or newer, which it draws with. Install it "
                          "(see Tools), then build again.";
                return false;
            }
            set(Stage::ConfigureGame, 1.0, "Ready");
            return true;
        }) &&
        // ninja rather than cmake --build: a cancel has to reach ninja, which
        // then stops its compilers.
        runStage(Stage::CompileGame, [&] {
            if (reuse)
                return builtBefore(Stage::CompileGame);
            const std::string dir = pathUtf8(repo / "build" / "game");
            CompilePlan plan;
            plan.scan(repo / "build" / "generated", repo / "build" / "game");
            if (!command(Stage::CompileGame, {m_ninja, "-C", dir, "-j", jobs, "dq8"},
                         plan.total > 0.0 ? &plan : nullptr))
                return false;
            markBuilt(repo, {options.workspace, payload ? payload->version : std::string(), options.disc});
            return true;
        });
    if (ok && !options.hdArtSettings.empty()) {
        // The locator names what the build left: an AppImage's copies, made by the unpack. Without a locator the
        // HD art is unavailable; the build itself has succeeded.
        std::string hdError;
        if (writeHdArtTools(options.hdArtSettings, payload ? &*payload : nullptr, repo, hdError, repo) ==
            HdArtTools::Failed)
            line("HD art locator: " + hdError);
    }
    // A release's finished build drops what a later build would only make again. Its result is a line in the log,
    // and never a failure of the build.
    if (ok && payload)
        for (const std::string &text : clearBuildFiles(repo, options.workspace, [this] { return m_cancel.load(); }))
            line(text);
    m_succeeded = ok;
    m_running = false;
}

} // namespace dq8::launcher
