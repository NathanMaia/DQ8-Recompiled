#include "launcher_cli.h"

#include "launcher_iso.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <string>
#include <system_error>

namespace dq8::launcher {
namespace {
const char *const kUsage =
    "usage: dq8-launcher [--repo DIR] [--disc ISO] [--workspace DIR] [--jobs N]\n"
    "                    [--build | --prepare | --snapshot DIR | --preview DIR | --smoke]\n"
    "                    [--play [-- GAME ARGUMENTS]]";

// "--name value" or "--name=value" at args[at]. With the separate form, `at`
// moves on to the value. False when args[at] is another option, or when the
// separate form has no value after it.
bool takeValue(const std::vector<std::string> &args, size_t &at, const std::string &name, std::string &value) {
    const std::string &arg = args[at];
    if (arg == name) {
        if (at + 1u >= args.size())
            return false;
        value = args[++at];
        return true;
    }
    if (arg.size() > name.size() && arg.compare(0, name.size(), name) == 0 && arg[name.size()] == '=') {
        value = arg.substr(name.size() + 1u);
        return true;
    }
    return false;
}

// A count of zero or more; zero is the default, as it is everywhere else.
bool parseJobs(const std::string &text, int &jobs) {
    int value = 0;
    const char *end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc() || ptr != end || value < 0)
        return false;
    jobs = value;
    return true;
}

// Line breaks would split a line the launcher prints, so they are dropped.
std::string withoutLineBreaks(const std::string &text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text)
        if (c != '\r' && c != '\n')
            out += c;
    return out;
}
} // namespace

CommandLine parseCommandLine(const std::vector<std::string> &args) {
    CommandLine cmd;
    std::vector<std::string> unknown, afterDashes;
    bool dashes = false, badJobs = false;
    for (size_t at = 0; at < args.size(); ++at) {
        const std::string &arg = args[at];
        if (arg == "--") {
            dashes = true;
            afterDashes.assign(args.begin() + static_cast<std::ptrdiff_t>(at) + 1, args.end());
            break;
        }
        std::string value;
        if (arg == "--build")
            cmd.build = true;
        else if (arg == "--prepare")
            cmd.prepare = true;
        else if (arg == "--play")
            cmd.play = true;
        else if (arg == "--smoke")
            cmd.smoke = true;
        else if (arg == "--help")
            cmd.help = true;
        else if (takeValue(args, at, "--repo", value))
            cmd.repo = value;
        else if (takeValue(args, at, "--disc", value))
            cmd.disc = value;
        else if (takeValue(args, at, "--workspace", value))
            cmd.workspace = value;
        else if (takeValue(args, at, "--snapshot", value))
            cmd.snapshotDir = value;
        else if (takeValue(args, at, "--preview", value))
            cmd.previewDir = value;
        else if (takeValue(args, at, "--jobs", value)) {
            if (!parseJobs(value, cmd.jobs))
                badJobs = true;
        } else
            unknown.push_back(arg);
    }

    if (cmd.play)
        cmd.gameArgs = unknown;
    cmd.gameArgs.insert(cmd.gameArgs.end(), afterDashes.begin(), afterDashes.end());
    if (cmd.help || badJobs || (!cmd.play && (dashes || !unknown.empty())))
        cmd.error = kUsage;
    return cmd;
}

std::string progressLine(double fraction, const std::string &text) {
    std::string shown;
    if (!(fraction > 0.0))
        shown = "0";
    else if (fraction >= 1.0)
        shown = "1";
    else {
        // Whole thousandths, built from digits: a locale's decimal comma never comes in.
        const long long thousandths = std::llround(fraction * 1000.0);
        if (thousandths <= 0)
            shown = "0";
        else if (thousandths >= 1000)
            shown = "1";
        else {
            const std::string digits = std::to_string(thousandths);
            shown = "0." + std::string(3u - digits.size(), '0') + digits;
        }
    }
    return "progress " + shown + " " + withoutLineBreaks(text);
}

std::string wrongInputLine(const std::string &id, const std::string &reason) {
    return "wrong-input " + withoutLineBreaks(id) + " " + withoutLineBreaks(reason);
}

std::string prepareStatus(const std::array<StageState, kStageCount> &stages) {
    for (size_t i = 0; i < kStageCount; ++i) {
        const StageState &stage = stages[i];
        if (stage.status != StageState::Status::Running)
            continue;
        std::string text = stageTitle(static_cast<Stage>(i));
        if (!stage.detail.empty())
            text += ": " + stage.detail;
        if (stage.remaining >= 0.0)
            text += ", about " + std::to_string(std::llround(stage.remaining / 60.0)) + " min left";
        return text;
    }
    for (size_t i = kStageCount; i-- > 0u;) {
        const StageState::Status status = stages[i].status;
        if (status == StageState::Status::Done || status == StageState::Status::Skipped)
            return stageTitle(static_cast<Stage>(i));
    }
    return "Starting";
}

std::vector<std::string> toolProblemLines(const ToolReport &report) {
    std::vector<std::string> lines;
    const std::string &text = report.instructions;
    for (size_t start = 0; start <= text.size();) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
            lines.push_back(line);
        start = end + 1u;
    }
    if (!report.installCommand.empty())
        lines.push_back(report.installCommand);

    std::string missing;
    for (const ToolCheck &tool : report.tools) {
        if (tool.optional || tool.usable())
            continue;
        if (!missing.empty())
            missing += ", ";
        missing += tool.name;
        if (!tool.problem.empty())
            missing += " (" + tool.problem + ")";
    }
    if (!missing.empty())
        lines.push_back("Missing: " + missing + ". Install them, then try again.");
    return lines;
}

int guestExitStatus(int code) {
#if defined(_WIN32)
    return code;
#else
    return code < 0 ? 128 + (-code) : code;
#endif
}

std::filesystem::path recompLauncherData(const char *value) {
    if (!value)
        return {};
    const std::string text = value;
    if (text.find_first_not_of(" \t\r\n") == std::string::npos)
        return {};
    return utf8Path(text);
}

std::filesystem::path launcherIniPath(const std::filesystem::path &data, const std::filesystem::path &prefFolder) {
    return (data.empty() ? prefFolder : data) / "launcher.ini";
}

std::string workspaceFor(const std::string &cli, const std::filesystem::path &data, const std::string &saved,
                         const std::string &fallback) {
    if (!cli.empty())
        return cli;
    if (!data.empty())
        return pathUtf8(data);
    if (!saved.empty())
        return saved;
    return fallback;
}

} // namespace dq8::launcher
