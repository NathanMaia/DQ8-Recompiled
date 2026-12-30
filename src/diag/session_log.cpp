// The session log: one text file per run, written beside the game's own output.
// start() only spawns a monitor thread. The thread runs the system and drive
// probes, then writes a perf line every perfSeconds, plus hitches and slow disk
// reads as they are seen. Every line goes through redact() and ends with fflush.
#include "diag/session_log.h"

#include "diag/frame_meter.h"
#include "diag/redact.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <streambuf>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dq8::diag {
namespace {

using Clock = FrameMeter::Clock;

constexpr std::size_t kMaxLinesPerKind = 10;
constexpr std::size_t kKeptPerfLines = 60;
constexpr std::size_t kMaxPendingReads = 64;
constexpr double kSlowReadMs = 50.0;
constexpr std::size_t kMaxStreamLine = 8192;
constexpr double kShutdownWaitSeconds = 2.0;
constexpr double kMinimumTickSeconds = 0.01;

// Held by every write, so lines from the game, the monitor and std::cout do not
// interleave.
std::mutex &outputMutex() {
    static std::mutex mutex;
    return mutex;
}

// printf into a std::string.
std::string formatf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    va_list copy;
    va_copy(copy, args);
    const int size = std::vsnprintf(nullptr, 0, format, args);
    va_end(args);
    std::string text;
    if (size > 0) {
        text.resize(static_cast<std::size_t>(size) + 1);
        std::vsnprintf(text.data(), text.size(), format, copy);
        text.resize(static_cast<std::size_t>(size));
    }
    va_end(copy);
    return text;
}

std::string join(const std::vector<std::string> &parts) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            out += ", ";
        }
        out += parts[i];
    }
    return out;
}

std::string orUnknown(const std::string &text) {
    return text.empty() ? std::string(kUnknown) : text;
}

std::string gibText(uint64_t bytes) {
    if (bytes == 0) {
        return kUnknown;
    }
    return formatf("%.1f GiB", static_cast<double>(bytes) / 1073741824.0);
}

std::string countText(int count, const char *unit) {
    if (count <= 0) {
        return std::string(unit) + " " + kUnknown;
    }
    return formatf("%d %s", count, unit);
}

std::string dimensionText(int width, int height) {
    if (width <= 0 || height <= 0) {
        return kUnknown;
    }
    return formatf("%dx%d", width, height);
}

std::string limitText(uint64_t bytes) {
    if (bytes >= (uint64_t{1} << 20)) {
        return formatf("%llu MiB", static_cast<unsigned long long>(bytes >> 20));
    }
    return formatf("%llu bytes", static_cast<unsigned long long>(bytes));
}

std::string sizeText(uint64_t bytes) {
    if (bytes >= (uint64_t{1} << 20)) {
        return formatf("%.1f MiB", static_cast<double>(bytes) / 1048576.0);
    }
    if (bytes >= 1024) {
        return formatf("%.0f KiB", static_cast<double>(bytes) / 1024.0);
    }
    return formatf("%llu bytes", static_cast<unsigned long long>(bytes));
}

const char *driveKindName(DriveKind kind) {
    switch (kind) {
    case DriveKind::Ssd:
        return "SSD";
    case DriveKind::Hdd:
        return "HDD";
    case DriveKind::Network:
        return "network";
    case DriveKind::Unknown:
        break;
    }
    return kUnknown;
}


std::string localTimestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char buffer[32] = {};
    std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &local);
    return buffer;
}

double secondsBetween(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double>(to - from).count();
}

// Platform file helpers. The descriptor belongs to the caller's FILE.
int descriptorOf(FILE *file) {
#if defined(_WIN32)
    return _fileno(file);
#else
    return fileno(file);
#endif
}

bool validDescriptor(FILE *file) {
    if (file == nullptr) {
        return false;
    }
    const int fd = descriptorOf(file);
    if (fd < 0) {
        return false;
    }
#if defined(_WIN32)
    return _get_osfhandle(fd) != -1;
#else
    struct stat info {};
    return fstat(fd, &info) == 0;
#endif
}

bool isRegularFile(FILE *file) {
#if defined(_WIN32)
    const intptr_t raw = _get_osfhandle(descriptorOf(file));
    return raw != -1 && GetFileType(reinterpret_cast<HANDLE>(raw)) == FILE_TYPE_DISK;
#else
    struct stat info {};
    return fstat(descriptorOf(file), &info) == 0 && S_ISREG(info.st_mode);
#endif
}

// Size in bytes as the OS sees it, or -1 when unknown. The caller flushes first.
int64_t fileSize(FILE *file) {
#if defined(_WIN32)
    const intptr_t raw = _get_osfhandle(descriptorOf(file));
    if (raw == -1) {
        return -1;
    }
    LARGE_INTEGER size{};
    if (GetFileSizeEx(reinterpret_cast<HANDLE>(raw), &size) == 0) {
        return -1;
    }
    return static_cast<int64_t>(size.QuadPart);
#else
    struct stat info {};
    if (fstat(descriptorOf(file), &info) != 0) {
        return -1;
    }
    return static_cast<int64_t>(info.st_size);
#endif
}

bool truncateAt(FILE *file, int64_t position) {
#if defined(_WIN32)
    const intptr_t raw = _get_osfhandle(descriptorOf(file));
    if (raw == -1) {
        return false;
    }
    HANDLE handle = reinterpret_cast<HANDLE>(raw);
    LARGE_INTEGER where{};
    where.QuadPart = position;
    return SetFilePointerEx(handle, where, nullptr, FILE_BEGIN) != 0 && SetEndOfFile(handle) != 0;
#else
    const int fd = descriptorOf(file);
    return lseek(fd, static_cast<off_t>(position), SEEK_SET) >= 0 &&
           ftruncate(fd, static_cast<off_t>(position)) == 0;
#endif
}

// Writes one line: redacted, newline, one fwrite, then fflush.
void writeRedacted(FILE *file, const std::string &line) {
    std::string text = redact(line);
    text.push_back('\n');
    std::lock_guard<std::mutex> lock(outputMutex());
    std::fwrite(text.data(), 1, text.size(), file);
    std::fflush(file);
}

struct PendingRead {
    Clock::time_point at;
    uint64_t bytes;
    double milliseconds;
    bool blocking;
};

// Everything the monitor thread touches. It is shared by pointer, so a thread
// that outlives stop() still has valid state. Nothing is written once active is
// false, so a detached thread stays silent.
struct Shared {
    explicit Shared(Probes probeSet) : probes(std::move(probeSet)) {}

    Probes probes;
    Options options;
    FILE *out = nullptr;
    std::mutex mutex;
    std::condition_variable cv;

    bool started = false, active = false, stopRequested = false, threadDone = false;
    bool regular = false, headerEndKnown = false;
    int64_t initial = 0, storageEnd = 0, headerEnd = 0;
    // The renderer lines as written, and the file size after them. When the
    // header ends before them, a truncation drops them, so they are repeated.
    std::vector<std::string> rendererLines;
    int64_t rendererEnd = 0;
    Clock::time_point startTime{}, lastPerf{};

    int threads = 0;
    bool settingsKnown = false;
    std::string settings;
    bool frameCounterReady = true, paused = false;
    double speed = 1.0;
    std::function<PresentTimings()> presentTimings;
    PresentTimings prevPresent{};
    bool havePrevPresent = false;
    ProcessSample prevProcess{};

    uint64_t reads = 0, readBytes = 0;
    double slowestMs = 0.0;
    std::vector<PendingRead> pendingReads;
    uint64_t pendingDropped = 0;
    std::size_t hitchLines = 0, hitchSuppressed = 0, diskLines = 0, diskSuppressed = 0;
    std::deque<std::string> perfKept;
};

// Writes a line to the log file. Caller holds Shared::mutex.
void emit(Shared &s, const std::string &line) {
    if (s.out != nullptr) {
        writeRedacted(s.out, line);
    }
}

// "[diag +HH:MM:SS] " for an event at the given instant. Caller holds the mutex.
std::string stamp(const Shared &s, Clock::time_point at) {
    int64_t total = static_cast<int64_t>(secondsBetween(s.startTime, at));
    if (total < 0) {
        total = 0;
    }
    return formatf("[diag +%02lld:%02lld:%02lld] ", static_cast<long long>(total / 3600),
                   static_cast<long long>(total / 60 % 60), static_cast<long long>(total % 60));
}

void resetWindow(Shared &s) {
    s.reads = 0;
    s.readBytes = 0;
    s.slowestMs = 0.0;
    s.hitchLines = 0;
    s.hitchSuppressed = 0;
    s.diskLines = 0;
    s.diskSuppressed = 0;
}

// The file size that the limit keeps: the header, or only the lines written
// before the storage probes when the header itself is large (above a quarter
// of the limit). Set once: just before the first perf line, or at the first
// truncation when no perf line has been written yet.
void ensureHeaderEnd(Shared &s) {
    if (s.headerEndKnown || !s.regular) {
        return;
    }
    std::fflush(s.out);
    const int64_t size = fileSize(s.out);
    if (size < 0) {
        return;
    }
    s.headerEnd = size > static_cast<int64_t>(s.options.limitBytes / 4) ? s.storageEnd : size;
    s.headerEndKnown = true;
}

// When this session has written more than the limit, cuts the file back to the
// header, leaves a notice, repeats the renderer lines when they came after the
// header, then the current settings and the last perf lines.
void checkLimit(Shared &s) {
    if (!s.regular || s.options.limitBytes == 0) {
        return;
    }
    std::fflush(s.out);
    const int64_t size = fileSize(s.out);
    if (size < 0) {
        return;
    }
    if (size - s.initial <= static_cast<int64_t>(s.options.limitBytes)) {
        return;
    }
    ensureHeaderEnd(s);
    if (!s.headerEndKnown) {
        return;
    }
    if (!truncateAt(s.out, s.headerEnd)) {
        return;
    }
    std::fseek(s.out, static_cast<long>(s.headerEnd), SEEK_SET);
    emit(s, "[diag] log limit reached: older lines were discarded here");
    if (s.headerEnd < s.rendererEnd) {
        for (const std::string &line : s.rendererLines) {
            emit(s, line);
        }
    }
    if (s.settingsKnown) {
        emit(s, "[diag] settings: " + s.settings);
    }
    for (const std::string &line : s.perfKept) {
        emit(s, line);
    }
    std::fflush(s.out);
    s.initial = std::max<int64_t>(fileSize(s.out), 0);
}

// Share of one core, or "desconhecido" when a reading is missing.
bool readingDelta(double now, double before, double &used) {
    // Zero is a valid reading: a thread that has had no work yet.
    if (now < 0.0 || before < 0.0) {
        return false;
    }
    used = std::max(0.0, now - before);
    return true;
}

std::string shareText(double used, double elapsed) {
    return formatf("%.0f%%", used / elapsed * 100.0);
}

std::string threadText(const char *name, double now, double before, double elapsed, uint64_t frames) {
    double used = 0.0;
    if (elapsed <= 0.0 || !readingDelta(now, before, used)) {
        return formatf("%s %s", name, kUnknown);
    }
    if (frames == 0) {
        return formatf("%s %s", name, shareText(used, elapsed).c_str());
    }
    return formatf("%s %.1f ms %s", name, used * 1000.0 / static_cast<double>(frames),
                   shareText(used, elapsed).c_str());
}

// One perf line for the window that ends at now. Nothing is written while the
// game is paused without frames. The window is reset either way.
void writePerf(Shared &s, Clock::time_point now, const ProcessSample &proc,
               const PresentTimings *present) {
    const double elapsed = secondsBetween(s.lastPerf, now);
    s.lastPerf = now;
    const FrameMeter::Window window = frameMeter().take();
    const ProcessSample before = s.prevProcess;
    s.prevProcess = proc;

    std::string presentText = formatf("present %s, gpu wait %s, swapchain wait %s", kUnknown,
                                      kUnknown, kUnknown);
    if (present != nullptr) {
        if (s.havePrevPresent && present->frames > s.prevPresent.frames) {
            const double frames = static_cast<double>(present->frames - s.prevPresent.frames);
            presentText = formatf(
                "present %.1f ms, gpu wait %.1f ms, swapchain wait %.1f ms",
                static_cast<double>(present->displayNanos - s.prevPresent.displayNanos) / frames / 1e6,
                static_cast<double>(present->gpuWaitNanos - s.prevPresent.gpuWaitNanos) / frames / 1e6,
                static_cast<double>(present->swapchainWaitNanos - s.prevPresent.swapchainWaitNanos) /
                    frames / 1e6);
        }
        s.prevPresent = *present;
        s.havePrevPresent = true;
    }

    if (elapsed <= 0.0 || (s.paused && window.frames == 0)) {
        resetWindow(s);
        return;
    }

    std::string fps;
    if (!s.frameCounterReady) {
        fps = formatf("fps %s (%.1f s)", kUnknown, elapsed);
    } else if (window.frames == 0) {
        fps = formatf("no game frames (%.1f s)", elapsed);
    } else {
        const double average = window.activeSeconds > 0.0
                                   ? static_cast<double>(window.frames) / window.activeSeconds
                                   : 0.0;
        fps = formatf("fps avg %.1f min %.1f (%.1f s, %llu frames, worst gap %.0f ms, hitches %u)",
                      average, window.minimumFps, elapsed,
                      static_cast<unsigned long long>(window.frames), window.maximumGapMs,
                      window.hitches);
    }

    std::vector<std::string> parts;
    parts.push_back(fps);
    parts.push_back(threadText("ee", proc.ee, before.ee, elapsed, window.frames));
    parts.push_back(threadText("vu1", proc.vu1, before.vu1, elapsed, window.frames));
    parts.push_back(threadText("gs", proc.gs, before.gs, elapsed, window.frames));
    parts.push_back(threadText("main", proc.main, before.main, elapsed, window.frames));
    parts.push_back(presentText);

    double cpuUsed = 0.0;
    const std::string cpuShare = readingDelta(proc.cpuSeconds, before.cpuSeconds, cpuUsed)
                                     ? shareText(cpuUsed, elapsed)
                                     : std::string(kUnknown);
    const std::string cpuOf = s.threads > 0 ? formatf("%d%%", s.threads * 100) : std::string(kUnknown);
    parts.push_back(formatf("cpu %s of %s", cpuShare.c_str(), cpuOf.c_str()));
    parts.push_back(proc.memoryBytes > 0
                        ? formatf("mem %.0f MiB", static_cast<double>(proc.memoryBytes) / 1048576.0)
                        : formatf("mem %s", kUnknown));
    parts.push_back(formatf("disk %llu reads %.1f MiB slowest %.0f ms",
                            static_cast<unsigned long long>(s.reads),
                            static_cast<double>(s.readBytes) / 1048576.0, s.slowestMs));
    if (s.hitchSuppressed > 0) {
        parts.push_back(formatf("hitch lines (%zu not listed)", s.hitchSuppressed));
    }
    if (s.diskSuppressed > 0) {
        parts.push_back(formatf("slow read lines (%zu not listed)", s.diskSuppressed));
    }
    if (s.speed != 1.0) {
        parts.push_back(formatf("speed %gx", s.speed));
    }

    const std::string line = stamp(s, now) + "perf: " + join(parts);
    s.perfKept.push_back(line);
    while (s.perfKept.size() > kKeptPerfLines) {
        s.perfKept.pop_front();
    }
    // The header ends just before the first perf line, not at the start of the
    // window: an early return above writes no perf line.
    ensureHeaderEnd(s);
    emit(s, line);
    resetWindow(s);
}

// Writes the hitches and slow disk reads queued since the last tick. Each kind
// is capped per perf window; the rest are counted for the perf line.
void flushPending(Shared &s) {
    uint32_t dropped = 0;
    const std::vector<FrameMeter::Hitch> hitches = frameMeter().takeHitches(dropped);
    s.hitchSuppressed += dropped;
    for (const FrameMeter::Hitch &hitch : hitches) {
        if (s.hitchLines < kMaxLinesPerKind) {
            ++s.hitchLines;
            // A gap this long is a pause (loading, movie, stall), not a slow frame.
            const std::string what =
                hitch.gapMs >= FrameMeter::kLongGapMs
                    ? formatf("no game frames for %.1f s (loading, movie or stall)",
                              hitch.gapMs / 1000.0)
                    : formatf("hitch: %.0f ms without a new game frame", hitch.gapMs);
            emit(s, stamp(s, hitch.at) + what);
        } else {
            ++s.hitchSuppressed;
        }
    }
    for (const PendingRead &read : s.pendingReads) {
        if (s.diskLines < kMaxLinesPerKind) {
            ++s.diskLines;
            emit(s, stamp(s, read.at) +
                        formatf("slow disk read: %.0f ms for %s (%s)", read.milliseconds,
                                sizeText(read.bytes).c_str(),
                                read.blocking ? "blocked the game" : "in the background"));
        } else {
            ++s.diskSuppressed;
        }
    }
    s.diskSuppressed += s.pendingDropped;
    s.pendingReads.clear();
    s.pendingDropped = 0;
}

// The probes run on the monitor thread, and a throwing probe reads as unknown.
SystemInfo safeSystem(const Probes &probes) {
    try {
        if (probes.system) {
            return probes.system();
        }
    } catch (...) {
    }
    return SystemInfo{};
}

DriveInfo safeDrive(const Probes &probes, const std::filesystem::path &path) {
    try {
        if (probes.drive) {
            return probes.drive(path);
        }
    } catch (...) {
    }
    return DriveInfo{};
}

ProcessSample safeProcess(const Probes &probes) {
    try {
        if (probes.process) {
            return probes.process();
        }
    } catch (...) {
    }
    return ProcessSample{};
}

std::string storageLine(const char *what, const DriveInfo &drive) {
    return formatf("[diag] storage: %s on %s %s, %s free of %s", what,
                   orUnknown(drive.label).c_str(), driveKindName(drive.kind),
                   gibText(drive.freeBytes).c_str(), gibText(drive.totalBytes).c_str());
}

// The header lines the probes provide. Runs on the monitor thread, not in start().
void writeHeader(Shared &s) {
    const SystemInfo system = safeSystem(s.probes);
    const DriveInfo gameDrive =
        s.options.gameData.empty() ? DriveInfo{} : safeDrive(s.probes, s.options.gameData);
    const DriveInfo discDrive =
        s.options.discImage.empty() ? DriveInfo{} : safeDrive(s.probes, s.options.discImage);
    const ProcessSample baseline = safeProcess(s.probes);

    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.active) {
        return;
    }
    s.threads = system.threads;
    s.prevProcess = baseline;
    emit(s, formatf("[diag] system: %s", orUnknown(system.os).c_str()));
    emit(s, formatf("[diag] cpu: %s, %s, %s", orUnknown(system.cpu).c_str(),
                    countText(system.cores, "cores").c_str(),
                    countText(system.threads, "threads").c_str()));
    emit(s, formatf("[diag] memory: %s total, %s free", gibText(system.memoryTotal).c_str(),
                    gibText(system.memoryFree).c_str()));
    if (!s.options.gameData.empty()) {
        emit(s, storageLine("game data", gameDrive));
    }
    if (!s.options.discImage.empty()) {
        emit(s, storageLine("disc image", discDrive));
    }
    if (s.regular) {
        std::fflush(s.out);
        s.storageEnd = std::max(fileSize(s.out), s.initial);
    }
}

// One pass of the monitor: queued lines, then a perf line when one is due, then
// the limit. The process sample runs outside the lock so a slow probe does not
// hold up the game's disk reads or frame reports. The present timings are read
// under the lock, after the active check, so none is read once stop() returns.
void monitorStep(Shared &s, bool final) {
    const Clock::time_point now = Clock::now();
    bool due = false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.active) {
            return;
        }
        due = final || secondsBetween(s.lastPerf, now) >= s.options.perfSeconds;
    }

    ProcessSample proc;
    if (due) {
        proc = safeProcess(s.probes);
    }

    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.active) {
        return;
    }
    flushPending(s);
    if (due) {
        PresentTimings present;
        bool havePresent = false;
        if (s.presentTimings) {
            try {
                present = s.presentTimings();
                havePresent = true;
            } catch (...) {
            }
        }
        writePerf(s, now, proc, havePresent ? &present : nullptr);
    }
    checkLimit(s);
}

void monitorMain(std::shared_ptr<Shared> shared) {
    Shared &s = *shared;
    writeHeader(s);
    const auto interval =
        std::chrono::duration<double>(std::max(s.options.tickSeconds, kMinimumTickSeconds));
    std::unique_lock<std::mutex> lock(s.mutex);
    while (!s.stopRequested) {
        s.cv.wait_for(lock, interval, [&] { return s.stopRequested; });
        if (s.stopRequested) {
            break;
        }
        lock.unlock();
        monitorStep(s, false);
        lock.lock();
    }
    lock.unlock();
    monitorStep(s, true);
    lock.lock();
    s.threadDone = true;
    s.cv.notify_all();
}

// std::streambuf that collects a line, redacts it and writes it with one fwrite.
// Each public entry point takes m_mutex once; append and flushLine assume it is
// held. xsputn does not call overflow, because the mutex is not recursive. Lock
// order: m_mutex, then outputMutex().
class RedactingBuf : public std::streambuf {
public:
    explicit RedactingBuf(FILE *file) : m_file(file) {}

protected:
    int_type overflow(int_type ch) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (traits_type::eq_int_type(ch, traits_type::eof())) {
            return traits_type::not_eof(ch);
        }
        append(traits_type::to_char_type(ch));
        return ch;
    }

    std::streamsize xsputn(const char *text, std::streamsize count) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (std::streamsize i = 0; i < count; ++i) {
            append(text[i]);
        }
        return count;
    }

    int sync() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_line.empty()) {
            std::lock_guard<std::mutex> output(outputMutex());
            std::fflush(m_file);
        }
        return 0;
    }

private:
    // Caller holds m_mutex.
    void append(char c) {
        m_line.push_back(c);
        if (c == '\n' || m_line.size() >= kMaxStreamLine) {
            flushLine();
        }
    }

    // Caller holds m_mutex.
    void flushLine() {
        const std::string text = redact(m_line);
        m_line.clear();
        std::lock_guard<std::mutex> lock(outputMutex());
        std::fwrite(text.data(), 1, text.size(), m_file);
        std::fflush(m_file);
    }

    std::mutex m_mutex;
    FILE *m_file;
    std::string m_line;
};

}  // namespace

class SessionLog::Impl {
public:
    explicit Impl(Probes probes) : shared(std::make_shared<Shared>(std::move(probes))) {}

    ~Impl() {
        if (thread.joinable()) {
            thread.detach();
        }
    }

    std::shared_ptr<Shared> shared;
    std::thread thread;
};

void prepareOutput() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!validDescriptor(stdout)) {
            return;
        }
#if defined(_WIN32)
        std::setvbuf(stdout, nullptr, _IONBF, 0);
#else
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
        // Never deleted: the buffers are used until the process exits.
        std::cout.rdbuf(new RedactingBuf(stdout));
        std::cerr.rdbuf(new RedactingBuf(stderr));
    });
}

SessionLog::SessionLog(Probes probes) : m_impl(std::make_unique<Impl>(std::move(probes))) {}

SessionLog::~SessionLog() {
    stop();
}

void SessionLog::start(Options options) {
    if (redact_detail::environmentValue("DQ8_DIAG") == "0") {
        return;
    }
    if (!validDescriptor(options.out)) {
        return;
    }
    Shared &s = *m_impl->shared;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.started) {
        return;
    }
    s.started = true;
    s.active = true;
    s.options = std::move(options);
    s.out = s.options.out;
    s.regular = isRegularFile(s.out);
    if (s.regular) {
        std::fflush(s.out);
        s.initial = std::max<int64_t>(fileSize(s.out), 0);
    }
    s.startTime = Clock::now();
    s.lastPerf = s.startTime;
    emit(s, formatf("[diag] session: %s, version %s, log limit %s", localTimestamp().c_str(),
                    orUnknown(s.options.version).c_str(), limitText(s.options.limitBytes).c_str()));
    try {
        m_impl->thread = std::thread([shared = m_impl->shared] { monitorMain(shared); });
    } catch (...) {
        s.active = false;
    }
}

void SessionLog::setRenderer(RendererInfo info) {
    Shared &s = *m_impl->shared;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.active) {
        return;
    }
    const std::string refresh =
        info.refreshHz > 0 ? formatf("%.2f Hz", static_cast<double>(info.refreshHz)) : std::string(kUnknown);
    const std::string scale =
        info.scale > 0 ? formatf("%.2f", static_cast<double>(info.scale)) : std::string(kUnknown);
    s.rendererLines.clear();
    s.rendererLines.push_back(formatf("[diag] gpu: %s, api %s, driver %s",
                                      orUnknown(info.gpu).c_str(), orUnknown(info.api).c_str(),
                                      orUnknown(info.driver).c_str()));
    s.rendererLines.push_back(formatf("[diag] display: %s, %s @ %s, scale %s, window %s, video %s",
                                      orUnknown(info.monitor).c_str(),
                                      dimensionText(info.displayWidth, info.displayHeight).c_str(),
                                      refresh.c_str(), scale.c_str(),
                                      dimensionText(info.windowWidth, info.windowHeight).c_str(),
                                      orUnknown(info.video).c_str()));
    for (const std::string &line : s.rendererLines) {
        emit(s, line);
    }
    if (s.regular) {
        std::fflush(s.out);
        s.rendererEnd = std::max<int64_t>(fileSize(s.out), 0);
    }
}

void SessionLog::setSettings(std::string text) {
    Shared &s = *m_impl->shared;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.active) {
        return;
    }
    if (!s.settingsKnown) {
        s.settingsKnown = true;
        s.settings = text;
        emit(s, "[diag] settings: " + text);
    } else if (text != s.settings) {
        s.settings = text;
        emit(s, "[diag] settings changed: " + text);
    }
}

void SessionLog::setPresentTimings(std::function<PresentTimings()> read) {
    Shared &s = *m_impl->shared;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.presentTimings = std::move(read);
    if (s.presentTimings) {
        try {
            s.prevPresent = s.presentTimings();
            s.havePrevPresent = true;
        } catch (...) {
        }
    }
}

void SessionLog::setFrameCounterReady(bool ready) {
    Shared &s = *m_impl->shared;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.frameCounterReady = ready;
}

void SessionLog::setPaused(bool paused) {
    Shared &s = *m_impl->shared;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.paused = paused;
    }
    frameMeter().discardNextGap();
}

void SessionLog::setSpeed(double speed) {
    Shared &s = *m_impl->shared;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.speed = speed;
    }
    frameMeter().discardNextGap();
}

void SessionLog::noteDiskRead(uint64_t bytes, double milliseconds, bool blocking) {
    Shared &s = *m_impl->shared;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.active) {
        return;
    }
    ++s.reads;
    s.readBytes += bytes;
    s.slowestMs = std::max(s.slowestMs, milliseconds);
    if (milliseconds >= kSlowReadMs) {
        if (s.pendingReads.size() < kMaxPendingReads) {
            s.pendingReads.push_back(PendingRead{Clock::now(), bytes, milliseconds, blocking});
        } else {
            ++s.pendingDropped;
        }
    }
}

void SessionLog::stop() {
    Shared &s = *m_impl->shared;
    std::unique_lock<std::mutex> lock(s.mutex);
    if (!s.active) {
        return;
    }
    s.stopRequested = true;
    s.cv.notify_all();
    const bool finished = s.cv.wait_for(lock, std::chrono::duration<double>(kShutdownWaitSeconds),
                                        [&] { return s.threadDone; });
    s.active = false;
    lock.unlock();
    if (m_impl->thread.joinable()) {
        if (finished) {
            m_impl->thread.join();
        } else {
            m_impl->thread.detach();
        }
    }
}

}  // namespace dq8::diag
