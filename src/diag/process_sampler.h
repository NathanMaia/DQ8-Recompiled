// CPU time and memory of this process, split by the thread that does each job.
// A CPU time that cannot be read is negative (and unreadable memory is zero),
// so the log prints "desconhecido" for it.
#pragma once

#include <cstdint>

namespace dq8::diag {

struct ProcessSample {
    double cpuSeconds = -1, ee = -1, vu1 = -1, gs = -1, main = -1;
    uint64_t memoryBytes = 0;
};

// Called once from the thread that runs main(), so its CPU time can be reported.
void rememberMainThread();

ProcessSample sampleProcess();

}  // namespace dq8::diag
