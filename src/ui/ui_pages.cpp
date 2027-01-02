// The settings window's pages and the menu's other windows.
#include "ui/ui_overlay.h"

#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "ui/ui_style.h"
#include "ui/ui_widgets.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

namespace dq8::ui {
namespace {
using gfx::PadInput;

constexpr const char *kTimes = "\xC3\x97"; // U+00D7, spelled out for compilers without /utf-8
constexpr Icon kPageIcons[] = {Icon::Display, Icon::Gear, Icon::Folder, Icon::Film,
                               Icon::Sound, Icon::Controls, Icon::Interface};
static_assert(std::size(kPageIcons) == static_cast<size_t>(SettingsPage::Count));
constexpr const char *kProjectUrl = "https://github.com/NathanMaia/DQ8-Recompiled";
constexpr const char *kIssuesUrl = "https://github.com/NathanMaia/DQ8-Recompiled/issues";

constexpr ImGuiWindowFlags kDialogFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                          ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                                          ImGuiWindowFlags_AlwaysAutoResize;

ImVec4 color(ImU32 packed) { return ImGui::ColorConvertU32ToFloat4(packed); }

// A round "x" in a window's corner.
bool closeButton(const char *id) {
    const float size = ImGui::GetFrameHeight();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(size, size), ImGuiButtonFlags_EnableNav);
    const ImVec2 center(pos.x + size * 0.5f, pos.y + size * 0.5f);
    ImDrawList *list = ImGui::GetWindowDrawList();
    if (ImGui::IsItemHovered())
        list->AddCircleFilled(center, size * 0.5f, palette::kHover);
    drawIcon(list, Icon::Close, center, size * 0.62f,
             ImGui::IsItemHovered() ? palette::kText : palette::kTextMuted);
    return pressed;
}

// A window's title row: icon, title, and a close button at the right end.
void dialogHeader(Icon kind, const char *title, bool *open) {
    icon(kind, em(1.4f), palette::kGold);
    ImGui::SameLine(0.0f, em(0.6f));
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    if (open) {
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::GetFrameHeight());
        if (closeButton("##close"))
            *open = false;
    }
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x, at.y + em(0.15f)),
                                        ImVec2(at.x + ImGui::GetContentRegionAvail().x, at.y + em(0.15f)),
                                        withAlpha(palette::kGold, 0.35f), 1.0f);
    ImGui::Dummy(ImVec2(0.0f, em(0.5f)));
}

void centerNextWindow() {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
}

// `joiner` sits between the keys: "+" for a chord, "/" for either of them.
void shortcutRow(const char *const *keys, int count, const char *what, const char *joiner = "+") {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    for (int key = 0; key < count; ++key) {
        if (key != 0) {
            ImGui::SameLine(0.0f, em(0.3f));
            ImGui::AlignTextToFramePadding();
            mutedText("%s", joiner);
            ImGui::SameLine(0.0f, em(0.3f));
        }
        keycap(keys[key]);
    }
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(what);
}

std::string conflictWith(const gfx::PadConfig &config, PadInput input, bool keyboard,
                         const gfx::PadBinding &binding) {
    if (!binding.bound())
        return {};
    for (size_t other = 0; other < gfx::kPadInputCount; ++other) {
        if (static_cast<PadInput>(other) == input)
            continue;
        for (const auto &candidate : config.slots(static_cast<PadInput>(other), keyboard))
            if (candidate == binding)
                return gfx::padInputName(static_cast<PadInput>(other));
    }
    return {};
}

// The HD art and HD movies sections' helpers: their numbers and their text.
unsigned long long wide(uint64_t value) { return static_cast<unsigned long long>(value); }

// "m:ss", or "h:mm:ss" from an hour on.
std::string clockText(uint64_t ms) {
    const uint64_t seconds = ms / 1000u;
    char text[32];
    if (seconds >= 3600u)
        std::snprintf(text, sizeof(text), "%llu:%02llu:%02llu", wide(seconds / 3600u), wide(seconds / 60u % 60u),
                      wide(seconds % 60u));
    else
        std::snprintf(text, sizeof(text), "%llu:%02llu", wide(seconds / 60u), wide(seconds % 60u));
    return text;
}

// The local time of day in seconds from midnight: the clock the HD movies page works its "ready around" times from.
double localSecondsOfDay() {
    const std::time_t time = std::time(nullptr);
    const std::tm *local = std::localtime(&time);
    return local ? local->tm_hour * 3600.0 + local->tm_min * 60.0 + local->tm_sec : 0.0;
}

// The time of day `ms` from `now`, to the nearest minute: "14:26".
std::string readyAround(double now, uint64_t ms) {
    const double minutes = (now + static_cast<double>(ms) / 1000.0) / 60.0;
    return hdmovies::clockAt(static_cast<uint64_t>(std::llround(minutes)) * 60u);
}

// The screen shape a setting asks for. 4:3 and 16:9 are fixed; the others follow the game's own Screen Size.
hdmovies::ShapeSetting shapeSettingOf(gfx::SdlGpuAspect aspect) {
    switch (aspect) {
    case gfx::SdlGpuAspect::Standard: return hdmovies::ShapeSetting::Standard;
    case gfx::SdlGpuAspect::Wide: return hdmovies::ShapeSetting::Wide;
    case gfx::SdlGpuAspect::Auto:
    case gfx::SdlGpuAspect::Native:
    case gfx::SdlGpuAspect::Stretch: break;
    }
    return hdmovies::ShapeSetting::Follow;
}

// The frames a movies run still has to make: the movies it selected that are not made yet, the movie in progress
// counted from the frame it has reached.
uint64_t runFramesLeft(const hdart::Snapshot &job) {
    uint64_t left = 0;
    for (const std::string &rel : job.movies.selected) {
        if (std::find(job.movies.made.begin(), job.movies.made.end(), rel) != job.movies.made.end())
            continue;
        for (const hdmovies::Movie &movie : hdmovies::catalogue()) {
            if (rel != movie.rel)
                continue;
            const uint64_t done = job.movies.current == rel ? std::min<uint64_t>(job.movies.frame, movie.frames) : 0;
            left += movie.frames - done;
        }
    }
    return left;
}

// The time a movies run has left, counted as its page counts it: the generator's estimate when it gives one, else the
// frames still to make at the run's pace. False while no movie of the run is left.
bool runTimeLeft(const hdart::Snapshot &job, uint64_t &ms) {
    const uint64_t frames = runFramesLeft(job);
    if (frames == 0)
        return false;
    const uint64_t pace = job.movies.msPerFrame ? job.movies.msPerFrame : hdmovies::kReferenceMsPerFrame;
    ms = job.hasEta ? job.etaMs : frames * pace;
    return true;
}

// The end of a movies job's log, which the page's Show details shows. The generator writes gerador.log in its work
// folder; the client keeps that name private, so it is repeated here. The file can be read while the generator runs.
std::string readLogTail(const std::string &moviesDir) {
    constexpr std::streamoff kTail = 16384;
    if (moviesDir.empty())
        return std::string();
    std::ifstream file(hdart::pathFromUtf8(moviesDir) / "_trabalho" / "gerador.log", std::ios::binary);
    if (!file)
        return std::string();
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    file.seekg(size > kTail ? size - kTail : 0, std::ios::beg);
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    return text;
}

// An entry of the settings menu shows a job's percentage while the job works, and nothing otherwise.
std::string workPercent(const hdart::Snapshot &job) {
    const bool working = hdart::isWorking(job.state) && !job.interrupted;
    return working && job.percent >= 0 ? std::to_string(job.percent) + "%" : std::string();
}

// The job's "done/total" detail, when it has one.
bool splitCounts(const std::string &text, uint64_t &done, uint64_t &total) {
    const size_t slash = text.find('/');
    if (slash == std::string::npos)
        return false;
    done = std::strtoull(text.c_str(), nullptr, 10);
    total = std::strtoull(text.c_str() + slash + 1, nullptr, 10);
    return true;
}

// "1 image", "956 images".
std::string imageCount(uint64_t count) { return std::to_string(count) + (count == 1 ? " image" : " images"); }

#if !defined(_WIN32)
// A folder as the file URL SDL_OpenURL takes: spaces and other characters are escaped, and a Windows drive
// gets the leading slash a file URL needs. The folder is absolute.
std::string folderUrl(const std::string &folder) {
    std::string generic = folder;
    std::replace(generic.begin(), generic.end(), '\\', '/');
    if (generic.empty() || generic.front() != '/')
        generic.insert(generic.begin(), '/');
    std::string url = "file://";
    for (const unsigned char c : generic) {
        if (std::isalnum(c) || std::strchr("-._~/:", c) != nullptr) {
            url += static_cast<char>(c);
        } else {
            char escaped[4];
            std::snprintf(escaped, sizeof(escaped), "%%%02X", c);
            url += escaped;
        }
    }
    return url;
}
#endif

// Shows a folder in the file manager, making it first when it is missing. False when it cannot be shown.
bool openFolder(const std::string &folder) {
    std::error_code error;
    std::filesystem::path path = std::filesystem::absolute(hdart::pathFromUtf8(folder), error);
    if (error)
        return false;
    std::filesystem::create_directories(path, error);
    if (!std::filesystem::is_directory(path, error))
        return false;
#if defined(_WIN32)
    // The shell decodes a file URL's %XX one byte at a time, not as UTF-8, so Windows gets the path itself.
    // The trailing separator keeps it from opening a program of the same name beside the folder.
    path /= "";
    path.make_preferred();
    return SDL_OpenURL(hdart::pathToUtf8(path).c_str());
#else
    return SDL_OpenURL(folderUrl(hdart::pathToUtf8(path)).c_str());
#endif
}

// Why HD art cannot be made here, for the player. The generator's own reason is technical.
const char *unavailableText(const hdart::Tools &tools) {
#if !defined(_WIN32) && !defined(__linux__)
    (void)tools;
    return "Making HD art is not available on this system.";
#else
    if (!tools.found)
        return "To make HD art here, open the DQ8Recomp launcher once, then restart the game.";
    if (tools.upscaler.empty()) {
#if defined(_WIN32)
        return "A file for making HD art is missing (an antivirus may have removed it). "
               "Download DQ8Recomp again, open the launcher, then restart the game.";
#else
        return "Making HD art is not available on this system.";
#endif
    }
    return "Some files for making HD art are missing. Open the DQ8Recomp launcher, then restart the game.";
#endif
}

// A paragraph that wraps at the width it is given: in `colour`, or muted when it is 0.
void paragraph(const std::string &text, ImU32 colour = 0) {
    ImGui::PushTextWrapPos(0.0f);
    if (colour != 0)
        ImGui::TextColored(color(colour), "%s", text.c_str());
    else
        mutedText("%s", text.c_str());
    ImGui::PopTextWrapPos();
}

} // namespace

void Overlay::drawSettingsWindow() {
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    const ImVec2 area = viewport->WorkSize;
    const ImVec2 size(std::min(area.x - em(2.0f), em(54.0f)), std::min(area.y - em(2.0f), em(37.0f)));
    centerNextWindow();
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    if (m_focusSettings) {
        ImGui::SetNextWindowFocus();
        m_focusSettings = false;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em(1.2f), em(1.0f)));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                   ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoScrollWithMouse;
    if (beginWindow("Settings##dq8", nullptr, flags)) {
        dialogHeader(Icon::Crown, "Settings", &m_settingsOpen);

        const float navWidth = em(12.5f);
        ImGui::BeginChild("##nav", ImVec2(navWidth, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
        // The HD art and HD movies entries show a job's percentage while it works, and a check once their part is done.
        const hdart::Snapshot artJob = readHdArt().snapshot;
        const HdMoviesReading moviesJob = readHdMovies();
        const bool artDone = artJob.state == hdart::State::Done && artJob.failed == 0;
        const bool moviesDone =
            hdmovies::view(moviesJob.problem.empty(), moviesJob.snapshot, moviesJob.folder,
                           hdmovies::defaultShape(shapeSettingOf(m_settings.display.aspect), gameWide())) ==
            hdmovies::View::Ready;
        for (int page = 0; page < static_cast<int>(SettingsPage::Count); ++page) {
            const SettingsPage which = static_cast<SettingsPage>(page);
            std::string status;
            bool done = false;
            if (which == SettingsPage::HdArt) {
                status = workPercent(artJob);
                done = artDone;
            } else if (which == SettingsPage::HdMovies) {
                status = workPercent(moviesJob.snapshot);
                done = moviesDone;
            }
            if (navItem(kSettingsPageNames[page], kPageIcons[page], m_page == which,
                        status.empty() ? nullptr : status.c_str(), done))
                m_page = which;
        }
        const float footer = ImGui::GetTextLineHeightWithSpacing() * 2.0f;
        if (ImGui::GetContentRegionAvail().y > footer) {
            ImGui::SetCursorPosY(ImGui::GetWindowHeight() - footer);
            ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.84f);
            mutedText("DQ8Recomp %s", m_host.version.c_str());
            mutedText("Changes save automatically");
            ImGui::PopFont();
        }
        ImGui::EndChild();

        ImGui::SameLine(0.0f, em(0.8f));
        const ImVec2 rule = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(ImVec2(rule.x, rule.y), ImVec2(rule.x, rule.y + ImGui::GetContentRegionAvail().y),
                                            IM_COL32(255, 255, 255, 34), 1.0f);
        ImGui::SetCursorScreenPos(ImVec2(rule.x + em(0.9f), rule.y));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        // A page drawn after another starts at its top, not where the last one was scrolled to.
        if (m_page != m_drawnPage) {
            ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));
            m_drawnPage = m_page;
        }
        ImGui::BeginChild("##page", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
        ImGui::PopStyleVar();
        // Leaves room for the scrollbar without the page touching it.
        ImGui::PushItemWidth(-em(0.6f));
        ImGui::Indent(em(0.1f));
        switch (m_page) {
        case SettingsPage::Display: drawDisplayPage(); break;
        case SettingsPage::Enhancements: drawEnhancementsPage(); break;
        case SettingsPage::HdArt: drawHdArtPage(); break;
        case SettingsPage::HdMovies: drawHdMoviesPage(); break;
        case SettingsPage::Sound: drawSoundPage(); break;
        case SettingsPage::Controls: drawControlsPage(); break;
        case SettingsPage::Interface: drawInterfacePage(); break;
        case SettingsPage::Count: break;
        }
        ImGui::Unindent(em(0.1f));
        ImGui::PopItemWidth();
        ImGui::Dummy(ImVec2(0.0f, em(0.5f)));
        ImGui::EndChild();

        // L1 and R1 turn the pages, as in the game's own menus.
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
            const int count = static_cast<int>(SettingsPage::Count);
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false))
                m_page = static_cast<SettingsPage>((static_cast<int>(m_page) + count - 1) % count);
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false))
                m_page = static_cast<SettingsPage>((static_cast<int>(m_page) + 1) % count);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void Overlay::drawDisplayPage() {
    sectionHeader("Window");
    if (beginSettings("window")) {
        settingRow("Mode");
        int mode = m_settings.fullscreen ? 1 : 0;
        static constexpr const char *kModes[] = {"Windowed", "Fullscreen"};
        if (segmented("mode", &mode, kModes, 2))
            setFullscreen(mode == 1);

        settingRow("Vertical sync", "Fast avoids tearing with less delay, where the system offers it.");
        static constexpr SDL_GPUPresentMode kPresent[] = {SDL_GPU_PRESENTMODE_VSYNC, SDL_GPU_PRESENTMODE_MAILBOX,
                                                         SDL_GPU_PRESENTMODE_IMMEDIATE};
        static constexpr const char *kSync[] = {"On", "Fast", "Off"};
        bool supported[3] = {true, m_backend.supportsPresentMode(kPresent[1]), m_backend.supportsPresentMode(kPresent[2])};
        int sync = 0;
        for (int index = 0; index < 3; ++index)
            if (m_settings.display.presentMode == kPresent[index])
                sync = index;
        if (segmented("sync", &sync, kSync, 3, supported)) {
            m_settings.display.presentMode = kPresent[sync];
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }
        endSettings();
    }

    sectionHeader("Picture");
    if (beginSettings("picture")) {
        settingRow("Internal resolution",
                   "Draws the game at a multiple of the PS2's own resolution. Above 1\xC3\x97 is slower for now.",
                   "Experimental");
        const uint32_t active = m_backend.activeResolutionScale();
        const uint32_t shown = m_pendingScale != 0u ? m_pendingScale : active;
        char preview[96];
        std::snprintf(preview, sizeof(preview), "%u%s   %u %s %u%s", shown, kTimes, 512u * shown, kTimes, 448u * shown,
                      m_pendingScale == 0u ? "" : pausing() ? "   when the game resumes" : "   applying...");
        if (ImGui::BeginCombo("##scale", preview)) {
            for (uint32_t scale = 1u; scale <= 8u; ++scale) {
                char item[64];
                std::snprintf(item, sizeof(item), "%u%s   %u %s %u%s", scale, kTimes, 512u * scale, kTimes,
                              448u * scale, scale == 1u ? "   (PS2)" : "");
                if (ImGui::Selectable(item, scale == shown))
                    requestScale(scale);
            }
            ImGui::EndCombo();
        }

        const char *aspectHelp = "";
        switch (m_settings.display.aspect) {
        case gfx::SdlGpuAspect::Auto: {
            const int wide = m_backend.gameWidescreen();
            aspectHelp = wide == 1   ? "Follows the game's Screen Size option: Wide Screen, 16:9."
                         : wide == 0 ? "Follows the game's Screen Size option: Normal, 4:3."
                                     : "Follows the game's Screen Size option; 4:3 until it is read.";
            break;
        }
        case gfx::SdlGpuAspect::Standard: aspectHelp = "The shape a television gave the game."; break;
        case gfx::SdlGpuAspect::Wide: aspectHelp = "For the game's Wide Screen option. Experimental for now."; break;
        case gfx::SdlGpuAspect::Native: aspectHelp = "Square pixels, as drawn; narrower than on a television."; break;
        case gfx::SdlGpuAspect::Stretch: aspectHelp = "Fills the window, whatever its shape."; break;
        }
        settingRow("Aspect ratio", aspectHelp, "Experimental");
        static constexpr const char *kAspects[] = {"Auto", "4:3", "16:9", "Native", "Stretch"};
        int aspect = static_cast<int>(m_settings.display.aspect);
        if (segmented("aspect", &aspect, kAspects, 5)) {
            m_settings.display.aspect = static_cast<gfx::SdlGpuAspect>(aspect);
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }

        static constexpr const char *kFilterHelp[] = {"Crisp pixels with no uneven columns, at any size.",
                                                      "Soft, smooth scaling.",
                                                      "Raw pixels; uneven unless the size is a whole multiple."};
        settingRow("Scaling filter", kFilterHelp[static_cast<int>(m_settings.display.filter)]);
        static constexpr const char *kFilters[] = {"Sharp", "Smooth", "Nearest"};
        int filter = static_cast<int>(m_settings.display.filter);
        if (segmented("filter", &filter, kFilters, 3)) {
            m_settings.display.filter = static_cast<gfx::SdlGpuFilter>(filter);
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }

        settingRow("Integer scaling", "Whole multiples of the picture's height: even lines, with borders.");
        if (toggle("integer", &m_settings.display.integerScale)) {
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }

        settingRow("Hide edge border", "Crops the one-pixel black frame the game draws around its picture, and stretches the rest over the same area.");
        if (toggle("edgeborder", &m_settings.display.hideEdgeBorder)) {
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }
        endSettings();
    }

    sectionHeader("CRT filter");
    if (beginSettings("crt")) {
        static constexpr const char *kCrtNames[] = {"Off", "Scanlines", "Mattias", "Hyllian", "NewPixie", "CRT-Consumer"};
        static constexpr const char *kCrtHelp[] = {
            "The PS2's own picture, with no CRT look.",
            "Plain dark lines between the rows of pixels.",
            "Glow, blur, colour fringes and scan lines, like an old TV.",
            "Thin scan lines that keep the picture sharp.",
            "Soft glow and scan lines.",
            "A home TV: glow, a colour mask and scan lines."};
        static_assert(std::size(kCrtHelp) == std::size(kCrtNames));
        const int crtFilter = static_cast<int>(m_settings.display.crt.filter);
        settingRow("Filter", kCrtHelp[crtFilter]);
        if (ImGui::BeginCombo("##crtfilter", kCrtNames[crtFilter])) {
            for (int index = 0; index < static_cast<int>(std::size(kCrtNames)); ++index)
                if (ImGui::Selectable(kCrtNames[index], index == crtFilter)) {
                    m_settings.display.crt.filter = static_cast<gfx::SdlGpuCrtFilter>(index);
                    m_backend.setDisplayOptions(m_settings.display);
                    markDirty();
                }
            ImGui::EndCombo();
        }

        // The rest only shows with a filter on.
        if (m_settings.display.crt.filter != gfx::SdlGpuCrtFilter::Off) {
            settingRow("Scanline strength", "How dark the lines are. 100% is the filter's own depth.");
            if (ImGui::SliderInt("##crtscanlines", &m_settings.display.crt.scanlines, 0, 200, "%d%%",
                                 ImGuiSliderFlags_AlwaysClamp)) {
                m_backend.setDisplayOptions(m_settings.display);
                markDirty();
            }

            settingRow("Brightness", "Overall brightness of the picture.");
            if (ImGui::SliderInt("##crtbrightness", &m_settings.display.crt.brightness, 50, 150, "%d%%",
                                 ImGuiSliderFlags_AlwaysClamp)) {
                m_backend.setDisplayOptions(m_settings.display);
                markDirty();
            }

            settingRow("Curvature", "Bends the picture like an old tube. 0% is flat.");
            if (ImGui::SliderInt("##crtcurvature", &m_settings.display.crt.curvature, 0, 100, "%d%%",
                                 ImGuiSliderFlags_AlwaysClamp)) {
                m_backend.setDisplayOptions(m_settings.display);
                markDirty();
            }

            settingRow("Lines", "Scan lines in the picture. More than the screen has room for fade out.");
            if (ImGui::SliderInt("##crtlines", &m_settings.display.crt.lines, 144, 480, "%d",
                                 ImGuiSliderFlags_AlwaysClamp)) {
                m_backend.setDisplayOptions(m_settings.display);
                markDirty();
            }

            settingRow("Animation", "Moving lines, noise and flicker. Only Scanlines, Mattias and NewPixie use it.");
            if (toggle("crtanimation", &m_settings.display.crt.animation)) {
                m_backend.setDisplayOptions(m_settings.display);
                markDirty();
            }
        }
        endSettings();
    }
}

void Overlay::drawEnhancementsPage() {
    sectionHeader("Image");
    if (beginSettings("image")) {
        settingRow("Supersampling", "Averages every rendered pixel when the internal resolution is above the screen's. No effect with the Nearest filter.");
        if (toggle("supersample", &m_settings.display.areaDownscale)) {
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }

        settingRow("Sharper picture", "Drops the PS2's line blending, a deflicker for TVs that only blurs on a monitor.");
        if (toggle("sharper", &m_settings.display.removeLineBlend)) {
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }

        settingRow("Anisotropic filtering", "Sharpens textures seen at a steep angle. Higher levels cost more.");
        static constexpr const char *kAnisotropyModes[] = {"Off", "2x", "4x", "8x", "16x"};
        int anisotropy = static_cast<int>(m_settings.display.anisotropy);
        if (segmented("anisotropic", &anisotropy, kAnisotropyModes, 5)) {
            m_settings.display.anisotropy = static_cast<gfx::SdlGpuAnisotropy>(anisotropy);
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }

        static constexpr const char *kSmooth2dHelp[] = {
            "Point sampling, as the PS2: sharp, pixelated text and portraits.",
            "Smooth curves over the text and portraits, at 2x or more.",
            "Smooth text and portraits with a crisper edge, at 2x or more.",
            "Pixel-art scaler for the 2D art: crisp diagonals, at 2x or more.",
            "Edge-aware scaler for the 2D art: smooth diagonals, at 2x or more."};
        settingRow("Smooth text and portraits", kSmooth2dHelp[static_cast<int>(m_settings.display.smooth2d)]);
        static constexpr const char *kSmooth2dModes[] = {"Off", "Bicubic", "Sharp", "MMPX", "ScaleFX"};
        static constexpr bool kSmooth2dUsable[] = {true, true, true, true, true};
        int smooth2d = static_cast<int>(m_settings.display.smooth2d);
        if (segmented("smooth2d", &smooth2d, kSmooth2dModes, 5, kSmooth2dUsable)) {
            m_settings.display.smooth2d = static_cast<gfx::SdlGpuSmooth2d>(smooth2d);
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }
        endSettings();
    }
}

// The HD art page, in four sections: what the pack holds, the two settings that show it, making it on this
// computer, and its files. The reading of the generator is taken once for the page.
void Overlay::drawHdArtPage() {
    const HdArtReading reading = readHdArt();
    if (hdart::jobWorking(reading.snapshot)) {
        // The job comes first while it works: its card says what the Status section would, and its Stop stays in view.
        drawHdArtMake(reading);

        sectionHeader("In the game");
        drawHdArtInGame();
    } else {
        sectionHeader("Status");
        drawHdArtStatus(reading.snapshot, reading.images);

        sectionHeader("In the game");
        drawHdArtInGame();

        sectionHeader("Make it on this computer");
        drawHdArtMake(reading);
    }

    sectionHeader("Files");
    drawHdArtFiles();
}

// Status: what the pack holds, as the last job left it. Nothing here reads the disk.
void Overlay::drawHdArtStatus(const hdart::Snapshot &job, uint64_t images) {
    uint64_t done = 0, total = 0;
    if (job.state == hdart::State::Done) {
        if (job.failed > 0)
            paragraph(imageCount(job.failed) + (job.failed == 1 ? " is missing." : " are missing."));
        else if (job.outdated)
            paragraph("Made with an older version. It still works.");
        else if (splitCounts(job.detail, done, total))
            paragraph("Installed: " + imageCount(done) + ", current version.");
        else
            paragraph("Installed, current version.");
    } else if (job.state == hdart::State::None) {
        paragraph(images > 0 ? "Installed: " + imageCount(images) + "." : std::string("Not installed yet."));
    } else {
        paragraph(images > 0 ? "Not finished. Installed: " + imageCount(images) + "." : std::string("Not finished."));
    }
    // A pack that is there but not shown: the setting that shows it is in the next section.
    if (images > 0 && !m_settings.display.hdTextures)
        paragraph("Turn on HD interface art below to see it.", palette::kWarn);
}

// In the game: the two settings that show the pack. Below them, one note for both when the internal
// resolution is 1x, with the button that sets 2x; the setting itself lives in Display.
void Overlay::drawHdArtInGame() {
    if (beginSettings("ingame")) {
        settingRow("HD interface art", "Sharper menus, icons, portraits and maps.");
        if (toggle("hdtextures", &m_settings.display.hdTextures)) {
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }

        settingRow("HD text", "Redraws the game's letters with a clean font.");
        if (toggle("hdfont", &m_settings.display.hdFont)) {
            m_backend.setDisplayOptions(m_settings.display);
            markDirty();
        }
        endSettings();
    }
    if (m_backend.activeResolutionScale() < 2u) {
        paragraph("Both need an internal resolution of 2x or more. It is set in Display, under Picture.",
                  palette::kWarn);
        if (iconButton("Use 2x", Icon::Display, true))
            requestScale(2u);
    }
}

HdArtReading Overlay::readHdArt() const {
    if (m_host.hdArtReading)
        return m_host.hdArtReading();
    HdArtReading reading;
    reading.available = m_hdArt->available();
    reading.problem = m_hdArt->problem();
    reading.tools = m_hdArt->tools();
    reading.snapshot = m_hdArt->snapshot();
    reading.images = m_hdArtImages.value_or(0);
    return reading;
}

void Overlay::showHdArt() { openSettings(SettingsPage::HdArt); }

void Overlay::showHdArtConfirm() { m_hdArtConfirming = true; }

void Overlay::startHdArt() {
    m_hdArtConfirming = false;
    if (!m_hdArt) {
        // Only a host with its own reading has no job, and that host cannot start one.
        m_hdArtError = "The HD art generator could not start.";
        return;
    }
    // The HD movies generator may be making movies in this game's folder: the art waits for it to end, checked now.
    if (hdart::packageBusy(moviesDir())) {
        m_hdArtError = "HD movies are being made. HD art can start when they end.";
        return;
    }
    std::string error;
    if (!m_hdArt->start(m_host.hdArtDataDir, m_host.hdArtPackageDir, error)) {
        m_hdArtError = error.empty() ? "The HD art generator could not start." : error;
        return;
    }
    m_hdArtError.clear();
    // Starting it turns HD interface art on: that is what the package is for.
    m_settings.display.hdTextures = true;
    m_backend.setDisplayOptions(m_settings.display);
    markDirty();
}

void Overlay::cancelHdArt() {
    m_hdArtConfirming = false;
    if (!m_hdArt)
        return;
    m_hdArtFeedbackJob = m_hdArt->snapshot().id;
    if (m_hdArt->cancel())
        m_hdArtCancelSent = true;
    else
        m_hdArtStopError = "The cancel request could not be written.";
}

void Overlay::forceStopHdArt() {
    if (!m_hdArt)
        return;
    m_hdArtFeedbackJob = m_hdArt->snapshot().id;
    std::string error;
    if (m_hdArt->forceStop(error)) {
        // The job is interrupted now: Continue resumes it from what is already made.
        m_hdArtStopError.clear();
        m_hdArtCancelSent = false;
    } else {
        m_hdArtStopError = error;
    }
}

// Refreshes the HD interface art while the generator makes images: at most every 2 s, and once more
// when the job ends. wantsFrames keeps frames coming while a job works, so this runs with the menu shut.
void Overlay::updateHdArt() {
    const hdart::Snapshot job = readHdArt().snapshot;
    if (job.id != m_hdArtJobId) {
        // Another job is shown now, so an error from an earlier start is no longer about it. No job
        // (id 0) keeps it: a failed start leaves none behind.
        if (hdart::startErrorOutdated(m_hdArtJobId, job.id))
            m_hdArtError.clear();
        m_hdArtJobId = job.id;
    }
    if (hdart::jobWorking(job) && !job.interrupted)
        m_hdArtConfirming = false;
    // The done count is read from the detail; PackRefresh uses it only while the job works.
    uint64_t done = 0, total = 0;
    std::optional<uint64_t> doneNow;
    if (splitCounts(job.detail, done, total))
        doneNow = done;
    // PackRefresh says which requests the backend gets this time.
    const hdart::PackRefresh::Ask ask = m_hdArtRefresh.step(job, doneNow, now());
    const bool pageShown = m_settingsOpen && m_page == SettingsPage::HdArt;
    if (ask.reload) {
        m_backend.requestHdTexturePackReload();
        m_hdArtImages.reset();
    }
    if (ask.refresh)
        m_backend.requestHdTexturePackRefresh();
    // Counted before the page is drawn: when it is opened, and after a job ends.
    if (pageShown && (!m_hdArtPageShown || !m_hdArtImages))
        m_hdArtImages = hdart::countPackImages(m_host.hdArtPackageDir);
    m_hdArtPageShown = pageShown;
}

// Make it on this computer: the generator's job, from its start to its end, and the buttons that start, stop
// and resume it. It is drawn from a reading of the job; nothing here reads the disk.
void Overlay::drawHdArtMake(const HdArtReading &reading) {
    const hdart::Snapshot &job = reading.snapshot;
    const bool stalled = job.interrupted;
    const bool running = hdart::isWorking(job.state) && !stalled;
    // Stalled while its lock is still held: the generator runs, but it has stopped reporting.
    const bool hung = stalled && job.alive;
    if (!hung || job.id != m_hdArtFeedbackJob) {
        // The Cancel and Force stop feedback belongs to a hung job only.
        m_hdArtCancelSent = false;
        m_hdArtStopError.clear();
    }
    if (!reading.available) {
        paragraph(unavailableText(reading.tools));
        paragraph("You can still use a pack made on another computer: see Files below.");
        return;
    }
    // HD art and HD movies take turns on this computer: a start waits while the other one makes its files.
    const bool moviesWorking = hdart::jobWorking(readHdMovies().snapshot);
    const auto startButton = [moviesWorking](const char *label, Icon kind, bool primary) {
        ImGui::BeginDisabled(moviesWorking);
        const bool pressed = iconButton(label, kind, primary);
        ImGui::EndDisabled();
        return pressed;
    };
    if (!running && !hung)
        paragraph("Uses your own copy of the game and your graphics card. Takes a few minutes and about 800 MB.");
    if (moviesWorking)
        paragraph("HD movies are being made. HD art can start when they end.", palette::kWarn);

    if (running) {
        ProgressCard info;
        if (job.state == hdart::State::Cancelling)
            info.title = "Stopping...";
        else if (job.hasEta)
            info.title = hdmovies::timeLeft(job.etaMs);
        else
            info.title = "Working...";
        if (job.hasEta && job.state != hdart::State::Cancelling)
            info.note = "Ready around " + readyAround(localSecondsOfDay(), job.etaMs) + ".";
        info.percent = job.percent;
        info.bar = true;
        uint64_t done = 0, total = 0;
        if (splitCounts(job.detail, done, total))
            info.stats.push_back({"Images done", std::to_string(done) + " of " + std::to_string(total)});
        info.stats.push_back({"Elapsed", clockText(job.elapsedMs)});
        if (job.stageCount > 0)
            info.stats.push_back({"Step", std::to_string(job.stageIndex) + " of " + std::to_string(job.stageCount)});
        // The stage the generator is in, under the card.
        const std::string stage = job.stage;
        progressCard("run", info, [stage] {
            if (!stage.empty())
                mutedText("Now: %s", stage.c_str());
        });
        ImGui::BeginDisabled(job.state == hdart::State::Cancelling);
        if (iconButton("Stop for now", Icon::Pause))
            cancelHdArt();
        ImGui::EndDisabled();
        ImGui::SameLine(0.0f, em(0.6f));
        paragraph("Finished images are kept. HD movies can start when this ends.");
    } else if (hung) {
        paragraph("The generator is not responding. It has not reported for " +
                      std::to_string(hdart::Heartbeat::kStallMs / 1000) + " seconds.",
                  palette::kWarn);
        paragraph("Force stop ends it. The images already made are kept.");
        if (m_hdArtCancelSent)
            paragraph("Cancel sent. It has not stopped yet, because the generator is not answering.",
                      palette::kWarn);
        const char *cancelLabel = "Cancel";
        if (job.state == hdart::State::Cancelling)
            cancelLabel = "Cancelling...";
        else if (m_hdArtCancelSent)
            cancelLabel = "Cancel sent";
        ImGui::BeginDisabled(job.state == hdart::State::Cancelling || m_hdArtCancelSent);
        if (iconButton(cancelLabel, Icon::Close))
            cancelHdArt();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (iconButton("Force stop", Icon::Warning))
            forceStopHdArt();
        if (!m_hdArtStopError.empty()) {
            paragraph(m_hdArtStopError, palette::kBad);
            // forceStop puts the by-hand hint in the errors where it applies; any other error gets it here.
            const std::string hint = hdart::manualStopHint();
            if (m_hdArtStopError.find(hint) == std::string::npos)
                paragraph(hint.substr(1), palette::kWarn);
        }
    } else if (m_hdArtConfirming) {
        paragraph("The game is running. Generating now can make it stutter, because both use the graphics card. "
                  "For a smooth game, close it and generate from the launcher instead.",
                  palette::kWarn);
        if (startButton("Generate now", Icon::Play, true))
            startHdArt();
        ImGui::SameLine();
        if (iconButton("Cancel", Icon::Close))
            m_hdArtConfirming = false;
    } else if (stalled || job.state == hdart::State::Cancelled) {
        paragraph(stalled ? "The generator has not reported for " + std::to_string(hdart::Heartbeat::kStallMs / 1000) +
                                " seconds, so it may have stopped."
                          : "Generation stopped before it finished.",
                  palette::kWarn);
        uint64_t done = 0, total = 0;
        if (splitCounts(job.detail, done, total))
            paragraph(std::to_string(done) + " of " + std::to_string(total) + " images done so far");
        if (startButton("Continue", Icon::Play, true))
            m_hdArtConfirming = true;
    } else if (job.state == hdart::State::Error) {
        paragraph("Generation failed.", palette::kBad);
        if (!job.error.empty())
            paragraph(job.error);
        if (job.failed > 0)
            paragraph(std::to_string(job.failed) + " images could not be made.");
        if (startButton("Try again", Icon::Reset, true))
            m_hdArtConfirming = true;
    } else if (job.state == hdart::State::Done) {
        if (job.failed > 0) {
            // The run ended, but some images were not made, or they were copied in incomplete.
            paragraph("HD art is incomplete: " + imageCount(job.failed) + (job.failed == 1 ? " is" : " are") +
                          " missing.",
                      palette::kWarn);
            paragraph("Make the missing images here, or import a more complete pack with the launcher.");
            if (startButton("Make missing images", Icon::Reset, true))
                m_hdArtConfirming = true;
        } else {
            paragraph("HD interface art is ready.", palette::kGood);
            if (hdart::offersUpdate(job)) {
                // Still usable. Update runs the generator again, which remakes only the images that are out of date.
                paragraph("It was made by an older version of the generator. It still works; update it to get the "
                          "current art.",
                          palette::kWarn);
                if (startButton("Update HD art", Icon::Reset, true))
                    m_hdArtConfirming = true;
            } else if (startButton("Generate again", Icon::Reset, false)) {
                m_hdArtConfirming = true;
            }
        }
    } else {
        paragraph("Starting it also turns on HD interface art.");
        if (startButton("Generate HD art", Icon::Play, true))
            m_hdArtConfirming = true;
    }
    // A failed start is shown under whichever state is drawn, until the job it followed changes.
    if (!running && !m_hdArtError.empty())
        paragraph(m_hdArtError, palette::kBad);
}

// Files: the pack's folder, a reload of the pack that the game reads again without a restart, and where a
// pack is moved between computers, which only the launcher does.
void Overlay::drawHdArtFiles() {
    const bool hasFolder = !m_host.hdArtPackageDir.empty();
    if (hasFolder)
        paragraph("Saved in " + m_host.hdArtPackageDir);
    ImGui::BeginDisabled(!hasFolder);
    if (iconButton("Open folder", Icon::Folder) && !openFolder(m_host.hdArtPackageDir))
        notify("The folder could not be opened", Icon::Warning);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (iconButton("Reload HD art", Icon::Reset)) {
        m_backend.requestHdTexturePackReload();
        m_hdArtImages = hdart::countPackImages(m_host.hdArtPackageDir);
        if (*m_hdArtImages > 0)
            notify("HD art reloaded", Icon::Check);
        else
            notify("No HD art found in this folder", Icon::Warning);
    }
    paragraph("To use a pack, import it with the launcher, or unzip it into this folder and press Reload HD art.");
    paragraph("To export a pack, use the launcher.");
}

// HD movies: the page, the reading it draws, and the run's start, stop and force stop. The body of the page is
// ui_movies.cpp's; this part reads the job and the folder, and does what the body asks for. The disk is read for the
// folder only, when the page opens or the job changes.
void Overlay::showHdMovies() { openSettings(SettingsPage::HdMovies); }

// The movies folder: mods/movies in the game's data folder, where the game plays them from. Empty when the data
// folder is not known.
std::string Overlay::moviesDir() const {
    if (m_host.hdArtDataDir.empty())
        return std::string();
    return hdart::pathToUtf8(hdart::pathFromUtf8(m_host.hdArtDataDir) / "mods" / "movies");
}

// The game's Screen Size: the one the game reports now, or else the one the settings kept. -1 when it was never seen.
int Overlay::gameWide() const {
    const int live = m_backend.gameWidescreen();
    if (live == 0 || live == 1)
        return live;
    const int kept = m_settings.gameScreenSize;
    return kept == 0 || kept == 1 ? kept : -1;
}

HdMoviesReading Overlay::readHdMovies() const {
    if (m_host.moviesReading)
        return m_host.moviesReading();
    HdMoviesReading reading;
    reading.available = m_movies->available();
    reading.problem = m_movies->problem();
    reading.snapshot = m_movies->snapshot();
    reading.folder = m_moviesFolder;
    return reading;
}

// Follows the movies job once a frame, from its reading. The folder and the end of the log are read when the page
// opens and when the job changes (its id, state or done count). When a run ends with its movies there, it says so.
void Overlay::updateHdMovies() {
    const hdart::Snapshot job = readHdMovies().snapshot;
    if (job.id != m_moviesJobId) {
        // Another job is shown now, so an error from an earlier start is no longer about it.
        if (hdart::startErrorOutdated(m_moviesJobId, job.id))
            m_moviesError.clear();
        m_moviesJobId = job.id;
    }
    uint64_t videosDone = 0, videosTotal = 0;
    splitCounts(job.detail, videosDone, videosTotal);
    const bool pageShown = m_settingsOpen && m_page == SettingsPage::HdMovies;
    const bool changed = job.id != m_moviesReadId || job.state != m_moviesReadState || videosDone != m_moviesReadDone;
    // A host that gives its own reading (the previews) has the folder in that reading, so the disk is not read.
    if (!m_host.moviesReading && ((pageShown && !m_moviesPageShown) || changed)) {
        const std::string dir = moviesDir();
        m_moviesFolder = hdmovies::readFolder(dir);
        m_moviesLog = readLogTail(dir);
    }
    if (changed) {
        m_moviesReadId = job.id;
        m_moviesReadState = job.state;
        m_moviesReadDone = videosDone;
    }
    const bool working = hdart::isWorking(job.state) && !job.interrupted;
    if (m_moviesWasWorking && !working) {
        const HdMoviesReading after = readHdMovies();
        const hdmovies::Shape shape = hdmovies::defaultShape(shapeSettingOf(m_settings.display.aspect), gameWide());
        if (hdmovies::view(after.problem.empty(), after.snapshot, after.folder, shape) == hdmovies::View::Ready)
            notify("HD movies are ready", Icon::Check);
    }
    m_moviesWasWorking = working;
    m_moviesPageShown = pageShown;
}

// The HD movies page. What the body asks for is done here: the run starts, stops or is force stopped, the folder
// opens, and the switch and the filter are saved.
void Overlay::drawHdMoviesPage() {
    const HdMoviesReading reading = readHdMovies();
    const hdart::Snapshot &job = reading.snapshot;
    // A stop's feedback belongs to a hung job only, and to the job it was asked of.
    const bool hung = job.interrupted && job.alive;
    if (!hung || job.id != m_moviesFeedbackJob) {
        m_moviesCancelSent = false;
        m_moviesStopError.clear();
    }
    // The movie filter is the video quality setting, as the page's int.
    int filter = std::clamp(static_cast<int>(m_settings.display.videoQuality), 0, 4);
    MoviesPage page;
    page.inGame = true;
    page.problem = reading.problem;
    page.job = job;
    page.folder = reading.folder;
    page.shapeSetting = shapeSettingOf(m_settings.display.aspect);
    page.gameWide = gameWide();
    page.otherJob = hdart::jobWorking(readHdArt().snapshot);
    page.startError = m_moviesError;
    page.stopError = m_moviesStopError;
    page.moviesDir = moviesDir();
    page.log = m_moviesLog;
    page.cancelSent = m_moviesCancelSent;
    page.hdMovies = &m_settings.display.hdMovies;
    page.filter = &filter;
    const MoviesActions actions = drawMoviesPage(page, m_moviesState, localSecondsOfDay());
    if (actions.settingsChanged) {
        m_settings.display.videoQuality = static_cast<gfx::SdlGpuVideoQuality>(filter);
        m_backend.setDisplayOptions(m_settings.display);
        if (m_host.setHdMoviesEnabled)
            m_host.setHdMoviesEnabled(m_settings.display.hdMovies);
        markDirty();
    }
    if (!actions.start.empty())
        startHdMovies(actions.start);
    if (actions.stop)
        cancelHdMovies();
    if (actions.forceStop)
        forceStopHdMovies();
    if (actions.openFolder && (page.moviesDir.empty() || !openFolder(page.moviesDir)))
        notify("The folder could not be opened", Icon::Warning);
}

// Starts the run of these movies, in order, into mods/movies. It waits while HD art is being made: the two generators
// take turns on this computer.
void Overlay::startHdMovies(const std::vector<const hdmovies::Movie *> &movies) {
    if (movies.empty())
        return;
    if (hdart::packageBusy(m_host.hdArtPackageDir)) {
        m_moviesError = "HD art is being made. HD movies can start when it ends.";
        return;
    }
    if (!m_movies) {
        // Only a host with its own reading has no job, and that host cannot start one.
        m_moviesError = "The HD movies generator could not start.";
        return;
    }
    hdart::MovieRun run;
    for (const hdmovies::Movie *movie : movies)
        run.movies.emplace_back(movie->rel, movie->frames);
    // The pace the folder's manifest kept; the reference pace while it keeps none.
    run.msPerFrame = m_moviesFolder.msPerFrame ? m_moviesFolder.msPerFrame : hdmovies::kReferenceMsPerFrame;
    run.bytesPerFrame = hdmovies::kBytesPerFrame;
    std::string error;
    if (!m_movies->startMovies(m_host.hdArtDataDir, moviesDir(), run, error)) {
        m_moviesError = error.empty() ? "The HD movies generator could not start." : error;
        return;
    }
    m_moviesError.clear();
    // Starting them turns HD movies on, as starting HD art turns HD interface art on.
    m_settings.display.hdMovies = true;
    m_backend.setDisplayOptions(m_settings.display);
    if (m_host.setHdMoviesEnabled)
        m_host.setHdMoviesEnabled(true);
    markDirty();
}

void Overlay::cancelHdMovies() {
    if (!m_movies)
        return;
    m_moviesFeedbackJob = m_movies->snapshot().id;
    if (m_movies->cancel())
        m_moviesCancelSent = true;
    else
        m_moviesStopError = "The cancel request could not be written.";
}

void Overlay::forceStopHdMovies() {
    if (!m_movies)
        return;
    m_moviesFeedbackJob = m_movies->snapshot().id;
    std::string error;
    if (m_movies->forceStop(error)) {
        // The run is interrupted now: Continue resumes it from what is already made.
        m_moviesStopError.clear();
        m_moviesCancelSent = false;
    } else {
        m_moviesStopError = error;
    }
}

// The movies the page's choice makes, in order of work: the shape and the groups it has, as its button sends them.
std::vector<const hdmovies::Movie *> Overlay::chosenMovies() const {
    hdmovies::ShapeChoice choice = m_moviesState.shape;
    if (!m_moviesState.shapePicked) {
        // The page may not have been drawn yet, so its default shape is worked out here too.
        const hdmovies::Shape shape = hdmovies::defaultShape(shapeSettingOf(m_settings.display.aspect), gameWide());
        choice = shape == hdmovies::Shape::Wide ? hdmovies::ShapeChoice::Wide : hdmovies::ShapeChoice::Standard;
    }
    std::vector<const hdmovies::Movie *> out;
    for (const hdmovies::Movie &movie : hdmovies::catalogue()) {
        const bool shapeWanted =
            choice == hdmovies::ShapeChoice::Both ||
            (choice == hdmovies::ShapeChoice::Standard && movie.shape == hdmovies::Shape::Standard) ||
            (choice == hdmovies::ShapeChoice::Wide && movie.shape == hdmovies::Shape::Wide);
        if (shapeWanted && m_moviesState.groups[static_cast<size_t>(movie.group)])
            out.push_back(&movie);
    }
    return out;
}

// What the bar shows of a job that works: its name, its percentage and its time left, such as "HD movies 51%, 23 min
// left". Empty when no job works.
std::string Overlay::workingText() const {
    const hdart::Snapshot art = readHdArt().snapshot;
    if (hdart::isWorking(art.state) && !art.interrupted) {
        std::string text = "HD art";
        if (art.percent >= 0)
            text += " " + std::to_string(art.percent) + "%";
        if (art.hasEta)
            text += ", " + hdmovies::timeLeft(art.etaMs);
        return text;
    }
    const hdart::Snapshot movies = readHdMovies().snapshot;
    if (hdart::isWorking(movies.state) && !movies.interrupted) {
        std::string text = "HD movies";
        if (movies.percent >= 0)
            text += " " + std::to_string(movies.percent) + "%";
        uint64_t left = 0;
        if (runTimeLeft(movies, left))
            text += ", " + hdmovies::timeLeft(left);
        return text;
    }
    return std::string();
}

void Overlay::drawSoundPage() {
    sectionHeader("Volume");
    if (beginSettings("sound")) {
        settingRow("Master volume");
        if (ImGui::SliderInt("##volume", &m_settings.volume, 0, 100, "%d%%")) {
            applyVolume();
            markDirty();
        }
        settingRow("Mute");
        if (toggle("mute", &m_settings.muted)) {
            applyVolume();
            markDirty();
        }
        settingRow("Mute in the background", "Silences the game while its window is not in front.");
        if (toggle("background", &m_settings.muteInBackground)) {
            applyVolume();
            markDirty();
        }
        endSettings();
    }
    if (!m_host.setVolume)
        mutedText("Sound is not available in this build.");
}

void Overlay::drawInterfacePage() {
    sectionHeader("Menu");
    if (beginSettings("menu")) {
        settingRow("Menu size", "Scales this menu and its messages.");
        // Applied on release: the menu resizing under the cursor mid-drag
        // would move the slider away from it.
        if (!ImGui::IsAnyItemActive() || m_uiScaleEdit == 0)
            m_uiScaleEdit = m_settings.uiScale;
        ImGui::SliderInt("##uiscale", &m_uiScaleEdit, 75, 200, "%d%%");
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            m_settings.uiScale = m_uiScaleEdit;
            markDirty();
        }
        settingRow("Notifications", "Short messages about controllers, screenshots and changes.");
        if (toggle("notifications", &m_settings.notifications))
            markDirty();
        settingRow("Hide the idle mouse cursor");
        if (toggle("cursor", &m_settings.hideIdleCursor))
            markDirty();
        settingRow("Back + Start opens the menu", "The Guide button (Xbox, PS, Home) always does.");
        if (toggle("backstart", &m_settings.backStartOpensMenu))
            markDirty();
        settingRow("Button icons", "Auto follows the controller in use.");
        static constexpr const char *kButtonIconNames[] = {"Auto", "PlayStation", "Xbox", "Nintendo"};
        int buttonIcons = static_cast<int>(m_settings.buttonIcons);
        if (segmented("buttonicons", &buttonIcons, kButtonIconNames, 4)) {
            m_settings.buttonIcons = static_cast<ButtonIcons>(buttonIcons);
            markDirty();
        }
        endSettings();
    }

    if (canPause() || canChangeSpeed()) {
        sectionHeader("Pause and speed");
        if (beginSettings("pausing")) {
            if (canPause()) {
                settingRow("Pause while the menu is open");
                if (toggle("pausemenu", &m_settings.pauseInMenu)) {
                    applyPause();
                    markDirty();
                }
                settingRow("Pause in the background", "Stops the game while its window is not in front.");
                if (toggle("pausebackground", &m_settings.pauseInBackground)) {
                    applyPause();
                    markDirty();
                }
            }
            if (canChangeSpeed()) {
                settingRow("Fast-forward speed", "F4 switches between it and normal speed. Music keeps its tempo.",
                           "Experimental");
                static constexpr float kSpeeds[] = {2.0f, 3.0f, 4.0f, 0.0f};
                static constexpr const char *kSpeedNames[] = {"2\xC3\x97", "3\xC3\x97", "4\xC3\x97", "Unlimited"};
                int speed = 0;
                for (int index = 0; index < 4; ++index)
                    if (m_settings.fastForwardSpeed == kSpeeds[index])
                        speed = index;
                if (segmented("speed", &speed, kSpeedNames, 4)) {
                    m_settings.fastForwardSpeed = kSpeeds[speed];
                    if (m_fastForward)
                        m_host.setSpeed(m_settings.fastForwardSpeed);
                    markDirty();
                }
            }
            endSettings();
        }
    }

    sectionHeader("Frame rate");
    if (beginSettings("framerate")) {
        settingRow("Show the frame rate", "Frames the game draws each second. F3 toggles it.");
        if (toggle("fps", &m_settings.showFps))
            markDirty();
        settingRow("Position");
        static constexpr const char *kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
        int corner = static_cast<int>(m_settings.fpsCorner);
        if (segmented("corner", &corner, kCorners, 4)) {
            m_settings.fpsCorner = static_cast<Corner>(corner);
            markDirty();
        }
        endSettings();
    }

#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
    if (m_host.saveState || m_host.loadState || m_host.captureTrace) {
        sectionHeader("Debug");
        if (beginSettings("debug")) {
            settingRow("Debug hotkeys", "Enable F8 GS trace capture, and show the savestate option.");
            if (toggle("debughotkeys", &m_settings.debugHotkeys)) {
                markDirty();
                m_restartPromptOpen = savestatesRestartNeeded(m_host.savestatesCommandLine, m_settings, m_initialSavestates);
            }
            if (m_settings.debugHotkeys) {
                static constexpr const char kSavestatesHelp[] =
                    "F5 saves, F9 loads. The whole game runs slower. Command-line options win.";
                if (m_host.savestatesCommandLine) {
                    // The command line decides: the option shows the value in effect, and cannot be changed here.
                    settingRow("Savestates (slower)", kSavestatesHelp, "Command line");
                    int choice = resolveSavestates(m_host.savestatesCommandLine, m_settings) ? 1 : 0;
                    static constexpr const char *kChoices[] = {"Off", "On"};
                    static constexpr bool kLocked[] = {false, false};
                    segmented("debugsavestates", &choice, kChoices, 2, kLocked);
                } else {
                    settingRow("Savestates (slower)", kSavestatesHelp);
                    if (toggle("debugsavestates", &m_settings.debugSavestates)) {
                        markDirty();
                        m_restartPromptOpen = savestatesRestartNeeded(m_host.savestatesCommandLine, m_settings, m_initialSavestates);
                    }
                }
            }
            if (savestatesRestartNeeded(m_host.savestatesCommandLine, m_settings, m_initialSavestates)) {
                settingRow("Restart required", "Changes take effect after restarting the game.");
                if (m_host.requestRestart && ImGui::Button("Restart")) {
                    saveIfDirty(true);
                    m_host.requestRestart();
                }
            }
            endSettings();
        }
    }
#endif
}

void Overlay::drawControlsPage() {
    const auto &controllers = m_controllers;
    sectionHeader("Devices");
    if (beginSettings("devices")) {
        gfx::PadConfig config = m_settings.pad;
        bool changed = false;
        settingRow("Keyboard", "Plays alongside the controller.");
        changed |= toggle("keyboard", &config.keyboardEnabled);

        settingRow("Controller", "Which controller plays the game.");
        std::string preview = "Any connected controller";
        if (config.controllers == gfx::ControllerSelection::None) {
            preview = "No controller";
        } else if (config.controllers == gfx::ControllerSelection::One) {
            const bool connected = std::any_of(controllers.begin(), controllers.end(),
                                               [](const auto &c) { return c.active; });
            preview = config.controllerName + (connected ? "" : "  (not connected)");
        }
        if (ImGui::BeginCombo("##controller", preview.c_str())) {
            if (ImGui::Selectable("Any connected controller", config.controllers == gfx::ControllerSelection::Any)) {
                config.controllers = gfx::ControllerSelection::Any;
                changed = true;
            }
            for (size_t index = 0; index < controllers.size(); ++index) {
                const auto &controller = controllers[index];
                ImGui::PushID(static_cast<int>(index));
                // Identical controllers share a GUID, so the device in use is
                // what marks the choice, and the pick remembers the device.
                const bool chosen = config.controllers == gfx::ControllerSelection::One && controller.active;
                if (ImGui::Selectable(controller.name.c_str(), chosen)) {
                    config.controllers = gfx::ControllerSelection::One;
                    config.controllerGuid = controller.guid;
                    config.controllerSerial = controller.serial;
                    config.controllerName = controller.name;
                    config.controllerInstance = controller.id;
                    changed = true;
                }
                ImGui::PopID();
            }
            if (ImGui::Selectable("No controller", config.controllers == gfx::ControllerSelection::None)) {
                config.controllers = gfx::ControllerSelection::None;
                changed = true;
            }
            ImGui::EndCombo();
        }
        endSettings();
        if (changed)
            setPadConfig(config);
    }

    // What is plugged in, and what of it plays.
    if (controllers.empty()) {
        mutedText("No controller connected. Plug one in or pair it; it is picked up at once.");
    } else {
        for (const auto &controller : controllers) {
            ImGui::PushID(&controller);
            icon(Icon::Controls, em(1.1f), controller.active ? palette::kGold : palette::kTextMuted);
            ImGui::SameLine(0.0f, em(0.5f));
            ImGui::TextUnformatted(controller.name.c_str());
            ImGui::SameLine(0.0f, em(0.6f));
            mutedText("%s", controllerFamilyName(controller.type));
            if (controller.batteryPercent >= 0 && (controller.power == SDL_POWERSTATE_ON_BATTERY ||
                                                   controller.power == SDL_POWERSTATE_CHARGING)) {
                ImGui::SameLine(0.0f, em(0.6f));
                mutedText("%d%%%s", controller.batteryPercent,
                          controller.power == SDL_POWERSTATE_CHARGING ? " charging" : "");
            }
            ImGui::SameLine(0.0f, em(0.6f));
            ImGui::TextColored(color(controller.active ? palette::kGood : palette::kTextMuted), "%s",
                               controller.active ? "In use" : "Not used");
            ImGui::PopID();
        }
    }

    sectionHeader("Buttons");
    {
        const float width = ImGui::GetContentRegionAvail().x;
        const ImVec2 size(std::min(width * 0.56f, em(16.0f)), std::min(width * 0.56f, em(16.0f)) * 0.62f);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy(size);
        drawPadDiagram(ImGui::GetWindowDrawList(), at, size, m_backend.padInput().preview(), m_hoveredInput);
        ImGui::SameLine(0.0f, em(1.2f));
        ImGui::BeginGroup();
        ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
        ImGui::TextUnformatted("Test your bindings");
        ImGui::PushTextWrapPos(0.0f);
        mutedText("%s", "Press anything: the pad lights up with what the game would read.");
        mutedText("%s", "Click a binding to change it; right-click to clear it.");
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
    }
    ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
    if (ImGui::BeginTabBar("##bindings")) {
        const auto pick = [&](int tab) {
            return m_selectBindings == tab ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
        };
        if (ImGui::BeginTabItem("Controller", nullptr, pick(0))) {
            m_keyboardBindings = false;
            drawBindingTable(false);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Keyboard", nullptr, pick(1))) {
            m_keyboardBindings = true;
            drawBindingTable(true);
            ImGui::EndTabItem();
        }
        m_selectBindings = -1;
        ImGui::EndTabBar();
    }

    sectionHeader("Analog sticks");
    if (beginSettings("analog")) {
        gfx::PadConfig config = m_settings.pad;
        bool changed = false;
        settingRow("Dead zone", "Ignores the small drift of a worn stick.");
        float deadZone = config.stickDeadZone * 100.0f;
        if (ImGui::SliderFloat("##deadzone", &deadZone, 0.0f, 40.0f, "%.0f%%")) {
            config.stickDeadZone = deadZone / 100.0f;
            changed = true;
        }
        settingRow("Trigger threshold", "How far L2 and R2 travel before they count as pressed.");
        float threshold = config.triggerThreshold * 100.0f;
        if (ImGui::SliderFloat("##trigger", &threshold, 5.0f, 90.0f, "%.0f%%")) {
            config.triggerThreshold = threshold / 100.0f;
            changed = true;
        }
        settingRow("Invert camera left and right");
        changed |= toggle("invertx", &config.invertCameraX);
        settingRow("Invert camera up and down");
        changed |= toggle("inverty", &config.invertCameraY);
        endSettings();
        if (changed)
            setPadConfig(config);
    }
}

void Overlay::drawBindingTable(bool keyboard) {
    const SDL_GamepadType type = displayedControllerType();
    const float chip = std::floor(ImGui::GetFrameHeight() * 0.92f);
    PadInput hovered = PadInput::Count;
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_PadOuterX;
    if (ImGui::BeginTable(keyboard ? "##keys" : "##buttons", 3, flags)) {
        ImGui::TableSetupColumn("PS2", ImGuiTableColumnFlags_WidthStretch, 1.25f);
        ImGui::TableSetupColumn(keyboard ? "Key" : "Button", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Alternate", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kTextMuted));
        ImGui::TableHeadersRow();
        ImGui::PopStyleColor();
        for (size_t index = 0; index < gfx::kPadInputCount; ++index) {
            const auto input = static_cast<PadInput>(index);
            ImGui::TableNextRow(ImGuiTableRowFlags_None, chip + em(0.35f));
            ImGui::TableNextColumn();
            ImDrawList *list = ImGui::GetWindowDrawList();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const ImVec2 name = ImGui::CalcTextSize(gfx::padInputName(input));
            ImGui::Dummy(ImVec2(chip + em(0.6f) + name.x, chip));
            drawPadGlyph(list, input, ImVec2(at.x + chip * 0.5f, at.y + chip * 0.5f), chip * 0.9f);
            list->AddText(ImVec2(at.x + chip + em(0.6f), std::floor(at.y + (chip - name.y) * 0.5f)), palette::kText,
                          gfx::padInputName(input));

            for (int slot = 0; slot < static_cast<int>(gfx::kBindingSlots); ++slot) {
                ImGui::TableNextColumn();
                const gfx::PadBinding binding = m_settings.pad.slots(input, keyboard)[slot];
                ImGui::PushID(static_cast<int>(index * gfx::kBindingSlots + slot));
                const ImVec2 cell = ImGui::GetCursorScreenPos();
                const float cellWidth = ImGui::GetContentRegionAvail().x;
                if (ImGui::InvisibleButton("##bind", ImVec2(cellWidth, chip), ImGuiButtonFlags_EnableNav))
                    beginBindingCapture(input, keyboard, slot);
                const bool over = ImGui::IsItemHovered() || ImGui::IsItemFocused();
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    gfx::PadConfig config = m_settings.pad;
                    config.slots(input, keyboard)[slot] = {};
                    setPadConfig(config);
                }
                if (over)
                    list->AddRectFilled(ImVec2(cell.x - em(0.2f), cell.y - em(0.12f)),
                                        ImVec2(cell.x + cellWidth, cell.y + chip + em(0.12f)), palette::kHover,
                                        ImGui::GetStyle().FrameRounding);
                drawBindingChip(list, binding, type, ImVec2(cell.x + em(0.2f), cell.y), chip,
                                binding.bound() ? 1.0f : 0.7f);
                const std::string clash = conflictWith(m_settings.pad, input, keyboard, binding);
                if (!clash.empty()) {
                    const float x = cell.x + em(0.2f) + bindingChipWidth(binding, type, chip) + em(0.7f);
                    drawIcon(list, Icon::Warning, ImVec2(x, cell.y + chip * 0.5f), em(0.95f), palette::kWarn);
                }
                if (ImGui::BeginItemTooltip()) {
                    ImGui::TextUnformatted(bindingLabel(binding, type).c_str());
                    if (!clash.empty())
                        ImGui::TextColored(color(palette::kWarn), "Also bound to %s", clash.c_str());
                    mutedText("%s", "Click to change, right-click to clear");
                    ImGui::EndTooltip();
                }
                ImGui::PopID();
            }
            if (ImGui::TableGetHoveredRow() == ImGui::TableGetRowIndex())
                hovered = input;
        }
        ImGui::EndTable();
    }
    m_hoveredInput = hovered;
    ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
    if (iconButton(keyboard ? "Restore default keys" : "Restore default buttons", Icon::Reset)) {
        gfx::PadConfig config = m_settings.pad;
        const gfx::PadConfig defaults = gfx::PadConfig::defaults();
        (keyboard ? config.keyboard : config.controller) = keyboard ? defaults.keyboard : defaults.controller;
        setPadConfig(config);
        notify(keyboard ? "Keys restored" : "Buttons restored", Icon::Check);
    }
}

void Overlay::drawAbout() {
    centerNextWindow();
    ImGui::SetNextWindowSize(ImVec2(std::min(ImGui::GetMainViewport()->WorkSize.x - em(2.0f), em(31.0f)), 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em(1.4f), em(1.2f)));
    if (beginWindow("##about", nullptr, kDialogFlags & ~ImGuiWindowFlags_AlwaysAutoResize)) {
        icon(Icon::Crown, em(3.0f), palette::kGold);
        ImGui::SameLine(0.0f, em(0.9f));
        ImGui::BeginGroup();
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.6f);
        ImGui::TextUnformatted("DQ8Recomp");
        ImGui::PopFont();
        mutedText("Version %s", m_host.version.c_str());
        ImGui::EndGroup();
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::GetFrameHeight());
        if (closeButton("##close"))
            m_aboutOpen = false;
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("A native PC port of Dragon Quest VIII: Journey of the Cursed King, made by statically "
                               "recompiling the PlayStation 2 game. It plays from your own copy of the game.");
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (beginSettings("about")) {
            settingRow("Renderer");
            ImGui::Text("SDL GPU (%s)", m_backend.driverName().c_str());
            settingRow("Internal resolution");
            ImGui::Text("%u%s", m_backend.activeResolutionScale(), kTimes);
            const int sdl = SDL_GetVersion();
            settingRow("Built with");
            ImGui::Text("SDL %d.%d.%d, Dear ImGui %s", SDL_VERSIONNUM_MAJOR(sdl), SDL_VERSIONNUM_MINOR(sdl),
                        SDL_VERSIONNUM_MICRO(sdl), IMGUI_VERSION);
            settingRow("Recompiler");
            ImGui::TextUnformatted("PS2Recomp");
            endSettings();
        }
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (iconButton("Project page", Icon::Link, true))
            SDL_OpenURL(kProjectUrl);
        ImGui::SameLine();
        if (iconButton("Report a problem", Icon::Warning))
            SDL_OpenURL(kIssuesUrl);
        ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.84f);
        ImGui::PushTextWrapPos(0.0f);
        mutedText("%s", "Dragon Quest is a trademark of Square Enix. This project is not affiliated with Square Enix, "
                        "Level-5 or Sony, and includes nothing from the game.");
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void Overlay::drawShortcuts() {
    centerNextWindow();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em(1.4f), em(1.2f)));
    if (beginWindow("##shortcuts", nullptr, kDialogFlags)) {
        dialogHeader(Icon::Keyboard, "Shortcuts", &m_shortcutsOpen);
        sectionHeader("Keyboard");
        if (ImGui::BeginTable("##keys", 2, ImGuiTableFlags_None)) {
            ImGui::TableSetupColumn("keys", ImGuiTableColumnFlags_WidthFixed, em(7.5f));
            ImGui::TableSetupColumn("what", ImGuiTableColumnFlags_WidthFixed, em(15.0f));
            static constexpr const char *kF1[] = {"F1"}, *kF2[] = {"F2"}, *kF3[] = {"F3"}, *kF4[] = {"F4"},
                                        *kF11[] = {"F11"}, *kAltEnter[] = {"Alt", "Enter"}, *kF12[] = {"F12"},
                                        *kShiftF12[] = {"Shift", "F12"}, *kEsc[] = {"Esc"};
            shortcutRow(kF1, 1, "Open or close this menu");
            if (canPause())
                shortcutRow(kF2, 1, "Pause or resume");
            shortcutRow(kF3, 1, "Show the frame rate");
            if (canChangeSpeed())
                shortcutRow(kF4, 1, "Fast-forward");
            shortcutRow(kF11, 1, "Fullscreen");
            shortcutRow(kAltEnter, 2, "Fullscreen");
            shortcutRow(kF12, 1, "Screenshot of the game");
            shortcutRow(kShiftF12, 2, "Screenshot with the menu");
            shortcutRow(kEsc, 1, "Back, in the menu");
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
            if (m_settings.debugHotkeys) {
                static constexpr const char *kF5[] = {"F5"}, *kF8[] = {"F8"}, *kF9[] = {"F9"};
                if (m_host.saveState)
                    shortcutRow(kF5, 1, "Save debug state");
                if (m_host.loadState)
                    shortcutRow(kF9, 1, "Load debug state");
                if (m_host.captureTrace)
                    shortcutRow(kF8, 1, "Capture GS trace");
            }
#endif
            ImGui::EndTable();
        }
        sectionHeader("Controller");
        if (ImGui::BeginTable("##pad", 2, ImGuiTableFlags_None)) {
            ImGui::TableSetupColumn("keys", ImGuiTableColumnFlags_WidthFixed, em(7.5f));
            ImGui::TableSetupColumn("what", ImGuiTableColumnFlags_WidthFixed, em(15.0f));
            static constexpr const char *kGuide[] = {"Guide"}, *kBackStart[] = {"Back", "Start"},
                                        *kShoulders[] = {"L1", "R1"}, *kBack[] = {"B / Circle"};
            shortcutRow(kGuide, 1, "Open or close the menu");
            if (m_settings.backStartOpensMenu)
                shortcutRow(kBackStart, 2, "Open or close the menu");
            shortcutRow(kShoulders, 2, "Previous and next settings page", "/");
            shortcutRow(kBack, 1, "Back, in the menu");
            ImGui::EndTable();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void Overlay::drawStats() {
    const double time = now();
    if (m_statsAt < 0.0 || time - m_statsAt > 0.5) {
        m_statsPrevious = m_stats;
        m_stats = m_backend.stats();
        m_statsSpan = m_statsAt < 0.0 ? 0.0 : time - m_statsAt;
        m_statsAt = time;
    }
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + em(0.8f), viewport->WorkPos.y + em(0.8f)), ImGuiCond_FirstUseEver);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoFocusOnAppearing;
    if (!m_menuOpen)
        flags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em(1.0f), em(0.8f)));
    if (beginWindow("##stats", nullptr, flags)) {
        dialogHeader(Icon::Chart, "Renderer", m_menuOpen ? &m_statsOpen : nullptr);
        const double span = m_statsSpan > 0.0 ? m_statsSpan : 1.0;
        const auto rate = [&](uint64_t now, uint64_t before) {
            return m_statsSpan > 0.0 && now >= before ? static_cast<double>(now - before) / span : 0.0;
        };
        if (ImGui::BeginTable("##stats", 2, ImGuiTableFlags_None)) {
            ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthFixed, em(11.0f));
            ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthFixed, em(8.0f));
            const auto row = [&](const char *name, const char *format, double value) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                mutedText("%s", name);
                ImGui::TableNextColumn();
                ImGui::Text(format, value);
            };
            row("Frames shown", "%.0f /s", rate(m_stats.presents, m_statsPrevious.presents));
            row("Draw calls", "%.0f /s", rate(m_stats.drawCalls, m_statsPrevious.drawCalls));
            row("Triangles", "%.1f K/s", rate(m_stats.trianglesDrawn, m_statsPrevious.trianglesDrawn) / 1000.0);
            row("Render passes", "%.0f /s", rate(m_stats.renderPasses, m_statsPrevious.renderPasses));
            row("Texture cache hits", "%.1f %%", m_stats.textureHitRate() * 100.0);
            row("Textures built", "%.0f /s", rate(m_stats.textureBuilds, m_statsPrevious.textureBuilds));
            row("Target resolves", "%.0f /s", rate(m_stats.colorResolves, m_statsPrevious.colorResolves));
            row("Transfers", "%.0f KiB/s", rate(m_stats.transferBytes, m_statsPrevious.transferBytes) / 1024.0);
            row("Pipelines", "%.0f", static_cast<double>(m_stats.pipelinesCreated));
            ImGui::EndTable();
        }
        sectionHeader("Approximations");
        if (ImGui::BeginTable("##approximations", 2, ImGuiTableFlags_None)) {
            ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthFixed, em(11.0f));
            ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthFixed, em(8.0f));
            const auto row = [&](const char *name, uint64_t value) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                mutedText("%s", name);
                ImGui::TableNextColumn();
                ImGui::TextColored(color(value ? palette::kWarn : palette::kGood), "%llu",
                                   static_cast<unsigned long long>(value));
            };
            row("Inexact blends", m_stats.inexactBlends);
            row("Saturated factors", m_stats.saturatedBlendFactors);
            row("Destination alpha", m_stats.destinationAlphaFactors);
            row("Partial masks", m_stats.partialChannelMasks);
            row("Alpha fail modes", m_stats.alphaFailModes);
            ImGui::EndTable();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

} // namespace dq8::ui
