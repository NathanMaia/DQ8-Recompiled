#include "launcher_tools.h"

#include "launcher_iso.h"
#include "launcher_pipeline.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <chrono>
#include <fstream>
#include <system_error>
#include <thread>

namespace dq8::launcher {
namespace {
#if defined(_WIN32)
constexpr char kSearchSeparator = ';';
constexpr const char *kPythonProgram = "python.exe";
#else
constexpr char kSearchSeparator = ':';
constexpr const char *kPythonProgram = "python3";
#endif
// A checkout's upscaler, where the developer puts it: the release's own path. Only Windows' program is an .exe.
#if defined(_WIN32)
constexpr const char *kCheckoutUpscaler = "tools/upscaler/realesrgan-ncnn-vulkan.exe";
#else
constexpr const char *kCheckoutUpscaler = "tools/upscaler/realesrgan-ncnn-vulkan";
#endif
// The HD art locator, beside the game's settings.ini; src/ui/hdart_job.cpp reads it.
constexpr const char *kLocatorFile = "hdart-tools.txt";
#if defined(_WIN32)
// ERROR_SHARING_VIOLATION: another process has the locator open, so the rename over it must wait.
constexpr int kSharingViolation = 32; // the file to rename is open
constexpr int kAccessDenied = 5;      // the file it replaces is open
constexpr int kRenameRetries = 20; // 20 tries 50 ms apart: about a second at most
constexpr auto kRenameWait = std::chrono::milliseconds(50);
bool heldByReader(const std::error_code &ec) {
    return ec.category() == std::system_category() && (ec.value() == kSharingViolation || ec.value() == kAccessDenied);
}
#endif

std::string home() {
    if (const char *value = SDL_getenv("HOME"))
        return value;
    if (const char *value = SDL_getenv("USERPROFILE"))
        return value;
    return {};
}

std::string versionText(const std::vector<int> &version) {
    std::string text;
    for (size_t i = 0; i < version.size(); ++i)
        text += (i ? "." : "") + std::to_string(version[i]);
    return text;
}

ToolCheck probe(const char *name, const char *purpose, const std::vector<std::string> &args,
                const ChildEnvironment &environment, std::initializer_list<int> minimum = {}) {
    ToolCheck check{name, purpose};
    const std::string output = probeOutput(args, environment);
    if (output.empty())
        return check;
    check.found = true;
    const std::vector<int> version = parseVersion(output);
    check.version = version.empty() ? output : versionText(version);
    if (minimum.size() != 0u && !versionAtLeast(version, minimum)) {
        std::string needed;
        for (const int part : minimum)
            needed += (needed.empty() ? "" : ".") + std::to_string(part);
        check.problem = "Version " + needed + " or newer is needed.";
    }
    return check;
}

#if defined(__linux__)
// ID and ID_LIKE from /etc/os-release, which name the package manager.
std::string distribution() {
    std::ifstream file("/etc/os-release");
    std::string line, id, like;
    while (std::getline(file, line)) {
        const auto take = [&](const char *key, std::string &out) {
            const std::string prefix = std::string(key) + "=";
            if (line.rfind(prefix, 0) == 0u) {
                out = line.substr(prefix.size());
                out.erase(std::remove(out.begin(), out.end(), '"'), out.end());
            }
        };
        take("ID", id);
        take("ID_LIKE", like);
    }
    return id + " " + like;
}
#endif
} // namespace

std::vector<int> parseVersion(const std::string &text) {
    std::vector<int> version;
    size_t i = 0;
    while (i < text.size() && !std::isdigit(static_cast<unsigned char>(text[i])))
        ++i;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
        int part = 0;
        while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])))
            part = part * 10 + (text[i++] - '0');
        version.push_back(part);
        if (i + 1u < text.size() && text[i] == '.' && std::isdigit(static_cast<unsigned char>(text[i + 1u])))
            ++i;
        else
            break;
    }
    return version;
}

bool versionAtLeast(const std::vector<int> &version, std::initializer_list<int> minimum) {
    size_t i = 0;
    for (const int wanted : minimum) {
        const int have = i < version.size() ? version[i] : 0;
        if (have != wanted)
            return have > wanted;
        ++i;
    }
    return true;
}

FoundProgram firstWorkingProgram(const std::vector<std::pair<std::string, std::filesystem::path>> &candidates,
                                 const std::function<std::string(const std::filesystem::path &)> &works) {
    for (const auto &[origin, path] : candidates) {
        std::error_code ec;
        if (path.empty() || !std::filesystem::is_regular_file(path, ec) ||
            posixRuntimeDir(pathUtf8(path.parent_path())))
            continue;
        const std::string version = works(path);
        if (!version.empty())
            return FoundProgram{path, origin, version};
    }
    return {};
}

bool ToolReport::ready() const {
    return std::all_of(tools.begin(), tools.end(), [](const ToolCheck &tool) { return tool.optional || tool.usable(); });
}

std::vector<std::string> extraToolDirs() {
    const std::string user = home();
    std::vector<std::string> dirs;
#if defined(__APPLE__)
    dirs = {"/opt/homebrew/bin", "/opt/homebrew/sbin", "/usr/local/bin"};
#elif defined(_WIN32)
    dirs = {"C:\\Program Files\\CMake\\bin"};
    if (const char *local = SDL_getenv("LOCALAPPDATA"))
        dirs.push_back(std::string(local) + "\\Microsoft\\WinGet\\Links");
#else
    dirs = {"/usr/local/bin"};
#endif
    if (!user.empty())
        dirs.push_back(pathUtf8(utf8Path(user) / ".local" / "bin"));
    return dirs;
}

namespace {
#if defined(_WIN32)
std::string vswherePath() {
    const char *programFiles = SDL_getenv("ProgramFiles(x86)");
    return std::string(programFiles && *programFiles ? programFiles : "C:\\Program Files (x86)") +
           "\\Microsoft Visual Studio\\Installer\\vswhere.exe";
}

// Runs vcvars64.bat to check whether Visual Studio actually locates a Windows SDK.
ToolCheck checkWindowsSdk(const ChildEnvironment &environment, const std::string &install) {
    ToolCheck sdk{"Windows SDK", "Windows headers and libraries"};
    if (install.empty())
        return sdk;
    std::error_code ec;
    const std::filesystem::path script =
        std::filesystem::temp_directory_path(ec) / ("dq8-launcher-sdk-" + std::to_string(SDL_GetTicksNS()) + ".bat");
    if (ec)
        return sdk;
    {
        std::ofstream bat(script, std::ios::binary | std::ios::trunc);
        // An inherited developer prompt must not mask a missing Windows SDK.
        bat << "@echo off\r\n"
               "set \"WindowsSdkDir=\"\r\n"
               "set \"WindowsSDKVersion=\"\r\n"
               "call \"%DQ8_LAUNCHER_VCVARS%\" >nul 2>&1 || exit /b 1\r\n"
               "if not defined WindowsSdkDir exit /b 2\r\n"
               "if defined WindowsSDKVersion echo(%WindowsSDKVersion%\r\n"
               "echo found\r\n"
               "exit /b 0\r\n";
    }
    ChildEnvironment probeEnv = environment;
    probeEnv.set.emplace_back("DQ8_LAUNCHER_VCVARS", install + "\\VC\\Auxiliary\\Build\\vcvars64.bat");
    const std::string output = probeOutput({"cmd.exe", "/d", "/c", pathUtf8(script)}, probeEnv);
    std::filesystem::remove(script, ec);
    sdk.version = parseWindowsSdkVersion(output);
    sdk.found = !sdk.version.empty();
    return sdk;
}
#endif

// What no release can carry: Apple's SDK, Microsoft's, a distribution's.
ToolCheck checkCompiler(const ChildEnvironment &environment) {
#if defined(_WIN32)
    ToolCheck compiler{"Visual Studio C++", "Compiles the game"};
    const std::string found = probeOutput({vswherePath(), "-latest", "-products", "*", "-requires",
                                           "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property",
                                           "installationVersion"},
                                          environment);
    compiler.found = !found.empty();
    compiler.version = found;
    return compiler;
#else
#if defined(__APPLE__)
    // Without the Command Line Tools, running c++ itself pops Apple's installer.
    if (probeOutput({"xcode-select", "-p"}, environment).empty())
        return ToolCheck{"C++ compiler", "Compiles the game"};
#endif
    return probe("C++ compiler", "Compiles the game", {"c++", "--version"}, environment);
#endif
}

#if defined(__linux__)
ToolCheck checkWindowHeaders() {
    ToolCheck check{"Window headers", "X11 and OpenGL, for the game's window"};
    std::string missing;
    for (const std::string &header : missingWindowHeaders("/usr/include"))
        missing += (missing.empty() ? "" : ", ") + header;
    check.found = missing.empty();
    check.version = missing.empty() ? "found" : "";
    // As the problem, which Tools wraps: SteamOS can lack every one of them.
    if (!missing.empty())
        check.problem = "Missing " + missing;
    return check;
}

// Runs a distribution's package command with its password prompt, when it has one.
std::optional<InstallAction> packageAction(const LinuxInstall &install, const ChildEnvironment &environment) {
    if (install.command.empty() || probeOutput({"pkexec", "--version"}, environment).empty())
        return std::nullopt;
    return InstallAction{"Install for me", install.explanation, {"pkexec", "sh", "-c", install.command}};
}
#endif

const char *includedPurpose(const std::string &name) {
    if (name == "Python")
        return "Translates the game code";
    if (name == "CMake")
        return "Configures the build";
    if (name == "Ninja")
        return "Runs the build";
    if (name == "pkgconf")
        return "Finds SDL3 and FFmpeg";
    if (name == "SDL3")
        return "Window, graphics, sound and controllers";
    if (name == "FFmpeg")
        return "Plays the movies";
    return "";
}
} // namespace

std::vector<std::string> missingWindowHeaders(const std::filesystem::path &include) {
    // The game's window comes from raylib, whose GLFW builds against these:
    // every header its X11 code includes, and one from each package those
    // need in turn (libxrender, libxfixes), in the order of linuxInstall's
    // packages. A distribution that ships its packages without their headers
    // gets them back one package at a time.
    std::vector<std::string> missing;
    for (const char *header :
         {"X11/X.h", "X11/Xmd.h", "X11/keysym.h", "X11/extensions/XKB.h", "X11/Xlib.h", "X11/Xatom.h",
          "X11/Xresource.h", "X11/cursorfont.h", "X11/XKBlib.h", "X11/extensions/shape.h",
          "X11/extensions/Xrender.h", "X11/extensions/Xfixes.h", "X11/extensions/Xrandr.h",
          "X11/extensions/Xinerama.h", "X11/Xcursor/Xcursor.h", "X11/extensions/XInput2.h", "GL/gl.h"}) {
        std::error_code ec;
        if (!std::filesystem::exists(include / header, ec))
            missing.emplace_back(header);
    }
    return missing;
}

LinuxInstall linuxInstall(const std::string &distribution, bool payload) {
    const auto is = [&](const char *name) { return distribution.find(name) != std::string::npos; };
    LinuxInstall install;
    install.instructions = "Your distribution's packages provide them.";
    install.explanation = "Your system asks for your password, then installs them.";
    // The packages of missingWindowHeaders' headers, in its order.
    const std::string arch = " xorgproto libx11 libxext libxrender libxfixes libxrandr libxinerama libxcursor libxi "
                             "libglvnd";
    if (is("steamos")) {
        // An Arch whose packages are installed without their headers, on a
        // read-only system: --needed would skip every one of them.
        install.command = "steamos-devmode enable --no-prompt && pacman -S --noconfirm gcc glibc linux-api-headers" +
                          arch + (payload ? "" : " cmake ninja python pkgconf sdl3 ffmpeg alsa-lib");
        install.instructions = "SteamOS comes without a compiler or its libraries' headers, and keeps its system "
                               "files read-only. Its developer mode unlocks them. A SteamOS update undoes all of "
                               "this, and they need installing again.";
        install.explanation = "SteamOS asks for your password (set one with passwd in Konsole if you never did), "
                              "turns on its developer mode, then installs them.";
    } else if (is("debian") || is("ubuntu")) {
        install.command = std::string("apt-get update && apt-get install -y ") +
                          (payload ? "g++" : "cmake ninja-build python3 g++ pkg-config libsdl3-dev libavcodec-dev "
                                             "libavformat-dev libavutil-dev libswresample-dev libswscale-dev "
                                             "libasound2-dev") +
                          " x11proto-dev libx11-dev libxext-dev libxrender-dev libxfixes-dev libxrandr-dev "
                          "libxinerama-dev libxcursor-dev libxi-dev libgl-dev";
    } else if (is("fedora") || is("rhel")) {
        install.command = std::string("dnf install -y ") +
                          (payload ? "gcc-c++" : "cmake ninja-build python3 gcc-c++ pkgconf SDL3-devel "
                                                 "ffmpeg-free-devel alsa-lib-devel") +
                          " xorg-x11-proto-devel libX11-devel libXext-devel libXrender-devel libXfixes-devel "
                          "libXrandr-devel libXinerama-devel libXcursor-devel libXi-devel mesa-libGL-devel";
    } else if (is("arch")) {
        install.command = std::string("pacman -S --needed --noconfirm ") +
                          (payload ? "gcc" : "cmake ninja python gcc pkgconf sdl3 ffmpeg alsa-lib") + " mesa" + arch;
    } else {
        install.instructions = "Install the tools above with your distribution's package manager, then check again.";
    }
    return install;
}

ToolCheck includedTool(const std::string &name, const std::string &version) {
    ToolCheck tool{name, includedPurpose(name)};
    tool.found = true;
    tool.included = true;
    tool.version = version;
    return tool;
}

InstallAction commandLineToolsInstall() {
    return InstallAction{"Install the Command Line Tools",
                         "Apple's installer opens; accept it, and it downloads them in a few minutes.",
                         {"xcode-select", "--install"}, true};
}

std::string parseWindowsSdkVersion(const std::string &output) {
    const char *whitespace = " \t\r\n";
    const size_t first = output.find_first_not_of(whitespace);
    if (first == std::string::npos)
        return {};
    size_t last = output.find_last_not_of(whitespace);
    std::string version = output.substr(first, last - first + 1u);
    while (!version.empty() && (version.back() == '\\' || version.back() == '/'))
        version.pop_back();
    last = version.find_last_not_of(whitespace);
    if (last == std::string::npos)
        return {};
    version.resize(last + 1u);
    return version;
}

WindowsInstall windowsInstall(bool compilerMissing, bool sdkMissing, bool payload) {
    WindowsInstall install;
    if (compilerMissing) {
        if (payload) {
            install.command = "winget install --id Microsoft.VisualStudio.2022.BuildTools -e --override "
                              "\"--passive --wait --add Microsoft.VisualStudio.Workload.VCTools "
                              "--includeRecommended\"";
            install.instructions = "The compiler and Windows SDK come with Microsoft's Visual Studio Build Tools.";
        } else {
            install.command = "winget install Kitware.CMake Ninja-build.Ninja Python.Python.3.12 "
                              "Microsoft.VisualStudio.2022.BuildTools";
            install.instructions = "Paste this into a terminal. In the Visual Studio installer that follows, pick "
                                   "\"Desktop development with C++\" (with a Windows 10 or 11 SDK). SDL3 and FFmpeg "
                                   "come from vcpkg; see the wiki's Building page.";
        }
        install.action = InstallAction{
            "Install the Build Tools",
            "Windows asks for permission, then downloads several gigabytes. Pressing it accepts Microsoft's "
            "license terms for the Build Tools.",
            {"winget", "install", "--id", "Microsoft.VisualStudio.2022.BuildTools", "-e",
             "--accept-package-agreements", "--accept-source-agreements", "--override",
             "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"}};
    } else if (sdkMissing) {
        if (payload) {
            install.command = "winget install --id Microsoft.WindowsSDK.10.0.22621 -e";
            install.instructions = "Visual Studio has no Windows SDK. Install it here, or add a Windows 10 or 11 SDK "
                                   "in the Visual Studio Installer (Modify, then Individual components).";
        } else {
            install.command = "winget install Kitware.CMake Ninja-build.Ninja Python.Python.3.12 "
                              "Microsoft.WindowsSDK.10.0.22621";
            install.instructions = "Visual Studio has no Windows SDK. Install it here, or add a Windows 10 or 11 SDK "
                                   "in the Visual Studio Installer. SDL3 and FFmpeg come from vcpkg; see the wiki's "
                                   "Building page.";
        }
        install.action = InstallAction{
            "Install the Windows SDK",
            "Windows asks for permission, then downloads the Windows SDK. Pressing it accepts Microsoft's "
            "license terms for the Windows SDK.",
            {"winget", "install", "--id", "Microsoft.WindowsSDK.10.0.22621", "-e", "--accept-package-agreements",
             "--accept-source-agreements"}};
    } else {
        install.command = "winget install Kitware.CMake Ninja-build.Ninja Python.Python.3.12";
        install.instructions = "Paste this into a terminal. SDL3 and FFmpeg come from vcpkg; see the wiki's "
                               "Building page.";
    }
    return install;
}

#if defined(_WIN32)
std::string visualStudioInstallPath(const ChildEnvironment &environment) {
    return probeOutput({vswherePath(), "-latest", "-products", "*", "-requires",
                        "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"},
                       environment);
}

namespace {
// The folders of a PATH-style list, in order; empty entries left out.
std::vector<std::filesystem::path> searchFolders(const std::string &searchPath) {
    std::vector<std::filesystem::path> folders;
    for (size_t start = 0; start <= searchPath.size();) {
        size_t end = searchPath.find(';', start);
        if (end == std::string::npos)
            end = searchPath.size();
        const std::string dir = searchPath.substr(start, end - start);
        start = end + 1u;
        if (!dir.empty())
            folders.push_back(utf8Path(dir));
    }
    return folders;
}

// Every line a command prints, or empty when it fails.
std::string outputText(const std::vector<std::string> &args, const ChildEnvironment &environment) {
    std::string text, error;
    const std::atomic<bool> never{false};
    const int code = runProcess(args, environment, [&](const std::string &line) { text += line + "\n"; }, never, error);
    return code == 0 ? text : std::string();
}

// The Tools row for a program found by its full path, or a missing one.
ToolCheck foundTool(const char *name, const char *purpose, const FoundProgram &program) {
    ToolCheck check{name, purpose};
    if (program.path.empty())
        return check;
    check.found = true;
    check.version = program.version;
    check.path = pathUtf8(program.path);
    check.purpose += " (" + program.origin + ")";
    return check;
}
} // namespace

WindowsBuildTools windowsBuildTools(const ChildEnvironment &environment, const Payload *payload) {
    using Candidates = std::vector<std::pair<std::string, std::filesystem::path>>;
    const std::string install = visualStudioInstallPath(environment);
    Candidates cmake, ninja;
    if (payload) {
        cmake.emplace_back("the release", payload->cmakeBin / "cmake.exe");
        ninja.emplace_back("the release", payload->ninjaBin / "ninja.exe");
    }
    if (!install.empty()) {
        // Visual Studio's C++ tools bring both, in Common7 beside its IDE.
        const std::filesystem::path tools =
            utf8Path(install) / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake";
        cmake.emplace_back("Visual Studio", tools / "CMake" / "bin" / "cmake.exe");
        ninja.emplace_back("Visual Studio", tools / "Ninja" / "ninja.exe");
    }
    const char *programFiles = SDL_getenv("ProgramFiles");
    cmake.emplace_back("Program Files", utf8Path(programFiles && *programFiles ? programFiles : "C:\\Program Files") /
                                            "CMake" / "bin" / "cmake.exe");
    for (const std::filesystem::path &folder : searchFolders(joinedPath(environment.extraPath))) {
        cmake.emplace_back("PATH", folder / "cmake.exe");
        ninja.emplace_back("PATH", folder / "ninja.exe");
    }

    // CMake must be a Windows build: a Cygwin or MSYS one has none of the NMake generators.
    const auto cmakeWorks = [&](const std::filesystem::path &program) -> std::string {
        const std::vector<int> version = parseVersion(probeOutput({pathUtf8(program), "--version"}, environment));
        if (version.empty() || !versionAtLeast(version, {3, 24}))
            return {};
        const std::string generators = outputText({pathUtf8(program), "-E", "capabilities"}, environment);
        if (generators.find("\"NMake Makefiles\"") == std::string::npos)
            return {};
        return versionText(version);
    };
    const auto ninjaWorks = [&](const std::filesystem::path &program) -> std::string {
        const std::vector<int> version = parseVersion(probeOutput({pathUtf8(program), "--version"}, environment));
        return version.empty() ? std::string() : versionText(version);
    };
    WindowsBuildTools tools;
    tools.cmake = firstWorkingProgram(cmake, cmakeWorks);
    tools.ninja = firstWorkingProgram(ninja, ninjaWorks);
    return tools;
}
#endif

ToolReport checkTools(const ChildEnvironment &environment, const Payload *payload) {
    ToolReport report;
    report.tools.push_back(checkCompiler(environment));
#if defined(_WIN32)
    report.tools.push_back(checkWindowsSdk(
        environment, report.tools.front().usable() ? visualStudioInstallPath(environment) : std::string()));
#elif defined(__linux__)
    report.tools.push_back(checkWindowHeaders());
#endif
    if (payload) {
        for (const auto &[name, version] : payload->versions)
            report.tools.push_back(includedTool(name, version));
    } else {
#if defined(_WIN32)
        // The copies a build runs, not whichever PATH finds first.
        const WindowsBuildTools built = windowsBuildTools(environment, nullptr);
        report.tools.push_back(foundTool("CMake", "Configures the build", built.cmake));
        report.tools.push_back(foundTool("Ninja", "Runs the build", built.ninja));
#else
        report.tools.push_back(probe("CMake", "Configures the build", {"cmake", "--version"}, environment, {3, 24}));
        report.tools.push_back(probe("Ninja", "Runs the build", {"ninja", "--version"}, environment));
#endif
#if defined(_WIN32)
        ToolCheck python =
            probe("Python", "Translates the game code", {"py", "-3", "--version"}, environment, {3, 10});
        if (!python.found)
            python = probe("Python", "Translates the game code", {"python", "--version"}, environment, {3, 10});
        report.tools.push_back(python);
#else
        report.tools.push_back(
            probe("Python", "Translates the game code", {"python3", "--version"}, environment, {3, 10}));
        report.tools.push_back(
            probe("pkg-config", "Finds SDL3 and FFmpeg", {"pkg-config", "--version"}, environment));
        report.tools.push_back(probe("SDL3", "Window, graphics, sound and controllers",
                                     {"pkg-config", "--modversion", "sdl3"}, environment, {3, 2}));
        report.tools.push_back(probe("FFmpeg", "Plays the movies; without it they show garbage",
                                     {"pkg-config", "--modversion", "libavcodec"}, environment));
        report.tools.back().optional = true;
#endif
#if defined(__APPLE__)
        // Homebrew's LLVM stays off the build's PATH, where its clang++ would
        // replace Apple's; CMake finds llvm-ar there by itself, and without it
        // splits the archive.
        ChildEnvironment llvm = environment;
        llvm.extraPath.insert(llvm.extraPath.end(), {"/opt/homebrew/opt/llvm/bin", "/usr/local/opt/llvm/bin"});
        report.tools.push_back(probe("LLVM", "Archives the compiled game faster", {"llvm-ar", "--version"}, llvm));
        report.tools.back().optional = true;
#endif
    }

    if (report.ready())
        return report;
    [[maybe_unused]] const bool compilerMissing = !report.tools.front().usable();
#if defined(__APPLE__)
    if (compilerMissing) {
        report.installCommand = "xcode-select --install";
        report.instructions = "The compiler comes with Apple's Command Line Tools.";
        report.install = commandLineToolsInstall();
    } else if (probeOutput({"brew", "--version"}, environment).empty()) {
        report.instructions = "Install Homebrew from brew.sh, then come back and check again.";
    } else {
        report.installCommand = "brew install cmake ninja pkgconf sdl3 ffmpeg llvm python";
        report.instructions = "Homebrew can install the rest.";
        report.install = InstallAction{"Install with Homebrew", "Homebrew installs them; it takes a while.",
                                       {"brew", "install", "cmake", "ninja", "pkgconf", "sdl3", "ffmpeg", "llvm",
                                        "python"}};
    }
#elif defined(_WIN32)
    const bool sdkMissing = report.tools.size() > 1u && !report.tools[1].usable();
    const WindowsInstall install = windowsInstall(compilerMissing, sdkMissing, payload != nullptr);
    report.installCommand = install.command;
    report.instructions = install.instructions;
    report.install = install.action;
    // Visual Studio's C++ tools bring CMake and Ninja, so say that before the command.
    const auto usable = [&](const char *name) {
        return std::any_of(report.tools.begin(), report.tools.end(),
                           [&](const ToolCheck &tool) { return tool.name == name && tool.usable(); });
    };
    if (!payload && !compilerMissing && !sdkMissing && (!usable("CMake") || !usable("Ninja")))
        report.instructions = "Visual Studio is installed without CMake or Ninja: add \"C++ CMake tools for Windows\" "
                              "in the Visual Studio Installer, or paste the command below into a terminal. SDL3 and "
                              "FFmpeg come from vcpkg; see the wiki's Building page.";
#else
    const LinuxInstall install = linuxInstall(distribution(), payload != nullptr);
    report.installCommand = install.command.empty() ? std::string() : "sudo sh -c '" + install.command + "'";
    report.instructions = install.instructions;
    report.install = packageAction(install, environment);
#endif
    return report;
}

std::filesystem::path findProgram(const std::string &name, const std::string &searchPath) {
    size_t start = 0;
    while (start <= searchPath.size()) {
        size_t end = searchPath.find(kSearchSeparator, start);
        if (end == std::string::npos)
            end = searchPath.size();
        const std::string dir = searchPath.substr(start, end - start);
        start = end + 1u;
        // A Cygwin or MSYS program is never the one a build uses, whatever its folder is called.
        if (dir.empty() || posixRuntimeDir(dir))
            continue;
        const std::filesystem::path candidate = utf8Path(dir) / utf8Path(name);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec))
            continue;
#if defined(_WIN32)
        // Windows' alias for python.exe lives in WindowsApps; it opens the Store and runs nothing.
        std::string folder = pathUtf8(candidate.parent_path().filename());
        std::transform(folder.begin(), folder.end(), folder.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (folder == "windowsapps")
            continue;
#endif
        return candidate;
    }
    return {};
}

HdArtTools writeHdArtTools(const std::filesystem::path &settingsFile, const Payload *payload,
                           const std::filesystem::path &checkout, std::string &error,
                           const std::filesystem::path &unpacked) {
    std::filesystem::path python, source, upscaler, models;
    std::string version;
    if (payload && !unpacked.empty() && runsFromAppImage()) {
        // The AppImage's mount goes away with the launcher, and a generator may outlive it: the locator names
        // the copies that unpackPayload made beside the unpacked source.
        const HdArtCopies copies = hdArtCopies(*payload, unpacked);
        if (!copies.ready)
            return HdArtTools::NotConfigured;
        python = copies.python;
        source = unpacked;
        upscaler = copies.upscaler;
        models = copies.models;
        version = payload->version;
    } else if (payload) {
        python = payload->python;
        source = payload->source;
        upscaler = payload->upscaler;
        models = payload->models;
        version = payload->version;
    } else {
        // A checkout runs on the system's Python; its upscaler counts only where the developer put it.
        python = findProgram(kPythonProgram, joinedPath(extraToolDirs()));
        source = checkout;
        std::error_code ec;
        const std::filesystem::path own = checkout / kCheckoutUpscaler;
        if (std::filesystem::is_regular_file(own, ec)) {
            upscaler = own;
            models = own.parent_path() / "models";
        }
        if (python.empty() || upscaler.empty())
            return HdArtTools::NotConfigured;
    }

    const std::filesystem::path folder = settingsFile.parent_path();
    std::error_code ec;
    if (!folder.empty())
        std::filesystem::create_directories(folder, ec);
    // The HD movie tools, written on Windows only, where making movies is available. The build puts ffmpeg and the
    // cleaner beside the game's executable, in the source it is made from: the unpacked source, or the checkout when
    // there is none.
    std::string movieKeys;
#if defined(_WIN32)
    const std::filesystem::path repo = unpacked.empty() ? checkout : unpacked;
    const std::filesystem::path ffmpeg = gamePath(repo).parent_path() / "ffmpeg.exe";
    const std::filesystem::path cleaner = gamePath(repo).parent_path() / "dq8-movie-cleaner.exe";
    movieKeys = "movies_script=" + pathUtf8(source / "tools" / "hdmovies" / "gerar_filmes.py") + "\n" +
                "ffmpeg=" + pathUtf8(ffmpeg) + "\n" + "movie_cleaner=" + pathUtf8(cleaner) + "\n";
#endif
    const std::filesystem::path file = folder / kLocatorFile;
    // Written beside the old one and renamed over it, so the reader never sees half a file.
    const std::filesystem::path temporary = folder / (std::string(kLocatorFile) + ".tmp");
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out << "# Written by the DQ8Recomp launcher at each start.\n"
            << "python=" << pathUtf8(python) << '\n'
            << "script=" << pathUtf8(source / "tools" / "hdtex" / "gerar_pacote.py") << '\n'
            << "upscaler=" << pathUtf8(upscaler) << '\n'
            << "models=" << pathUtf8(models) << '\n'
            << movieKeys << "version=" << version << '\n';
        out.close();
        if (!out) {
            error = "Cannot write " + pathUtf8(temporary) + ".";
            return HdArtTools::Failed;
        }
    }
    std::filesystem::rename(temporary, file, ec);
#if defined(_WIN32)
    // A reader that holds the locator for a moment (a virus scanner, the search indexer) makes the rename fail. It
    // is tried again for a short time, and only for the two errors an open file gives.
    for (int retry = 0; heldByReader(ec) && retry < kRenameRetries; ++retry) {
        std::this_thread::sleep_for(kRenameWait);
        std::filesystem::rename(temporary, file, ec);
    }
#endif
    if (ec) {
        error = "Cannot replace " + pathUtf8(file) + ": " + ec.message();
        std::filesystem::remove(temporary, ec);
        return HdArtTools::Failed;
    }
    return HdArtTools::Written;
}

} // namespace dq8::launcher
