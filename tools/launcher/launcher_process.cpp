#include "launcher_process.h"

#include "launcher_iso.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <filesystem>
#include <system_error>

namespace dq8::launcher {
namespace {
#if defined(_WIN32)
constexpr char kPathSeparator = ';';
#else
constexpr char kPathSeparator = ':';
#endif

// Windows ignores case in variable names and spells its PATH "Path"; SDL's
// environment does not ignore it. Asked for "PATH", SDL finds nothing there,
// and setting "PATH" adds a second variable beside "Path".
std::vector<std::string> spellings(SDL_Environment *env, const std::string &name) {
    std::vector<std::string> names;
    char **variables = SDL_GetEnvironmentVariables(env);
    if (!variables)
        return names;
    for (char **variable = variables; *variable; ++variable) {
        const char *equals = SDL_strchr(*variable, '=');
        if (!equals)
            continue;
        const std::string found(*variable, static_cast<size_t>(equals - *variable));
#if defined(_WIN32)
        if (SDL_strcasecmp(found.c_str(), name.c_str()) == 0)
#else
        if (found == name)
#endif
            names.push_back(found);
    }
    SDL_free(variables);
    return names;
}

const char *variable(SDL_Environment *env, const std::string &name) {
    const std::vector<std::string> names = spellings(env, name);
    return names.empty() ? nullptr : SDL_GetEnvironmentVariable(env, names.front().c_str());
}

// Replaces `name` whatever its spelling, keeping the one already there.
void setVariable(SDL_Environment *env, const std::string &name, const std::string &value) {
    const std::vector<std::string> names = spellings(env, name);
    for (const std::string &old : names)
        SDL_UnsetEnvironmentVariable(env, old.c_str());
    SDL_SetEnvironmentVariable(env, (names.empty() ? name : names.front()).c_str(), value.c_str(), true);
}

#if defined(_WIN32)
bool startsWith(const std::string &name, const char *prefix) {
    const size_t length = SDL_strlen(prefix);
    return name.size() >= length && SDL_strncasecmp(name.c_str(), prefix, length) == 0;
}

bool endsWith(const std::string &name, const char *suffix) {
    const size_t length = SDL_strlen(suffix);
    return name.size() >= length && SDL_strcasecmp(name.c_str() + name.size() - length, suffix) == 0;
}

// The variables that steer a build away from the compiler it is set up for: a
// Visual Studio prompt left open, a CMake or compiler wrapper set for another
// project. The launcher removes them from its children, then sets what its own
// builds need, so those values come through. VSLANG stays: the game's build asks
// for English compiler messages with it.
bool steersBuild(const std::string &name) {
    static const char *const exact[] = {
        "CC",          "CXX",         "LD",           "AR",          "RC",          "CFLAGS",
        "CXXFLAGS",    "LDFLAGS",     "CL",           "_CL_",        "LINK",        "_LINK_",
        "MAKEFLAGS",   "NINJA_STATUS", "PYTHONHOME",  "PYTHONPATH",  "CMAKE_TOOLCHAIN_FILE",
        "CMAKE_PREFIX_PATH", "DevEnvDir", "INCLUDE",   "LIB",         "LIBPATH",
        "VSINSTALLDIR", "VCINSTALLDIR", "VCIDEINSTALLDIR", "VCTOOLSINSTALLDIR", "VCTOOLSREDISTDIR",
        "VCTOOLSVERSION"};
    for (const char *wanted : exact)
        if (SDL_strcasecmp(name.c_str(), wanted) == 0)
            return true;
    // CMAKE_GENERATOR and its _PLATFORM, _TOOLSET and _INSTANCE; the vcvars64.bat state.
    if (startsWith(name, "CMAKE_GENERATOR") || startsWith(name, "VSCMD_"))
        return true;
    // CMAKE_C_COMPILER_LAUNCHER and CMAKE_CXX_COMPILER_LAUNCHER, such as ccache or sccache.
    if (startsWith(name, "CMAKE_") && endsWith(name, "_COMPILER_LAUNCHER"))
        return true;
    // VS160COMNTOOLS and the like: the Visual Studio install folders CMake's older search reads.
    if (startsWith(name, "VS") && endsWith(name, "COMNTOOLS") && name.size() > 11u) {
        for (size_t i = 2u; i + 9u < name.size(); ++i)
            if (name[i] < '0' || name[i] > '9')
                return false;
        return true;
    }
    return false;
}

// Every variable's name in env, spelled as it is there.
std::vector<std::string> variableNames(SDL_Environment *env) {
    std::vector<std::string> names;
    char **variables = SDL_GetEnvironmentVariables(env);
    if (!variables)
        return names;
    for (char **variable = variables; *variable; ++variable) {
        const char *equals = SDL_strchr(*variable, '=');
        if (equals && equals != *variable)
            names.emplace_back(*variable, static_cast<size_t>(equals - *variable));
    }
    SDL_free(variables);
    return names;
}
#endif

// Spawning searches the launcher's own PATH, not the child's, so commands are
// resolved here against the augmented one.
std::string resolve(const std::string &command, const std::vector<std::string> &extraPath) {
    if (command.find('/') != std::string::npos || command.find('\\') != std::string::npos)
        return command;
    const std::string path = joinedPath(extraPath);
#if defined(_WIN32)
    const char *const suffixes[] = {".exe", ".cmd", ".bat", ""};
#else
    const char *const suffixes[] = {""};
#endif
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find(kPathSeparator, start);
        if (end == std::string::npos)
            end = path.size();
        const std::string dir = path.substr(start, end - start);
        start = end + 1u;
        if (dir.empty())
            continue;
        for (const char *suffix : suffixes) {
            std::error_code ec;
            const std::filesystem::path candidate = utf8Path(dir) / utf8Path(command + suffix);
            if (std::filesystem::is_regular_file(candidate, ec))
                return pathUtf8(candidate);
        }
    }
    return command;
}

// A started child: SDL's process, and on Windows a handle to it. SDL reports an
// exit code of 0 for a child in the background, so waitChild reads the real one
// from the handle.
struct Child {
    SDL_Process *process = nullptr;
#if defined(_WIN32)
    HANDLE handle = nullptr;
#endif
};

// The one place a child is created, spawn's and stop's taskkill alike. On
// Windows it runs in the background, so no console window opens for it.
SDL_Process *createProcess(SDL_PropertiesID props) {
#if defined(_WIN32)
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
#endif
    return SDL_CreateProcessWithProperties(props);
}

// Whether the child has exited, and then its code in `code`; with `block`, waits
// until it has.
bool waitChild(Child &child, bool block, int &code) {
    int sdlCode = -1;
    if (!SDL_WaitProcess(child.process, block, &sdlCode))
        return false;
#if defined(_WIN32)
    DWORD exitCode = 0;
    code = GetExitCodeProcess(child.handle, &exitCode) ? static_cast<int>(exitCode) : -1;
#else
    code = sdlCode;
#endif
    return true;
}

// Closes what spawn opened for the child. The child itself is not stopped.
void closeChild(Child &child) {
#if defined(_WIN32)
    if (child.handle)
        CloseHandle(child.handle);
    child.handle = nullptr;
#endif
    if (child.process)
        SDL_DestroyProcess(child.process);
    child.process = nullptr;
}

// A plain kill leaves what the child started running: ninja forwards SIGTERM
// to its compilers, and Windows needs taskkill /T for the tree.
void stop(SDL_Process *process, bool force) {
#if defined(_WIN32)
    (void)force;
    const Sint64 pid = SDL_GetNumberProperty(SDL_GetProcessProperties(process), SDL_PROP_PROCESS_PID_NUMBER, 0);
    if (pid > 0) {
        const std::string id = std::to_string(pid);
        const char *args[] = {"taskkill", "/T", "/F", "/PID", id.c_str(), nullptr};
        const SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, args);
        if (SDL_Process *killer = createProcess(props)) {
            SDL_WaitProcess(killer, true, nullptr);
            SDL_DestroyProcess(killer);
        }
        SDL_DestroyProperties(props);
    }
    SDL_KillProcess(process, true);
#else
    SDL_KillProcess(process, force);
#endif
}

// Starts args[0] with stdout and stderr going to `output`, or to a pipe the
// caller reads when there is none.
Child spawn(const std::vector<std::string> &args, const ChildEnvironment &environment, SDL_IOStream *output,
            std::string &error) {
    Child child;
    if (args.empty()) {
        error = "Nothing to run.";
        return child;
    }
    std::vector<std::string> resolved = args;
    resolved[0] = resolve(args[0], environment.extraPath);
    std::vector<const char *> argv;
    for (const std::string &arg : resolved)
        argv.push_back(arg.c_str());
    argv.push_back(nullptr);

    SDL_Environment *env = SDL_CreateEnvironment(true);
    if (env) {
#if defined(_WIN32)
        // Removed before the launcher's own variables are set, so those come through.
        for (const std::string &name : variableNames(env))
            if (steersBuild(name))
                SDL_UnsetEnvironmentVariable(env, name.c_str());
#endif
        setVariable(env, "PATH", joinedPath(environment.extraPath));
        for (const auto &[name, value] : environment.set)
            setVariable(env, name, value);
#if defined(_WIN32)
        // Git checks a path past 260 characters out only with core.longpaths, which
        // Git for Windows leaves off. The child gets it through the environment, after
        // any git entries the caller or the user's environment already has, so no
        // configuration file, and no Windows setting, changes.
        const char *count = variable(env, "GIT_CONFIG_COUNT");
        const std::string counted = count ? count : "";
        for (const auto &[name, value] : gitConfigVariables(counted, "core.longpaths", "true"))
            setVariable(env, name, value);
#endif
    }
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
    if (env)
        SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, env);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER,
                          output ? SDL_PROCESS_STDIO_REDIRECT : SDL_PROCESS_STDIO_APP);
    if (output)
        SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_POINTER, output);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    child.process = createProcess(props);
    SDL_DestroyProperties(props);
    // The child has its own copy by now.
    if (env)
        SDL_DestroyEnvironment(env);
    if (!child.process) {
        error = "Could not start " + args[0] + ": " + SDL_GetError();
        return child;
    }
#if defined(_WIN32)
    const Sint64 pid = SDL_GetNumberProperty(SDL_GetProcessProperties(child.process), SDL_PROP_PROCESS_PID_NUMBER, 0);
    if (pid > 0)
        child.handle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!child.handle) {
        // Without the handle its exit code cannot be read, so the child's tree is stopped rather than left unwatched.
        error = "Could not follow " + args[0] + " to its exit (error " + std::to_string(GetLastError()) + ")";
        stop(child.process, true);
        closeChild(child);
    }
#endif
    return child;
}

// Hands each complete line in `pending` to onLine and keeps the unfinished rest.
void takeLines(std::string &pending, const std::function<void(const std::string &)> &onLine) {
    size_t start = 0;
    for (size_t at; (at = pending.find_first_of("\r\n", start)) != std::string::npos; start = at + 1u)
        if (at > start && onLine)
            onLine(pending.substr(start, at - start));
    pending.erase(0, start);
}
} // namespace

std::string joinedPath(const std::vector<std::string> &extra) {
    std::string path;
    for (const std::string &dir : extra)
        if (!cygwinRuntimeDir(dir))
            path += dir + kPathSeparator;
    if (const char *current = variable(SDL_GetEnvironment(), "PATH")) {
        // Split on the separator, keeping empty entries, and leave the Cygwin folders out.
        const std::string text = current;
        std::vector<std::string> kept;
        for (size_t start = 0;;) {
            const size_t end = text.find(kPathSeparator, start);
            const std::string dir = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!cygwinRuntimeDir(dir))
                kept.push_back(dir);
            if (end == std::string::npos)
                break;
            start = end + 1u;
        }
        for (size_t i = 0; i < kept.size(); ++i) {
            if (i != 0u)
                path += kPathSeparator;
            path += kept[i];
        }
    }
    return path;
}

bool cygwinRuntimeDir(const std::string &dir) {
#if defined(_WIN32)
    if (dir.empty())
        return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(utf8Path(dir) / "cygwin1.dll", ec);
#else
    static_cast<void>(dir);
    return false;
#endif
}

bool posixRuntimeDir(const std::string &dir) {
#if defined(_WIN32)
    if (cygwinRuntimeDir(dir))
        return true;
    if (dir.empty())
        return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(utf8Path(dir) / "msys-2.0.dll", ec);
#else
    static_cast<void>(dir);
    return false;
#endif
}

std::vector<std::pair<std::string, std::string>> gitConfigVariables(const std::string &count, const std::string &key,
                                                                    const std::string &value) {
    // Only digits are a count git reads; anything else leaves no entries to keep.
    size_t used = 0u;
    bool digits = !count.empty() && count.size() <= 6u;
    for (const char c : count)
        digits = digits && c >= '0' && c <= '9';
    if (digits)
        used = static_cast<size_t>(std::stoul(count));
    const std::string index = std::to_string(used);
    return {{"GIT_CONFIG_KEY_" + index, key},
            {"GIT_CONFIG_VALUE_" + index, value},
            {"GIT_CONFIG_COUNT", std::to_string(used + 1u)}};
}

int runProcess(const std::vector<std::string> &args, const ChildEnvironment &environment,
               const std::function<void(const std::string &)> &onLine, const std::atomic<bool> &cancel,
               std::string &error) {
    Child child = spawn(args, environment, nullptr, error);
    if (!child.process)
        return -1;

    SDL_IOStream *output = SDL_GetProcessOutput(child.process);
    std::string pending;
    char buffer[4096];
    bool killed = false, exited = false;
    Uint64 forceAt = 0u;
    int code = -1;
    while (output) {
        if (cancel.load() && !killed) {
            stop(child.process, false);
            killed = true;
            forceAt = SDL_GetTicks() + 5000u;
        } else if (forceAt != 0u && SDL_GetTicks() >= forceAt) {
            stop(child.process, true);
            forceAt = 0u;
        }
        const size_t read = SDL_ReadIO(output, buffer, sizeof(buffer));
        if (read == 0u) {
            // The stream does not block: no data yet is NOT_READY, a closed pipe EOF.
            if (SDL_GetIOStatus(output) != SDL_IO_STATUS_NOT_READY)
                break;
            // Drained after the child exited: something it started may still
            // hold the pipe open, so stop waiting for EOF.
            if (exited)
                break;
            exited = waitChild(child, false, code);
            if (!exited)
                SDL_Delay(5);
            continue;
        }
        pending.append(buffer, read);
        takeLines(pending, onLine);
    }
    if (!pending.empty() && onLine)
        onLine(pending);
    if (!exited)
        waitChild(child, true, code);
    closeChild(child);
    if (killed) {
        error = "Cancelled.";
        return -1;
    }
    return code;
}

int runProcessToFile(const std::vector<std::string> &args, const ChildEnvironment &environment,
                     const std::filesystem::path &log, const std::function<void(const std::string &)> &onLine,
                     const std::atomic<bool> &stop, std::string &error) {
    std::error_code ec;
    if (log.has_parent_path())
        std::filesystem::create_directories(log.parent_path(), ec);
    const std::string logPath = pathUtf8(log);
    SDL_IOStream *file = SDL_IOFromFile(logPath.c_str(), "w");
    if (!file) {
        error = "Could not write " + logPath + ": " + SDL_GetError();
        return -1;
    }
    Child child = spawn(args, environment, file, error);
    // The child holds its own handle to the file.
    SDL_CloseIO(file);
    if (!child.process)
        return -1;

    std::string pending;
    char buffer[4096];
    Sint64 offset = 0;
    int code = -1;
    for (bool exited = false; !exited;) {
        if (stop.load()) {
            // Neither kills nor waits for the child.
            closeChild(child);
            error = "Stopped watching.";
            return -1;
        }
        // Read after the check, so that the last pass sees all the child wrote.
        exited = waitChild(child, false, code);
        // Windows keeps the file locked while the child writes it: there the
        // lines arrive once it exits.
        if (SDL_IOStream *reader = SDL_IOFromFile(logPath.c_str(), "rb")) {
            if (SDL_SeekIO(reader, offset, SDL_IO_SEEK_SET) == offset) {
                for (size_t read; (read = SDL_ReadIO(reader, buffer, sizeof(buffer))) > 0u;) {
                    pending.append(buffer, read);
                    offset += static_cast<Sint64>(read);
                }
            }
            SDL_CloseIO(reader);
        }
        takeLines(pending, onLine);
        if (!exited)
            SDL_Delay(100);
    }
    if (!pending.empty() && onLine)
        onLine(pending);
    closeChild(child);
    return code;
}

int runProcessLogged(const std::vector<std::string> &args, const ChildEnvironment &environment,
                     const std::filesystem::path &log, const std::atomic<bool> &cancel, std::string &error) {
    std::error_code ec;
    if (log.has_parent_path())
        std::filesystem::create_directories(log.parent_path(), ec);
    const std::string logPath = pathUtf8(log);
    SDL_IOStream *file = SDL_IOFromFile(logPath.c_str(), "w");
    if (!file) {
        error = "Could not write " + logPath + ": " + SDL_GetError();
        return -1;
    }
    Child child = spawn(args, environment, file, error);
    // The child holds its own handle to the file.
    SDL_CloseIO(file);
    if (!child.process)
        return -1;

    bool killed = false, exited = false;
    Uint64 forceAt = 0u;
    int code = -1;
    while (!exited) {
        if (cancel.load() && !killed) {
            stop(child.process, false);
            killed = true;
            forceAt = SDL_GetTicks() + 5000u;
        } else if (forceAt != 0u && SDL_GetTicks() >= forceAt) {
            stop(child.process, true);
            forceAt = 0u;
        }
        exited = waitChild(child, false, code);
        if (!exited)
            SDL_Delay(100);
    }
    closeChild(child);
    if (killed)
        error = "Cancelled.";
    return code;
}

void keepPreviousLog(const std::filesystem::path &log) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(log, ec))
        return;
    const auto size = std::filesystem::file_size(log, ec);
    if (ec || size == 0u)
        return;
    std::filesystem::path name = log.stem();
    name += ".previous";
    name += log.extension();
    std::filesystem::rename(log, log.parent_path() / name, ec);
}

std::string probeOutput(const std::vector<std::string> &args, const ChildEnvironment &environment) {
    std::string first, error;
    const std::atomic<bool> never{false};
    const int code = runProcess(
        args, environment,
        [&](const std::string &line) {
            if (first.empty() && line.find_first_not_of(" \t") != std::string::npos)
                first = line;
        },
        never, error);
    return code == 0 ? first : std::string();
}

} // namespace dq8::launcher
