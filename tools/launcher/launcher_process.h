// Runs a command line as a child process, through SDL's process API so it
// works the same on every platform, and hands its output over line by line.
// On Windows a child runs in the background: no console window opens for it.
#pragma once

#include <SDL3/SDL.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace dq8::launcher {

// The environment children get: the launcher's own, with `extraPath` put
// before PATH. A macOS app started from Finder has only the system PATH, which
// leaves Homebrew's tools out.
struct ChildEnvironment {
    std::vector<std::string> extraPath;
    std::vector<std::pair<std::string, std::string>> set;
};

// Runs args[0] (looked up in PATH) and blocks until it exits; every line of
// stdout and stderr goes to onLine. Returns the exit code, or -1 when it
// could not start (error says why). `cancel` kills it.
int runProcess(const std::vector<std::string> &args, const ChildEnvironment &environment,
               const std::function<void(const std::string &)> &onLine, const std::atomic<bool> &cancel,
               std::string &error);

// Like runProcess, but the child writes to `log`, and onLine gets the file's
// lines as they land. With no pipe back to the launcher, the child carries on
// unharmed when the launcher exits: installers must not stop halfway. `stop`
// ends the watching only (-1): the launcher is closing, and SDL with it.
int runProcessToFile(const std::vector<std::string> &args, const ChildEnvironment &environment,
                     const std::filesystem::path &log, const std::function<void(const std::string &)> &onLine,
                     const std::atomic<bool> &stop, std::string &error);

// Like runProcessToFile, but nothing is watched: the output only goes to `log`,
// and the exit code comes back once the child is done. `cancel` stops it as
// runProcess does, and a child still running 5 s later is forced. A cancelled
// run says so in error and returns the code the child ended with.
int runProcessLogged(const std::vector<std::string> &args, const ChildEnvironment &environment,
                     const std::filesystem::path &log, const std::atomic<bool> &cancel, std::string &error);

// Moves `log` aside as the previous run's log: X.log becomes X.previous.log in the
// same folder, replacing the one there. A missing or empty log is left alone, and a
// failed move is ignored, since the log only serves reports.
void keepPreviousLog(const std::filesystem::path &log);

// The first line of `args`'s output, for version probes; empty on failure.
std::string probeOutput(const std::vector<std::string> &args, const ChildEnvironment &environment);

// The directory list PATH would give, with `extra` first. On Windows the folders
// that hold Cygwin's runtime are left out, whatever they are called: the tools
// there are POSIX ones and cannot drive Visual Studio's compiler. MSYS folders stay,
// since Git for Windows runs its scripts with the sh in usr\bin.
std::string joinedPath(const std::vector<std::string> &extra);

// Whether `dir` holds Cygwin's runtime (cygwin1.dll). Always false off Windows.
bool cygwinRuntimeDir(const std::string &dir);
// Whether `dir` holds a Cygwin or MSYS runtime (cygwin1.dll or msys-2.0.dll): a
// program there is never one the build uses. Always false off Windows.
bool posixRuntimeDir(const std::string &dir);

// The variables that set key=value in the git configuration a child inherits:
// git 2.31 and later reads GIT_CONFIG_COUNT, GIT_CONFIG_KEY_n and GIT_CONFIG_VALUE_n
// from the environment, ahead of its config files, so no file is written. `count`
// is the GIT_CONFIG_COUNT the environment already has ("" when unset), and the new
// pair goes after the entries already there. A count that is not a number has none.
std::vector<std::pair<std::string, std::string>> gitConfigVariables(const std::string &count, const std::string &key,
                                                                    const std::string &value);

} // namespace dq8::launcher
