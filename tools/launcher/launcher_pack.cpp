#include "launcher_pack.h"

#include "launcher_iso.h"
#include "launcher_payload.h"
#include "launcher_tools.h"

#include <chrono>
#include <fstream>
#include <system_error>

namespace dq8::launcher {
namespace {
#if defined(_WIN32)
constexpr const char *kPythonProgram = "python.exe";
#else
constexpr const char *kPythonProgram = "python3";
#endif
// The script's names: pacote_zip.py finds the cancel request at DIR/_trabalho/cancelar-pacote.
constexpr const char *kScript = "pacote_zip.py";
constexpr const char *kWorkFolder = "_trabalho";
constexpr const char *kCancelFile = "cancelar-pacote";
// The script looks for the request between images, so a script that heeds it ends at once. The
// grace is for one that does not.
constexpr auto kCancelGrace = std::chrono::seconds(5);

// A count the script wrote: digits only, and short enough to fit.
bool parseCount(const std::string &text, uint64_t &out) {
    if (text.empty() || text.size() > 12u || text.find_first_not_of("0123456789") != std::string::npos)
        return false;
    out = std::stoull(text);
    return true;
}

std::filesystem::path cancelRequest(const std::filesystem::path &folder) {
    return folder / kWorkFolder / kCancelFile;
}

// progress=done/total: two counts with a slash between them. The report keeps them only when both parse.
bool parseProgress(const std::string &text, PackReport &report) {
    const size_t slash = text.find('/');
    uint64_t done = 0, total = 0;
    if (slash == std::string::npos || !parseCount(text.substr(0, slash), done) ||
        !parseCount(text.substr(slash + 1u), total))
        return false;
    report.done = done;
    report.total = total;
    return true;
}

// The count that a key of the contract names, or null for any other key.
uint64_t *countField(const std::string &key, PackReport &report) {
    if (key == "images")
        return &report.images;
    if (key == "recipe")
        return &report.recipe;
    if (key == "new")
        return &report.added;
    if (key == "same")
        return &report.same;
    if (key == "different")
        return &report.different;
    if (key == "skipped")
        return &report.skipped;
    if (key == "missing")
        return &report.missing;
    return nullptr;
}
} // namespace

void readPackLine(const std::string &line, PackReport &report) {
    const size_t equals = line.find('=');
    const std::string key = line.substr(0, equals);
    const std::string value = equals == std::string::npos ? std::string() : line.substr(equals + 1u);
    uint64_t number = 0;
    bool accepted = true;
    if (key == "progress") {
        accepted = parseProgress(value, report);
    } else if (key == "result") {
        accepted = value == "ok";
        if (accepted)
            report.finished = true;
    } else if (key == "error") {
        report.error = value;
    } else if (key == "stage") {
        accepted = value == "publish";
        if (accepted)
            report.publishing = true;
    } else if (key == "recipe_state") {
        accepted = value == "older" || value == "current" || value == "newer";
        if (accepted)
            report.recipeState = value;
    } else if (uint64_t *count = countField(key, report)) {
        accepted = parseCount(value, number);
        if (accepted)
            *count = number;
    } else {
        accepted = false;
    }
    if (!accepted && !line.empty())
        report.stray = line;
}

PackOutcome packOutcome(int code, const PackReport &report) {
    switch (code) {
    case 0:
        return report.finished ? PackOutcome::Done : PackOutcome::Failed;
    case 1:
        return report.error.empty() ? PackOutcome::Failed : PackOutcome::Refused;
    case 3:
        return PackOutcome::Busy;
    case 4:
        return PackOutcome::Cancelled;
    default:
        // 2 is a disk, permission or other failure; anything else is not the script's code at all.
        return PackOutcome::Failed;
    }
}

bool findPackTools(const Payload *payload, const std::filesystem::path &checkout, PackTools &tools,
                   std::string &error) {
    PackTools found;
    std::error_code ec;
    if (payload) {
        found.python = payload->python;
        found.script = payload->source / "tools" / "hdtex" / kScript;
        if (!std::filesystem::is_regular_file(found.python, ec)) {
            error = "The Python that comes with DQ8Recomp is missing: " + pathUtf8(found.python) + ".";
            return false;
        }
    } else {
        found.python = findProgram(kPythonProgram, joinedPath(extraToolDirs()));
        found.script = checkout / "tools" / "hdtex" / kScript;
        if (found.python.empty()) {
            error = "Python was not found. Install Python 3.10 or newer, then try again.";
            return false;
        }
    }
    if (!std::filesystem::is_regular_file(found.script, ec)) {
        error = "The pack script is missing: " + pathUtf8(found.script) + ".";
        return false;
    }
    tools = found;
    return true;
}

std::vector<std::string> packCommand(const PackTools &tools, const PackRequest &request) {
    const char *action = "examinar";
    switch (request.action) {
    case PackAction::Export:
        action = "exportar";
        break;
    case PackAction::Examine:
        action = "examinar";
        break;
    case PackAction::Import:
        action = "importar";
        break;
    }
    std::vector<std::string> args = {pathUtf8(tools.python), "-I", "-X", "utf8", pathUtf8(tools.script), action};
    args.insert(args.end(), {"--pacote", pathUtf8(request.folder), "--zip", pathUtf8(request.zip)});
    if (request.action == PackAction::Import) {
        args.emplace_back("--modo");
        args.emplace_back(request.mode == PackImportMode::ReplaceAll ? "substituir" : "completar");
    }
    return args;
}

PackJob::~PackJob() {
    cancel();
    joinThreads();
}

bool PackJob::start(const std::vector<std::string> &args, const ChildEnvironment &environment,
                    const std::filesystem::path &folder, std::string &error) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state.running) {
            error = "A pack job is still running.";
            return false;
        }
    }
    // The last run has ended, so its threads are only finishing. They are joined before this run's
    // state is set: the watchdog of the last run must not see this one as its own.
    joinThreads();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_folder = folder;
        m_cancelRequested = false;
        m_kill = false;
        m_state = Snapshot{};
        m_state.running = true;
    }
    // A request left by an earlier run must not stop this one.
    std::error_code ec;
    std::filesystem::remove(cancelRequest(folder), ec);
    m_thread = std::thread(&PackJob::run, this, args, environment);
    return true;
}

void PackJob::cancel() {
    std::lock_guard<std::mutex> lock(m_mutex);
    // From stage=publish on the script writes the pack and no longer heeds a request, so none is made.
    if (!m_state.running || m_cancelRequested || m_state.report.publishing)
        return;
    m_cancelRequested = true;
    // Written before anything else: the script ends with code 4 when it looks for the file.
    std::error_code ec;
    std::filesystem::create_directories(m_folder / kWorkFolder, ec);
    std::ofstream(cancelRequest(m_folder), std::ios::binary | std::ios::trunc) << "cancel\n";
    m_watchdog = std::thread(&PackJob::watch, this);
}

PackJob::Snapshot PackJob::snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

void PackJob::watch() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_runEnded.wait_for(lock, kCancelGrace, [this] { return !m_state.running; });
    // A run that has reached the publish stage is left to finish.
    if (m_state.running && !m_state.report.publishing)
        m_kill = true;
}

void PackJob::run(std::vector<std::string> args, ChildEnvironment environment) {
    std::string error;
    const int code = runProcess(
        args, environment,
        [this](const std::string &line) {
            std::lock_guard<std::mutex> lock(m_mutex);
            readPackLine(line, m_state.report);
        },
        m_kill, error);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state.exitCode = code;
    m_state.error = error;
    // runProcess ends a killed run with -1; a request that was made is the reason it was killed.
    m_state.outcome = (code == -1 && m_cancelRequested) ? PackOutcome::Cancelled : packOutcome(code, m_state.report);
    // A failure with no error= line gives as its reason the last line the script printed outside the contract.
    if (m_state.outcome == PackOutcome::Failed && m_state.report.error.empty())
        m_state.report.error = m_state.report.stray;
    m_state.ended = true;
    m_state.running = false;
    std::error_code ec;
    std::filesystem::remove(cancelRequest(m_folder), ec);
    m_runEnded.notify_all();
}

void PackJob::joinThreads() {
    if (m_thread.joinable())
        m_thread.join();
    if (m_watchdog.joinable())
        m_watchdog.join();
}

} // namespace dq8::launcher
