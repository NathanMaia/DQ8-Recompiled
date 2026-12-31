// The in-game menu's pure parts: the settings file, navigation and the
// picture's fit.
#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"
#include "ui/hdart_job.h"
#include "ui/ui_glyphs.h"
#include "ui/ui_settings.h"
#include "ui/ui_widgets.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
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
#endif

#if defined(__linux__)
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>
#include <cerrno>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#endif

using namespace dq8;

namespace {
void require(bool ok, const std::string &message) {
    if (!ok)
        throw std::runtime_error(message);
}

std::string rect(const gfx::SdlGpuRect &r) {
    return std::to_string(r.x) + "," + std::to_string(r.y) + " " + std::to_string(r.width) + "x" +
           std::to_string(r.height);
}

void fits(const gfx::SdlGpuDisplayOptions &options, uint32_t w, uint32_t h, int wide,
          gfx::SdlGpuRect expected, const char *what) {
    const gfx::SdlGpuRect got = gfx::sdlGpuDisplayRect(options, 512u, 448u, w, h, wide);
    require(got == expected, std::string(what) + ": got " + rect(got) + ", expected " + rect(expected));
}

void settingsRoundTrip() {
    ui::Settings settings;
    require(!settings.debugHotkeys, "debugHotkeys defaults to off");
    settings.fullscreen = true;
    settings.windowWidth = 1600;
    settings.windowHeight = 1200;
    settings.display.aspect = gfx::SdlGpuAspect::Native;
    settings.display.filter = gfx::SdlGpuFilter::Nearest;
    settings.display.integerScale = true;
    settings.display.presentMode = SDL_GPU_PRESENTMODE_MAILBOX;
    settings.display.removeLineBlend = false; // the game's default is on
    settings.display.areaDownscale = false;   // the game's default is on
    settings.display.smooth2d = gfx::SdlGpuSmooth2d::Bicubic; // the game's default is sharp
    settings.display.videoQuality = gfx::SdlGpuVideoQuality::Off; // the game's default is High
    settings.display.hdMovies = false;                            // the game's default is true
    settings.display.hdFont = true;                               // the game's default is off
    settings.hdMoviesDir = "C:/custom/movies";
    settings.display.hdTextures = true;                           // the game's default is off
    settings.hdTexturesDir = "C:/custom/textures";
    settings.hdTexturesCapture = true;
    settings.resolutionScale = 3u;
    settings.volume = 42;
    settings.muted = true;
    settings.muteInBackground = true;
    settings.pad.keyboardEnabled = false;
    settings.pad.controllers = gfx::ControllerSelection::One;
    settings.pad.controllerGuid = "030000004c050000e60c000000016800";
    settings.pad.controllerSerial = "a0:ab:51:12:34:56";
    settings.pad.controllerName = "DualSense Wireless Controller";
    settings.pad.stickDeadZone = 0.2f;
    settings.pad.triggerThreshold = 0.5f;
    settings.pad.invertCameraY = true;
    // Key names that look like file syntax must survive: ";" starts a
    // comment line and "=" separates keys from values.
    settings.pad.slots(gfx::PadInput::Cross, true)[0] = gfx::PadBinding::key(SDL_SCANCODE_SEMICOLON);
    settings.pad.slots(gfx::PadInput::Cross, true)[1] = gfx::PadBinding::key(SDL_SCANCODE_EQUALS);
    settings.pad.slots(gfx::PadInput::Square, true)[1] = {};
    settings.pad.slots(gfx::PadInput::Circle, false)[1] = gfx::PadBinding::axis(SDL_GAMEPAD_AXIS_RIGHTY, -1);
    settings.backStartOpensMenu = false;
    settings.uiScale = 150;
    settings.showFps = true;
    settings.fpsCorner = ui::Corner::BottomLeft;
    settings.notifications = false;
    settings.pauseInMenu = false;
    settings.pauseInBackground = true;
    settings.hideIdleCursor = false;
    settings.debugHotkeys = true;
    settings.debugSavestates = true;
    settings.fastForwardSpeed = 0.0f;

    const std::string text = ui::serializeSettings(settings);
    ui::Settings parsed;
    ui::parseSettings(text, parsed);
    require(ui::serializeSettings(parsed) == text, "settings survive a round trip:\n" + text);
    require(parsed.pad.slots(gfx::PadInput::Cross, true)[0] == gfx::PadBinding::key(SDL_SCANCODE_SEMICOLON),
            "a ';' key binding is not taken for a comment");
    require(parsed.pad.slots(gfx::PadInput::Cross, true)[1] == gfx::PadBinding::key(SDL_SCANCODE_EQUALS),
            "an '=' key binding keeps its value");
    require(!parsed.pad.slots(gfx::PadInput::Square, true)[1].bound(), "a cleared slot stays cleared");
}

// The session log's line for the settings: the defaults, changed values in a fixed key order,
// and no folder or controller identifier.
void settingsDescription() {
    const std::string defaults =
        "scale=1 present=vsync fullscreen=0 window=auto aspect=auto filter=sharp aniso=off integer_scale=0 "
        "remove_line_blend=1 area_downscale=1 hide_edge_border=0 smooth_2d=sharp hd_font=0 hd_textures=0 "
        "video_quality=high hd_movies=1";
    const std::string defaultLine = ui::describeSettings(ui::Settings{});
    require(defaultLine == defaults, "the default settings line: " + defaultLine);

    ui::Settings changed;
    changed.fullscreen = true;
    changed.windowWidth = 1600;
    changed.windowHeight = 1200;
    changed.resolutionScale = 3u;
    changed.display.presentMode = SDL_GPU_PRESENTMODE_MAILBOX;
    changed.display.aspect = gfx::SdlGpuAspect::Native;
    changed.display.filter = gfx::SdlGpuFilter::Nearest;
    changed.display.anisotropy = gfx::SdlGpuAnisotropy::X8;
    changed.display.integerScale = true;
    changed.display.removeLineBlend = false;
    changed.display.areaDownscale = false;
    changed.display.hideEdgeBorder = true;
    changed.display.smooth2d = gfx::SdlGpuSmooth2d::Mmpx;
    changed.display.hdFont = true;
    changed.display.hdTextures = true;
    changed.display.videoQuality = gfx::SdlGpuVideoQuality::Off;
    changed.display.hdMovies = false;
    changed.hdMoviesDir = "D:/mods/movies";
    changed.hdTexturesDir = "C:/custom/textures";
    changed.pad.controllerSerial = "a0:ab:51:12:34:56";
    const std::string line = ui::describeSettings(changed);
    require(line == "scale=3 present=mailbox fullscreen=1 window=1600x1200 aspect=native filter=nearest "
                    "aniso=8x integer_scale=1 remove_line_blend=0 area_downscale=0 hide_edge_border=1 "
                    "smooth_2d=mmpx hd_font=1 hd_textures=1 video_quality=off hd_movies=0",
            "the changed settings line: " + line);
    require(line.find("hd_textures_dir") == std::string::npos && line.find("C:/custom") == std::string::npos,
            "the HD textures folder is not in the settings line: " + line);
    require(line.find("hd_movies_dir") == std::string::npos && line.find("D:/mods") == std::string::npos,
            "the HD movies folder is not in the settings line: " + line);
    require(line.find("serial") == std::string::npos && line.find("a0:ab") == std::string::npos,
            "the controller serial is not in the settings line: " + line);

    // A width or height of 0 means the window size is picked from the display.
    ui::Settings oneSide;
    oneSide.windowWidth = 1600;
    require(ui::describeSettings(oneSide).find(" window=auto ") != std::string::npos,
            "a window with a height of 0 reads as auto: " + ui::describeSettings(oneSide));
}

// Every mode is written by name and read back; the older 0 and 1 still read as off and sharp.
void smooth2dModes() {
    const gfx::SdlGpuSmooth2d modes[] = {gfx::SdlGpuSmooth2d::Off, gfx::SdlGpuSmooth2d::Bicubic,
                                         gfx::SdlGpuSmooth2d::BicubicSharp, gfx::SdlGpuSmooth2d::Mmpx,
                                         gfx::SdlGpuSmooth2d::ScaleFx};
    for (const gfx::SdlGpuSmooth2d mode : modes) {
        ui::Settings settings;
        settings.display.smooth2d = mode;
        const std::string text = ui::serializeSettings(settings);
        ui::Settings parsed;
        ui::parseSettings(text, parsed);
        require(parsed.display.smooth2d == mode, "smooth_2d survives a round trip: " + text);
    }
    ui::Settings legacy;
    ui::parseSettings("[display]\nsmooth_2d = 0\n", legacy);
    require(legacy.display.smooth2d == gfx::SdlGpuSmooth2d::Off, "smooth_2d = 0 reads as off");
    ui::parseSettings("[display]\nsmooth_2d = 1\n", legacy);
    require(legacy.display.smooth2d == gfx::SdlGpuSmooth2d::BicubicSharp, "smooth_2d = 1 reads as sharp");
    ui::parseSettings("[display]\nsmooth_2d = mmpx\n", legacy);
    require(legacy.display.smooth2d == gfx::SdlGpuSmooth2d::Mmpx, "smooth_2d = mmpx reads as mmpx");

    const gfx::SdlGpuVideoQuality qualities[] = {
        gfx::SdlGpuVideoQuality::Off, gfx::SdlGpuVideoQuality::Low,
        gfx::SdlGpuVideoQuality::Medium, gfx::SdlGpuVideoQuality::High,
        gfx::SdlGpuVideoQuality::Ultra};
    for (const auto q : qualities) {
        ui::Settings s;
        s.display.videoQuality = q;
        const std::string t = ui::serializeSettings(s);
        ui::Settings p;
        ui::parseSettings(t, p);
        require(p.display.videoQuality == q, "video_quality survives a round trip: " + t);
    }
    ui::parseSettings("[display]\nenhance_video = 0\n", legacy);
    require(legacy.display.videoQuality == gfx::SdlGpuVideoQuality::Off, "legacy enhance_video=0 reads as off");
    ui::parseSettings("[display]\nenhance_video = 1\n", legacy);
    require(legacy.display.videoQuality == gfx::SdlGpuVideoQuality::Low, "legacy enhance_video=1 reads as low");
    ui::parseSettings("[display]\nvideo_quality = 4\n", legacy);
    require(legacy.display.videoQuality == gfx::SdlGpuVideoQuality::Ultra, "numeric video_quality=4 reads as ultra");
    ui::parseSettings("[display]\nhd_movies = 0\n", legacy);
    require(!legacy.display.hdMovies, "hd_movies=0 disables HD replacement movies");
}

// The anisotropic filter is off by default and written by name as off, 2x, 4x, 8x or 16x. Each
// survives a round trip and a save and a load. 0 and 1 read as off, 2, 4, 8 and 16 as their own
// levels, and a value that cannot be read keeps the one it had.
void anisotropicFilter() {
    const ui::Settings defaults;
    require(defaults.display.anisotropy == gfx::SdlGpuAnisotropy::Off, "anisotropic_filter defaults to off");
    const std::pair<gfx::SdlGpuAnisotropy, const char *> modes[] = {
        {gfx::SdlGpuAnisotropy::Off, "off"}, {gfx::SdlGpuAnisotropy::X2, "2x"},
        {gfx::SdlGpuAnisotropy::X4, "4x"}, {gfx::SdlGpuAnisotropy::X8, "8x"},
        {gfx::SdlGpuAnisotropy::X16, "16x"}};
    const auto folder = std::filesystem::temp_directory_path() / "dq8-ui-tests";
    const std::string path = (folder / "settings.ini").string();
    for (const auto &[mode, name] : modes) {
        ui::Settings settings;
        settings.display.anisotropy = mode;
        const std::string text = ui::serializeSettings(settings);
        require(text.find(std::string("\nanisotropic_filter = ") + name + "\n") != std::string::npos,
                "anisotropic_filter is written by name: " + text);
        ui::Settings parsed;
        ui::parseSettings(text, parsed);
        require(parsed.display.anisotropy == mode, std::string("anisotropic_filter = ") + name + " survives a round trip");
        require(ui::saveSettings(path, settings), "settings save with anisotropic_filter");
        ui::Settings loaded;
        require(ui::loadSettings(path, loaded) && loaded.display.anisotropy == mode,
                std::string("anisotropic_filter = ") + name + " survives a save and a load");
    }
    std::error_code error;
    std::filesystem::remove_all(folder, error);

    // Each read starts from a value other than the one it should give, so a read that does
    // nothing fails.
    ui::Settings numeric;
    numeric.display.anisotropy = gfx::SdlGpuAnisotropy::X16;
    ui::parseSettings("[display]\nanisotropic_filter = 0\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::Off, "anisotropic_filter = 0 is off");
    numeric.display.anisotropy = gfx::SdlGpuAnisotropy::X16;
    ui::parseSettings("[display]\nanisotropic_filter = 1\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::Off, "anisotropic_filter = 1 is off");
    ui::parseSettings("[display]\nanisotropic_filter = 2\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::X2, "anisotropic_filter = 2 is 2x");
    ui::parseSettings("[display]\nanisotropic_filter = 4\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::X4, "anisotropic_filter = 4 is 4x");
    ui::parseSettings("[display]\nanisotropic_filter = 8\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::X8, "anisotropic_filter = 8 is 8x");
    ui::parseSettings("[display]\nanisotropic_filter = 16\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::X16, "anisotropic_filter = 16 is 16x");

    ui::parseSettings("[display]\nanisotropic_filter = sideways\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::X16,
            "an unreadable anisotropic_filter keeps the value it had");
    ui::parseSettings("[display]\nanisotropic_filter = 3\n", numeric);
    require(numeric.display.anisotropy == gfx::SdlGpuAnisotropy::X16,
            "a sample count that is not a level keeps the value it had");
}

// HD text is off by default and written as hd_font = 0 or 1. The choice survives
// a save and a load, and a value that cannot be read keeps the one it had.
void hdFontSetting() {
    const ui::Settings defaults;
    require(!defaults.display.hdFont, "hd_font defaults to off");
    const auto folder = std::filesystem::temp_directory_path() / "dq8-ui-tests";
    const std::string path = (folder / "settings.ini").string();
    for (const bool on : {false, true}) {
        ui::Settings settings;
        settings.display.hdFont = on;
        const std::string text = ui::serializeSettings(settings);
        const std::string line = on ? "\nhd_font = 1\n" : "\nhd_font = 0\n";
        require(text.find(line) != std::string::npos, "hd_font is written as 0 or 1: " + text);
        require(ui::saveSettings(path, settings), "settings save with hd_font");
        ui::Settings loaded;
        require(ui::loadSettings(path, loaded) && loaded.display.hdFont == on,
                std::string("hd_font = ") + (on ? "1" : "0") + " survives a save and a load");
    }
    std::error_code error;
    std::filesystem::remove_all(folder, error);

    ui::Settings parsed;
    ui::parseSettings("[display]\nhd_font = 1\n", parsed);
    require(parsed.display.hdFont, "hd_font = 1 turns HD text on");
    ui::parseSettings("[display]\nhd_font = sideways\n", parsed);
    require(parsed.display.hdFont, "an unreadable hd_font keeps the value it had");
    ui::parseSettings("[display]\nhd_font = 0\n", parsed);
    require(!parsed.display.hdFont, "hd_font = 0 turns HD text off");
}

// HD interface art is off by default and written as hd_textures = 0 or 1. Its folder is
// written only when set, and the capture switch as 0 or 1. All of them survive a save and
// a load, and a value that cannot be read keeps the one it had.
void hdTexturesSetting() {
    const ui::Settings defaults;
    require(!defaults.display.hdTextures, "hd_textures defaults to off");
    require(defaults.hdTexturesDir.empty() && !defaults.hdTexturesCapture,
            "hd_textures_dir defaults to empty and hd_textures_capture to off");
    const auto folder = std::filesystem::temp_directory_path() / "dq8-ui-tests";
    const std::string path = (folder / "settings.ini").string();
    for (const bool on : {false, true}) {
        ui::Settings settings;
        settings.display.hdTextures = on;
        settings.hdTexturesCapture = on;
        const std::string text = ui::serializeSettings(settings);
        require(text.find(on ? "\nhd_textures = 1\n" : "\nhd_textures = 0\n") != std::string::npos,
                "hd_textures is written as 0 or 1: " + text);
        require(text.find(on ? "\nhd_textures_capture = 1\n" : "\nhd_textures_capture = 0\n") != std::string::npos,
                "hd_textures_capture is written as 0 or 1: " + text);
        require(text.find("\nhd_textures_dir =") == std::string::npos,
                "an empty hd_textures_dir is not written: " + text);
        require(ui::saveSettings(path, settings), "settings save with hd_textures");
        ui::Settings loaded;
        require(ui::loadSettings(path, loaded) && loaded.display.hdTextures == on && loaded.hdTexturesCapture == on,
                std::string("hd_textures and hd_textures_capture = ") + (on ? "1" : "0") +
                    " survive a save and a load");
    }

    ui::Settings withFolder;
    withFolder.display.hdTextures = true;
    withFolder.hdTexturesDir = "D:/packs/hd textures";
    require(ui::saveSettings(path, withFolder), "settings save with hd_textures_dir");
    ui::Settings loaded;
    require(ui::loadSettings(path, loaded) && loaded.hdTexturesDir == "D:/packs/hd textures" &&
                loaded.display.hdTextures,
            "hd_textures_dir survives a save and a load");
    std::error_code error;
    std::filesystem::remove_all(folder, error);

    ui::Settings parsed;
    ui::parseSettings("[display]\nhd_textures = 1\nhd_textures_dir = D:/mods/tex\nhd_textures_capture = 1\n", parsed);
    require(parsed.display.hdTextures && parsed.hdTexturesDir == "D:/mods/tex" && parsed.hdTexturesCapture,
            "hd_textures, its folder and its capture switch are read from [display]");
    ui::parseSettings("[display]\nhd_textures = sideways\nhd_textures_capture = sideways\n", parsed);
    require(parsed.display.hdTextures && parsed.hdTexturesCapture,
            "unreadable hd_textures and hd_textures_capture keep the values they had");
    ui::parseSettings("[display]\nhd_textures = 0\nhd_textures_capture = 0\n", parsed);
    require(!parsed.display.hdTextures && !parsed.hdTexturesCapture,
            "hd_textures = 0 and hd_textures_capture = 0 turn both off");
}

// The edge border cut is off by default and written as hide_edge_border = 0 or 1. It survives
// a save and a load, and a value that cannot be read keeps the one it had.
void hideEdgeBorderSetting() {
    const ui::Settings defaults;
    require(!defaults.display.hideEdgeBorder, "hide_edge_border defaults to off");
    const auto folder = std::filesystem::temp_directory_path() / "dq8-ui-tests";
    const std::string path = (folder / "settings.ini").string();
    for (const bool on : {false, true}) {
        ui::Settings settings;
        settings.display.hideEdgeBorder = on;
        const std::string text = ui::serializeSettings(settings);
        require(text.find(on ? "\nhide_edge_border = 1\n" : "\nhide_edge_border = 0\n") != std::string::npos,
                "hide_edge_border is written as 0 or 1: " + text);
        require(ui::saveSettings(path, settings), "settings save with hide_edge_border");
        ui::Settings loaded;
        require(ui::loadSettings(path, loaded) && loaded.display.hideEdgeBorder == on,
                std::string("hide_edge_border = ") + (on ? "1" : "0") + " survives a save and a load");
    }
    std::error_code error;
    std::filesystem::remove_all(folder, error);

    ui::Settings parsed;
    ui::parseSettings("[display]\nhide_edge_border = 1\n", parsed);
    require(parsed.display.hideEdgeBorder, "hide_edge_border = 1 is read from [display]");
    ui::parseSettings("[display]\nhide_edge_border = sideways\n", parsed);
    require(parsed.display.hideEdgeBorder, "an unreadable hide_edge_border keeps the value it had");
    ui::parseSettings("[display]\nhide_edge_border = 0\n", parsed);
    require(!parsed.display.hideEdgeBorder, "hide_edge_border = 0 turns it off");
}

// The savestate option is off by default and written as debug_savestates = 1 only when on. It survives a save and
// a load, a value that cannot be read keeps the one it had, and 0 turns it off. It is offered only with the debug
// hotkeys, so wantsSavestates needs both.
void debugSavestatesSetting() {
    const ui::Settings defaults;
    require(!defaults.debugSavestates, "debug_savestates defaults to off");
    require(ui::serializeSettings(defaults).find("debug_savestates") == std::string::npos,
            "debug_savestates is not written while it is off");
    const auto folder = std::filesystem::temp_directory_path() / "dq8-ui-tests";
    const std::string path = (folder / "settings.ini").string();
    ui::Settings settings;
    settings.debugSavestates = true;
    const std::string text = ui::serializeSettings(settings);
    require(text.find("\ndebug_savestates = 1\n") != std::string::npos, "debug_savestates is written as 1: " + text);
    require(ui::saveSettings(path, settings), "settings save with debug_savestates");
    ui::Settings loaded;
    require(ui::loadSettings(path, loaded) && loaded.debugSavestates,
            "debug_savestates = 1 survives a save and a load");
    std::error_code error;
    std::filesystem::remove_all(folder, error);

    // Each readable value starts from the opposite of the value it should give, so a read that does nothing fails.
    // An unreadable value starts from the value it should keep, so it fails if the read changes that value.
    ui::Settings parsed;
    ui::parseSettings("[interface]\ndebug_savestates = 1\n", parsed);
    require(parsed.debugSavestates, "debug_savestates = 1 is read from [interface]");
    ui::parseSettings("[interface]\ndebug_savestates = sideways\n", parsed);
    require(parsed.debugSavestates, "an unreadable debug_savestates keeps the value it had when on");
    ui::parseSettings("[interface]\ndebug_savestates = 0\n", parsed);
    require(!parsed.debugSavestates, "debug_savestates = 0 turns it off");
    ui::parseSettings("[interface]\ndebug_savestates = sideways\n", parsed);
    require(!parsed.debugSavestates, "an unreadable debug_savestates keeps the value it had when off");

    ui::Settings both;
    both.debugHotkeys = true;
    both.debugSavestates = true;
    require(ui::wantsSavestates(both), "the savestate option is offered with the debug hotkeys on");
    ui::Settings hotkeysOnly;
    hotkeysOnly.debugHotkeys = true;
    require(!ui::wantsSavestates(hotkeysOnly), "no savestate option without debug_savestates");
    ui::Settings savestatesOnly;
    savestatesOnly.debugSavestates = true;
    require(!ui::wantsSavestates(savestatesOnly), "no savestate option without the debug hotkeys");
    require(!ui::wantsSavestates(defaults), "no savestate option by default");
}

// A command-line choice (--enable/--disable-savestates, --load-state) decides savestates whatever the menu's option
// says, and without one the option decides. The restart warning follows the savestates in effect: a command-line
// choice holds for the whole run, so changing the option under it asks for no restart.
void savestateChoice() {
    ui::Settings off;
    ui::Settings on;
    on.debugHotkeys = true;
    on.debugSavestates = true;
    require(!ui::resolveSavestates(std::nullopt, off), "without a command line the option decides: off");
    require(ui::resolveSavestates(std::nullopt, on), "without a command line the option decides: on");
    require(ui::resolveSavestates(true, off), "--enable-savestates wins over an option that is off");
    require(!ui::resolveSavestates(false, on), "--disable-savestates wins over an option that is on");

    // A session that started with savestates off asks for a restart only when the option turns them on.
    require(ui::savestatesRestartNeeded(std::nullopt, on, false), "the menu turning savestates on asks for a restart");
    require(!ui::savestatesRestartNeeded(std::nullopt, off, false), "an unchanged option asks for no restart");
    require(ui::savestatesRestartNeeded(std::nullopt, off, true), "the menu turning savestates off asks for a restart");
    // The command line set the value the session started with, so the option changing under it asks for nothing.
    require(!ui::savestatesRestartNeeded(true, off, true), "--enable-savestates: the option changing asks no restart");
    require(!ui::savestatesRestartNeeded(false, on, false), "--disable-savestates: the option changing asks no restart");
}

// The button art is saved and read with the other settings. Each name is written
// as its own, survives a save to the settings file and a load, an unknown name
// keeps the default, and each controller type maps to the art its buttons use.
void buttonIcons() {
    const std::pair<ui::ButtonIcons, const char *> modes[] = {
        {ui::ButtonIcons::Auto, "auto"}, {ui::ButtonIcons::PlayStation, "playstation"},
        {ui::ButtonIcons::Xbox, "xbox"}, {ui::ButtonIcons::Nintendo, "nintendo"}};
    const auto folder = std::filesystem::temp_directory_path() / "dq8-ui-tests";
    const std::string path = (folder / "settings.ini").string();
    for (const auto &[mode, name] : modes) {
        ui::Settings settings;
        settings.buttonIcons = mode;
        const std::string text = ui::serializeSettings(settings);
        require(text.find(std::string("\nbutton_icons = ") + name + "\n") != std::string::npos,
                "button_icons is written by name: " + text);
        require(ui::saveSettings(path, settings), "settings save with button_icons");
        ui::Settings loaded;
        require(ui::loadSettings(path, loaded) && loaded.buttonIcons == mode,
                std::string("button_icons = ") + name + " survives a save and a load");
    }
    std::error_code error;
    std::filesystem::remove_all(folder, error);

    ui::Settings unknown;
    require(unknown.buttonIcons == ui::ButtonIcons::Auto, "button_icons defaults to auto");
    ui::parseSettings("[interface]\nbutton_icons = sideways\n", unknown);
    require(unknown.buttonIcons == ui::ButtonIcons::Auto, "an unknown button_icons keeps the default");

    using gfx::GsButtonIcons;
    const auto expect = [](SDL_GamepadType type, GsButtonIcons want, const char *what) {
        require(ui::buttonIconsFor(type) == want, std::string(what) + " gets the wrong button art");
    };
    expect(SDL_GAMEPAD_TYPE_XBOXONE, GsButtonIcons::Xbox, "Xbox One");
    expect(SDL_GAMEPAD_TYPE_XBOX360, GsButtonIcons::Xbox, "Xbox 360");
    expect(SDL_GAMEPAD_TYPE_PS3, GsButtonIcons::Original, "PS3");
    expect(SDL_GAMEPAD_TYPE_PS4, GsButtonIcons::Original, "PS4");
    expect(SDL_GAMEPAD_TYPE_PS5, GsButtonIcons::Original, "PS5");
    expect(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO, GsButtonIcons::Nintendo, "Switch Pro");
    expect(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT, GsButtonIcons::Nintendo, "Joy-Con left");
    expect(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT, GsButtonIcons::Nintendo, "Joy-Con right");
    expect(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR, GsButtonIcons::Nintendo, "Joy-Con pair");
#if SDL_VERSION_ATLEAST(3, 4, 0) // SDL 3.2 has no GameCube type.
    expect(SDL_GAMEPAD_TYPE_GAMECUBE, GsButtonIcons::Original, "GameCube");
#endif
    expect(SDL_GAMEPAD_TYPE_STANDARD, GsButtonIcons::Xbox, "a generic pad");
    expect(SDL_GAMEPAD_TYPE_UNKNOWN, GsButtonIcons::Xbox, "an unknown pad");
}

// Auto follows the controller the player used last, among those playing the
// game. Before any input, or once that one is gone, the first one playing does.
// With none playing, or None selected, the game's own art.
void buttonIconChoice() {
    using gfx::ControllerInfo;
    using gfx::ControllerSelection;
    using gfx::GsButtonIcons;
    using ui::ButtonIcons;
    const auto pad = [](SDL_JoystickID id, SDL_GamepadType type, bool active) {
        ControllerInfo info;
        info.id = id;
        info.type = type;
        info.active = active;
        return info;
    };
    const std::vector<ControllerInfo> none;
    const std::vector<ControllerInfo> xbox = {pad(1, SDL_GAMEPAD_TYPE_XBOXONE, true)};
    const std::vector<ControllerInfo> pair = {pad(1, SDL_GAMEPAD_TYPE_PS5, true),
                                              pad(2, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO, true)};
    // One is selected and the chosen pad (1) is unplugged: only 2 is listed, and it does not play.
    const std::vector<ControllerInfo> chosenGone = {pad(2, SDL_GAMEPAD_TYPE_XBOXONE, false)};
    // One is selected: 1 is listed but idle, 2 is the chosen one and plays.
    const std::vector<ControllerInfo> chosenIdle = {pad(1, SDL_GAMEPAD_TYPE_PS5, false),
                                                    pad(2, SDL_GAMEPAD_TYPE_XBOXONE, true)};

    require(ui::resolveButtonIcons(ButtonIcons::PlayStation, ControllerSelection::Any, xbox, 1) ==
                GsButtonIcons::Original,
            "a named PlayStation art ignores the controller");
    require(ui::resolveButtonIcons(ButtonIcons::Xbox, ControllerSelection::None, none, 0) == GsButtonIcons::Xbox,
            "a named Xbox art shows with no controller");
    require(ui::resolveButtonIcons(ButtonIcons::Nintendo, ControllerSelection::Any, none, 0) ==
                GsButtonIcons::Nintendo,
            "a named Nintendo art shows with no controller");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::Any, none, 0) == GsButtonIcons::Original,
            "Auto with no controller keeps the game's art");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::Any, xbox, 1) == GsButtonIcons::Xbox,
            "Auto follows the one active controller");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::Any, pair, 0) == GsButtonIcons::Original,
            "before any input, Auto takes the first active controller");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::Any, pair, 2) ==
                GsButtonIcons::Nintendo,
            "Auto follows the controller used last, not the first one");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::Any, pair, 1) == GsButtonIcons::Original,
            "Auto moves back to the first controller when it is used");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::Any, pair, 9) == GsButtonIcons::Original,
            "a last-used controller that is gone falls back to the first active one");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::None, pair, 2) == GsButtonIcons::Original,
            "with None selected, Auto keeps the game's art");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::One, chosenGone, 2) ==
                GsButtonIcons::Original,
            "with the chosen controller unplugged, Auto keeps the game's art");
    require(ui::resolveButtonIcons(ButtonIcons::Auto, ControllerSelection::One, chosenIdle, 1) ==
                GsButtonIcons::Xbox,
            "an idle controller used last does not take the art from the one playing");
    require(ui::controllerInUse(chosenGone, 2) == nullptr, "no controller playing gives no controller in use");
}

// What the game reads counts as use: a press, a stick past its dead zone, a trigger
// past its own threshold. Other events, keys included, leave the last one as it was.
void controllerUse() {
    const float stickDeadZone = 0.125f; // 4096 of the 32768 travel
    const float triggerThreshold = 0.25f; // 8192
    const auto button = [](SDL_JoystickID id) {
        SDL_Event event{};
        event.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        event.gbutton.which = id;
        return event;
    };
    const auto axis = [](SDL_JoystickID id, SDL_GamepadAxis which, int value) {
        SDL_Event event{};
        event.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
        event.gaxis.which = id;
        event.gaxis.axis = static_cast<Uint8>(which);
        event.gaxis.value = static_cast<Sint16>(value);
        return event;
    };
    const auto use = [&](SDL_JoystickID last, const SDL_Event &event) {
        return ui::noteControllerUse(last, event, stickDeadZone, triggerThreshold);
    };
    require(use(0, button(2)) == 2, "a button press names its controller");
    require(use(2, axis(3, SDL_GAMEPAD_AXIS_LEFTX, -5000)) == 3,
            "a stick past its dead zone names its controller");
    require(use(3, axis(4, SDL_GAMEPAD_AXIS_LEFTY, 4000)) == 3, "stick drift inside the dead zone is ignored");
    require(use(3, axis(4, SDL_GAMEPAD_AXIS_RIGHTX, 0)) == 3, "a centred stick is ignored");
    require(use(3, axis(4, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 5000)) == 3,
            "a trigger below its threshold is ignored, though the stick dead zone would pass it");
    require(use(3, axis(4, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 20000)) == 4,
            "a trigger past its threshold names its controller");
    SDL_Event key{};
    key.type = SDL_EVENT_KEY_DOWN;
    key.key.scancode = SDL_SCANCODE_A;
    require(use(3, key) == 3, "a key press does not change the controller in use");
    SDL_Event added{};
    added.type = SDL_EVENT_GAMEPAD_ADDED;
    added.gdevice.which = 5;
    require(use(3, added) == 3, "a connection does not change the controller in use");
}

void malformedSettings() {
    ui::Settings settings;
    ui::parseSettings("[display]\nscale = 99\naspect = sideways\n[sound]\nvolume = loud\n"
                      "[keyboard]\ncross.3 = key:A\nnothing.1 = key:A\n[mystery]\nkey = value\n",
                      settings);
    require(settings.resolutionScale == 8u, "an out-of-range scale is clamped");
    require(settings.display.aspect == gfx::SdlGpuAspect::Auto, "an unknown aspect keeps the default");
    require(settings.volume == 100, "a non-numeric volume keeps the default");
    require(settings.pad.keyboard == gfx::PadConfig::defaults().keyboard, "bad binding keys change nothing");

    // Values that parse as something else keep what was there.
    ui::parseSettings("[sound]\nvolume = nan\n[controls]\ntrigger_threshold = nan\nstick_dead_zone = -nan\n"
                      "[controller]\ncross.1 = button:bogus\ncross.2 = key:NotAKey\ncircle.1 = sideways\n",
                      settings);
    const gfx::PadConfig defaults = gfx::PadConfig::defaults();
    require(settings.volume == 100, "a NaN volume keeps the default");
    require(settings.pad.triggerThreshold == defaults.triggerThreshold, "a NaN threshold keeps the default");
    require(settings.pad.stickDeadZone == defaults.stickDeadZone, "a NaN dead zone keeps the default");
    require(settings.pad.controller == defaults.controller, "unreadable bindings keep the old ones");
    require(!gfx::padBindingFromString("key:NotAKey") && !gfx::padBindingFromString("sideways"),
            "unreadable binding text gives nothing");
    ui::parseSettings("[controller]\ncross.1 = none\n", settings);
    require(!settings.pad.slots(gfx::PadInput::Cross, false)[0].bound(), "'none' still clears a binding");
}

// Saving again replaces the file, as every autosave after the first does.
void saveOverExisting() {
    const auto folder = std::filesystem::temp_directory_path() / "dq8-ui-tests";
    const std::string path = (folder / "settings.ini").string();
    ui::Settings settings;
    require(ui::saveSettings(path, settings), "settings save to a new file");
    settings.volume = 7;
    require(ui::saveSettings(path, settings), "settings save over the old file");
    ui::Settings loaded;
    require(ui::loadSettings(path, loaded) && loaded.volume == 7, "the second save is the one read back");
    std::error_code error;
    std::filesystem::remove_all(folder, error);
}

void defaultBindingsRoundTrip() {
    const gfx::PadConfig defaults = gfx::PadConfig::defaults();
    for (const bool keyboard : {false, true})
        for (size_t input = 0; input < gfx::kPadInputCount; ++input)
            for (const auto &binding : defaults.slots(static_cast<gfx::PadInput>(input), keyboard)) {
                const std::string text = gfx::padBindingToString(binding);
                require(gfx::padBindingFromString(text) == binding, "binding '" + text + "' round-trips");
            }
}

// Keyboard and gamepad reach the menu's own controls: Tab moves to each and
// Space works it, as A does on a controller. ImGui leaves an InvisibleButton
// out of navigation unless it asks, which once made these mouse-only.
void keyboardReachesEveryControl() {
    ImGuiContext *context = ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // No renderer: the font atlas is built on demand and never uploaded.
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;

    bool on = false, first = true, pagePressed = false;
    int choice = 0;
    const char *const labels[] = {"One", "Two"};
    const auto frame = [&] {
        ImGui::NewFrame();
        if (std::exchange(first, false))
            ImGui::SetNextWindowFocus();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(400.0f, 300.0f));
        ImGui::Begin("controls");
        ui::toggle("toggle", &on);
        ui::segmented("choice", &choice, labels, 2);
        pagePressed |= ui::navItem("Page", ui::Icon::Display, false);
        ImGui::End();
        ImGui::Render();
    };
    const auto press = [&](ImGuiKey key) {
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        frame();
    };
    frame();
    press(ImGuiKey_Tab);
    press(ImGuiKey_Space);
    require(on, "Tab and Space reach a toggle");
    press(ImGuiKey_Tab);
    press(ImGuiKey_Tab);
    press(ImGuiKey_Space);
    require(choice == 1, "Tab and Space reach a segmented choice");
    press(ImGuiKey_Tab);
    press(ImGuiKey_Space);
    require(pagePressed, "Tab and Space reach a settings page");
    ImGui::DestroyContext(context);
}

void displayFits() {
    gfx::SdlGpuDisplayOptions options;
    fits(options, 1280u, 960u, 0, {0u, 0u, 1280u, 960u}, "4:3 fills a 4:3 window");
    fits(options, 1920u, 1080u, -1, {240u, 0u, 1440u, 1080u}, "4:3 pillarboxed in 16:9");
    fits(options, 1920u, 1080u, 1, {0u, 0u, 1920u, 1080u}, "auto follows the game to 16:9");
    options.aspect = gfx::SdlGpuAspect::Wide;
    fits(options, 1280u, 960u, 0, {0u, 120u, 1280u, 720u}, "16:9 letterboxed in 4:3");
    options.aspect = gfx::SdlGpuAspect::Native;
    fits(options, 1280u, 960u, 0, {91u, 0u, 1097u, 960u}, "square pixels keep 8:7");
    options.integerScale = true;
    fits(options, 1280u, 960u, 0, {128u, 32u, 1024u, 896u}, "integer native is exact on both axes");
    options.aspect = gfx::SdlGpuAspect::Standard;
    fits(options, 1280u, 1024u, 0, {42u, 64u, 1195u, 896u}, "integer 4:3 snaps the height");
    fits(options, 400u, 300u, 0, {0u, 0u, 400u, 300u}, "integer scaling gives way below 1x");
    options.aspect = gfx::SdlGpuAspect::Stretch;
    fits(options, 1000u, 300u, 0, {0u, 0u, 1000u, 300u}, "stretch fills any window");
}
// The HD art client's pure parts: the status file, the beat, the tools file and the command line.
// Nothing here starts the generator.
void writeText(const std::filesystem::path &path, const std::string &text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(file), "could not write " + hdart::pathToUtf8(path));
    file << text;
}

// A folder holding hdart-tools.txt and every part it names, as a working install has them.
void makeTools(const std::filesystem::path &folder) {
    std::filesystem::create_directories(folder / "modelos");
    writeText(folder / "python.exe", "");
    writeText(folder / "hdart_gerar.py", "");
    writeText(folder / "upscaler.exe", "");
    writeText(folder / "hdart-tools.txt",
              "# The generator's parts. Relative paths are taken from this folder.\n"
              "python=python.exe\n"
              "script=hdart_gerar.py\n"
              "upscaler=upscaler.exe\n"
              "models=modelos\n"
              "version=1.0\n");
}

void hdartStatusParse() {
    const hdart::Status full = hdart::parseStatus(
        "version=1\nid=77\nstate=running\nstage=frames\nstage_index=2\nstage_count=5\n"
        "done=3\ntotal=40\nunits_done=7\nunits_total=20\nelapsed_ms=4100\neta_ms=9000\n"
        "beat=12\nfailed=1\nerror=disk full\n");
    require(full.hasState && full.state == hdart::State::Running, "state=running is read");
    require(full.version == "1" && full.id == 77 && full.stage == "frames", "version, id and stage are read");
    require(full.stageIndex == 2 && full.stageCount == 5, "stage_index and stage_count are read");
    require(full.done == 3 && full.total == 40 && full.unitsDone == 7 && full.unitsTotal == 20,
            "done, total and the units are read");
    require(full.elapsedMs == 4100 && full.hasEta && full.etaMs == 9000 && full.beat == 12 && full.failed == 1,
            "elapsed time, eta, beat and failed are read");
    require(full.error == "disk full", "error is read whole");
    require(hdart::parseStatus("pid=4242\r\n").pid == 4242 && hdart::parseStatus("pid=x\n").pid == 0,
            "the generator's process id is read, and an unreadable one is 0");
    const hdart::Snapshot shown = hdart::makeSnapshot(full, hdart::Heartbeat(), 0);
    require(shown.percent == 35, "7 of 20 units is 35 percent");
    require(shown.detail == "3/40", "done and total are shown as 3/40");
    require(shown.hasEta && shown.etaMs == 9000 && !shown.interrupted,
            "a present eta is shown, and a job with no stall is not interrupted");

    // A file cut short, with CRLF line ends and a key this client does not know.
    const hdart::Status cut = hdart::parseStatus("future_key=1\r\nstate=running\r\nunits_done=3\r\nunits_to");
    require(cut.hasState && cut.state == hdart::State::Running, "a cut file keeps the state it has");
    const hdart::Snapshot partial = hdart::makeSnapshot(cut, hdart::Heartbeat(), 0);
    require(partial.percent == -1, "with no units_total the percentage is unknown");
    require(partial.detail.empty(), "with no total the text is empty");
    require(!partial.hasEta, "a missing eta is hidden");

    const hdart::Status odd = hdart::parseStatus("state=done\r\nstage_index=abc\r\nstate_extra=1\r\n");
    require(odd.state == hdart::State::Done && odd.stageIndex == 0, "an unreadable number keeps its default");
    require(!hdart::parseStatus("state=paused\n").hasState, "an unknown state is not read");
    require(!hdart::parseStatus("").hasState, "an empty file has no state");
}

// Only a finished pack can be outdated: one made under an older recipe, or with none named. A newer recipe is not.
void hdartRecipe() {
    const auto outdated = [](const std::string &text) {
        return hdart::makeSnapshot(hdart::parseStatus(text), hdart::Heartbeat(), 0).outdated;
    };
    require(hdart::parseStatus("recipe=2\r\n").recipe == 2 && hdart::parseStatus("recipe=x\n").recipe == 0,
            "the recipe is read, and an unreadable one is 0");
    require(!outdated("version=1\nrecipe=2\nstate=done\n"), "a pack made under the current recipe is not outdated");
    require(outdated("version=1\nstate=done\n"), "a finished pack with no recipe is outdated");
    require(outdated("version=1\nrecipe=1\nstate=done\n"), "a finished pack made under recipe 1 is outdated");
    require(outdated("state=done\nrecipe=x\n"), "an unreadable recipe counts as none");
    require(!outdated("version=1\nrecipe=3\nstate=done\n"), "a newer recipe is not outdated");
    require(!outdated("version=1\nstate=running\n"), "a job still working is not outdated");
    require(!outdated(""), "no status is not outdated");
}

// A snapshot in the given state; the stall and the generator's process are as the caller says.
hdart::Snapshot jobState(hdart::State state, bool interrupted = false, bool alive = false) {
    hdart::Snapshot job;
    job.state = state;
    job.interrupted = interrupted;
    job.alive = alive;
    return job;
}

// The pack is read again once a working job ends, and refreshed at most every 2 s while its done count rises.
void hdartPackRefresh() {
    using hdart::State;
    const hdart::Snapshot running = jobState(State::Running);
    const hdart::Snapshot done = jobState(State::Done);

    {
        // Running, then Done: exactly one reload, and none after that.
        hdart::PackRefresh pack;
        int reloads = 0;
        for (const hdart::Snapshot *job : {&running, &running, &done, &done, &done})
            if (pack.step(*job, std::nullopt, 0.0).reload)
                ++reloads;
        require(reloads == 1, "a job that ends reloads the pack exactly once");
    }
    {
        // Done, but never seen working: nothing to read again.
        hdart::PackRefresh pack;
        int reloads = 0;
        for (double at : {0.0, 1.0, 2.0})
            if (pack.step(done, std::nullopt, at).reload)
                ++reloads;
        require(reloads == 0, "a finished pack that was never seen working is not reloaded");
    }
    {
        // Interrupted with no generator behind it: the job is gone, so the pack is reloaded once.
        hdart::PackRefresh gone;
        gone.step(running, std::nullopt, 0.0);
        int reloads = 0;
        for (int i = 0; i < 3; ++i)
            if (gone.step(jobState(State::Running, true, false), std::nullopt, 0.0).reload)
                ++reloads;
        require(reloads == 1, "an interrupted job with no process behind it reloads the pack once");

        // Interrupted with its generator still alive: it is hung, not gone, so nothing is reloaded.
        hdart::PackRefresh hung;
        hung.step(running, std::nullopt, 0.0);
        int hungReloads = 0;
        for (int i = 0; i < 3; ++i)
            if (hung.step(jobState(State::Running, true, true), std::nullopt, 0.0).reload)
                ++hungReloads;
        require(hungReloads == 0, "an interrupted job whose generator is alive does not reload the pack");
    }
    {
        // Every call raises the done count, so every call owes a refresh; the refreshes come 2 s apart.
        hdart::PackRefresh pack;
        std::vector<double> refreshes;
        uint64_t count = 0;
        for (double at : {0.0, 0.5, 1.0, 1.9, 2.0, 2.1, 3.0, 3.5, 4.0}) {
            ++count;
            if (pack.step(running, count, at).refresh)
                refreshes.push_back(at);
        }
        require(refreshes == std::vector<double>({0.0, 2.0, 4.0}),
                "a rising done count refreshes the pack at most once every 2 s");
        require(!pack.step(running, count, 10.0).refresh, "a done count that stays the same asks for no refresh");
    }
}

// The menu offers Update HD art for a finished pack that is outdated and has no missing image, and for nothing else.
void hdartOffersUpdate() {
    hdart::Snapshot outdated = jobState(hdart::State::Done);
    outdated.outdated = true;
    require(hdart::offersUpdate(outdated), "a finished, outdated pack offers the update");
    hdart::Snapshot incomplete = outdated;
    incomplete.failed = 2;
    require(!hdart::offersUpdate(incomplete), "a pack with images missing does not offer the update");
    require(!hdart::offersUpdate(jobState(hdart::State::Done)), "a pack made under the current recipe does not offer it");
    hdart::Snapshot working = outdated;
    working.state = hdart::State::Running;
    require(!hdart::offersUpdate(working), "a job still working does not offer the update");
    const hdart::Snapshot fromStatus =
        hdart::makeSnapshot(hdart::parseStatus("version=1\nrecipe=1\nstate=done\n"), hdart::Heartbeat(), 0);
    require(hdart::offersUpdate(fromStatus), "a status that names an older recipe offers the update");
}

void hdartHeartbeat() {
    hdart::Heartbeat beat;
    beat.observe(5, 1000);
    require(!beat.stalled(15999), "a beat that last moved 14.999 s ago is not stalled");
    require(beat.stalled(16000), "a beat still for 15 s is stalled");
    beat.observe(5, 16000);
    require(beat.stalled(16000), "the same beat is not movement");
    beat.observe(6, 16100);
    require(!beat.stalled(16100), "a beat that moves again is live");

    // A working job whose beat stopped is interrupted; a finished one is not.
    const hdart::Status working = hdart::parseStatus("state=running\nbeat=6\n");
    const hdart::Status finished = hdart::parseStatus("state=done\nbeat=6\n");
    hdart::Heartbeat stopped;
    stopped.observe(6, 0);
    require(hdart::makeSnapshot(working, stopped, 15000).interrupted,
            "a working job whose beat stopped for 15 s is interrupted");
    require(!hdart::makeSnapshot(working, stopped, 14999).interrupted, "14.999 s is not yet interrupted");
    require(!hdart::makeSnapshot(finished, stopped, 15000).interrupted, "a finished job is never interrupted");
}

void hdartLocate() {
    // Windows and Linux run the generator; the other systems say so in toolsProblem.
#if defined(_WIN32) || defined(__linux__)
    constexpr bool runsHere = true;
#else
    constexpr bool runsHere = false;
#endif
    const auto root = std::filesystem::temp_directory_path() / "dq8-hdart-tests";
    std::error_code error;
    std::filesystem::remove_all(root, error);
    const auto game = root / "jogo";
    const auto other = root / "outro";
    makeTools(game);
    makeTools(other);
    const std::string settings = hdart::pathToUtf8(game / "settings.ini");

    // Beside settings.ini: found, and its relative paths are taken from its own folder.
    const hdart::Tools found = hdart::locateTools(settings, "");
    require(found.found && found.file == hdart::pathToUtf8(game / "hdart-tools.txt"),
            "hdart-tools.txt is found beside settings.ini");
    require(found.python == hdart::pathToUtf8(game / "python.exe") &&
                found.script == hdart::pathToUtf8(game / "hdart_gerar.py") &&
                found.upscaler == hdart::pathToUtf8(game / "upscaler.exe") &&
                found.models == hdart::pathToUtf8(game / "modelos") && found.version == "1.0",
            "relative paths are taken from the folder of hdart-tools.txt");
    require(hdart::toolsProblem(found).empty() == runsHere,
            "complete tools can run the generator on Windows and Linux only");

    // A part that is missing makes the tools unusable.
    std::filesystem::remove(game / "upscaler.exe", error);
    require(!hdart::toolsProblem(hdart::locateTools(settings, "")).empty(), "a missing upscaler is a problem");
    writeText(game / "upscaler.exe", "");

    // DQ8_HDART_TOOLS names the file, or the folder that holds it, instead of the one beside settings.ini.
    const std::string otherFile = hdart::pathToUtf8(other / "hdart-tools.txt");
    require(hdart::locateTools(settings, otherFile).file == otherFile, "DQ8_HDART_TOOLS can name the file");
    require(hdart::locateTools(settings, hdart::pathToUtf8(other)).file == otherFile,
            "DQ8_HDART_TOOLS can name the folder that holds the file");
    require(!hdart::locateTools(settings, hdart::pathToUtf8(root / "nada" / "hdart-tools.txt")).found,
            "a DQ8_HDART_TOOLS that finds nothing does not fall back to the folder beside settings.ini");

    // Without a tools file there is nothing found and nothing to run.
    const std::string bare = hdart::pathToUtf8(root / "vazio" / "settings.ini");
    require(!hdart::locateTools(bare, "").found, "without a tools file nothing is found");
    require(!hdart::toolsProblem(hdart::locateTools(bare, "")).empty(),
            "without a tools file the generator is unavailable");

    std::filesystem::remove_all(root, error);
}

// A folder name with accents keeps its UTF-8 in the tools file and in the command line.
void hdartAccentedPaths() {
    const auto root = std::filesystem::temp_directory_path() / "dq8-hdart-tests";
    std::error_code error;
    std::filesystem::remove_all(root, error);
    const std::string name = std::string("pasta com a\xC3\xA7\xC3\xA3") + "o";
    const std::filesystem::path folder = root / hdart::pathFromUtf8(name);
    makeTools(folder);

    const hdart::Tools tools = hdart::locateTools(hdart::pathToUtf8(folder / "settings.ini"), "");
    require(tools.found, "a folder with accents holds the tools file");
    require(tools.python == hdart::pathToUtf8(folder / "python.exe") && tools.python.find(name) != std::string::npos,
            "the accented path of the python is kept as UTF-8");

    const std::string dataDir = hdart::pathToUtf8(folder / "dados do jogo");
    const std::string command =
        hdart::commandLine(hdart::generatorArguments(tools, dataDir, hdart::pathToUtf8(folder), 7));
    require(command.find("\"" + tools.python + "\" -I -X utf8 ") == 0,
            "the command starts with the quoted python and the interpreter flags");
    require(command.find("--dados \"" + dataDir + "\"") != std::string::npos,
            "a data folder with a space is quoted");

    std::filesystem::remove_all(root, error);
}

// A pack's images are the <group>/<16 hex digits>.png files of its groups; work folders, other names and deeper
// files are not counted, and a missing folder counts nothing.
void hdartCountPackImages() {
    const std::string name = std::string("dq8-contagem-a\xC3\xA7\xC3\xA3") + "o";
    const auto root = std::filesystem::temp_directory_path() / hdart::pathFromUtf8(name);
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root / "icones");
    writeText(root / "icones" / "0123456789abcdef.png", "png");
    // Not counted: a work folder, an upper-case name, a picture at the root, and a picture one folder further down.
    std::filesystem::create_directories(root / "_trabalho" / "icones");
    writeText(root / "_trabalho" / "icones" / "fedcba9876543210.png", "png");
    writeText(root / "icones" / "0123456789ABCDEF.png", "png");
    writeText(root / "0123456789abcdef.png", "png");
    std::filesystem::create_directories(root / "icones" / "sub");
    writeText(root / "icones" / "sub" / "fedcba9876543210.png", "png");

    require(hdart::countPackImages(hdart::pathToUtf8(root)) == 1,
            "only the group's image is counted, not the work folder, upper case, root or deeper files");
    require(hdart::countPackImages(hdart::pathToUtf8(root / "nao-existe")) == 0,
            "a missing folder counts nothing");
    std::filesystem::remove_all(root, error);
}

void hdartCommand() {
    hdart::Tools tools;
    tools.python = "C:\\Python 3\\python.exe";
    tools.script = "C:\\hd\\gerar.py";
    tools.upscaler = "C:\\hd\\upscaler.exe";
    tools.models = "C:\\hd\\modelos";
    const std::string dataDir = std::string("C:\\Jogos\\Dados \xC3\xA7") + "\\";
    const std::vector<std::string> args = hdart::generatorArguments(tools, dataDir, "D:\\Pacote", 42);
    const std::vector<std::string> expected = {tools.python, "-I",         "-X",          "utf8",
                                               tools.script, "--dados",    dataDir,       "--saida",
                                               "D:\\Pacote", "--upscaler", tools.upscaler, "--modelos",
                                               tools.models, "--id",       "42"};
    require(args == expected, "the arguments are python -I -X utf8, the script, then the options in order");
    // The backslash that ends a quoted path is doubled, so it does not escape the closing quote.
    const std::string line = hdart::commandLine(args);
    require(line == std::string("\"C:\\Python 3\\python.exe\" -I -X utf8 C:\\hd\\gerar.py --dados "
                                "\"C:\\Jogos\\Dados \xC3\xA7") +
                        "\\\\\" --saida D:\\Pacote --upscaler C:\\hd\\upscaler.exe --modelos C:\\hd\\modelos --id 42",
            "the command line quotes the spaced paths and doubles the backslash that ends a quoted path");
    require(hdart::commandLine({"", "a\"b", "c\\"}) == "\"\" \"a\\\"b\" c\\",
            "an empty argument is quoted, a quote is escaped, and a plain backslash is left alone");
}

// Without a tools file the job cannot start, and there is nothing to cancel or to show.
void hdartJobWithoutTools() {
    const auto root = std::filesystem::temp_directory_path() / "dq8-hdart-tests";
    hdart::HdArtJob job(hdart::pathToUtf8(root / "sem-ferramentas" / "settings.ini"));
    std::string error;
    require(!job.start("", "", error) && !error.empty(), "start needs a data folder and a package folder");
    require(!job.cancel(), "with no job working there is nothing to cancel");
    require(!job.forceStop(error) && !error.empty(), "with no job working Force stop stops nothing");
    require(job.snapshot().state == hdart::State::None, "a job that has not started shows no state");
    require(job.available() == job.problem().empty(), "available() is true exactly when the problem is empty");
}

// The start of a 16-bit program: an MZ header whose new-header offset points at an NE signature.
std::string sixteenBitProgram() {
    std::string text(0x80, '\0');
    text[0] = 'M';
    text[1] = 'Z';
    text[0x3C] = 0x40; // the offset of the new header, little-endian
    text[0x40] = 'N';
    text[0x41] = 'E';
    return text;
}

// The generator's python is checked before it is launched: a missing, damaged or 16-bit program is refused.
void hdartExecutableProblem() {
    const auto root = std::filesystem::temp_directory_path() / "dq8-hdart-tests";
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root);
    require(!hdart::executableProblem(hdart::pathToUtf8(root / "nao-existe.exe")).empty(),
            "a missing program is a problem");
    writeText(root / "danificado.exe", "isto nao e um programa");
    require(!hdart::executableProblem(hdart::pathToUtf8(root / "danificado.exe")).empty(),
            "a damaged file is a problem");
    writeText(root / "16bits.exe", sixteenBitProgram());
    require(!hdart::executableProblem(hdart::pathToUtf8(root / "16bits.exe")).empty(),
            "a 16-bit program is a problem");
    std::filesystem::remove_all(root, error);
}

#if defined(_WIN32) || defined(__linux__)
// The live tests run the real client against hdart_fake_generator, whose path main() takes as its
// argument. Each case has a folder of its own: a game data folder with mode.txt and a tools file that
// names the stand-in, and a package folder. Its files are not removed, so a failed case can be read.
std::filesystem::path g_fakeGenerator;

std::string readText(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void writeQuietly(const std::filesystem::path &path, const std::string &text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
}

// This test process's id, as a status names a generator's process.
uint64_t ownProcessId() {
#if defined(_WIN32)
    return GetCurrentProcessId();
#else
    return static_cast<uint64_t>(getpid());
#endif
}

// The work folder's lock file, held by the test the way a generator holds it: byte 0 of trava.lock on
// Windows, flock on Linux. lock() is false while another holder has it. Closing the object releases it.
class LockFile {
public:
    explicit LockFile(const std::filesystem::path &file) {
#if defined(_WIN32)
        handle_ = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
        require(handle_ != INVALID_HANDLE_VALUE, "the test can open the lock file");
#else
        fd_ = open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        require(fd_ >= 0, "the test can open the lock file");
#endif
    }
    ~LockFile() {
#if defined(_WIN32)
        CloseHandle(handle_);
#else
        close(fd_);
#endif
    }
    LockFile(const LockFile &) = delete;
    LockFile &operator=(const LockFile &) = delete;

    bool lock() {
#if defined(_WIN32)
        return LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped_) != FALSE;
#else
        return flock(fd_, LOCK_EX | LOCK_NB) == 0;
#endif
    }
    void unlock() {
#if defined(_WIN32)
        UnlockFileEx(handle_, 0, 1, 0, &overlapped_);
#else
        flock(fd_, LOCK_UN);
#endif
    }

private:
#if defined(_WIN32)
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    OVERLAPPED overlapped_{};
#else
    int fd_ = -1;
#endif
};

struct LiveCase {
    std::filesystem::path root;
    std::filesystem::path data;
    std::filesystem::path package;
    std::string settings;

    LiveCase(const std::string &name, const std::string &mode)
        : root(std::filesystem::temp_directory_path() / "dq8-hdart-live" / name), data(root / "jogo"),
          package(root / "pacote"), settings(hdart::pathToUtf8(root / "jogo" / "settings.ini")) {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(data / "modelos");
        writeText(data / "hdart_gerar.py", "");
        writeText(data / "upscaler.exe", "");
        writeText(data / "hdart-tools.txt",
                  "python=" + hdart::pathToUtf8(g_fakeGenerator) + "\nscript=hdart_gerar.py\n" +
                      "upscaler=upscaler.exe\nmodels=modelos\nversion=1.0\n");
        setMode(mode);
    }

    // Lets any stand-in left waiting end, whatever the checks did.
    ~LiveCase() {
        for (int unit = 1; unit <= 8; ++unit)
            writeQuietly(data / ("passo-" + std::to_string(unit)), "");
        writeQuietly(data / "parar", "");
    }
    LiveCase(const LiveCase &) = delete;
    LiveCase &operator=(const LiveCase &) = delete;

    void setMode(const std::string &mode) { writeText(data / "mode.txt", mode); }
    void release(int unit) const { writeQuietly(data / ("passo-" + std::to_string(unit)), ""); }
    std::filesystem::path work() const { return package / "_trabalho"; }
};

bool startCase(hdart::HdArtJob &job, const LiveCase &live, std::string &error) {
    return job.start(hdart::pathToUtf8(live.data), hdart::pathToUtf8(live.package), error);
}

// Polls the job's reading until the test holds, or the seconds run out.
template <typename Test> bool waitUntil(const hdart::HdArtJob &job, Test test, int seconds) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    for (;;) {
        if (test(job.snapshot()))
            return true;
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

bool isState(const hdart::Snapshot &shown, hdart::State state) { return shown.state == state; }

bool isRunning(const hdart::Snapshot &shown) { return hdart::isWorking(shown.state) && !shown.interrupted; }

void liveRunToDone() {
    LiveCase live("concluir", "units=2\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the run reaches done");
    const hdart::Snapshot done = job.snapshot();
    require(done.id != 0 && done.percent == 100 && done.detail == "2/2", "done shows 100 percent and 2/2");
    require(done.failed == 0 && done.error.empty() && !done.interrupted, "a clean run has no failure or error");
}

void liveRelativePaths() {
    LiveCase live("relativo", "units=1\n");
    const std::filesystem::path before = std::filesystem::current_path();
    std::filesystem::current_path(live.root);
    hdart::HdArtJob job(live.settings);
    std::string error;
    const bool started = job.start("jogo", "pacote", error);
    std::filesystem::current_path(before);
    require(started, "relative folders start a job: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "a job started from relative folders reaches done");
    require(std::filesystem::exists(live.work() / "status.txt"), "the status lands in the package folder");
}

void liveSecondClientFollows() {
    LiveCase live("segundo", "gate units=1\n");
    hdart::HdArtJob first(live.settings);
    std::string error;
    require(startCase(first, live, error), "the first client starts the job: " + error);
    require(waitUntil(first, isRunning, 10), "the job is running");
    const uint64_t id = first.snapshot().id;

    hdart::HdArtJob second(live.settings);
    second.watchPackage(hdart::pathToUtf8(live.package));
    require(waitUntil(second, [id](const hdart::Snapshot &s) { return s.id == id && isRunning(s); }, 10),
            "a client that only watches sees the same job");
    // A start from the second client joins the job that runs: nothing is started twice.
    require(startCase(second, live, error), "a start that finds the job running succeeds: " + error);
    require(waitUntil(second, [id](const hdart::Snapshot &s) { return s.id == id; }, 10),
            "the joined job keeps the first job's id");
    require(first.snapshot().id == id, "the first job keeps its id");

    live.release(1);
    require(waitUntil(first, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the first client sees the job finish");
    require(waitUntil(second, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the watching client sees the job finish");
}

// Runs one job of the stand-in in a folder of its own, and tells whether the pack it finished is outdated.
bool liveOutdated(const std::string &name, const std::string &mode) {
    LiveCase live(name, mode);
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the run reaches done");
    return job.snapshot().outdated;
}

void liveOutdatedPack() {
    require(liveOutdated("receita-antiga", "units=1 recipe=1\n"), "a pack the generator made under recipe 1 is outdated");
    require(liveOutdated("receita-ausente", "units=1 norecipe\n"),
            "a pack whose status names no recipe is outdated");
    require(!liveOutdated("receita-atual", "units=1\n"), "a pack made under the current recipe is not outdated");
}

void liveAttachKeepsStatus() {
    LiveCase live("anexar", "gate quiet units=1\n");
    hdart::HdArtJob first(live.settings);
    std::string error;
    require(startCase(first, live, error), "the first client starts the job: " + error);
    // Running, not merely Starting: only then has the generator written its own status, which the
    // stale one must replace below.
    require(waitUntil(first, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Running); }, 10),
            "the job is running");
    const uint64_t id = first.snapshot().id;

    // A finished status from an older job is in the folder while the generator holds the lock.
    writeText(live.work() / "status.txt",
              "version=1\nid=5\nstate=done\ndone=9\ntotal=9\nunits_done=9\nunits_total=9\n");
    hdart::HdArtJob second(live.settings);
    require(startCase(second, live, error), "a start that finds a live generator attaches: " + error);
    require(second.snapshot().state == hdart::State::Starting, "an attached job shows Starting at once");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    require(second.snapshot().state == hdart::State::Starting && second.snapshot().id != 5,
            "the old done status is not shown while a generator holds the lock");
    require(readText(live.work() / "status.txt").find("id=5") != std::string::npos,
            "attaching does not delete the status");

    live.release(1);
    require(waitUntil(second, [id](const hdart::Snapshot &s) { return s.id == id && isState(s, hdart::State::Done); },
                      30),
            "the attached client sees the job's own done status");
}

// Another holder of the log stands for a generator that started a moment ago: a write handle that does not share
// writing on Windows, flock on Linux.
void liveBusyLogAttaches() {
    LiveCase live("log-ocupado", "units=1\n");
    std::filesystem::create_directories(live.work());
    const std::filesystem::path logPath = live.work() / "gerador.log";
    writeText(logPath, "guardado");
#if defined(_WIN32)
    HANDLE hold = CreateFileW(logPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(hold != INVALID_HANDLE_VALUE, "the test can hold the log");
#else
    LockFile hold(logPath);
    require(hold.lock(), "the test can hold the log");
#endif

    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a busy log attaches instead of failing: " + error);
    require(job.snapshot().state == hdart::State::Starting, "the attached job shows Starting");
#if defined(_WIN32)
    CloseHandle(hold);
#else
    hold.unlock();
#endif
    require(readText(logPath) == "guardado", "the busy log is not truncated");
    require(!std::filesystem::exists(live.work() / "status.txt"), "no status is written by an attach");
}

void liveRetryAfterCrash() {
    // The generator exits with code 1 and no final status: its last status still says running.
    LiveCase live("falha", "end=none exit=1 units=1\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Error); }, 30),
            "a generator that exits with 1 shows Error");
    require(job.snapshot().error.find("code 1") != std::string::npos, "the error names the exit code");

    live.setMode("units=1\n");
    require(startCase(job, live, error), "a new run starts after the crash: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the new run reaches done");
    require(!isState(job.snapshot(), hdart::State::Error) && job.snapshot().error.empty(),
            "the old error does not stick to the new run");
}

void liveCancel() {
    LiveCase live("cancelar", "gate units=2\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(waitUntil(job, isRunning, 10), "the job is running");
    require(job.cancel(), "cancel asks a working job to stop");
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Cancelled); }, 15),
            "the run stops as cancelled");
    require(job.snapshot().error.empty() && !job.snapshot().interrupted, "a cancelled run is not an error");
}

void liveCancelAtStart() {
    // The cancel comes before the generator has begun: its own start removes the request, and the
    // client sends it again while the job works.
    LiveCase live("cancelar-na-partida", "gate units=2\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(job.cancel(), "cancel is accepted while the job starts");
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Cancelled); }, 15),
            "a cancel asked at the start still stops the run");
}

void liveExitCodes() {
    {
        LiveCase live("codigo-0", "end=done units=1\n");
        hdart::HdArtJob job(live.settings);
        std::string error;
        require(startCase(job, live, error), "exit 0: a job starts: " + error);
        require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
                "exit 0 with a done status is done");
        require(job.snapshot().error.empty(), "exit 0 is not an error");
    }
    {
        // The generator's own error: its status keeps the message it wrote.
        LiveCase live("codigo-1", "end=error units=1\n");
        hdart::HdArtJob job(live.settings);
        std::string error;
        require(startCase(job, live, error), "exit 1: a job starts: " + error);
        require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Error); }, 30),
                "exit 1 with an error status is Error");
        require(job.snapshot().error == "fake failure", "the status keeps the error it wrote");
    }
    {
        // No final status: the exit code is the error.
        LiveCase live("codigo-2", "end=none exit=2 units=1\n");
        hdart::HdArtJob job(live.settings);
        std::string error;
        require(startCase(job, live, error), "exit 2: a job starts: " + error);
        require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Error); }, 30),
                "exit 2 without a status is Error");
        require(job.snapshot().error.find("code 2") != std::string::npos, "the error names code 2");
    }
    {
        // Another run owns the package: that is not an error for this client.
        LiveCase live("codigo-3", "early exit=3\n");
        hdart::HdArtJob job(live.settings);
        std::string error;
        require(startCase(job, live, error), "exit 3: a job starts: " + error);
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        require(!isState(job.snapshot(), hdart::State::Error), "exit 3 is not an error");
    }
    {
        LiveCase live("codigo-4", "end=cancelled units=1\n");
        hdart::HdArtJob job(live.settings);
        std::string error;
        require(startCase(job, live, error), "exit 4: a job starts: " + error);
        require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Cancelled); }, 30),
                "exit 4 with a cancelled status is Cancelled");
        require(job.snapshot().error.empty(), "a cancelled run is not an error");
    }
    {
        // The process ends with no status at all: no error appears while it ends.
        LiveCase live("codigo-sem-status", "early exit=0\n");
        hdart::HdArtJob job(live.settings);
        std::string error;
        require(startCase(job, live, error), "a silent exit: a job starts: " + error);
        for (int tick = 0; tick < 25; ++tick) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            require(!isState(job.snapshot(), hdart::State::Error), "a silent exit shows no Error while it ends");
        }
    }
}

void liveHungThenGone() {
    LiveCase live("travado", "hang units=1\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && s.alive; }, 40),
            "a generator that stops beating is hung while its lock is held");
    // Ending it without a final status leaves nothing working: it is gone, not hung.
    writeQuietly(live.data / "parar", "");
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && !s.alive; }, 15),
            "once it ends without a status it is gone");
}

// A start that fails once a job has finished: the status it removed was that job's, so no job is shown,
// and the error of the start stays.
void liveFailedStartKeepsItsError() {
    LiveCase live("erro-partida", "units=1\n");
    std::filesystem::copy_file(g_fakeGenerator, live.data / "gerador.exe",
                               std::filesystem::copy_options::overwrite_existing);
    writeText(live.data / "hdart-tools.txt",
              "python=gerador.exe\nscript=hdart_gerar.py\nupscaler=upscaler.exe\nmodels=modelos\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    const auto ended = [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done) && !s.alive; };
    require(waitUntil(job, ended, 30), "the run reaches done and its generator ends");
    const uint64_t old = job.snapshot().id;
    require(old != 0, "the finished job has an id");

    // The stand-in is removed, so CreateProcess fails at once, with no window. A file with invalid contents is
    // not used here: a 16-bit loader dialog was seen with one.
    std::filesystem::remove(live.data / "gerador.exe");
    require(!startCase(job, live, error) && !error.empty(), "a start that cannot launch fails with an error");
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.id == 0; }, 10),
            "the failed start leaves no job shown");
    require(!hdart::startErrorOutdated(old, job.snapshot().id), "with no job shown, the error of the start stays");
    require(hdart::startErrorOutdated(old, old + 1), "another job shown drops that error");
}

// A cancel asked of a hung job does not outlive that job: a job another client starts afterwards runs on.
void liveCancelDiesWithTheJob() {
    LiveCase live("cancelar-morta", "hang units=2\n");
    hdart::HdArtJob menu(live.settings);
    hdart::HdArtJob launcher(live.settings);
    std::string error;
    require(startCase(menu, live, error), "a job starts: " + error);
    require(waitUntil(menu, [](const hdart::Snapshot &s) { return s.interrupted && s.alive; }, 40),
            "a generator that stops beating is hung while its lock is held");
    require(menu.cancel(), "cancel asks the hung job to stop");
    // The hung generator reads no request. It ends once parar appears, without a final status.
    writeQuietly(live.data / "parar", "");
    require(waitUntil(menu, [](const hdart::Snapshot &s) { return s.interrupted && !s.alive; }, 15),
            "once it ends without a status it is gone");

    // Another client starts a new job in the same folder: the cancel asked above must not reach it.
    std::filesystem::remove(live.data / "parar");
    live.setMode("gate units=2\n");
    require(startCase(launcher, live, error), "a new job starts after the kill: " + error);
    std::this_thread::sleep_for(std::chrono::milliseconds(4000));
    require(isRunning(launcher.snapshot()), "the new job still runs 4 s after its start");

    live.release(1);
    live.release(2);
    require(waitUntil(launcher, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the new job finishes once its images are released");
}

// A python that cannot run is refused before it is launched: on Windows it is not a Windows program, and on Linux
// it has no execute permission, which the file written here does not have. The error is the check's own, and no
// generator status is written. The stand-in itself passes the check.
void liveBrokenPythonRefused() {
    LiveCase live("python-invalido", "units=1\n");
    writeText(live.data / "python-danificado.exe", sixteenBitProgram());
    writeText(live.data / "hdart-tools.txt", "python=python-danificado.exe\nscript=hdart_gerar.py\n"
                                              "upscaler=upscaler.exe\nmodels=modelos\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(!startCase(job, live, error), "a python that cannot run does not start");
    require(error.find("The generator's python is ") == 0, "the error is the check's own: " + error);
#if defined(__linux__)
    require(error.find("not executable") != std::string::npos,
            "on Linux the refusal is the execute permission: " + error);
#endif
    require(error.find("Could not start") == std::string::npos, "the launch is not attempted");
    require(!std::filesystem::exists(live.work() / "status.txt"), "no status is written by a refused start");
    require(hdart::executableProblem(hdart::pathToUtf8(g_fakeGenerator)).empty(),
            "the stand-in is a program this system runs and passes the check");
}

// Force stop ends a hung generator: the images made stay, the job is interrupted and not an error, and Continue
// runs a new job that finishes.
void liveForceStopHung() {
    LiveCase live("parar-travado", "hang units=3\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && s.alive; }, 40),
            "the generator is hung while its lock is held");
    const hdart::Status status = hdart::parseStatus(readText(live.work() / "status.txt"));
    require(status.pid != 0 && status.pid != ownProcessId(), "the status names the generator's own process");

    require(job.cancel(), "a cancel is sent to the hung job");
    require(job.forceStop(error), "Force stop ends the hung generator: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && !s.alive; }, 15),
            "once it is ended the job is interrupted and not alive");
    require(job.snapshot().state == hdart::State::Running && job.snapshot().error.empty(),
            "a forced stop is not an error: the job keeps its state");

    live.setMode("units=2\n");
    require(startCase(job, live, error), "Continue starts a new run: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the continued run reaches done");
}

// Force stop ends only the generator's process. This test holds the work folder's lock, and its status names this
// test's own process, which is not a python: nothing is stopped. A status with no id is refused too.
void liveForceStopRefusesStranger() {
    LiveCase live("parar-estranho", "units=1\n");
    const std::filesystem::path work = live.work();
    std::filesystem::create_directories(work);
    LockFile lock(work / "trava.lock");
    require(lock.lock(), "the test holds the lock, as a generator would");

    writeText(work / "status.txt", "version=1\nid=9\nstate=running\nbeat=1\n");
    hdart::HdArtJob job(live.settings);
    job.watchPackage(hdart::pathToUtf8(live.package));
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && s.alive; }, 25),
            "a stalled status with the lock held is hung");
    std::string error;
    require(!job.forceStop(error) && error.find("does not say which process") != std::string::npos,
            "a status with no process id stops nothing: " + error);

    // The test's own process is named: it is not a python running this job's script, so it is left running.
    writeText(work / "status.txt", "version=1\nid=9\nstate=running\nbeat=1\npid=" + std::to_string(ownProcessId()) +
                                       "\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // the client reads the status once a second
    require(!job.forceStop(error) && error.find("is not the generator's python") != std::string::npos,
            "a process that is not a python is left running: " + error);
    require(job.snapshot().interrupted && job.snapshot().alive, "the job is still hung, and nothing was ended");
    lock.unlock();
}

#if defined(_WIN32)
// Windows only for now: these start a second process with CreateProcessW and end it with TerminateProcess.
// A stand-in named python.exe that only waits: the process that took the id a generator once had. Started by the
// test as its own child, and ended by it.
struct StrangerPython {
    PROCESS_INFORMATION process{};
    explicit StrangerPython(LiveCase &live) {
        const std::filesystem::path python = live.data / "python.exe";
        std::filesystem::copy_file(g_fakeGenerator, python, std::filesystem::copy_options::overwrite_existing);
        live.setMode("mute");
        std::wstring command = L"\"" + python.wstring() + L"\" --dados \"" + live.data.wstring() + L"\" --saida \"" +
                               (live.root / "outro").wstring() + L"\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        require(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                               &startup, &process) != FALSE,
                "the test can start a process named python.exe");
    }
    ~StrangerPython() {
        TerminateProcess(process.hProcess, 0); // only this test's own child
        WaitForSingleObject(process.hProcess, 3000);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    StrangerPython(const StrangerPython &) = delete;
    StrangerPython &operator=(const StrangerPython &) = delete;
    bool running() const { return WaitForSingleObject(process.hProcess, 300) == WAIT_TIMEOUT; }
};

// Moves a file's last write time by `seconds`, its text untouched.
void shiftWriteTime(const std::filesystem::path &file, int seconds) {
    std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(seconds));
}

// Every refusal here names a live python.exe, so only the check under test keeps it alive.
void liveForceStopRefusals() {
    LiveCase live("parar-recusas", "units=1\n");
    const std::filesystem::path work = live.work();
    std::filesystem::create_directories(work);
    StrangerPython stranger(live);
    const std::string pid = std::to_string(stranger.process.dwProcessId);
    const auto statusText = [&](int id, int beat) {
        return "version=1\nid=" + std::to_string(id) + "\nstate=running\nbeat=" + std::to_string(beat) +
               "\npid=" + pid + "\n";
    };
    HANDLE lock = CreateFileW((work / "trava.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    require(lock != INVALID_HANDLE_VALUE, "the test can open the lock file");
    OVERLAPPED overlapped{};
    const auto take = [&] {
        require(LockFileEx(lock, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped),
                "the test holds the lock, as a generator would");
    };
    take();
    writeText(work / "status.txt", statusText(9, 1));
    hdart::HdArtJob job(live.settings);
    job.watchPackage(hdart::pathToUtf8(live.package));
    std::string error;

    require(!job.forceStop(error) && error.find("still reporting") != std::string::npos,
            "a job that has not stalled is left running: " + error);
    require(stranger.running(), "nothing was ended while the job reports");

    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && s.alive; }, 25),
            "a stalled status with the lock held is hung");

    UnlockFileEx(lock, 0, 1, 0, &overlapped);
    require(!job.forceStop(error) && error.find("lock is free") != std::string::npos,
            "with the lock free nothing is stopped: " + error);
    require(stranger.running(), "nothing was ended with the lock free");
    take();

    shiftWriteTime(work / "status.txt", -3600);
    require(!job.forceStop(error) && error.find("began after") != std::string::npos,
            "a python that began after the status is left running: " + error);
    require(stranger.running(), "nothing was ended: the process is newer than the status");
    shiftWriteTime(work / "status.txt", 3600);

    // The status changes and Force stop comes before the client has read it again.
    writeText(work / "status.txt", "version=1\nid=10\nstate=running\nbeat=1\npid=4\n");
    require(!job.forceStop(error), "another job's status stops nothing: " + error);
    require(stranger.running(), "the process of the old reading is left running");
    writeText(work / "status.txt", statusText(9, 1));
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.id == 9 && s.interrupted; }, 25),
            "the first job is hung again");
    writeText(work / "status.txt", statusText(9, 2));
    require(!job.forceStop(error) && error.find("still reporting") != std::string::npos,
            "a beat that moved since the reading stops nothing: " + error);
    require(stranger.running(), "nothing was ended once the beat moved");
    UnlockFileEx(lock, 0, 1, 0, &overlapped);
    CloseHandle(lock);
}
#endif

#if defined(__linux__)
// A process of this test that only waits, started with the script and the id given. It is this test's own child:
// the destructor ends and reaps it, and it dies with the test if the test is killed.
class LinuxStranger {
public:
    LinuxStranger(const LiveCase &live, const std::string &script, uint64_t id) {
        std::vector<std::string> args = {g_fakeGenerator.string(), script, "--dados", live.data.string(), "--saida",
                                         (live.root / "outro").string(), "--id", std::to_string(id)};
        std::vector<char *> argv;
        for (std::string &arg : args)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        const pid_t parent = getpid();
        child_ = fork();
        require(child_ >= 0, "the test can start a process");
        if (child_ == 0) {
            // Only system calls until exec: the test process has other threads.
            prctl(PR_SET_PDEATHSIG, static_cast<unsigned long>(SIGKILL));
            if (getppid() == parent)
                execv(argv[0], argv.data());
            _exit(127);
        }
        pid_ = child_;
    }
    ~LinuxStranger() {
        if (child_ > 0) { // not yet reaped, so the pid is still this child's
            kill(child_, SIGKILL);
            while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
    }
    LinuxStranger(const LinuxStranger &) = delete;
    LinuxStranger &operator=(const LinuxStranger &) = delete;

    pid_t pid() const { return pid_; }
    // True once it has ended, waiting up to ms. It is reaped here.
    bool endsWithin(int ms) {
        for (int waited = 0; child_ > 0; waited += 10) {
            const pid_t done = waitpid(child_, nullptr, WNOHANG);
            if (done == child_ || (done < 0 && errno != EINTR)) {
                child_ = -1;
                break;
            }
            if (waited >= ms)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return true;
    }

private:
    pid_t child_ = -1;
    pid_t pid_ = -1;
};

// True once nothing holds the file's lock, waiting up to the seconds given.
bool lockFreedWithin(const std::filesystem::path &file, int seconds) {
    LockFile probe(file);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (!probe.lock()) {
        if (std::chrono::steady_clock::now() >= until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

// A process that runs the job's script under another id is left running. The same kind of process with the job's
// id is ended, so the id alone made the difference.
void liveForceStopRefusesOtherId() {
    LiveCase live("parar-outro-id", "mute\n");
    const std::filesystem::path work = live.work();
    std::filesystem::create_directories(work);
    LockFile lock(work / "trava.lock");
    require(lock.lock(), "the test holds the lock, as a generator would");
    hdart::HdArtJob job(live.settings);
    const std::string script = job.tools().script;
    LinuxStranger other(live, script, 8);
    LinuxStranger same(live, script, 9);
    const auto statusText = [](pid_t pid) {
        return "version=1\nid=9\nstate=running\nbeat=1\npid=" + std::to_string(pid) + "\n";
    };
    writeText(work / "status.txt", statusText(other.pid()));
    job.watchPackage(hdart::pathToUtf8(live.package));
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && s.alive; }, 25),
            "a stalled status with the lock held is hung");
    require(!other.endsWithin(0) && !same.endsWithin(0), "both processes wait");

    std::string error;
    require(!job.forceStop(error) && error.find("is not the generator's python") != std::string::npos,
            "the script under another id is left running: " + error);
    require(!other.endsWithin(300), "nothing was ended");

    // Same job and beat, so it is still stalled; only the process named changes.
    writeText(work / "status.txt", statusText(same.pid()));
    std::this_thread::sleep_for(std::chrono::milliseconds(2000)); // the client reads the status once a second
    require(job.forceStop(error), "the script under the job's id is ended: " + error);
    require(same.endsWithin(3000), "the confirmed process has ended");
    require(!other.endsWithin(0), "the other id's process still waits");
    lock.unlock();
}
#endif

// A client that only watches ends a hung generator it did not start.
void liveForceStopByWatcher() {
    LiveCase live("parar-observador", "hang child units=2\n");
    hdart::HdArtJob owner(live.settings);
    std::string error;
    require(startCase(owner, live, error), "a job starts: " + error);
    hdart::HdArtJob watcher(live.settings);
    watcher.watchPackage(hdart::pathToUtf8(live.package));
    const auto hung = [](const hdart::Snapshot &s) { return s.interrupted && s.alive; };
    require(waitUntil(watcher, hung, 40), "the watcher sees the generator hung");
#if defined(__linux__)
    // The stand-in's child holds filho.lock while it lives.
    const std::filesystem::path childLock = live.data / "filho.lock";
    require(!LockFile(childLock).lock(), "the generator's child runs");
#endif
    require(watcher.forceStop(error), "the watcher's Force stop ends it: " + error);
#if defined(__linux__)
    require(lockFreedWithin(childLock, 5), "Force stop ends the generator's child too");
#endif
    require(waitUntil(watcher, [](const hdart::Snapshot &s) { return s.interrupted && !s.alive; }, 15),
            "once ended it is gone");
}

// A generator of this client that hangs before its first status has no pid to give: its own handle ends it.
void liveForceStopMute() {
    LiveCase live("parar-mudo", "mute\n");
    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && s.alive; }, 25),
            "a generator that writes no status is hung");
    require(job.forceStop(error), "Force stop ends this client's silent generator: " + error);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.interrupted && !s.alive; }, 15),
            "once ended it is gone");
    require(job.snapshot().error.empty(), "a forced stop is not an error");
}

// A cancel asked of one job is not sent to the job that takes its place in the folder.
void liveCancelBoundToJob() {
    LiveCase live("cancelar-outro", "units=1\n");
    const std::filesystem::path work = live.work();
    std::filesystem::create_directories(work);
    LockFile lock(work / "trava.lock");
    require(lock.lock(), "the test holds the lock");
    writeText(work / "status.txt", "version=1\nid=9\nstate=running\nbeat=1\n");
    hdart::HdArtJob job(live.settings);
    job.watchPackage(hdart::pathToUtf8(live.package));
    require(job.cancel(), "cancel is asked of the first job");
    writeText(work / "status.txt", "version=1\nid=10\nstate=running\nbeat=1\n");
    require(waitUntil(job, [](const hdart::Snapshot &s) { return s.id == 10; }, 5), "the second job is shown");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    std::filesystem::remove(work / "cancelar");
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    require(!std::filesystem::exists(work / "cancelar"), "the old cancel is not sent again to the new job");
    lock.unlock();
}

#if defined(__linux__)
// True when path and target are the same file. Both are followed, so a /proc descriptor link names its file.
bool sameFile(const std::filesystem::path &path, const std::filesystem::path &target) {
    std::error_code ec;
    const bool same = std::filesystem::equivalent(path, target, ec);
    return !ec && same;
}

// The paths of the descriptors a process holds, as its /proc/<pid>/fd lists them.
std::vector<std::filesystem::path> openDescriptors(const std::filesystem::path &fds) {
    std::vector<std::filesystem::path> paths;
    std::error_code ec;
    std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator it(fds, ec); !ec && it != end; it.increment(ec))
        paths.push_back(it->path());
    return paths;
}

// A file this test opens without O_CLOEXEC is not handed to the generator. The launch sets close-on-exec on every
// descriptor above 2 before exec, so the generator's /proc/<pid>/fd has no link to the marker while it runs.
void liveMarkerNotInherited() {
    LiveCase live("marcador", "gate units=1\n");
    const std::filesystem::path marker = live.root / "marcador.txt";
    writeText(marker, "marcador");
    // Without O_CLOEXEC on purpose: a descriptor the launch did not close would reach the generator.
    const int fd = open(marker.c_str(), O_RDONLY);
    require(fd >= 0, "the test can open the marker");
    // Positive control: this process's own descriptor is seen as the marker, so the comparison below can match.
    require(sameFile("/proc/self/fd/" + std::to_string(fd), marker), "the test's own descriptor is the marker");

    hdart::HdArtJob job(live.settings);
    std::string error;
    require(startCase(job, live, error), "a job starts: " + error);
    // Running, not merely Starting: only then has the generator written the status.txt read below.
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Running); }, 10),
            "the generator is running");
    const hdart::Status status = hdart::parseStatus(readText(live.work() / "status.txt"));
    require(status.pid != 0 && status.pid != ownProcessId(), "the status names the generator's own process");

    const std::filesystem::path fds = "/proc/" + std::to_string(status.pid) + "/fd";
    bool logSeen = false;
    bool markerSeen = false;
    for (const std::filesystem::path &entry : openDescriptors(fds)) {
        logSeen = logSeen || sameFile(entry, live.work() / "gerador.log");
        markerSeen = markerSeen || sameFile(entry, marker);
    }
    // The generator's log is its standard output, so the listing is the generator's own.
    require(logSeen, "the generator's log is among its descriptors");
    require(!markerSeen, "no descriptor of the generator is the marker opened without O_CLOEXEC");

    close(fd);
    live.release(1);
    require(waitUntil(job, [](const hdart::Snapshot &s) { return isState(s, hdart::State::Done); }, 30),
            "the run reaches done");
}
#endif
#endif
} // namespace

int main(int argc, char **argv) try {
#if defined(_WIN32) || defined(__linux__)
    // The stand-in generator's path is the one argument the tests take.
    if (argc > 1)
        g_fakeGenerator = argv[1];
#else
    (void)argc;
    (void)argv;
#endif
    settingsRoundTrip();
    settingsDescription();
    smooth2dModes();
    anisotropicFilter();
    hdFontSetting();
    hdTexturesSetting();
    hideEdgeBorderSetting();
    debugSavestatesSetting();
    savestateChoice();
    buttonIcons();
    buttonIconChoice();
    controllerUse();
    malformedSettings();
    saveOverExisting();
    defaultBindingsRoundTrip();
    keyboardReachesEveryControl();
    displayFits();
    hdartStatusParse();
    hdartRecipe();
    hdartPackRefresh();
    hdartOffersUpdate();
    hdartHeartbeat();
    hdartLocate();
    hdartAccentedPaths();
    hdartCountPackImages();
    hdartCommand();
    hdartJobWithoutTools();
    hdartExecutableProblem();
#if defined(_WIN32) || defined(__linux__)
    if (g_fakeGenerator.empty())
        throw std::runtime_error("the HD art live tests need the path of hdart_fake_generator as argument 1");
    liveRunToDone();
    liveOutdatedPack();
    liveRelativePaths();
    liveSecondClientFollows();
    liveAttachKeepsStatus();
    liveRetryAfterCrash();
    liveCancel();
    liveCancelAtStart();
    liveExitCodes();
    liveHungThenGone();
    liveFailedStartKeepsItsError();
    liveCancelDiesWithTheJob();
    liveBrokenPythonRefused();
    liveForceStopHung();
    liveForceStopRefusesStranger();
    liveForceStopByWatcher();
    liveForceStopMute();
    liveCancelBoundToJob();
    liveBusyLogAttaches();
#endif
#if defined(_WIN32)
    liveForceStopRefusals();
#endif
#if defined(__linux__)
    liveForceStopRefusesOtherId();
    liveMarkerNotInherited();
#endif
    std::puts("PASS: menu settings file, bindings, navigation, picture fit and the HD art client");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
