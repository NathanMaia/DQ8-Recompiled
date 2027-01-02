// The client of the external HD art generator: a Python program that runs as its own process
// and reports through status.txt in its work folder. The overlay (F1) and the launcher both use
// it. A thread reads the status once a second, so drawing a frame never touches the disk.
// Nothing here draws.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace dq8::hdart {

// hdart-tools.txt names the generator's parts, one key=value per line: python, script, upscaler,
// models (a folder) and version. Relative paths in it are taken from the folder the file is in.
struct Tools {
    bool found = false; // the file was read
    std::string file;   // its path, UTF-8; set when found
    std::string python;
    std::string script;
    std::string upscaler;
    std::string models;
    std::string version;
    // The HD movie tools, from the optional keys movies_script, ffmpeg and movie_cleaner. Only a client
    // of JobKind::Movies needs them.
    std::string moviesScript;
    std::string ffmpeg;
    std::string cleaner;
};

// What a client makes: HD art, the images of the pack, or HD movies, the videos of mods/movies.
enum class JobKind : uint8_t { Art, Movies };

// The key=value lines of a text: the first '=' splits a line, and lines starting with '#' or ';' are
// comments. Keys and values are trimmed. A UTF-8 byte order mark at the start is skipped.
std::vector<std::pair<std::string, std::string>> keyValues(const std::string &text);
// Reads a whole unsigned number. Leaves out as it was when the text is not one.
bool parseNumber(const std::string &text, uint64_t &out);

// Every path in this API is UTF-8. These convert to and from the file system's own form.
std::filesystem::path pathFromUtf8(const std::string &text);
std::string pathToUtf8(const std::filesystem::path &path);

// Finds hdart-tools.txt. envPath (DQ8_HDART_TOOLS, empty when unset) names the file, or the folder
// that holds it. Without envPath the file sits beside settingsPath (the game's settings.ini). When
// envPath is set but finds nothing, the settings folder is not searched instead.
Tools locateTools(const std::string &settingsPath, const std::string &envPath);

// Why the generator cannot run with these tools; empty when its parts are all there. Windows and Linux run it.
// JobKind::Movies runs on Windows only, with an AVX2 processor, and needs the movie tools as well.
std::string toolsProblem(const Tools &tools, JobKind kind = JobKind::Art);
// Why the file at path cannot be started as a program: it is missing, damaged, or a 16-bit or DOS program
// (Windows shows a dialog for those instead of running them). Empty when it is a 32-bit or 64-bit program.
// On Linux a file without execute permission is refused too. The generator's python is checked with this
// before it is launched.
std::string executableProblem(const std::string &path);

// python -I -X utf8 <script> --dados <dataDir> --saida <packageDir> --upscaler <exe> --modelos <dir> --id <id>
std::vector<std::string> generatorArguments(const Tools &tools, const std::string &dataDir,
                                            const std::string &packageDir, uint64_t id);
// What a movies run makes: each movie's rel ("E904/904_A1") and its frame count, in the order of work, and the
// pace and size the generator starts from. msPerFrame and bytesPerFrame must not be 0.
struct MovieRun {
    std::vector<std::pair<std::string, uint64_t>> movies;
    uint64_t msPerFrame = 0;
    uint64_t bytesPerFrame = 0;
};
// python -I -X utf8 <movies script> --dados <dataDir> --saida <moviesDir> --filmes <rel=frames,...>
//   --ms-quadro <n> --bytes-quadro <n> --upscaler <exe> --modelos <dir> --ffmpeg <exe> --limpador <exe> --id <id>
std::vector<std::string> movieArguments(const Tools &tools, const std::string &dataDir, const std::string &moviesDir,
                                        const MovieRun &run, uint64_t id);
// The arguments as one command line, quoted the way the C runtime reads them back.
std::string commandLine(const std::vector<std::string> &args);
// How to end a hung generator by hand, as a sentence to add after an error. It starts with a space.
std::string manualStopHint(JobKind kind = JobKind::Art);

// The state status.txt gives. None: there is no status yet.
enum class State : uint8_t { None, Starting, Running, Cancelling, Cancelled, Error, Done };
// Starting, Running and Cancelling: a job is going.
bool isWorking(State state);
// The recipe the generator writes as recipe=<n> in status.txt: RECEITA_PACOTE in tools/hdtex/receitas_comum.py.
// It is not the mark RECEITA_MARCA that the PNGs carry. tools/tests/test_hdart_recipe.py checks that the numbers match.
inline constexpr uint64_t kRecipe = 3;

// The HD movies part of status.txt. All of it stays empty or 0 for a job that makes art.
struct MovieStatus {
    std::string current;                             // movie: the movie in progress, by its rel ("E904/904_A1")
    uint64_t frame = 0;                              // movie_frame
    uint64_t frames = 0;                             // movie_frames
    uint64_t etaMs = 0;                              // movie_eta_ms: time left in the movie in progress
    uint64_t msPerFrame = 0;                         // ms_per_frame: the pace measured so far; 0 until the first block
    std::vector<std::string> selected;               // movies: every rel of the run, in order of work
    std::vector<std::string> made;                   // movies_made: the rels finished, including those already there
    std::vector<std::string> failed;                 // movies_failed: the rels that could not be made
    uint64_t diskUsed = 0;                           // disk_used, in bytes
    uint64_t diskTotal = 0;                          // disk_total, in bytes
    bool diskStop = false;                           // stop=disk: the run stopped for lack of space
    uint64_t diskFree = 0;                           // disk_free, with diskStop
    uint64_t diskNeeded = 0;                         // disk_needed, with diskStop
};

// One reading of status.txt. A key that is missing or unreadable keeps its default, unknown keys
// and lines without '=' are ignored, and hasState is false unless a known state was read.
struct Status {
    bool hasState = false;
    State state = State::None;
    std::string version;
    uint64_t id = 0;
    std::string stage;
    uint64_t stageIndex = 0;
    uint64_t stageCount = 0;
    uint64_t done = 0;
    uint64_t total = 0;
    uint64_t unitsDone = 0;
    uint64_t unitsTotal = 0;
    uint64_t elapsedMs = 0;
    bool hasEta = false;
    uint64_t etaMs = 0;
    uint64_t beat = 0;
    uint64_t pid = 0; // the generator's process id, when it reports one; 0 when it does not
    uint64_t recipe = 0; // the recipe the generator wrote; 0 when status.txt names none
    uint64_t failed = 0;
    std::string error;
    MovieStatus movies;
};
Status parseStatus(const std::string &text);

// Follows the generator's beat on this process's own clock, so a clock that is wrong cannot fake
// a live job. A beat that has not moved for 15 s is stalled.
class Heartbeat {
public:
    static constexpr uint64_t kStallMs = 15000;
    void observe(uint64_t beat, uint64_t nowMs);
    bool stalled(uint64_t nowMs) const;

private:
    bool seen_ = false;
    uint64_t beat_ = 0;
    uint64_t changedAt_ = 0;
};

// What the menu shows. percent is units_done of units_total, 0 to 100, or -1 while unknown.
// detail is "done/total", empty while total is unknown. interrupted: the job is working, but its
// beat has stalled. alive: a generator still holds the work folder's lock, or this process started
// one that has not exited. An interrupted job that is alive is hung; one that is not is gone.
struct Snapshot {
    State state = State::None;
    bool interrupted = false;
    bool alive = false;
    // Done, but made under an older recipe or with none named. The pack still works; a run of the
    // generator brings it up to date.
    bool outdated = false;
    uint64_t id = 0;
    std::string stage;
    uint64_t stageIndex = 0;
    uint64_t stageCount = 0;
    int percent = -1;
    std::string detail;
    bool hasEta = false;
    uint64_t etaMs = 0;
    uint64_t elapsedMs = 0;
    uint64_t failed = 0;
    std::string error;
    MovieStatus movies; // the movies part of the job, as status.txt gives it
};
// recipe is the recipe a finished job must have to be current: the art's kRecipe, or 0 for no check (movies).
Snapshot makeSnapshot(const Status &status, const Heartbeat &heartbeat, uint64_t nowMs, uint64_t recipe = kRecipe);

// id 0 is no job. A start that fails removes the old status, so the job shown becomes 0 and the
// error of that start must stay; only another job's id drops it.
inline bool startErrorOutdated(uint64_t errorJob, uint64_t shownId) { return shownId != 0 && shownId != errorJob; }

// The job is working for the generator: a stalled one with no process behind it is gone.
inline bool jobWorking(const Snapshot &job) { return isWorking(job.state) && !(job.interrupted && !job.alive); }

// The menu offers Update HD art: the run finished with no image missing, under an older recipe or none.
inline bool offersUpdate(const Snapshot &job) { return job.state == State::Done && job.failed == 0 && job.outdated; }

// Decides when the game reads the HD art pack again while the generator makes images. The whole pack is read
// once when a working job ends, and it is refreshed at most every kRefreshInterval seconds while the job's done
// count rises. Called once a frame, with the job's reading; nothing here touches the disk or the GPU.
struct PackRefresh {
    static constexpr double kRefreshInterval = 2.0; // seconds
    struct Ask {
        bool reload = false;  // read the whole pack again (SdlGpuBackend::requestHdTexturePackReload)
        bool refresh = false; // look at the pack again (SdlGpuBackend::requestHdTexturePackRefresh)
    };
    bool wasWorking = false; // the last call saw a job working, so frames keep coming
    bool owed = false;       // a refresh is wanted; it is taken once kRefreshInterval has passed since the last one
    uint64_t done = 0;       // the job's done count at the last call that saw it working
    double refreshedAt = -1.0e9;

    // doneNow is the job's done count when its detail gives one; a job that is not working ignores it.
    // now is in seconds, on a clock that only moves forward.
    Ask step(const Snapshot &job, std::optional<uint64_t> doneNow, double now) {
        Ask ask;
        const bool working = jobWorking(job);
        if (!working) {
            // The job ended: its images replaced PNGs the pack already holds, so the whole pack is read again, once.
            // The refresh that follows is taken in the same call when its interval has passed.
            if (wasWorking) {
                ask.reload = true;
                owed = true;
            }
            done = 0;
        } else if (doneNow) {
            if (*doneNow > done)
                owed = true;
            done = *doneNow;
        }
        wasWorking = working;
        if (owed && now - refreshedAt >= kRefreshInterval) {
            ask.refresh = true;
            refreshedAt = now;
            owed = false;
        }
        return ask;
    }
};

// The images of a pack folder that the game can read: <group>/<16 lowercase hex digits>.png. Folders whose
// name starts with '_' (work, capture) are not groups. Reads the disk: not for every frame.
uint64_t countPackImages(const std::string &packageDir);
// True while a generator holds the work folder's lock in packageDir: some job is making images or movies there.
// Reads the disk: not for every frame.
bool packageBusy(const std::string &packageDir);

class HdArtJob {
public:
    // settingsPath is the game's settings.ini. Its folder is searched for hdart-tools.txt, unless
    // DQ8_HDART_TOOLS names another. kind picks the generator this client runs: the art or the movies.
    explicit HdArtJob(const std::string &settingsPath, JobKind kind = JobKind::Art);
    // Stops watching. A generator this process started keeps running.
    ~HdArtJob();
    HdArtJob(const HdArtJob &) = delete;
    HdArtJob &operator=(const HdArtJob &) = delete;

    const Tools &tools() const { return tools_; }
    // Empty when the generator can run.
    const std::string &problem() const { return problem_; }
    bool available() const { return problem_.empty(); }

    // Starts the generator on dataDir, writing the package to packageDir. Its work folder is
    // packageDir/_trabalho. When a generator already holds that folder's lock, or is only just
    // starting on it, that job is watched and nothing starts; the result is still true. False, with
    // error, when nothing can start. Relative folders are taken from the current folder.
    bool start(const std::string &dataDir, const std::string &packageDir, std::string &error);
    // Starts the movies generator of a JobKind::Movies client: it makes the movies of run into moviesDir, whose
    // work folder is moviesDir/_trabalho. The same rules as start. False, with error, for an empty run or a run
    // whose msPerFrame or bytesPerFrame is 0.
    bool startMovies(const std::string &dataDir, const std::string &moviesDir, const MovieRun &run, std::string &error);
    // Watches the job in packageDir without starting one, for a client that did not start it. The
    // folder is read once; watching the same folder again does nothing and touches no disk.
    void watchPackage(const std::string &packageDir);
    // Asks the job being watched to stop. False when no job is working.
    bool cancel();
    // Ends the generator's process of a job that has stopped reporting, while its lock is held. The status is
    // read again and must still be the one that stalled: same job, pid and beat, in a working state. Only a
    // process confirmed to be the generator's is ended: this client's own process, the configured python, or
    // (Windows) a python.exe or pythonw.exe whose id the status names, or (Linux) a process whose command line
    // runs the configured script with the job's id. Except for this client's own process while its status names
    // no pid, which is ended without the lock check, the process must have started no later than that status was
    // last written (Windows; on Linux the job id in the command line does this). On Linux the generator's whole
    // process group ends, so the upscaler it started ends too. The images already made are kept.
    // False, with error, when nothing is ended; then the process is left as it is.
    bool forceStop(std::string &error);
    // The latest reading, copied under a lock. No disk access.
    Snapshot snapshot() const;

private:
    void watch();
    // Follows the job in folder, whose first reading is `first`, from now on. It is not this
    // process's job: its process, exit error and cancel request are dropped.
    void follow(const std::string &folder, const Status &first, uint64_t now);
    // Starts the generator whose command line is args, for job id, in the work folder of package. The common part
    // of start and startMovies: it takes the lock check, the log and the status reset.
    bool launch(const std::filesystem::path &package, const std::vector<std::string> &args, uint64_t id,
                std::string &error);
    // The recipe this client's finished jobs must have: kRecipe for art, 0 (no check) for movies.
    uint64_t recipe() const { return kind_ == JobKind::Art ? kRecipe : 0; }

    Tools tools_;
    JobKind kind_ = JobKind::Art;
    std::string problem_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::string work_;        // the watched work folder, UTF-8; empty when none
    uint64_t generation_ = 0; // counts the changes of folder, so a reading made before one is dropped
    uint64_t ownId_ = 0;      // the id of the job this process started; 0 when it watches another's
    bool cancelWanted_ = false; // cancel() was asked; the request is sent again while the job works
    bool stopForced_ = false;   // forceStop() ended the generator of the job shown: its exit is no error
    Status last_;
    Heartbeat heartbeat_;
    Snapshot snapshot_;
    std::string exitError_;   // set when the generator this process started exited with an error
    void *process_ = nullptr; // that generator's process: a handle on Windows, its pid on Linux
    std::thread reader_;
};

} // namespace dq8::hdart
