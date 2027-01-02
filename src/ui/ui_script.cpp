// DQ8_UI_SCRIPT drives the menu as DQ8_PAD_SCRIPT drives the pad: a file or
// text of "<guest-frame> <command> [arguments]", '#' comments, ';' between
// entries. "<seconds>s" times an entry by the wall clock, which pauses do not
// stop. The commands are the names runStep() matches below.
#include "ui/ui_overlay.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace dq8::ui {
namespace {
std::string joined(const std::vector<std::string> &words) {
    std::string text;
    for (const auto &word : words)
        text += (text.empty() ? "" : " ") + word;
    return text;
}

template <typename T, size_t N>
bool pick(const std::string &name, const char *const (&names)[N], const T (&values)[N], T &out) {
    for (size_t index = 0; index < N; ++index)
        if (name == names[index]) {
            out = values[index];
            return true;
        }
    return false;
}

// A whole number the script gives, clamped to [low, high] as the settings file's numbers are.
// False when the text is not a number.
bool scriptNumber(const std::string &text, int low, int high, int &out) {
    char *end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (text.empty() || *end != '\0')
        return false;
    out = static_cast<int>(std::clamp(value, static_cast<long>(low), static_cast<long>(high)));
    return true;
}

// A page as a script names it: its menu name in lower case without spaces, so "HD art" is "hdart".
bool settingsPageNamed(const std::string &name, SettingsPage &page) {
    for (size_t index = 0; index < static_cast<size_t>(SettingsPage::Count); ++index) {
        std::string written;
        for (const char *letter = kSettingsPageNames[index]; *letter; ++letter)
            if (*letter != ' ')
                written += static_cast<char>(std::tolower(static_cast<unsigned char>(*letter)));
        if (name == written) {
            page = static_cast<SettingsPage>(index);
            return true;
        }
    }
    return false;
}
} // namespace

void Overlay::loadScript() {
    const char *value = std::getenv("DQ8_UI_SCRIPT");
    if (!value || !*value)
        return;
    std::string text = value;
    if (std::ifstream file(value); file) {
        std::ostringstream contents;
        contents << file.rdbuf();
        text = contents.str();
    }
    std::replace(text.begin(), text.end(), ';', '\n');
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        line = line.substr(0, line.find('#'));
        std::istringstream words(line);
        std::string when;
        ScriptStep step;
        if (!(words >> when >> step.command))
            continue;
        if (when.back() == 's')
            step.seconds = std::atof(when.c_str());
        else
            step.frame = std::strtoull(when.c_str(), nullptr, 10);
        for (std::string word; words >> word;)
            step.arguments.push_back(word);
        m_script.push_back(std::move(step));
    }
    m_scriptStart = now();
    std::fprintf(stderr, "[ui] DQ8_UI_SCRIPT: %zu steps\n", m_script.size());
}

void Overlay::runScript() {
    if (m_script.empty())
        return;
    const uint64_t frame = m_host.guestFrame ? m_host.guestFrame() : m_presents;
    const double seconds = now() - m_scriptStart;
    // In written order among those due, so a script reads top to bottom.
    for (ScriptStep &step : m_script) {
        if (step.done || (step.seconds >= 0.0 ? step.seconds > seconds : step.frame > frame))
            continue;
        step.done = true;
        runStep(step, frame);
    }
}

void Overlay::runStep(const ScriptStep &step, uint64_t frame) {
    const std::string &command = step.command;
    const std::string first = step.arguments.empty() ? std::string() : step.arguments.front();
    const bool on = first != "off";
    std::fprintf(stderr, "[ui] script frame %llu, %.1f s: %s %s\n", static_cast<unsigned long long>(frame),
                 now() - m_scriptStart, command.c_str(), joined(step.arguments).c_str());
    static constexpr const char *kAspects[] = {"auto", "4:3", "16:9", "native", "stretch"};
    static constexpr gfx::SdlGpuAspect kAspectValues[] = {gfx::SdlGpuAspect::Auto, gfx::SdlGpuAspect::Standard,
                                                          gfx::SdlGpuAspect::Wide, gfx::SdlGpuAspect::Native,
                                                          gfx::SdlGpuAspect::Stretch};
    static constexpr const char *kButtonIconNames[] = {"auto", "playstation", "xbox", "nintendo"};
    static constexpr ButtonIcons kButtonIconValues[] = {ButtonIcons::Auto, ButtonIcons::PlayStation,
                                                        ButtonIcons::Xbox, ButtonIcons::Nintendo};
    static constexpr const char *kFilters[] = {"sharp", "smooth", "nearest"};
    static constexpr gfx::SdlGpuFilter kFilterValues[] = {gfx::SdlGpuFilter::Sharp, gfx::SdlGpuFilter::Smooth,
                                                          gfx::SdlGpuFilter::Nearest};
    static constexpr const char *kAnisotropyNames[] = {"off", "2x", "4x", "8x", "16x"};
    static constexpr gfx::SdlGpuAnisotropy kAnisotropyValues[] = {
        gfx::SdlGpuAnisotropy::Off, gfx::SdlGpuAnisotropy::X2, gfx::SdlGpuAnisotropy::X4,
        gfx::SdlGpuAnisotropy::X8, gfx::SdlGpuAnisotropy::X16};
    static constexpr const char *kCrtNames[] = {"off", "scanlines", "mattias", "hyllian", "newpixie", "consumer"};
    static constexpr gfx::SdlGpuCrtFilter kCrtValues[] = {
        gfx::SdlGpuCrtFilter::Off, gfx::SdlGpuCrtFilter::Scanlines, gfx::SdlGpuCrtFilter::Mattias,
        gfx::SdlGpuCrtFilter::Hyllian, gfx::SdlGpuCrtFilter::NewPixie, gfx::SdlGpuCrtFilter::Consumer};
    SettingsPage page{};
    // Settings the script changes are saved as the menu's own changes are.
    static constexpr const char *kSaved[] = {"aspect", "filter", "anisotropic", "integer", "supersample", "edgeborder", "smooth2d", "hdfont", "hdtextures", "videoenhance", "videoquality", "hdmovies", "scale", "fps", "speed", "buttonicons", "crt", "crtscanlines", "crtbrightness", "crtcurvature", "crtlines", "crtanimation"};
    if (std::find(std::begin(kSaved), std::end(kSaved), command) != std::end(kSaved))
        markDirty();
    if (command == "menu") {
        setMenuOpen(on);
    } else if (command == "settings" && settingsPageNamed(first, page)) {
        openSettings(page);
    } else if (command == "bindings") {
        showBindings(first == "keyboard");
    } else if (command == "show") {
        showMenu(joined(step.arguments).c_str());
    } else if (command == "about") {
        openAbout();
    } else if (command == "shortcuts") {
        openShortcuts();
    } else if (command == "stats") {
        m_statsOpen = on;
    } else if (command == "capture") {
        for (size_t input = 0; input < gfx::kPadInputCount; ++input)
            if (first == gfx::padInputKey(static_cast<gfx::PadInput>(input)))
                beginBindingCapture(static_cast<gfx::PadInput>(input),
                                    step.arguments.size() > 1 && step.arguments[1] == "keyboard", 0);
    } else if (command == "aspect" && pick(first, kAspects, kAspectValues, m_settings.display.aspect)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "filter" && pick(first, kFilters, kFilterValues, m_settings.display.filter)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "anisotropic" &&
               pick(first, kAnisotropyNames, kAnisotropyValues, m_settings.display.anisotropy)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "buttonicons" &&
               pick(first, kButtonIconNames, kButtonIconValues, m_settings.buttonIcons)) {
        // resolvedButtonIcons() applies the choice on the next frame.
    } else if (command == "integer") {
        m_settings.display.integerScale = on;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "supersample") {
        m_settings.display.areaDownscale = on;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "edgeborder") {
        m_settings.display.hideEdgeBorder = on;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "smooth2d") {
        static constexpr const char *kSmooth2dModes[] = {"off", "bicubic", "sharp", "mmpx", "scalefx"};
        static constexpr gfx::SdlGpuSmooth2d kSmooth2dValues[] = {
            gfx::SdlGpuSmooth2d::Off, gfx::SdlGpuSmooth2d::Bicubic, gfx::SdlGpuSmooth2d::BicubicSharp,
            gfx::SdlGpuSmooth2d::Mmpx, gfx::SdlGpuSmooth2d::ScaleFx};
        // "on" and any other word mean sharp, as the old on/off switch did.
        if (!pick(first, kSmooth2dModes, kSmooth2dValues, m_settings.display.smooth2d))
            m_settings.display.smooth2d = gfx::SdlGpuSmooth2d::BicubicSharp;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "hdfont") {
        m_settings.display.hdFont = on;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "hdtextures") {
        m_settings.display.hdTextures = on;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "videoenhance" || command == "videoquality") {
        static constexpr const char *kQualNames[] = {"off", "low", "medium", "high", "ultra"};
        static constexpr gfx::SdlGpuVideoQuality kQualVals[] = {
            gfx::SdlGpuVideoQuality::Off, gfx::SdlGpuVideoQuality::Low,
            gfx::SdlGpuVideoQuality::Medium, gfx::SdlGpuVideoQuality::High,
            gfx::SdlGpuVideoQuality::Ultra};
        if (first == "0") m_settings.display.videoQuality = gfx::SdlGpuVideoQuality::Off;
        else if (first == "1") m_settings.display.videoQuality = gfx::SdlGpuVideoQuality::Low;
        else if (first == "2") m_settings.display.videoQuality = gfx::SdlGpuVideoQuality::Medium;
        else if (first == "3") m_settings.display.videoQuality = gfx::SdlGpuVideoQuality::High;
        else if (first == "4") m_settings.display.videoQuality = gfx::SdlGpuVideoQuality::Ultra;
        else if (!pick(first, kQualNames, kQualVals, m_settings.display.videoQuality))
            m_settings.display.videoQuality = on ? gfx::SdlGpuVideoQuality::High : gfx::SdlGpuVideoQuality::Off;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "hdmovies") {
        m_settings.display.hdMovies = on;
        m_backend.setDisplayOptions(m_settings.display);
        if (m_host.setHdMoviesEnabled)
            m_host.setHdMoviesEnabled(on);
    } else if (command == "crt" && pick(first, kCrtNames, kCrtValues, m_settings.display.crt.filter)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "crtscanlines" && scriptNumber(first, 0, 200, m_settings.display.crt.scanlines)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "crtbrightness" && scriptNumber(first, 50, 150, m_settings.display.crt.brightness)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "crtcurvature" && scriptNumber(first, 0, 100, m_settings.display.crt.curvature)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "crtlines" && scriptNumber(first, 144, 480, m_settings.display.crt.lines)) {
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "crtanimation") {
        m_settings.display.crt.animation = on;
        m_backend.setDisplayOptions(m_settings.display);
    } else if (command == "scale") {
        requestScale(static_cast<uint32_t>(std::clamp(std::atoi(first.c_str()), 1, 8)));
    } else if (command == "fps") {
        m_settings.showFps = on;
    } else if (command == "pause") {
        setUserPaused(on);
    } else if (command == "fastforward") {
        setFastForward(on);
    } else if (command == "speed") {
        m_settings.fastForwardSpeed = static_cast<float>(std::atof(first.c_str()));
        if (m_fastForward && m_host.setSpeed)
            m_host.setSpeed(m_settings.fastForwardSpeed);
    } else if (command == "fullscreen") {
        setFullscreen(on);
    } else if (command == "key") {
        const SDL_Scancode scancode = SDL_GetScancodeFromName(joined(step.arguments).c_str());
        for (const bool down : {true, false}) {
            SDL_Event event{};
            event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            event.key.windowID = m_window ? SDL_GetWindowID(m_window) : 0;
            event.key.scancode = scancode;
            event.key.key = SDL_GetKeyFromScancode(scancode, SDL_KMOD_NONE, false);
            event.key.down = down;
            SDL_PushEvent(&event);
        }
    } else if (command == "screenshot") {
        takeScreenshot(first == "menu");
    } else if (command == "notify") {
        notify(joined(step.arguments));
    } else if (command == "hdart") {
        // The HD art section: show it, open its confirmation (the Generate button), then start or cancel.
        if (first == "show")
            showHdArt();
        else if (first == "confirm")
            showHdArtConfirm();
        else if (first == "start")
            startHdArt();
        else if (first == "cancel")
            cancelHdArt();
        else
            std::fprintf(stderr, "[ui] DQ8_UI_SCRIPT: cannot do 'hdart %s'\n", first.c_str());
    } else if (command == "movies") {
        // The HD movies section: show it, start the run of the selection its page has, or stop the run.
        if (first == "show")
            showHdMovies();
        else if (first == "start")
            startHdMovies(chosenMovies());
        else if (first == "stop")
            cancelHdMovies();
        else
            std::fprintf(stderr, "[ui] DQ8_UI_SCRIPT: cannot do 'movies %s'\n", first.c_str());
    } else if (command == "quit") {
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&quit);
    } else {
        std::fprintf(stderr, "[ui] DQ8_UI_SCRIPT: cannot do '%s %s'\n", command.c_str(), joined(step.arguments).c_str());
    }
}

} // namespace dq8::ui
