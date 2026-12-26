// The launcher's client of tools/hdtex/pacote_zip.py: it exports, examines and imports an HD art
// pack, the .zip that moves finished HD art between computers. The script runs as its own process
// and reports key=value lines; a thread reads them, so the window keeps drawing meanwhile.
#pragma once

#include "launcher_process.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dq8::launcher {

struct Payload;

// The script's three subcommands: exportar, examinar and importar.
enum class PackAction { Export, Examine, Import };
// What an import does with an image the package folder already has: AddMissing keeps it, ReplaceAll
// takes the pack's copy. The script's completar and substituir.
enum class PackImportMode { AddMissing, ReplaceAll };

struct PackRequest {
    PackAction action = PackAction::Examine;
    std::filesystem::path folder;                     // DIR: the package folder
    std::filesystem::path zip;                        // ARQ: the pack file
    PackImportMode mode = PackImportMode::AddMissing; // read by an import only
};

// What the script has reported. A run that works ends with result=ok after the counts; a run that
// does not ends with one error= line.
struct PackReport {
    uint64_t done = 0, total = 0; // progress=done/total, the last one read
    bool finished = false;        // result=ok
    bool publishing = false;      // stage=publish: the script writes the pack now and no longer heeds a cancel
    uint64_t images = 0, recipe = 0;
    std::string recipeState;      // recipe_state: "older", "current" or "newer"
    uint64_t added = 0;           // new: images in the pack that the folder lacks
    uint64_t same = 0, different = 0, skipped = 0, missing = 0;
    std::string error;            // error=, one sentence in English
    std::string stray;            // the last line outside the contract: the reason of a run that fails with no error=
};

// Reads one line of the script's output into report. Only the keys of the contract count. Any other line
// is kept as report.stray and changes nothing else, so a traceback in the output is never a count.
void readPackLine(const std::string &line, PackReport &report);

enum class PackOutcome { Done, Refused, Failed, Busy, Cancelled };
// What an exit code means: 0 done, 1 zip refused, 3 folder in use, 4 cancelled. 2 (disk or permission)
// and any other code are failures. A 0 without result=ok, or a 1 without error=, is a failure too:
// Python ends with 1 on an uncaught exception, which leaves no error line.
PackOutcome packOutcome(int code, const PackReport &report);

// The Python and the script that run the pack command.
struct PackTools {
    std::filesystem::path python;
    std::filesystem::path script; // tools/hdtex/pacote_zip.py
};
// The payload's Python and script when there is a payload; otherwise the checkout's script with the
// system's Python. False, with error, when either one is missing; nothing is named then but the cause.
bool findPackTools(const Payload *payload, const std::filesystem::path &checkout, PackTools &tools,
                   std::string &error);

// python -I -X utf8 <script> <action> --pacote DIR --zip ARQ, and --modo for an import. Every path is
// passed as UTF-8, so a folder with accents reaches the script unchanged.
std::vector<std::string> packCommand(const PackTools &tools, const PackRequest &request);

// One pack command on a thread. Closing the job, or cancel(), stops a run still going: the script is
// asked first, through the cancelar-pacote file, and the run is killed if the script has not ended five
// seconds later. From stage=publish on, neither happens: the script is not asked, and the run is not
// killed; closing the job waits for it to end.
class PackJob {
public:
    struct Snapshot {
        bool running = false;
        bool ended = false; // the run has finished; outcome, exitCode and report are its
        PackOutcome outcome = PackOutcome::Failed;
        int exitCode = -1;
        PackReport report;
        std::string error; // why the program could not start, or the run was stopped; empty otherwise
    };

    PackJob() = default;
    // Cancels a run still going, and joins its threads.
    ~PackJob();
    PackJob(const PackJob &) = delete;
    PackJob &operator=(const PackJob &) = delete;

    // Starts args, a command from packCommand or one that prints the same lines. folder is the package
    // folder, where the cancel request goes (folder/_trabalho/cancelar-pacote). False, with error, while a run
    // is still going. A program that cannot start is not an error here: the run ends as Failed.
    bool start(const std::vector<std::string> &args, const ChildEnvironment &environment,
               const std::filesystem::path &folder, std::string &error);
    void cancel();
    Snapshot snapshot() const;

private:
    void run(std::vector<std::string> args, ChildEnvironment environment);
    // Kills the run when it has not ended five seconds after cancel().
    void watch();
    void joinThreads();

    mutable std::mutex m_mutex;
    std::condition_variable m_runEnded;
    Snapshot m_state;
    std::filesystem::path m_folder;
    bool m_cancelRequested = false;
    std::atomic<bool> m_kill{false};
    std::thread m_thread, m_watchdog;
};

} // namespace dq8::launcher
