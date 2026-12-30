// FrameMeter on artificial instants: the average, the worst stretch, hitches,
// long gaps, discarded gaps and the cap on kept hitches. No clock is read.

#include "diag/frame_meter.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using dq8::diag::FrameMeter;
using Clock = FrameMeter::Clock;

int g_failures = 0;

void check(bool ok, const char *name) {
    if (!ok) {
        std::printf("FAIL: %s\n", name);
        ++g_failures;
    }
}

void expectNear(const char *name, const char *field, double actual, double expected,
                double tolerance) {
    if (!(std::fabs(actual - expected) <= tolerance)) {
        std::printf("FAIL: %s %s = %.6f, expected %.6f\n", name, field, actual, expected);
        ++g_failures;
    }
}

// The instant `ms` milliseconds after an arbitrary origin.
Clock::time_point at(double ms) {
    return Clock::time_point{} +
           std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(ms));
}

void averageAndCount() {
    FrameMeter meter;
    meter.frame(at(0.0));  // only marks the time
    for (int k = 1; k <= 10; ++k) {
        meter.frame(at(16.0 * k));
    }
    const FrameMeter::Window w = meter.take();
    check(w.frames == 10, "average: the first frame is not counted");
    expectNear("average", "activeSeconds", w.activeSeconds, 0.160, 1e-9);
    expectNear("average", "maximumGapMs", w.maximumGapMs, 16.0, 1e-9);
    check(w.hitches == 0, "average: no hitch at 16 ms");
    // No whole second has passed, so the minimum is the average: 10 / 0.16 s.
    expectNear("average", "minimumFps", w.minimumFps, 62.5, 1e-6);
}

// Presents `count` frames, each `gapMs` after the previous one.
void presentFrames(FrameMeter &meter, double &t, int count, double gapMs) {
    for (int k = 0; k < count; ++k) {
        t += gapMs;
        meter.frame(at(t));
    }
}

void minimumOverStretches() {
    FrameMeter meter;
    double t = 0.0;
    meter.frame(at(t));
    presentFrames(meter, t, 64, 15.625);  // 1.0 s at 64 fps
    presentFrames(meter, t, 8, 93.75);    // 0.75 s at about 10.7 fps
    presentFrames(meter, t, 16, 15.625);  // completes a second: 24 frames in 1.0 s
    presentFrames(meter, t, 64, 15.625);  // 1.0 s at 64 fps
    presentFrames(meter, t, 4, 93.75);    // 0.375 s: not a whole second, not a stretch
    const FrameMeter::Window w = meter.take();
    check(w.frames == 156, "minimum: every gap is a frame");
    check(w.hitches == 0, "minimum: no gap of 100 ms or more");
    expectNear("minimum", "maximumGapMs", w.maximumGapMs, 93.75, 1e-9);
    // The worst whole-second stretch is the 24 frames in 1.0 s; the others are
    // at 64 fps, and the trailing 0.375 s is left out.
    expectNear("minimum", "minimumFps", w.minimumFps, 24.0, 1e-6);
}

// A 2500 ms gap restarts the stretch: the 4 frames before it do not count
// toward the first whole second after it.
void longGapRestartsTheStretch() {
    FrameMeter meter;
    double t = 0.0;
    meter.frame(at(t));
    presentFrames(meter, t, 4, 93.75);  // 0.375 s, not a whole second yet
    presentFrames(meter, t, 1, 2500.0);  // a hitch, not a frame: restarts the stretch
    presentFrames(meter, t, 64, 15.625);  // 1.0 s at 64 fps
    const FrameMeter::Window w = meter.take();
    check(w.frames == 68, "long gap restart: the long gap is not a frame");
    check(w.hitches == 1, "long gap restart: the long gap is a hitch");
    expectNear("long gap restart", "minimumFps", w.minimumFps, 64.0, 1e-6);
}

void hitchAndTakeHitches() {
    FrameMeter meter;
    meter.frame(at(0.0));
    meter.frame(at(16.0));
    meter.frame(at(166.0));  // a 150 ms gap
    const FrameMeter::Window w = meter.take();
    check(w.hitches == 1, "hitch: one hitch counted");
    check(w.frames == 2, "hitch: a 150 ms gap is still a frame");
    expectNear("hitch", "maximumGapMs", w.maximumGapMs, 150.0, 1e-9);

    uint32_t dropped = 99;
    const std::vector<FrameMeter::Hitch> hitches = meter.takeHitches(dropped);
    check(hitches.size() == 1, "hitch: one event kept");
    check(dropped == 0, "hitch: nothing dropped");
    if (hitches.size() == 1) {
        expectNear("hitch", "gapMs", hitches[0].gapMs, 150.0, 1e-9);
        check(hitches[0].at == at(166.0), "hitch: stamped with the frame that ended it");
    }
    const std::vector<FrameMeter::Hitch> again = meter.takeHitches(dropped);
    check(again.empty() && dropped == 0, "hitch: the list is empty after taking it");
}

void longGapIsNotAFrame() {
    FrameMeter meter;
    meter.frame(at(0.0));
    meter.frame(at(16.0));
    meter.frame(at(2516.0));  // a 2500 ms gap
    const FrameMeter::Window w = meter.take();
    check(w.hitches == 1, "long gap: counted as a hitch");
    check(w.frames == 1, "long gap: not counted as a frame");
    expectNear("long gap", "activeSeconds", w.activeSeconds, 0.016, 1e-9);
    expectNear("long gap", "maximumGapMs", w.maximumGapMs, 16.0, 1e-9);

    uint32_t dropped = 0;
    const std::vector<FrameMeter::Hitch> hitches = meter.takeHitches(dropped);
    check(hitches.size() == 1, "long gap: listed among the hitches");
    if (hitches.size() == 1) {
        expectNear("long gap", "gapMs", hitches[0].gapMs, 2500.0, 1e-9);
    }
}

void discardedGap() {
    FrameMeter meter;
    meter.frame(at(0.0));
    meter.frame(at(16.0));
    meter.discardNextGap();
    meter.frame(at(5000.0));  // the pause is not measured: only marks the time
    FrameMeter::Window w = meter.take();
    check(w.frames == 1, "discard: the gap after the pause is not a frame");
    check(w.hitches == 0, "discard: the pause is not a hitch");

    meter.frame(at(5016.0));
    w = meter.take();
    check(w.frames == 1, "discard: the frame after the pause is counted");
    expectNear("discard", "maximumGapMs", w.maximumGapMs, 16.0, 1e-9);
}

void takeResetsTheWindow() {
    FrameMeter meter;
    FrameMeter::Window empty = meter.take();
    check(empty.frames == 0 && empty.hitches == 0, "take: a new meter reports nothing");
    check(empty.minimumFps == 0.0, "take: no frames, no minimum");

    meter.frame(at(0.0));
    meter.frame(at(16.0));
    meter.take();
    const FrameMeter::Window next = meter.take();
    check(next.frames == 0, "take: the window starts again after take()");
}

void moreThanKeptHitches() {
    FrameMeter meter;
    meter.frame(at(0.0));
    for (int k = 1; k <= 10; ++k) {  // ten hitches of 150 ms
        meter.frame(at(150.0 * k));
    }
    const FrameMeter::Window w = meter.take();
    check(w.hitches == 10, "cap: all ten hitches counted in the window");

    uint32_t dropped = 0;
    const std::vector<FrameMeter::Hitch> kept = meter.takeHitches(dropped);
    check(kept.size() == FrameMeter::kKeptHitches, "cap: eight hitches kept");
    check(dropped == 2, "cap: two hitches dropped");
    if (!kept.empty()) {
        check(kept.front().at == at(150.0), "cap: the first hitches are the ones kept");
    }

    uint32_t droppedAgain = 99;
    const std::vector<FrameMeter::Hitch> none = meter.takeHitches(droppedAgain);
    check(none.empty() && droppedAgain == 0, "cap: nothing left after taking");
}

}  // namespace

int main() {
    averageAndCount();
    minimumOverStretches();
    longGapRestartsTheStretch();
    hitchAndTakeHitches();
    longGapIsNotAFrame();
    discardedGap();
    takeResetsTheWindow();
    moreThanKeptHitches();

    if (g_failures == 0) {
        std::printf("frame meter: all checks passed\n");
        return 0;
    }
    std::printf("frame meter: %d check(s) failed\n", g_failures);
    return 1;
}
