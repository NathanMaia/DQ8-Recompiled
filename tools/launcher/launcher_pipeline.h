// From a disc image to a playable game: the steps of the wiki's Building page,
// run one after another on a worker thread, with progress the window draws.
#pragma once

#include "launcher_payload.h"
#include "launcher_process.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dq8::launcher {

enum class Stage : uint8_t {
    CheckDisc, ExtractDisc, UnpackSource, BuildRecompiler, TranslateGame, ConfigureGame, CompileGame, Count
};
constexpr size_t kStageCount = static_cast<size_t>(Stage::Count);
const char *stageTitle(Stage stage);

struct StageState {
    enum class Status : uint8_t { Waiting, Running, Done, Failed, Skipped } status = Status::Waiting;
    double progress = -1.0; // 0 to 1, or negative while unknown
    std::string detail;     // "4,812 of 12,530 files"
    double seconds = 0.0;   // spent, once finished
    double remaining = -1.0; // estimated seconds left, when known
    uint64_t startedMs = 0; // SDL_GetTicks() when it began, for the time so far
    std::string note;       // what to expect from a long, silent part, while it runs
};
// "running", "already done"...: for logs and reports.
const char *statusName(StageState::Status status);

// How much of the whole build each step is. Named apart from launcher_app.cpp's
// own copy, which would make kStageWeight ambiguous there.
inline constexpr double kBuildStageWeight[kStageCount] = {0.04, 0.04, 0.02, 0.05, 0.08, 0.02, 0.75};
// The whole build's progress, 0 to 1: a finished or skipped step counts whole,
// a running one by its progress, and one of unknown progress not at all.
double overallProgress(const std::array<StageState, kStageCount> &stages);

// What compiling one step costs, in units of a small file (about 0.2 s). Only
// translated functions vary much: none passes a few seconds now, but time grows
// with about the cube of their size, and a 10.8 MB one once took an hour.
double compileCost(const std::string &file, uint64_t bytes);
constexpr double kLargeCompileCost = 100.0;

// "SLUS_212.07/FUN_x.cpp" from a ninja description or an object path under
// build/generated; empty for anything else.
std::string generatedKey(std::string path);

// Every translated file's cost, and which are already compiled. ninja cannot
// list the steps ahead (its dry run stops at the glob check CMake adds), so
// this reads the files: an object newer than its source is compiled.
struct CompilePlan {
    struct File {
        double cost = 1.0;
        bool compiled = false;
    };
    std::unordered_map<std::string, File> files; // by generatedKey
    double total = 0.0;    // every translated file's cost
    double compiled = 0.0; // the cost of those compiled, before or during this build
    size_t pending = 0;    // translated files left to compile
    size_t largeLeft = 0;  // the large ones among them

    void scan(const std::filesystem::path &generated, const std::filesystem::path &buildDir);
    // A finished ninja step: marks the translated file it names compiled, or
    // returns false for any other step.
    bool finish(const std::string &description);
    // A header change recompiles everything, whatever the objects' times.
    void forgetCompiled();
};

struct PipelineOptions {
    std::filesystem::path repo;      // the DQ8Recomp source tree that builds
    std::filesystem::path disc;      // the user's disc image
    std::filesystem::path workspace; // where the disc's files are extracted
    int jobs = 1;                    // parallel compile jobs
    // A release's tools and sources, unpacked into repo first; none from a checkout.
    std::optional<Payload> payload;
    // The game's settings.ini. Once the build has succeeded, the HD art locator beside it is written again, so
    // that it names what this build left (an AppImage's copies). Empty: none is written.
    std::filesystem::path hdArtSettings;
};

// What the disc check found, for the window to show before anything is built.
struct DiscInfo {
    bool readable = false;
    std::string error;      // why it cannot be used
    std::string volume;     // ISO volume name
    std::string executable; // "SLUS_212.07"
    uint64_t size = 0;
    bool supported = false; // the revision this project translates
    bool installProblem = false; // the source tree's hash list is missing or broken: not the disc's fault
};
DiscInfo inspectDisc(const std::filesystem::path &repo, const std::filesystem::path &disc);

class Pipeline {
public:
    ~Pipeline();
    void start(const PipelineOptions &options, const ChildEnvironment &environment);
    void cancel();
    bool running() const { return m_running.load(); }
    bool succeeded() const { return m_succeeded.load(); }

    // Snapshots for the window, taken under the lock.
    std::array<StageState, kStageCount> stages() const;
    std::vector<std::string> log(size_t lines) const;
    // Changes with every line, so the window rebuilds its copy only then.
    uint64_t logVersion() const { return m_logVersion.load(); }
    std::string error() const;

private:
    void run(PipelineOptions options, ChildEnvironment environment);
    bool runStage(Stage stage, const std::function<bool()> &body);
    // Runs args for `stage`; with a plan, progress counts each step's cost.
    // `watch` sees every line of output.
    bool command(Stage stage, const std::vector<std::string> &args, CompilePlan *plan = nullptr,
                 const std::function<void(const std::string &)> &watch = {});
    void set(Stage stage, double progress, const std::string &detail);
    // Marks a stage that had nothing to do, with why.
    void skip(Stage stage, const std::string &detail);
    void line(const std::string &text);

    mutable std::mutex m_mutex;
    std::array<StageState, kStageCount> m_stages{};
    std::deque<std::string> m_log;
    std::string m_error;
    std::thread m_thread;
    std::atomic<bool> m_running{false}, m_succeeded{false}, m_cancel{false};
    std::atomic<uint64_t> m_logVersion{0};
    ChildEnvironment m_environment;
    // The CMake and Ninja this build runs: full paths on Windows, found before the
    // steps start; the names themselves elsewhere.
    std::string m_cmake = "cmake", m_ninja = "ninja";
    std::filesystem::path m_logFile;
};

// "[1234/12503] Building CXX object ..." gives 1234 and 12503.
bool parseNinjaProgress(const std::string &line, uint64_t &done, uint64_t &total);

// Where the steps put their results inside the source tree. A release's
// recompiler comes built, in its payload, instead.
std::filesystem::path recompilerPath(const std::filesystem::path &repo);
std::filesystem::path gamePath(const std::filesystem::path &repo);
std::filesystem::path extractedDisc(const std::filesystem::path &workspace);

// The longest path a ninja build in `build` reads or writes, from its build.ninja
// text, with the build folder itself: each output and input, implicit ones too, but
// not phony aliases or order-only inputs, which name no file. `build` must be
// absolute. over is 0 when every one of them fits `limit`.
PathOverflow buildPathOverflow(const std::string &ninjaText, const std::filesystem::path &build, size_t limit);
// The longest of `files`, which must be absolute; over is 0 when all of them fit `limit`.
PathOverflow filesOverflow(const std::vector<std::filesystem::path> &files, size_t limit);

// What a finished build was made from: the game files' folder, the release
// (empty from a checkout) and the disc it checked.
struct BuiltFrom {
    std::filesystem::path workspace;
    std::string version;
    std::filesystem::path disc;
};
// The launcher's marker of its last finished build.
std::filesystem::path builtMarkerPath(const std::filesystem::path &repo);
void markBuilt(const std::filesystem::path &repo, const BuiltFrom &from);
// True when the launcher's last build was made from exactly this and what Play
// needs is still there. A stub or a hand-made build does not count, nor does
// one from another release or disc: Play would start the old game.
bool launcherBuilt(const std::filesystem::path &repo, const BuiltFrom &from);
// Forgets the last build, so Play waits for the next one.
void clearBuilt(const std::filesystem::path &repo);
// Whether the launcher's last finished build can stand for this one when only the disc's path has moved: the same
// release and workspace, a marker that differs only in its disc line, and the game and its ELF still there. Only with a
// release's payload, never on macOS, and on Windows only where the processor runs AVX2 (processorHasAvx2): a build made
// with AVX2 must not run on a processor without it. cleanBuild removes the cache that names the setting the build used,
// so a processor that has AVX2 is the check that can be made.
bool reusableBuild(const std::filesystem::path &repo, const BuiltFrom &from, bool hasPayload, bool processorHasAvx2);
// Whether this processor runs AVX2 and the operating system lets it run.
bool hostHasAvx2();
// Clears what a finished build need not keep (cleanBuild), as the launcher does when a release's build ends. Nothing is
// cleared while HD art or HD movies are being made in workspace, since a generator holds its folder's lock. Returns the
// lines for the log: what was freed, or why it was not. Never throws.
std::vector<std::string> clearBuildFiles(const std::filesystem::path &repo, const std::filesystem::path &workspace,
                                         const std::function<bool()> &cancelled = {});

// What Play runs: the game, the disc's boot file, the disc image and the
// renderer, then `extra`.
std::vector<std::string> gameCommand(const std::filesystem::path &game, const std::filesystem::path &workspace,
                                     const std::string &disc, const std::vector<std::string> &extra = {});

// Whether CMake configured the build directory with `compiler` ("cl"): its
// cache names a file of that name, still there, as the C and C++ compiler.
bool configuredWith(const std::filesystem::path &build, const std::string &compiler);

// Whether the cache in `build` was made in another folder: the build was moved,
// and CMake refuses that cache until it configures fresh.
bool cmakeCacheMoved(const std::filesystem::path &build);

// Whether the cache in `build` names `cmake` and `ninja` as the tools it was
// configured with. A build made with others, such as a Cygwin CMake, must start
// over. Without a cache there is nothing to name.
bool cacheUsesTools(const std::filesystem::path &build, const std::string &cmake, const std::string &ninja);

// What every CMake configure of the build gets after `args`: on Windows, the
// Visual Studio compiler, the CMake and Ninja named by full path, and a fresh
// configure when the cache names other tools; then the payload's libraries.
std::vector<std::string> configureArguments(const std::filesystem::path &build, std::vector<std::string> args,
                                            const std::vector<std::string> &payloadArgs, const std::string &cmake,
                                            const std::string &ninja);

// What a checkout's game build gets so that it finds the SDL3 that payload.py
// puts in build/deps, as a release's game does: CMAKE_PREFIX_PATH naming that
// folder when it exists, nothing otherwise (CMake then looks in the system).
std::vector<std::string> checkoutLibraryArguments(const std::filesystem::path &repo);

// The game's CMake configure command: cmake with the game's folders and the
// arguments the game builds with, then PS2X_ENABLE_AVX2 ON when the processor
// runs AVX2 and OFF when it does not. It takes effect on MSVC only, and the
// other compilers ignore it.
std::vector<std::string> gameConfigureCommand(const std::string &cmake, const std::filesystem::path &repo,
                                              const std::filesystem::path &build, bool processorHasAvx2);

#if defined(_WIN32)
// What runs args after Visual Studio's vcvars64.bat, from a batch file it
// writes in `workspace`; args themselves when there is no Visual Studio. The
// batch file reads the arguments from variables it adds to `environment`.
std::vector<std::string> withCompilerEnvironment(const std::vector<std::string> &args,
                                                 const std::filesystem::path &workspace,
                                                 ChildEnvironment &environment);
#endif

} // namespace dq8::launcher
