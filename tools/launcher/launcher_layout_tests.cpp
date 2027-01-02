// The launcher's folder layout, run on folders made in the temporary folder: the logs and the mods folder the
// workspace tidy works on, and the build's clean-up rule by rule. After every run the player's files (mc0, mc1,
// mods) are compared byte by byte with what they were.
#include "launcher_layout.h"

#include "launcher_iso.h"      // pathUtf8
#include "launcher_pipeline.h" // builtMarkerPath, gamePath
#include "launcher_process.h"  // runProcess, which makes the junctions

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windef.h makes far and near empty macros, and the tests name a path far.
#undef far
#undef near
#endif

using namespace dq8::launcher;

namespace {
#if defined(__APPLE__)
constexpr bool kOnMac = true;
#else
constexpr bool kOnMac = false;
#endif

void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}

std::string joined(const std::vector<std::string> &lines) {
    std::string out;
    for (const std::string &line : lines)
        out += line + "; ";
    return out;
}

// A folder the scenario owns, emptied first.
std::filesystem::path scratch(const std::string &name) {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / name;
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    return root;
}

void put(const std::filesystem::path &file, const std::string &text) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    require(static_cast<bool>(out), "Cannot write " + pathUtf8(file));
}

std::string text(const std::filesystem::path &file) {
    std::ifstream in(file, std::ios::binary);
    std::ostringstream all;
    all << in.rdbuf();
    return all.str();
}

// Whether anything is at path, a link included.
bool present(const std::filesystem::path &path) {
    std::error_code ec;
    return std::filesystem::symlink_status(path, ec).type() != std::filesystem::file_type::not_found;
}

// Moves a file's last write time by offset from now.
void age(const std::filesystem::path &file, std::chrono::hours offset) {
    std::error_code ec;
    std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() + offset, ec);
    require(!ec, "Cannot set the time of " + pathUtf8(file));
}

// Every entry under root: a file with its bytes, anything else marked, so two snapshots compare byte by byte.
std::map<std::string, std::string> snapshot(const std::filesystem::path &root) {
    std::map<std::string, std::string> out;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code statusError;
        const std::filesystem::file_status status = it->symlink_status(statusError);
        out[pathUtf8(it->path().lexically_relative(root))] =
            std::filesystem::is_regular_file(status) ? "file:" + text(it->path()) : std::string("other");
    }
    require(!ec, "Cannot list " + pathUtf8(root));
    return out;
}

// A link the rules must not follow: a junction on Windows, which needs no privilege, else a symbolic link.
void makeLink(const std::filesystem::path &link, const std::filesystem::path &target) {
    std::error_code ec;
    std::filesystem::create_directories(link.parent_path(), ec);
#if defined(_WIN32)
    const std::atomic<bool> never{false};
    std::string error;
    const int code = runProcess({"cmd", "/d", "/c", "mklink", "/J", pathUtf8(link), pathUtf8(target)},
                                ChildEnvironment{}, {}, never, error);
    require(code == 0, "Cannot make the junction " + pathUtf8(link) + ": " + error);
#else
    std::filesystem::create_directory_symlink(target, link, ec);
    require(!ec, "Cannot make the link " + pathUtf8(link) + ": " + ec.message());
#endif
}

// The \\?\ form of a path, which Windows opens at any length; elsewhere the path itself.
std::filesystem::path longForm(const std::filesystem::path &path) {
#if defined(_WIN32)
    return std::filesystem::path(L"\\\\?\\" + std::filesystem::absolute(path).lexically_normal().native());
#else
    return path;
#endif
}

// A folder deeper than Windows' 260 characters, under base.
std::filesystem::path deepFolder(const std::filesystem::path &base) {
    std::filesystem::path deep = base;
    for (int i = 0; i < 12; ++i)
        deep /= std::string(30u, static_cast<char>('a' + i));
    return deep;
}

// The name ffmpeg has beside the game's executable.
const char *ffmpegName() {
#if defined(_WIN32)
    return "ffmpeg.exe";
#else
    return "ffmpeg";
#endif
}

#if defined(_WIN32)
// A file held open with no sharing, so Windows refuses to delete it while this object lives.
class Locked {
public:
    explicit Locked(const std::filesystem::path &file)
        : m_handle(CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                               nullptr)) {}
    ~Locked() {
        if (m_handle != INVALID_HANDLE_VALUE)
            CloseHandle(m_handle);
    }
    Locked(const Locked &) = delete;
    Locked &operator=(const Locked &) = delete;
    bool ok() const { return m_handle != INVALID_HANDLE_VALUE; }

private:
    HANDLE m_handle;
};
#endif

// The folders of a finished build: the repo with its build, and the workspace with the player's files beside it.
struct Tree {
    std::filesystem::path root, repo, workspace;
};

// The tree a finished build leaves under repo. With ffmpegBeside, ffmpeg sits beside the game's executable too.
Tree finishedBuild(const std::string &name, bool ffmpegBeside) {
    Tree tree;
    tree.root = scratch(name);
    tree.repo = tree.root / "repo";
    tree.workspace = tree.root / "games";
    const std::filesystem::path repo = tree.repo;
    const std::filesystem::path build = repo / "build";
    const std::filesystem::path game = build / "game";
    const std::filesystem::path generated = build / "generated";
    const std::filesystem::path ffmpeg = game / "thirdparty" / "ffmpeg-prefix";
    const std::filesystem::path runtime = game / "src" / "runtime";
    put(repo / ".dq8recomp-unpacked", "Made by the launcher.\n");
    put(repo / "src" / "main.cpp", "source");
    put(generated / "launcher-translated.txt", "inputs");
    put(generated / "SLUS_212.07" / "FUN_1.cpp", "translated");
    put(generated / "SLUS_212.07" / "FUN_1.h", "header");
    put(build / "deps" / "lib" / "libfoo.a", "library");
    put(build / "fetch" / "glslang-src" / "CMakeLists.txt", "fetched");
    put(build / "hdart-tools" / "python" / "lib.bin", "tools");
    put(game / "launcher-built.txt", "built\n");
    put(game / ".ninja_log", "log");
    put(game / ".ninja_deps", "deps");
    put(game / "CMakeCache.txt", "cache");
    put(game / "build.ninja", "ninja");
    put(game / "cmake_install.cmake", "install");
    put(game / "compile_commands.json", "[]");
    put(game / "notes.txt", "kept");
    put(game / "CMakeFiles" / "x.obj", "object");
    put(game / "CMakeFiles" / "probe" / "a.EXE", "test program");
    for (const char *kept : {"keep.dll", "keep.so", "keep.so.2", "keep.dylib", "keep.zip", "keep.ini"})
        put(game / "CMakeFiles" / "probe" / kept, "kept");
    put(game / "_deps" / "sdl-build" / "lib.lib", "import library");
    put(game / "_deps" / "sdl-build" / "keep.dll", "library");
    put(gamePath(repo), "game");
    put(runtime / "SDL3.dll", "library");
    put(runtime / "settings.ini", "settings");
    put(runtime / "libfoo.so", "library");
    put(runtime / "libfoo.so.1", "library");
    put(runtime / "libfoo.dylib", "library");
    put(runtime / "unknown.cpp", "kept");
    put(runtime / "objs" / "a.OBJ", "object");
    put(ffmpeg / "src" / "ffmpeg-7.1.5.zip", "archive");
    put(ffmpeg / "src" / "ffmpeg_external-stamp" / "ffmpeg_external-done", "stamp");
    put(ffmpeg / "src" / "ffmpeg_external" / "bin" / "avcodec.lib", "import library");
    put(ffmpeg / "src" / "ffmpeg_external" / "bin" / "ffmpeg.exe", "ffmpeg");
    put(ffmpeg / "src" / "ffmpeg_external" / "bin" / "avcodec-61.dll", "library");
    put(ffmpeg / "src" / "ffmpeg_external" / "include" / "avcodec.h", "header");
    put(ffmpeg / "src" / "ffmpeg_external-build" / "x.o", "object");
    put(ffmpeg / "src" / "ffmpeg_external-build" / "y.txt", "kept");
    put(ffmpeg / "tmp" / "t.txt", "tmp");
    std::filesystem::create_directories(game / "emptydir");
    put(tree.workspace / "Extracted_Usa" / "mc0" / "BASCUS-97129" / "SAVE.BIN", "save");
    put(tree.workspace / "Extracted_Usa" / "mc1" / "keep.bin", "save");
    put(tree.workspace / "Extracted_Usa" / "mods" / "movies" / "clip.mp4", "video");
    if (ffmpegBeside)
        put(gamePath(repo).parent_path() / ffmpegName(), "ffmpeg");
    return tree;
}

// What a clean leaves of finishedBuild's tree.
void expectCleaned(const Tree &tree, bool ffmpegBeside) {
    const std::filesystem::path repo = tree.repo;
    const std::filesystem::path build = repo / "build";
    const std::filesystem::path game = build / "game";
    const std::filesystem::path ffmpeg = game / "thirdparty" / "ffmpeg-prefix";
    const std::filesystem::path runtime = game / "src" / "runtime";
    std::vector<std::filesystem::path> gone = {
        build / "generated",
        game / ".ninja_log",
        game / ".ninja_deps",
        game / "CMakeCache.txt",
        game / "build.ninja",
        game / "cmake_install.cmake",
        game / "compile_commands.json",
        game / "CMakeFiles" / "x.obj",
        game / "CMakeFiles" / "probe" / "a.EXE",
        game / "_deps" / "sdl-build" / "lib.lib",
        runtime / "objs",
        game / "emptydir",
        ffmpeg / "src" / "ffmpeg_external-stamp",
        ffmpeg / "src" / "ffmpeg_external" / "bin" / "avcodec.lib",
        ffmpeg / "src" / "ffmpeg_external-build" / "x.o",
    };
    std::vector<std::filesystem::path> kept = {
        game / "launcher-built.txt",
        gamePath(repo),
        runtime / "SDL3.dll",
        runtime / "settings.ini",
        runtime / "libfoo.so",
        runtime / "libfoo.so.1",
        runtime / "libfoo.dylib",
        runtime / "unknown.cpp",
        game / "notes.txt",
        game / "_deps" / "sdl-build" / "keep.dll",
        ffmpeg / "src" / "ffmpeg-7.1.5.zip",
        build / "deps" / "lib" / "libfoo.a",
        build / "fetch" / "glslang-src" / "CMakeLists.txt",
        build / "hdart-tools" / "python" / "lib.bin",
        repo / "src" / "main.cpp",
    };
    for (const char *name : {"keep.dll", "keep.so", "keep.so.2", "keep.dylib", "keep.zip", "keep.ini"})
        kept.push_back(game / "CMakeFiles" / "probe" / name);
    if (ffmpegBeside) {
        // The build's copy of FFmpeg goes, with its folders, and the game's own copy beside it stays.
        gone.push_back(ffmpeg / "tmp");
        gone.push_back(ffmpeg / "src" / "ffmpeg_external");
        gone.push_back(ffmpeg / "src" / "ffmpeg_external-build");
        kept.push_back(gamePath(repo).parent_path() / ffmpegName());
    } else {
        // Without the game's copy, the FFmpeg folders stay whole, and only the rules' files leave them.
        kept.push_back(ffmpeg / "tmp" / "t.txt");
        kept.push_back(ffmpeg / "src" / "ffmpeg_external" / "bin" / "ffmpeg.exe");
        kept.push_back(ffmpeg / "src" / "ffmpeg_external" / "bin" / "avcodec-61.dll");
        kept.push_back(ffmpeg / "src" / "ffmpeg_external" / "include" / "avcodec.h");
        kept.push_back(ffmpeg / "src" / "ffmpeg_external-build" / "y.txt");
    }
    for (const std::filesystem::path &path : gone)
        require(!present(path), "should be gone: " + pathUtf8(path));
    for (const std::filesystem::path &path : kept)
        require(present(path), "should be kept: " + pathUtf8(path));
}

// logsFolder: beside the player's files with a payload, the workspace itself in a checkout.
void logsFolderPlaces() {
    const std::filesystem::path games = "games";
    require(logsFolder(games, true) == games / "logs", "with a payload, logs sits in the workspace");
    require(logsFolder(games, false) == games, "in a checkout, the workspace is the logs' folder");
}

// The five logs leave the root for logs; another file stays in the root, and the player's files do not change. Nothing
// happens at all without the owner marker.
void tidyMovesLogs() {
    const std::filesystem::path root = scratch("dq8-layout-tidy-logs");
    const std::filesystem::path repo = root / "repo";
    const std::filesystem::path workspace = root / "games";
    const std::filesystem::path logs = workspace / "logs";
    put(workspace / "dq8.log", "first");
    put(workspace / "mods" / "movies" / "clip.mp4", "video");
    require(tidyWorkspace(workspace, repo).empty(), "nothing is tidied without the owner marker");
    require(text(workspace / "dq8.log") == "first" && text(workspace / "mods" / "movies" / "clip.mp4") == "video" &&
                !present(logs),
            "without the marker nothing moves, is removed or is made");

    put(repo / ".dq8recomp-unpacked", "marker\n");
    put(workspace / "dq8.previous.log", "previous");
    put(workspace / "launcher.log", "launcher");
    put(workspace / "launcher-vcvars.log", "vcvars");
    put(workspace / "launcher-step.bat", "step");
    put(workspace / "other.log", "kept");
    put(workspace / "Extracted_Usa" / "mc0" / "SAVE.BIN", "save");
    put(workspace / "Extracted_Usa" / "mods" / "movies" / "clip.mp4", "video");
    const auto players = snapshot(workspace / "Extracted_Usa");

    const std::string summary = tidyWorkspace(workspace, repo);
    require(!summary.empty(), "the tidy reports what it did");
    require(text(logs / "dq8.log") == "first" && text(logs / "dq8.previous.log") == "previous" &&
                text(logs / "launcher.log") == "launcher" && text(logs / "launcher-vcvars.log") == "vcvars" &&
                text(logs / "launcher-step.bat") == "step",
            "the five logs are in logs with their bytes");
    require(!present(workspace / "dq8.log") && !present(workspace / "dq8.previous.log") &&
                !present(workspace / "launcher.log") && !present(workspace / "launcher-vcvars.log") &&
                !present(workspace / "launcher-step.bat"),
            "and none of them is left in the root");
    require(text(workspace / "other.log") == "kept", "a file of another name stays in the root");
    require(text(workspace / "mods" / "movies" / "clip.mp4") == "video", "a folder with a video keeps it");
    require(snapshot(workspace / "Extracted_Usa") == players,
            "mc0, mc1 and mods under Extracted_Usa are byte for byte the same");
    const std::string again = tidyWorkspace(workspace, repo);
    require(again.find("Moved") == std::string::npos && again.find("Removed") == std::string::npos,
            "a second tidy moves and removes nothing: " + again);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// A copy in logs that is older gives way to the root's file; one that is newer stays, and the root's stays with it.
void tidyKeepsNewerLogs() {
    const std::filesystem::path root = scratch("dq8-layout-tidy-newer");
    const std::filesystem::path repo = root / "repo";
    const std::filesystem::path workspace = root / "games";
    put(repo / ".dq8recomp-unpacked", "marker\n");
    put(workspace / "logs" / "dq8.log", "older copy");
    age(workspace / "logs" / "dq8.log", std::chrono::hours(-2));
    put(workspace / "dq8.log", "rewritten by an older launcher");
    put(workspace / "logs" / "launcher.log", "newer copy");
    age(workspace / "logs" / "launcher.log", std::chrono::hours(1));
    put(workspace / "launcher.log", "root copy");
    age(workspace / "launcher.log", std::chrono::hours(-3));

    tidyWorkspace(workspace, repo);
    require(text(workspace / "logs" / "dq8.log") == "rewritten by an older launcher" && !present(workspace / "dq8.log"),
            "the root's log is the newer one, and replaces the older copy");
    require(text(workspace / "logs" / "launcher.log") == "newer copy" &&
                text(workspace / "launcher.log") == "root copy",
            "the copy in logs is newer, so it stays, and the root's log stays where it is");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// A log the move cannot replace stays in the root and is named in the summary; the other logs still move.
void tidySkipsFailedLogs() {
    const std::filesystem::path root = scratch("dq8-layout-tidy-failed");
    const std::filesystem::path repo = root / "repo";
    const std::filesystem::path workspace = root / "games";
    put(repo / ".dq8recomp-unpacked", "marker\n");
    put(workspace / "dq8.log", "blocked");
    // A folder in the way of the copy: the file cannot replace it.
    std::filesystem::create_directories(workspace / "logs" / "dq8.log");
    put(workspace / "launcher.log", "moves");
    const std::string summary = tidyWorkspace(workspace, repo);
    require(text(workspace / "dq8.log") == "blocked", "a log that cannot move stays where it is");
    require(text(workspace / "logs" / "launcher.log") == "moves", "the other logs still move");
    require(summary.find("dq8.log") != std::string::npos, "the summary names the log that stayed: " + summary);
#if defined(_WIN32)
    // A log another process holds open cannot be moved either.
    put(workspace / "launcher-step.bat", "held");
    {
        Locked held(workspace / "launcher-step.bat");
        require(held.ok(), "the log can be held open");
        const std::string heldSummary = tidyWorkspace(workspace, repo);
        require(present(workspace / "launcher-step.bat") && present(workspace / "logs" / "launcher-step.bat") == false,
                "a held log stays in the root");
        require(heldSummary.find("launcher-step.bat") != std::string::npos,
                "the summary names the held log: " + heldSummary);
    }
#endif
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// A link named like a log is not moved, and what it points at is not touched.
void tidyLeavesLinks() {
    const std::filesystem::path root = scratch("dq8-layout-tidy-links");
    const std::filesystem::path repo = root / "repo";
    const std::filesystem::path workspace = root / "games";
    put(repo / ".dq8recomp-unpacked", "marker\n");
    put(root / "outside" / "keep.log", "outside");
    makeLink(workspace / "launcher-step.bat", root / "outside");
    put(workspace / "dq8.log", "moves");
    tidyWorkspace(workspace, repo);
    require(text(workspace / "logs" / "dq8.log") == "moves", "a regular log moves");
    require(present(workspace / "launcher-step.bat") && !present(workspace / "logs" / "launcher-step.bat"),
            "a link named like a log stays in the root");
    require(text(root / "outside" / "keep.log") == "outside", "and what it points at is untouched");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// The mods folder goes when it is empty: its movies folder first, then the folder. A folder with a file in it stays.
void tidyModsFolders() {
    {
        const std::filesystem::path root = scratch("dq8-layout-tidy-mods-empty");
        const std::filesystem::path repo = root / "repo";
        const std::filesystem::path workspace = root / "games";
        put(repo / ".dq8recomp-unpacked", "marker\n");
        std::filesystem::create_directories(workspace / "mods" / "movies");
        tidyWorkspace(workspace, repo);
        require(!present(workspace / "mods"), "an empty mods folder and its empty movies folder are removed");
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    {
        const std::filesystem::path root = scratch("dq8-layout-tidy-mods-notes");
        const std::filesystem::path repo = root / "repo";
        const std::filesystem::path workspace = root / "games";
        put(repo / ".dq8recomp-unpacked", "marker\n");
        std::filesystem::create_directories(workspace / "mods" / "movies");
        put(workspace / "mods" / "notes.txt", "kept");
        tidyWorkspace(workspace, repo);
        require(!present(workspace / "mods" / "movies") && text(workspace / "mods" / "notes.txt") == "kept",
                "an empty movies folder goes, and mods stays for the file in it");
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    {
        const std::filesystem::path root = scratch("dq8-layout-tidy-mods-video");
        const std::filesystem::path repo = root / "repo";
        const std::filesystem::path workspace = root / "games";
        put(repo / ".dq8recomp-unpacked", "marker\n");
        put(workspace / "mods" / "movies" / "clip.mp4", "video");
        tidyWorkspace(workspace, repo);
        require(text(workspace / "mods" / "movies" / "clip.mp4") == "video",
                "a folder with a video keeps the video, and both folders stay");
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
}

// A junction for mods, or one for movies inside it, is not followed: what it points at keeps its files.
void tidyLeavesLinkedMods() {
    const std::filesystem::path root = scratch("dq8-layout-tidy-linked-mods");
    const std::filesystem::path repo = root / "repo";
    const std::filesystem::path workspace = root / "games";
    put(repo / ".dq8recomp-unpacked", "marker\n");
    put(root / "outside-a" / "clip.mp4", "video");
    makeLink(workspace / "mods", root / "outside-a");
    tidyWorkspace(workspace, repo);
    require(present(workspace / "mods") && text(root / "outside-a" / "clip.mp4") == "video",
            "a linked mods folder is left alone, and its target keeps its video");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    const std::filesystem::path second = scratch("dq8-layout-tidy-linked-movies");
    put(second / "repo" / ".dq8recomp-unpacked", "marker\n");
    put(second / "outside-b" / "clip.mp4", "video");
    makeLink(second / "games" / "mods" / "movies", second / "outside-b");
    tidyWorkspace(second / "games", second / "repo");
    require(present(second / "games" / "mods" / "movies") && text(second / "outside-b" / "clip.mp4") == "video",
            "a linked movies folder is left alone, and mods with it");
    std::filesystem::remove_all(second, ec);
}

// Nothing is cleared without the owner marker, the launcher's build marker or the game's executable.
void cleanNeedsABuild() {
    for (int missing = 0; missing < 3; ++missing) {
        const Tree tree = finishedBuild("dq8-layout-clean-needs-" + std::to_string(missing), false);
        const std::filesystem::path needed[] = {tree.repo / ".dq8recomp-unpacked", builtMarkerPath(tree.repo),
                                                gamePath(tree.repo)};
        std::error_code ec;
        std::filesystem::remove(needed[missing], ec);
        require(!ec, "Cannot remove " + pathUtf8(needed[missing]));
        const auto before = snapshot(tree.repo);
        const CleanResult result = cleanBuild(tree.repo);
        require(result.files == 0 && result.bytes == 0 && result.failures.empty() && snapshot(tree.repo) == before,
                "without " + pathUtf8(needed[missing].filename()) + " nothing is cleared");
        std::filesystem::remove_all(tree.root, ec);
    }
}

// The rules, one by one, on a finished build. The player's files and the build's own folders are the same
// afterwards, and a second run changes nothing.
void cleanRemovesByRules() {
    const Tree tree = finishedBuild("dq8-layout-clean-rules", false);
#if defined(__APPLE__)
    // A macOS build is not cleared at all.
    const CleanResult none = cleanBuild(tree.repo);
    require(none.files == 0 && none.bytes == 0, "macOS clears nothing");
    std::error_code ec;
    std::filesystem::remove_all(tree.root, ec);
    return;
#else
    const auto players = snapshot(tree.workspace);
    const auto deps = snapshot(tree.repo / "build" / "deps");
    const auto fetch = snapshot(tree.repo / "build" / "fetch");
    const auto tools = snapshot(tree.repo / "build" / "hdart-tools");
    const CleanResult first = cleanBuild(tree.repo);
    require(first.failures.empty() && !first.stopped && !first.cancelled,
            "the first run finishes without failures: " + joined(first.failures));
    require(first.files > 0 && first.bytes > 0, "it frees files and bytes");
    expectCleaned(tree, false);
    require(snapshot(tree.workspace) == players, "mc0, mc1 and mods are byte for byte the same");
    require(snapshot(tree.repo / "build" / "deps") == deps && snapshot(tree.repo / "build" / "fetch") == fetch &&
                snapshot(tree.repo / "build" / "hdart-tools") == tools,
            "build/deps, build/fetch and build/hdart-tools are the same");
    const auto after = snapshot(tree.repo);
    const CleanResult second = cleanBuild(tree.repo);
    require(second.files == 0 && second.bytes == 0 && second.failures.empty(), "a second run deletes nothing");
    require(snapshot(tree.repo) == after, "and changes nothing");
    std::error_code ec;
    std::filesystem::remove_all(tree.root, ec);
#endif
}

// With the game's ffmpeg beside its executable, the build's FFmpeg folders go, with all that is in them.
void cleanWithFfmpegBeside() {
    const Tree tree = finishedBuild("dq8-layout-clean-ffmpeg", true);
    const CleanResult result = cleanBuild(tree.repo);
    require(result.failures.empty(), "the run finishes without failures: " + joined(result.failures));
    expectCleaned(tree, true);
    std::error_code ec;
    std::filesystem::remove_all(tree.root, ec);
}

// A junction inside build/game, in the root or under CMakeFiles, is never followed: its target keeps every file.
void cleanLeavesLinks() {
    const Tree tree = finishedBuild("dq8-layout-clean-links", false);
    const std::filesystem::path game = tree.repo / "build" / "game";
    const std::filesystem::path outside = tree.root / "outside";
    put(outside / "keep.obj", "target");
    put(outside / "build.ninja", "target");
    put(outside / "keep.exe", "target");
    makeLink(game / "linked", outside);
    makeLink(game / "CMakeFiles" / "linked", outside);
    const auto before = snapshot(outside);
    const CleanResult result = cleanBuild(tree.repo);
    require(result.failures.empty(), "the run finishes without failures: " + joined(result.failures));
    require(snapshot(outside) == before, "a junction inside build/game keeps its target, whatever the rules name");
    require(present(game / "linked") && present(game / "CMakeFiles" / "linked"), "and the links stay");
    std::error_code ec;
    std::filesystem::remove_all(tree.root, ec);
}

// A stamp that stays stops the run: the stamps before it go, nothing after it is deleted, and once it is released a run
// finishes the job. The first stamp held leaves the build as it was.
void cleanStopsAtLockedStamp() {
#if defined(_WIN32)
    {
        const Tree tree = finishedBuild("dq8-layout-clean-locked", false);
        const std::filesystem::path game = tree.repo / "build" / "game";
        const std::filesystem::path generated = tree.repo / "build" / "generated";
        {
            Locked held(game / ".ninja_deps");
            require(held.ok(), "the stamp can be held open");
            const CleanResult result = cleanBuild(tree.repo);
            require(result.stopped && !result.failures.empty(), "a stamp that stays stops the run");
            require(!present(generated / "launcher-translated.txt") && !present(game / ".ninja_log"),
                    "the stamps before it are gone");
            require(present(game / ".ninja_deps") && present(game / "CMakeCache.txt") &&
                        present(generated / "SLUS_212.07" / "FUN_1.cpp") && present(game / "CMakeFiles" / "x.obj") &&
                        present(game / "build.ninja"),
                    "and nothing after it is deleted");
        }
        const CleanResult again = cleanBuild(tree.repo);
        require(!again.stopped && again.failures.empty(), "once released, a run finishes: " + joined(again.failures));
        expectCleaned(tree, false);
        std::error_code ec;
        std::filesystem::remove_all(tree.root, ec);
    }
    {
        const Tree tree = finishedBuild("dq8-layout-clean-locked-first", false);
        const auto before = snapshot(tree.repo);
        {
            Locked held(tree.repo / "build" / "generated" / "launcher-translated.txt");
            require(held.ok(), "the first stamp can be held open");
            const CleanResult result = cleanBuild(tree.repo);
            require(result.stopped && result.files == 0, "the first stamp held, nothing is deleted");
        }
        require(snapshot(tree.repo) == before, "and the build is as it was");
        std::error_code ec;
        std::filesystem::remove_all(tree.root, ec);
    }
#endif
}

// Interrupting the clean-up at each point, then running it again, reaches the state an uninterrupted run reaches.
void cleanResumes() {
    const Tree reference = finishedBuild("dq8-layout-clean-reference", false);
    require(cleanBuild(reference.repo).failures.empty(), "the reference run finishes");
    const auto done = snapshot(reference.repo);
    int interrupted = 0;
    for (int after = 0; after < 400; ++after) {
        const Tree tree = finishedBuild("dq8-layout-clean-resume", false);
        int calls = 0;
        const CleanResult partial = cleanBuild(tree.repo, [&calls, after] { return calls++ >= after; });
        if (!partial.cancelled) {
            require(snapshot(tree.repo) == done, "a run that is not interrupted reaches the reference state");
            std::error_code ec;
            std::filesystem::remove_all(tree.root, ec);
            break;
        }
        ++interrupted;
        require(present(builtMarkerPath(tree.repo)) && present(gamePath(tree.repo)),
                "an interrupted run keeps the game and its marker");
        const CleanResult resumed = cleanBuild(tree.repo);
        require(!resumed.cancelled && resumed.failures.empty(), "the run again finishes: " + joined(resumed.failures));
        require(snapshot(tree.repo) == done,
                "stopped after " + std::to_string(after) + " checks, the run again reaches the same state");
        std::error_code ec;
        std::filesystem::remove_all(tree.root, ec);
    }
    require(interrupted > 20, "the clean-up was stopped at many points: " + std::to_string(interrupted));
    std::error_code ec;
    std::filesystem::remove_all(reference.root, ec);
}

// A file whose path is past 260 characters is deleted with the folders it was in, and a read-only file is deleted too.
void cleanLongPathsAndReadOnly() {
    const Tree tree = finishedBuild("dq8-layout-clean-long", false);
    const std::filesystem::path game = tree.repo / "build" / "game";
    const std::filesystem::path deep = deepFolder(game / "src");
    put(longForm(deep) / "long.obj", "object");
    put(game / "readonly.obj", "object");
    std::error_code ec;
    std::filesystem::permissions(game / "readonly.obj", std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::remove, ec);
    require(!ec, "the file can be made read-only");
    const CleanResult result = cleanBuild(tree.repo);
    require(result.failures.empty(), "the run finishes without failures: " + joined(result.failures));
    require(!present(longForm(deep / "long.obj")), "a file past 260 characters is deleted");
    require(!present(longForm(deep)), "and the folders it was in go once empty");
    require(!present(game / "readonly.obj"), "a read-only file is deleted");
    std::filesystem::remove_all(tree.root, ec);
}

} // namespace

// Run by launcher_tests.cpp: the logs, the workspace tidy and the build's clean-up.
void launcherLayoutTests() {
    logsFolderPlaces();
    tidyMovesLogs();
    tidyKeepsNewerLogs();
    tidySkipsFailedLogs();
    tidyLeavesLinks();
    tidyModsFolders();
    tidyLeavesLinkedMods();
    cleanNeedsABuild();
    cleanRemovesByRules();
    // A macOS build is never cleared, so there is nothing for the rest to see.
    if constexpr (!kOnMac) {
        cleanWithFfmpegBeside();
        cleanLeavesLinks();
        cleanStopsAtLockedStamp();
        cleanResumes();
        cleanLongPathsAndReadOnly();
    }
}
