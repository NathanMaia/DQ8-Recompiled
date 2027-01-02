#include "launcher_layout.h"

#include "launcher_iso.h"
#include "launcher_pipeline.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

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
// The owner marker launcher_payload.cpp writes in the unpacked source. Its constant is private there, so the name is
// kept here as well.
constexpr const char *kOwnerMarker = ".dq8recomp-unpacked";
// The workspace's folder for the logs, beside the player's files.
constexpr const char *kLogsFolder = "logs";
// The logs an older launcher wrote in the workspace's root.
constexpr const char *kRootLogs[] = {"dq8.log", "dq8.previous.log", "launcher.log", "launcher-vcvars.log",
                                     "launcher-step.bat"};
// CMake's own files, removed wherever they are under build/game.
constexpr const char *kCMakeFileNames[] = {"build.ninja", "cmake_install.cmake", "compile_commands.json"};
// Compiler and linker outputs, by extension in lower case.
constexpr const char *kBuildExtensions[] = {".obj", ".o",  ".lib", ".a",   ".exp", ".ilk",
                                            ".pdb", ".pch", ".gch", ".res", ".rsp"};

// What a path is, found without following a link. MSVC's std::filesystem (checked with VS 2026) reports a junction
// as neither a file nor a folder, and remove() on it removes only the junction, so the reparse point attribute is
// looked at first and a link is never passed to remove(). recursive_directory_iterator did not enter a junction in
// that check, but the walks here list one folder at a time and do not rely on it; remove_all is not used at all.
enum class Kind : uint8_t { Missing, File, Folder, Link, Other };

// One entry of a folder, read whole before anything in the folder changes. The lower-case forms are what the rules
// match.
struct Child {
    std::filesystem::path path; // the folder's path plus the name
    std::filesystem::path name;
    std::string lowerName;
    std::string lowerExt;
    Kind kind = Kind::Other;
};

// One cleanBuild run: the build folder as it resolves, what it has done, and whether it must stop.
struct Clean {
    std::string buildKey;                // build/, resolved and comparable (see comparableKey)
    std::function<bool()> cancelled;     // asked before each deletion; empty: never
    CleanResult *result = nullptr;
    bool stopped = false;                // nothing more is deleted: cancelled, or a stamp stayed
    std::filesystem::path checkedFolder; // the folder insideBuild resolved last, so each folder is resolved once
    bool checkedWithin = false;
};

// The path the Windows file functions take. Only their \\?\ form opens a path of 260 characters or more, and it
// needs an absolute path with backslashes, so forward slashes are normalised first. Other systems use the path as
// it is.
std::filesystem::path openable(const std::filesystem::path &path) {
#if defined(_WIN32)
    std::error_code ec;
    const std::filesystem::path full = std::filesystem::absolute(path, ec).lexically_normal();
    if (ec || full.empty())
        return path;
    const std::wstring text = full.native();
    if (text.starts_with(L"\\\\?\\"))
        return full;
    if (text.starts_with(L"\\\\"))
        return std::filesystem::path(L"\\\\?\\UNC\\" + text.substr(2u));
    return std::filesystem::path(L"\\\\?\\" + text);
#else
    return path;
#endif
}

std::string lowerAscii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// A path's text for comparing folders: without the \\?\ prefix that a canonical path may carry, and in lower case on
// Windows, where names do not differ by case.
std::string comparableKey(const std::filesystem::path &path) {
    std::string text = pathUtf8(path.lexically_normal());
    if (text.starts_with("\\\\?\\"))
        text.erase(0u, 4u);
#if defined(_WIN32)
    text = lowerAscii(text);
#endif
    return text;
}

// Whether key is folder or a folder under it, both from comparableKey.
bool keyWithin(const std::string &key, const std::string &folder) {
    if (key == folder)
        return true;
    return key.size() > folder.size() && key.starts_with(folder) &&
           key[folder.size()] == std::filesystem::path::preferred_separator;
}

// Whether the path is a reparse point: a junction on Windows. Never true elsewhere.
bool reparsePoint(const std::filesystem::path &openPath) {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(openPath.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    (void)openPath;
    return false;
#endif
}

// What a path is, without following a link. Anything std::filesystem cannot tell apart is Other, and is left alone.
Kind kindOf(const std::filesystem::path &path) {
    const std::filesystem::path openPath = openable(path);
    std::error_code ec;
    const std::filesystem::file_status status = std::filesystem::symlink_status(openPath, ec);
    if (status.type() == std::filesystem::file_type::not_found)
        return Kind::Missing;
    if (ec)
        return Kind::Other;
    if (reparsePoint(openPath) || std::filesystem::is_symlink(status))
        return Kind::Link;
    if (std::filesystem::is_regular_file(status))
        return Kind::File;
    if (std::filesystem::is_directory(status))
        return Kind::Folder;
    return Kind::Other;
}

// Windows refuses to delete a read-only file, so its flag is cleared first.
void clearReadOnly(const std::filesystem::path &openPath) {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(openPath.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) != 0)
        SetFileAttributesW(openPath.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
#else
    (void)openPath;
#endif
}

// The entries of a folder, read whole, so that deleting one does not disturb the listing.
std::vector<Child> childrenOf(Clean &clean, const std::filesystem::path &folder) {
    std::vector<Child> children;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(openable(folder), ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        Child child;
        child.name = it->path().filename();
        child.path = folder / child.name;
        child.lowerName = lowerAscii(pathUtf8(child.name));
        child.lowerExt = lowerAscii(pathUtf8(child.name.extension()));
        child.kind = kindOf(child.path);
        children.push_back(std::move(child));
    }
    if (ec)
        clean.result->failures.push_back("Cannot read " + pathUtf8(folder) + ": " + ec.message());
    return children;
}

// Asked before each deletion. Once it says stop, nothing more is deleted.
bool halted(Clean &clean) {
    if (!clean.stopped && clean.cancelled && clean.cancelled()) {
        clean.result->cancelled = true;
        clean.stopped = true;
    }
    return clean.stopped;
}

// Whether folder, with its links followed, lies inside build/. Nothing is deleted from a folder that does not.
bool insideBuild(Clean &clean, const std::filesystem::path &folder) {
    if (folder == clean.checkedFolder)
        return clean.checkedWithin;
    std::error_code ec;
    const std::filesystem::path real = std::filesystem::canonical(openable(folder), ec);
    clean.checkedFolder = folder;
    clean.checkedWithin = !ec && keyWithin(comparableKey(real), clean.buildKey);
    if (!clean.checkedWithin)
        clean.result->failures.push_back("Left " + pathUtf8(folder) + ": it does not resolve inside build/.");
    return clean.checkedWithin;
}

// Deletes one regular file. A failure is recorded and the run goes on; the size counts once the file is gone.
void deleteFile(Clean &clean, const std::filesystem::path &file) {
    if (halted(clean) || !insideBuild(clean, file.parent_path()))
        return;
    const std::filesystem::path openPath = openable(file);
    std::error_code sizeError;
    const std::uintmax_t size = std::filesystem::file_size(openPath, sizeError);
    clearReadOnly(openPath);
    std::error_code ec;
    const bool removed = std::filesystem::remove(openPath, ec);
    if (ec) {
        clean.result->failures.push_back("Cannot delete " + pathUtf8(file) + ": " + ec.message());
        return;
    }
    if (removed) {
        ++clean.result->files;
        clean.result->bytes += sizeError ? 0u : size;
    }
}

// Removes a folder once nothing is left in it. remove() refuses a folder that is not empty, so nothing else is deleted.
void removeIfEmpty(Clean &clean, const std::filesystem::path &folder) {
    if (halted(clean))
        return;
    std::error_code ec;
    const bool empty = std::filesystem::is_empty(openable(folder), ec);
    if (ec) {
        clean.result->failures.push_back("Cannot read " + pathUtf8(folder) + ": " + ec.message());
        return;
    }
    if (!empty)
        return;
    std::filesystem::remove(openable(folder), ec);
    if (ec)
        clean.result->failures.push_back("Cannot delete " + pathUtf8(folder) + ": " + ec.message());
}

// Files no rule deletes: the game's libraries and settings, archives, and the launcher's marker of its own build. An
// .exe is one of them unless exe says otherwise.
bool isKeptFile(const std::string &lowerName, bool exe) {
    if (lowerName == "launcher-built.txt")
        return true;
    if (lowerName.ends_with(".exe"))
        return exe;
    return lowerName.ends_with(".dll") || lowerName.ends_with(".dylib") || lowerName.ends_with(".ini") ||
           lowerName.ends_with(".zip") || lowerName.ends_with(".so") || lowerName.find(".so.") != std::string::npos;
}

// A compiler or linker output, or one of CMake's files, in whatever folder it is.
bool isBuildOutput(const Child &child) {
    for (const char *extension : kBuildExtensions)
        if (child.lowerExt == extension)
            return true;
    for (const char *name : kCMakeFileNames)
        if (child.lowerName == name)
            return true;
    return false;
}

// Deletes what is inside folder, and folder itself once it is empty. Folders are walked without following a link: a
// link stays, and so does its folder. With keepProtected, the files isKeptFile names stay too.
void eraseFolder(Clean &clean, const std::filesystem::path &folder, bool keepProtected) {
    if (halted(clean) || !insideBuild(clean, folder))
        return;
    for (const Child &child : childrenOf(clean, folder)) {
        if (halted(clean))
            return;
        if (child.kind == Kind::File) {
            if (!keepProtected || !isKeptFile(child.lowerName, true))
                deleteFile(clean, child.path);
        } else if (child.kind == Kind::Folder) {
            eraseFolder(clean, child.path, keepProtected);
        }
    }
    removeIfEmpty(clean, folder);
}

// build/game by the rules. CMake's files and the compiler or linker outputs go wherever they are under it. Under
// CMakeFiles and _deps, and not within ffmpeg_external, whatever isKeptFile does not keep goes too, .exe included:
// CMake's test programs leave with their folder. Folders emptied by this are removed afterwards, by pruneFolders.
void sweepFolder(Clean &clean, const std::filesystem::path &folder, bool cmakeFolder, bool ffmpegFolder) {
    if (halted(clean) || !insideBuild(clean, folder))
        return;
    for (const Child &child : childrenOf(clean, folder)) {
        if (halted(clean))
            return;
        if (child.kind == Kind::Folder) {
            sweepFolder(clean, child.path, cmakeFolder || child.lowerName == "cmakefiles" || child.lowerName == "_deps",
                        ffmpegFolder || child.lowerName == "ffmpeg_external");
        } else if (child.kind == Kind::File &&
                   (isBuildOutput(child) || (cmakeFolder && !ffmpegFolder && !isKeptFile(child.lowerName, false)))) {
            deleteFile(clean, child.path);
        }
    }
}

// Removes the folders under folder that are empty, deepest first. The root itself stays.
void pruneFolders(Clean &clean, const std::filesystem::path &folder, bool root) {
    if (halted(clean) || !insideBuild(clean, folder))
        return;
    for (const Child &child : childrenOf(clean, folder))
        if (child.kind == Kind::Folder)
            pruneFolders(clean, child.path, false);
    if (!root)
        removeIfEmpty(clean, folder);
}

// Deletes one stamp, a file or a folder of them. When one stays, the run stops there: nothing after it is deleted, so a
// build half cleared cannot look finished. False when the run must stop.
bool eraseStamp(Clean &clean, const std::filesystem::path &stamp) {
    const Kind kind = kindOf(stamp);
    if (kind == Kind::Missing)
        return true;
    if (halted(clean))
        return false;
    if (kind == Kind::File)
        deleteFile(clean, stamp);
    else if (kind == Kind::Folder)
        eraseFolder(clean, stamp, true);
    else
        clean.result->failures.push_back("Cannot delete " + pathUtf8(stamp) + ": it is a link or not a file.");
    if (kindOf(stamp) == Kind::Missing)
        return true;
    if (!clean.result->cancelled)
        clean.result->stopped = true;
    clean.stopped = true;
    return false;
}

// Whether ffmpeg (.exe) is beside the game's executable.
bool ffmpegBesideGame(const std::filesystem::path &repo) {
#if defined(_WIN32)
    const char *name = "ffmpeg.exe";
#else
    const char *name = "ffmpeg";
#endif
    return kindOf(gamePath(repo).parent_path() / name) == Kind::File;
}

// Moves one of an older launcher's logs from the workspace's root to logs, replacing the copy there, unless that
// copy is newer: an older launcher may have written the root again, so the root's file is then the newer one. Only
// a regular file moves.
void moveLog(const std::filesystem::path &from, const std::filesystem::path &to, std::vector<std::string> &lines) {
    const std::string name = pathUtf8(from.filename());
    const Kind source = kindOf(from);
    if (source == Kind::Missing)
        return;
    if (source != Kind::File) {
        lines.push_back("Left " + name + " in the workspace: it is not a regular file.");
        return;
    }
    if (kindOf(to) != Kind::Missing) {
        if (kindOf(to) != Kind::File) {
            lines.push_back("Left " + name + " in the workspace: " + pathUtf8(to) + " is not a regular file.");
            return;
        }
        std::error_code sourceError, targetError;
        const auto sourceTime = std::filesystem::last_write_time(openable(from), sourceError);
        const auto targetTime = std::filesystem::last_write_time(openable(to), targetError);
        if (sourceError || targetError) {
            lines.push_back("Cannot compare " + name + " with the copy in logs: " +
                            (sourceError ? sourceError : targetError).message());
            return;
        }
        if (targetTime > sourceTime) {
            lines.push_back("Kept " + name + " in the workspace: the copy in logs is newer.");
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(openable(from), openable(to), ec);
    lines.push_back(ec ? "Cannot move " + name + " to logs: " + ec.message() : "Moved " + name + " to logs.");
}

// Removes a folder when it is empty, with remove() and never remove_all. A link, or a file in its place, is left alone.
void removeEmptyFolder(const std::filesystem::path &folder, std::vector<std::string> &lines) {
    if (kindOf(folder) != Kind::Folder)
        return;
    std::error_code ec;
    const bool empty = std::filesystem::is_empty(openable(folder), ec);
    if (ec) {
        lines.push_back("Cannot read " + pathUtf8(folder) + ": " + ec.message());
        return;
    }
    if (!empty) {
        lines.push_back("Kept " + pathUtf8(folder) + ": it is not empty.");
        return;
    }
    std::filesystem::remove(openable(folder), ec);
    lines.push_back(ec ? "Cannot delete " + pathUtf8(folder) + ": " + ec.message()
                       : "Removed " + pathUtf8(folder) + ".");
}

// The workspace's mods folder: its movies folder, then the folder itself, each removed only when empty. A link is never
// followed or removed.
void tidyMods(const std::filesystem::path &mods, std::vector<std::string> &lines) {
    const Kind kind = kindOf(mods);
    if (kind == Kind::Missing)
        return;
    if (kind != Kind::Folder) {
        lines.push_back("Left " + pathUtf8(mods) + " where it is: it is not a regular folder.");
        return;
    }
    removeEmptyFolder(mods / "movies", lines);
    removeEmptyFolder(mods, lines);
}

} // namespace

std::filesystem::path logsFolder(const std::filesystem::path &workspace, bool hasPayload) {
    return hasPayload ? workspace / kLogsFolder : workspace;
}

std::string tidyWorkspace(const std::filesystem::path &workspace, const std::filesystem::path &repo) {
    std::error_code ec;
    if (!std::filesystem::exists(openable(repo / kOwnerMarker), ec))
        return {};
    std::vector<std::string> lines;
    const std::filesystem::path logs = logsFolder(workspace, true);
    std::error_code createError;
    std::filesystem::create_directories(openable(logs), createError);
    if (createError)
        lines.push_back("Cannot create " + pathUtf8(logs) + ": " + createError.message());
    for (const char *name : kRootLogs)
        moveLog(workspace / name, logs / name, lines);
    tidyMods(workspace / "mods", lines);
    std::string summary;
    for (const std::string &line : lines)
        summary += line + "\n";
    return summary;
}

CleanResult cleanBuild(const std::filesystem::path &repo, const std::function<bool()> &cancelled) {
    CleanResult result;
#if defined(__APPLE__)
    // A macOS build is not cleared: a release copies its tools anew each time.
    (void)repo;
    (void)cancelled;
    return result;
#else
    const std::filesystem::path build = repo / "build";
    const std::filesystem::path game = build / "game";
    const std::filesystem::path generated = build / "generated";
    const std::filesystem::path ffmpegPrefix = game / "thirdparty" / "ffmpeg-prefix";
    // Only a build the launcher finished, of the game it plays: a checkout's build is none of its business.
    std::error_code ec;
    if (!std::filesystem::exists(openable(repo / kOwnerMarker), ec) || kindOf(builtMarkerPath(repo)) != Kind::File ||
        kindOf(gamePath(repo)) != Kind::File)
        return result;
    std::error_code resolveError;
    const std::filesystem::path real = std::filesystem::canonical(openable(build), resolveError);
    if (resolveError) {
        result.failures.push_back("Cannot resolve " + pathUtf8(build) + ": " + resolveError.message());
        return result;
    }
    Clean clean;
    clean.buildKey = comparableKey(real);
    clean.cancelled = cancelled;
    clean.result = &result;

    // 1. The stamps first: a build without them starts over, so a run cut short never looks finished.
    const std::filesystem::path stamps[] = {generated / "launcher-translated.txt", game / ".ninja_log",
                                            game / ".ninja_deps", game / "CMakeCache.txt",
                                            ffmpegPrefix / "src" / "ffmpeg_external-stamp"};
    for (const std::filesystem::path &stamp : stamps)
        if (!eraseStamp(clean, stamp))
            return result;
    // 2. build/generated, whole: the translated sources, which the next translation writes again.
    if (kindOf(generated) == Kind::Folder)
        eraseFolder(clean, generated, true);
    // 3. build/game by the rules.
    if (kindOf(game) == Kind::Folder)
        sweepFolder(clean, game, false, false);
    // 4. The FFmpeg folders, only once ffmpeg is beside the game's executable.
    if (ffmpegBesideGame(repo)) {
        const std::filesystem::path folders[] = {ffmpegPrefix / "tmp", ffmpegPrefix / "src" / "ffmpeg_external",
                                                 ffmpegPrefix / "src" / "ffmpeg_external-build"};
        for (const std::filesystem::path &folder : folders)
            if (kindOf(folder) == Kind::Folder)
                eraseFolder(clean, folder, false);
    }
    // 5. The folders left empty inside build/game.
    if (kindOf(game) == Kind::Folder)
        pruneFolders(clean, game, true);
    return result;
#endif
}

} // namespace dq8::launcher
