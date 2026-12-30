// Process CPU time and memory, read from the OS on each call. The runtime names
// its worker threads (ThreadNaming::SetCurrentThreadName), so the name tells
// which job a thread does: GameThread is the EE, VU1Stage is VU1, GSWorker is GS.
#include "diag/process_sampler.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#elif defined(__linux__)
#include <dirent.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <fstream>
#include <sstream>
#endif

namespace dq8::diag {
namespace {

constexpr const char *kEeThreadName = "GameThread";
constexpr const char *kVu1ThreadName = "VU1Stage";
constexpr const char *kGsThreadName = "GSWorker";

// 0 until rememberMainThread() runs. No OS hands out thread id 0 to a real thread.
std::atomic<uint64_t> g_mainThreadId{0};

// One thread of this process. seconds is negative when its CPU time cannot be read.
struct ThreadReading {
    uint64_t id = 0;
    std::string name;
    double seconds = -1;
};

// Everything the OS reports about this process in one read.
struct OsReading {
    double cpuSeconds = -1;
    uint64_t memoryBytes = 0;
    std::vector<ThreadReading> threads;
};

// Adds a readable thread's CPU time to a total that starts at "unreadable".
void addSeconds(double &total, double seconds) {
    total = total < 0 ? seconds : total + seconds;
}

#if defined(_WIN32)

using GetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);

uint64_t currentThreadId() {
    return static_cast<uint64_t>(::GetCurrentThreadId());
}

// FILETIME counts 100 ns ticks.
uint64_t fileTimeTicks(const FILETIME &time) {
    return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

double ticksToSeconds(uint64_t ticks) {
    return static_cast<double>(ticks) / 1e7;
}

std::string utf8FromWide(const wchar_t *text) {
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) {
        return {};
    }
    // The size includes the terminating NUL, which is written and then dropped.
    std::string out(static_cast<size_t>(size), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
    out.resize(static_cast<size_t>(size - 1));
    return out;
}

void readWindowsThread(DWORD threadId, GetThreadDescriptionFn describe, ThreadReading &reading) {
    HANDLE thread = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
    if (!thread) {
        return;
    }
    if (describe) {
        PWSTR description = nullptr;
        if (SUCCEEDED(describe(thread, &description)) && description) {
            reading.name = utf8FromWide(description);
        }
        if (description) {
            ::LocalFree(description);
        }
    }
    FILETIME created{}, exited{}, kernel{}, user{};
    if (::GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
        reading.seconds = ticksToSeconds(fileTimeTicks(kernel) + fileTimeTicks(user));
    }
    ::CloseHandle(thread);
}

OsReading readWindows() {
    OsReading reading;

    FILETIME created{}, exited{}, kernel{}, user{};
    if (::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        reading.cpuSeconds = ticksToSeconds(fileTimeTicks(kernel) + fileTimeTicks(user));
    }

    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof(counters);
    if (::K32GetProcessMemoryInfo(::GetCurrentProcess(), &counters, sizeof(counters))) {
        reading.memoryBytes = static_cast<uint64_t>(counters.WorkingSetSize);
    }

    // GetThreadDescription is Windows 10 1607 and later; older systems only lose the names.
    GetThreadDescriptionFn describe = nullptr;
    if (HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll")) {
        describe = reinterpret_cast<GetThreadDescriptionFn>(
            ::GetProcAddress(kernel32, "GetThreadDescription"));
    }

    HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return reading;
    }
    const DWORD processId = ::GetCurrentProcessId();
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (::Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != processId) {
                continue;
            }
            ThreadReading thread;
            thread.id = entry.th32ThreadID;
            readWindowsThread(entry.th32ThreadID, describe, thread);
            reading.threads.push_back(std::move(thread));
        } while (::Thread32Next(snapshot, &entry));
    }
    ::CloseHandle(snapshot);
    return reading;
}

OsReading readOs() {
    return readWindows();
}

#elif defined(__linux__)

uint64_t currentThreadId() {
    return static_cast<uint64_t>(::syscall(SYS_gettid));
}

// Whole file as text; empty when it cannot be opened (proc files are read the same way).
std::string readFile(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    if (in) {
        text << in.rdbuf();
    }
    return text.str();
}

std::string withoutTrailingNewline(std::string text) {
    while (!text.empty() && text.back() == '\n') {
        text.pop_back();
    }
    return text;
}

// Fields 14 (utime) and 15 (stime) of a /proc/<pid>/stat line, in clock ticks.
// The command name in field 2 can hold spaces and ')', so the fields are counted
// from the last ')'; the field right after it is field 3 (state).
bool statCpuSeconds(const std::string &stat, double ticksPerSecond, double &seconds) {
    if (!(ticksPerSecond > 0)) {
        return false;
    }
    const size_t close = stat.rfind(')');
    if (close == std::string::npos) {
        return false;
    }
    std::istringstream fields(stat.substr(close + 1));
    std::string token;
    uint64_t ticks = 0;
    for (int field = 3; field <= 15; ++field) {
        if (!(fields >> token)) {
            return false;
        }
        if (field == 14 || field == 15) {
            ticks += std::strtoull(token.c_str(), nullptr, 10);
        }
    }
    seconds = static_cast<double>(ticks) / ticksPerSecond;
    return true;
}

OsReading readLinux(double ticksPerSecond) {
    OsReading reading;

    double seconds = -1;
    if (statCpuSeconds(readFile("/proc/self/stat"), ticksPerSecond, seconds)) {
        reading.cpuSeconds = seconds;
    }

    // VmRSS is the resident set in kB.
    std::istringstream status(readFile("/proc/self/status"));
    for (std::string line; std::getline(status, line);) {
        if (line.compare(0, 6, "VmRSS:") == 0) {
            reading.memoryBytes = std::strtoull(line.c_str() + 6, nullptr, 10) * 1024ull;
            break;
        }
    }

    DIR *tasks = ::opendir("/proc/self/task");
    if (!tasks) {
        return reading;
    }
    for (const dirent *entry = ::readdir(tasks); entry != nullptr; entry = ::readdir(tasks)) {
        const std::string name = entry->d_name;
        const uint64_t id = std::strtoull(name.c_str(), nullptr, 10);
        if (id == 0) {
            continue;  // "." and ".."
        }
        const std::string base = "/proc/self/task/" + name + "/";
        ThreadReading thread;
        thread.id = id;
        thread.name = withoutTrailingNewline(readFile(base + "comm"));
        if (statCpuSeconds(readFile(base + "stat"), ticksPerSecond, seconds)) {
            thread.seconds = seconds;
        }
        reading.threads.push_back(std::move(thread));
    }
    ::closedir(tasks);
    return reading;
}

OsReading readOs() {
    return readLinux(static_cast<double>(::sysconf(_SC_CLK_TCK)));
}

#else

// Other systems: nothing can be read, so every value stays unreadable.
uint64_t currentThreadId() {
    return 0;
}

OsReading readOs() {
    return {};
}

#endif

}  // namespace

void rememberMainThread() {
    g_mainThreadId.store(currentThreadId(), std::memory_order_relaxed);
}

ProcessSample sampleProcess() {
    const OsReading os = readOs();

    ProcessSample sample;
    sample.cpuSeconds = os.cpuSeconds;
    sample.memoryBytes = os.memoryBytes;

    const uint64_t mainId = g_mainThreadId.load(std::memory_order_relaxed);
    for (const ThreadReading &thread : os.threads) {
        if (thread.seconds < 0) {
            continue;
        }
        if (thread.name == kEeThreadName) {
            addSeconds(sample.ee, thread.seconds);
        } else if (thread.name == kVu1ThreadName) {
            addSeconds(sample.vu1, thread.seconds);
        } else if (thread.name == kGsThreadName) {
            addSeconds(sample.gs, thread.seconds);
        }
        if (mainId != 0 && thread.id == mainId) {
            sample.main = thread.seconds;
        }
    }
    return sample;
}

}  // namespace dq8::diag
