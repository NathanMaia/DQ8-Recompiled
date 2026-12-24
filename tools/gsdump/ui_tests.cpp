// The in-game menu's pure parts: the settings file, navigation and the
// picture's fit.
#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"
#include "ui/ui_glyphs.h"
#include "ui/ui_settings.h"
#include "ui/ui_widgets.h"

#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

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
    settings.hdMoviesDir = "C:/custom/movies";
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
} // namespace

int main() try {
    settingsRoundTrip();
    smooth2dModes();
    buttonIcons();
    buttonIconChoice();
    controllerUse();
    malformedSettings();
    saveOverExisting();
    defaultBindingsRoundTrip();
    keyboardReachesEveryControl();
    displayFits();
    std::puts("PASS: menu settings file, bindings, navigation and picture fit");
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
