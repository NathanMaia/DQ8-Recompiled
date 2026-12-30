// Host facts for the session log: the OS, the CPU, the memory and the volume a
// path is on. Each probe reads what the system offers and leaves a field empty
// or zero when it cannot; none of them throws. Windows and Linux are read; other
// systems only report the thread count.
#include "diag/host_info.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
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
#include <winioctl.h>

#include <bit>
#include <cwchar>
#elif defined(__linux__)
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>

#include <fstream>
#include <sstream>
#endif

namespace dq8::diag {
namespace {

// Trims spaces and line breaks from both ends.
std::string trim(const std::string &text) {
    constexpr std::string_view kSpace = " \t\r\n\f\v";
    const std::size_t first = text.find_first_not_of(kSpace);
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = text.find_last_not_of(kSpace);
    return text.substr(first, last - first + 1);
}

// The first of path and its parents that exists, or empty when none does. A
// relative path is made absolute first. Errors end the search without throwing.
std::filesystem::path existingEntry(const std::filesystem::path &path) {
    if (path.empty()) {
        return {};
    }
    std::error_code error;
    std::filesystem::path probe = std::filesystem::absolute(path, error);
    if (error) {
        return {};
    }
    while (!std::filesystem::exists(probe, error)) {
        std::filesystem::path parent = probe.parent_path();
        if (parent.empty() || parent == probe) {
            return {};
        }
        probe = std::move(parent);
    }
    return probe;
}

#if defined(_WIN32)

// Layout of RTL_OSVERSIONINFOW, declared here so that <winternl.h> is not needed.
struct OsVersionInfo {
    ULONG structSize;
    ULONG majorVersion;
    ULONG minorVersion;
    ULONG buildNumber;
    ULONG platformId;
    WCHAR csdVersion[128];
};

using RtlGetVersionFn = LONG(WINAPI *)(OsVersionInfo *);

constexpr const wchar_t *kWindowsKey = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
constexpr const wchar_t *kCpuKey = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";

std::string toUtf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int length = static_cast<int>(text.size());
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(), size, nullptr, nullptr);
    return out;
}

// A REG_SZ value of HKEY_LOCAL_MACHINE, or empty when it cannot be read.
std::wstring readRegistryString(const wchar_t *subkey, const wchar_t *name) {
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, subkey, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes == 0) {
        return {};
    }
    // One spare character keeps room for the terminator the registry adds.
    std::wstring value(bytes / sizeof(wchar_t) + 1, L'\0');
    DWORD capacity = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, subkey, name, RRF_RT_REG_SZ, nullptr, value.data(), &capacity) !=
        ERROR_SUCCESS) {
        return {};
    }
    value.resize(std::wcslen(value.c_str()));
    return value;
}

// A REG_DWORD value of HKEY_LOCAL_MACHINE, or zero.
DWORD readRegistryDword(const wchar_t *subkey, const wchar_t *name) {
    DWORD value = 0;
    DWORD bytes = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, subkey, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) != ERROR_SUCCESS) {
        return 0;
    }
    return value;
}

// "Windows 11 24H2 (build 26100.2605)"; plain "Windows" when the version call
// is not available.
std::string windowsName() {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const FARPROC procedure = ntdll != nullptr ? GetProcAddress(ntdll, "RtlGetVersion") : nullptr;
    if (procedure == nullptr) {
        return "Windows";
    }
    OsVersionInfo version{};
    version.structSize = sizeof(version);
    if (reinterpret_cast<RtlGetVersionFn>(procedure)(&version) != 0) {
        return "Windows";
    }

    // Windows 11 reports major version 10 with build numbers from 22000 on.
    std::string family;
    if (version.majorVersion == 10) {
        family = version.buildNumber >= 22000 ? "11" : "10";
    } else {
        family = std::to_string(version.majorVersion);
    }
    std::string name = "Windows " + family;
    const std::wstring display = readRegistryString(kWindowsKey, L"DisplayVersion");
    if (!display.empty()) {
        name += " " + toUtf8(display);
    }
    name += " (build " + std::to_string(version.buildNumber);
    if (const DWORD ubr = readRegistryDword(kWindowsKey, L"UBR"); ubr != 0) {
        name += "." + std::to_string(ubr);
    }
    name += ")";
    return name;
}

// The processor architecture the OS runs on, named as the log writes it.
std::string nativeArchitecture() {
    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    switch (info.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64:
        return "x86_64";
    case PROCESSOR_ARCHITECTURE_ARM64:
        return "arm64";
    case PROCESSOR_ARCHITECTURE_INTEL:
        return "x86";
    default:
        return {};
    }
}

// Physical cores and logical processors. Each core record lists its logical
// processors in one mask per processor group.
void readProcessorCounts(SystemInfo &info) {
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    if (length == 0) {
        return;
    }
    std::vector<std::byte> buffer(length);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
                                          reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer.data()),
                                          &length)) {
        return;
    }

    int cores = 0;
    int threads = 0;
    std::size_t offset = 0;
    // The records differ in size; each one starts with Relationship and Size.
    while (offset + 2 * sizeof(DWORD) <= length) {
        const auto *entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer.data() + offset);
        if (entry->Size == 0 || offset + entry->Size > length) {
            break;
        }
        if (entry->Relationship == RelationProcessorCore) {
            ++cores;
            for (WORD group = 0; group < entry->Processor.GroupCount; ++group) {
                threads += std::popcount(static_cast<unsigned long long>(entry->Processor.GroupMask[group].Mask));
            }
        }
        offset += entry->Size;
    }
    if (cores > 0) {
        info.cores = cores;
    }
    if (threads > 0) {
        info.threads = threads;
    }
}

void readPlatformSystem(SystemInfo &info) {
    info.os = windowsName();
    const std::string architecture = nativeArchitecture();
    if (!architecture.empty()) {
        info.os += ", " + architecture;
    }
    info.cpu = trim(toUtf8(readRegistryString(kCpuKey, L"ProcessorNameString")));
    readProcessorCounts(info);

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) {
        info.memoryTotal = memory.ullTotalPhys;
        info.memoryFree = memory.ullAvailPhys;
    }
}

// The kind of disk behind an open device: no seek penalty is an SSD, a seek
// penalty is a hard disk, and a failed query is unknown. The device is opened
// with no access rights, so no administrator rights are needed.
DriveKind seekPenaltyKind(const std::wstring &device) {
    const HANDLE handle =
        CreateFileW(device.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return DriveKind::Unknown;
    }

    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR penalty{};
    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &penalty,
                                    sizeof(penalty), &returned, nullptr);
    CloseHandle(handle);
    if (!ok || returned < sizeof(penalty)) {
        return DriveKind::Unknown;
    }
    return penalty.IncursSeekPenalty ? DriveKind::Hdd : DriveKind::Ssd;
}

void readPlatformDrive(const std::filesystem::path &entry, DriveInfo &info) {
    // The volume root, such as "C:\", for the entry. The buffer is the largest
    // path Windows allows, since a mount point can be deep.
    std::wstring root(32768, L'\0');
    if (!GetVolumePathNameW(entry.c_str(), root.data(), static_cast<DWORD>(root.size()))) {
        return;
    }
    root.resize(std::wcslen(root.c_str()));
    if (root.empty()) {
        return;
    }

    // The label has no trailing separator: "C:", "\\server\share".
    std::wstring volume = root;
    if (volume.size() > 1 && volume.back() == L'\\') {
        volume.pop_back();
    }
    info.label = toUtf8(volume);

    const std::wstring_view view = root;
    const bool uncPath = view.starts_with(L"\\\\") && !view.starts_with(L"\\\\?\\") && !view.starts_with(L"\\\\.\\");
    if (view.starts_with(L"\\\\?\\UNC\\") || uncPath || GetDriveTypeW(root.c_str()) == DRIVE_REMOTE) {
        info.kind = DriveKind::Network;
    } else if (volume.size() == 2 && volume[1] == L':') {
        info.kind = seekPenaltyKind(L"\\\\.\\" + volume);
    } else {
        info.kind = seekPenaltyKind(volume);
    }

    ULARGE_INTEGER available{};
    ULARGE_INTEGER total{};
    if (GetDiskFreeSpaceExW(root.c_str(), &available, &total, nullptr)) {
        info.freeBytes = static_cast<uint64_t>(available.QuadPart);
        info.totalBytes = static_cast<uint64_t>(total.QuadPart);
    }
}

#elif defined(__linux__)

// The value of a "KEY: value kB" line in /proc/meminfo, in bytes; zero when
// the line is missing. The key includes its colon.
uint64_t meminfoBytes(std::string_view key) {
    std::ifstream file("/proc/meminfo");
    std::string line;
    while (std::getline(file, line)) {
        if (std::string_view(line).starts_with(key)) {
            std::istringstream fields(line.substr(key.size()));
            uint64_t kilobytes = 0;
            if (fields >> kilobytes) {
                return kilobytes * 1024;
            }
            return 0;
        }
    }
    return 0;
}

// PRETTY_NAME from an os-release file, without its quotes; empty when absent.
std::string osReleaseName(const char *path) {
    constexpr std::string_view kKey = "PRETTY_NAME=";
    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line)) {
        if (!std::string_view(line).starts_with(kKey)) {
            continue;
        }
        std::string value = trim(line.substr(kKey.size()));
        if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) {
            value = value.substr(1, value.size() - 2);
        }
        return value;
    }
    return {};
}

// Model name, logical processors and physical cores from /proc/cpuinfo. A
// physical core is a unique pair of (physical id, core id).
void readCpuInfo(SystemInfo &info) {
    std::ifstream file("/proc/cpuinfo");
    std::string line;
    std::set<std::pair<std::string, std::string>> cores;
    std::string physical;
    std::string core;
    int processors = 0;
    auto endBlock = [&] {
        if (!physical.empty() && !core.empty()) {
            cores.emplace(physical, core);
        }
        physical.clear();
        core.clear();
    };
    while (std::getline(file, line)) {
        if (trim(line).empty()) {
            endBlock();
            continue;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        const std::string key = trim(line.substr(0, colon));
        const std::string value = trim(line.substr(colon + 1));
        if (key == "processor") {
            endBlock();
            ++processors;
        } else if (key == "model name" && info.cpu.empty()) {
            info.cpu = value;
        } else if (key == "physical id") {
            physical = value;
        } else if (key == "core id") {
            core = value;
        }
    }
    endBlock();

    if (processors > 0) {
        info.threads = processors;
    }
    if (!cores.empty()) {
        info.cores = static_cast<int>(cores.size());
    }
}

void readPlatformSystem(SystemInfo &info) {
    std::string sysname;
    std::string machine;
    struct utsname names{};
    if (uname(&names) == 0) {
        sysname = names.sysname;
        machine = names.machine;
    }

    std::string name = osReleaseName("/etc/os-release");
    if (name.empty()) {
        name = osReleaseName("/usr/lib/os-release");
    }
    if (name.empty()) {
        name = sysname;
    }
    info.os = name;
    if (!machine.empty()) {
        info.os += (name.empty() ? "" : ", ") + machine;
    }

    readCpuInfo(info);
    info.memoryTotal = meminfoBytes("MemTotal:");
    info.memoryFree = meminfoBytes("MemAvailable:");
}

// Free and total space come from statvfs. The kind comes from the block device
// behind the file system: its sysfs entry says whether it is rotational. A
// partition uses the flag of its disk. The label is the device name, such as
// "sda1".
void readPlatformDrive(const std::filesystem::path &entry, DriveInfo &info) {
    struct statvfs space{};
    if (statvfs(entry.c_str(), &space) == 0) {
        const uint64_t unit = space.f_frsize != 0 ? space.f_frsize : space.f_bsize;
        info.totalBytes = static_cast<uint64_t>(space.f_blocks) * unit;
        info.freeBytes = static_cast<uint64_t>(space.f_bavail) * unit;
    }

    struct stat status{};
    if (stat(entry.c_str(), &status) != 0) {
        return;
    }
    char device[64];
    std::snprintf(device, sizeof(device), "/sys/dev/block/%u:%u", major(status.st_dev), minor(status.st_dev));
    std::error_code error;
    std::filesystem::path folder = std::filesystem::canonical(device, error);
    if (error) {
        return;
    }
    info.label = folder.filename().string();
    if (std::filesystem::exists(folder / "partition", error)) {
        folder = folder.parent_path();
    }

    std::ifstream rotational(folder / "queue" / "rotational");
    char flag = '\0';
    if (!(rotational >> flag)) {
        return;
    }
    if (flag == '1') {
        info.kind = DriveKind::Hdd;
    } else if (flag == '0') {
        info.kind = DriveKind::Ssd;
    }
}

#else

// Other systems: no OS, CPU, memory or drive values are read yet.
void readPlatformSystem(SystemInfo &) {}

void readPlatformDrive(const std::filesystem::path &, DriveInfo &) {}

#endif

}  // namespace

SystemInfo readSystemInfo() {
    SystemInfo info;
    try {
        info.threads = static_cast<int>(std::thread::hardware_concurrency());
        readPlatformSystem(info);
    } catch (...) {
        // Keep the values read before the failure.
    }
    return info;
}

DriveInfo readDriveInfo(const std::filesystem::path &path) {
    DriveInfo info;
    try {
        const std::filesystem::path entry = existingEntry(path);
        if (!entry.empty()) {
            readPlatformDrive(entry, info);
        }
    } catch (...) {
        return DriveInfo{};
    }
    return info;
}

}  // namespace dq8::diag
