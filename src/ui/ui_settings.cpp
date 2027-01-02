#include "ui/ui_settings.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace dq8::ui {
namespace {
using gfx::ControllerSelection;
using gfx::PadInput;
using gfx::SdlGpuAnisotropy;
using gfx::SdlGpuAspect;
using gfx::SdlGpuCrtFilter;
using gfx::SdlGpuFilter;
using gfx::SdlGpuSmooth2d;
using gfx::SdlGpuVideoQuality;

template <typename T>
struct Named {
    T value;
    const char *name;
};
constexpr Named<SdlGpuAspect> kAspects[] = {
    {SdlGpuAspect::Auto, "auto"}, {SdlGpuAspect::Standard, "4:3"}, {SdlGpuAspect::Wide, "16:9"},
    {SdlGpuAspect::Native, "native"}, {SdlGpuAspect::Stretch, "stretch"}};
constexpr Named<SdlGpuFilter> kFilters[] = {
    {SdlGpuFilter::Sharp, "sharp"}, {SdlGpuFilter::Smooth, "smooth"}, {SdlGpuFilter::Nearest, "nearest"}};
constexpr Named<SdlGpuAnisotropy> kAnisotropies[] = {
    {SdlGpuAnisotropy::Off, "off"}, {SdlGpuAnisotropy::X2, "2x"}, {SdlGpuAnisotropy::X4, "4x"},
    {SdlGpuAnisotropy::X8, "8x"}, {SdlGpuAnisotropy::X16, "16x"}};
constexpr Named<SdlGpuSmooth2d> kSmooth2dModes[] = {
    {SdlGpuSmooth2d::Off, "off"}, {SdlGpuSmooth2d::Bicubic, "bicubic"}, {SdlGpuSmooth2d::BicubicSharp, "sharp"},
    {SdlGpuSmooth2d::Mmpx, "mmpx"}, {SdlGpuSmooth2d::ScaleFx, "scalefx"}};
constexpr Named<SdlGpuVideoQuality> kVideoQualities[] = {
    {SdlGpuVideoQuality::Off, "off"}, {SdlGpuVideoQuality::Low, "low"},
    {SdlGpuVideoQuality::Medium, "medium"}, {SdlGpuVideoQuality::High, "high"},
    {SdlGpuVideoQuality::Ultra, "ultra"}};
constexpr Named<SdlGpuCrtFilter> kCrtFilters[] = {
    {SdlGpuCrtFilter::Off, "off"}, {SdlGpuCrtFilter::Scanlines, "scanlines"},
    {SdlGpuCrtFilter::Mattias, "mattias"}, {SdlGpuCrtFilter::Hyllian, "hyllian"},
    {SdlGpuCrtFilter::NewPixie, "newpixie"}, {SdlGpuCrtFilter::Consumer, "consumer"}};
constexpr Named<SDL_GPUPresentMode> kPresentModes[] = {
    {SDL_GPU_PRESENTMODE_VSYNC, "vsync"}, {SDL_GPU_PRESENTMODE_MAILBOX, "mailbox"},
    {SDL_GPU_PRESENTMODE_IMMEDIATE, "immediate"}};
constexpr Named<ControllerSelection> kSelections[] = {
    {ControllerSelection::Any, "any"}, {ControllerSelection::One, "one"}, {ControllerSelection::None, "none"}};
constexpr Named<Corner> kCorners[] = {
    {Corner::TopLeft, "top-left"}, {Corner::TopRight, "top-right"},
    {Corner::BottomLeft, "bottom-left"}, {Corner::BottomRight, "bottom-right"}};
constexpr Named<ButtonIcons> kButtonIcons[] = {
    {ButtonIcons::Auto, "auto"}, {ButtonIcons::PlayStation, "playstation"},
    {ButtonIcons::Xbox, "xbox"}, {ButtonIcons::Nintendo, "nintendo"}};

template <typename T, size_t N>
const char *nameOf(const Named<T> (&table)[N], T value) {
    for (const auto &entry : table)
        if (entry.value == value)
            return entry.name;
    return table[0].name;
}

template <typename T, size_t N>
void parseNamed(const Named<T> (&table)[N], const std::string &text, T &out) {
    for (const auto &entry : table)
        if (text == entry.name)
            out = entry.value;
}

std::string trim(const std::string &text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1u);
}

void parseBool(const std::string &text, bool &out) {
    if (text == "1" || text == "true" || text == "yes")
        out = true;
    else if (text == "0" || text == "false" || text == "no")
        out = false;
}

// The game's Screen Size: 0 normal, 1 wide. Any other value, -1 included, is unknown.
void parseScreenSize(const std::string &text, int &out) {
    if (text == "0")
        out = 0;
    else if (text == "1")
        out = 1;
    else
        out = -1;
}

// The names the menu writes, plus the older 0 (off) and 1 (on, now sharp).
void parseSmooth2d(const std::string &text, SdlGpuSmooth2d &out) {
    if (text == "0" || text == "false" || text == "no")
        out = SdlGpuSmooth2d::Off;
    else if (text == "1" || text == "true" || text == "yes")
        out = SdlGpuSmooth2d::BicubicSharp;
    else
        parseNamed(kSmooth2dModes, text, out);
}

// Accepts names (off/low/medium/high/ultra) or numeric levels (0..4).
void parseVideoQuality(const std::string &text, SdlGpuVideoQuality &out) {
    if (text == "0") out = SdlGpuVideoQuality::Off;
    else if (text == "1") out = SdlGpuVideoQuality::Low;
    else if (text == "2") out = SdlGpuVideoQuality::Medium;
    else if (text == "3") out = SdlGpuVideoQuality::High;
    else if (text == "4") out = SdlGpuVideoQuality::Ultra;
    else parseNamed(kVideoQualities, text, out);
}

// Accepts names (off/2x/4x/8x/16x) or the sample counts (0, 1 = off; 2, 4, 8, 16).
void parseAnisotropy(const std::string &text, SdlGpuAnisotropy &out) {
    if (text == "0" || text == "1") out = SdlGpuAnisotropy::Off;
    else if (text == "2") out = SdlGpuAnisotropy::X2;
    else if (text == "4") out = SdlGpuAnisotropy::X4;
    else if (text == "8") out = SdlGpuAnisotropy::X8;
    else if (text == "16") out = SdlGpuAnisotropy::X16;
    else parseNamed(kAnisotropies, text, out);
}

template <typename T>
void parseNumber(const std::string &text, T &out, T low, T high) {
    char *end = nullptr;
    const double value = std::clamp(std::strtod(text.c_str(), &end), double(low), double(high));
    // NaN comes through the clamp unchanged; the range check turns it away.
    if (end != text.c_str() && *end == '\0' && value >= double(low) && value <= double(high))
        out = static_cast<T>(value);
}

// "cross.1" in [controller] or [keyboard]: slot 1 or 2 of one pad input.
void parseBinding(gfx::PadConfig &pad, bool keyboard, const std::string &key, const std::string &value) {
    const auto dot = key.rfind('.');
    if (dot == std::string::npos || dot + 2u != key.size() || (key[dot + 1u] != '1' && key[dot + 1u] != '2'))
        return;
    const std::string name = key.substr(0, dot);
    const auto binding = gfx::padBindingFromString(value);
    if (!binding)
        return; // unreadable: the binding stays as it was
    for (size_t input = 0; input < gfx::kPadInputCount; ++input)
        if (name == gfx::padInputKey(static_cast<PadInput>(input)))
            pad.slots(static_cast<PadInput>(input), keyboard)[key[dot + 1u] - '1'] = *binding;
}

void apply(Settings &s, const std::string &section, const std::string &key, const std::string &value) {
    if (section == "window") {
        if (key == "fullscreen") parseBool(value, s.fullscreen);
        else if (key == "width") parseNumber(value, s.windowWidth, 0, 16384);
        else if (key == "height") parseNumber(value, s.windowHeight, 0, 16384);
    } else if (section == "display") {
        if (key == "scale") parseNumber(value, s.resolutionScale, 1u, 8u);
        else if (key == "aspect") parseNamed(kAspects, value, s.display.aspect);
        else if (key == "filter") parseNamed(kFilters, value, s.display.filter);
        else if (key == "anisotropic_filter") parseAnisotropy(value, s.display.anisotropy);
        else if (key == "integer_scale") parseBool(value, s.display.integerScale);
        else if (key == "remove_line_blend") parseBool(value, s.display.removeLineBlend);
        else if (key == "area_downscale") parseBool(value, s.display.areaDownscale);
        else if (key == "hide_edge_border") parseBool(value, s.display.hideEdgeBorder);
        else if (key == "smooth_2d") parseSmooth2d(value, s.display.smooth2d);
        else if (key == "hd_font") parseBool(value, s.display.hdFont);
        else if (key == "video_quality") parseVideoQuality(value, s.display.videoQuality);
        else if (key == "enhance_video") {
            if (value == "1" || value == "true" || value == "yes")
                s.display.videoQuality = SdlGpuVideoQuality::Low;
            else if (value == "0" || value == "false" || value == "no")
                s.display.videoQuality = SdlGpuVideoQuality::Off;
        }
        else if (key == "hd_movies") parseBool(value, s.display.hdMovies);
        else if (key == "hd_movies_dir") s.hdMoviesDir = value;
        else if (key == "hd_textures") parseBool(value, s.display.hdTextures);
        else if (key == "hd_textures_dir") s.hdTexturesDir = value;
        else if (key == "hd_textures_capture") parseBool(value, s.hdTexturesCapture);
        else if (key == "present") parseNamed(kPresentModes, value, s.display.presentMode);
        else if (key == "crt_filter") parseNamed(kCrtFilters, value, s.display.crt.filter);
        else if (key == "crt_scanlines") parseNumber(value, s.display.crt.scanlines, 0, 200);
        else if (key == "crt_brightness") parseNumber(value, s.display.crt.brightness, 50, 150);
        else if (key == "crt_curvature") parseNumber(value, s.display.crt.curvature, 0, 100);
        else if (key == "crt_lines") parseNumber(value, s.display.crt.lines, 144, 480);
        else if (key == "crt_animation") parseBool(value, s.display.crt.animation);
    } else if (section == "sound") {
        if (key == "volume") parseNumber(value, s.volume, 0, 100);
        else if (key == "muted") parseBool(value, s.muted);
        else if (key == "mute_in_background") parseBool(value, s.muteInBackground);
    } else if (section == "controls") {
        if (key == "keyboard") parseBool(value, s.pad.keyboardEnabled);
        else if (key == "controller") parseNamed(kSelections, value, s.pad.controllers);
        else if (key == "controller_guid") s.pad.controllerGuid = value;
        else if (key == "controller_serial") s.pad.controllerSerial = value;
        else if (key == "controller_name") s.pad.controllerName = value;
        else if (key == "stick_dead_zone") {
            float percent = s.pad.stickDeadZone * 100.0f;
            parseNumber(value, percent, 0.0f, 50.0f);
            s.pad.stickDeadZone = percent / 100.0f;
        } else if (key == "trigger_threshold") {
            float percent = s.pad.triggerThreshold * 100.0f;
            parseNumber(value, percent, 5.0f, 95.0f);
            s.pad.triggerThreshold = percent / 100.0f;
        }
        else if (key == "invert_camera_x") parseBool(value, s.pad.invertCameraX);
        else if (key == "invert_camera_y") parseBool(value, s.pad.invertCameraY);
        else if (key == "back_start_menu") parseBool(value, s.backStartOpensMenu);
    } else if (section == "controller" || section == "keyboard") {
        parseBinding(s.pad, section == "keyboard", key, value);
    } else if (section == "interface") {
        if (key == "ui_scale") parseNumber(value, s.uiScale, 50, 250);
        else if (key == "show_fps") parseBool(value, s.showFps);
        else if (key == "fps_corner") parseNamed(kCorners, value, s.fpsCorner);
        else if (key == "notifications") parseBool(value, s.notifications);
        else if (key == "pause_in_menu") parseBool(value, s.pauseInMenu);
        else if (key == "pause_in_background") parseBool(value, s.pauseInBackground);
        else if (key == "hide_idle_cursor") parseBool(value, s.hideIdleCursor);
        else if (key == "debug_hotkeys") parseBool(value, s.debugHotkeys);
        else if (key == "debug_savestates") parseBool(value, s.debugSavestates);
        else if (key == "button_icons") parseNamed(kButtonIcons, value, s.buttonIcons);
    } else if (section == "game") {
        if (key == "fast_forward_speed") parseNumber(value, s.fastForwardSpeed, 0.0f, 16.0f);
        else if (key == "screen_size") parseScreenSize(value, s.gameScreenSize);
    }
}
} // namespace

std::string serializeSettings(const Settings &s) {
    std::ostringstream out;
    const auto flag = [](bool value) { return value ? "1" : "0"; };
    out << "; DQ8Recomp settings, written by the in-game menu (F1).\n\n"
        << "[window]\nfullscreen = " << flag(s.fullscreen) << "\nwidth = " << s.windowWidth
        << "\nheight = " << s.windowHeight << "\n\n"
        << "[display]\nscale = " << s.resolutionScale << "\naspect = " << nameOf(kAspects, s.display.aspect)
        << "\nfilter = " << nameOf(kFilters, s.display.filter)
        << "\nanisotropic_filter = " << nameOf(kAnisotropies, s.display.anisotropy)
        << "\ninteger_scale = " << flag(s.display.integerScale)
        << "\nremove_line_blend = " << flag(s.display.removeLineBlend)
        << "\narea_downscale = " << flag(s.display.areaDownscale)
        << "\nhide_edge_border = " << flag(s.display.hideEdgeBorder)
        << "\nsmooth_2d = " << nameOf(kSmooth2dModes, s.display.smooth2d)
        << "\nhd_font = " << flag(s.display.hdFont)
        << "\nvideo_quality = " << nameOf(kVideoQualities, s.display.videoQuality)
        << "\nhd_movies = " << flag(s.display.hdMovies);
    if (!s.hdMoviesDir.empty())
        out << "\nhd_movies_dir = " << s.hdMoviesDir;
    out << "\nhd_textures = " << flag(s.display.hdTextures);
    if (!s.hdTexturesDir.empty())
        out << "\nhd_textures_dir = " << s.hdTexturesDir;
    out << "\nhd_textures_capture = " << flag(s.hdTexturesCapture);
    out << "\npresent = " << nameOf(kPresentModes, s.display.presentMode)
        << "\ncrt_filter = " << nameOf(kCrtFilters, s.display.crt.filter)
        << "\ncrt_scanlines = " << s.display.crt.scanlines
        << "\ncrt_brightness = " << s.display.crt.brightness
        << "\ncrt_curvature = " << s.display.crt.curvature << "\ncrt_lines = " << s.display.crt.lines
        << "\ncrt_animation = " << flag(s.display.crt.animation) << "\n\n"
        << "[sound]\nvolume = " << s.volume << "\nmuted = " << flag(s.muted)
        << "\nmute_in_background = " << flag(s.muteInBackground) << "\n\n"
        << "[controls]\nkeyboard = " << flag(s.pad.keyboardEnabled)
        << "\ncontroller = " << nameOf(kSelections, s.pad.controllers)
        << "\ncontroller_guid = " << s.pad.controllerGuid << "\ncontroller_serial = " << s.pad.controllerSerial
        << "\ncontroller_name = " << s.pad.controllerName
        << "\nstick_dead_zone = " << s.pad.stickDeadZone * 100.0f
        << "\ntrigger_threshold = " << s.pad.triggerThreshold * 100.0f
        << "\ninvert_camera_x = " << flag(s.pad.invertCameraX)
        << "\ninvert_camera_y = " << flag(s.pad.invertCameraY)
        << "\nback_start_menu = " << flag(s.backStartOpensMenu) << "\n";
    for (const bool keyboard : {false, true}) {
        out << "\n[" << (keyboard ? "keyboard" : "controller") << "]\n";
        for (size_t input = 0; input < gfx::kPadInputCount; ++input) {
            const auto &slots = s.pad.slots(static_cast<PadInput>(input), keyboard);
            for (size_t slot = 0; slot < slots.size(); ++slot)
                out << gfx::padInputKey(static_cast<PadInput>(input)) << '.' << slot + 1u << " = "
                    << gfx::padBindingToString(slots[slot]) << '\n';
        }
    }
    out << "\n[interface]\nui_scale = " << s.uiScale << "\nshow_fps = " << flag(s.showFps)
        << "\nfps_corner = " << nameOf(kCorners, s.fpsCorner) << "\nnotifications = " << flag(s.notifications)
        << "\npause_in_menu = " << flag(s.pauseInMenu)
        << "\npause_in_background = " << flag(s.pauseInBackground)
        << "\nhide_idle_cursor = " << flag(s.hideIdleCursor)
        << "\ndebug_hotkeys = " << flag(s.debugHotkeys);
    if (s.debugSavestates)
        out << "\ndebug_savestates = 1";
    out << "\nbutton_icons = " << nameOf(kButtonIcons, s.buttonIcons) << '\n'
        << "\n[game]\nfast_forward_speed = " << s.fastForwardSpeed
        << "\nscreen_size = " << (s.gameScreenSize == 0 || s.gameScreenSize == 1 ? s.gameScreenSize : -1) << '\n';
    return out.str();
}

std::string describeSettings(const Settings &s) {
    const auto flag = [](bool value) { return value ? "1" : "0"; };
    std::ostringstream out;
    out << "scale=" << s.resolutionScale << " present=" << nameOf(kPresentModes, s.display.presentMode)
        << " fullscreen=" << flag(s.fullscreen) << " window=";
    if (s.windowWidth <= 0 || s.windowHeight <= 0)
        out << "auto";
    else
        out << s.windowWidth << 'x' << s.windowHeight;
    out << " aspect=" << nameOf(kAspects, s.display.aspect)
        << " filter=" << nameOf(kFilters, s.display.filter)
        << " aniso=" << nameOf(kAnisotropies, s.display.anisotropy)
        << " integer_scale=" << flag(s.display.integerScale)
        << " remove_line_blend=" << flag(s.display.removeLineBlend)
        << " area_downscale=" << flag(s.display.areaDownscale)
        << " hide_edge_border=" << flag(s.display.hideEdgeBorder)
        << " smooth_2d=" << nameOf(kSmooth2dModes, s.display.smooth2d)
        << " hd_font=" << flag(s.display.hdFont)
        << " hd_textures=" << flag(s.display.hdTextures)
        << " video_quality=" << nameOf(kVideoQualities, s.display.videoQuality)
        << " hd_movies=" << flag(s.display.hdMovies) << " crt=" << nameOf(kCrtFilters, s.display.crt.filter);
    return out.str();
}

bool wantsSavestates(const Settings &s) { return s.debugHotkeys && s.debugSavestates; }

bool resolveSavestates(std::optional<bool> commandLine, const Settings &s) {
    return commandLine ? *commandLine : wantsSavestates(s);
}

bool savestatesRestartNeeded(std::optional<bool> commandLine, const Settings &s, bool startedWith) {
    return resolveSavestates(commandLine, s) != startedWith;
}

void parseSettings(const std::string &text, Settings &settings) {
    std::istringstream in(text);
    std::string section;
    // No inline comments: key names such as ";" are valid binding values.
    for (std::string line; std::getline(in, line);) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        if (line.front() == '[' && line.back() == ']') {
            section = trim(line.substr(1u, line.size() - 2u));
            continue;
        }
        const auto equals = line.find('=');
        if (equals != std::string::npos)
            apply(settings, section, trim(line.substr(0, equals)), trim(line.substr(equals + 1u)));
    }
}

std::string settingsPathFromEnvironment(const char *settingsFile, const char *recompData) {
    if (settingsFile && *settingsFile)
        return settingsFile;
    if (!recompData || !*recompData)
        return {};
    std::string path = recompData;
    if (path.back() != '/' && path.back() != '\\')
        path += '/';
    return path + "settings.ini";
}

std::string defaultSettingsPath() {
    const std::string fromEnvironment =
        settingsPathFromEnvironment(std::getenv("DQ8_SETTINGS_FILE"), std::getenv("RECOMPLAUNCHER_DATA"));
    if (!fromEnvironment.empty())
        return fromEnvironment;
    char *folder = SDL_GetPrefPath("DQ8Recomp", "DQ8Recomp");
    if (!folder)
        return "dq8recomp-settings.ini";
    std::string path = std::string(folder) + "settings.ini";
    SDL_free(folder);
    return path;
}

bool loadSettings(const std::string &path, Settings &settings) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::error_code error;
        return !std::filesystem::exists(path, error);
    }
    std::ostringstream text;
    text << file.rdbuf();
    parseSettings(text.str(), settings);
    return true;
}

bool saveSettings(const std::string &path, const Settings &settings) {
    // Written beside the old file and renamed over it, so a crash mid-write
    // cannot leave a truncated settings file.
    std::error_code error;
    if (const auto folder = std::filesystem::path(path).parent_path(); !folder.empty())
        std::filesystem::create_directories(folder, error);
    const std::string temporary = path + ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        if (!file)
            return false;
        file << serializeSettings(settings);
        if (!file.flush())
            return false;
    }
    // Unlike std::rename on Windows, SDL_RenamePath replaces the old file.
    if (SDL_RenamePath(temporary.c_str(), path.c_str()))
        return true;
    SDL_RemovePath(temporary.c_str());
    return false;
}

} // namespace dq8::ui
