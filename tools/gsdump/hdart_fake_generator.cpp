// A stand-in for the HD art generator (tools/hdtex/gerar_pacote.py) for the HD art client's tests.
// It keeps the same protocol: the lock on _trabalho\trava.lock, status.txt written through a
// temporary file and a rename, the process id in pid=, the cancel request in _trabalho\cancelar, and
// the exit codes 0 to 4.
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
// Windows only.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <utility>

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Mode {
    int units = 2;
    int failUnit = 0;
    bool gate = false;
    bool early = false;
    bool mute = false;
    bool quiet = false;
    bool hang = false;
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
        const fs::path temp = work_ / (L"status.txt." + std::to_wstring(GetCurrentProcessId()) + L"." +
                                       std::to_wstring(sequence_) + L".tmp");
        const std::string text = render();
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out.write(text.data(), static_cast<std::streamsize>(text.size()));
        }
        for (int attempt = 0; attempt < 300; ++attempt) {
            if (MoveFileExW(temp.c_str(), (work_ / L"status.txt").c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                return;
            }
            Sleep(10);
        }
        DeleteFileW(temp.c_str());
    }

    bool cancelRequested() const {
        std::error_code ec;
        return fs::exists(work_ / L"cancelar", ec);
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
            Sleep(10);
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
            << "pid=" << GetCurrentProcessId() << "\n"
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

// The lock the real generator takes: byte 0 of trava.lock, held until the process ends.
bool takeLock(const fs::path &file, HANDLE &handle) {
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

void removeQuietly(const fs::path &file) {
    std::error_code ec;
    fs::remove(file, ec);
}

// Ends the run with the lock released: its handle is closed, and the process exits with code.
int finish(HANDLE lock, int code) {
    CloseHandle(lock);
    return code;
}
} // namespace

int wmain(int argc, wchar_t **argv) {
    fs::path data;
    fs::path package;
    uint64_t id = 0;
    for (int i = 1; i + 1 < argc; ++i) {
        const std::wstring option = argv[i];
        if (option == L"--dados")
            data = argv[i + 1];
        else if (option == L"--saida")
            package = argv[i + 1];
        else if (option == L"--id")
            id = std::wcstoull(argv[i + 1], nullptr, 10);
    }
    if (data.empty() || package.empty())
        return 2;

    const Mode mode = readMode(data / L"mode.txt");
    if (mode.early)
        return mode.exitCode >= 0 ? mode.exitCode : 0;

    std::error_code ec;
    if (mode.mute) {
        while (!fs::exists(data / L"parar", ec))
            Sleep(20);
        return mode.exitCode >= 0 ? mode.exitCode : 0;
    }

    const fs::path work = package / L"_trabalho";
    fs::create_directories(work, ec);
    HANDLE lock = INVALID_HANDLE_VALUE;
    if (!takeLock(work / L"trava.lock", lock))
        return 3; // another run owns this package; its status is not touched

    Run run(work, data, mode, id);
    // Unlike the real generator, which honors a cancel request that is already there, this stand-in removes
    // it at its start, so the tests cover the client sending the request again.
    removeQuietly(work / L"cancelar");
    fs::create_directories(work / L"cache", ec);
    run.setState("starting");
    run.publish();
    run.setState("running");
    run.publish();

    bool cancelled = false;
    for (int unit = 1; unit <= run.units() && !cancelled; ++unit) {
        if (run.gate()) {
            while (!fs::exists(data / (L"passo-" + std::to_wstring(unit)), ec)) {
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
            while (!fs::exists(data / L"parar", ec))
                Sleep(20);
            return finish(lock, run.exitCode(0));
        }
    }

    if (cancelled) {
        run.setState("cancelling");
        run.publish();
        run.setState("cancelled");
        run.publish();
        removeQuietly(work / L"cancelar");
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
        removeQuietly(work / L"cancelar");
        return finish(lock, run.exitCode(4));
    }
    run.setState("done");
    run.publish();
    return finish(lock, run.exitCode(0));
}
#else
int main() { return 0; }
#endif
