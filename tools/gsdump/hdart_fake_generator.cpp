// A stand-in for the HD art generator (tools/hdtex/gerar_pacote.py) for the HD art client's tests.
// It keeps the same protocol: the lock on _trabalho\trava.lock (_trabalho/trava.lock on Linux), status.txt
// written through a temporary file and a rename, the process id in pid=, the cancel request in
// _trabalho\cancelar, and the exit codes 0 to 4.
// Nothing here draws or touches the game. Its run is set by mode.txt in the data folder: words
// separated by spaces, or key=value.
//   units=N   images to make (default 2)
//   gate      each image waits for the file passo-<n> in the data folder
//   fail=K    image K is counted as failed
//   end=X     the final state: done (default), error, cancelled, or none for no final status
//   recipe=N  the recipe number written in status.txt (default 2, the generator's current one)
//   norecipe  status.txt names no recipe
//   exit=C    the exit code (default: the one the final state implies)
//   early     exit at once, before the lock and before any status
//   mute      no lock and no status: wait for the file parar, then exit
//   quiet     no beat while it waits
//   hang      stop beating after the first image, and exit once the file parar appears
//   child     Linux: start a process of its own that holds filho.lock in the data folder while it lives
// Windows and Linux. Elsewhere the stand-in does nothing.
#if defined(_WIN32) || defined(__linux__)
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// The calls that differ between the two systems.
#if defined(_WIN32)
using LockHandle = HANDLE;
const LockHandle kNoLock = INVALID_HANDLE_VALUE;

uint64_t selfPid() { return GetCurrentProcessId(); }
void sleepFor(int ms) { Sleep(static_cast<DWORD>(ms)); }

bool replaceFile(const fs::path &from, const fs::path &to) {
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

// The lock the real generator takes: byte 0 of trava.lock, held until the process ends.
bool takeLock(const fs::path &file, LockHandle &handle) {
    handle = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    OVERLAPPED overlapped{};
    if (LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped))
        return true;
    CloseHandle(handle);
    handle = INVALID_HANDLE_VALUE;
    return false;
}

void closeLock(LockHandle handle) { CloseHandle(handle); }
#else
using LockHandle = int;
constexpr LockHandle kNoLock = -1;

uint64_t selfPid() { return static_cast<uint64_t>(getpid()); }
void sleepFor(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// rename replaces the target in one step, as MoveFileExW does on Windows.
bool replaceFile(const fs::path &from, const fs::path &to) {
    std::error_code ec;
    fs::rename(from, to, ec);
    return !ec;
}

// The lock the real generator takes: flock on trava.lock, held until the process ends.
bool takeLock(const fs::path &file, LockHandle &handle) {
    handle = open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (handle < 0)
        return false;
    if (flock(handle, LOCK_EX | LOCK_NB) == 0)
        return true;
    close(handle);
    handle = kNoLock;
    return false;
}

void closeLock(LockHandle handle) { close(handle); }
#endif

struct Mode {
    int units = 2;
    int failUnit = 0;
    bool gate = false;
    bool early = false;
    bool mute = false;
    bool quiet = false;
    bool hang = false;
    bool child = false;
    int recipe = 2;
    bool noRecipe = false;
    std::string end = "done";
    int exitCode = -1;
};

Mode readMode(const fs::path &file) {
    Mode mode;
    std::ifstream in(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::istringstream words(text);
    std::string word;
    while (words >> word) {
        const size_t equals = word.find('=');
        const std::string key = word.substr(0, equals);
        const std::string value = equals == std::string::npos ? std::string() : word.substr(equals + 1);
        if (key == "units")
            mode.units = std::stoi(value);
        else if (key == "fail")
            mode.failUnit = std::stoi(value);
        else if (key == "gate")
            mode.gate = true;
        else if (key == "early")
            mode.early = true;
        else if (key == "mute")
            mode.mute = true;
        else if (key == "quiet")
            mode.quiet = true;
        else if (key == "hang")
            mode.hang = true;
        else if (key == "child")
            mode.child = true;
        else if (key == "recipe")
            mode.recipe = std::stoi(value);
        else if (key == "norecipe")
            mode.noRecipe = true;
        else if (key == "end")
            mode.end = value;
        else if (key == "exit")
            mode.exitCode = std::stoi(value);
    }
    return mode;
}

void removeQuietly(const fs::path &file) {
    std::error_code ec;
    fs::remove(file, ec);
}

#if !defined(_WIN32)
// A process of the stand-in's own, as the generator starts the upscaler: it stays in the stand-in's process
// group and holds filho.lock until it ends. It ends once the file parar appears, or after two minutes.
// The stand-in has one thread, so the child may use the library after fork.
bool startChild(const fs::path &data, LockHandle runLock) {
    LockHandle childLock = kNoLock;
    if (!takeLock(data / "filho.lock", childLock))
        return false;
    const pid_t child = fork();
    if (child == 0) {
        closeLock(runLock);
        // Like the upscaler, it holds neither the log nor the log's lock.
        const int null = open("/dev/null", O_RDWR);
        for (int fd = 0; fd <= 2; ++fd)
            dup2(null, fd);
        std::error_code ec;
        for (int tick = 0; tick < 6000 && !fs::exists(data / "parar", ec); ++tick)
            sleepFor(20);
        _exit(0);
    }
    closeLock(childLock); // the child alone holds it now
    return child > 0;
}
#endif

// One run: its counts, its state, and the status.txt that shows them.
class Run {
public:
    Run(fs::path work, fs::path data, Mode mode, uint64_t id)
        : work_(std::move(work)), data_(std::move(data)), mode_(mode), id_(id) {}

    void setState(const std::string &state) { state_ = state; }
    void setError(const std::string &error) { error_ = error; }
    void countUnit(bool failed) {
        ++done_;
        if (failed)
            ++failed_;
    }
    int units() const { return mode_.units; }
    int failUnit() const { return mode_.failUnit; }
    bool gate() const { return mode_.gate; }
    bool hang() const { return mode_.hang; }
    const std::string &end() const { return mode_.end; }
    int exitCode(int fallback) const { return mode_.exitCode >= 0 ? mode_.exitCode : fallback; }
    const fs::path &work() const { return work_; }
    const fs::path &data() const { return data_; }

    // Writes status.txt: a temporary file, then a rename over it. The reader may hold the old one for
    // a moment, so the rename is tried again for a while.
    void publish() {
        ++sequence_;
        const fs::path temp =
            work_ / ("status.txt." + std::to_string(selfPid()) + "." + std::to_string(sequence_) + ".tmp");
        const std::string text = render();
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out.write(text.data(), static_cast<std::streamsize>(text.size()));
        }
        for (int attempt = 0; attempt < 300; ++attempt) {
            if (replaceFile(temp, work_ / "status.txt"))
                return;
            sleepFor(10);
        }
        removeQuietly(temp);
    }

    bool cancelRequested() const {
        std::error_code ec;
        return fs::exists(work_ / "cancelar", ec);
    }

    // Waits for ms, beating every 250 ms unless quiet. False when a cancel request came.
    bool wait(int ms) {
        const auto until = Clock::now() + std::chrono::milliseconds(ms);
        auto nextBeat = Clock::now() + std::chrono::milliseconds(250);
        while (Clock::now() < until) {
            if (cancelRequested())
                return false;
            if (Clock::now() >= nextBeat) {
                nextBeat += std::chrono::milliseconds(250);
                if (!mode_.quiet) {
                    ++beat_;
                    publish();
                }
            }
            sleepFor(10);
        }
        return !cancelRequested();
    }

private:
    std::string render() const {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_).count();
        std::ostringstream out;
        // pid is this process's own id: the client's Force stop ends this stand-in and nothing else.
        out << "version=1\n";
        if (!mode_.noRecipe)
            out << "recipe=" << mode_.recipe << "\n";
        out << "id=" << id_ << "\n"
            << "pid=" << selfPid() << "\n"
            << "state=" << state_ << "\n"
            << "stage=frames\n"
            << "stage_index=1\n"
            << "stage_count=1\n"
            << "done=" << done_ << "\n"
            << "total=" << mode_.units << "\n"
            << "units_done=" << done_ << "\n"
            << "units_total=" << mode_.units << "\n"
            << "elapsed_ms=" << elapsed << "\n"
            << "beat=" << beat_ << "\n"
            << "failed=" << failed_ << "\n";
        if (!error_.empty())
            out << "error=" << error_ << "\n";
        return out.str();
    }

    fs::path work_;
    fs::path data_;
    Mode mode_;
    uint64_t id_ = 0;
    std::string state_ = "starting";
    std::string error_;
    int done_ = 0;
    int failed_ = 0;
    int beat_ = 0;
    unsigned sequence_ = 0;
    Clock::time_point started_ = Clock::now();
};

// Ends the run with the lock released: its handle is closed, and the process exits with code.
int finish(LockHandle lock, int code) {
    closeLock(lock);
    return code;
}

// The run from the command line. The arguments are kept as paths, so a folder with accents keeps its name.
int runStandIn(const std::vector<fs::path> &args) {
    fs::path data;
    fs::path package;
    uint64_t id = 0;
    for (size_t i = 1; i + 1 < args.size(); ++i) {
        if (args[i] == fs::path("--dados"))
            data = args[i + 1];
        else if (args[i] == fs::path("--saida"))
            package = args[i + 1];
        else if (args[i] == fs::path("--id"))
            id = std::strtoull(args[i + 1].string().c_str(), nullptr, 10);
    }
    if (data.empty() || package.empty())
        return 2;

    const Mode mode = readMode(data / "mode.txt");
    if (mode.early)
        return mode.exitCode >= 0 ? mode.exitCode : 0;

    std::error_code ec;
    if (mode.mute) {
        while (!fs::exists(data / "parar", ec))
            sleepFor(20);
        return mode.exitCode >= 0 ? mode.exitCode : 0;
    }

    const fs::path work = package / "_trabalho";
    fs::create_directories(work, ec);
    LockHandle lock = kNoLock;
    if (!takeLock(work / "trava.lock", lock))
        return 3; // another run owns this package; its status is not touched
#if !defined(_WIN32)
    if (mode.child && !startChild(data, lock))
        return finish(lock, 2);
#endif

    Run run(work, data, mode, id);
    // Unlike the real generator, which honors a cancel request that is already there, this stand-in removes
    // it at its start, so the tests cover the client sending the request again.
    removeQuietly(work / "cancelar");
    fs::create_directories(work / "cache", ec);
    run.setState("starting");
    run.publish();
    run.setState("running");
    run.publish();

    bool cancelled = false;
    for (int unit = 1; unit <= run.units() && !cancelled; ++unit) {
        if (run.gate()) {
            while (!fs::exists(data / ("passo-" + std::to_string(unit)), ec)) {
                if (!run.wait(20)) {
                    cancelled = true;
                    break;
                }
            }
        } else if (!run.wait(60)) {
            cancelled = true;
        }
        if (cancelled)
            break;
        run.countUnit(unit == run.failUnit());
        run.publish();
        if (run.hang() && unit == 1) {
            // Silent from here on: no beat, until the test lets the run end without a final status.
            while (!fs::exists(data / "parar", ec))
                sleepFor(20);
            return finish(lock, run.exitCode(0));
        }
    }

    if (cancelled) {
        run.setState("cancelling");
        run.publish();
        run.setState("cancelled");
        run.publish();
        removeQuietly(work / "cancelar");
        return finish(lock, run.exitCode(4));
    }

    if (run.end() == "none")
        return finish(lock, run.exitCode(0)); // no final status: the run just ends
    if (run.end() == "error") {
        run.setError("fake failure");
        run.setState("error");
        run.publish();
        return finish(lock, run.exitCode(1));
    }
    if (run.end() == "cancelled") {
        run.setState("cancelled");
        run.publish();
        removeQuietly(work / "cancelar");
        return finish(lock, run.exitCode(4));
    }
    run.setState("done");
    run.publish();
    return finish(lock, run.exitCode(0));
}
} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t **argv) {
    std::vector<fs::path> args;
    for (int i = 0; i < argc; ++i)
        args.emplace_back(argv[i]);
    return runStandIn(args);
}
#else
int main(int argc, char **argv) {
    std::vector<fs::path> args;
    for (int i = 0; i < argc; ++i)
        args.emplace_back(argv[i]);
    return runStandIn(args);
}
#endif
#else
int main() { return 0; }
#endif
