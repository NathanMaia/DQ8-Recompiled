// The in-game menu, drawn with Dear ImGui over the SDL GPU backend's window:
// a menu bar (F1, or Guide / Back+Start on a controller), the settings window,
// notifications and the frame-rate counter.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "ui/hd_movies.h"
#include "ui/hdart_job.h"
#include "ui/ui_glyphs.h"
#include "ui/ui_movies.h"
#include "ui/ui_settings.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct ImGuiContext;

namespace dq8::ui {

// Screenshots are PNG. SDL_SavePNG arrived in SDL 3.4; with SDL 3.2 they are BMP.
#if SDL_VERSION_ATLEAST(3, 4, 0)
inline constexpr const char *kImageExtension = ".png";
inline bool saveImage(SDL_Surface *surface, const char *path) { return SDL_SavePNG(surface, path); }
#else
inline constexpr const char *kImageExtension = ".bmp";
inline bool saveImage(SDL_Surface *surface, const char *path) { return SDL_SaveBMP(surface, path); }
#endif

// The HD art section's reading of the generator: whether it can run, why it cannot, and its status.
struct HdArtReading {
    bool available = false;
    std::string problem; // empty when it can run
    hdart::Tools tools;
    hdart::Snapshot snapshot;
    uint64_t images = 0; // images in the pack folder that the game can read
};

// The HD movies section's reading of its generator, as HdArtReading is for the art: the job, the movies folder as
// readFolder gives it, and whether the movie tools can run here.
struct HdMoviesReading {
    bool available = false;
    std::string problem; // empty when it can run
    hdart::Snapshot snapshot;
    hdmovies::Folder folder;
};

// What the menu can ask of the game around it. A control whose function is
// empty is not shown.
struct HostServices {
    std::string version;
    std::function<void(float)> setVolume; // 0 to 1
    std::function<void(bool)> setPaused;
    // The game's speed against real time; 0 runs it as fast as it can go.
    std::function<void(double)> setSpeed;
    // Frames the game has finished drawing, for the counter; presents are
    // counted instead when it is empty.
    std::function<uint64_t()> completedRenders;
    // The guest's vsync clock, which DQ8_UI_SCRIPT is timed against, as
    // DQ8_PAD_SCRIPT is; presents are counted instead when it is empty.
    std::function<uint64_t()> guestFrame;
    std::function<void(bool)> setHdMoviesEnabled;
    // Called each time the settings are saved, with the values saved.
    std::function<void(const Settings &)> settingsChanged;
    // The game's data folder and the HD interface art's folder, which the HD art generator reads
    // and writes. Both are needed to generate.
    std::string hdArtDataDir;
    std::string hdArtPackageDir;
    // The generator's reading in place of the menu's own job. Only the previews set it, to show
    // states they make up; empty for the game.
    std::function<HdArtReading()> hdArtReading;
    // The movies generator's reading in place of the menu's own movies job, as hdArtReading is for the art. Only the
    // previews set it, to show states they make up; empty for the game.
    std::function<HdMoviesReading()> moviesReading;
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
    std::function<bool(std::string &)> saveState;
    std::function<bool(std::string &)> loadState;
    std::function<void()> captureTrace;
    std::function<void()> requestRestart;
    // The command line's savestate choice (--enable/--disable-savestates, --load-state), when it gave one:
    // the menu shows the option as set there, and a change of the option asks for no restart.
    std::optional<bool> savestatesCommandLine;
#endif
};

// The settings window's pages, in the order they are listed.
enum class SettingsPage : uint8_t { Display, Enhancements, HdArt, HdMovies, Sound, Controls, Interface, Count };
// Each page's name, in SettingsPage order: the Settings menu, the window's list and DQ8_UI_SCRIPT use it.
inline constexpr const char *kSettingsPageNames[] = {"Display", "Enhancements", "HD art", "HD movies",
                                                     "Sound",   "Controls",     "Interface"};
static_assert(std::size(kSettingsPageNames) == static_cast<size_t>(SettingsPage::Count));

class Overlay final : public gfx::SdlGpuOverlay {
public:
    Overlay(gfx::SdlGpuBackend &backend, Settings settings, std::string settingsPath, HostServices host);
    ~Overlay() override;
    Overlay(const Overlay &) = delete;
    Overlay &operator=(const Overlay &) = delete;

    // `format` is the texture format render() draws into.
    bool initialize(SDL_Window *window, SDL_GPUTextureFormat format, std::string &error);
    // Pushes every setting to the backend, the window and the host.
    void applySettings();

    bool handleEvent(const SDL_Event &event) override;
    void render(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *target, uint32_t width,
                uint32_t height) override;
    bool wantsFrames() override;
    bool capturesInput() const override;

    const Settings &settings() const { return m_settings; }
    void setMenuOpen(bool open);
    void openSettings(SettingsPage page);
    // Opens one of the menu bar's menus at the next frame, by its label.
    void showMenu(const char *label);
    void openAbout();
    void openShortcuts();
    // The HD art page. showHdArt opens it; the others do what its buttons do, and the script
    // commands and previews use them too.
    void showHdArt();
    void showHdArtConfirm();
    void startHdArt();
    void cancelHdArt();
    // Ends the generator of a job that has stopped reporting; the images already made are kept.
    void forceStopHdArt();
    // The HD movies page. showHdMovies opens it; its run is started, stopped and force stopped from the page's own
    // buttons, and from the script (ui_script.cpp) through the private methods below.
    void showHdMovies();
    // Picks the Controls page's controller or keyboard tab.
    void showBindings(bool keyboard);
    void notify(std::string text, Icon icon = Icon::Info, double seconds = 3.0);
    void setUserPaused(bool paused);
    void setFastForward(bool on);
    // Waits for the next key or controller input and binds it.
    void beginBindingCapture(gfx::PadInput input, bool keyboard, int slot);
    void takeScreenshot(bool withMenu);
    std::string screenshotFolder() const;

private:
    struct Toast {
        std::string text;
        Icon icon = Icon::Info;
        double startedAt = 0.0;
        double duration = 3.0;
    };
    struct Capture {
        bool active = false;
        gfx::PadInput input = gfx::PadInput::Count;
        bool keyboard = false;
        int slot = 0;
        double startedAt = 0.0;
    };
    struct ScriptStep {
        uint64_t frame = 0u;
        double seconds = -1.0; // wall time instead, for steps a pause would hold back
        std::string command;
        std::vector<std::string> arguments;
        bool done = false;
    };

    // DQ8_UI_SCRIPT (ui_script.cpp): menu actions on the guest frame clock,
    // for tests and screenshots of the menu over the running game.
    void loadScript();
    void runScript();
    void runStep(const ScriptStep &step, uint64_t frame);

    // Event side.
    bool hotkey(const SDL_KeyboardEvent &key);
    bool gamepadShortcut(const SDL_GamepadButtonEvent &button);
    bool captureEvent(const SDL_Event &event);
    bool backOut();
    void toggleMenu(bool fromController);

    // Frame side.
    void updateScale();
    void updateNavigation();
    void drawFrame();
    void drawMenuBar();
    void drawStatus();
    void drawSettingsWindow();
    void drawDisplayPage();
    void drawEnhancementsPage();
    void drawHdArtPage();
    void drawSoundPage();
    void drawControlsPage();
    void drawBindingTable(bool keyboard);
    void drawInterfacePage();
    void drawCapturePrompt();
    void drawAbout();
    void drawShortcuts();
    void drawStats();
    void pictureBounds(ImVec2 &min, ImVec2 &max) const;
    void drawFps();
    void drawSpeedBadge();
    void drawPauseBanner();
    void drawToasts();
    void updateCursor();
    void sampleFrameRate();
    void collectSavedScreenshots();
    // HD art (ui_pages.cpp): the page's four sections, the reading they draw, and the refresh of the
    // interface art while the generator makes images.
    HdArtReading readHdArt() const;
    void drawHdArtStatus(const hdart::Snapshot &job, uint64_t images);
    void drawHdArtInGame();
    void drawHdArtMake(const HdArtReading &reading);
    void drawHdArtFiles();
    void updateHdArt();
    // HD movies (ui_pages.cpp): the page, the reading it draws, and the run's start, stop and force stop. The folder
    // is read when the page opens or the job changes, never each frame.
    HdMoviesReading readHdMovies() const;
    void updateHdMovies();
    void drawHdMoviesPage();
    void startHdMovies(const std::vector<const hdmovies::Movie *> &movies);
    void cancelHdMovies();
    void forceStopHdMovies();
    std::vector<const hdmovies::Movie *> chosenMovies() const;
    std::string moviesDir() const;
    int gameWide() const;
    std::string workingText() const;

    // Settings side.
    void markDirty();
    void saveIfDirty(bool force);
    void drawRestartPrompt();
    void applyVolume();
    void applyPause();
    void setFullscreen(bool fullscreen);
    void setPadConfig(const gfx::PadConfig &config);
    // Asks for an internal resolution and saves it. Asking for the active one
    // replaces a request still queued, which cancels it.
    void requestScale(uint32_t scale);
    bool pausing() const;
    bool canPause() const { return static_cast<bool>(m_host.setPaused); }
    bool canChangeSpeed() const { return static_cast<bool>(m_host.setSpeed); }
    std::string speedLabel(float speed) const;
    SDL_GamepadType displayedControllerType() const;
    // The button art the setting asks for; Auto follows the controller in use.
    gfx::GsButtonIcons resolvedButtonIcons() const;
    double now() const;

    gfx::SdlGpuBackend &m_backend;
    Settings m_settings;
    std::string m_settingsPath;
    HostServices m_host;
    SDL_Window *m_window = nullptr;
    ImGuiContext *m_context = nullptr;
    bool m_platformReady = false;
    bool m_rendererReady = false;
    float m_appliedScale = 0.0f;

    bool m_menuOpen = false;
    bool m_settingsOpen = false;
    bool m_focusSettings = false;
    SettingsPage m_page = SettingsPage::Display;
    // The page the settings window drew last: a page drawn after another starts at its top.
    SettingsPage m_drawnPage = SettingsPage::Count;
    bool m_aboutOpen = false;
    bool m_shortcutsOpen = false;
    bool m_statsOpen = false;
    std::string m_showMenu;
    bool m_windowFocused = true;
    bool m_userPaused = false;
    bool m_hostPaused = false;
    bool m_fastForward = false;
    bool m_gamepadNavHeld = false;
    bool m_keyboardBindings = false;
    int m_selectBindings = -1;
    gfx::PadInput m_hoveredInput = gfx::PadInput::Count;
    Capture m_capture;
    uint32_t m_pendingScale = 0u;
    double m_pendingScaleSince = 0.0;
    // The art last asked of the backend, so the request is sent only on a change.
    gfx::GsButtonIcons m_requestedButtonIcons = gfx::GsButtonIcons::Original;
    // The controllers as this frame reads them: controllers() is called once a frame.
    std::vector<gfx::ControllerInfo> m_controllers;
    // The controller that last pressed or moved past its dead zone; Auto art follows it.
    SDL_JoystickID m_lastUsedController = 0;

    std::vector<Toast> m_toasts;
    std::vector<std::pair<SDL_JoystickID, std::string>> m_controllerNames;

    double m_rateStart = 0.0;
    uint64_t m_rateRenders = 0u;
    uint64_t m_presents = 0u;
    float m_fps = 0.0f;
    // Below the counter when they share a corner.
    float m_toastTop = 0.0f;
    float m_fpsLeftBottom = 0.0f;
    std::array<float, 64> m_fpsHistory{};
    size_t m_fpsHistoryNext = 0u;

    gfx::SdlGpuStats m_stats{};
    gfx::SdlGpuStats m_statsPrevious{};
    double m_statsAt = -1.0;
    double m_statsSpan = 0.0;
    double m_lastMouseMotion = 0.0;
    int m_uiScaleEdit = 0;

    bool m_dirty = false;
    double m_dirtyAt = 0.0;

    bool m_closePopups = false;
#if defined(DQ8_ENABLE_DEBUG_SAVESTATES)
    bool m_initialSavestates = false; // resolveSavestates when the menu was made: a change of it needs a restart
    bool m_restartPromptOpen = false;
#endif
    std::vector<ScriptStep> m_script;
    double m_scriptStart = 0.0;

    struct Saver {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex m_savedMutex;
    std::vector<std::pair<bool, std::string>> m_saved;
    std::vector<Saver> m_savers;

    // HD art. m_hdArt is the menu's own job, made only when HostServices gives no reading.
    std::unique_ptr<hdart::HdArtJob> m_hdArt;
    bool m_hdArtConfirming = false;
    std::string m_hdArtError;       // a start that failed, shown until the job it followed changes
    uint64_t m_hdArtJobId = 0;      // the job the reading last showed: a new one clears m_hdArtError
    hdart::PackRefresh m_hdArtRefresh; // when the pack is read again while a job works, and after it (updateHdArt)
    bool m_hdArtCancelSent = false; // Cancel was asked of a hung job; shown while the job stays hung
    std::string m_hdArtStopError;   // a Force stop that was refused, shown while the job stays hung
    uint64_t m_hdArtFeedbackJob = 0; // the job Cancel or Force stop was asked of; another job drops that feedback
    std::optional<uint64_t> m_hdArtImages; // the pack folder's image count; empty when it must be counted again
    bool m_hdArtPageShown = false;         // the HD art page was drawn in the last frame

    // HD movies. m_movies is the movies client, made only when HostServices gives no reading of the movies.
    std::unique_ptr<hdart::HdArtJob> m_movies;
    hdmovies::Folder m_moviesFolder;       // the movies folder as readFolder last gave it
    std::string m_moviesLog;               // the end of the generator's log, read with the folder
    MoviesState m_moviesState;             // the page's choices: the shape, the groups, and the selection being changed
    std::string m_moviesError;             // a start that failed, shown until the job it followed changes
    std::string m_moviesStopError;         // a Force stop that was refused, shown while the job stays hung
    bool m_moviesCancelSent = false;       // a stop was asked of a hung job and has not taken effect yet
    uint64_t m_moviesJobId = 0;            // the job the reading last showed: a new one clears m_moviesError
    uint64_t m_moviesFeedbackJob = 0;      // the job a stop or a force stop was asked of
    bool m_moviesWasWorking = false;       // the job was working last frame: "HD movies are ready" when it ends
    bool m_moviesPageShown = false;        // the HD movies page was drawn in the last frame
    // The job and the folder's reading of it: the folder is read again when any of these changes.
    uint64_t m_moviesReadId = 0;
    hdart::State m_moviesReadState = hdart::State::None;
    uint64_t m_moviesReadDone = 0;
};

} // namespace dq8::ui
