// The HD art generator's client: see hdart_job.h.
#include "hdart_job.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <memory>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if !defined(PF_AVX2_INSTRUCTIONS_AVAILABLE)
#define PF_AVX2_INSTRUCTIONS_AVAILABLE 40 // winnt.h's value; an older SDK may leave the name out
#endif
#endif

#if defined(__linux__)
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace dq8::hdart {
namespace {
constexpr const char *kToolsFile = "hdart-tools.txt";
constexpr const char *kWorkFolder = "_trabalho";
constexpr const char *kStatusFile = "status.txt";
constexpr const char *kCancelFile = "cancelar";
constexpr const char *kLockFile = "trava.lock";
constexpr const char *kLogFile = "gerador.log";
// The generator's exit code when another one already works on the package.
constexpr uint32_t kAlreadyRunning = 3;

#if defined(_WIN32)
std::wstring utf8ToWide(const std::string &text) {
    if (text.empty())
        return std::wstring();
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0)
        return std::wstring();
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::string wideToUtf8(const std::wstring &text) {
    if (text.empty())
        return std::string();
    const int size =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return std::string();
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}
#endif

std::string trim(const std::string &text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return std::string();
    const size_t last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

// A list of names separated by commas, as status.txt writes the movies: blanks and empty names are left out.
std::vector<std::string> splitList(const std::string &text) {
    std::vector<std::string> names;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find(',', start);
        if (end == std::string::npos)
            end = text.size();
        const std::string name = trim(text.substr(start, end - start));
        if (!name.empty())
            names.push_back(name);
        start = end + 1;
    }
    return names;
}

bool parseState(const std::string &text, State &state) {
    const std::pair<const char *, State> names[] = {
        {"starting", State::Starting}, {"running", State::Running},     {"cancelling", State::Cancelling},
        {"cancelled", State::Cancelled}, {"error", State::Error},        {"done", State::Done}};
    for (const auto &[name, value] : names) {
        if (text == name) {
            state = value;
            return true;
        }
    }
    return false;
}

bool readFile(const std::filesystem::path &path, std::string &text) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
        return false;
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

bool readStatus(const std::filesystem::path &folder, Status &status) {
    std::string text;
    if (!readFile(folder / kStatusFile, text))
        return false;
    status = parseStatus(text);
    return true;
}

std::string resolvePath(const std::filesystem::path &base, const std::string &value) {
    if (value.empty())
        return std::string();
    std::filesystem::path path = pathFromUtf8(value);
    if (!path.is_absolute())
        path = base / path;
    return pathToUtf8(path);
}

// The path made absolute, so that a relative folder keeps its meaning when the working folder
// changes. A path that cannot be made absolute is kept as it is.
std::filesystem::path absoluteOf(const std::string &text) {
    const std::filesystem::path path = pathFromUtf8(text);
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
    return ec ? path : absolute;
}

uint64_t clockMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// A new job's id: the time it starts, in milliseconds.
uint64_t newId() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}

std::string environmentTools() {
#if defined(_WIN32)
    const wchar_t *value = _wgetenv(L"DQ8_HDART_TOOLS");
    return value ? pathToUtf8(std::filesystem::path(value)) : std::string();
#else
    const char *value = std::getenv("DQ8_HDART_TOOLS");
    return value ? std::string(value) : std::string();
#endif
}

// One argument in the form the C runtime splits back into it: quoted when it holds a space, a tab
// or a quote; a quote is escaped, and so are the backslashes before it and those at the end.
std::string quoteArgument(const std::string &arg) {
    if (!arg.empty() && arg.find_first_of(" \t\"") == std::string::npos)
        return arg;
    std::string out = "\"";
    size_t backslashes = 0;
    for (const char c : arg) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        out.append(c == '"' ? backslashes * 2 + 1 : backslashes, '\\');
        out += c;
        backslashes = 0;
    }
    out.append(backslashes * 2, '\\');
    out += '"';
    return out;
}

// True while a generator holds the work folder's lock. The generator takes byte 0 of the lock file
// and keeps it for its whole run. This probe takes the same byte for an instant and lets it go, so
// it never holds the lock for long.
bool lockHeld(const std::filesystem::path &lockFile) {
#if defined(_WIN32)
    HANDLE handle = CreateFileW(lockFile.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false; // no lock file: no generator has taken it
    OVERLAPPED overlapped{};
    const BOOL locked =
        LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped);
    if (locked)
        UnlockFileEx(handle, 0, 1, 0, &overlapped);
    CloseHandle(handle);
    return locked == FALSE;
#elif defined(__linux__)
    // The generator takes the same flock on this file (tools/hdtex/trabalho.py). The probe takes it for an instant.
    // O_RDWR: on NFS, flock is emulated with byte-range locks, and those need a descriptor open for writing.
    const int fd = open(lockFile.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return false; // no lock file: no generator has taken it
    const bool held = flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    if (!held)
        flock(fd, LOCK_UN);
    close(fd);
    return held;
#else
    (void)lockFile;
    return false;
#endif
}

#if defined(__linux__)
// A process handle is the child's pid. The pid is not reused while the child is unreaped, so it names the same
// child for as long as the handle is kept.
void *processHandle(pid_t pid) {
    return reinterpret_cast<void *>(static_cast<intptr_t>(pid));
}
pid_t processPid(void *process) {
    return static_cast<pid_t>(reinterpret_cast<intptr_t>(process));
}

// Children of jobs this process stopped following while they still run. They are reaped once they exit, so none
// stays a zombie. The list has its own lock; it is changed while the job's lock is held, never the other way round.
std::mutex &abandonedMutex() {
    static std::mutex mutex;
    return mutex;
}
std::vector<pid_t> &abandonedPids() {
    static std::vector<pid_t> pids;
    return pids;
}
void abandonProcess(void *process) {
    if (!process)
        return;
    std::lock_guard<std::mutex> lock(abandonedMutex());
    abandonedPids().push_back(processPid(process));
}
void reapAbandoned() {
    std::lock_guard<std::mutex> lock(abandonedMutex());
    auto &pids = abandonedPids();
    for (auto it = pids.begin(); it != pids.end();) {
        const pid_t done = waitpid(*it, nullptr, WNOHANG);
        it = done == 0 ? it + 1 : pids.erase(it);
    }
}

// True when the process runs this job's generator: its command line names the configured script and, after
// --id, the job's id. The id is the job's start time in milliseconds, so no other process can pass for it.
bool isGeneratorCommand(pid_t pid, const std::string &script, uint64_t id) {
    std::ifstream file("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    if (!file)
        return false;
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::vector<std::string> args;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\0', start);
        if (end == std::string::npos)
            end = text.size();
        args.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    const std::string idText = std::to_string(id);
    const bool named = std::find(args.begin(), args.end(), script) != args.end();
    bool withId = false;
    for (size_t i = 0; i + 1 < args.size(); ++i)
        withId = withId || (args[i] == "--id" && args[i + 1] == idText);
    return named && withId;
}

// Ends the process group led by pid. setsid made the generator the leader, so the upscaler it started goes too.
// Zero when it is ended or was already gone; otherwise the errno.
int endGenerator(pid_t pid) {
    const bool group = getpgid(pid) == pid;
    if (kill(group ? -pid : pid, SIGKILL) == 0 || errno == ESRCH)
        return 0;
    return errno;
}

// close_range (Linux 5.9) and its flag (5.11) may be missing from older headers.
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif

// Sets close-on-exec on every descriptor from 3 up, so the generator inherits only 0 to 2. It runs in the child
// after fork and before exec, so it makes only system calls. Without close_range each descriptor up to limit is
// marked on its own.
void closeOnExecAboveStderr(int limit) {
    if (syscall(SYS_close_range, 3u, ~0u, CLOSE_RANGE_CLOEXEC) == 0)
        return;
    for (int fd = 3; fd < limit; ++fd)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
}

// Polls the lock for up to ms milliseconds, and returns once it is free or the time has passed.
void waitUntilUnlocked(const std::filesystem::path &lockFile, uint64_t ms) {
    for (uint64_t waited = 0; lockHeld(lockFile) && waited < ms; waited += 10)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
}
#else
void reapAbandoned() {}
#endif

// The files a generator inherits: NUL for its input, and the log for its output and its errors.
struct GeneratorFiles {
#if defined(_WIN32)
    HANDLE input = INVALID_HANDLE_VALUE;
    HANDLE output = INVALID_HANDLE_VALUE;
#elif defined(__linux__)
    int input = -1;
    int output = -1;
#endif
};

enum class LogOpen : uint8_t { Opened, Busy, Failed };

// Closes the files; the generator keeps its own copies.
void closeGeneratorFiles(GeneratorFiles &files) {
#if defined(_WIN32)
    if (files.input != INVALID_HANDLE_VALUE)
        CloseHandle(files.input);
    if (files.output != INVALID_HANDLE_VALUE)
        CloseHandle(files.output);
    files.input = INVALID_HANDLE_VALUE;
    files.output = INVALID_HANDLE_VALUE;
#elif defined(__linux__)
    if (files.input >= 0)
        close(files.input);
    if (files.output >= 0)
        close(files.output);
    files.input = -1;
    files.output = -1;
#else
    (void)files;
#endif
}

// Opens the files for a new generator. The log is opened for writing without write sharing, so a
// generator that still holds it from a start a moment ago makes this fail with a sharing violation:
// Busy. That generator is starting, and it is followed instead of duplicated.
LogOpen openGeneratorFiles(const std::string &logPath, GeneratorFiles &files, std::string &error) {
#if defined(_WIN32)
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    files.input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (files.input == INVALID_HANDLE_VALUE) {
        error = "Could not open NUL (error " + std::to_string(GetLastError()) + ").";
        return LogOpen::Failed;
    }
    const std::wstring logW = utf8ToWide(logPath);
    files.output = CreateFileW(logW.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, &inherit,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (files.output == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        closeGeneratorFiles(files);
        if (code == ERROR_SHARING_VIOLATION)
            return LogOpen::Busy;
        error = "Could not open " + logPath + " (error " + std::to_string(code) + ").";
        return LogOpen::Failed;
    }
    return LogOpen::Opened;
#elif defined(__linux__)
    // The log is opened without truncating it and locked; only then is it emptied. A generator still holding the
    // lock (one started a moment ago) makes this Busy. The upscaler a generator starts gets pipes, not the log, so
    // it inherits neither the log nor the lock.
    files.input = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (files.input < 0) {
        error = "Could not open /dev/null (error " + std::to_string(errno) + ").";
        return LogOpen::Failed;
    }
    files.output = open(logPath.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (files.output < 0) {
        const int code = errno;
        closeGeneratorFiles(files);
        error = "Could not open " + logPath + " (error " + std::to_string(code) + ").";
        return LogOpen::Failed;
    }
    if (flock(files.output, LOCK_EX | LOCK_NB) != 0) {
        const int code = errno;
        closeGeneratorFiles(files);
        if (code == EWOULDBLOCK)
            return LogOpen::Busy;
        error = "Could not lock " + logPath + " (error " + std::to_string(code) + ").";
        return LogOpen::Failed;
    }
    if (ftruncate(files.output, 0) != 0) {
        const int code = errno;
        closeGeneratorFiles(files);
        error = "Could not empty " + logPath + " (error " + std::to_string(code) + ").";
        return LogOpen::Failed;
    }
    return LogOpen::Opened;
#else
    (void)logPath;
    (void)files;
    error = "The HD art generator runs on Windows and Linux only.";
    return LogOpen::Failed;
#endif
}

// Writes the cancel request into the work folder. The generator answers it within a few seconds.
bool writeCancelRequest(const std::filesystem::path &work) {
    std::ofstream request(work / kCancelFile, std::ios::binary | std::ios::trunc);
    return static_cast<bool>(request);
}

// Starts the generator with args in `workDir`: no console, no input, its output in the log, at below normal
// priority. Only the two files it needs are inherited, and nothing waits for it, so it runs on when this process
// ends. Returns its process handle, which the caller closes. The files are closed here whatever happens. The
// program is checked first: on Windows a file that is not a Windows program makes Windows show a dialog, instead
// of CreateProcessW failing.
void *launchGenerator(const std::vector<std::string> &args, const std::string &workDir, GeneratorFiles &files,
                      std::string &error) {
#if defined(_WIN32)
    const std::string program = args[0];
    const std::string command = commandLine(args);
    error = executableProblem(program);
    if (!error.empty()) {
        closeGeneratorFiles(files);
        return nullptr;
    }
    // Only these two handles are inherited, so the generator keeps nothing else of ours open.
    HANDLE inherited[] = {files.input, files.output};
    SIZE_T listSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &listSize);
    std::vector<unsigned char> storage(listSize);
    auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    const bool initialized = InitializeProcThreadAttributeList(attributes, 1, 0, &listSize) != FALSE;
    const bool listed =
        initialized && UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                 sizeof(inherited), nullptr, nullptr) != FALSE;
    if (!listed) {
        error = "Could not set the generator's handles (error " + std::to_string(GetLastError()) + ").";
        if (initialized)
            DeleteProcThreadAttributeList(attributes);
        closeGeneratorFiles(files);
        return nullptr;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = files.input;
    startup.StartupInfo.hStdOutput = files.output;
    startup.StartupInfo.hStdError = files.output;
    startup.lpAttributeList = attributes;
    const DWORD flags =
        CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_NEW_PROCESS_GROUP | EXTENDED_STARTUPINFO_PRESENT;
    const std::wstring dirW = utf8ToWide(workDir);
    // Breaking away from a job object lets the generator outlive this process. A job that forbids
    // it refuses the flag, so the second try starts the generator without it.
    const DWORD breakaway[] = {CREATE_BREAKAWAY_FROM_JOB, 0};
    PROCESS_INFORMATION process{};
    BOOL started = FALSE;
    for (const DWORD extra : breakaway) {
        std::wstring commandW = utf8ToWide(command); // CreateProcessW may write to its command line
        started = CreateProcessW(nullptr, commandW.data(), nullptr, nullptr, TRUE, flags | extra, nullptr,
                                 dirW.c_str(), &startup.StartupInfo, &process);
        if (started)
            break;
    }
    const DWORD startError = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    closeGeneratorFiles(files);
    if (!started) {
        error = "Could not start the generator (error " + std::to_string(startError) + ").";
        return nullptr;
    }
    CloseHandle(process.hThread);
    return process.hProcess;
#elif defined(__linux__)
    error = executableProblem(args[0]);
    if (!error.empty()) {
        closeGeneratorFiles(files);
        return nullptr;
    }
    // Everything the child needs is prepared here. After fork only async-signal-safe calls run.
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const std::string &arg : args)
        argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);
    sigset_t noSignals;
    sigemptyset(&noSignals);
    // reports carries the child's errno when it fails before exec. Its write end closes on a successful exec.
    int reports[2] = {-1, -1};
    if (pipe2(reports, O_CLOEXEC) != 0) {
        error = "Could not create a pipe for the generator (error " + std::to_string(errno) + ").";
        closeGeneratorFiles(files);
        return nullptr;
    }
    // Copies from descriptor 3 up, so the child's dup2 onto 0, 1 and 2 cannot overwrite one of them.
    const int input = fcntl(files.input, F_DUPFD_CLOEXEC, 3);
    const int output = fcntl(files.output, F_DUPFD_CLOEXEC, 3);
    const int copyError = errno;
    closeGeneratorFiles(files);
    if (input < 0 || output < 0) {
        if (input >= 0)
            close(input);
        if (output >= 0)
            close(output);
        close(reports[0]);
        close(reports[1]);
        error = "Could not prepare the generator's files (error " + std::to_string(copyError) + ").";
        return nullptr;
    }
    // The highest descriptor the child marks close-on-exec, up to 65536. 1024 is the usual soft limit when it is unknown.
    rlimit rl{1024, 1024};
    getrlimit(RLIMIT_NOFILE, &rl);
    const int limit = static_cast<int>(std::min<rlim_t>(rl.rlim_cur, 65536));
    const pid_t pid = fork();
    if (pid < 0) {
        const int forkError = errno;
        close(input);
        close(output);
        close(reports[0]);
        close(reports[1]);
        error = "Could not start the generator (error " + std::to_string(forkError) + ").";
        return nullptr;
    }
    if (pid == 0) {
        // The child. Until exec only async-signal-safe calls run, and a failure is reported through reports.
        // setpriority is not on POSIX's list, but in glibc and musl it is a plain system call with no lock.
        setpriority(PRIO_PROCESS, 0, 10);
        int reason = 0;
        if (setsid() < 0) {
            reason = errno;
        } else if (dup2(input, 0) < 0 || dup2(output, 1) < 0 || dup2(output, 2) < 0) {
            reason = errno;
        } else if (chdir(workDir.c_str()) != 0) {
            reason = errno;
        } else {
            closeOnExecAboveStderr(limit);
            sigprocmask(SIG_SETMASK, &noSignals, nullptr);
            execve(argv[0], argv.data(), environ);
            reason = errno;
        }
        const ssize_t reported = write(reports[1], &reason, sizeof reason);
        (void)reported;
        _exit(127);
    }
    close(input);
    close(output);
    close(reports[1]);
    int reason = 0;
    ssize_t got = 0;
    do {
        got = read(reports[0], &reason, sizeof reason);
    } while (got < 0 && errno == EINTR);
    close(reports[0]);
    if (got == 0)
        return processHandle(pid); // the pipe closed at exec: the generator runs
    if (got != static_cast<ssize_t>(sizeof reason))
        reason = EIO;
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
    }
    error = "Could not start the generator (error " + std::to_string(reason) + ": " + std::strerror(reason) + ").";
    return nullptr;
#else
    (void)args;
    (void)workDir;
    (void)files;
    error = "The HD art generator runs on Windows and Linux only.";
    return nullptr;
#endif
}

// True once the process has exited. Its handle is then closed, and code holds its exit code.
bool processExited(void *process, uint32_t &code) {
#if defined(_WIN32)
    HANDLE handle = static_cast<HANDLE>(process);
    if (WaitForSingleObject(handle, 0) != WAIT_OBJECT_0)
        return false;
    DWORD exitCode = 0;
    GetExitCodeProcess(handle, &exitCode);
    CloseHandle(handle);
    code = static_cast<uint32_t>(exitCode);
    return true;
#elif defined(__linux__)
    int status = 0;
    pid_t done = 0;
    do {
        done = waitpid(processPid(process), &status, WNOHANG);
    } while (done < 0 && errno == EINTR);
    if (done == 0)
        return false;
    if (done < 0)
        code = 1; // gone without a status: an error, as a generator that exits with 1
    else if (WIFEXITED(status))
        code = static_cast<uint32_t>(WEXITSTATUS(status));
    else
        code = 128 + static_cast<uint32_t>(WTERMSIG(status)); // ended by a signal, as a shell reports it
    return true;
#else
    (void)process;
    (void)code;
    return false;
#endif
}

// Closing the handle does not stop the process. On Linux the child is kept until it exits, so it is reaped then.
void closeProcess(void *process) {
#if defined(_WIN32)
    if (process)
        CloseHandle(static_cast<HANDLE>(process));
#elif defined(__linux__)
    abandonProcess(process);
#else
    (void)process;
#endif
}

#if defined(_WIN32)
// The image file of a process. False when Windows does not say.
bool imageOf(HANDLE process, std::filesystem::path &image) {
    std::vector<wchar_t> buffer(32768);
    DWORD size = static_cast<DWORD>(buffer.size());
    if (!QueryFullProcessImageNameW(process, 0, buffer.data(), &size))
        return false;
    image = std::filesystem::path(std::wstring(buffer.data(), size));
    return true;
}

// True for a file named python.exe or pythonw.exe, whatever its folder. A python started through a launcher
// or a virtual environment may run as a child process, which is then the one with the id in the status.
bool isPythonImage(const std::filesystem::path &image) {
    std::wstring name = image.filename().wstring();
    for (wchar_t &c : name)
        c = static_cast<wchar_t>(std::towlower(c));
    return name == L"python.exe" || name == L"pythonw.exe";
}

// The status and the time it was written, both taken from one handle: a status replaced by a rename cannot pair
// the text of one file with the date of another.
bool readStatusAndTime(const std::filesystem::path &file, Status &status, FILETIME &written) {
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    std::string text(16384, '\0'); // a status is a few hundred bytes
    DWORD size = 0, got = 0;
    BOOL ok = TRUE;
    do {
        ok = ReadFile(handle, text.data() + size, static_cast<DWORD>(text.size()) - size, &got, nullptr);
        size += ok ? got : 0;
    } while (ok && got > 0 && size < text.size());
    ok = ok && GetFileTime(handle, nullptr, nullptr, &written);
    CloseHandle(handle);
    if (!ok)
        return false;
    text.resize(size);
    status = parseStatus(text);
    return true;
}

// True when the process began no later than `written`. The generator that wrote a status began before it, so a
// process that took the same id after the generator ended does not pass.
bool startedNoLaterThan(HANDLE process, const FILETIME &written) {
    FILETIME started{}, exited{}, kernel{}, user{};
    return GetProcessTimes(process, &started, &exited, &kernel, &user) && CompareFileTime(&started, &written) <= 0;
}
#endif
} // namespace

// The key=value lines of a text. The first '=' splits a line, lines starting with '#' or ';' are
// comments, and a UTF-8 byte order mark at the start is skipped.
std::vector<std::pair<std::string, std::string>> keyValues(const std::string &text) {
    std::vector<std::pair<std::string, std::string>> pairs;
    size_t start = (text.compare(0, 3, "\xEF\xBB\xBF") == 0) ? 3 : 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = trim(text.substr(start, end - start));
        start = end + 1;
        if (line.empty() || line[0] == '#' || line[0] == ';')
            continue;
        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        pairs.emplace_back(trim(line.substr(0, equals)), trim(line.substr(equals + 1)));
    }
    return pairs;
}

// Leaves `out` as it was when the text is not a whole number.
bool parseNumber(const std::string &text, uint64_t &out) {
    if (text.empty())
        return false;
    uint64_t value = 0;
    const char *last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), last, value);
    if (ec != std::errc() || ptr != last)
        return false;
    out = value;
    return true;
}

std::filesystem::path pathFromUtf8(const std::string &text) {
#if defined(_WIN32)
    return std::filesystem::path(utf8ToWide(text));
#else
    return std::filesystem::path(text);
#endif
}

std::string pathToUtf8(const std::filesystem::path &path) {
#if defined(_WIN32)
    return wideToUtf8(path.wstring());
#else
    return path.string();
#endif
}

uint64_t countPackImages(const std::string &packageDir) {
    namespace fs = std::filesystem;
    uint64_t count = 0;
    if (packageDir.empty())
        return count;
    std::error_code error;
    for (fs::directory_iterator group(pathFromUtf8(packageDir), error); !error && group != fs::directory_iterator();
         group.increment(error)) {
        std::error_code inner;
        const std::string groupName = pathToUtf8(group->path().filename());
        if (groupName.empty() || groupName.front() == '_' || !group->is_directory(inner))
            continue;
        for (fs::directory_iterator file(group->path(), inner); !inner && file != fs::directory_iterator();
             file.increment(inner)) {
            const std::string name = pathToUtf8(file->path().filename());
            std::error_code entry;
            if (name.size() == 20u && name.find_first_not_of("0123456789abcdef") == 16u &&
                name.compare(16u, 4u, ".png") == 0 && file->is_regular_file(entry))
                ++count;
        }
    }
    return count;
}

bool packageBusy(const std::string &packageDir) {
    if (packageDir.empty())
        return false;
    return lockHeld(absoluteOf(packageDir) / kWorkFolder / kLockFile);
}

Tools locateTools(const std::string &settingsPath, const std::string &envPath) {
    Tools tools;
    std::filesystem::path file;
    std::error_code ec;
    if (!envPath.empty()) {
        file = absoluteOf(envPath);
        if (std::filesystem::is_directory(file, ec))
            file /= kToolsFile;
    } else if (!settingsPath.empty()) {
        file = absoluteOf(settingsPath).parent_path() / kToolsFile;
    }
    std::string text;
    if (file.empty() || !readFile(file, text))
        return tools;
    tools.found = true;
    tools.file = pathToUtf8(file);
    const std::filesystem::path base = file.parent_path();
    for (const auto &[key, value] : keyValues(text)) {
        if (key == "python")
            tools.python = resolvePath(base, value);
        else if (key == "script")
            tools.script = resolvePath(base, value);
        else if (key == "upscaler")
            tools.upscaler = resolvePath(base, value);
        else if (key == "models")
            tools.models = resolvePath(base, value);
        else if (key == "version")
            tools.version = value;
        else if (key == "movies_script")
            tools.moviesScript = resolvePath(base, value);
        else if (key == "ffmpeg")
            tools.ffmpeg = resolvePath(base, value);
        else if (key == "movie_cleaner")
            tools.cleaner = resolvePath(base, value);
    }
    return tools;
}

namespace {
// The parts of one job that a file must hold, as the message names them. The first missing one is the problem.
struct Part {
    const char *name;
    const std::string *path;
    bool folder;
};

// The same check for every part: a path that is empty or is not there is a problem.
[[maybe_unused]] std::string partsProblem(const Part *parts, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        std::error_code ec;
        const std::filesystem::path path = pathFromUtf8(*parts[i].path);
        const bool usable = !parts[i].path->empty() && (parts[i].folder ? std::filesystem::is_directory(path, ec)
                                                                        : std::filesystem::is_regular_file(path, ec));
        if (!usable)
            return std::string("hdart-tools.txt does not give a usable ") + parts[i].name + ": " + *parts[i].path;
    }
    return std::string();
}

#if defined(_WIN32)
// The movies run on Windows with an AVX2 processor, and need their own tools besides the art's parts.
std::string moviesProblem(const Tools &tools) {
    if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE))
        return "Making HD movies needs a processor with AVX2.";
    if (!tools.found)
        return "hdart-tools.txt was not found beside settings.ini, and DQ8_HDART_TOOLS names none.";
    // The movie tools are written only by a build that made them, so a missing key or file means no build yet.
    for (const std::string *tool : {&tools.ffmpeg, &tools.cleaner}) {
        std::error_code ec;
        if (tool->empty() || !std::filesystem::is_regular_file(pathFromUtf8(*tool), ec))
            return "The movie tools are not built yet. Build the game again in the launcher.";
    }
    const Part parts[] = {{"python", &tools.python, false},
                          {"movies_script", &tools.moviesScript, false},
                          {"upscaler", &tools.upscaler, false},
                          {"models", &tools.models, true}};
    const std::string problem = partsProblem(parts, std::size(parts));
    if (!problem.empty())
        return problem;
    // The movie model is not named by the tools file: its two files sit in the models folder.
    for (const char *file : {"realesr-animevideov3-x3.param", "realesr-animevideov3-x3.bin"}) {
        const std::string path = pathToUtf8(pathFromUtf8(tools.models) / file);
        const Part model{"models", &path, false};
        const std::string modelProblem = partsProblem(&model, 1);
        if (!modelProblem.empty())
            return modelProblem;
    }
    return std::string();
}
#endif
} // namespace

std::string toolsProblem(const Tools &tools, JobKind kind) {
    if (kind == JobKind::Movies) {
#if defined(_WIN32)
        return moviesProblem(tools);
#else
        (void)tools;
        return "Making HD movies is not available on this system yet.";
#endif
    }
#if !defined(_WIN32) && !defined(__linux__)
    (void)tools;
    return "The HD art generator runs on Windows and Linux only.";
#else
    if (!tools.found)
        return "hdart-tools.txt was not found beside settings.ini, and DQ8_HDART_TOOLS names none.";
    const Part parts[] = {{"python", &tools.python, false},
                          {"script", &tools.script, false},
                          {"upscaler", &tools.upscaler, false},
                          {"models", &tools.models, true}};
    return partsProblem(parts, std::size(parts));
#endif
}

std::string executableProblem(const std::string &path) {
#if defined(__linux__)
    std::error_code ec;
    if (!std::filesystem::is_regular_file(pathFromUtf8(path), ec))
        return "The generator's python is missing: " + path;
    if (access(path.c_str(), X_OK) != 0)
        return "The generator's python is not executable (no execute permission): " + path;
    return std::string();
#elif !defined(_WIN32)
    (void)path;
    return "The HD art generator runs on Windows and Linux only.";
#else
    DWORD type = 0;
    if (!GetBinaryTypeW(utf8ToWide(path).c_str(), &type)) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return "The generator's python is missing: " + path;
        return "The generator's python is damaged or is not a Windows program (error " + std::to_string(code) +
               "): " + path;
    }
    if (type == SCS_32BIT_BINARY || type == SCS_64BIT_BINARY)
        return std::string();
    return "The generator's python is a 16-bit or DOS program, not a Windows one: " + path;
#endif
}

std::vector<std::string> generatorArguments(const Tools &tools, const std::string &dataDir,
                                            const std::string &packageDir, uint64_t id) {
    return {tools.python, "-I",     "-X",          "utf8",    tools.script,  "--dados",
            dataDir,      "--saida", packageDir,   "--upscaler", tools.upscaler, "--modelos",
            tools.models, "--id",    std::to_string(id)};
}

std::vector<std::string> movieArguments(const Tools &tools, const std::string &dataDir, const std::string &moviesDir,
                                        const MovieRun &run, uint64_t id) {
    std::string films;
    for (const auto &[rel, frames] : run.movies) {
        if (!films.empty())
            films += ',';
        films += rel + "=" + std::to_string(frames);
    }
    return {tools.python,
            "-I",
            "-X",
            "utf8",
            tools.moviesScript,
            "--dados",
            dataDir,
            "--saida",
            moviesDir,
            "--filmes",
            films,
            "--ms-quadro",
            std::to_string(run.msPerFrame),
            "--bytes-quadro",
            std::to_string(run.bytesPerFrame),
            "--upscaler",
            tools.upscaler,
            "--modelos",
            tools.models,
            "--ffmpeg",
            tools.ffmpeg,
            "--limpador",
            tools.cleaner,
            "--id",
            std::to_string(id)};
}

std::string commandLine(const std::vector<std::string> &args) {
    std::string line;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0)
            line += ' ';
        line += quoteArgument(args[i]);
    }
    return line;
}

std::string manualStopHint(JobKind kind) {
    const char *kept = kind == JobKind::Movies ? "the movies already made are kept."
                                               : "the images already made are kept.";
#if defined(_WIN32)
    return std::string(" To stop it by hand, end python.exe in Task Manager; ") + kept;
#else
    return std::string(" To stop it by hand, end both its python and its realesrgan-ncnn-vulkan processes ") +
           "(for example in your system monitor); " + kept;
#endif
}

bool isWorking(State state) {
    return state == State::Starting || state == State::Running || state == State::Cancelling;
}

Status parseStatus(const std::string &text) {
    Status status;
    for (const auto &[key, value] : keyValues(text)) {
        if (key == "state") {
            State state = State::None;
            if (parseState(value, state)) {
                status.state = state;
                status.hasState = true;
            }
        } else if (key == "version") {
            status.version = value;
        } else if (key == "id") {
            parseNumber(value, status.id);
        } else if (key == "stage") {
            status.stage = value;
        } else if (key == "stage_index") {
            parseNumber(value, status.stageIndex);
        } else if (key == "stage_count") {
            parseNumber(value, status.stageCount);
        } else if (key == "done") {
            parseNumber(value, status.done);
        } else if (key == "total") {
            parseNumber(value, status.total);
        } else if (key == "units_done") {
            parseNumber(value, status.unitsDone);
        } else if (key == "units_total") {
            parseNumber(value, status.unitsTotal);
        } else if (key == "elapsed_ms") {
            parseNumber(value, status.elapsedMs);
        } else if (key == "eta_ms") {
            if (parseNumber(value, status.etaMs))
                status.hasEta = true;
        } else if (key == "beat") {
            parseNumber(value, status.beat);
        } else if (key == "pid") {
            parseNumber(value, status.pid);
        } else if (key == "recipe") {
            parseNumber(value, status.recipe);
        } else if (key == "failed") {
            parseNumber(value, status.failed);
        } else if (key == "error") {
            status.error = value;
        } else if (key == "movie") {
            status.movies.current = value;
        } else if (key == "movie_frame") {
            parseNumber(value, status.movies.frame);
        } else if (key == "movie_frames") {
            parseNumber(value, status.movies.frames);
        } else if (key == "movie_eta_ms") {
            parseNumber(value, status.movies.etaMs);
        } else if (key == "ms_per_frame") {
            parseNumber(value, status.movies.msPerFrame);
        } else if (key == "movies") {
            status.movies.selected = splitList(value);
        } else if (key == "movies_made") {
            status.movies.made = splitList(value);
        } else if (key == "movies_failed") {
            status.movies.failed = splitList(value);
        } else if (key == "disk_used") {
            parseNumber(value, status.movies.diskUsed);
        } else if (key == "disk_total") {
            parseNumber(value, status.movies.diskTotal);
        } else if (key == "stop") {
            status.movies.diskStop = value == "disk";
        } else if (key == "disk_free") {
            parseNumber(value, status.movies.diskFree);
        } else if (key == "disk_needed") {
            parseNumber(value, status.movies.diskNeeded);
        }
    }
    return status;
}

void Heartbeat::observe(uint64_t beat, uint64_t nowMs) {
    if (!seen_ || beat != beat_) {
        seen_ = true;
        beat_ = beat;
        changedAt_ = nowMs;
    }
}

bool Heartbeat::stalled(uint64_t nowMs) const {
    return seen_ && nowMs >= changedAt_ && nowMs - changedAt_ >= kStallMs;
}

Snapshot makeSnapshot(const Status &status, const Heartbeat &heartbeat, uint64_t nowMs, uint64_t recipe) {
    Snapshot shown;
    shown.state = status.state;
    shown.interrupted = isWorking(status.state) && heartbeat.stalled(nowMs);
    shown.outdated = status.state == State::Done && status.recipe < recipe;
    shown.movies = status.movies;
    shown.id = status.id;
    shown.stage = status.stage;
    shown.stageIndex = status.stageIndex;
    shown.stageCount = status.stageCount;
    if (status.unitsTotal > 0)
        shown.percent = status.unitsDone >= status.unitsTotal
                            ? 100
                            : static_cast<int>(status.unitsDone * 100 / status.unitsTotal);
    if (status.total > 0)
        shown.detail = std::to_string(status.done) + "/" + std::to_string(status.total);
    shown.hasEta = status.hasEta;
    shown.etaMs = status.etaMs;
    shown.elapsedMs = status.elapsedMs;
    shown.failed = status.failed;
    shown.error = status.error;
    return shown;
}

HdArtJob::HdArtJob(const std::string &settingsPath, JobKind kind)
    : tools_(locateTools(settingsPath, environmentTools())), kind_(kind), problem_(toolsProblem(tools_, kind)) {
    reader_ = std::thread([this] { watch(); });
}

HdArtJob::~HdArtJob() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (reader_.joinable())
        reader_.join();
    closeProcess(process_); // the generator, if this process started it, carries on
    process_ = nullptr;
}

bool HdArtJob::start(const std::string &dataDir, const std::string &packageDir, std::string &error) {
    if (kind_ != JobKind::Art) {
        error = "This client does not make HD art.";
        return false;
    }
    if (!available()) {
        error = problem_;
        return false;
    }
    if (dataDir.empty() || packageDir.empty()) {
        error = "The game data folder and the package folder are both needed.";
        return false;
    }
    // Relative folders are made absolute here: the generator runs in the work folder, and the watch
    // may later be asked from another folder.
    const std::filesystem::path data = absoluteOf(dataDir);
    const std::filesystem::path package = absoluteOf(packageDir);
    std::error_code ec;
    if (!std::filesystem::is_directory(data, ec)) {
        error = "The game data folder is missing: " + pathToUtf8(data);
        return false;
    }
    const uint64_t id = newId();
    return launch(package, generatorArguments(tools_, pathToUtf8(data), pathToUtf8(package), id), id, error);
}

bool HdArtJob::startMovies(const std::string &dataDir, const std::string &moviesDir, const MovieRun &run,
                           std::string &error) {
    if (kind_ != JobKind::Movies) {
        error = "This client does not make HD movies.";
        return false;
    }
    if (!available()) {
        error = problem_;
        return false;
    }
    if (dataDir.empty() || moviesDir.empty()) {
        error = "The game data folder and the movies folder are both needed.";
        return false;
    }
    if (run.movies.empty()) {
        error = "No movie is selected.";
        return false;
    }
    if (run.msPerFrame == 0 || run.bytesPerFrame == 0) {
        error = "The pace and the size of a frame are needed.";
        return false;
    }
    const std::filesystem::path data = absoluteOf(dataDir);
    const std::filesystem::path movies = absoluteOf(moviesDir);
    std::error_code ec;
    if (!std::filesystem::is_directory(data, ec)) {
        error = "The game data folder is missing: " + pathToUtf8(data);
        return false;
    }
    const uint64_t id = newId();
    return launch(movies, movieArguments(tools_, pathToUtf8(data), pathToUtf8(movies), run, id), id, error);
}

bool HdArtJob::launch(const std::filesystem::path &package, const std::vector<std::string> &args, uint64_t id,
                      std::string &error) {
    const std::filesystem::path work = package / kWorkFolder;
    std::error_code ec;
    std::filesystem::create_directories(work, ec);
    if (ec) {
        error = "Could not create " + pathToUtf8(work) + ": " + ec.message();
        return false;
    }
    const std::string workUtf8 = pathToUtf8(work);
    const uint64_t now = clockMs();
    reapAbandoned();

    // A job this process already follows, and that is alive, is not started again.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (workUtf8 == work_ && (process_ || snapshot_.alive))
            return true;
    }
    // A generator that holds the folder's lock is working: it is followed, not duplicated.
    if (lockHeld(work / kLockFile)) {
        Status starting;
        starting.hasState = true;
        starting.state = State::Starting;
        follow(workUtf8, starting, now);
        return true;
    }
    // Otherwise the log is opened before anything is removed. A generator started a moment ago holds
    // it, and is followed instead.
    GeneratorFiles files;
    switch (openGeneratorFiles(pathToUtf8(work / kLogFile), files, error)) {
    case LogOpen::Busy: {
        Status starting;
        starting.hasState = true;
        starting.state = State::Starting;
        follow(workUtf8, starting, now);
        return true;
    }
    case LogOpen::Failed:
        return false;
    case LogOpen::Opened:
        break;
    }

    // Nothing is working: clear what the last job left, then start a new one.
    std::filesystem::remove(work / kStatusFile, ec);
    std::filesystem::remove(work / kCancelFile, ec);
    void *process = launchGenerator(args, workUtf8, files, error);
    if (!process)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    closeProcess(process_);
    process_ = process;
    ownId_ = id;
    exitError_.clear();
    cancelWanted_ = false;
    stopForced_ = false;
    work_ = workUtf8;
    ++generation_;
    last_ = Status();
    last_.hasState = true;
    last_.state = State::Starting;
    last_.id = id;
    heartbeat_ = Heartbeat();
    heartbeat_.observe(0, now);
    snapshot_ = makeSnapshot(last_, heartbeat_, now, recipe());
    return true;
}

void HdArtJob::watchPackage(const std::string &packageDir) {
    if (packageDir.empty())
        return;
    const std::string folder = pathToUtf8(absoluteOf(packageDir) / kWorkFolder);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (folder == work_)
            return;
    }
    const uint64_t now = clockMs();
    Status first;
    const bool read = readStatus(pathFromUtf8(folder), first);
    follow(folder, read && first.hasState ? first : Status(), now);
}

void HdArtJob::follow(const std::string &folder, const Status &first, uint64_t now) {
    std::lock_guard<std::mutex> lock(mutex_);
    closeProcess(process_); // a generator this process started, if any, carries on unwatched
    process_ = nullptr;
    ownId_ = 0;
    cancelWanted_ = false;
    stopForced_ = false;
    exitError_.clear();
    work_ = folder;
    ++generation_;
    last_ = first;
    heartbeat_ = Heartbeat();
    heartbeat_.observe(first.beat, now);
    snapshot_ = makeSnapshot(last_, heartbeat_, now, recipe());
}

bool HdArtJob::cancel() {
    std::string folder;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!isWorking(snapshot_.state))
            return false;
        folder = work_;
        cancelWanted_ = true;
    }
    if (folder.empty())
        return false;
    return writeCancelRequest(pathFromUtf8(folder));
}

bool HdArtJob::forceStop(std::string &error) {
#if !defined(_WIN32) && !defined(__linux__)
    error = "The HD art generator runs on Windows and Linux only.";
    return false;
#elif defined(__linux__)
    // The job as the client shows it, read under the lock. Nothing is ended unless it is still this job.
    std::string folder;
    Status last;
    uint64_t generation = 0;
    bool stalled = false;
    // This client's own generator, while its child is unreaped. With no pid in its status yet, it is ended
    // without the lock check, as on Windows.
    pid_t ownPid = 0;
    bool silentOwn = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        folder = work_;
        last = last_;
        generation = generation_;
        stalled = heartbeat_.stalled(clockMs());
        if (process_) {
            ownPid = processPid(process_);
            silentOwn = last_.pid == 0 && ownId_ != 0 && last_.id == ownId_;
        }
    }
    const std::string byHand = manualStopHint(kind_);
    if (folder.empty() || !isWorking(last.state)) {
        error = "No job is working, so there is nothing to stop.";
        return false;
    }
    if (!stalled) {
        error = "The generator is still reporting, so it is left running.";
        return false;
    }
    const std::filesystem::path work = pathFromUtf8(folder);
    pid_t pid = ownPid;
    if (!silentOwn) {
        if (!lockHeld(work / kLockFile)) {
            error = "The generator is not running: its lock is free.";
            return false;
        }
        if (last.pid == 0 || last.pid > 0x7FFFFFFFu) {
            error = "The generator does not say which process it is." + byHand;
            return false;
        }
        pid = static_cast<pid_t>(last.pid);
        // Ended only when it is confirmed: this client's own generator, or one whose command line is this job's.
        const std::string &script = kind_ == JobKind::Movies ? tools_.moviesScript : tools_.script;
        if (pid != ownPid && !isGeneratorCommand(pid, script, last.id)) {
            error = "Process " + std::to_string(pid) + " is not the generator's python, so it is left running.";
            return false;
        }
    }
    // The reading above may be a second old. The status is read again, and it must still be the one that
    // stalled: the same job, process and beat, in a working state.
    Status fresh;
    if (readStatus(work, fresh)) {
        if (!fresh.hasState || !isWorking(fresh.state) || fresh.id != last.id || fresh.pid != last.pid) {
            error = "The job changed while it was being stopped, so it is left running.";
            return false;
        }
        if (fresh.beat != last.beat) {
            error = "The generator is still reporting, so it is left running.";
            return false;
        }
    } else if (!silentOwn) {
        error = "The generator's status could not be read, so it is left running." + byHand;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // The reader thread reaps this client's child under this lock. When the target is that child, it must still
        // be the process held, or its pid may already belong to another process.
        const bool ownTarget = ownPid != 0 && pid == ownPid;
        const bool sameProcess = !ownTarget || (process_ && processPid(process_) == ownPid);
        if (generation != generation_ || last_.id != last.id || last_.pid != last.pid || last_.beat != last.beat ||
            !sameProcess) {
            error = "The job changed while it was being stopped, so it is left running.";
            return false;
        }
        const int failure = endGenerator(pid);
        if (failure != 0) {
            error = "Could not end process " + std::to_string(pid) + " (error " + std::to_string(failure) + ")." +
                    byHand;
            return false;
        }
        stopForced_ = true;
    }
    // The process ends at once; waiting here means the lock is free when this returns.
    waitUntilUnlocked(work / kLockFile, 3000);
    return true;
#else
    // The job as the client shows it, read under the lock. Nothing is ended unless it is still this job.
    std::string folder;
    Status last;
    uint64_t generation = 0;
    bool stalled = false;
    DWORD ownPid = 0;
    std::unique_ptr<void, decltype(&CloseHandle)> target(nullptr, &CloseHandle);
    // This client's own generator, hung before its status named a process: its handle is all that is needed.
    bool silentOwn = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        folder = work_;
        last = last_;
        generation = generation_;
        stalled = heartbeat_.stalled(clockMs());
        if (process_) {
            ownPid = GetProcessId(static_cast<HANDLE>(process_));
            HANDLE copy = nullptr;
            // Copied under the lock: the reader thread closes process_ when the generator exits.
            if (last_.pid == 0 && ownId_ != 0 && last_.id == ownId_ &&
                DuplicateHandle(GetCurrentProcess(), static_cast<HANDLE>(process_), GetCurrentProcess(), &copy, 0,
                                FALSE, DUPLICATE_SAME_ACCESS)) {
                target.reset(copy);
                silentOwn = true;
            }
        }
    }
    const std::string byHand = manualStopHint(kind_);
    if (folder.empty() || !isWorking(last.state)) {
        error = "No job is working, so there is nothing to stop.";
        return false;
    }
    if (!stalled) {
        error = "The generator is still reporting, so it is left running.";
        return false;
    }
    const std::filesystem::path work = pathFromUtf8(folder);
    DWORD pid = ownPid;
    if (!silentOwn) {
        if (!lockHeld(work / kLockFile)) {
            error = "The generator is not running: its lock is free.";
            return false;
        }
        if (last.pid == 0 || last.pid > 0xFFFFFFFFu) {
            error = "The generator does not say which process it is." + byHand;
            return false;
        }
        pid = static_cast<DWORD>(last.pid);
        target.reset(OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
        if (!target) {
            error = "Could not open process " + std::to_string(pid) + " (error " + std::to_string(GetLastError()) +
                    ")." + byHand;
            return false;
        }
        // Ended only when it is confirmed: this client's own generator, the configured python, or a python.exe
        // or pythonw.exe.
        std::filesystem::path image;
        bool confirmed = pid == ownPid;
        if (!confirmed && imageOf(target.get(), image)) {
            std::error_code ec;
            confirmed =
                std::filesystem::equivalent(image, pathFromUtf8(tools_.python), ec) || isPythonImage(image);
        }
        if (!confirmed) {
            error = "Process " + std::to_string(pid) + " is not the generator's python, so it is left running.";
            return false;
        }
    }
    // The reading above may be a second old. The status is read again, and it must still be the one that
    // stalled: the same job, process and beat, in a working state.
    Status fresh;
    FILETIME written{};
    const bool read = readStatusAndTime(work / kStatusFile, fresh, written);
    if (read) {
        if (!fresh.hasState || !isWorking(fresh.state) || fresh.id != last.id || fresh.pid != last.pid) {
            error = "The job changed while it was being stopped, so it is left running.";
            return false;
        }
        if (fresh.beat != last.beat) {
            error = "The generator is still reporting, so it is left running.";
            return false;
        }
    } else if (!silentOwn) {
        error = "The generator's status could not be read, so it is left running." + byHand;
        return false;
    }
    // The process must have begun before that same status was written.
    if (!silentOwn && !startedNoLaterThan(target.get(), written)) {
        error = "Process " + std::to_string(pid) + " began after the generator's last status, so it is left running.";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // The job must still be the one checked: a job started or changed meanwhile is left running.
        if (generation != generation_ || last_.id != last.id || last_.pid != last.pid || last_.beat != last.beat) {
            error = "The job changed while it was being stopped, so it is left running.";
            return false;
        }
        stopForced_ = true;
    }
    if (!TerminateProcess(target.get(), 1)) {
        const DWORD code = GetLastError();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopForced_ = false;
        }
        error = "Windows did not end process " + std::to_string(pid) + " (error " + std::to_string(code) + ")." + byHand;
        return false;
    }
    // The process ends at once; waiting here means the lock is free when this returns.
    WaitForSingleObject(target.get(), 3000);
    return true;
#endif
}

Snapshot HdArtJob::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

// The reader thread: once a second it works out what to show. The disk is read without the lock, so
// snapshot() never waits for it. A reading is dropped when the watched folder changed while it was
// made.
void HdArtJob::watch() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        reapAbandoned();
        const std::string folder = work_;
        if (!folder.empty()) {
            const uint64_t generation = generation_;
            // This process's generator is checked for an exit first: a status read after the exit is
            // the last one it wrote.
            uint32_t code = 0;
            if (process_ && processExited(process_, code)) {
                process_ = nullptr;
                // An exit that forceStop() caused is not an error: the job is interrupted, and Continue
                // resumes it.
                if (code != 0 && code != kAlreadyRunning && !stopForced_)
                    exitError_ = "The generator stopped with code " + std::to_string(code) + ". See " +
                                 kLogFile + ".";
            }
            const bool owned = process_ != nullptr;
            const bool wantCancel = cancelWanted_ && isWorking(last_.state) && last_.state != State::Cancelling;
            lock.unlock();

            const std::filesystem::path work = pathFromUtf8(folder);
            std::error_code ec;
            // A request still wanted is written again while its file is missing.
            if (wantCancel && !std::filesystem::exists(work / kCancelFile, ec))
                writeCancelRequest(work);
            Status status;
            bool read = readStatus(work, status);
            // Without a generator of this process, the lock tells whether another one runs. A status that
            // shows working with a free lock is read again: the generator that wrote it has ended, so the
            // second reading is its final one.
            bool held = false;
            if (!owned) {
                held = lockHeld(work / kLockFile);
                if (read && isWorking(status.state) && !held)
                    read = readStatus(work, status);
            }
            lock.lock();
            if (stop_)
                break;
            if (folder == work_ && generation == generation_) {
                const uint64_t now = clockMs();
                const bool alive = owned || held;
                const bool statusRead = read && status.hasState;
                // A generator that holds the lock is working, so a final status it has not replaced yet is stale.
                const bool statusUsed = statusRead && !(held && !isWorking(status.state));
                if (statusUsed) {
                    // Another job took this one's place: its beat and a cancel asked of the old one are not its own.
                    if (last_.id != 0 && status.id != last_.id) {
                        heartbeat_ = Heartbeat();
                        cancelWanted_ = false;
                    }
                    last_ = status;
                    heartbeat_.observe(status.beat, now);
                } else if (alive && !isWorking(last_.state)) {
                    // A generator runs but has not written its status yet.
                    last_ = Status();
                    last_.hasState = true;
                    last_.state = State::Starting;
                    last_.id = ownId_;
                } else if (!alive && !isWorking(last_.state)) {
                    last_ = Status(); // no status and no generator: there is no job
                }
                // An exit error belongs to the generator this process started. Another job's status, or
                // another generator's lock, means it is no longer the one shown.
                if (!exitError_.empty() && ((statusRead && status.id != ownId_) || held))
                    exitError_.clear();

                Snapshot next = makeSnapshot(last_, heartbeat_, now, recipe());
                next.alive = alive;
                // A job shown as working, with no generator behind it, is gone: it need not wait out the stall.
                if (isWorking(next.state) && !alive && statusRead)
                    next.interrupted = true;
                if (!exitError_.empty() && next.state != State::Done && next.state != State::Cancelled) {
                    next.state = State::Error;
                    next.interrupted = false;
                    if (next.error.empty())
                        next.error = exitError_;
                }
                // A cancel is no longer wanted once the job is over, or once its generator is gone.
                if (!isWorking(last_.state) || (statusRead && !alive))
                    cancelWanted_ = false;
                snapshot_ = next;
            }
        }
        wake_.wait_for(lock, std::chrono::seconds(1), [this] { return stop_; });
    }
}

} // namespace dq8::hdart
