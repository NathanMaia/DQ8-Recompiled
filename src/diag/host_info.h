// Host facts for the session log: the OS, the CPU, the memory and the drive a
// path is on. Reading them never throws; a value that cannot be read keeps its
// default.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace dq8::diag {

struct SystemInfo {
    std::string os, cpu;
    int cores = 0, threads = 0;
    uint64_t memoryTotal = 0, memoryFree = 0;
};

enum class DriveKind { Unknown, Ssd, Hdd, Network };

struct DriveInfo {
    std::string label;
    DriveKind kind = DriveKind::Unknown;
    uint64_t freeBytes = 0, totalBytes = 0;
};

SystemInfo readSystemInfo();

// The volume holding path. A relative path is made absolute, and a path that
// does not exist yet is looked up in its first existing parent folder.
DriveInfo readDriveInfo(const std::filesystem::path &path);

}  // namespace dq8::diag
