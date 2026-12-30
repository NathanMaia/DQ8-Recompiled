// Process sampler checks. A thread named GameThread (the name the runtime gives
// the EE thread) burns about 300 ms of CPU, so ee must grow between two samples
// taken while it is alive. No thread here is named VU1Stage or GSWorker, so vu1
// and gs must stay unreadable. The working set must be above zero.

#include "diag/process_sampler.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <string>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#endif

namespace {

// Growth the 300 ms burn must show. Set well below 300 ms so a busy CI host still passes.
constexpr double kMinimumGrowthSeconds = 0.15;

int g_failures = 0;

void expect(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    }
}

// Names the calling thread the way ThreadNaming::SetCurrentThreadName does.
void nameCurrentThread(const char *name) {
#if defined(_WIN32)
    using SetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PCWSTR);
    HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
    auto setThreadDescription =
        reinterpret_cast<SetThreadDescriptionFn>(::GetProcAddress(kernel32, "SetThreadDescription"));
    if (setThreadDescription) {
        const std::string_view text(name);
        const std::wstring wide(text.begin(), text.end());
        setThreadDescription(::GetCurrentThread(), wide.c_str());
    }
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), name);
#else
    (void)name;
#endif
}

// Keeps one core busy for the given wall time, so the thread's CPU time is close to it.
void burnFor(std::chrono::milliseconds duration) {
    volatile uint64_t sink = 0;
    const auto until = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < until) {
        for (int i = 0; i < 1000; ++i) {
            sink = sink + static_cast<uint64_t>(i);
        }
    }
}

// Lets the game thread exit however the test leaves scope, so it is never destroyed while joinable.
struct ReleaseAndJoin {
    std::atomic<bool> &release;
    std::thread &thread;
    ~ReleaseAndJoin() {
        release = true;
        if (thread.joinable()) {
            thread.join();
        }
    }
};

}  // namespace

int main() {
    try {
        dq8::diag::rememberMainThread();

        std::atomic<bool> named{false};
        std::atomic<bool> burned{false};
        std::atomic<bool> release{false};
        std::thread game([&] {
            nameCurrentThread("GameThread");
            named = true;
            burnFor(std::chrono::milliseconds(300));
            burned = true;
            // Stay alive until the second sample: a thread that has exited is no longer counted.
            while (!release) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        ReleaseAndJoin joinGame{release, game};

        while (!named) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const dq8::diag::ProcessSample before = dq8::diag::sampleProcess();

        while (!burned) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const dq8::diag::ProcessSample after = dq8::diag::sampleProcess();

        expect(before.ee >= 0, "ee is readable while a thread named GameThread is alive");
        expect(after.ee - before.ee >= kMinimumGrowthSeconds,
               "ee grows by the CPU time the GameThread burned");
        expect(after.vu1 < 0, "vu1 stays unreadable when no thread is named VU1Stage");
        expect(after.gs < 0, "gs stays unreadable when no thread is named GSWorker");
        expect(after.memoryBytes > 0, "memory (working set) is above zero");
        expect(after.cpuSeconds > 0, "process CPU time is readable");
        expect(after.main >= 0, "main thread CPU time is readable after rememberMainThread");
    } catch (const std::exception &error) {
        std::printf("FAIL: process sampler threw: %s\n", error.what());
        ++g_failures;
    } catch (...) {
        std::printf("FAIL: process sampler threw\n");
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("process sampler: all checks passed\n");
        return 0;
    }
    std::printf("process sampler: %d check(s) failed\n", g_failures);
    return 1;
}
