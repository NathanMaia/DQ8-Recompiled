// Checks for the host probes, run on the real machine. The probes must never
// throw. A path resolves to its volume whether it exists or not, and an empty
// path reads nothing. On Windows the OS, CPU, memory and free space are filled.

#include "diag/host_info.h"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

int g_failures = 0;

void check(bool passed, const char *what) {
    if (!passed) {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    }
}

const char *kindName(dq8::diag::DriveKind kind) {
    switch (kind) {
    case dq8::diag::DriveKind::Ssd:
        return "Ssd";
    case dq8::diag::DriveKind::Hdd:
        return "Hdd";
    case dq8::diag::DriveKind::Network:
        return "Network";
    default:
        return "Unknown";
    }
}

}  // namespace

int main() {
    namespace fs = std::filesystem;
    using dq8::diag::DriveInfo;
    using dq8::diag::DriveKind;
    using dq8::diag::SystemInfo;

    try {
        const fs::path here = fs::current_path();
        const DriveInfo local = dq8::diag::readDriveInfo(here);
        check(local.totalBytes > 0, "local volume: total size is filled");
        check(local.freeBytes <= local.totalBytes, "local volume: free space fits in the total");
        std::printf("host info: local drive kind %s\n", kindName(local.kind));

        const DriveInfo relative = dq8::diag::readDriveInfo(fs::path("."));
        check(relative.label == local.label && relative.totalBytes == local.totalBytes,
              "relative path: same volume as the current folder");

        const DriveInfo missing = dq8::diag::readDriveInfo(here / "dq8-diag-missing" / "disc.iso");
        check(missing.label == local.label && missing.totalBytes == local.totalBytes,
              "missing path: same volume as its first existing folder");

        const DriveInfo empty = dq8::diag::readDriveInfo(fs::path{});
        check(empty.label.empty() && empty.totalBytes == 0 && empty.freeBytes == 0 && empty.kind == DriveKind::Unknown,
              "empty path: nothing is read");

        // Neither path exists and no folder above them is a volume root: the
        // probe must still return without throwing.
        (void)dq8::diag::readDriveInfo(fs::path("dq8-diag-no-such-root") / "x");
        (void)dq8::diag::readDriveInfo(fs::path("dq8-diag-no-such-root") / "x" / "y" / "z.bin");

        const SystemInfo system = dq8::diag::readSystemInfo();
        check(system.threads > 0, "system: thread count is filled");
#if defined(_WIN32)
        check(std::string_view(system.os).starts_with("Windows"), "Windows: OS name is filled");
        check(!system.cpu.empty(), "Windows: CPU name is filled");
        check(system.cores > 0 && system.threads >= system.cores, "Windows: core and thread counts are filled");
        check(system.memoryTotal > 0 && system.memoryFree > 0 && system.memoryFree <= system.memoryTotal,
              "Windows: memory is filled");
        check(!local.label.empty(), "Windows: volume label is filled");
        check(local.freeBytes > 0, "Windows: free space is filled");
#elif defined(__linux__)
        check(!system.os.empty(), "Linux: OS name is filled");
        check(system.memoryTotal > 0, "Linux: memory is filled");
#endif
    } catch (const std::exception &error) {
        std::printf("FAIL: host probe threw: %s\n", error.what());
        ++g_failures;
    } catch (...) {
        std::printf("FAIL: host probe threw\n");
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("host info: all checks passed\n");
        return 0;
    }
    std::printf("host info: %d check(s) failed\n", g_failures);
    return 1;
}
