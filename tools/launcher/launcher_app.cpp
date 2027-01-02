#include "launcher_app.h"

#include "launcher_cli.h"
#include "launcher_iso.h"
#include "launcher_layout.h"
#include "launcher_process.h"
#include "ui/ui_glyphs.h"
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
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>
#include <utility>

namespace dq8::launcher {
using ui::em;
using ui::Icon;
namespace palette = ui::palette;

namespace {
constexpr const char *kPageNames[] = {"Your disc", "Tools",  "Game folder", "Build",   "Picture",
                                      "HD art",   "HD movies", "Play"};
constexpr Icon kPageIcons[] = {Icon::Disc, Icon::Wrench, Icon::Folder, Icon::Gear,   Icon::Display, Icon::Camera,
                               Icon::Film, Icon::Play};
// Each group's title sits above its first page in the sidebar.
struct SidebarGroup {
    Page first;
    const char *title;
};
constexpr SidebarGroup kSidebarGroups[] = {
    {Page::Disc, "GET READY"}, {Page::Picture, "MAKE IT YOURS (Optional)"}, {Page::Play, "PLAY"}};
constexpr const char *kVersion = "SLUS_212.07";

std::string humanSize(uint64_t bytes) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.2f GB", static_cast<double>(bytes) / 1e9);
    return text;
}

std::string duration(double seconds) {
    char text[48];
    if (seconds < 60.0)
        std::snprintf(text, sizeof(text), "%.0f s", seconds);
    else if (seconds < 3600.0)
        std::snprintf(text, sizeof(text), "%.0f min", std::ceil(seconds / 60.0));
    else
        std::snprintf(text, sizeof(text), "%d h %02d min", static_cast<int>(seconds / 3600.0),
                      static_cast<int>(std::fmod(seconds, 3600.0) / 60.0));
    return text;
}

// A clock reading for how long a job has run: m:ss, or h:mm:ss from an hour on.
std::string clockTime(double seconds) {
    const uint64_t total = static_cast<uint64_t>(std::max(0.0, seconds));
    const unsigned long long hours = total / 3600u, minutes = total % 3600u / 60u, secs = total % 60u;
    char text[32];
    if (hours > 0)
        std::snprintf(text, sizeof(text), "%llu:%02llu:%02llu", hours, minutes, secs);
    else
        std::snprintf(text, sizeof(text), "%llu:%02llu", minutes, secs);
    return text;
}

ImVec4 color(ImU32 packed) { return ImGui::ColorConvertU32ToFloat4(packed); }

// ui::iconButton's width, to line buttons up at the right.
float buttonWidth(const char *label) {
    return ImGui::GetStyle().FramePadding.x * 2.0f + em(0.95f) + em(0.45f) + ImGui::CalcTextSize(label).x;
}

void title(const char *text, const char *intro) {
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.55f);
    ImGui::TextUnformatted(text);
    ImGui::PopFont();
    if (intro) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kTextMuted));
        ImGui::TextUnformatted(intro);
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
    }
    ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
}

// A sidebar group's title: small and gold, like the section headings.
void groupTitle(const char *text) {
    ImGui::Dummy(ImVec2(0.0f, em(0.4f)));
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.82f);
    ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kGold));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, em(0.1f)));
}

void wrapped(ImU32 tint, const std::string &text) {
    ImGui::PushTextWrapPos(0.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, color(tint));
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
}

void spinner(ImDrawList *list, ImVec2 center, float radius, double time, ImU32 tint) {
    const float start = static_cast<float>(std::fmod(time * 5.0, 6.2831853));
    list->PathArcTo(center, radius, start, start + 4.2f, 24);
    list->PathStroke(tint, std::max(1.5f, radius * 0.28f));
}

// A rounded bar, gold as it fills; negative fractions sweep while unknown.
void progressBar(double fraction, float height, double time) {
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy(ImVec2(width, height));
    ImDrawList *list = ImGui::GetWindowDrawList();
    const ImVec2 max(min.x + width, min.y + height);
    const float r = height * 0.5f;
    list->AddRectFilled(min, max, palette::kFill, r);
    if (fraction < 0.0) {
        const float span = width * 0.28f;
        const float x = min.x + static_cast<float>(std::fmod(time * 0.45, 1.0)) * (width + span) - span;
        list->PushClipRect(min, max, true);
        list->AddRectFilled(ImVec2(x, min.y), ImVec2(x + span, max.y), ui::withAlpha(palette::kGold, 0.75f), r);
        list->PopClipRect();
        return;
    }
    const float fill = std::max(height, width * static_cast<float>(std::clamp(fraction, 0.0, 1.0)));
    list->AddRectFilled(min, ImVec2(min.x + fill, max.y), palette::kGold, r);
    // A highlight that runs along the filled part, so a slow step still moves.
    const float shine = static_cast<float>(std::fmod(time * 0.35, 1.0)) * fill;
    list->PushClipRect(min, ImVec2(min.x + fill, max.y), true);
    list->AddRectFilledMultiColor(ImVec2(min.x + shine - height * 3.0f, min.y), ImVec2(min.x + shine, max.y),
                                  IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 90),
                                  IM_COL32(255, 255, 255, 90), IM_COL32(255, 255, 255, 0));
    list->PopClipRect();
}

void stageIcon(ImDrawList *list, ImVec2 center, float size, StageState::Status status, double time) {
    switch (status) {
    case StageState::Status::Done:
        list->AddCircleFilled(center, size * 0.5f, ui::withAlpha(palette::kGood, 0.22f));
        ui::drawIcon(list, Icon::Check, center, size * 0.8f, palette::kGood);
        break;
    case StageState::Status::Skipped:
        list->AddCircleFilled(center, size * 0.5f, palette::kFill);
        ui::drawIcon(list, Icon::Check, center, size * 0.8f, palette::kTextMuted);
        break;
    case StageState::Status::Running:
        spinner(list, center, size * 0.42f, time, palette::kGold);
        break;
    case StageState::Status::Failed:
        list->AddCircleFilled(center, size * 0.5f, ui::withAlpha(palette::kBad, 0.22f));
        ui::drawIcon(list, Icon::Close, center, size * 0.7f, palette::kBad);
        break;
    case StageState::Status::Waiting:
        list->AddCircle(center, size * 0.36f, ui::withAlpha(palette::kTextMuted, 0.6f), 24, 1.5f);
        break;
    }
}

// A read-only line of text in a dark well, with a button that copies it.
void commandWell(const std::string &command, double &copiedAt, double now) {
    const float pad = em(0.6f);
    const float buttonWidth = em(5.5f);
    const float width = ImGui::GetContentRegionAvail().x - buttonWidth - em(0.6f);
    const ImVec2 textSize = ImGui::CalcTextSize(command.c_str(), nullptr, false, width - pad * 2.0f);
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const ImVec2 max(min.x + width, min.y + textSize.y + pad * 2.0f);
    ImDrawList *list = ImGui::GetWindowDrawList();
    list->AddRectFilled(min, max, IM_COL32(0, 0, 8, 150), em(0.35f));
    list->AddRect(min, max, palette::kBorderInner, em(0.35f), 1.0f);
    list->AddText(nullptr, 0.0f, ImVec2(min.x + pad, min.y + pad), palette::kText, command.c_str(), nullptr,
                  width - pad * 2.0f);
    ImGui::Dummy(ImVec2(width, max.y - min.y));
    ImGui::SameLine(0.0f, em(0.6f));
    if (ui::iconButton(now - copiedAt < 2.0 ? "Copied" : "Copy", now - copiedAt < 2.0 ? Icon::Check : Icon::Copy)) {
        SDL_SetClipboardText(command.c_str());
        copiedAt = now;
    }
}

#if !defined(_WIN32)
// SDL_OpenURL takes a URL: a path's spaces and other characters are escaped,
// and the leading slash makes it a file URL.
std::string fileUrl(const std::filesystem::path &path) {
    std::string generic = pathUtf8(path);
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

// Opens a folder in the system's file browser. On Windows the native path is passed, with a trailing
// backslash: a file:// URL with accented letters does not open there.
void openFolder(const std::filesystem::path &folder) {
#if defined(_WIN32)
    std::string native = pathUtf8(folder);
    std::replace(native.begin(), native.end(), '/', '\\');
    if (native.empty() || native.back() != '\\')
        native += '\\';
    SDL_OpenURL(native.c_str());
#else
    SDL_OpenURL(fileUrl(folder).c_str());
#endif
}

void dashedRect(ImDrawList *list, ImVec2 min, ImVec2 max, ImU32 tint, float dash, float phase, float thickness) {
    const auto edge = [&](ImVec2 a, ImVec2 b) {
        const float length = std::hypot(b.x - a.x, b.y - a.y);
        const ImVec2 step((b.x - a.x) / length, (b.y - a.y) / length);
        for (float at = std::fmod(phase, dash * 2.0f) - dash * 2.0f; at < length; at += dash * 2.0f) {
            const float from = std::max(0.0f, at), to = std::min(length, at + dash);
            if (to > from)
                list->AddLine(ImVec2(a.x + step.x * from, a.y + step.y * from),
                              ImVec2(a.x + step.x * to, a.y + step.y * to), tint, thickness);
        }
    };
    edge(min, ImVec2(max.x, min.y));
    edge(ImVec2(max.x, min.y), max);
    edge(max, ImVec2(min.x, max.y));
    edge(ImVec2(min.x, max.y), min);
}

constexpr SDL_DialogFileFilter kDiscFilters[] = {{"Disc images", "iso"}, {"All files", "*"}};
constexpr SDL_DialogFileFilter kPackFilters[] = {{"HD art packs", "zip"}, {"All files", "*"}};

// SDL's picker callbacks; userdata is a share of the app's DialogPicks, made
// for this one answer.
void SDLCALL onDiscPicked(void *userdata, const char *const *files, int) {
    const std::unique_ptr<std::shared_ptr<DialogPicks>> picks(static_cast<std::shared_ptr<DialogPicks> *>(userdata));
    if (!files || !files[0])
        return;
    std::lock_guard lock((*picks)->mutex);
    (*picks)->disc = files[0];
}

void SDLCALL onWorkspacePicked(void *userdata, const char *const *folders, int) {
    const std::unique_ptr<std::shared_ptr<DialogPicks>> picks(static_cast<std::shared_ptr<DialogPicks> *>(userdata));
    if (!folders || !folders[0])
        return;
    std::lock_guard lock((*picks)->mutex);
    (*picks)->workspace = folders[0];
}

// SDL's picker callback for a file the player chose: userdata is a share of the app's DialogPicks, made for
// this one answer, and slot is where the answer goes.
void answerPicked(void *userdata, const char *const *files, std::optional<std::string> DialogPicks::*slot) {
    const std::unique_ptr<std::shared_ptr<DialogPicks>> picks(static_cast<std::shared_ptr<DialogPicks> *>(userdata));
    if (!files || !files[0])
        return;
    std::lock_guard lock((*picks)->mutex);
    (**picks).*slot = files[0];
}

void SDLCALL onPackPicked(void *userdata, const char *const *files, int) {
    answerPicked(userdata, files, &DialogPicks::pack);
}

void SDLCALL onPackSaved(void *userdata, const char *const *files, int) {
    answerPicked(userdata, files, &DialogPicks::packSave);
}

std::string iniEscape(const std::string &text) {
    std::string out;
    for (const char c : text)
        if (c != '\n' && c != '\r')
            out += c;
    return out;
}

// The file's settings the launcher's pages changed: a field that differs between the page's copy and
// what the launcher last read or wrote is the launcher's own choice, and goes over the file's value.
// Every other field keeps the file's value, so a change made in the game's menu survives.
void takeLauncherChoices(const ui::Settings &page, const ui::Settings &synced, ui::Settings &file) {
    if (page.resolutionScale != synced.resolutionScale)
        file.resolutionScale = page.resolutionScale;
    if (page.fullscreen != synced.fullscreen)
        file.fullscreen = page.fullscreen;
    if (page.display.aspect != synced.display.aspect)
        file.display.aspect = page.display.aspect;
    if (page.display.videoQuality != synced.display.videoQuality)
        file.display.videoQuality = page.display.videoQuality;
    if (page.display.hdMovies != synced.display.hdMovies)
        file.display.hdMovies = page.display.hdMovies;
    if (page.display.hdTextures != synced.display.hdTextures)
        file.display.hdTextures = page.display.hdTextures;
    if (page.display.hdFont != synced.display.hdFont)
        file.display.hdFont = page.display.hdFont;
}

// The HD art job's work folder and generator log, as src/ui/hdart_job.cpp names them.
constexpr const char *kHdArtWork = "_trabalho";
constexpr const char *kHdArtLog = "gerador.log";
// The folder's images are counted at most this often, in seconds, while the HD art page is open; elsewhere when the
// folder or the job changes.
constexpr double kHdArtCountInterval = 2.0;
// Frames the pack panel is scrolled to the end: Dear ImGui truncates positions, so fractional heights (em(0.3f))
// round differently once above the screen, and the page grows a few pixels after the first scroll.
constexpr int kPackScrollFrames = 3;

// The generator's count, "3/40": the images done and in all. False when the text holds no count.
bool countOf(const std::string &detail, uint64_t &done, uint64_t &total) {
    const size_t slash = detail.find('/');
    if (slash == std::string::npos)
        return false;
    done = std::strtoull(detail.c_str(), nullptr, 10);
    total = std::strtoull(detail.c_str() + slash + 1, nullptr, 10);
    return total > 0;
}

// "1 image", "956 images".
std::string imagesWord(uint64_t count) { return std::to_string(count) + (count == 1 ? " image" : " images"); }

// "1 image is missing", "3 images are missing".
std::string imagesMissing(uint64_t count) {
    return std::to_string(count) + (count == 1 ? " image is missing" : " images are missing");
}

// The sentence the page keeps when a pack run ends. The script's own error line is added when it gave one.
std::string packRunMessage(PackPhase phase, const PackJob::Snapshot &run) {
    const std::string reason = run.report.error.empty() ? run.error : run.report.error;
    const std::string because = reason.empty() ? std::string() : " " + reason;
    const bool exporting = phase == PackPhase::Exporting;
    switch (run.outcome) {
    case PackOutcome::Done:
        if (exporting)
            return "Saved the pack with " + imagesWord(run.report.images) + ".";
        return "The pack was imported.";
    case PackOutcome::Cancelled:
        if (exporting)
            return "Export cancelled.";
        // Only before stage=publish: until then the script has written nothing into the folder.
        if (phase == PackPhase::Importing)
            return "Import cancelled. Nothing was changed.";
        return "Checking the pack was cancelled.";
    case PackOutcome::Busy:
        return "The HD art folder is in use. Wait for the HD art job to finish, then try again.";
    case PackOutcome::Refused:
        return "The pack was refused, so nothing was changed." + because;
    case PackOutcome::Failed:
        break;
    }
    if (exporting)
        return "The export failed." + because;
    return (phase == PackPhase::Importing ? "The import failed." : "The pack could not be read.") + because;
}

// The local time of day in seconds from midnight: the page's clock, for the times a run is ready around.
double secondsOfDay() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    return local.tm_hour * 3600.0 + local.tm_min * 60.0 + local.tm_sec;
}

// The movies a preview's run makes: the 4:3 movies without the credits, in order of work.
std::vector<std::string> previewSelection() {
    std::vector<std::string> rels;
    for (const hdmovies::Movie &movie : hdmovies::catalogue()) {
        if (movie.shape == hdmovies::Shape::Standard && movie.group != hdmovies::Group::Credits)
            rels.push_back(movie.rel);
    }
    return rels;
}

// The movies folder as this program leaves it: the movies named in made are there, with the pace the manifest keeps.
hdmovies::Folder previewFolder(const std::vector<std::string> &made, uint64_t bytes, uint64_t ms,
                               uint64_t msPerFrame) {
    hdmovies::Folder folder;
    size_t index = 0;
    for (const hdmovies::Movie &movie : hdmovies::catalogue()) {
        if (std::find(made.begin(), made.end(), std::string(movie.rel)) != made.end())
            folder.presence[index] = hdmovies::Presence::Made;
        ++index;
    }
    folder.bytes = bytes;
    folder.ms = ms;
    folder.msPerFrame = msPerFrame;
    return folder;
}

// The fixed state of one HD movies preview: the job it shows, the folder, and the reason the movies cannot be made.
void movieFixture(Preview preview, hdart::Snapshot &job, hdmovies::Folder &folder, std::string &problem) {
    const std::vector<std::string> selection = previewSelection();
    const std::vector<std::string> fiveMade = {"L5_CI_B", "TAKA_N", "P01", "TOPO", "1905"};
    // A run at 51%: five movies made, and 602_2 under way at 173 ms a frame, which is 5.8 frames a second.
    const auto running = [&] {
        job.id = 7;
        job.state = hdart::State::Running;
        job.percent = 51;
        job.detail = "5/17";
        job.hasEta = true;
        job.etaMs = 1380000;
        job.elapsedMs = 1430000;
        job.movies.selected = selection;
        job.movies.made = fiveMade;
        job.movies.current = "602_2";
        job.movies.frame = 482;
        job.movies.frames = 1540;
        job.movies.etaMs = 180000;
        job.movies.msPerFrame = 173;
        job.movies.diskUsed = 245000000;
        job.movies.diskTotal = 480000000;
        folder = previewFolder(fiveMade, 245000000, 0, 173);
    };
    switch (preview) {
    case Preview::HdMoviesUnavailable:
        problem = "The movie tools are not built yet. Build the game again in the launcher.";
        folder = previewFolder({}, 0, 0, 0);
        break;
    case Preview::HdMoviesChoose: folder = previewFolder({}, 0, 0, 0); break;
    case Preview::HdMoviesRunning: running(); break;
    case Preview::HdMoviesHung:
        running();
        job.interrupted = true;
        job.alive = true;
        break;
    case Preview::HdMoviesStopped:
        // Stopped by the player: no estimate, and the movie in progress is not counted.
        running();
        job.state = hdart::State::Cancelled;
        job.hasEta = false;
        job.movies.current.clear();
        job.movies.frame = 0;
        job.movies.etaMs = 0;
        break;
    case Preview::HdMoviesStoppedDisk:
        // Stopped for lack of space: 40 MB free, 300 MB needed.
        running();
        job.state = hdart::State::Error;
        job.percent = 30;
        job.hasEta = false;
        job.movies.current.clear();
        job.movies.frame = 0;
        job.movies.etaMs = 0;
        job.movies.diskUsed = 440000000;
        job.movies.diskStop = true;
        job.movies.diskFree = 40000000;
        job.movies.diskNeeded = 300000000;
        break;
    case Preview::HdMoviesFailed: {
        // The run ended with two movies not made; the other fifteen are there.
        const std::vector<std::string> failed = {"605", "A06_2"};
        std::vector<std::string> made;
        for (const std::string &rel : selection) {
            if (std::find(failed.begin(), failed.end(), rel) == failed.end())
                made.push_back(rel);
        }
        job.id = 7;
        job.state = hdart::State::Error;
        job.percent = 88;
        job.detail = "15/17";
        job.elapsedMs = 1980000;
        job.failed = failed.size();
        job.movies.selected = selection;
        job.movies.made = made;
        job.movies.failed = failed;
        job.movies.msPerFrame = 173;
        folder = previewFolder(made, 440000000, 2760000, 173);
        break;
    }
    case Preview::HdMoviesReady:
        // Every movie of the 4:3 set is there: 478 MB, made in 46 minutes.
        folder = previewFolder(selection, 478000000, 2760000, 173);
        break;
    default: break;
    }
}

// RecompLauncher's data folder, from its environment variable; empty when the
// launcher runs on its own.
std::filesystem::path recompLauncherFolder() { return recompLauncherData(SDL_getenv("RECOMPLAUNCHER_DATA")); }
} // namespace

const char *previewName(Preview preview) {
    switch (preview) {
    case Preview::DiscEmpty: return "disc-empty";
    case Preview::DiscReady: return "disc-ready";
    case Preview::ToolsReady: return "tools-ready";
    case Preview::ToolsMissing: return "tools-missing";
    case Preview::Setup: return "setup";
    case Preview::Picture: return "picture";
    case Preview::Building: return "building";
    case Preview::BuildFailed: return "build-failed";
    case Preview::HdArtIdle: return "hd-art-idle";
    case Preview::HdArtBuilding: return "hd-art-building";
    case Preview::HdArtInterrupted: return "hd-art-interrupted";
    case Preview::HdArtNotResponding: return "hd-art-not-responding";
    case Preview::HdArtFailed: return "hd-art-failed";
    case Preview::HdArtReady: return "hd-art-ready";
    case Preview::HdArtIncomplete: return "hd-art-incomplete";
    case Preview::HdArtOutdated: return "hd-art-outdated";
    case Preview::HdArtImport: return "hd-art-import";
    case Preview::HdArtImportReplace: return "hd-art-import-replace";
    case Preview::HdArtExport: return "hd-art-export";
    case Preview::HdArtPublishing: return "hd-art-publishing";
    case Preview::HdArtNoUpscaler: return "hd-art-no-upscaler";
    case Preview::HdMoviesChoose: return "hd-movies-choose";
    case Preview::HdMoviesUnavailable: return "hd-movies-unavailable";
    case Preview::HdMoviesRunning: return "hd-movies-running";
    case Preview::HdMoviesHung: return "hd-movies-hung";
    case Preview::HdMoviesStopped: return "hd-movies-stopped";
    case Preview::HdMoviesStoppedDisk: return "hd-movies-stopped-disk";
    case Preview::HdMoviesFailed: return "hd-movies-failed";
    case Preview::HdMoviesReady: return "hd-movies-ready";
    case Preview::Play: return "play";
    case Preview::Count: break;
    }
    return "";
}

std::string hdJobClash(hdart::JobKind starting, bool otherWorking) {
    if (!otherWorking)
        return std::string();
    return starting == hdart::JobKind::Art ? "HD movies are being made. HD art can start when they end."
                                           : "HD art is being made. HD movies can start when it ends.";
}

std::filesystem::path configPath() {
    if (const std::filesystem::path data = recompLauncherFolder(); !data.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(data, ec);
        return launcherIniPath(data, {});
    }
    char *folder = SDL_GetPrefPath("DQ8Recomp", "Launcher");
    if (!folder)
        return "dq8-launcher.ini";
    std::filesystem::path path = utf8Path(folder) / "launcher.ini";
    SDL_free(folder);
    return path;
}

LauncherConfig loadConfig() {
    LauncherConfig config;
    std::ifstream file(configPath());
    std::string line;
    while (std::getline(file, line)) {
        const auto equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        const std::string key = line.substr(0, equals), value = line.substr(equals + 1u);
        if (key == "disc")
            config.disc = value;
        else if (key == "workspace")
            config.workspace = value;
        else if (key == "jobs")
            config.jobs = std::atoi(value.c_str());
    }
    return config;
}

void saveConfig(const LauncherConfig &config) {
    std::ofstream file(configPath(), std::ios::trunc);
    file << "disc=" << iniEscape(config.disc) << "\nworkspace=" << iniEscape(config.workspace)
         << "\njobs=" << config.jobs << '\n';
}

std::string defaultGamesFolder() {
    const char *home = SDL_getenv("HOME");
    if (!home)
        home = SDL_getenv("USERPROFILE");
    return home ? pathUtf8(utf8Path(home) / "DQ8Recomp") : std::string("DQ8Recomp");
}

int defaultJobs() {
    const int cores = std::max(1, SDL_GetNumLogicalCPUCores());
    // Clang peaks at 0.5 GB on the heaviest file (measured over a full build),
    // so allow 1 GB a job.
    const int memory = std::max(1, SDL_GetSystemRAM() / 1024);
    return std::clamp(std::min(cores, memory), 1, cores);
}

LauncherApp::LauncherApp(std::filesystem::path repo, std::optional<Payload> payload, SDL_Window *window,
                         const LauncherConfig &overrides, bool persist)
    : m_repo(std::move(repo)), m_payload(std::move(payload)), m_window(window), m_config(loadConfig()),
      m_persist(persist) {
    // Under RecompLauncher its data folder is the workspace, before the overrides.
    if (const std::filesystem::path data = recompLauncherFolder(); !data.empty()) {
        m_dataManaged = true;
        m_config.workspace = pathUtf8(data);
    }
    const char *recompLauncher = SDL_getenv("RECOMPLAUNCHER");
    m_recompLauncher = recompLauncher && std::strcmp(recompLauncher, "1") == 0;
    if (!overrides.disc.empty())
        m_config.disc = overrides.disc;
    if (!overrides.workspace.empty())
        m_config.workspace = overrides.workspace;
    if (overrides.jobs > 0)
        m_config.jobs = overrides.jobs;
    if (m_config.workspace.empty())
        m_config.workspace = m_payload ? defaultGamesFolder() : pathUtf8(m_repo.parent_path());
    if (m_config.jobs <= 0)
        m_config.jobs = defaultJobs();
    m_gameSettingsPath = ui::defaultSettingsPath();
    if (m_persist)
        readGameSettings();
    refreshHdArtTools();
    std::error_code ec;
    if (!m_config.disc.empty() && std::filesystem::is_regular_file(utf8Path(m_config.disc), ec))
        setDisc(m_config.disc);
    checkToolsAsync();
    if (m_disc && m_disc->supported)
        m_page = buildFinished() ? Page::Play : Page::Tools;
}

LauncherApp::~LauncherApp() {
    m_pipeline.cancel();
    m_toolsCopy.cancel = true;
    if (m_toolsCopy.thread.joinable())
        m_toolsCopy.thread.join();
    stopBuildClear();
    if (m_toolsThread.joinable())
        m_toolsThread.join();
    // The installer's watcher calls SDL, which main quits next: it polls every
    // 100 ms, so this waits about that long, never for the installer.
    m_install->stop = true;
    for (int waited = 0; m_install->running.load() && waited < 200; ++waited)
        SDL_Delay(10);
}

std::filesystem::path LauncherApp::buildRepo() const {
    return m_payload ? unpackedSource(utf8Path(m_config.workspace)) : m_repo;
}

bool LauncherApp::buildFinished() const { return launcherBuilt(buildRepo(), builtFrom()); }

std::filesystem::path LauncherApp::sourceRoot() const { return m_payload ? m_payload->source : m_repo; }

BuiltFrom LauncherApp::builtFrom() const {
    return {utf8Path(m_config.workspace), m_payload ? m_payload->version : std::string(), utf8Path(m_config.disc)};
}

ChildEnvironment LauncherApp::childEnvironment() const {
    return m_payload ? payloadEnvironment(*m_payload, buildRepo()) : ChildEnvironment{extraToolDirs(), {}};
}

void LauncherApp::handleEvent(const SDL_Event &event) {
    switch (event.type) {
    case SDL_EVENT_DROP_BEGIN:
        m_dragging = true;
        break;
    case SDL_EVENT_DROP_COMPLETE:
        m_dragging = false;
        break;
    case SDL_EVENT_DROP_FILE:
        m_dragging = false;
        if (event.drop.data && !m_pipeline.running()) {
            setDisc(event.drop.data);
            m_page = Page::Disc;
        }
        break;
    default:
        break;
    }
}

void LauncherApp::setDisc(const std::string &path) {
    m_disc = inspectDisc(sourceRoot(), utf8Path(path));
    m_config.disc = path;
    if (m_live && m_persist)
        saveConfig(m_config);
}

void LauncherApp::checkToolsAsync() {
    if (m_checkingTools.exchange(true))
        return;
    if (m_toolsThread.joinable())
        m_toolsThread.join();
    // Taken here: the folder can change on this thread while that one checks.
    m_toolsThread = std::thread([this, environment = childEnvironment(), source = sourceRoot()] {
        ToolReport report = checkTools(environment, m_payload ? &*m_payload : nullptr);
        // The source tree's own parts, which a download without submodules lacks.
        for (const char *part : {"thirdparty/PS2Recomp/CMakeLists.txt", "thirdparty/imgui/imgui.cpp",
                                 "thirdparty/simde/simde"}) {
            std::error_code ec;
            if (!std::filesystem::exists(source / part, ec)) {
                ToolCheck tree{"Source tree", "DQ8Recomp's own parts"};
                tree.found = true;
                tree.version = "incomplete";
                tree.problem = std::string("Missing ") + part + ": download the full release, or run "
                               "git submodule update --init --recursive.";
                report.tools.push_back(tree);
                break;
            }
        }
        std::lock_guard lock(m_toolsMutex);
        m_tools = std::move(report);
        m_checkingTools = false;
    });
}

void LauncherApp::runInstall(const InstallAction &action) {
    if (!m_live || m_install->running.exchange(true))
        return;
    {
        std::lock_guard lock(m_install->mutex);
        m_install->line.clear();
        m_install->error.clear();
    }
    m_install->finished = false;
    m_waitingForInstaller = false;
    // Detached, and writing to a file rather than to us: closing the window
    // neither waits for a long installer nor cuts it off halfway.
    const std::filesystem::path log = configPath().parent_path() / "install.log";
    std::thread([state = m_install, action, environment = childEnvironment(), log] {
        std::string error;
        const int code = runProcessToFile(action.command, environment, log,
                                          [&state](const std::string &text) {
                                              std::lock_guard lock(state->mutex);
                                              state->line = text.size() > 96u ? text.substr(0, 93u) + "..." : text;
                                          },
                                          state->stop, error);
        {
            std::lock_guard lock(state->mutex);
            // xcode-select answers 1 when the tools are already there.
            if (code != 0 && !action.installerRunsOnItsOwn)
                state->error = !error.empty() ? error
                                              : "The installer stopped with code " + std::to_string(code) +
                                                    (state->line.empty() ? std::string() : ": " + state->line) +
                                                    ". All it wrote is in " + pathUtf8(log) + ".";
        }
        state->openedInstaller = action.installerRunsOnItsOwn && code == 0;
        state->running = false;
        state->finished = true;
    }).detach();
}

bool LauncherApp::pageDone(Page page) const {
    switch (page) {
    case Page::Disc: return m_disc && m_disc->supported;
    case Page::Tools: {
        std::lock_guard lock(m_toolsMutex);
        return m_tools && m_tools->ready();
    }
    case Page::Setup:
    case Page::Picture: return true;
    case Page::Build: {
        if (!m_live)
            return m_page == Page::Play || m_page == Page::HdArt || m_page == Page::HdMovies;
        if (m_pipeline.running())
            return false;
        // Asked several times a frame; the files behind it change rarely.
        if (m_time - m_builtCheckedAt > 0.5 || m_time < m_builtCheckedAt) {
            m_built = buildFinished();
            m_builtCheckedAt = m_time;
        }
        return m_built;
    }
    case Page::HdArt: {
        // Installed: the folder holds the pack, made here or copied by hand, and no unfinished run stands in for it.
        const PackStatus status = packStatus(m_hdArtImages, hdArtShown());
        return status == PackStatus::InstalledCurrent || status == PackStatus::InstalledUnknown ||
               status == PackStatus::Outdated;
    }
    case Page::HdMovies: {
        // Installed: every movie of the main shape is there, without the credits. The player's own files count.
        const hdmovies::ShapeChoice choice =
            moviesMainShape() == hdmovies::Shape::Wide ? hdmovies::ShapeChoice::Wide : hdmovies::ShapeChoice::Standard;
        return hdmovies::missing(movieFolderShown(), choice, {true, true, true, false}).empty();
    }
    case Page::Play:
    case Page::Count: break;
    }
    return false;
}

bool LauncherApp::pageReachable(Page page) const {
    switch (page) {
    case Page::Disc: return true;
    case Page::Tools: return pageDone(Page::Disc);
    case Page::Setup:
    case Page::Picture:
    case Page::Build: return pageDone(Page::Disc) && pageDone(Page::Tools);
    case Page::Play:
    case Page::HdArt:
    case Page::HdMovies: return pageDone(Page::Build); // optional: Play does not wait for it
    case Page::Count: break;
    }
    return false;
}

void LauncherApp::goTo(Page page) {
    if (pageReachable(page))
        m_page = page;
}

void LauncherApp::readGameSettings() {
    if (!m_live || !m_persist)
        return;
    ui::Settings file;
    if (!ui::loadSettings(m_gameSettingsPath, file))
        return; // unreadable: the page keeps what it has
    m_gameSettings = file;
    m_gameSettingsSynced = file;
}

void LauncherApp::writeGameSettings() {
    if (!m_live || !m_persist)
        return;
    // The file as it is now, with the launcher's own choices written over it.
    ui::Settings merged;
    if (!ui::loadSettings(m_gameSettingsPath, merged))
        merged = m_gameSettings;
    takeLauncherChoices(m_gameSettings, m_gameSettingsSynced, merged);
    if (!ui::saveSettings(m_gameSettingsPath, merged))
        return; // the choices stay in the page, to be written again
    m_gameSettings = merged;
    m_gameSettingsSynced = merged;
}

void LauncherApp::startHdArt() {
    if (!m_live || !m_persist || !m_hdArt->available() || m_packPhase != PackPhase::Idle)
        return;
    // The folder and the switch as the file has them now.
    readGameSettings();
    if (const std::string clash = hdArtClash(); !clash.empty()) {
        m_hdArtError = clash;
        m_hdArtErrorJob = hdArtShown().id;
        return;
    }
    std::string error;
    if (!m_hdArt->start(pathUtf8(hdArtData()), pathUtf8(hdArtPackage()), error)) {
        m_hdArtError = error;
        m_hdArtErrorJob = hdArtShown().id;
        return;
    }
    m_hdArtError.clear();
    // The game shows the art only with HD interface art on.
    m_gameSettings.display.hdTextures = true;
    writeGameSettings();
}

void LauncherApp::forceStopHdArt() {
    if (!m_live || !m_hdArt)
        return;
    m_hdArtFeedbackJob = hdArtShown().id;
    std::string error;
    if (m_hdArt->forceStop(error)) {
        // The job is interrupted now: Continue resumes it from what is already made.
        m_hdArtStopError.clear();
        m_hdArtCancelSent = false;
    } else {
        m_hdArtStopError = error;
    }
}

// The job the client watches, which draw() keeps on the texture folder's job; a preview shows its fixed state.
hdart::Snapshot LauncherApp::hdArtShown() const { return m_live ? m_hdArt->snapshot() : m_previewHdArt; }

std::filesystem::path LauncherApp::hdArtData() const {
    // cd_root is never read here. The game is started with its ELF's path and no --cd-root, and it
    // reads launch.ini only when it runs without an ELF path, so cd_root is empty and its data is the
    // ELF's own folder (gameDataPath in src/runtime/main.cpp).
    return (extractedDisc(utf8Path(m_config.workspace)) / kVersion).parent_path();
}

std::filesystem::path LauncherApp::hdArtPackage() const {
    // The texture pack the game reads: the folder the settings name, else mods/textures beside the data.
    if (!m_gameSettings.hdTexturesDir.empty())
        return utf8Path(m_gameSettings.hdTexturesDir);
    return hdArtData() / "mods" / "textures";
}

bool LauncherApp::generatorAvailable() const { return m_live ? m_hdArt->available() : !m_previewNoGenerator; }

bool LauncherApp::packBusy() const {
    return m_packPhase == PackPhase::Examining || m_packPhase == PackPhase::Importing ||
           m_packPhase == PackPhase::Exporting;
}

// The two HD jobs write to folders of their own, but take turns: both use the whole graphics card.
std::string LauncherApp::hdArtClash() const {
    return hdJobClash(hdart::JobKind::Art, hdMoviesBusy() || hdart::packageBusy(pathUtf8(hdMoviesFolder())));
}

std::string LauncherApp::hdMoviesClash() const {
    if (m_pipeline.running())
        return "The game is being built. HD movies can start when the build ends."; // the build makes their tools
    return hdJobClash(hdart::JobKind::Movies, hdArtBusy() || hdart::packageBusy(pathUtf8(hdArtPackage())));
}

std::string LauncherApp::buildClash() const {
    // The build replaces programs that the movies generator is running. Reads no disk: the Build page shows it.
    return hdMoviesBusy() ? "HD movies are being made. Building can start when they end, or when you stop them."
                          : std::string();
}

bool LauncherApp::hdArtBusy() const { return jobWorking(hdArtShown()); }

hdart::Snapshot LauncherApp::hdMoviesShown() const { return m_live ? m_hdMovies->snapshot() : m_previewHdMovies; }

std::filesystem::path LauncherApp::hdMoviesFolder() const { return hdArtData() / "mods" / "movies"; }

bool LauncherApp::hdMoviesBusy() const { return jobWorking(hdMoviesShown()); }

const std::string &LauncherApp::hdMoviesProblem() const {
    return m_live ? m_hdMovies->problem() : m_previewMoviesProblem;
}

const hdmovies::Folder &LauncherApp::movieFolderShown() const { return m_live ? m_movieFolder : m_previewMovieFolder; }

hdmovies::ShapeSetting LauncherApp::movieShapeSetting() const {
    switch (m_gameSettings.display.aspect) {
    case gfx::SdlGpuAspect::Standard: return hdmovies::ShapeSetting::Standard;
    case gfx::SdlGpuAspect::Wide: return hdmovies::ShapeSetting::Wide;
    default: break;
    }
    // Auto, Native and Stretch follow the game's own Screen Size.
    return hdmovies::ShapeSetting::Follow;
}

hdmovies::Shape LauncherApp::moviesMainShape() const {
    return hdmovies::defaultShape(movieShapeSetting(), m_gameSettings.gameScreenSize);
}

hdmovies::View LauncherApp::moviesView() const {
    return hdmovies::view(hdMoviesProblem().empty(), hdMoviesShown(), movieFolderShown(), moviesMainShape());
}

void LauncherApp::refreshHdMovies(bool pageOpened) {
    if (!m_live)
        return;
    // The folder is read on the page's opening and when the job changes, never for every frame.
    const std::string folder = pathUtf8(hdMoviesFolder());
    const hdart::Snapshot job = hdMoviesShown();
    const bool newFolder = folder != m_movieFolderFor;
    const bool newJob =
        job.id != m_movieCountedId || job.state != m_movieCountedState || job.detail != m_movieCountedDetail;
    if (!newFolder && !newJob && !pageOpened)
        return;
    m_movieFolderFor = folder;
    m_movieCountedId = job.id;
    m_movieCountedState = job.state;
    m_movieCountedDetail = job.detail;
    m_movieFolder = hdmovies::readFolder(folder);
}

void LauncherApp::startHdMovies(const ui::MoviesActions &actions) {
    if (!m_live || !m_persist || !m_hdMovies->available() || actions.start.empty() ||
        actions.start.size() != actions.startNames.size())
        return;
    // The folder and the switch as the file has them now.
    readGameSettings();
    std::string error = hdMoviesClash();
    bool started = false;
    if (error.empty()) {
        hdart::MovieRun run;
        for (size_t i = 0; i < actions.start.size(); ++i)
            run.movies.emplace_back(actions.startNames[i], actions.start[i]->frames);
        // The pace is the folder's own, from the last run; the reference until a run has measured one.
        const uint64_t pace = movieFolderShown().msPerFrame;
        run.msPerFrame = pace ? pace : hdmovies::kReferenceMsPerFrame;
        run.bytesPerFrame = hdmovies::kBytesPerFrame;
        started = m_hdMovies->startMovies(pathUtf8(hdArtData()), pathUtf8(hdMoviesFolder()), run, error);
        if (!started && error.empty())
            error = "The HD movies could not be started.";
    }
    if (!started) {
        m_hdMoviesError = error;
        m_hdMoviesErrorJob = hdMoviesShown().id;
        return;
    }
    m_hdMoviesError.clear();
    // The game shows the movies only with HD movies on, as the art turns on HD interface art.
    m_gameSettings.display.hdMovies = true;
    writeGameSettings();
}

void LauncherApp::forceStopHdMovies() {
    if (!m_live || !m_hdMovies)
        return;
    m_hdMoviesFeedbackJob = hdMoviesShown().id;
    std::string error;
    if (m_hdMovies->forceStop(error)) {
        // The job is interrupted now: Continue resumes it from what is already made.
        m_hdMoviesStopError.clear();
        m_hdMoviesCancelSent = false;
    } else {
        m_hdMoviesStopError = error;
    }
}

PackJob::Snapshot LauncherApp::packRun() const { return m_live ? m_pack.snapshot() : m_previewPack; }

void LauncherApp::refreshHdArtTools() {
    const Payload *payload = m_payload ? &*m_payload : nullptr;
    m_hdArtSetupError.clear();
    m_hdArtError.clear();
    if (m_persist) {
        // The HD art generator's locator, beside settings.ini: the game and the overlay read it from there.
        std::string error;
        if (writeHdArtTools(utf8Path(m_gameSettingsPath), payload, m_repo, error, buildRepo()) == HdArtTools::Failed)
            m_hdArtSetupError = error;
    }
    m_hdArtCopiesMissing = !hdArtToolsReady(payload, buildRepo());
    m_hdArt = std::make_unique<hdart::HdArtJob>(m_gameSettingsPath);
    m_hdMovies = std::make_unique<hdart::HdArtJob>(m_gameSettingsPath, hdart::JobKind::Movies);
    // Watches the texture folder's job and the movies folder's job, if they have one; nothing is started.
    if (m_persist) {
        m_hdArt->watchPackage(pathUtf8(hdArtPackage()));
        m_hdMovies->watchPackage(pathUtf8(hdMoviesFolder()));
    }
}

void LauncherApp::setWorkspace(const std::string &folder) {
    m_config.workspace = folder;
    if (m_live && m_persist)
        saveConfig(m_config);
    m_builtCheckedAt = -1.0e9;
    m_buildClearDue = true;
    refreshHdArtTools();
}

void LauncherApp::startToolsCopy() {
    if (!m_live || !m_persist || !m_payload || m_pipeline.running() || m_toolsCopy.running.exchange(true))
        return;
    if (m_toolsCopy.thread.joinable())
        m_toolsCopy.thread.join();
    m_toolsCopy.cancel = false;
    m_toolsCopy.fraction = 0.0;
    m_toolsCopy.error.clear();
    m_toolsCopy.thread = std::thread([this, payload = *m_payload, repo = buildRepo()] {
        std::string error;
        const bool ok = installHdArtTools(payload, repo, [this](uint64_t done, uint64_t total) {
            m_toolsCopy.fraction = total ? double(done) / double(total) : 0.0;
            return !m_toolsCopy.cancel.load();
        }, error);
        {
            std::lock_guard lock(m_toolsCopy.mutex);
            m_toolsCopy.error = ok || m_toolsCopy.cancel ? std::string() : error;
        }
        m_toolsCopy.running = false;
        m_toolsCopy.finished = true;
    });
}

void LauncherApp::refreshHdArtCount() {
    if (!m_live)
        return;
    const std::string folder = pathUtf8(hdArtPackage());
    const hdart::Snapshot job = hdArtShown();
    const bool newFolder = folder != m_hdArtCountedFor;
    const bool newJob = job.state != m_hdArtCountedState || job.id != m_hdArtCountedId;
    // Every two seconds while the page is open; elsewhere only when the folder or the job changed.
    if (!newFolder && (m_time - m_hdArtCountedAt < kHdArtCountInterval || (m_page != Page::HdArt && !newJob)))
        return;
    m_hdArtCountedFor = folder;
    m_hdArtCountedState = job.state;
    m_hdArtCountedId = job.id;
    m_hdArtCountedAt = m_time;
    std::error_code ec;
    m_hdArtFolderExists = std::filesystem::is_directory(utf8Path(folder), ec);
    m_hdArtImages = hdart::countPackImages(folder);
}

bool LauncherApp::startPack(PackAction action, const std::filesystem::path &zip, PackImportMode mode,
                            PackPhase phase) {
    m_packNote.clear();
    m_packNoteWarn = true;
    PackRequest request;
    request.action = action;
    request.folder = hdArtPackage();
    request.zip = zip;
    request.mode = mode;
    // The generator and a pack both write into the HD art folder: one at a time.
    std::string error;
    PackTools tools;
    if (hdArtBusy()) {
        error = "Wait until the HD art is made, then try again.";
    } else if (packBusy()) {
        error = "Wait until the current pack job finishes.";
    } else if (findPackTools(m_payload ? &*m_payload : nullptr, sourceRoot(), tools, error) &&
               m_pack.start(packCommand(tools, request), childEnvironment(), request.folder, error)) {
        m_packZip = zip;
        m_packMode = mode;
        m_packCancelAsked = false;
        m_packNoteWarn = false;
        m_packPhase = phase;
        return true;
    }
    m_packNote = error;
    m_packPhase = PackPhase::Idle;
    return false;
}

void LauncherApp::pollPack() {
    if (!m_live || !packBusy())
        return;
    const PackJob::Snapshot run = m_pack.snapshot();
    if (!run.ended)
        return;
    const PackPhase phase = m_packPhase;
    m_packPhase = PackPhase::Idle;
    m_packCancelAsked = false;
    m_hdArtCountedFor.clear(); // the folder may have changed: count it at once
    if (phase == PackPhase::Examining && run.outcome == PackOutcome::Done) {
        m_packExamined = run.report;
        m_packPhase = PackPhase::Confirming;
        return;
    }
    m_packNote = packRunMessage(phase, run);
    m_packNoteWarn = run.outcome != PackOutcome::Done;
    if (phase == PackPhase::Importing && run.outcome == PackOutcome::Done) {
        // As with Generate HD art: the game shows the pack only while HD interface art is on.
        // The file as it is now: the game's menu may have turned the art off since the page read it.
        readGameSettings();
        m_gameSettings.display.hdTextures = true;
        writeGameSettings();
    }
}

void LauncherApp::startBuildClear() {
    m_buildClearDue = false;
    if (!m_persist || !m_payload || m_buildClear.running || m_toolsCopy.running || !buildFinished())
        return;
    // The thread that ran before has ended: it clears the flag last, and it is joined before the next one starts.
    if (m_buildClear.thread.joinable())
        m_buildClear.thread.join();
    m_buildClear.cancel = false;
    m_buildClear.running = true;
    m_buildClear.thread = std::thread([this, repo = buildRepo(), workspace = utf8Path(m_config.workspace)] {
        clearBuildFiles(repo, workspace, [this] { return m_buildClear.cancel.load(); });
        m_buildClear.running = false;
    });
}

void LauncherApp::stopBuildClear() {
    m_buildClear.cancel = true;
    if (m_buildClear.thread.joinable())
        m_buildClear.thread.join();
    m_buildClear.cancel = false;
}

void LauncherApp::startBuild() {
    if (!m_live || !m_persist || m_pipeline.running() || m_toolsCopy.running || !m_disc || !buildClash().empty())
        return;
    saveConfig(m_config);
    writeGameSettings();
    PipelineOptions options;
    options.repo = buildRepo();
    options.disc = utf8Path(m_config.disc);
    options.workspace = utf8Path(m_config.workspace);
    options.jobs = m_config.jobs;
    options.payload = m_payload;
    options.hdArtSettings = utf8Path(m_gameSettingsPath);
    // An older launcher's folders are moved first, and the clearing of a finished build, which shares the build's
    // folder, is ended before the build starts.
    if (m_payload)
        tidyWorkspace(options.workspace, options.repo);
    stopBuildClear();
    m_pipeline.start(options, childEnvironment());
    m_buildWasRunning = true;
}

void LauncherApp::launchGame() {
    m_launchError.clear();
    if (!m_live)
        return;
    writeGameSettings();
    const std::filesystem::path workspace = utf8Path(m_config.workspace);
    if (!launcherBuilt(buildRepo(), builtFrom())) {
        m_launchError = "Build again: the game was built from another release or disc, or its files are missing "
                        "from " + pathUtf8(extractedDisc(workspace)) + ".";
        return;
    }
    const std::vector<std::string> args = gameCommand(gamePath(buildRepo()), workspace, m_config.disc);
    std::vector<const char *> argv;
    for (const std::string &arg : args)
        argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    // The folders an older launcher left are moved before the game's log is opened in the logs folder.
    if (m_payload)
        tidyWorkspace(workspace, buildRepo());
    const std::filesystem::path logs = logsFolder(workspace, m_payload.has_value());
    std::error_code logsError;
    std::filesystem::create_directories(logs, logsError);
    keepPreviousLog(logs / "dq8.log");
    // The game's own log, for reports.
    SDL_IOStream *log = SDL_IOFromFile(pathUtf8(logs / "dq8.log").c_str(), "w");
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    if (log) {
        SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_REDIRECT);
        SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_POINTER, log);
        SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    }
    SDL_Process *process = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (log)
        SDL_CloseIO(log);
    if (!process) {
        m_launchError = std::string("The game did not start: ") + SDL_GetError();
        return;
    }
    // A background process keeps running when its handle goes.
    SDL_DestroyProcess(process);
}

void LauncherApp::showPreview(Preview preview) {
    m_live = false;
    // Each preview starts with no pack run, a generator that is there, and no folder count; it then sets its own.
    m_packPhase = PackPhase::Idle;
    m_packNote.clear();
    m_packNoteWarn = false;
    m_packExamined = {};
    m_packCancelAsked = false;
    m_previewPack = {};
    m_previewNoGenerator = false;
    m_hdArtImages = 0;
    m_hdArtFolderExists = false;
    // Every preview is shown from the top; a pack panel is scrolled to as it is on a live page.
    m_scrollPageTop = true;
    m_packPhaseShown = PackPhase::Idle;
    m_packNoteShown.clear();
    m_packScrollFrames = 0;
    // The pack panel sets its distance from the page's end when it is drawn. A panel preview that draws none keeps
    // this large value, which fails the smoke test.
    const bool packPanel = preview == Preview::HdArtImport || preview == Preview::HdArtImportReplace ||
                           preview == Preview::HdArtExport || preview == Preview::HdArtPublishing;
    m_packScrollLeft = packPanel ? 1.0e9f : 0.0f;
    // The images the HD art folder holds in each state: a part made, a finished pack, or one with images missing.
    switch (preview) {
    case Preview::HdArtBuilding:
    case Preview::HdArtInterrupted:
    case Preview::HdArtNotResponding: m_hdArtImages = 17; break;
    case Preview::HdArtFailed: m_hdArtImages = 12; break;
    case Preview::HdArtIncomplete: m_hdArtImages = 850; break;
    case Preview::HdArtReady:
    case Preview::HdArtOutdated:
    case Preview::HdArtImport:
    case Preview::HdArtImportReplace:
    case Preview::HdArtExport:
    case Preview::HdArtPublishing: m_hdArtImages = 956; break;
    default: break;
    }
    // The real check started with the window; it must not land over the fixed report.
    if (m_toolsThread.joinable())
        m_toolsThread.join();
    m_checkingTools = false;
    // Never the player's own settings in a screenshot.
    m_gameSettings = ui::Settings{};
    m_config.disc = "/Users/you/Games/Dragon Quest VIII (USA).iso";
    m_config.workspace = "/Users/you/Games";
    m_config.jobs = 8;
    DiscInfo disc;
    disc.readable = true;
    disc.volume = "SLUS_21207";
    disc.executable = kVersion;
    disc.size = 4180148224ull;
    disc.supported = true;
    m_disc = disc;
    ToolReport tools;
    const auto add = [&](const char *name, const char *purpose, const char *version, bool optional = false) {
        ToolCheck check{name, purpose};
        check.found = version != nullptr;
        check.version = version ? version : "";
        check.optional = optional;
        tools.tools.push_back(check);
    };
    const bool missing = preview == Preview::ToolsMissing;
    if (m_payload) {
        // A release: everything but the compiler is included.
        add("C++ compiler", "Compiles the game", missing ? nullptr : "21.0.0");
        for (const auto &[name, version] : m_payload->versions)
            tools.tools.push_back(includedTool(name, version));
        if (missing) {
            tools.installCommand = "xcode-select --install";
            tools.instructions = "The compiler comes with Apple's Command Line Tools.";
            tools.install = commandLineToolsInstall();
        }
    } else {
        add("C++ compiler", "Compiles the game", "17.0.0");
        add("CMake", "Configures the build", missing ? nullptr : "3.31.6");
        add("Ninja", "Runs the build", missing ? nullptr : "1.12.1");
        add("Python", "Translates the game code", "3.13.1");
        add("pkg-config", "Finds SDL3 and FFmpeg", "2.5.1");
        add("SDL3", "Window, graphics, sound and controllers", missing ? nullptr : "3.4.16");
        add("FFmpeg", "Plays the movies; without it they show garbage", "62.11.100", true);
        add("LLVM", "Archives the compiled game faster", "21.1.0", true);
        if (missing) {
            tools.installCommand = "brew install cmake ninja pkgconf sdl3 ffmpeg llvm python";
            tools.instructions = "Homebrew can install the rest.";
            tools.install = InstallAction{"Install with Homebrew", "Homebrew installs them; it takes a while.", {}};
        }
    }
    {
        std::lock_guard lock(m_toolsMutex);
        m_tools = tools;
    }
    m_previewStages = {};
    m_previewError.clear();
    m_previewLog.clear();
    m_previewHdArt = {};
    m_previewHdMovies = {};
    m_previewMovieFolder = {};
    m_previewMoviesProblem.clear();
    m_previewMoviesDir.clear();
    m_moviesState = ui::MoviesState{};
    m_logText.clear();
    m_logTextVersion = UINT64_MAX;
    m_revealLog = true;
    const auto done = [&](Stage stage, double seconds, const char *detail) {
        StageState &state = m_previewStages[static_cast<size_t>(stage)];
        state.status = StageState::Status::Done;
        state.progress = 1.0;
        state.seconds = seconds;
        state.detail = detail;
    };
    switch (preview) {
    case Preview::DiscEmpty:
        m_disc.reset();
        m_page = Page::Disc;
        break;
    case Preview::DiscReady: m_page = Page::Disc; break;
    case Preview::ToolsReady:
    case Preview::ToolsMissing: m_page = Page::Tools; break;
    case Preview::Setup: m_page = Page::Setup; break;
    case Preview::Picture: m_page = Page::Picture; break;
    case Preview::Building:
    case Preview::BuildFailed: {
        m_page = Page::Build;
        m_showLog = true;
        // A real first build on an M1 Pro at 10 jobs, 4 minutes into compiling.
        done(Stage::CheckDisc, 24.0, "4.18 GB checked");
        done(Stage::ExtractDisc, 4.0, "4.18 GB copied");
        done(Stage::UnpackSource, 3.0, "Version 2363922");
        done(Stage::BuildRecompiler, 21.0, "123 of 123");
        done(Stage::TranslateGame, 5.0, "12,442 files");
        done(Stage::ConfigureGame, 36.0, "Ready");
        StageState &compile = m_previewStages[static_cast<size_t>(Stage::CompileGame)];
        compile.status = preview == Preview::Building ? StageState::Status::Running : StageState::Status::Failed;
        compile.progress = 0.47;
        compile.detail = "6,647 of 14,249";
        compile.seconds = 222.0;
        compile.remaining = preview == Preview::Building ? 214.0 : -1.0;
        const std::string object = "Building CXX object src/runtime/CMakeFiles/dq8_generated.dir/__/__/build/generated/"
                                   "SLUS_212.07/";
        m_previewLog = {"[6644/14249] " + object + "FUN_00255fe0_0x255fe0.cpp.o",
                        "[6645/14249] " + object + "FUN_00256050_0x256050.cpp.o",
                        "[6646/14249] " + object + "FUN_00255b70_0x255b70.cpp.o",
                        "[6647/14249] " + object + "FUN_00256090_0x256090.cpp.o"};
        if (preview == Preview::BuildFailed) {
            m_previewLog.push_back("clang++: error: unable to execute command: Killed");
            m_previewLog.push_back("ninja: build stopped: subcommand failed.");
            m_previewError = "Compile the game failed; the log shows why. Running out of memory is the usual cause: "
                             "lower the compile jobs on the Game folder page and try again.";
        }
        break;
    }
    case Preview::HdArtIdle:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        break;
    case Preview::HdArtBuilding:
    case Preview::HdArtInterrupted:
    case Preview::HdArtNotResponding: {
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewHdArt.state = hdart::State::Running;
        m_previewHdArt.interrupted = preview != Preview::HdArtBuilding;
        m_previewHdArt.alive = preview == Preview::HdArtNotResponding;
        m_previewHdArt.percent = 42;
        m_previewHdArt.detail = "17/40";
        m_previewHdArt.stage = "Upscaling images";
        m_previewHdArt.stageIndex = 2;
        m_previewHdArt.stageCount = 4;
        m_previewHdArt.hasEta = true;
        m_previewHdArt.etaMs = 180000;
        m_previewHdArt.elapsedMs = 95000;
        break;
    }
    case Preview::HdArtFailed:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewHdArt.state = hdart::State::Error;
        m_previewHdArt.error = "The generator stopped with code 1. See gerador.log.";
        break;
    case Preview::HdArtReady:
    case Preview::HdArtOutdated:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewHdArt.state = hdart::State::Done;
        m_previewHdArt.percent = 100;
        m_previewHdArt.elapsedMs = 412000;
        m_previewHdArt.outdated = preview == Preview::HdArtOutdated;
        break;
    case Preview::HdArtIncomplete:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewHdArt.state = hdart::State::Done;
        m_previewHdArt.percent = 100;
        m_previewHdArt.elapsedMs = 412000;
        m_previewHdArt.failed = 3;
        break;
    case Preview::HdArtImport:
    case Preview::HdArtImportReplace:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewHdArt.state = hdart::State::Done;
        m_previewHdArt.percent = 100;
        m_previewHdArt.elapsedMs = 412000;
        // An import waiting for the player: the pack's older recipe is said, or the replace choice shown.
        m_packPhase = PackPhase::Confirming;
        m_packMode = preview == Preview::HdArtImportReplace ? PackImportMode::ReplaceAll : PackImportMode::AddMissing;
        m_packExamined.images = 832;
        m_packExamined.recipe = 1;
        m_packExamined.recipeState = preview == Preview::HdArtImport ? "older" : "current";
        m_packExamined.added = 120;
        m_packExamined.same = 700;
        m_packExamined.different = 12;
        break;
    case Preview::HdArtExport:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewHdArt.state = hdart::State::Done;
        m_previewHdArt.percent = 100;
        m_previewHdArt.elapsedMs = 412000;
        m_packPhase = PackPhase::ConfirmingExport;
        break;
    case Preview::HdArtPublishing:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewHdArt.state = hdart::State::Done;
        m_previewHdArt.percent = 100;
        m_previewHdArt.elapsedMs = 412000;
        // Past stage=publish: the page says it is publishing and offers no Cancel.
        m_packPhase = PackPhase::Importing;
        m_previewPack.running = true;
        m_previewPack.report.publishing = true;
        m_previewPack.report.done = 832;
        m_previewPack.report.total = 832;
        break;
    case Preview::HdArtNoUpscaler:
        m_page = Page::HdArt;
        m_previewHdArt = {};
        m_previewNoGenerator = true;
        break;
    case Preview::HdMoviesChoose:
    case Preview::HdMoviesUnavailable:
    case Preview::HdMoviesRunning:
    case Preview::HdMoviesHung:
    case Preview::HdMoviesStopped:
    case Preview::HdMoviesStoppedDisk:
    case Preview::HdMoviesFailed:
    case Preview::HdMoviesReady:
        // A 4:3 game, so the shape the page offers is 4:3; the drive named is the one the stopped-for-disk text shows.
        m_page = Page::HdMovies;
        m_gameSettings.display.aspect = gfx::SdlGpuAspect::Standard;
        m_gameSettings.gameScreenSize = 0;
        m_previewMoviesDir = "F:\\Games\\DQ8Recomp\\mods\\movies";
        movieFixture(preview, m_previewHdMovies, m_previewMovieFolder, m_previewMoviesProblem);
        break;
    case Preview::Play:
        m_page = Page::Play;
        for (size_t i = 0; i < kStageCount; ++i)
            m_previewStages[i].status = StageState::Status::Done;
        break;
    case Preview::Count: break;
    }
}

void LauncherApp::drawBackground() {
    ImDrawList *list = ImGui::GetBackgroundDrawList();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    list->AddRectFilledMultiColor(ImVec2(0, 0), size, IM_COL32(10, 14, 44, 255), IM_COL32(18, 26, 74, 255),
                                  IM_COL32(32, 22, 58, 255), IM_COL32(8, 10, 30, 255));
    // A few slow stars, as the game's own menus sit over a night sky.
    for (int i = 0; i < 70; ++i) {
        const float x = std::fmod(static_cast<float>(i) * 197.31f, 1.0f * size.x);
        const float y = std::fmod(static_cast<float>(i * i) * 61.7f + static_cast<float>(i) * 13.0f, size.y * 0.75f);
        const float twinkle = 0.45f + 0.55f * std::sin(static_cast<float>(m_time) * (0.6f + (i % 7) * 0.13f) + i);
        list->AddCircleFilled(ImVec2(x, y), 0.6f + (i % 3) * 0.5f,
                              IM_COL32(255, 255, 255, static_cast<int>(40 + 90 * twinkle * twinkle)));
    }
    list->AddRectFilledMultiColor(ImVec2(0, size.y * 0.72f), size, IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0),
                                  IM_COL32(244, 203, 82, 26), IM_COL32(244, 203, 82, 26));
}

void LauncherApp::update(double time) {
    m_time = time;
    // An installer finished, wherever the player is meanwhile.
    if (m_install->finished.exchange(false)) {
        m_waitingForInstaller = m_install->openedInstaller.load();
        m_lastInstallCheck = m_time;
        checkToolsAsync();
    }
    if (m_waitingForInstaller && !m_checkingTools.load() && m_time - m_lastInstallCheck > 5.0) {
        bool compiler = false;
        {
            std::lock_guard lock(m_toolsMutex);
            compiler = m_tools && !m_tools->tools.empty() && m_tools->tools.front().usable();
        }
        m_waitingForInstaller = !compiler;
        m_lastInstallCheck = m_time;
        if (m_waitingForInstaller)
            checkToolsAsync();
    }
    std::optional<std::string> pickedDisc, pickedWorkspace, pickedPack, pickedPackSave;
    {
        std::lock_guard lock(m_picks->mutex);
        pickedDisc = std::exchange(m_picks->disc, std::nullopt);
        pickedWorkspace = std::exchange(m_picks->workspace, std::nullopt);
        pickedPack = std::exchange(m_picks->pack, std::nullopt);
        pickedPackSave = std::exchange(m_picks->packSave, std::nullopt);
    }
    if (pickedDisc)
        setDisc(*pickedDisc);
    if (pickedWorkspace)
        setWorkspace(*pickedWorkspace);
    // A pack the player picked is examined first; its import waits for the player's choice.
    if (pickedPack && m_live && m_persist && m_packPhase == PackPhase::Idle) {
        m_packExamined = {};
        startPack(PackAction::Examine, utf8Path(*pickedPack), m_packMode, PackPhase::Examining);
    }
    if (pickedPackSave && m_live && m_persist &&
        (m_packPhase == PackPhase::Idle || m_packPhase == PackPhase::ConfirmingExport)) {
        std::filesystem::path zip = utf8Path(*pickedPackSave);
        std::string extension = pathUtf8(zip.extension());
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const bool added = extension != ".zip";
        if (added)
            zip += ".zip";
        std::error_code ec;
        if (added && std::filesystem::exists(zip, ec)) {
            // The dialog asked about the name typed, not about this one: nothing is replaced without asking.
            m_packZip = zip;
            m_packPhase = PackPhase::ConfirmingExport;
            m_packNote = pathUtf8(zip.filename()) +
                         " already exists. Choose it again to replace it, or type another name.";
            m_packNoteWarn = true;
        } else {
            startPack(PackAction::Export, zip, m_packMode, PackPhase::Exporting);
        }
    }
    pollPack();
    if (m_toolsCopy.finished.exchange(false))
        refreshHdArtTools();
    // A finished build the window finds as it opens, or in a new workspace, drops what a build need not keep. A build
    // that ends clears its own files, so it is not asked again here.
    if (m_live && m_buildClearDue && !m_pipeline.running())
        startBuildClear();
    // A finished build moves on to Play by itself; a failed one shows its log,
    // with what it takes to report it. That happens once, when the build ends.
    if (m_live) {
        const bool running = m_pipeline.running();
        if (m_buildWasRunning && !running) {
            // The build writes the HD art locator, which the job reads only when it is made: it is made again.
            refreshHdArtTools();
            if (!m_pipeline.succeeded()) {
                m_showLog = m_revealLog = true;
            } else if (m_page == Page::Build) {
                m_page = Page::Play;
            }
        }
        m_buildWasRunning = running;
    }
    // The Picture, HD art and HD movies pages read the game's settings again when they open: the game's menu (F1)
    // may have changed them, and the overlay writes the Screen Size the HD movies page follows.
    const bool pageOpened = m_page != m_lastPage;
    if (m_live && pageOpened && (m_page == Page::Picture || m_page == Page::HdArt || m_page == Page::HdMovies))
        readGameSettings();
    // A page opened starts at its top: the page body would keep the scroll of the page before.
    if (m_page != m_lastPage) {
        m_scrollPageTop = true;
        // A pack question or run left waiting is scrolled to again.
        m_packPhaseShown = PackPhase::Idle;
        m_packScrollFrames = 0;
    }
    m_lastPage = m_page;
    // The texture folder's HD art job is watched on every frame, whatever page is open: the sidebar's
    // check mark and Play depend on it. Nothing is read from disk unless the folder changed.
    if (m_live && m_persist) {
        m_hdArt->watchPackage(pathUtf8(hdArtPackage()));
        m_hdMovies->watchPackage(pathUtf8(hdMoviesFolder()));
    }
    // The HD art folder's counts are read here, outside the drawing, whatever page is open.
    refreshHdArtCount();
    refreshHdMovies(pageOpened && m_page == Page::HdMovies);
}

void LauncherApp::draw() {
    update(ImGui::GetTime());

    drawBackground();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float margin = em(1.4f);
    const ImVec2 min(margin, margin), max(display.x - margin, display.y - margin);
    ImDrawList *back = ImGui::GetBackgroundDrawList();
    ui::drawShadow(back, min, max, em(0.8f));
    back->AddRectFilled(min, max, palette::kWindow, em(0.8f));
    ui::drawFrame(back, min, max, em(0.8f));

    ImGui::SetNextWindowPos(ImVec2(min.x + em(1.2f), min.y + em(1.0f)));
    ImGui::SetNextWindowSize(ImVec2(max.x - min.x - em(2.4f), max.y - min.y - em(2.0f)));
    ImGui::Begin("##launcher", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus);

    // Header: the crown, the name and what it is for.
    ui::icon(Icon::Crown, em(2.2f), palette::kGold);
    ImGui::SameLine(0.0f, em(0.7f));
    ImGui::BeginGroup();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.5f);
    ImGui::TextUnformatted("DQ8Recomp");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kTextMuted));
    ImGui::TextUnformatted("Play Dragon Quest VIII natively, from your own disc");
    ImGui::PopStyleColor();
    ImGui::EndGroup();
    ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0.0f, em(0.4f)));

    const float sidebar = em(13.5f);
    const float bodyHeight = ImGui::GetContentRegionAvail().y;
    ImGui::BeginChild("##sidebar", ImVec2(sidebar, bodyHeight), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    drawSidebar(sidebar);
    ImGui::EndChild();
    ImGui::SameLine(0.0f, em(1.2f));
    {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(ImVec2(at.x - em(0.6f), at.y), ImVec2(at.x - em(0.6f), at.y + bodyHeight),
                                            palette::kBorderInner, 1.0f);
    }
    ImGui::BeginChild("##page", ImVec2(0.0f, bodyHeight), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    if (m_scrollPageTop) {
        ImGui::SetNextWindowScroll(ImVec2(-1.0f, 0.0f));
        m_scrollPageTop = false;
    }
    ImGui::BeginChild("##page-body", ImVec2(0.0f, ImGui::GetContentRegionAvail().y - em(3.2f)), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground);
    switch (m_page) {
    case Page::Disc: drawDiscPage(); break;
    case Page::Tools: drawToolsPage(); break;
    case Page::Setup: drawSetupPage(); break;
    case Page::Build: drawBuildPage(); break;
    case Page::Picture: drawPicturePage(); break;
    case Page::HdArt: drawHdArtPage(); break;
    case Page::HdMovies: drawHdMoviesPage(); break;
    case Page::Play: drawPlayPage(); break;
    case Page::Count: break;
    }
    ImGui::EndChild();
    drawFooter();
    ImGui::EndChild();
    ImGui::End();
}

void LauncherApp::drawSidebar(float width) {
    (void)width;
    for (int index = 0; index < static_cast<int>(Page::Count); ++index) {
        const auto page = static_cast<Page>(index);
        for (const SidebarGroup &group : kSidebarGroups) {
            if (group.first == page)
                groupTitle(group.title);
        }
        const bool reachable = pageReachable(page);
        ImGui::BeginDisabled(!reachable);
        const ImVec2 top = ImGui::GetCursorScreenPos();
        const float rowWidth = ImGui::GetContentRegionAvail().x;
        // The two HD jobs show their percentage while they are made, and their check mark is drawn by the item.
        const bool hdJob = page == Page::HdArt || page == Page::HdMovies;
        int jobPercent = -1;
        if (page == Page::HdArt && hdArtBusy())
            jobPercent = hdArtShown().percent;
        else if (page == Page::HdMovies && hdMoviesBusy())
            jobPercent = hdMoviesShown().percent;
        const std::string percent = jobPercent >= 0 ? std::to_string(jobPercent) + "%" : std::string();
        if (ui::navItem(kPageNames[index], kPageIcons[index], m_page == page, percent.empty() ? nullptr : percent.c_str(),
                        hdJob && reachable && pageDone(page)))
            goTo(page);
        ImGui::EndDisabled();
        // Game folder and Picture have nothing to finish, so they never show a check mark.
        if (reachable && pageDone(page) && !hdJob && page != Page::Play && page != Page::Setup &&
            page != Page::Picture) {
            const float h = em(2.3f);
            ui::drawIcon(ImGui::GetWindowDrawList(), Icon::Check, ImVec2(top.x + rowWidth - em(1.1f), top.y + h * 0.5f),
                         em(1.0f), palette::kGood);
        }
    }
    ImGui::Dummy(ImVec2(0.0f, em(0.4f)));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kTextMuted));
    ImGui::TextUnformatted("Your disc and your saves stay on this computer. Nothing from the game is "
                           "downloaded or shared.");
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
}

void LauncherApp::drawFooter() {
    ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
    const ImVec2 row = ImGui::GetCursorPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const int index = static_cast<int>(m_page);
    if (index > 0 && !(m_live && m_pipeline.running())) {
        if (ui::iconButton("Back", Icon::Reset))
            m_page = static_cast<Page>(index - 1);
    }

    // The page's own actions, at the right end, always in view.
    struct Action {
        const char *label;
        Icon icon;
        bool primary, enabled;
        int id;
    };
    std::vector<Action> actions;
    if (m_page == Page::Build) {
        const auto stages = m_live ? m_pipeline.stages() : m_previewStages;
        const bool running = std::any_of(stages.begin(), stages.end(), [](const StageState &stage) {
            return stage.status == StageState::Status::Running;
        });
        const bool started = std::any_of(stages.begin(), stages.end(), [](const StageState &stage) {
            return stage.status != StageState::Status::Waiting;
        });
        actions.push_back({m_showLog ? "Hide details" : "Show details", Icon::Chart, false, true, 0});
        if (running)
            actions.push_back({"Cancel", Icon::Close, false, true, 1});
        else
            actions.push_back({started ? "Build again" : "Start building", Icon::Gear, true,
                               !m_toolsCopy.running && buildClash().empty(), 2});
    } else if (m_page == Page::HdArt) {
        // Optional: Play is open whether or not the art is made.
        const bool made = pageDone(Page::HdArt);
        actions.push_back({made ? "Continue" : "Skip", Icon::Play, made, pageReachable(Page::Play), 3});
    } else if (m_page == Page::HdMovies) {
        // Optional, as HD art: Play is open whether or not the movies are made. Skip while the choice is open.
        const bool choosing = m_moviesState.choosing || moviesView() == hdmovies::View::Choose;
        actions.push_back({choosing ? "Skip" : "Continue", Icon::Play, pageDone(Page::HdMovies),
                           pageReachable(Page::Play), 3});
    } else if (m_page != Page::Play) {
        const auto next = static_cast<Page>(index + 1);
        actions.push_back({"Continue", Icon::Play, true, pageDone(m_page) && pageReachable(next), 3});
    }
    float total = 0.0f;
    for (const Action &action : actions)
        total += buttonWidth(action.label) + em(0.6f);
    ImGui::SetCursorPos(ImVec2(row.x + width - total + em(0.6f), row.y));
    for (const Action &action : actions) {
        ImGui::BeginDisabled(!action.enabled);
        const bool pressed = ui::iconButton(action.label, action.icon, action.primary);
        ImGui::EndDisabled();
        ImGui::SameLine(0.0f, em(0.6f));
        if (!pressed)
            continue;
        switch (action.id) {
        case 0: m_showLog = m_revealLog = !m_showLog; break;
        case 1:
            if (m_live)
                m_pipeline.cancel();
            break;
        case 2: startBuild(); break;
        case 3: goTo(static_cast<Page>(index + 1)); break;
        default: break;
        }
    }
    ImGui::NewLine();
}

void LauncherApp::drawDiscPage() {
    title("Your disc",
          "DQ8Recomp turns your own copy of Dragon Quest VIII into a game that runs natively on this "
          "computer. It needs a disc image (.iso) of the North American release, SLUS-21207. Nothing from "
          "the game comes with DQ8Recomp.");
    ImDrawList *list = ImGui::GetWindowDrawList();
    const bool ready = m_disc && m_disc->supported;
    if (!ready) {
        const ImVec2 min = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float height = em(12.5f);
        const ImVec2 max(min.x + width, min.y + height);
        const bool hot = m_dragging || ImGui::IsMouseHoveringRect(min, max);
        list->AddRectFilled(min, max, hot ? ui::withAlpha(palette::kGold, 0.10f) : palette::kFill, em(0.8f));
        dashedRect(list, ImVec2(min.x + 2, min.y + 2), ImVec2(max.x - 2, max.y - 2),
                   hot ? palette::kGold : ui::withAlpha(palette::kTextMuted, 0.7f), em(0.6f),
                   static_cast<float>(m_time) * (hot ? 24.0f : 8.0f), 2.0f);
        const ImVec2 center(min.x + width * 0.5f, min.y + em(3.8f));
        ui::drawIcon(list, Icon::Disc, center, em(4.0f), hot ? palette::kGold : palette::kText);
        const char *line = m_dragging ? "Drop it here" : "Drop your disc image here";
        // Rows in the page's own ems, before the larger font changes what em() means.
        const float lineY = min.y + em(6.3f), alternativeY = min.y + em(8.0f), buttonY = min.y + em(9.6f);
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f);
        const ImVec2 lineSize = ImGui::CalcTextSize(line);
        list->AddText(ImVec2(center.x - lineSize.x * 0.5f, lineY), palette::kText, line);
        ImGui::PopFont();
        const char *alternative = "or choose it from a folder";
        const ImVec2 alternativeSize = ImGui::CalcTextSize(alternative);
        list->AddText(ImVec2(center.x - alternativeSize.x * 0.5f, alternativeY), palette::kTextMuted, alternative);
        ImGui::SetCursorScreenPos(ImVec2(center.x - buttonWidth("Browse...") * 0.5f, buttonY));
        if (ui::iconButton("Browse...", Icon::Folder, !m_dragging)) {
            SDL_ShowOpenFileDialog(onDiscPicked, new std::shared_ptr<DialogPicks>(m_picks), m_window, kDiscFilters, 2,
                                   nullptr, false);
        }
        ImGui::SetCursorScreenPos(ImVec2(min.x, max.y + em(0.8f)));
        // An item, so the zone counts toward the page's size.
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        if (m_disc && !m_disc->error.empty()) {
            ui::icon(Icon::Warning, em(1.2f), palette::kBad);
            ImGui::SameLine(0.0f, em(0.5f));
            wrapped(palette::kBad, m_disc->error);
        }
        return;
    }

    // The recognised disc, as a card.
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = em(9.6f);
    const ImVec2 max(min.x + width, min.y + height);
    list->AddRectFilled(min, max, palette::kFillStrong, em(0.8f));
    list->AddRect(min, max, ui::withAlpha(palette::kGold, 0.85f), em(0.8f), 1.5f);
    ui::drawIcon(list, Icon::Disc, ImVec2(min.x + em(3.2f), min.y + height * 0.5f), em(4.2f), palette::kGold);
    ImGui::SetCursorScreenPos(ImVec2(min.x + em(6.4f), min.y + em(1.0f)));
    ImGui::BeginGroup();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
    ImGui::TextUnformatted("Dragon Quest VIII: Journey of the Cursed King");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kTextMuted));
    ImGui::Text("North American release  %s  %s", m_disc->executable.c_str(), humanSize(m_disc->size).c_str());
    ImGui::PushTextWrapPos(max.x - em(1.0f));
    ImGui::TextUnformatted(m_config.disc.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
    ui::icon(Icon::Check, em(1.1f), palette::kGood);
    ImGui::SameLine(0.0f, em(0.4f));
    ImGui::TextColored(color(palette::kGood), "Recognised. Every byte is checked when the build starts.");
    ImGui::EndGroup();
    ImGui::SetCursorScreenPos(ImVec2(min.x, max.y + em(1.0f)));
    if (ui::iconButton("Choose another disc...", Icon::Folder))
        SDL_ShowOpenFileDialog(onDiscPicked, new std::shared_ptr<DialogPicks>(m_picks), m_window, kDiscFilters, 2,
                               nullptr, false);
}

void LauncherApp::drawToolsPage() {
    title("Tools", m_payload ? "DQ8Recomp brings the tools it builds with. Only the C++ compiler comes from your "
                               "system, and the launcher can install it."
                             : "Building the game takes a few free developer tools. The launcher looks for them "
                               "and can install what is missing.");
    std::optional<ToolReport> report;
    {
        std::lock_guard lock(m_toolsMutex);
        report = m_tools;
    }
    ImDrawList *list = ImGui::GetWindowDrawList();
    if (!report || m_checkingTools.load()) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        spinner(list, ImVec2(at.x + em(0.7f), at.y + em(0.7f)), em(0.55f), m_time, palette::kGold);
        ImGui::Dummy(ImVec2(em(1.6f), em(1.4f)));
        ImGui::SameLine();
        ImGui::TextUnformatted("Looking for the tools...");
        if (!report)
            return;
        ImGui::Dummy(ImVec2(0.0f, em(0.4f)));
    }
    // The verdict comes first, with what to do when something is missing; the
    // list follows.
    if (report->ready()) {
        ui::icon(Icon::Check, em(1.1f), palette::kGood);
        ImGui::SameLine(0.0f, em(0.4f));
        ImGui::TextColored(color(palette::kGood), "Everything the build needs is here.");
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
    } else {
        if (!report->instructions.empty())
            wrapped(palette::kText, report->instructions);
        const bool installing = m_install->running.load();
        // Under RecompLauncher the launcher installs nothing: its explanation and
        // button go, the instructions and the command stay.
        const bool offerInstall = report->install && !m_recompLauncher;
        if (offerInstall) {
            wrapped(palette::kTextMuted, report->install->explanation);
            ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
            ImGui::BeginDisabled(installing || m_waitingForInstaller || !m_live);
            if (ui::iconButton(report->install->label.c_str(), Icon::Wrench, true))
                runInstall(*report->install);
            ImGui::EndDisabled();
        }
        if (installing || m_waitingForInstaller) {
            std::string line;
            {
                std::lock_guard lock(m_install->mutex);
                line = m_install->line;
            }
            const ImVec2 at = ImGui::GetCursorScreenPos();
            spinner(list, ImVec2(at.x + em(0.7f), at.y + em(0.7f)), em(0.55f), m_time, palette::kGold);
            ImGui::Dummy(ImVec2(em(1.6f), em(1.4f)));
            ImGui::SameLine();
            ImGui::TextUnformatted(installing ? (line.empty() ? "Installing..." : line.c_str())
                                              : "Waiting for Apple's installer to finish...");
        }
        std::string installError;
        {
            std::lock_guard lock(m_install->mutex);
            installError = m_install->error;
        }
        if (!installError.empty())
            wrapped(palette::kBad, installError);
        if (!report->installCommand.empty()) {
            ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
            if (offerInstall)
                wrapped(palette::kTextMuted, "Or yourself, in a terminal:");
            commandWell(report->installCommand, m_copiedAt, m_time);
        }
        ImGui::BeginDisabled(m_checkingTools.load() || installing || !m_live);
        if (ui::iconButton("Check again", Icon::Reset))
            checkToolsAsync();
        ImGui::EndDisabled();
        ImGui::Dummy(ImVec2(0.0f, em(0.5f)));
    }
    if (ImGui::BeginTable("##tools", 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("##state", ImGuiTableColumnFlags_WidthFixed, em(2.0f));
        ImGui::TableSetupColumn("##what", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##version", ImGuiTableColumnFlags_WidthFixed, em(9.0f));
        const float row = em(1.9f);
        const float padding = ImGui::GetStyle().CellPadding.y;
        for (const ToolCheck &tool : report->tools) {
            // One line a tool, so the list fits without scrolling; a problem
            // gets a second, wrapped line.
            const bool oneLine = tool.problem.empty();
            const float lift = oneLine ? std::max(0.0f, (row - ImGui::GetTextLineHeight()) * 0.5f - padding) : 0.0f;
            ImGui::TableNextRow(ImGuiTableRowFlags_None, row);
            ImGui::TableNextColumn();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const ImVec2 center(at.x + em(0.9f), oneLine ? at.y - padding + row * 0.5f : at.y + em(1.05f));
            if (tool.usable())
                stageIcon(list, center, em(1.2f), StageState::Status::Done, m_time);
            else if (tool.optional)
                ui::drawIcon(list, Icon::Warning, center, em(1.1f), palette::kWarn);
            else
                stageIcon(list, center, em(1.2f), StageState::Status::Failed, m_time);
            ImGui::TableNextColumn();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + lift);
            ImGui::TextUnformatted(tool.name.c_str());
            ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kTextMuted));
            if (oneLine) {
                ImGui::SameLine(0.0f, em(0.7f));
                ImGui::TextUnformatted(tool.purpose.c_str());
            } else {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(tool.problem.c_str());
                ImGui::PopTextWrapPos();
            }
            ImGui::PopStyleColor();
            ImGui::TableNextColumn();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + lift);
            if (tool.included) {
                ImGui::TextUnformatted(tool.version.c_str());
                ImGui::SameLine(0.0f, em(0.4f));
                ImGui::TextColored(color(palette::kTextMuted), "included");
            } else if (tool.found)
                ImGui::TextColored(color(tool.problem.empty() ? palette::kText : palette::kWarn), "%s",
                                   tool.version.c_str());
            else
                ImGui::TextColored(color(tool.optional ? palette::kWarn : palette::kBad), "Not found");
        }
        ImGui::EndTable();
    }
}

void LauncherApp::drawSetupPage() {
    title("Game folder", "Where the game files are kept, and how many compile jobs the build may use. "
                         "The folder stays put while a build, HD art job or pack import or export runs.");
    ui::sectionHeader("Files");
    if (ui::beginSettings("files")) {
        ui::settingRow("Game files", "The disc's files are copied here; your saves live with them.");
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(pathUtf8(extractedDisc(utf8Path(m_config.workspace))).c_str());
        ImGui::PopTextWrapPos();
        // The HD art job, the HD movies job and a pack import or export work in this folder, so it does not change
        // meanwhile.
        const bool packOpen = m_packPhase != PackPhase::Idle;
        ImGui::BeginDisabled(m_pipeline.running() || m_toolsCopy.running || !m_live || hdArtBusy() || hdMoviesBusy() ||
                             packOpen || m_dataManaged);
        if (ui::iconButton("Change...", Icon::Folder))
            SDL_ShowOpenFolderDialog(onWorkspacePicked, new std::shared_ptr<DialogPicks>(m_picks), m_window,
                                     m_config.workspace.c_str(), false);
        ImGui::EndDisabled();
        if (m_dataManaged) {
            ImGui::SameLine(0.0f, em(0.6f));
            ImGui::TextColored(color(palette::kTextMuted), "Managed by RecompLauncher");
        } else if (packOpen) {
            wrapped(palette::kTextMuted, "Finish the pack on the HD art page first.");
        }
        ui::endSettings();
    }
    ui::sectionHeader("Build");
    if (ui::beginSettings("build")) {
        ui::settingRow("Compile jobs", "More build faster but take more memory. The first build takes about 10 "
                                       "minutes with 10 jobs on a recent computer, and building again after an "
                                       "update takes about as long.");
        const int cores = std::max(1, SDL_GetNumLogicalCPUCores());
        int jobs = std::clamp(m_config.jobs, 1, cores);
        if (ImGui::SliderInt("##jobs", &jobs, 1, cores)) {
            m_config.jobs = jobs;
            if (m_live && m_persist)
                saveConfig(m_config);
        }
        ui::endSettings();
    }
}

void LauncherApp::drawPicturePage() {
    title("Picture", "Nothing here is final: you can change any of these at any time, here or in the game's "
                     "menu (press F1 while playing).");
    bool changed = false;
    ui::sectionHeader("Screen");
    if (ui::beginSettings("screen")) {
        // Above 1x and at 16:9 the game is not at its best yet: worth trying,
        // and easy to take back.
        const auto experimentalNote = [] {
            ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.84f);
            wrapped(palette::kWarn, "Experimental for now: the game may run slower or look wrong in places. "
                                     "You can switch back at any time.");
            ImGui::PopFont();
        };
        ui::settingRow("Window");
        static const char *const modes[] = {"Windowed", "Fullscreen"};
        int mode = m_gameSettings.fullscreen ? 1 : 0;
        if (ui::segmented("mode", &mode, modes, 2)) {
            m_gameSettings.fullscreen = mode == 1;
            changed = true;
        }
        ui::settingRow("Aspect ratio", "Auto follows the game's own Screen Size option. 16:9 is experimental.",
                       "Experimental");
        static const char *const aspects[] = {"Auto", "4:3", "16:9"};
        int aspect = std::min(static_cast<int>(m_gameSettings.display.aspect), 2);
        if (ui::segmented("aspect", &aspect, aspects, 3)) {
            m_gameSettings.display.aspect = static_cast<gfx::SdlGpuAspect>(aspect);
            changed = true;
        }
        if (m_gameSettings.display.aspect == gfx::SdlGpuAspect::Wide)
            experimentalNote();
        ui::settingRow("Internal resolution", "A multiple of the PS2's own resolution. Above 1x is experimental.",
                       "Experimental");
        // The same labels as the in-game picker (src/ui/ui_pages.cpp).
        static constexpr const char *kTimes = "\xC3\x97"; // U+00D7, spelled out for compilers without /utf-8
        const uint32_t current = std::clamp(m_gameSettings.resolutionScale, 1u, 8u);
        char preview[96];
        std::snprintf(preview, sizeof(preview), "%u%s   %u %s %u", current, kTimes, 512u * current, kTimes,
                      448u * current);
        if (ImGui::BeginCombo("##scale", preview)) {
            for (uint32_t scale = 1u; scale <= 8u; ++scale) {
                char item[64];
                std::snprintf(item, sizeof(item), "%u%s   %u %s %u%s", scale, kTimes, 512u * scale, kTimes,
                              448u * scale, scale == 1u ? "   (PS2)" : "");
                if (ImGui::Selectable(item, scale == current) && scale != m_gameSettings.resolutionScale) {
                    m_gameSettings.resolutionScale = scale;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        if (current > 1u)
            experimentalNote();
        ui::endSettings();
    }
    if (changed)
        writeGameSettings();
}

void LauncherApp::drawBuildPage() {
    title("Build", "Everything happens on this computer. You can keep using it meanwhile; closing the launcher "
                   "stops the build.");
    const auto stages = m_live ? m_pipeline.stages() : m_previewStages;
    const bool running = m_live ? m_pipeline.running()
                                : std::any_of(stages.begin(), stages.end(), [](const StageState &stage) {
                                      return stage.status == StageState::Status::Running;
                                  });
    const std::string error = m_live ? m_pipeline.error() : m_previewError;

    // A running step's time so far; previews carry it in `seconds`.
    const auto elapsed = [](const StageState &stage) {
        if (stage.status != StageState::Status::Running || stage.startedMs == 0u)
            return stage.seconds;
        return static_cast<double>(SDL_GetTicks() - stage.startedMs) / 1000.0;
    };
    // The whole build, weighted by how long each step usually takes.
    const double overall = overallProgress(stages);
    double remaining = -1.0, spent = 0.0;
    for (size_t i = 0; i < kStageCount; ++i) {
        const StageState &stage = stages[i];
        if (stage.status == StageState::Status::Running && stage.remaining >= 0.0)
            remaining = stage.remaining;
        spent += elapsed(stage);
    }
    const bool started = std::any_of(stages.begin(), stages.end(), [](const StageState &stage) {
        return stage.status != StageState::Status::Waiting;
    });
    if (const std::string clash = buildClash(); !running && !clash.empty()) {
        ui::icon(Icon::Warning, em(1.2f), palette::kWarn);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kWarn, clash);
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
    }
    if (started) {
        char line[96];
        std::snprintf(line, sizeof(line), "%.0f%%", overall * 100.0);
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
        ImGui::TextUnformatted(line);
        ImGui::PopFont();
        if (running && (remaining >= 0.0 || spent >= 60.0)) {
            ImGui::SameLine(0.0f, em(0.8f));
            ImGui::AlignTextToFramePadding();
            // No guess while the large files are compiling: a count of files
            // says nothing about them.
            if (remaining >= 0.0)
                ImGui::TextColored(color(palette::kTextMuted), "about %s left", duration(remaining).c_str());
            else
                ImGui::TextColored(color(palette::kTextMuted), "%s so far", duration(spent).c_str());
        }
        progressBar(overall, em(0.7f), m_time);
        ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
    }

    // One line a step: its state, its name, and what it is doing or took.
    ImDrawList *list = ImGui::GetWindowDrawList();
    for (size_t i = 0; i < kStageCount; ++i) {
        const StageState &stage = stages[i];
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float right = at.x + ImGui::GetContentRegionAvail().x;
        const float line = ImGui::GetTextLineHeight();
        stageIcon(list, ImVec2(at.x + em(0.65f), at.y + line * 0.5f), em(1.15f), stage.status, m_time);
        ImGui::SetCursorScreenPos(ImVec2(at.x + em(1.8f), at.y));
        const ImU32 tint = stage.status == StageState::Status::Waiting ? palette::kTextMuted : palette::kText;
        ImGui::TextColored(color(tint), "%s", stageTitle(static_cast<Stage>(i)));
        std::string detail = stage.detail;
        if (stage.status == StageState::Status::Running && stage.remaining >= 0.0)
            detail += (detail.empty() ? "" : "  ") + std::string("about ") + duration(stage.remaining) + " left";
        else if (stage.status == StageState::Status::Running && elapsed(stage) >= 60.0)
            detail += (detail.empty() ? "" : "  ") + duration(elapsed(stage)) + " so far";
        else if (stage.status != StageState::Status::Running && stage.seconds >= 1.0)
            detail += (detail.empty() ? "" : "  ") + duration(stage.seconds);
        if (!detail.empty()) {
            const float detailWidth = ImGui::CalcTextSize(detail.c_str()).x;
            ImGui::SameLine();
            ImGui::SetCursorScreenPos(ImVec2(std::max(ImGui::GetCursorScreenPos().x, right - detailWidth), at.y));
            ImGui::TextColored(color(palette::kTextMuted), "%s", detail.c_str());
        }
        if (stage.status == StageState::Status::Running) {
            ImGui::SetCursorScreenPos(ImVec2(at.x + em(1.8f), ImGui::GetCursorScreenPos().y + em(0.1f)));
            progressBar(stage.progress, em(0.32f), m_time);
            if (!stage.note.empty()) {
                ImGui::SetCursorScreenPos(ImVec2(at.x + em(1.8f), ImGui::GetCursorScreenPos().y + em(0.15f)));
                ui::icon(Icon::Info, em(1.1f), palette::kGold);
                ImGui::SameLine(0.0f, em(0.4f));
                wrapped(palette::kText, stage.note);
            }
        }
        ImGui::Dummy(ImVec2(0.0f, em(0.25f)));
    }

    if (!error.empty()) {
        ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
        ui::icon(Icon::Warning, em(1.2f), palette::kBad);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kBad, error);
    }
    (void)started;
    if (m_showLog || (!m_live && !m_previewLog.empty())) {
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        drawLogTools();
        const float height = std::max(em(12.0f), ImGui::GetContentRegionAvail().y - em(0.2f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, color(IM_COL32(0, 0, 8, 150)));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, color(IM_COL32(0, 0, 8, 150)));
        ImGui::PushStyleColor(ImGuiCol_Text, color(palette::kTextMuted));
        if (running) {
            // While it grows, the log follows its end; text moving under a
            // selection would make one useless, so that waits for the build to stop.
            const std::vector<std::string> lines = m_live ? m_pipeline.log(300) : m_previewLog;
            ImGui::BeginChild("##log", ImVec2(0.0f, height), ImGuiChildFlags_Borders);
            // Wrapped: the file a line names is at its end.
            ImGui::PushTextWrapPos(0.0f);
            for (const std::string &line : lines)
                ImGui::TextUnformatted(line.c_str());
            ImGui::PopTextWrapPos();
            if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - em(2.0f))
                ImGui::SetScrollHereY(1.0f);
            ImGui::EndChild();
        } else {
            const uint64_t version = m_live ? m_pipeline.logVersion() : 0u;
            if (!m_logActive && (version != m_logTextVersion || m_logText.empty())) {
                m_logText.clear();
                for (const std::string &line : m_live ? m_pipeline.log(1000) : m_previewLog)
                    m_logText += line + '\n';
                m_logTextVersion = version;
                // Opens at the end, where a failure says why.
                ImGui::SetNextWindowScroll(ImVec2(-1.0f, FLT_MAX));
            }
            // Its frame takes the border the live view's child has.
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, ImGui::GetStyle().ChildBorderSize);
            ImGui::InputTextMultiline("##log", m_logText.data(), m_logText.size() + 1u, ImVec2(-FLT_MIN, height),
                                      ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap);
            ImGui::PopStyleVar();
            m_logActive = ImGui::IsItemActive();
        }
        ImGui::PopStyleColor(3);
        if (m_revealLog) {
            ImGui::SetScrollHereY(1.0f);
            m_revealLog = false;
        }
    }
}

void LauncherApp::drawLogTools() {
    const bool copied = m_time - m_logCopiedAt < 2.0;
    if (ui::iconButton(copied ? "Copied" : "Copy log", copied ? Icon::Check : Icon::Copy) && m_live) {
        SDL_SetClipboardText(bugReport().c_str());
        m_logCopiedAt = m_time;
    }
    ImGui::SameLine(0.0f, em(0.6f));
    // The whole log, for attaching to an issue: the logs folder, where the launcher keeps its logs.
    if (ui::iconButton("Open log folder", Icon::Folder) && m_live) {
        const std::filesystem::path logs = logsFolder(utf8Path(m_config.workspace), m_payload.has_value());
        // An older launcher's logs are moved there first, so the folder is not shown without them.
        if (m_payload && m_persist && !m_pipeline.running())
            tidyWorkspace(utf8Path(m_config.workspace), buildRepo());
        std::error_code logsError;
        std::filesystem::create_directories(logs, logsError);
        openFolder(logs);
    }
    ImGui::SameLine(0.0f, em(0.6f));
    if (ui::iconButton("Report a problem", Icon::Link) && m_live)
        SDL_OpenURL("https://github.com/NathanMaia/DQ8-Recompiled/issues/new");
    ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
}

std::string LauncherApp::bugReport() const {
#if defined(__aarch64__) || defined(_M_ARM64)
    constexpr const char *kArch = "arm64";
#else
    constexpr const char *kArch = "x86-64";
#endif
    std::ostringstream report;
    report << "DQ8Recomp launcher, " << (m_payload ? "release " + m_payload->version : std::string("from a checkout"))
           << "\nSystem: " << SDL_GetPlatform() << ' ' << kArch << ", " << SDL_GetNumLogicalCPUCores()
           << " logical cores, " << SDL_GetSystemRAM() << " MB of memory, " << m_config.jobs << " compile jobs\n";
    {
        std::lock_guard lock(m_toolsMutex);
        if (m_tools) {
            report << "Tools:";
            for (const ToolCheck &tool : m_tools->tools)
                report << ' ' << tool.name << ' ' << (tool.found ? tool.version : std::string("missing"))
                       << (tool.path.empty() ? "" : " at " + tool.path)
                       << (tool.problem.empty() ? "" : " (" + tool.problem + ")") << ';';
            report << '\n';
        }
    }
    const std::string error = m_pipeline.error();
    if (!error.empty())
        report << "Error: " << error << '\n';
    const auto stages = m_pipeline.stages();
    for (size_t i = 0; i < kStageCount; ++i) {
        const StageState &stage = stages[i];
        report << "- " << stageTitle(static_cast<Stage>(i)) << ": " << statusName(stage.status);
        if (!stage.detail.empty())
            report << ", " << stage.detail;
        if (stage.seconds >= 1.0)
            report << ", " << duration(stage.seconds);
        report << '\n';
    }
    // An issue takes 65,536 characters; the whole log is launcher.log.
    report << "\nThe end of launcher.log:\n```\n";
    for (const std::string &line : m_pipeline.log(200))
        report << line << '\n';
    report << "```\n";
    return report.str();
}

void LauncherApp::drawHdArtPage() {
    title("HD art", "Sharper menus, icons and text, made on this computer or imported.");
    // While the art is made (running or hung), the progress card and Stop for now come first, so they show without
    // scrolling. Status would only repeat them, so it is left out then; Open folder moves to the files row.
    if (hdArtBusy()) {
        ImGui::PushID("make");
        drawHdArtMake();
        ImGui::PopID();
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        drawHdArtInGame();
        ImGui::PushID("pack");
        drawHdArtPack(true);
        ImGui::PopID();
        return;
    }
    // Every section is drawn in every state. Making comes right after Status, so its button, progress and
    // Cancel show without scrolling. Each section that has a Cancel has its own IDs: both can show at once.
    drawHdArtStatus();
    ImGui::PushID("make");
    drawHdArtMake();
    ImGui::PopID();
    ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
    drawHdArtInGame();
    ImGui::PushID("pack");
    drawHdArtPack();
    ImGui::PopID();
}

void LauncherApp::drawHdArtStatus() {
    ui::sectionHeader("Status");
    const hdart::Snapshot shown = hdArtShown();
    // Off while the folder is missing: it is created by the first art or the first import.
    ImGui::BeginDisabled(!m_hdArtFolderExists);
    if (ui::iconButton("Open folder", Icon::Folder) && m_live)
        openFolder(hdArtPackage());
    ImGui::EndDisabled();
    ImGui::SameLine(0.0f, em(0.8f));
    ImGui::AlignTextToFramePadding();
    switch (packStatus(m_hdArtImages, shown)) {
    case PackStatus::NotInstalled: wrapped(palette::kTextMuted, "Not installed yet."); break;
    case PackStatus::Making: wrapped(palette::kText, "Being made: " + imagesWord(m_hdArtImages) + " so far."); break;
    case PackStatus::InstalledCurrent:
        wrapped(palette::kGood, "Installed: " + imagesWord(m_hdArtImages) + ", current version.");
        break;
    case PackStatus::InstalledUnknown:
        wrapped(palette::kGood, "Installed: " + imagesWord(m_hdArtImages) + ".");
        break;
    case PackStatus::Outdated: wrapped(palette::kWarn, "Made with an older version. It still works."); break;
    case PackStatus::Missing: wrapped(palette::kWarn, imagesMissing(shown.failed) + "."); break;
    case PackStatus::Unfinished:
        wrapped(palette::kWarn, "Unfinished: " + imagesWord(m_hdArtImages) + " so far.");
        break;
    }
    ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
}

void LauncherApp::drawHdArtInGame() {
    ui::sectionHeader("In the game");
    // Both need an internal resolution of 2x or more. The scale is the player's choice, so the page offers 2x.
    if (m_gameSettings.resolutionScale < 2u) {
        ui::icon(Icon::Warning, em(1.2f), palette::kWarn);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kWarn, "Both need an internal resolution of 2x or more.");
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (ui::iconButton("Use 2x", Icon::Display) && m_live) {
            m_gameSettings.resolutionScale = 2u;
            writeGameSettings();
        }
        ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
    }
    bool changed = false;
    if (ui::beginSettings("ingame")) {
        ui::settingRow("HD interface art", "Sharper menus, icons, portraits and maps.");
        if (ui::toggle("hdtextures", &m_gameSettings.display.hdTextures))
            changed = true;
        ui::settingRow("HD text", "Redraws the game's letters with a clean font.");
        if (ui::toggle("hdfont", &m_gameSettings.display.hdFont))
            changed = true;
        ui::endSettings();
    }
    if (changed)
        writeGameSettings();
}

void LauncherApp::drawHdArtMake() {
    ui::sectionHeader("Make it on this computer");
    if (m_live && m_toolsCopy.running) {
        wrapped(palette::kText, "Copying the HD art tools...");
        progressBar(m_toolsCopy.fraction, em(0.7f), m_time);
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (ui::iconButton("Cancel", Icon::Close))
            m_toolsCopy.cancel = true;
        return;
    }
    if (m_live && m_hdArtCopiesMissing) {
        wrapped(palette::kWarn, "Making HD art needs its tools copied into the game folder. The game plays without them.");
        {
            std::lock_guard lock(m_toolsCopy.mutex);
            if (!m_toolsCopy.error.empty())
                wrapped(palette::kBad, m_toolsCopy.error);
        }
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (ui::iconButton("Copy the tools", Icon::Folder, true))
            startToolsCopy();
        return;
    }
    if (!generatorAvailable()) {
        ui::icon(Icon::Warning, em(1.2f), palette::kWarn);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kWarn, "Making HD art is not available on this system. You can still import a pack.");
        if (m_live && !m_hdArt->problem().empty())
            wrapped(palette::kTextMuted, m_hdArt->problem());
        if (!m_hdArtSetupError.empty())
            wrapped(palette::kTextMuted, m_hdArtSetupError);
        return;
    }

    // Not while a pack is asked about, imported or exported: both would write into the same folder at once.
    const bool packOpen = m_packPhase != PackPhase::Idle;
    if (packOpen)
        wrapped(palette::kTextMuted, "First finish or cancel the pack import or export, further down.");
    // The movies job makes its movies in its own folder, but one job at a time: the start waits for it.
    const bool moviesWorking = hdMoviesBusy();
    if (moviesWorking)
        wrapped(palette::kTextMuted, hdJobClash(hdart::JobKind::Art, true));
    // A button that starts the generator. The click counts only on a live page.
    const auto startButton = [&](const char *label, Icon icon, bool primary) {
        ImGui::BeginDisabled(packOpen || moviesWorking);
        const bool pressed = ui::iconButton(label, icon, primary);
        ImGui::EndDisabled();
        return pressed && m_live;
    };

    const hdart::Snapshot shown = hdArtShown();
    // A start error belongs to the job shown when it happened: once another job is shown, it is dropped.
    if (hdart::startErrorOutdated(m_hdArtErrorJob, shown.id))
        m_hdArtError.clear();
    const bool working = hdart::isWorking(shown.state);
    // Stalled while its lock is still held: the generator runs, but it has stopped reporting.
    const bool hung = working && shown.interrupted && shown.alive;
    if (!hung || shown.id != m_hdArtFeedbackJob) {
        // The Cancel and Force stop feedback belongs to a hung job only.
        m_hdArtCancelSent = false;
        m_hdArtStopError.clear();
    }
    if (!m_hdArtError.empty() || shown.state == hdart::State::Error) {
        // Failed: what went wrong, how many images failed, and a second try.
        std::string reason = "HD art did not finish.";
        if (!m_hdArtError.empty())
            reason = m_hdArtError;
        else if (!shown.error.empty())
            reason = shown.error;
        ui::icon(Icon::Warning, em(1.2f), palette::kBad);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kBad, reason);
        if (shown.state == hdart::State::Error && shown.failed > 0)
            wrapped(palette::kBad, imagesMissing(shown.failed) + ".");
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (startButton("Try again", Icon::Reset, true))
            startHdArt();
        return;
    }

    // The card of a job that makes the art: how long is left, how far it has got and what it does now. Shared by the
    // running and the hung states, so the card and Stop for now sit in the same place in both.
    const auto drawJobCard = [&] {
        ui::ProgressCard card;
        if (shown.hasEta) {
            card.title = hdmovies::timeLeft(shown.etaMs);
            const uint64_t now = static_cast<uint64_t>(secondsOfDay());
            card.note = "Ready around " + hdmovies::clockAt(now + shown.etaMs / 1000) + ".";
        } else {
            card.title = shown.state == hdart::State::Starting ? "Starting..." : "Working...";
        }
        card.percent = shown.percent;
        uint64_t done = 0, total = 0;
        if (countOf(shown.detail, done, total))
            card.stats.push_back({"Images done", std::to_string(done) + " of " + std::to_string(total)});
        if (shown.elapsedMs >= 1000)
            card.stats.push_back({"Elapsed", clockTime(static_cast<double>(shown.elapsedMs) / 1000.0)});
        if (shown.stageCount > 0 && shown.stageIndex >= 1 && shown.stageIndex <= shown.stageCount)
            card.stats.push_back(
                {"Step", std::to_string(shown.stageIndex) + " of " + std::to_string(shown.stageCount)});
        const std::string stage = shown.stage;
        ui::progressCard("art-job", card, [&] {
            if (!stage.empty())
                wrapped(palette::kTextMuted, "Now: " + stage);
        });
    };

    if (hung) {
        // The generator still holds its folder, but its status has stopped moving: it is hung, not gone. The card
        // shows what it last reported, and Stop for now is still the way to end it, as while it runs.
        drawJobCard();
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        ui::icon(Icon::Warning, em(1.2f), palette::kWarn);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kWarn, "The generator is not responding.");
        wrapped(palette::kTextMuted, "Force stop ends it. The images already made are kept.");
        if (m_hdArtCancelSent)
            wrapped(palette::kWarn, "Stop sent. It has not stopped yet, because the generator is not answering.");
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        const char *stopLabel = "Stop for now";
        if (shown.state == hdart::State::Cancelling)
            stopLabel = "Stopping...";
        else if (m_hdArtCancelSent)
            stopLabel = "Stop sent";
        ImGui::BeginDisabled(shown.state == hdart::State::Cancelling || m_hdArtCancelSent);
        if (ui::iconButton(stopLabel, Icon::Pause) && m_live) {
            m_hdArtFeedbackJob = shown.id;
            if (m_hdArt->cancel())
                m_hdArtCancelSent = true;
            else
                m_hdArtStopError = "The cancel request could not be written.";
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ui::iconButton("Force stop", Icon::Warning) && m_live)
            forceStopHdArt();
        if (!m_hdArtStopError.empty()) {
            wrapped(palette::kBad, m_hdArtStopError);
            // Some errors already end with this hint: it is said once.
            const std::string hint = hdart::manualStopHint().substr(1);
            if (m_hdArtStopError.find(hint) == std::string::npos)
                wrapped(palette::kTextMuted, hint);
        }
        return;
    }

    if (shown.state == hdart::State::Cancelled || (working && shown.interrupted)) {
        // Stopped, not failed: Continue takes it up from what is already made.
        ui::icon(Icon::Info, em(1.2f), palette::kWarn);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kWarn, "It stopped before it finished. Continue resumes it from what is already made.");
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (startButton("Continue", Icon::Play, true))
            startHdArt();
        return;
    }

    if (working) {
        // The job moves. Stop for now ends it, and the images already made are kept.
        drawJobCard();
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        const bool cancelling = shown.state == hdart::State::Cancelling;
        ImGui::BeginDisabled(cancelling);
        if (ui::iconButton(cancelling ? "Cancelling..." : "Stop for now", Icon::Pause) && m_live)
            m_hdArt->cancel();
        ImGui::EndDisabled();
        ImGui::SameLine(0.0f, em(0.6f));
        wrapped(palette::kTextMuted, "Finished images are kept. HD movies can start when this ends.");
        return;
    }

    if (shown.state == hdart::State::Done && shown.failed > 0) {
        // Finished, but some images were not made: the pack is partial, so it is not called ready.
        ui::icon(Icon::Warning, em(1.2f), palette::kWarn);
        ImGui::SameLine(0.0f, em(0.5f));
        wrapped(palette::kWarn, "HD art is incomplete: " + imagesMissing(shown.failed) + ".");
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (startButton("Try again", Icon::Reset, true))
            startHdArt();
        wrapped(palette::kTextMuted, "The generator's log, with the details: " +
                                         pathUtf8(hdArtPackage() / kHdArtWork / kHdArtLog) + ".");
        return;
    }

    if (shown.state == hdart::State::Done) {
        ui::icon(Icon::Check, em(1.1f), palette::kGood);
        ImGui::SameLine(0.0f, em(0.4f));
        ImGui::TextColored(color(palette::kGood), "HD art is ready.");
        // "In the game" sits below: the one thing still needed there is said here.
        if (m_gameSettings.resolutionScale < 2u)
            wrapped(palette::kWarn, "To see it, press Use 2x under In the game, below.");
        else
            wrapped(palette::kTextMuted, "The game uses it while HD interface art is on, below.");
        // Still usable, and Continue stays open: the update is optional, like the art itself.
        if (hdart::offersUpdate(shown)) {
            if (startButton("Update HD art", Icon::Reset, true))
                startHdArt();
            wrapped(palette::kTextMuted, "An older version made it. Updating gets the current art.");
        }
        return;
    }

    // Not made yet: the button comes before the small print.
    wrapped(palette::kText, "Uses your game and your graphics card: a few minutes and about 800 MB.");
    if (startButton("Generate HD art", Icon::Gear, true))
        startHdArt();
    wrapped(palette::kTextMuted, "Optional: the game plays the same without it.");
}

void LauncherApp::drawHdArtPack(bool openFolderButton) {
    ui::sectionHeader("Import and export");
    wrapped(palette::kTextMuted, "Move finished HD art between computers as a .zip file.");
    ImGui::Dummy(ImVec2(0.0f, em(0.2f)));
    wrapped(palette::kWarn, "The images are Square Enix's art, enlarged. DQ8Recomp does not host or provide packs.");
    ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
    wrapped(palette::kTextMuted, "Folder: " + pathUtf8(hdArtPackage()));
    ImGui::Dummy(ImVec2(0.0f, em(0.6f)));

    const PackJob::Snapshot run = packRun();
    // Read before the buttons below can change them: a new panel is drawn, and scrolled to, on the next frame.
    const PackPhase phase = m_packPhase;
    const std::string note = m_packNote;
    const bool changed = phase != m_packPhaseShown || note != m_packNoteShown;
    switch (phase) {
    case PackPhase::Idle: {
        // Not while the generator makes art: a pack would be read or written beside the images being made.
        const bool generating = hdArtBusy();
        if (openFolderButton) {
            // Status is not shown while the art is made, so the folder is opened from this row.
            ImGui::BeginDisabled(!m_hdArtFolderExists);
            if (ui::iconButton("Open folder", Icon::Folder) && m_live)
                openFolder(hdArtPackage());
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, em(0.6f));
        }
        ImGui::BeginDisabled(generating);
        if (ui::iconButton("Import pack...", Icon::Folder) && m_live && m_persist) {
            SDL_ShowOpenFileDialog(onPackPicked, new std::shared_ptr<DialogPicks>(m_picks), m_window, kPackFilters, 2,
                                   nullptr, false);
        }
        ImGui::SameLine(0.0f, em(0.6f));
        if (ui::iconButton("Export pack...", Icon::Folder) && m_live && m_persist) {
            m_packNote.clear();
            m_packPhase = PackPhase::ConfirmingExport;
        }
        ImGui::EndDisabled();
        if (generating) {
            ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
            wrapped(palette::kTextMuted, "Import and export wait until the HD art is made.");
        }
        if (!m_packNote.empty()) {
            ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
            wrapped(m_packNoteWarn ? palette::kWarn : palette::kGood, m_packNote);
        }
        break;
    }
    case PackPhase::ConfirmingExport:
        // The save dialog comes after this line, so the player reads the notice above before choosing a file.
        wrapped(palette::kText, "Exporting writes a .zip with these images. Choose where to save it.");
        if (!m_packNote.empty())
            wrapped(palette::kWarn, m_packNote);
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        if (ui::iconButton("Choose where to save...", Icon::Folder, true) && m_live && m_persist) {
            // After a name that was taken, the dialog opens on that file and asks before replacing it.
            const std::string suggested = pathUtf8(
                m_packNote.empty() ? utf8Path(m_config.workspace) / "dq8-hd-pack.zip" : m_packZip);
            SDL_ShowSaveFileDialog(onPackSaved, new std::shared_ptr<DialogPicks>(m_picks), m_window, kPackFilters, 2,
                                   suggested.c_str());
        }
        ImGui::SameLine(0.0f, em(0.6f));
        if (ui::iconButton("Cancel", Icon::Close)) {
            m_packNote.clear();
            m_packPhase = PackPhase::Idle;
        }
        break;
    case PackPhase::Examining:
    case PackPhase::Importing:
    case PackPhase::Exporting: {
        if (m_packPhase == PackPhase::Importing && run.report.publishing) {
            // From stage=publish the script writes the pack and no longer heeds a cancel: no Cancel is offered.
            wrapped(palette::kText, "Publishing the pack...");
            ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
            progressBar(-1.0, em(0.7f), m_time);
            ImGui::Dummy(ImVec2(0.0f, em(0.4f)));
            wrapped(palette::kTextMuted, "The images are being written into the HD art folder. This step cannot be "
                                         "cancelled.");
            break;
        }
        const char *what = m_packPhase == PackPhase::Examining ? "Checking the pack"
                           : m_packPhase == PackPhase::Importing ? "Importing"
                                                                 : "Exporting";
        if (run.report.total > 0) {
            wrapped(palette::kText, std::string(what) + ": " + std::to_string(run.report.done) + " of " +
                                        std::to_string(run.report.total) + " images.");
            ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
            progressBar(static_cast<double>(run.report.done) / static_cast<double>(run.report.total), em(0.7f), m_time);
        } else {
            wrapped(palette::kText, std::string(what) + "...");
            ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
            progressBar(-1.0, em(0.7f), m_time);
        }
        ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
        ImGui::BeginDisabled(m_packCancelAsked);
        if (ui::iconButton(m_packCancelAsked ? "Cancelling..." : "Cancel", Icon::Close) && m_live) {
            m_packCancelAsked = true;
            m_pack.cancel();
        }
        ImGui::EndDisabled();
        break;
    }
    case PackPhase::Confirming: {
        const PackReport &found = m_packExamined;
        wrapped(palette::kText, "The pack has " + imagesWord(found.images) + ".");
        if (found.recipeState == "older")
            wrapped(palette::kWarn, "Made with an older version. It works, and you can update it here later.");
        else if (found.recipeState == "newer")
            wrapped(palette::kWarn, "Made by a newer version of DQ8Recomp. Some images may be skipped.");
        ImGui::Dummy(ImVec2(0.0f, em(0.3f)));
        wrapped(palette::kTextMuted, "New to your folder: " + std::to_string(found.added) + ".");
        wrapped(palette::kTextMuted, "Already there and the same: " + std::to_string(found.same) + ".");
        wrapped(palette::kTextMuted, "Already there but different: " + std::to_string(found.different) + ".");
        wrapped(palette::kTextMuted, "Not part of the pack list, so skipped: " + std::to_string(found.skipped) + ".");
        wrapped(palette::kTextMuted, "Listed but missing from the pack: " + std::to_string(found.missing) + ".");
        ImGui::Dummy(ImVec2(0.0f, em(0.6f)));

        // Replacing is a choice of its own: the default keeps the images already there.
        static const char *const kModes[] = {"Add only missing images", "Replace my images"};
        int mode = m_packMode == PackImportMode::ReplaceAll ? 1 : 0;
        if (ui::segmented("packmode", &mode, kModes, 2))
            m_packMode = mode == 1 ? PackImportMode::ReplaceAll : PackImportMode::AddMissing;
        const bool replacing = m_packMode == PackImportMode::ReplaceAll;
        wrapped(replacing ? palette::kWarn : palette::kTextMuted,
                replacing ? "Replaces the images you have with the pack's copies. This cannot be undone: export "
                            "first to keep yours."
                          : "Keeps the images you have and adds the ones that are missing.");
        ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
        ImGui::BeginDisabled(hdArtBusy());
        if (ui::iconButton(replacing ? "Replace my images" : "Import", Icon::Check, true) && m_live && m_persist)
            startPack(PackAction::Import, m_packZip, m_packMode, PackPhase::Importing);
        ImGui::EndDisabled();
        ImGui::SameLine(0.0f, em(0.6f));
        if (ui::iconButton("Cancel", Icon::Close)) {
            m_packPhase = PackPhase::Idle;
            m_packExamined = {};
        }
        break;
    }
    }
    // This section is the page's last: its bottom is the page's bottom.
    if (changed)
        m_packScrollFrames = kPackScrollFrames;
    if (m_packScrollFrames > 0) {
        --m_packScrollFrames;
        ImGui::SetScrollHereY(1.0f);
    }
    m_packScrollLeft = ImGui::GetScrollMaxY() - ImGui::GetScrollY();
    m_packPhaseShown = phase;
    m_packNoteShown = note;
}

void LauncherApp::drawHdMoviesPage() {
    title("HD movies", "Remakes the game's cutscenes in higher quality. The originals are never changed.");
    const hdart::Snapshot shown = hdMoviesShown();
    // A start error belongs to the job shown when it happened: once another job is shown, it is dropped.
    if (hdart::startErrorOutdated(m_hdMoviesErrorJob, shown.id))
        m_hdMoviesError.clear();
    // The Stop and Force stop feedback belongs to a hung job only.
    const bool hung = hdart::isWorking(shown.state) && shown.interrupted && shown.alive;
    if (!hung || shown.id != m_hdMoviesFeedbackJob) {
        m_hdMoviesCancelSent = false;
        m_hdMoviesStopError.clear();
    }
    // The switch and the filter as the file has them; the page changes them, and they are saved when it does.
    bool hdSwitch = m_gameSettings.display.hdMovies;
    int filter = static_cast<int>(m_gameSettings.display.videoQuality);
    const std::filesystem::path movies = m_live ? hdMoviesFolder() : utf8Path(m_previewMoviesDir);
    ui::MoviesPage page;
    page.problem = hdMoviesProblem();
    page.job = shown;
    page.folder = movieFolderShown();
    page.shapeSetting = movieShapeSetting();
    page.gameWide = m_gameSettings.gameScreenSize;
    page.otherJob = hdArtBusy();
    page.startError = m_hdMoviesError;
    page.stopError = m_hdMoviesStopError;
    page.moviesDir = pathUtf8(movies);
    page.log = "The generator's log, with the details: " + pathUtf8(movies / kHdArtWork / kHdArtLog) + ".";
    page.cancelSent = m_hdMoviesCancelSent;
    page.hdMovies = &hdSwitch;
    page.filter = &filter;
    const ui::MoviesActions actions = ui::drawMoviesPage(page, m_moviesState, secondsOfDay());
    if (actions.settingsChanged) {
        m_gameSettings.display.hdMovies = hdSwitch;
        m_gameSettings.display.videoQuality = static_cast<gfx::SdlGpuVideoQuality>(filter);
        writeGameSettings();
    }
    if (!actions.start.empty())
        startHdMovies(actions);
    if (actions.stop && m_live) {
        m_hdMoviesFeedbackJob = shown.id;
        if (m_hdMovies->cancel())
            m_hdMoviesCancelSent = true;
        else
            m_hdMoviesStopError = "The cancel request could not be written.";
    }
    if (actions.forceStop)
        forceStopHdMovies();
    if (actions.openFolder && m_live)
        openFolder(hdMoviesFolder());
}

void LauncherApp::drawPlayPage() {
    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy(ImVec2(0.0f, em(1.5f)));
    const ImVec2 crownAt = ImGui::GetCursorScreenPos();
    ui::drawIcon(ImGui::GetWindowDrawList(), Icon::Crown, ImVec2(crownAt.x + width * 0.5f, crownAt.y + em(2.2f)),
                 em(4.4f), palette::kGold);
    ImGui::Dummy(ImVec2(0.0f, em(4.6f)));
    const auto centered = [&](const char *text, ImU32 tint, float scale) {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * scale);
        const float w = ImGui::CalcTextSize(text).x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (width - w) * 0.5f));
        ImGui::TextColored(color(tint), "%s", text);
        ImGui::PopFont();
    };
    centered("Ready to play", palette::kText, 1.9f);
    centered("Built on this computer from your disc.", palette::kTextMuted, 1.0f);
    ImGui::Dummy(ImVec2(0.0f, em(1.4f)));

    // The big button.
    const float buttonWidth = em(14.0f), buttonHeight = em(3.4f);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (width - buttonWidth) * 0.5f);
    const ImVec2 min = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##play", ImVec2(buttonWidth, buttonHeight), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    ImDrawList *list = ImGui::GetWindowDrawList();
    const ImVec2 max(min.x + buttonWidth, min.y + buttonHeight);
    const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(m_time) * 2.4f);
    list->AddRectFilled(ImVec2(min.x - 4, min.y - 4), ImVec2(max.x + 4, max.y + 4),
                        ui::withAlpha(palette::kGold, 0.10f + 0.12f * pulse), buttonHeight * 0.5f + 4);
    // A rounded gradient: the pill's own vertices, shaded top to bottom.
    const int firstVertex = list->VtxBuffer.Size;
    list->AddRectFilled(min, max, IM_COL32_WHITE, buttonHeight * 0.5f);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(list, firstVertex, list->VtxBuffer.Size, min, ImVec2(min.x, max.y),
                                                  IM_COL32(255, 222, 120, 255), IM_COL32(222, 168, 46, 255));
    list->AddRect(min, max, hovered ? IM_COL32(255, 255, 255, 255) : IM_COL32(255, 245, 210, 200),
                  buttonHeight * 0.5f, 2.0f);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.5f);
    const ImVec2 label = ImGui::CalcTextSize("Play");
    const float iconSize = em(1.3f);
    const float total = iconSize + em(0.5f) + label.x;
    const float x0 = min.x + (buttonWidth - total) * 0.5f;
    ui::drawIcon(list, Icon::Play, ImVec2(x0 + iconSize * 0.5f, min.y + buttonHeight * 0.5f), iconSize,
                 IM_COL32(40, 24, 0, 255));
    list->AddText(ImVec2(x0 + iconSize + em(0.5f), min.y + (buttonHeight - label.y) * 0.5f), IM_COL32(40, 24, 0, 255),
                  "Play");
    ImGui::PopFont();
    if (pressed)
        launchGame();
    if (!m_launchError.empty()) {
        ImGui::Dummy(ImVec2(0.0f, em(0.6f)));
        wrapped(palette::kBad, m_launchError);
    }

    ImGui::Dummy(ImVec2(0.0f, em(1.6f)));
    // One centred row, each button as wide as its label. The helper is qualified because the Play
    // button's own buttonWidth above shadows it.
    const float row = dq8::launcher::buttonWidth("Game files") + dq8::launcher::buttonWidth("Picture") +
                      dq8::launcher::buttonWidth("HD art") + dq8::launcher::buttonWidth("Rebuild") +
                      em(0.6f) * 3.0f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (width - row) * 0.5f));
    if (ui::iconButton("Game files", Icon::Folder) && m_live)
        openFolder(extractedDisc(utf8Path(m_config.workspace)));
    ImGui::SameLine(0.0f, em(0.6f));
    if (ui::iconButton("Picture", Icon::Display))
        goTo(Page::Picture);
    ImGui::SameLine(0.0f, em(0.6f));
    if (ui::iconButton("HD art", Icon::Camera))
        goTo(Page::HdArt);
    ImGui::SameLine(0.0f, em(0.6f));
    if (ui::iconButton("Rebuild", Icon::Gear))
        m_page = Page::Build;
    ImGui::Dummy(ImVec2(0.0f, em(1.6f)));
    centered("In the game, F1 opens the menu: display, sound, controls and more.", palette::kTextMuted, 1.0f);
}

} // namespace dq8::launcher
