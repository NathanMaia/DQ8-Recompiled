// Everything the in-game menu lets the player change, and its settings file.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"

#include <cstdint>
#include <optional>
#include <string>

namespace dq8::ui {

enum class Corner : uint8_t { TopLeft, TopRight, BottomLeft, BottomRight };
// The art of the game's button prompts. Auto follows the controller in use.
enum class ButtonIcons : uint8_t { Auto, PlayStation, Xbox, Nintendo };

struct Settings {
    // Window
    bool fullscreen = false;
    int windowWidth = 0; // points; 0 picks a size from the display
    int windowHeight = 0;

    // Picture
    // The game drops the line blend and turns supersampling on; the renderer's default
    // keeps the blend and leaves supersampling off for the tools.
    gfx::SdlGpuDisplayOptions display{.removeLineBlend = true, .areaDownscale = true,
                                      .smooth2d = gfx::SdlGpuSmooth2d::BicubicSharp,
                                      .videoQuality = gfx::SdlGpuVideoQuality::High,
                                      .hdMovies = true};
    std::string hdMoviesDir; // optional override for mods/movies/
    // HD interface art (display.hdTextures): the texture pack folder, empty for mods/textures
    // beside the game data, and whether the regions drawn are captured to <folder>/_captura.
    std::string hdTexturesDir;
    bool hdTexturesCapture = false;
    uint32_t resolutionScale = 1u;

    // Sound
    int volume = 100; // percent
    bool muted = false;
    bool muteInBackground = false;

    // Controls
    gfx::PadConfig pad = gfx::PadConfig::defaults();
    bool backStartOpensMenu = true;

    // Interface
    int uiScale = 100; // percent, on top of the display's own scale
    bool showFps = false;
    Corner fpsCorner = Corner::TopRight;
    bool notifications = true;
    bool pauseInMenu = true;
    bool pauseInBackground = false;
    bool hideIdleCursor = true;
    bool debugHotkeys = false;
    bool debugSavestates = false; // offered with debugHotkeys: see wantsSavestates
    ButtonIcons buttonIcons = ButtonIcons::Auto;

    // Game
    float fastForwardSpeed = 2.0f; // 0 runs unpaced
    // The game's Screen Size as the overlay last saw it: -1 not seen yet, 0 normal (4:3), 1 wide (16:9).
    // The HD movies page reads it to choose the shape of the movies it makes.
    int gameScreenSize = -1;
};

std::string serializeSettings(const Settings &settings);
// Unknown or malformed entries keep their current value in `settings`.
void parseSettings(const std::string &text, Settings &settings);

// The file named by the environment: `settingsFile` when it is not empty, else
// `recompData` + "/settings.ini" (no second separator after / or \), else "".
// Null and empty both mean unset.
std::string settingsPathFromEnvironment(const char *settingsFile, const char *recompData);
// DQ8_SETTINGS_FILE, else settings.ini in RECOMPLAUNCHER_DATA, else settings.ini in
// SDL's per-user preferences folder.
std::string defaultSettingsPath();
// A missing file leaves the defaults; returns false only when it cannot be read.
bool loadSettings(const std::string &path, Settings &settings);
bool saveSettings(const std::string &path, const Settings &settings);
// One line for the session log: the settings that shape the picture and the window, and the HD
// art switches, as key=value pairs in a fixed order. Folders and controller identifiers are left out.
std::string describeSettings(const Settings &settings);
// The savestate option is offered only when the debug hotkeys and debug_savestates are both on.
bool wantsSavestates(const Settings &settings);
// Whether savestates run this session. A command-line choice (--enable/--disable-savestates, --load-state)
// decides when it was given; without one, wantsSavestates does.
bool resolveSavestates(std::optional<bool> commandLine, const Settings &settings);
// The restart warning: the savestates in effect differ from `startedWith`, the value the session started with.
// A command-line choice holds for the whole run, so changing the menu's option then asks for no restart.
bool savestatesRestartNeeded(std::optional<bool> commandLine, const Settings &settings, bool startedWith);

} // namespace dq8::ui
