// dq8-launcher [--repo DIR] [--disc ISO] [--workspace DIR] [--jobs N]
//              [--build | --prepare | --snapshot DIR | --preview DIR | --smoke]
//              [--play [-- GAME ARGUMENTS]]
//
// The DQ8Recomp launcher: a window that takes the player's disc image, checks
// the tools, builds the game and starts it. --build runs the same build with
// no window, printing progress. --prepare does that build for a front end: it
// prints the progress lines of launcher_cli.h and exits 0 when the game is
// ready, 1 when it is not, 2 on bad arguments. --play starts a finished build
// with no window, passes the arguments after "--" to the game and exits with
// the game's status (40 when the disc is not built yet). --prepare and --play
// keep no settings; their workspace is --workspace, else RECOMPLAUNCHER_DATA's
// folder, else the default. --snapshot draws the live pages into PNGs without
// saving anything; --preview draws every page with fixed states for the
// documentation, and --smoke draws them once.
#include "gfx/backends/sdlgpu/sdlgpu_window.h"
#include "launcher_app.h"
#include "launcher_cli.h"
#include "launcher_iso.h"
#include "launcher_layout.h"
#include "launcher_payload.h"
#include "launcher_pipeline.h"
#include "launcher_process.h"
#include "launcher_tools.h"
#include "ui/ui_settings.h"
#include "ui/ui_style.h"
#include "ui/ui_widgets.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlgpu3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace dq8;
using namespace dq8::launcher;

namespace {
constexpr int kWidth = 1180, kHeight = 780;

bool isRepo(const std::filesystem::path &dir) {
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / "setup.py", ec) &&
           std::filesystem::is_regular_file(dir / "config" / "SLUS_212.07" / "hashes.json", ec);
}

// The source tree: given, or above the executable (also from inside a macOS
// app bundle), or above the working directory.
std::optional<std::filesystem::path> findRepo(const std::string &given) {
    if (!given.empty())
        return isRepo(utf8Path(given)) ? std::optional(utf8Path(given)) : std::nullopt;
    std::vector<std::filesystem::path> starts;
    if (const char *base = SDL_GetBasePath())
        starts.push_back(utf8Path(base));
    std::error_code ec;
    starts.push_back(std::filesystem::current_path(ec));
    for (std::filesystem::path dir : starts) {
        for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
            if (isRepo(dir))
                return std::filesystem::weakly_canonical(dir, ec);
            if (dir == dir.parent_path())
                break;
            dir = dir.parent_path();
        }
    }
    return std::nullopt;
}

bool saveImage(SDL_Surface *surface, const std::string &path) {
#if SDL_VERSION_ATLEAST(3, 4, 0)
    return SDL_SavePNG(surface, path.c_str());
#else
    return SDL_SaveBMP(surface, path.c_str());
#endif
}

std::vector<uint8_t> download(SDL_GPUDevice *device, SDL_GPUTexture *source, uint32_t width, uint32_t height) {
    std::vector<uint8_t> pixels(size_t(width) * height * 4u);
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = static_cast<uint32_t>(pixels.size());
    SDL_GPUTransferBuffer *buffer = SDL_CreateGPUTransferBuffer(device, &info);
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    SDL_GPUTextureRegion region{};
    region.texture = source;
    region.w = width;
    region.h = height;
    region.d = 1u;
    SDL_GPUTextureTransferInfo destination{};
    destination.transfer_buffer = buffer;
    SDL_DownloadFromGPUTexture(copy, &region, &destination);
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    SDL_WaitForGPUFences(device, true, &fence, 1u);
    SDL_ReleaseGPUFence(device, fence);
    std::memcpy(pixels.data(), SDL_MapGPUTransferBuffer(device, buffer, false), pixels.size());
    SDL_UnmapGPUTransferBuffer(device, buffer);
    SDL_ReleaseGPUTransferBuffer(device, buffer);
    for (size_t alpha = 3u; alpha < pixels.size(); alpha += 4u)
        pixels[alpha] = 0xFFu;
    return pixels;
}

// Set by Ctrl+C or SIGTERM. The handler only stores to it, so it must be lock-free.
std::atomic<bool> g_interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free, "the interrupt flag must be lock-free");
void onInterrupt(int) { g_interrupted = true; }
void watchInterrupts() {
    std::signal(SIGINT, onInterrupt);
    std::signal(SIGTERM, onInterrupt);
}

// One line of stdout, flushed: a front end reads the lines as they come.
void printLine(const std::string &line) {
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}

// The HD art generator's locator, beside settings.ini, as the window writes it at each start. A failure
// goes to `out`: the stdout of --prepare and --play holds only their progress lines. `unpacked` is the
// unpacked source, which an AppImage's locator names the copies in (see writeHdArtTools).
void writeHdArtLocator(const std::optional<std::filesystem::path> &checkout, const std::optional<Payload> &payload,
                       const std::filesystem::path &unpacked, std::FILE *out) {
    std::string hdError;
    if (writeHdArtTools(utf8Path(ui::defaultSettingsPath()), payload.has_value() ? &*payload : nullptr,
                        checkout.has_value() ? *checkout : std::filesystem::path(), hdError, unpacked) ==
        HdArtTools::Failed)
        std::fprintf(out, "[launcher] HD art locator: %s\n", hdError.c_str());
}

// An older launcher's folders in the workspace are moved into their places. Only with a payload, which the caller
// checks, and before any log is opened: the lines go to stderr, as stdout carries only progress.
void tidyFolders(const std::filesystem::path &workspace, const std::filesystem::path &repo) {
    const std::string summary = tidyWorkspace(workspace, repo);
    if (!summary.empty())
        std::fprintf(stderr, "%s", summary.c_str());
}

// The lines of clearing a finished build's files, to stderr.
void printClearing(const std::vector<std::string> &lines) {
    for (const std::string &line : lines)
        std::fprintf(stderr, "[launcher] %s\n", line.c_str());
}

// The window's build, without the window: progress goes to stdout. Ctrl+C or
// SIGTERM cancel it like the window's button, so ninja does not outlive it.
int headlessBuild(const std::optional<std::filesystem::path> &checkout, const std::optional<Payload> &payload,
                  const LauncherConfig &config) {
    watchInterrupts();
    if (config.disc.empty()) {
        std::fprintf(stderr, "--build needs --disc\n");
        return 2;
    }
    Pipeline pipeline;
    PipelineOptions options;
    options.workspace = utf8Path(!config.workspace.empty() ? config.workspace
                                 : payload                 ? defaultGamesFolder()
                                                           : pathUtf8(checkout->parent_path()));
    options.repo = payload ? unpackedSource(options.workspace) : *checkout;
    options.payload = payload;
    options.disc = utf8Path(config.disc);
    options.jobs = config.jobs > 0 ? config.jobs : defaultJobs();
    options.hdArtSettings = utf8Path(ui::defaultSettingsPath());
    if (payload)
        tidyFolders(options.workspace, options.repo);
    writeHdArtLocator(checkout, payload, options.repo, stdout);
    std::printf("[launcher] building into %s with %d jobs%s\n", pathUtf8(options.workspace).c_str(), options.jobs,
                payload ? (", from release " + payload->version).c_str() : "");
    pipeline.start(options, payload ? payloadEnvironment(*payload, options.repo)
                                    : ChildEnvironment{extraToolDirs(), {}});
    std::array<StageState::Status, kStageCount> shown{};
    Uint64 lastProgress = 0;
    do {
        SDL_Delay(500);
        if (g_interrupted.exchange(false)) {
            std::printf("[launcher] stopping\n");
            pipeline.cancel();
        }
        const auto stages = pipeline.stages();
        for (size_t i = 0; i < kStageCount; ++i) {
            const StageState &stage = stages[i];
            const bool changed = stage.status != shown[i];
            const bool progress = stage.status == StageState::Status::Running && SDL_GetTicks() - lastProgress > 30000;
            if (!changed && !progress)
                continue;
            if (progress)
                lastProgress = SDL_GetTicks();
            shown[i] = stage.status;
            std::printf("[launcher] %s: %s", stageTitle(static_cast<Stage>(i)), statusName(stage.status));
            if (!stage.detail.empty())
                std::printf(", %s", stage.detail.c_str());
            if (stage.status == StageState::Status::Running && stage.progress >= 0.0)
                std::printf(", %.0f%%", stage.progress * 100.0);
            if (stage.remaining >= 0.0)
                std::printf(", about %.0f min left", stage.remaining / 60.0);
            if (stage.status == StageState::Status::Done)
                std::printf(" in %.0f s", stage.seconds);
            std::printf("\n");
            std::fflush(stdout);
        }
    } while (pipeline.running());
    if (!pipeline.succeeded()) {
        std::printf("[launcher] FAILED: %s\n", pipeline.error().c_str());
        for (const std::string &line : pipeline.log(40))
            std::printf("  %s\n", line.c_str());
        return 1;
    }
    std::printf("[launcher] ready: %s\n", pathUtf8(gamePath(options.repo)).c_str());
    return 0;
}

// The workspace --prepare and --play use: the command line's, else the
// RECOMPLAUNCHER_DATA folder, else the default one.
std::filesystem::path workspaceOf(const LauncherConfig &config, const std::optional<Payload> &payload,
                                  const std::optional<std::filesystem::path> &checkout) {
    return utf8Path(workspaceFor(config.workspace, recompLauncherData(SDL_getenv("RECOMPLAUNCHER_DATA")), "",
                                 payload ? defaultGamesFolder() : pathUtf8(checkout->parent_path())));
}

// The mod folders the game reads, in its data folder beside its executable: the movies, and the HD art pack's
// textures, which the game and the HD art page both take as no pack while they are empty. They are optional, so one
// that cannot be made is only said: the game plays without it.
void makeModFolders(const std::filesystem::path &workspace) {
    const std::filesystem::path mods = extractedDisc(workspace) / "mods";
    for (const std::filesystem::path &folder : {mods / "movies", mods / "textures"}) {
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        if (ec)
            std::fprintf(stderr, "could not create %s: %s\n", pathUtf8(folder).c_str(), ec.message().c_str());
    }
}

// --prepare: the build with no window, for a front end. Its stdout is the
// progress lines of launcher_cli.h; a failure ends with the line that says why.
int prepareGame(const std::optional<std::filesystem::path> &checkout, const std::optional<Payload> &payload,
                const LauncherConfig &config) {
    watchInterrupts();
    if (config.disc.empty()) {
        std::fprintf(stderr, "--prepare needs --disc\n");
        return 2;
    }
    const std::filesystem::path workspace = workspaceOf(config, payload, checkout);
    const std::filesystem::path repo = payload ? unpackedSource(workspace) : *checkout;
    if (payload)
        tidyFolders(workspace, repo);
    writeHdArtLocator(checkout, payload, repo, stderr);
    const BuiltFrom from{workspace, payload ? payload->version : std::string(), utf8Path(config.disc)};
    if (launcherBuilt(repo, from)) {
        // An AppImage's missing HD art tools are copied on their own: the build is not run again for something
        // optional, and a failure leaves the game ready.
        if (!hdArtToolsReady(payload ? &*payload : nullptr, repo)) {
            std::string error;
            Uint64 shownAt = 0;
            const bool copied = installHdArtTools(*payload, repo, [&](uint64_t done, uint64_t total) {
                if (SDL_GetTicks() - shownAt >= 1000) {
                    shownAt = SDL_GetTicks();
                    printLine(progressLine(total ? 0.99 * double(done) / double(total) : 0.0,
                                           "Copying the HD art tools"));
                }
                return !g_interrupted.load();
            }, error);
            // Cancelled while the tools were copied: the line and the code a cancelled build gives.
            if (g_interrupted.load()) {
                printLine("Cancelled.");
                return 1;
            }
            if (copied)
                writeHdArtLocator(checkout, payload, repo, stderr);
            else
                std::fprintf(stderr, "HD art tools not copied: %s\n", error.c_str());
        }
        // A build that is already made is cleared as a build that ends is: a clearing cut short carries on here.
        // With nothing left to clear this is quick. The interrupt stops it, but the build is ready either way.
        if (payload)
            printClearing(clearBuildFiles(repo, workspace, [] { return g_interrupted.load(); }));
        printLine(progressLine(1.0, "Already built"));
        return 0;
    }
    printLine(progressLine(0.0, "Checking the disc"));

    const DiscInfo info = inspectDisc(payload ? payload->source : *checkout, utf8Path(config.disc));
    if (info.installProblem) {
        printLine(info.error);
        return 1;
    }
    if (!info.readable || !info.supported) {
        printLine(wrongInputLine("game", info.error.empty() ? "This is not the North American disc (SLUS-21207)."
                                                          : info.error));
        return 1;
    }

    const ChildEnvironment environment =
        payload ? payloadEnvironment(*payload, repo) : ChildEnvironment{extraToolDirs(), {}};
    const ToolReport tools = checkTools(environment, payload ? &*payload : nullptr);
    if (!tools.ready()) {
        for (const std::string &line : toolProblemLines(tools))
            printLine(line);
        return 1;
    }

    PipelineOptions options;
    options.repo = repo;
    options.disc = utf8Path(config.disc);
    options.workspace = workspace;
    options.jobs = config.jobs > 0 ? config.jobs : defaultJobs();
    options.payload = payload;
    options.hdArtSettings = utf8Path(ui::defaultSettingsPath());
    Pipeline pipeline;
    pipeline.start(options, environment);

    // A line when the text or the progress has moved, at most once a second;
    // the last line again every 30 s, so a long silent step still shows.
    std::string shownText = "Checking the disc";
    std::string shownLine = progressLine(0.0, shownText);
    double shownFraction = 0.0;
    Uint64 shownAt = SDL_GetTicks();
    bool cancelled = false;
    do {
        SDL_Delay(500);
        if (g_interrupted && !cancelled) {
            cancelled = true;
            pipeline.cancel();
        }
        const std::array<StageState, kStageCount> stages = pipeline.stages();
        // Short of 1 until the build has succeeded.
        const double fraction = std::min(overallProgress(stages), 0.99);
        const std::string text = prepareStatus(stages);
        const Uint64 now = SDL_GetTicks();
        const bool moved = text != shownText || fraction - shownFraction >= 0.01;
        if (moved && now - shownAt >= 1000) {
            shownText = text;
            shownFraction = fraction;
            shownLine = progressLine(fraction, text);
            shownAt = now;
            printLine(shownLine);
        } else if (now - shownAt >= 30000) {
            shownAt = now;
            printLine(shownLine);
        }
    } while (pipeline.running());

    if (!pipeline.succeeded()) {
        const std::array<StageState, kStageCount> stages = pipeline.stages();
        if (stages[static_cast<size_t>(Stage::CheckDisc)].status == StageState::Status::Failed && !cancelled) {
            printLine(wrongInputLine("game", pipeline.error()));
        } else {
            for (const std::string &line : pipeline.log(6))
                printLine(line);
            printLine(pipeline.error());
        }
        return 1;
    }
    makeModFolders(workspace);
    printLine(progressLine(1.0, "Ready"));
    return 0;
}

// --play: starts a finished build with no window, and returns the game's exit status.
int playGame(const std::optional<std::filesystem::path> &checkout, const std::optional<Payload> &payload,
             const LauncherConfig &config, const std::vector<std::string> &gameArgs) {
    watchInterrupts();
    if (config.disc.empty()) {
        std::fprintf(stderr, "--play needs --disc\n");
        return 2;
    }
    const std::filesystem::path workspace = workspaceOf(config, payload, checkout);
    const std::filesystem::path repo = payload ? unpackedSource(workspace) : *checkout;
    if (payload)
        tidyFolders(workspace, repo);
    writeHdArtLocator(checkout, payload, repo, stderr);
    const BuiltFrom from{workspace, payload ? payload->version : std::string(), utf8Path(config.disc)};
    if (!launcherBuilt(repo, from)) {
        printLine("The game is not built for this disc yet. Run Set Up again.");
        return kExitNotBuilt;
    }
    makeModFolders(workspace);
    const std::vector<std::string> args = gameCommand(gamePath(repo), workspace, config.disc, gameArgs);
    // The game's log goes with the launcher's other logs: the logs folder, which a checkout's workspace is.
    const std::filesystem::path logs = logsFolder(workspace, payload.has_value());
    std::error_code ec;
    std::filesystem::create_directories(logs, ec);
    std::string error;
    keepPreviousLog(logs / "dq8.log");
    const int code = runProcessLogged(args, ChildEnvironment{}, logs / "dq8.log", g_interrupted, error);
    if (!error.empty()) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    return guestExitStatus(code);
}

// Shown when the launcher is not inside a DQ8Recomp source tree.
void drawNoRepo() {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ui::em(30.0f), 0.0f));
    ui::beginWindow("DQ8Recomp", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("The launcher has to sit in the DQ8Recomp folder, the one with setup.py and the "
                           "config folder, or be started with --repo and that folder's path.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0.0f, ui::em(0.6f)));
    if (ui::iconButton("Quit", ui::Icon::Close, true)) {
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&quit);
    }
    ImGui::End();
}
} // namespace

int main(int argc, char **argv) {
    const CommandLine cli = parseCommandLine(std::vector<std::string>(argv + 1, argv + argc));
    if (!cli.error.empty()) {
        std::fprintf(stderr, "%s\n", cli.error.c_str());
        return cli.help ? 0 : 2;
    }
    const std::string repoArg = cli.repo, previewDir = cli.previewDir, snapshotDir = cli.snapshotDir;
    LauncherConfig overrides;
    overrides.disc = cli.disc;
    overrides.workspace = cli.workspace;
    overrides.jobs = cli.jobs;
    const bool smoke = cli.smoke, build = cli.build;
    const bool snapshot = !snapshotDir.empty();
    const bool previewing = smoke || !previewDir.empty() || snapshot;

    SDL_SetAppMetadata("DQ8Recomp Launcher", "1.0", "org.dq8recomp.launcher");
    // A release builds from its payload; --repo picks a checkout over it.
    const std::optional<Payload> payload = repoArg.empty() ? findPayload() : std::nullopt;
    if (build || cli.prepare || cli.play) {
        SDL_Init(0);
        const std::optional<std::filesystem::path> repo = payload ? std::nullopt : findRepo(repoArg);
        if (!repo && !payload) {
            std::fprintf(stderr, "not inside a DQ8Recomp source tree; pass --repo\n");
            return 2;
        }
        int code = 0;
        if (build)
            code = headlessBuild(repo, payload, overrides);
        else if (cli.prepare)
            code = prepareGame(repo, payload, overrides);
        else
            code = playGame(repo, payload, overrides, cli.gameArgs);
        SDL_Quit();
        return code;
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return previewing ? 77 : 1;
    }
    SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | (previewing ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE);
    SDL_Window *window = SDL_CreateWindow("DQ8Recomp Launcher", kWidth, kHeight, flags);
    SDL_GPUDevice *device = SDL_CreateGPUDevice(
        SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_DXIL, false, nullptr);
    if (!window || !device || !SDL_ClaimWindowForGPUDevice(device, window)) {
        std::fprintf(stderr, "no window or GPU: %s\n", SDL_GetError());
        return previewing ? 77 : 1;
    }
    if (!previewing)
        SDL_SetWindowMinimumSize(window, 900, 640);
    gfx::setWindowIcon(window);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ui::loadFonts();
    ImGui_ImplSDL3_InitForSDLGPU(window);
    ImGui_ImplSDLGPU3_InitInfo init;
    init.Device = device;
    init.ColorTargetFormat = previewing ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
                                        : SDL_GetGPUSwapchainTextureFormat(device, window);
    init.MSAASamples = SDL_GPU_SAMPLECOUNT_1;
    ImGui_ImplSDLGPU3_Init(&init);
    {
        // A scaled desktop shows as the display scale; Retina density is ImGui's own.
        const float density = SDL_GetWindowPixelDensity(window), scale = SDL_GetWindowDisplayScale(window);
        ui::applyStyle(density > 0.0f && scale > 0.0f ? std::max(1.0f, scale / density) : 1.0f);
    }

    std::optional<std::filesystem::path> repo = payload ? std::nullopt : findRepo(repoArg);
    if (!repo && !payload && previewing)
        repo = std::filesystem::current_path();
    std::optional<LauncherApp> app;
    // Only a player's window saves: the smoke test and the screenshots must
    // leave launcher.ini and the game's settings alone.
    if (repo || payload)
        app.emplace(repo.value_or(std::filesystem::path()), payload, window, overrides, !previewing);

    int pixelWidth = 0, pixelHeight = 0;
    SDL_GetWindowSizeInPixels(window, &pixelWidth, &pixelHeight);
    SDL_GPUTexture *offscreen = nullptr;
    if (previewing) {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = static_cast<uint32_t>(pixelWidth);
        info.height = static_cast<uint32_t>(pixelHeight);
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        offscreen = SDL_CreateGPUTexture(device, &info);
    }

    // One frame into `target`, or into the window when it is null.
    const auto frame = [&](SDL_GPUTexture *target) {
        ImGui_ImplSDLGPU3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        if (app)
            app->draw();
        else
            drawNoRepo();
        ImGui::Render();
        ImDrawData *data = ImGui::GetDrawData();
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
        if (!commands)
            return;
        SDL_GPUTexture *swapchain = target;
        if (!swapchain && (!SDL_WaitAndAcquireGPUSwapchainTexture(commands, window, &swapchain, nullptr, nullptr) ||
                           !swapchain)) {
            SDL_SubmitGPUCommandBuffer(commands);
            return;
        }
        ImGui_ImplSDLGPU3_PrepareDrawData(data, commands);
        SDL_GPUColorTargetInfo color{};
        color.texture = swapchain;
        color.clear_color = SDL_FColor{0.03f, 0.04f, 0.12f, 1.0f};
        color.load_op = SDL_GPU_LOADOP_CLEAR;
        color.store_op = SDL_GPU_STOREOP_STORE;
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &color, 1u, nullptr)) {
            ImGui_ImplSDLGPU3_RenderDrawData(data, commands, pass);
            SDL_EndGPURenderPass(pass);
        }
        SDL_SubmitGPUCommandBuffer(commands);
    };

    int status = 0;
    const auto settle = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            SDL_Event event;
            while (SDL_PollEvent(&event))
                ImGui_ImplSDL3_ProcessEvent(&event);
            frame(offscreen);
        }
    };
    // The offscreen picture, saved under `dir`.
    const auto shoot = [&](const std::string &dir, const std::string &name) {
        if (dir.empty())
            return;
        std::error_code ec;
        std::filesystem::create_directories(utf8Path(dir), ec);
        std::vector<uint8_t> pixels = download(device, offscreen, uint32_t(pixelWidth), uint32_t(pixelHeight));
        SDL_Surface *surface =
            SDL_CreateSurfaceFrom(pixelWidth, pixelHeight, SDL_PIXELFORMAT_RGBA32, pixels.data(), pixelWidth * 4);
#if SDL_VERSION_ATLEAST(3, 4, 0)
        const std::string path = pathUtf8(utf8Path(dir) / (name + ".png"));
#else
        const std::string path = pathUtf8(utf8Path(dir) / (name + ".bmp"));
#endif
        if (!surface || !saveImage(surface, path)) {
            std::fprintf(stderr, "FAIL: could not save %s: %s\n", path.c_str(), SDL_GetError());
            status = 1;
        } else {
            std::printf("wrote %s\n", path.c_str());
        }
        SDL_DestroySurface(surface);
    };
    if (snapshot && app) {
        // The live pages: the tool check finished, nothing written anywhere.
        // Offscreen frames have no vsync, so the wait is in time, not frames.
        const Uint64 started = SDL_GetTicks();
        while (app->checkingTools() && SDL_GetTicks() - started < 30000) {
            settle(1);
            SDL_Delay(20);
        }
        for (const auto &[page, name] :
             {std::pair{Page::Disc, "live-disc"}, std::pair{Page::Tools, "live-tools"},
              std::pair{Page::Setup, "live-setup"}, std::pair{Page::Picture, "live-picture"}}) {
            app->setPage(page);
            settle(12);
            shoot(snapshotDir, name);
        }
    } else if (previewing) {
        for (int index = 0; index < static_cast<int>(Preview::Count); ++index) {
            const auto preview = static_cast<Preview>(index);
            app->showPreview(preview);
            settle(12);
            shoot(previewDir, previewName(preview));
            const bool packPanel = preview == Preview::HdArtImport || preview == Preview::HdArtImportReplace ||
                                   preview == Preview::HdArtExport || preview == Preview::HdArtPublishing;
            if (packPanel && app->packScrollLeft() > 0.5f) {
                std::fprintf(stderr, "FAIL: %s leaves %.0f px below the page\n", previewName(preview),
                             app->packScrollLeft());
                status = 1;
            }
        }
        if (status == 0)
            std::printf("PASS: launcher preview drew every page\n");
    } else {
        bool running = true;
        while (running) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                ImGui_ImplSDL3_ProcessEvent(&event);
                if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                    running = false;
                if (app)
                    app->handleEvent(event);
            }
            if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
                SDL_Delay(50);
                continue;
            }
            frame(nullptr);
        }
    }

    app.reset();
    if (offscreen)
        SDL_ReleaseGPUTexture(device, offscreen);
    ImGui_ImplSDLGPU3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_ReleaseWindowFromGPUDevice(device, window);
    SDL_DestroyGPUDevice(device);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return status;
}
