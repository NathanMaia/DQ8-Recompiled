#include "launcher_payload.h"

#include "launcher_iso.h"
#include "launcher_json.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

namespace dq8::launcher {
namespace {
// In the unpacked folder: the launcher made it, so it may replace its contents.
constexpr const char *kOwnerMarker = ".dq8recomp-unpacked";
// In its build/: which payload version it holds.
constexpr const char *kVersionMarker = "payload-unpacked.txt";
// In build/hdart-tools: which payload version its copies of the HD art tools are from; written last.
constexpr const char *kToolsMarker = "tools-unpacked.txt";
// The Tools page lists them in this order.
constexpr const char *kToolOrder[] = {"Python", "CMake", "Ninja", "pkgconf", "SDL3", "FFmpeg"};
#if defined(_WIN32)
constexpr const char *kNinja = "ninja.exe";
#else
constexpr const char *kNinja = "ninja";
#endif
constexpr const char *kCancelled = "Cancelled.";

std::string generatorRunning(long pid) {
    return "HD art is still being made (process " + std::to_string(pid) +
           "). Wait for it to finish, then try again.";
}

std::string readFile(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

// CMake reads backslashes in a -D value as escapes in some places.
std::string cmakePath(const std::filesystem::path &path) {
    const std::u8string text = path.generic_u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

uint64_t treeBytes(const std::filesystem::path &dir) {
    uint64_t bytes = 0u;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code entryError;
        if (it->is_regular_file(entryError))
            bytes += it->file_size(entryError);
    }
    return bytes;
}

bool copyTree(const std::filesystem::path &from, const std::filesystem::path &to,
              std::filesystem::file_time_type copied, uint64_t &done, uint64_t total,
              const std::function<bool(uint64_t, uint64_t)> &progress, std::string &error) {
    std::error_code ec;
    std::filesystem::create_directories(to, ec);
    for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        const std::filesystem::path target = to / it->path().lexically_relative(from);
        std::error_code entryError;
        if (it->is_symlink(entryError)) {
            std::filesystem::remove(target, entryError);
            std::filesystem::copy_symlink(it->path(), target, entryError);
        } else if (it->is_directory(entryError)) {
            std::filesystem::create_directories(target, entryError);
        } else {
            std::filesystem::copy_file(it->path(), target, std::filesystem::copy_options::overwrite_existing,
                                       entryError);
            // Windows keeps the download's time, which an unzip may have moved
            // by the time zone. Earlier than the last build's objects, a changed
            // file would not be compiled again; later than now, see
            // settleFutureFiles.
            if (!entryError) {
                std::error_code timeError;
                std::filesystem::last_write_time(target, copied, timeError);
            }
            done += entryError ? 0u : it->file_size(entryError);
        }
        if (entryError) {
            error = "Cannot copy " + pathUtf8(target) + ": " + entryError.message();
            return false;
        }
        if (progress && !progress(done, total)) {
            error = kCancelled;
            return false;
        }
    }
    if (ec) {
        error = "Cannot read " + pathUtf8(from) + ": " + ec.message();
        return false;
    }
    return true;
}

// The Python's home: the folder above bin/ on Linux, where python-build-standalone keeps its libraries and Pillow.
std::filesystem::path pythonHome(const std::filesystem::path &python) {
    const std::filesystem::path dir = python.parent_path();
    return dir.filename() == "bin" ? dir.parent_path() : dir;
}

// The bytes the HD art tools take, for an AppImage's copy: the Python's home and the upscaler's folder.
uint64_t hdArtToolsBytes(const Payload &payload) {
    return treeBytes(pythonHome(payload.python)) +
           (payload.upscaler.empty() ? 0u : treeBytes(payload.upscaler.parent_path()));
}

// Copies the HD art tools whole, so the Python keeps its libraries and Pillow, and the upscaler its models beside
// it. An earlier copy is replaced; the version marker is written last, so a copy cut short is not taken for done.
bool copyHdArtTools(const Payload &payload, const std::filesystem::path &repo,
                    const std::function<bool(uint64_t, uint64_t)> &progress, uint64_t &done, uint64_t total,
                    std::string &error) {
    const std::filesystem::path folder = hdArtToolsFolder(repo);
    if (const long pid = processRunningFrom(folder); pid != 0) {
        error = generatorRunning(pid);
        return false;
    }
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    const auto copied = std::filesystem::file_time_type::clock::now();
    bool ok = copyTree(pythonHome(payload.python), folder / "python", copied, done, total, progress, error);
    if (ok && !payload.upscaler.empty()) {
        ok = copyTree(payload.upscaler.parent_path(), folder / "upscaler", copied, done, total, progress, error);
        // Linux runs the program from the copy, so it must stay executable whatever the copy kept.
        if (ok)
            std::filesystem::permissions(folder / "upscaler" / payload.upscaler.filename(),
                                         std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                                             std::filesystem::perms::others_exec,
                                         std::filesystem::perm_options::add, ec);
    }
    if (ok) {
        std::ofstream marker(folder / kToolsMarker, std::ios::binary | std::ios::trunc);
        marker << payload.version << "\n";
        marker.close();
        ok = static_cast<bool>(marker);
        if (!ok)
            error = "Cannot write " + pathUtf8(folder / kToolsMarker) + ".";
    }
    // A copy cut short is of no use, and it holds space the build may need.
    if (!ok)
        std::filesystem::remove_all(folder, ec);
    return ok;
}
} // namespace

std::optional<Payload> loadPayload(const std::filesystem::path &root, std::string &error) {
    const std::string text = readFile(root / "payload.json");
    JsonValue manifest;
    if (text.empty()) {
        error = "There is no payload.json in " + pathUtf8(root) + ".";
        return std::nullopt;
    }
    if (!parseJson(text, manifest, error))
        return std::nullopt;
    Payload payload;
    payload.root = root;
    payload.version = manifest["version"].string;
    payload.platform = manifest["platform"].string;
    const JsonValue &paths = manifest["paths"];
    const auto path = [&](const char *key) { return root / utf8Path(paths[key].string); };
    payload.source = path("source");
    payload.fetch = path("fetch");
    payload.deps = path("deps");
    payload.python = path("python");
    payload.cmakeBin = path("cmake");
    payload.ninjaBin = path("ninja");
    payload.pkgconf = path("pkgconf");
    // An antivirus may have taken it away since the download.
    std::error_code recompilerError;
    if (!paths["recompiler"].string.empty() && std::filesystem::is_regular_file(path("recompiler"), recompilerError))
        payload.recompiler = path("recompiler");
    // Optional, like the recompiler: without it the HD art is unavailable, and the payload loads.
    std::error_code upscalerError;
    if (!paths["upscaler"].string.empty() && std::filesystem::is_regular_file(path("upscaler"), upscalerError)) {
        payload.upscaler = path("upscaler");
        payload.models = payload.upscaler.parent_path() / "models";
    }
    for (const char *name : kToolOrder) {
        const JsonValue &version = manifest["versions"][name];
        if (version.kind == JsonValue::Kind::String)
            payload.versions.emplace_back(name, version.string);
    }
    for (const JsonValue &name : manifest["fetched"].array)
        payload.fetched.push_back(name.string);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(payload.source / "setup.py", ec) ||
        !std::filesystem::exists(payload.python, ec) || !std::filesystem::is_directory(payload.cmakeBin, ec)) {
        error = "The payload in " + pathUtf8(root) + " is incomplete.";
        return std::nullopt;
    }
    return payload;
}

std::optional<Payload> findPayload() {
    // The executable's folder, or the bundle's Resources on macOS.
    const char *base = SDL_GetBasePath();
    if (!base)
        return std::nullopt;
    std::string error;
    return loadPayload(utf8Path(base) / "payload", error);
}

std::filesystem::path unpackedSource(const std::filesystem::path &workspace) { return workspace / "DQ8Recomp-source"; }

ChildEnvironment payloadEnvironment(const Payload &payload, const std::filesystem::path &repo) {
    ChildEnvironment environment;
    environment.extraPath = {pathUtf8(payload.python.parent_path()), pathUtf8(payload.cmakeBin),
                             pathUtf8(payload.ninjaBin), pathUtf8(payload.pkgconf.parent_path())};
    environment.set.emplace_back("PKG_CONFIG_PATH", pathUtf8(repo / "build" / "deps" / "lib" / "pkgconfig"));
    return environment;
}

std::vector<std::string> payloadCMakeArgs(const Payload &payload, const std::filesystem::path &repo) {
    const std::filesystem::path build = repo / "build";
    std::vector<std::string> args = {
        "-DCMAKE_PREFIX_PATH=" + cmakePath(build / "deps"),
        // Cached otherwise: unpacking a newer release elsewhere left CMake
        // running the ninja of a folder that was gone.
        "-DCMAKE_MAKE_PROGRAM=" + cmakePath(payload.ninjaBin / kNinja),
        "-DPKG_CONFIG_EXECUTABLE=" + cmakePath(payload.pkgconf),
        // The .pc files name the machine the payload was built on.
        "-DPKG_CONFIG_ARGN=--define-prefix",
        "-DPython3_EXECUTABLE=" + cmakePath(payload.python),
#if defined(__APPLE__)
        // A release builds the same on every Mac: none of Homebrew's libraries
        // or its keg-only LLVM, which find_program would reach by name.
        "-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local",
        "-DCMAKE_IGNORE_PATH=/opt/homebrew/opt/llvm/bin;/usr/local/opt/llvm/bin",
#endif
    };
    for (const std::string &name : payload.fetched) {
        if (name.size() <= 4u || !name.ends_with("-src"))
            continue;
        // "spirv_cross-src" holds FetchContent's spirv_cross.
        std::string upper = name.substr(0, name.size() - 4u);
        std::transform(upper.begin(), upper.end(), upper.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        args.push_back("-DFETCHCONTENT_SOURCE_DIR_" + upper + "=" + cmakePath(build / "fetch" / name));
    }
    return args;
}

PathOverflow pathOverflow(const std::filesystem::path &dir, const std::filesystem::path &at, size_t limit) {
    PathOverflow worst;
    const auto measure = [&](const std::filesystem::path &path, bool folder) {
        // The limit counts the path's end, and a folder leaves room for a
        // file's 8.3 name.
        const size_t room = limit - (folder ? 13u : 1u);
        const size_t length = path.native().size();
        if (length > room && length - room > worst.over)
            worst = {path, length - room};
    };
    // The tree's own folder too: past the limit it cannot be listed, and the
    // loop below would end on that error with nothing measured. A folder
    // within the limit lists, so no entry is missed for its length.
    measure(at, true);
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code entryError;
        measure(at / it->path().lexically_relative(dir), it->is_directory(entryError) && !it->is_symlink(entryError));
    }
    return worst;
}

bool payloadFits(const Payload &payload, const std::filesystem::path &repo, size_t limit, std::string &error) {
    const std::filesystem::path build = repo / "build";
    PathOverflow own, copy;
    for (const auto &[from, to] : {std::pair{payload.source, repo}, std::pair{payload.fetch, build / "fetch"},
                                   std::pair{payload.deps, build / "deps"}}) {
        for (const auto &[worst, at] : {std::pair{&own, from}, std::pair{&copy, to}}) {
            const PathOverflow found = pathOverflow(from, at, limit);
            if (found.over > worst->over)
                *worst = found;
        }
    }
    // The copy from a file out of reach fails wherever it goes, so say that first.
    const std::string limitText = "Windows limits a path to " + std::to_string(limit) + " characters, and ";
    if (own.over > 0u)
        error = limitText + "this launcher's own files need " + std::to_string(own.over) + " more where it is, in " +
                pathUtf8(payload.root.parent_path()) + ". Move that folder somewhere shorter, such as C:\\DQ8Recomp, "
                "and open the launcher from there.";
    else if (copy.over > 0u)
        error = limitText + "the game's files would need " + std::to_string(copy.over) + " more in " +
                pathUtf8(repo.parent_path()) + ". Choose a shorter folder for the game files on the Game folder "
                "page, such as C:\\DQ8Recomp.";
    return own.over == 0u && copy.over == 0u;
}

Unpacked unpackPayload(const Payload &payload, const std::filesystem::path &repo,
                       const std::function<bool(uint64_t, uint64_t)> &progress, std::string &error,
                       std::string *hdArtProblem) {
    std::error_code ec;
    const std::filesystem::path build = repo / "build";
    const bool owned = std::filesystem::exists(repo / kOwnerMarker, ec);
    const bool appImage = runsFromAppImage();
    if (owned && readFile(build / kVersionMarker) == payload.version + "\n" &&
        std::filesystem::is_regular_file(repo / "setup.py", ec)) {
        if (!appImage || hdArtCopies(payload, repo).ready)
            return Unpacked::AlreadyThere;
        // An AppImage whose tools were never copied (the build was made outside one): only they are copied, so
        // the source keeps its times and the build what it had.
        std::string problem;
        if (installHdArtTools(payload, repo, progress, problem))
            return Unpacked::Copied;
        if (problem == kCancelled) {
            error = problem;
            return Unpacked::Failed;
        }
        if (hdArtProblem)
            *hdArtProblem = problem;
        return Unpacked::AlreadyThere;
    }
    // Never empty a folder the launcher did not make, a checkout above all.
    if (!owned && std::filesystem::exists(repo, ec) && !std::filesystem::is_empty(repo, ec)) {
        error = pathUtf8(repo) + " already exists and was not made by the launcher. Choose another folder for the "
                                 "game files on the Game folder page.";
        return Unpacked::Failed;
    }
    // A generator run from these copies also reads this tree's script and models: nothing is removed under it.
    if (const long pid = processRunningFrom(hdArtToolsFolder(repo)); pid != 0) {
        error = generatorRunning(pid);
        return Unpacked::Failed;
    }
    // Before anything is removed or copied: the copy otherwise stopped halfway,
    // on whichever file came first, with "The system cannot find the path
    // specified".
    if (kPathLimit != 0u && !payloadFits(payload, std::filesystem::absolute(repo, ec), kPathLimit, error))
        return Unpacked::Failed;
    // A new version replaces the source tree; build/ stays, so the next build
    // only redoes what changed.
    for (const auto &entry : std::filesystem::directory_iterator(repo, ec)) {
        std::error_code removeError;
        if (entry.path().filename() != "build")
            std::filesystem::remove_all(entry.path(), removeError);
    }
    std::filesystem::remove_all(build / "fetch", ec);
    std::filesystem::remove_all(build / "deps", ec);
    std::filesystem::remove_all(hdArtToolsFolder(repo), ec);
    std::filesystem::remove(build / kVersionMarker, ec);
    std::filesystem::create_directories(build, ec);
    if (ec) {
        error = "Cannot create " + pathUtf8(build) + ": " + ec.message();
        return Unpacked::Failed;
    }
    std::ofstream(repo / kOwnerMarker, std::ios::binary)
        << "Made by the DQ8Recomp launcher, which replaces this folder's contents when it updates.\n";
    uint64_t total = treeBytes(payload.source) + treeBytes(payload.fetch) + treeBytes(payload.deps);
    if (appImage)
        total += hdArtToolsBytes(payload);
    uint64_t done = 0u;
    const auto copied = std::filesystem::file_time_type::clock::now();
    if (!copyTree(payload.source, repo, copied, done, total, progress, error) ||
        !copyTree(payload.fetch, build / "fetch", copied, done, total, progress, error) ||
        !copyTree(payload.deps, build / "deps", copied, done, total, progress, error))
        return Unpacked::Failed;
    std::ofstream(build / kVersionMarker, std::ios::binary | std::ios::trunc) << payload.version << "\n";
    if (appImage && !copyHdArtTools(payload, repo, progress, done, total, error)) {
        if (error == kCancelled)
            return Unpacked::Failed;
        if (hdArtProblem)
            *hdArtProblem = error;
        error.clear();
    }
    return Unpacked::Copied;
}

bool installHdArtTools(const Payload &payload, const std::filesystem::path &repo,
                       const std::function<bool(uint64_t, uint64_t)> &progress, std::string &error) {
    uint64_t done = 0u;
    return copyHdArtTools(payload, repo, progress, done, hdArtToolsBytes(payload), error);
}

long processRunningFrom(const std::filesystem::path &folder) {
#if defined(__linux__)
    std::error_code ec;
    const std::string prefix = std::filesystem::absolute(folder, ec).lexically_normal().string() + "/";
    for (std::filesystem::directory_iterator it("/proc", ec); !ec && it != std::filesystem::directory_iterator();
         it.increment(ec)) {
        const std::string pid = it->path().filename().string();
        if (pid.find_first_not_of("0123456789") != std::string::npos)
            continue;
        std::ifstream file(it->path() / "cmdline", std::ios::binary);
        for (std::string argument; std::getline(file, argument, '\0');)
            if (argument.starts_with(prefix))
                return std::strtol(pid.c_str(), nullptr, 10);
    }
#else
    (void)folder;
#endif
    return 0;
}

bool runsFromAppImage() {
    const char *appImage = SDL_getenv("APPIMAGE");
    return appImage && *appImage;
}

std::filesystem::path hdArtToolsFolder(const std::filesystem::path &repo) { return repo / "build" / "hdart-tools"; }

HdArtCopies hdArtCopies(const Payload &payload, const std::filesystem::path &repo) {
    const std::filesystem::path folder = hdArtToolsFolder(repo);
    HdArtCopies copies;
    copies.python = folder / "python" / payload.python.lexically_relative(pythonHome(payload.python));
    if (!payload.upscaler.empty()) {
        copies.upscaler = folder / "upscaler" / payload.upscaler.filename();
        copies.models = folder / "upscaler" / "models";
    }
    copies.ready = readFile(folder / kToolsMarker) == payload.version + "\n";
    return copies;
}

bool hdArtToolsReady(const Payload *payload, const std::filesystem::path &repo) {
    return !payload || !runsFromAppImage() || hdArtCopies(*payload, repo).ready;
}

FutureFiles settleFutureFiles(const std::vector<std::filesystem::path> &dirs) {
    FutureFiles moved;
    const auto now = std::filesystem::file_time_type::clock::now();
    // FAT rounds a file written just now up to 2 s ahead.
    const auto limit = now + std::chrono::minutes(1);
    for (const std::filesystem::path &dir : dirs) {
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 dir, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            // A checkout's .git is a folder; a submodule's or a linked worktree's, a file.
            if (it->path().filename() == ".git") {
                it.disable_recursion_pending();
                continue;
            }
            std::error_code entryError;
            if (it->is_symlink(entryError) || it->is_directory(entryError))
                continue;
            const auto time = it->last_write_time(entryError);
            if (entryError || time <= limit)
                continue;
            std::filesystem::last_write_time(it->path(), now, entryError);
            if (entryError) {
                if (moved.failed++ == 0u)
                    moved.firstFailed = it->path();
                continue;
            }
            ++moved.count;
            moved.ahead = std::max(moved.ahead, std::chrono::duration_cast<std::chrono::seconds>(time - now));
        }
    }
    return moved;
}

} // namespace dq8::launcher
