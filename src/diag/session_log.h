// The session log: one text file per run, written beside the game's own output.
// It starts with what the machine and the game are, then adds a perf line
// every few seconds, hitches and slow disk reads as they happen. Every line
// goes through redact(). DQ8_DIAG=0 turns it off.
#pragma once

#include "diag/host_info.h"
#include "diag/process_sampler.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace dq8::diag {

struct RendererInfo {
    std::string gpu, api, driver, video, monitor;
    int displayWidth = 0, displayHeight = 0, windowWidth = 0, windowHeight = 0;
    float refreshHz = 0, scale = 0;
};

struct PresentTimings {
    uint64_t frames = 0, displayNanos = 0, gpuWaitNanos = 0, swapchainWaitNanos = 0;
};

// The system probes. Tests pass fakes; the game passes the real ones.
struct Probes {
    std::function<SystemInfo()> system;
    std::function<DriveInfo(const std::filesystem::path &)> drive;
    std::function<ProcessSample()> process;
};

struct Options {
    std::string version;
    std::filesystem::path gameData, discImage;
    std::FILE *out = stdout;
    uint64_t limitBytes = 5u << 20;
    double perfSeconds = 10.0, tickSeconds = 1.0;
};

// Line-ordered stdout, and redaction of std::cout and std::cerr.
void prepareOutput();

class SessionLog {
public:
    explicit SessionLog(Probes probes);
    ~SessionLog();

    // The log the game uses: real probes, never destroyed, so the monitor
    // thread can still write while the process exits. Defined in
    // session_log_instance.cpp.
    static SessionLog &instance();

    void start(Options options);
    void setRenderer(RendererInfo info);
    void setSettings(std::string text);
    void setPresentTimings(std::function<PresentTimings()> read);
    void setFrameCounterReady(bool ready);
    void setPaused(bool paused);
    void setSpeed(double speed);
    void noteDiskRead(uint64_t bytes, double milliseconds, bool blocking);
    void stop();

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace dq8::diag
