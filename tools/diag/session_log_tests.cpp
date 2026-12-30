// Tests for the session log. Each test writes a real log file in the current
// folder (the build folder, under _temp), reads it back and checks the text.
// Probes are fakes, and the intervals are short so the tests run fast.

#include "diag/frame_meter.h"
#include "diag/session_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

namespace fs = std::filesystem;
using dq8::diag::DriveInfo;
using dq8::diag::DriveKind;
using dq8::diag::Options;
using dq8::diag::PresentTimings;
using dq8::diag::Probes;
using dq8::diag::ProcessSample;
using dq8::diag::RendererInfo;
using dq8::diag::SessionLog;
using dq8::diag::SystemInfo;

int failures = 0;

void check(bool ok, const std::string &what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

std::string readFile(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::size_t countOf(const std::string &text, const std::string &needle) {
    std::size_t count = 0;
    for (std::size_t pos = text.find(needle); pos != std::string::npos;
         pos = text.find(needle, pos + needle.size())) {
        ++count;
    }
    return count;
}

fs::path logPath(const char *name) {
    return fs::current_path() / (std::string("dq8-session-test-") + name + ".log");
}

FILE *openLog(const fs::path &path) {
    return std::fopen(path.string().c_str(), "w");
}

SystemInfo sampleSystem() {
    SystemInfo system;
    system.os = "Windows 11 24H2 (build 26100.2605), x86_64";
    system.cpu = "Test CPU";
    system.cores = 8;
    system.threads = 16;
    system.memoryTotal = std::uint64_t{32} << 30;
    system.memoryFree = std::uint64_t{21} << 30;
    return system;
}

DriveInfo sampleDrive(const fs::path &) {
    DriveInfo drive;
    drive.label = "C:";
    drive.kind = DriveKind::Ssd;
    drive.freeBytes = std::uint64_t{120} << 30;
    drive.totalBytes = std::uint64_t{931} << 30;
    return drive;
}

ProcessSample sampleProcess() {
    ProcessSample sample;
    sample.cpuSeconds = 1.0;
    sample.ee = 0.5;
    sample.vu1 = 0.2;
    sample.gs = 0.3;
    sample.main = 0.1;
    sample.memoryBytes = std::uint64_t{812} << 20;
    return sample;
}

Probes goodProbes() {
    Probes probes;
    probes.system = [] { return sampleSystem(); };
    probes.drive = [](const fs::path &path) { return sampleDrive(path); };
    probes.process = [] { return sampleProcess(); };
    return probes;
}

Options baseOptions(FILE *out) {
    Options options;
    options.version = "2b84eb8";
    options.out = out;
    options.gameData = fs::path("C:/Games/DQ8");
    options.discImage = fs::path("D:/Images/dq8.iso");
    options.perfSeconds = 0.05;
    options.tickSeconds = 0.01;
    return options;
}

RendererInfo sampleRenderer() {
    RendererInfo renderer;
    renderer.gpu = "NVIDIA GeForce RTX 3070";
    renderer.api = "vulkan";
    renderer.driver = "NVIDIA 566.14";
    renderer.video = "windows";
    renderer.monitor = "LG ULTRAGEAR";
    renderer.displayWidth = 2560;
    renderer.displayHeight = 1440;
    renderer.refreshHz = 143.97f;
    renderer.scale = 1.25f;
    renderer.windowWidth = 1280;
    renderer.windowHeight = 960;
    return renderer;
}

// Polls the file until it holds needle, for up to the given seconds.
bool waitForText(const fs::path &path, const std::string &needle, double seconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (readFile(path).find(needle) != std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return readFile(path).find(needle) != std::string::npos;
}

void testFullHeader() {
    const fs::path path = logPath("header");
    FILE *out = openLog(path);
    check(out != nullptr, "header: log file opened");
    if (out == nullptr) {
        return;
    }
    {
        SessionLog log(goodProbes());
        log.start(baseOptions(out));
        RendererInfo renderer;
        renderer.gpu = "NVIDIA GeForce RTX 3070";
        renderer.api = "vulkan";
        renderer.driver = "NVIDIA 566.14";
        renderer.video = "windows";
        renderer.monitor = "LG ULTRAGEAR";
        renderer.displayWidth = 2560;
        renderer.displayHeight = 1440;
        renderer.refreshHz = 143.97f;
        renderer.scale = 1.25f;
        renderer.windowWidth = 1280;
        renderer.windowHeight = 960;
        log.setRenderer(renderer);
        log.setSettings("scale=2 present=vsync fullscreen=0");
        log.stop();
        log.stop();  // second call does nothing
    }
    std::fclose(out);

    const std::string text = readFile(path);
    for (const char *needle : {
             "[diag] session: ",
             "version 2b84eb8, log limit 5 MiB",
             "[diag] system: Windows 11 24H2 (build 26100.2605), x86_64",
             "[diag] cpu: Test CPU, 8 cores, 16 threads",
             "[diag] memory: 32.0 GiB total, 21.0 GiB free",
             "[diag] gpu: NVIDIA GeForce RTX 3070, api vulkan, driver NVIDIA 566.14",
             "[diag] display: LG ULTRAGEAR, 2560x1440 @ 143.97 Hz, scale 1.25, window 1280x960, video windows",
             "[diag] settings: scale=2 present=vsync fullscreen=0",
             "[diag] storage: game data on C: SSD, 120.0 GiB free of 931.0 GiB",
             "[diag] storage: disc image on C: SSD",
         }) {
        check(text.find(needle) != std::string::npos, std::string("header contains: ") + needle);
    }
    fs::remove(path);
}

void testUnknownValues() {
    const fs::path path = logPath("unknown");
    FILE *out = openLog(path);
    check(out != nullptr, "unknown: log file opened");
    if (out == nullptr) {
        return;
    }
    Probes probes;
    probes.system = []() -> SystemInfo { throw std::runtime_error("probe failed"); };
    probes.drive = [](const fs::path &) -> DriveInfo { throw std::runtime_error("probe failed"); };
    probes.process = [] { return ProcessSample{}; };
    {
        SessionLog log(probes);
        log.start(baseOptions(out));
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        log.stop();
    }
    std::fclose(out);

    const std::string text = readFile(path);
    check(text.find("[diag] system: desconhecido") != std::string::npos,
          "unknown: failed system probe prints desconhecido");
    check(text.find("[diag] storage: game data on desconhecido desconhecido, desconhecido free of "
                    "desconhecido") != std::string::npos,
          "unknown: failed drive probe prints desconhecido");
    check(countOf(text, "perf: ") >= 1, "unknown: perf line written");
    check(text.find("ee desconhecido") != std::string::npos, "unknown: unreadable thread prints desconhecido");
    fs::remove(path);
}

void testSettingsChange() {
    const fs::path path = logPath("settings");
    FILE *out = openLog(path);
    check(out != nullptr, "settings: log file opened");
    if (out == nullptr) {
        return;
    }
    {
        SessionLog log(goodProbes());
        log.start(baseOptions(out));
        log.setSettings("scale=2");
        log.setSettings("scale=2");
        log.setSettings("scale=3");
        log.stop();
    }
    std::fclose(out);

    const std::string text = readFile(path);
    check(countOf(text, "[diag] settings: scale=2") == 1, "settings: first line is settings:");
    check(countOf(text, "[diag] settings changed: scale=3") == 1, "settings: changed line written once");
    check(countOf(text, "settings changed: scale=2") == 0, "settings: same text is not repeated");
    fs::remove(path);
}

void testEventCap() {
    const fs::path path = logPath("cap");
    FILE *out = openLog(path);
    check(out != nullptr, "cap: log file opened");
    if (out == nullptr) {
        return;
    }
    {
        SessionLog log(goodProbes());
        Options options = baseOptions(out);
        options.perfSeconds = 5.0;  // no perf window ends during the test
        log.start(options);
        for (int i = 0; i < 25; ++i) {
            log.noteDiskRead(64 * 1024, 100.0, true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        log.stop();
    }
    std::fclose(out);

    const std::string text = readFile(path);
    check(countOf(text, "slow disk read: 100 ms for 64 KiB (blocked the game)") == 10,
          "cap: ten slow disk read lines");
    check(text.find("slow read lines (15 not listed)") != std::string::npos,
          "cap: perf line counts the 15 not listed");
    fs::remove(path);
}

// The file is cut back to the header when it passes the limit. Each header line
// and the renderer lines must appear exactly once afterwards, whether the
// renderer lines came before the first perf line (they stay in the header) or
// after it (they are repeated after the cut).
void runTruncation(const char *name, bool rendererAfterPerf) {
    const std::string label = std::string("limit ") + name;
    const fs::path path = logPath(name);
    FILE *out = openLog(path);
    check(out != nullptr, label + ": log file opened");
    if (out == nullptr) {
        return;
    }
    const std::uint64_t limit = 32 * 1024;
    {
        SessionLog log(goodProbes());
        Options options = baseOptions(out);
        options.limitBytes = limit;
        options.perfSeconds = 0.2;
        options.tickSeconds = 0.01;
        log.start(options);
        if (!rendererAfterPerf) {
            log.setRenderer(sampleRenderer());
        }
        check(waitForText(path, "perf: ", 5.0), label + ": first perf line written");
        if (rendererAfterPerf) {
            log.setRenderer(sampleRenderer());
        }
        // Sixty settings lines of 1000 bytes each: well past the limit.
        const std::string first(1000, 'a');
        const std::string second(1000, 'b');
        for (int i = 0; i < 60; ++i) {
            log.setSettings(i % 2 == 0 ? first : second);
        }
        check(waitForText(path, "log limit reached", 5.0), label + ": notice written");
        log.stop();
    }
    std::fclose(out);

    const std::string text = readFile(path);
    for (const char *what : {"[diag] session:", "[diag] system:", "[diag] cpu:", "[diag] memory:",
                             "[diag] storage: game data", "[diag] storage: disc image",
                             "[diag] gpu:", "[diag] display:"}) {
        check(countOf(text, what) == 1, label + ": exactly one " + what);
    }
    check(text.find('\0') == std::string::npos, label + ": no NUL bytes");
    check(text.size() <= limit + 16 * 1024, label + ": file kept near the limit");
    fs::remove(path);
}

void testSettingsRedaction() {
    const fs::path path = logPath("settings-user");
    FILE *out = openLog(path);
    check(out != nullptr, "settings user: log file opened");
    if (out == nullptr) {
        return;
    }
    {
        SessionLog log(goodProbes());
        log.start(baseOptions(out));
        log.setSettings("dir=C:\\Users\\zed\\mods");
        log.stop();
    }
    std::fclose(out);

    const std::string text = readFile(path);
    check(text.find("[diag] settings: dir=C:\\Users\\<user>\\mods") != std::string::npos,
          "settings user: folder under Users is redacted");
    check(text.find("zed") == std::string::npos, "settings user: the name is not written");
    fs::remove(path);
}

void testPausedWithoutFrames() {
    const fs::path path = logPath("paused");
    FILE *out = openLog(path);
    check(out != nullptr, "paused: log file opened");
    if (out == nullptr) {
        return;
    }
    {
        SessionLog log(goodProbes());
        log.setPaused(true);  // before start, so no window runs unpaused
        Options options = baseOptions(out);
        options.perfSeconds = 0.05;
        log.start(options);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(countOf(readFile(path), "perf: ") == 0,
              "paused: no perf line while paused without frames");
        log.setPaused(false);
        check(waitForText(path, "perf: no game frames (", 5.0),
              "paused: first window after unpausing says no game frames");
        log.stop();
    }
    std::fclose(out);
    fs::remove(path);
}

void testFrameCounterUnknown() {
    const fs::path path = logPath("frames-unknown");
    FILE *out = openLog(path);
    check(out != nullptr, "frames unknown: log file opened");
    if (out == nullptr) {
        return;
    }
    {
        SessionLog log(goodProbes());
        log.setFrameCounterReady(false);  // before start, so every window sees it
        Options options = baseOptions(out);
        options.perfSeconds = 0.05;
        log.start(options);
        check(waitForText(path, "perf: fps desconhecido (", 5.0),
              "frames unknown: perf line says fps desconhecido");
        log.stop();
    }
    std::fclose(out);

    const std::string text = readFile(path);
    check(text.find("no game frames") == std::string::npos,
          "frames unknown: never says no game frames");
    fs::remove(path);
}

// A monitor pass that is inside a slow probe when stop() is called must not read
// the present timings afterwards. The second process probe call sleeps 3 s.
void testNoPresentReadAfterStop() {
    const fs::path path = logPath("stop-present");
    FILE *out = openLog(path);
    check(out != nullptr, "stop present: log file opened");
    if (out == nullptr) {
        return;
    }
    // Captured by value, so the detached monitor thread can outlive this scope.
    auto processCalls = std::make_shared<std::atomic<int>>(0);
    auto presentReads = std::make_shared<std::atomic<int>>(0);
    {
        Probes probes = goodProbes();
        probes.process = [processCalls] {
            if (++*processCalls == 2) {
                std::this_thread::sleep_for(std::chrono::seconds(3));
            }
            return sampleProcess();
        };
        SessionLog log(probes);
        Options options = baseOptions(out);
        options.perfSeconds = 0.05;
        log.start(options);
        log.setPresentTimings([presentReads] {
            ++*presentReads;
            return PresentTimings{};
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (processCalls->load() < 2 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(processCalls->load() >= 2, "stop present: monitor reached the slow probe");
        log.stop();  // waits 2 s, then detaches the monitor thread
        const int readsAtStop = presentReads->load();
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        check(presentReads->load() == readsAtStop, "stop present: no present read after stop");
    }
    std::fclose(out);
    fs::remove(path);
}

// A gap of 100 ms or more is a hitch. From 2 s on it is a pause, and is written
// as one. Uses the shared frame meter, so the window is cleared at the end.
void testLongGapHitch() {
    const fs::path path = logPath("long-gap");
    FILE *out = openLog(path);
    check(out != nullptr, "long gap: log file opened");
    if (out == nullptr) {
        return;
    }
    {
        SessionLog log(goodProbes());
        Options options = baseOptions(out);
        options.perfSeconds = 5.0;  // no perf window ends during the test
        log.start(options);
        // Artificial instants: a 150 ms gap is a hitch, a 2.5 s gap is a pause.
        const auto base = std::chrono::steady_clock::now();
        dq8::diag::frameMeter().frame(base);
        dq8::diag::frameMeter().frame(base + std::chrono::milliseconds(150));
        dq8::diag::frameMeter().frame(base + std::chrono::milliseconds(2650));
        log.stop();  // the final pass writes the queued hitches
    }
    std::fclose(out);

    const std::string text = readFile(path);
    check(text.find("hitch: 150 ms without a new game frame") != std::string::npos,
          "long gap: short gap is a hitch line");
    check(text.find("no game frames for 2.5 s (loading, movie or stall)") != std::string::npos,
          "long gap: long gap is a pause line");
    check(text.find("hitch: 2500") == std::string::npos, "long gap: long gap is not a hitch line");
    dq8::diag::frameMeter().take();  // empty the shared meter for later tests
    fs::remove(path);
}

#if defined(_WIN32)
const char *const kNullDevice = "NUL";
#else
const char *const kNullDevice = "/dev/null";
#endif

constexpr int kLinesPerThread = 2000;

// Two threads write whole lines to std::cerr while it is redirected to a file
// through prepareOutput(). Every line must come out whole and redacted, and
// nothing else may be written. Last in main: it leaves stderr redirected.
void testStreamThreads() {
    const fs::path path = logPath("stream");
    if (std::freopen(path.string().c_str(), "w", stderr) == nullptr) {
        check(false, "stream: stderr redirected to the log file");
        return;
    }
    dq8::diag::prepareOutput();
    auto writer = [](char fill) {
        const std::string body(200, fill);
        for (int i = 0; i < kLinesPerThread; ++i) {
            // One write per line, so the buffer's lock covers the whole line.
            std::cerr << (std::string("C:\\Users\\zed\\") + body + "\\x\n");
        }
    };
    std::thread first(writer, 'a');
    std::thread second(writer, 'b');
    first.join();
    second.join();
    std::cerr.flush();
    std::freopen(kNullDevice, "w", stderr);

    std::string text = readFile(path);
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    const std::string lineA = "C:\\Users\\<user>\\" + std::string(200, 'a') + "\\x";
    const std::string lineB = "C:\\Users\\<user>\\" + std::string(200, 'b') + "\\x";
    std::size_t countA = 0, countB = 0, other = 0;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string line = text.substr(start, end - start);
        if (line == lineA) {
            ++countA;
        } else if (line == lineB) {
            ++countB;
        } else {
            ++other;
        }
        start = end + 1;
    }
    check(countA == kLinesPerThread, "stream: every 'a' line is whole and redacted");
    check(countB == kLinesPerThread, "stream: every 'b' line is whole and redacted");
    check(other == 0, "stream: nothing else was written");
    check(text.find("zed") == std::string::npos, "stream: the user name is not written");
    fs::remove(path);
}

void testSlowDriveProbe() {
    const fs::path path = logPath("slowdrive");
    FILE *out = openLog(path);
    check(out != nullptr, "slow drive: log file opened");
    if (out == nullptr) {
        return;
    }
    Probes probes = goodProbes();
    probes.drive = [](const fs::path &where) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        return sampleDrive(where);
    };
    {
        SessionLog log(probes);
        const auto begin = std::chrono::steady_clock::now();
        log.start(baseOptions(out));
        const auto took = std::chrono::steady_clock::now() - begin;
        check(took < std::chrono::milliseconds(200), "slow drive: start does not wait for the probe");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        log.stop();
    }
    std::fclose(out);

    const std::string text = readFile(path);
    check(text.find("[diag] session:") != std::string::npos, "slow drive: session line written");
    fs::remove(path);
}

}  // namespace

int main() {
    try {
        testFullHeader();
        testUnknownValues();
        testSettingsChange();
        testSettingsRedaction();
        testEventCap();
        runTruncation("limit-renderer-first", false);
        runTruncation("limit-renderer-late", true);
        testSlowDriveProbe();
        testPausedWithoutFrames();
        testFrameCounterUnknown();
        testNoPresentReadAfterStop();
        testLongGapHitch();
        testStreamThreads();  // last: it leaves stderr redirected
    } catch (const std::exception &error) {
        std::printf("FAIL: session log test threw: %s\n", error.what());
        ++failures;
    } catch (...) {
        std::printf("FAIL: session log test threw\n");
        ++failures;
    }

    if (failures == 0) {
        std::printf("session log: all checks passed\n");
        return 0;
    }
    std::printf("session log: %d check(s) failed\n", failures);
    return 1;
}
