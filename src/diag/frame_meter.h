// Frame pacing for the session log: the average rate, the worst stretch, the
// hitches and the worst gap, from the times at which the game presents frames.
// Header-only. The caller passes the instants, so tests can use artificial ones.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace dq8::diag {

class FrameMeter {
public:
    using Clock = std::chrono::steady_clock;

    // A gap of at least kHitchMs is a hitch. A gap of at least kLongGapMs is a
    // hitch too, but not a frame: it is left out of the frame count, the
    // average, the minimum and the worst gap.
    static constexpr double kHitchMs = 100.0, kLongGapMs = 2000.0;
    static constexpr std::size_t kKeptHitches = 8;

    struct Hitch {
        Clock::time_point at;
        double gapMs;
    };

    struct Window {
        uint64_t frames = 0;
        double activeSeconds = 0.0;
        // Worst rate over whole stretches of at least one second. A window
        // with no such stretch uses its average.
        double minimumFps = 0.0;
        double maximumGapMs = 0.0;
        uint32_t hitches = 0;
    };

    // Records a presented frame. The first frame, and the first one after
    // discardNextGap(), only mark the time.
    void frame(Clock::time_point now);

    // The next gap is not counted: the game was paused, loading, or changed speed.
    void discardNextGap();

    // Returns the window since the last call and starts a new one.
    Window take();

    // Returns the hitches since the last call, at most kKeptHitches of them,
    // and sets dropped to how many more happened.
    std::vector<Hitch> takeHitches(uint32_t &dropped);

private:
    void resetStretch();

    std::mutex m_mutex;
    bool m_haveLast = false;
    bool m_discardNext = false;
    // A whole-second stretch has completed since the last take().
    bool m_stretchReported = false;
    Clock::time_point m_last{};
    Window m_window{};
    uint64_t m_stretchFrames = 0;
    double m_stretchSeconds = 0.0;
    std::vector<Hitch> m_hitches;
    uint32_t m_droppedHitches = 0;
};

inline void FrameMeter::frame(Clock::time_point now) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_haveLast || m_discardNext) {
        m_haveLast = true;
        m_discardNext = false;
        m_last = now;
        resetStretch();
        return;
    }
    const double gapMs = std::chrono::duration<double, std::milli>(now - m_last).count();
    m_last = now;

    if (gapMs >= kHitchMs) {
        ++m_window.hitches;
        if (m_hitches.size() < kKeptHitches) {
            m_hitches.push_back(Hitch{now, gapMs});
        } else {
            ++m_droppedHitches;
        }
    }
    if (gapMs >= kLongGapMs) {
        resetStretch();
        return;
    }

    ++m_window.frames;
    m_window.activeSeconds += gapMs / 1000.0;
    if (gapMs > m_window.maximumGapMs) {
        m_window.maximumGapMs = gapMs;
    }

    ++m_stretchFrames;
    m_stretchSeconds += gapMs / 1000.0;
    if (m_stretchSeconds >= 1.0) {
        const double fps = static_cast<double>(m_stretchFrames) / m_stretchSeconds;
        if (!m_stretchReported || fps < m_window.minimumFps) {
            m_window.minimumFps = fps;
        }
        m_stretchReported = true;
        resetStretch();
    }
}

inline void FrameMeter::discardNextGap() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_discardNext = true;
}

inline FrameMeter::Window FrameMeter::take() {
    std::lock_guard<std::mutex> lock(m_mutex);
    Window result = m_window;
    if (!m_stretchReported && result.activeSeconds > 0.0) {
        result.minimumFps = static_cast<double>(result.frames) / result.activeSeconds;
    }
    m_window = Window{};
    m_stretchReported = false;
    resetStretch();
    return result;
}

inline std::vector<FrameMeter::Hitch> FrameMeter::takeHitches(uint32_t &dropped) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<Hitch> out;
    out.swap(m_hitches);
    dropped = m_droppedHitches;
    m_droppedHitches = 0;
    return out;
}

inline void FrameMeter::resetStretch() {
    m_stretchFrames = 0;
    m_stretchSeconds = 0.0;
}

// The meter the game and its renderer report to.
inline FrameMeter &frameMeter() {
    static FrameMeter meter;
    return meter;
}

}  // namespace dq8::diag
