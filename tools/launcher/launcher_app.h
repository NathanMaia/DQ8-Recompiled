// The launcher's window: from the player's disc image to a playable game in
// seven pages, drawn in the in-game menu's style.
#pragma once

#include "launcher_pack.h"
#include "launcher_pipeline.h"
#include "launcher_tools.h"
#include "ui/hd_movies.h"
#include "ui/hdart_job.h"
#include "ui/ui_movies.h"
#include "ui/ui_settings.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace dq8::launcher {

enum class Page : uint8_t { Disc, Tools, Setup, Build, Picture, HdArt, HdMovies, Play, Count };

// What the launcher remembers between runs, beside the game's settings.ini.
struct LauncherConfig {
    std::string disc;
    std::string workspace;
    int jobs = 0; // 0 picks from the machine
};
std::filesystem::path configPath();
LauncherConfig loadConfig();
void saveConfig(const LauncherConfig &config);

// Compile jobs the machine can take: one a core, within memory.
int defaultJobs();

// Where a release keeps the game files by default: DQ8Recomp in the home folder.
std::string defaultGamesFolder();

// What the system's file pickers answered. They can answer on their own
// thread, even after the window has closed, so each holds a share of this
// rather than a pointer to the app.
struct DialogPicks {
    std::mutex mutex;
    std::optional<std::string> disc, workspace, pack, packSave;
};

// Fixed states for the screenshots, drawn with no live work behind them.
enum class Preview : uint8_t {
    DiscEmpty, DiscReady, ToolsReady, ToolsMissing, Setup, Picture, Building, BuildFailed, HdArtIdle, HdArtBuilding,
    HdArtInterrupted, HdArtNotResponding, HdArtFailed, HdArtReady, HdArtIncomplete, HdArtOutdated, HdArtImport,
    HdArtImportReplace, HdArtExport, HdArtPublishing, HdArtNoUpscaler, HdMoviesChoose, HdMoviesUnavailable,
    HdMoviesRunning, HdMoviesHung, HdMoviesStopped, HdMoviesStoppedDisk, HdMoviesFailed, HdMoviesReady, Play, Count
};
const char *previewName(Preview preview);

// Why an HD job cannot start while the other one is made, in the words the page shows; empty when it may start.
// otherWorking: the other job's own reading says it works. The caller checks the folder's lock on disk itself.
std::string hdJobClash(hdart::JobKind starting, bool otherWorking);

// Where the HD art page's pack import or export stands. Examining reads the pack; Confirming waits for the
// player to choose how an import treats the images already there.
enum class PackPhase : uint8_t { Idle, ConfirmingExport, Examining, Confirming, Importing, Exporting };

// What the HD art page's Status line says about the pack folder: the images it holds and the job that made
// them. A folder copied by hand has images and no job, so it counts as installed, its version unknown.
enum class PackStatus : uint8_t {
    NotInstalled, Making, InstalledCurrent, InstalledUnknown, Outdated, Missing, Unfinished
};
inline PackStatus packStatus(uint64_t images, const hdart::Snapshot &job) {
    if (images == 0)
        return PackStatus::NotInstalled;
    if (hdart::jobWorking(job))
        return PackStatus::Making;
    if (job.state == hdart::State::Done) {
        if (job.failed > 0)
            return PackStatus::Missing;
        return job.outdated ? PackStatus::Outdated : PackStatus::InstalledCurrent;
    }
    // No status at all: the folder was filled by hand. A run that stopped or failed left its own status.
    return job.state == hdart::State::None ? PackStatus::InstalledUnknown : PackStatus::Unfinished;
}

class LauncherApp {
public:
    // From a checkout, `repo` is it; from a release, `payload` carries the
    // source and tools, and the build runs in the game files' folder.
    // `overrides` replaces the remembered disc, folder and jobs where set;
    // without `persist`, nothing is written (screenshots of the live app).
    LauncherApp(std::filesystem::path repo, std::optional<Payload> payload, SDL_Window *window,
                const LauncherConfig &overrides = {}, bool persist = true);
    ~LauncherApp();

    void handleEvent(const SDL_Event &event);
    // Inside an ImGui frame. Calls update() first.
    void draw();
    // What a frame does besides drawing: the pickers' and the installer's answers, the pack run, the build's end, and
    // the HD art folder's count. `time` is the frame's time (draw() passes ImGui's); the tests pass their own, so
    // the count's two-second interval can pass without a frame.
    void update(double time);
    void showPreview(Preview preview);
    void setPage(Page page) { m_page = page; }
    bool checkingTools() const { return m_checkingTools.load(); }
    void setWorkspace(const std::string &folder);
    bool pageDone(Page page) const;
    // Whether the page can be opened now: the pages after the build wait for it.
    bool pageReachable(Page page) const;
    // launcherBuilt: the HD art tools are optional.
    bool buildFinished() const;
    // How far the last pack panel drawn was from the page's end.
    float packScrollLeft() const { return m_packScrollLeft; }
    // Why HD art, HD movies or the build cannot start now, because of another job; empty when nothing is in the way.
    std::string hdArtClash() const;
    std::string hdMoviesClash() const;
    std::string buildClash() const;

private:
    void drawBackground();
    void drawSidebar(float width);
    void drawDiscPage();
    void drawToolsPage();
    void drawSetupPage();
    void drawBuildPage();
    void drawPicturePage();
    void drawLogTools();
    // The HD art page: four sections, each drawn in every state.
    void drawHdArtPage();
    void drawHdArtStatus();
    void drawHdArtInGame();
    void drawHdArtMake();
    void drawHdArtPack(bool openFolderButton = false);
    // The HD movies page: its body, and the actions the body asks for.
    void drawHdMoviesPage();
    void startHdMovies(const ui::MoviesActions &actions);
    // Ends the movies generator of a job that has stopped reporting; the movies already made are kept.
    void forceStopHdMovies();
    void drawPlayPage();
    void drawFooter();
    // What a bug report needs: the launcher, the machine, the steps and the
    // log's end, ready to paste into an issue.
    std::string bugReport() const;

    // Where the build runs and the game is started from.
    std::filesystem::path buildRepo() const;
    // Where the source is read before anything is built (hashes, the tree's parts).
    std::filesystem::path sourceRoot() const;
    // What a build must have been made from for Play to start it.
    BuiltFrom builtFrom() const;
    ChildEnvironment childEnvironment() const;

    void setDisc(const std::string &path);
    void checkToolsAsync();
    void runInstall(const InstallAction &action);
    void startBuild();
    void launchGame();
    // Reads the game's settings file into the page; writes the launcher's own
    // choices over the file as it is now, so a change made in the game's menu survives.
    void readGameSettings();
    void writeGameSettings();
    // The HD art generator: start (or resume) a job.
    void startHdArt();
    // Ends the generator of a job that has stopped reporting; the images already made are kept.
    void forceStopHdArt();
    // The state the HD art page shows: the job the client watches (draw() keeps it on the texture
    // folder's job), or the fixed state of a preview.
    hdart::Snapshot hdArtShown() const;
    // The game's data folder and the HD texture pack folder, worked out as the game does.
    std::filesystem::path hdArtData() const;
    std::filesystem::path hdArtPackage() const;
    // Whether the generator can run here: in a preview, unless the preview says it cannot.
    bool generatorAvailable() const;
    // A pack run is going, or the generator is making art: each one waits for the other.
    bool packBusy() const;
    bool hdArtBusy() const;
    // The movies job: what its page shows, where its movies are, whether it works, and the problem that stops it.
    hdart::Snapshot hdMoviesShown() const;
    std::filesystem::path hdMoviesFolder() const;
    bool hdMoviesBusy() const;
    const std::string &hdMoviesProblem() const;
    // The movies folder as the page reads it: the last reading, or the preview's fixed one.
    const hdmovies::Folder &movieFolderShown() const;
    // The Screen Size the page's shape follows, from the game's Aspect ratio setting; and the shape it makes by default.
    hdmovies::ShapeSetting movieShapeSetting() const;
    hdmovies::Shape moviesMainShape() const;
    hdmovies::View moviesView() const;
    // Reads the movies folder when the page opens, or when the movies job's folder, id, state or done count changes.
    void refreshHdMovies(bool pageOpened);
    // Writes the HD art locator for the folder in use and makes the job again, which reads it only then.
    void refreshHdArtTools();
    // Counts the HD art folder's images when due, whatever page is open: the sidebar's check mark needs them.
    void refreshHdArtCount();
    void startToolsCopy();
    // Clears a finished build's intermediate files on a thread of its own. Asked when the window checks the build.
    void startBuildClear();
    // Ends that clearing at its next deletion and waits for it, before a build starts and when the window closes.
    void stopBuildClear();
    // Starts a pack run. False, with the reason in m_packNote, when it cannot start.
    bool startPack(PackAction action, const std::filesystem::path &zip, PackImportMode mode, PackPhase phase);
    // The pack run the page shows: the job's, or the preview's fixed one.
    PackJob::Snapshot packRun() const;
    // Takes the end of a pack run, once a frame.
    void pollPack();
    void goTo(Page page);

    std::filesystem::path m_repo;
    std::optional<Payload> m_payload;
    SDL_Window *m_window = nullptr;
    LauncherConfig m_config;
    // RecompLauncher's data folder is set: the folder is its to choose, so the
    // Game folder page does not change it.
    bool m_dataManaged = false;
    // Started by RecompLauncher (RECOMPLAUNCHER=1), which installs the tools
    // itself: the install buttons stay hidden.
    bool m_recompLauncher = false;
    Page m_page = Page::Disc;
    Page m_lastPage = Page::Disc; // the page last drawn, to act once when one opens
    bool m_live = true;
    bool m_persist = true;
    double m_time = 0.0;

    // Disc page.
    std::optional<DiscInfo> m_disc;
    bool m_dragging = false;

    // Tools page, filled by a worker.
    mutable std::mutex m_toolsMutex;
    std::optional<ToolReport> m_tools;
    std::atomic<bool> m_checkingTools{false};
    std::thread m_toolsThread;
    double m_copiedAt = -10.0;
    // "Install for me": the system's installer runs on a thread that can
    // outlive the window, so it shares this rather than the app. `stop` ends
    // the thread's watching before main quits SDL; the installer carries on.
    struct InstallState {
        std::mutex mutex;
        std::string line, error;
        std::atomic<bool> running{false}, finished{false}, openedInstaller{false}, stop{false};
    };
    std::shared_ptr<InstallState> m_install = std::make_shared<InstallState>();
    // Apple's installer works on its own once opened: the page checks again
    // every few seconds until the compiler appears.
    bool m_waitingForInstaller = false;
    double m_lastInstallCheck = 0.0;

    // Picture and HD art pages: the game's own settings, written before it starts.
    ui::Settings m_gameSettings;
    // The file's settings as the launcher last read or wrote them. A field of
    // m_gameSettings that differs from these is the launcher's own choice.
    ui::Settings m_gameSettingsSynced;
    std::string m_gameSettingsPath;

    // Build page.
    Pipeline m_pipeline;
    bool m_showLog = false;
    // The page scrolls down to the log once it opens, as the steps fill it.
    bool m_revealLog = false;
    bool m_buildWasRunning = false;
    // The stopped build's log as one selectable text, rebuilt when the log
    // changes and not while the player is selecting in it.
    std::string m_logText;
    uint64_t m_logTextVersion = UINT64_MAX;
    bool m_logActive = false;
    double m_logCopiedAt = -10.0;
    std::array<StageState, kStageCount> m_previewStages{};
    std::string m_previewError;
    std::vector<std::string> m_previewLog;

    // Play page.
    std::string m_launchError;

    // HD art page. The generator's client lives as long as the window; closing
    // the window leaves a started generator running. A job another launcher or
    // the game's menu started is watched too, from the texture folder's status.
    std::unique_ptr<hdart::HdArtJob> m_hdArt;
    std::string m_hdArtSetupError; // the generator's locator could not be written
    std::string m_hdArtError;      // a start that failed, shown with Try again
    uint64_t m_hdArtErrorJob = 0;  // the job shown when that start failed; another job's id drops the error
    bool m_hdArtCancelSent = false; // Cancel was asked of a hung job; shown while the job stays hung
    std::string m_hdArtStopError;   // a Force stop that was refused, shown while the job stays hung
    uint64_t m_hdArtFeedbackJob = 0; // the job Cancel or Force stop was asked of; another job drops that feedback
    hdart::Snapshot m_previewHdArt;
    // HD movies page. Its generator's client is a second job, of JobKind::Movies, that watches mods/movies.
    std::unique_ptr<hdart::HdArtJob> m_hdMovies;
    std::string m_hdMoviesError;        // a start that failed, shown with Try again
    uint64_t m_hdMoviesErrorJob = 0;    // the job shown when that start failed; another job's id drops the error
    bool m_hdMoviesCancelSent = false;  // Stop was asked of a hung job; shown while the job stays hung
    std::string m_hdMoviesStopError;    // a Force stop that was refused, shown while the job stays hung
    uint64_t m_hdMoviesFeedbackJob = 0; // the job Stop or Force stop was asked of; another job drops that feedback
    // The movies folder as last read, and what the read was for: the page opening, or the job's id, state or done count.
    hdmovies::Folder m_movieFolder;
    std::string m_movieFolderFor;
    uint64_t m_movieCountedId = 0;
    hdart::State m_movieCountedState = hdart::State::None;
    std::string m_movieCountedDetail;
    ui::MoviesState m_moviesState;      // the page's own choices, kept between frames
    hdart::Snapshot m_previewHdMovies;  // the preview's fixed job
    hdmovies::Folder m_previewMovieFolder;
    std::string m_previewMoviesProblem; // the preview's reason the movies cannot be made; empty when they can
    std::string m_previewMoviesDir;     // the preview's movies folder, named as the page names it
    // The folder's images, counted while the page is open (refreshHdArtCount).
    uint64_t m_hdArtImages = 0;
    bool m_hdArtFolderExists = false;
    std::string m_hdArtCountedFor;
    double m_hdArtCountedAt = -1.0e9;
    hdart::State m_hdArtCountedState = hdart::State::None;
    uint64_t m_hdArtCountedId = 0;
    int m_packScrollFrames = 0;
    float m_packScrollLeft = 0.0f;
    bool m_hdArtCopiesMissing = false;
    // An AppImage's HD art tools copied on their own, without the build.
    struct ToolsCopy {
        std::thread thread;
        std::atomic<bool> running{false}, finished{false}, cancel{false};
        std::atomic<double> fraction{0.0};
        std::mutex mutex;
        std::string error;
    };
    ToolsCopy m_toolsCopy;
    // A finished build's intermediate files, cleared on a thread of their own. The window asks once when it opens and
    // when its workspace changes; a build clears its own files when it ends.
    struct BuildClear {
        std::thread thread;
        std::atomic<bool> running{false}, cancel{false};
    };
    BuildClear m_buildClear;
    bool m_buildClearDue = true;
    // Import and export of an HD art pack, through the script's client (launcher_pack.h). One run at a time.
    PackJob m_pack;
    PackPhase m_packPhase = PackPhase::Idle;
    PackReport m_packExamined;        // what the examine found, while the import waits for the player
    PackImportMode m_packMode = PackImportMode::AddMissing;
    std::filesystem::path m_packZip;  // the pack file of the examine, the import or the export
    bool m_packCancelAsked = false;   // Cancel was pressed on the run; shown until the run ends
    std::string m_packNote;           // what the last run said, shown while the page is idle
    bool m_packNoteWarn = false;
    PackJob::Snapshot m_previewPack;  // the preview's fixed run
    bool m_previewNoGenerator = false; // the preview's generator is not available
    // The page body goes to the top once when a page opens.
    bool m_scrollPageTop = false;
    // The pack panel and message last drawn: when either changes, the page scrolls to them once.
    PackPhase m_packPhaseShown = PackPhase::Idle;
    std::string m_packNoteShown;

    std::shared_ptr<DialogPicks> m_picks = std::make_shared<DialogPicks>();
    mutable bool m_built = false;
    mutable double m_builtCheckedAt = -1.0;
};

} // namespace dq8::launcher
