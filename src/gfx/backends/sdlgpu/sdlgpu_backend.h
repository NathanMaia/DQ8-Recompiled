// SDL3 GPU implementation of ps2xRuntime's GSRasterBackend.
//
// Draws through the host graphics pipeline into render targets held as GPU
// textures at a configurable resolution scale, with GS local memory as the
// backing store rather than the drawing destination.
#pragma once

#include "runtime/gs/gs_backend.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"
#include "gfx/gs/gs_button_icons.h"
#include "gfx/gs/gs_hd_hud.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dq8::gfx {

class SdlPadInput;

struct SdlGpuStats {
    uint64_t presents = 0u;
    // Local-to-local transfers done on the GPU, not through local memory.
    uint64_t gpuLocalCopies = 0u;
    // Frames shown straight from a render target, with no readback or CPU
    // compose, versus ones that had to be composed on the CPU first.
    uint64_t nativePresents = 0u;
    uint64_t composedPresents = 0u;
    uint64_t gpuComposedPresents = 0u;
    // Host->local transfers, which is how a movie frame arrives: DQ8 uploads
    // one per 16x16 tile, ~900 per frame.
    uint64_t transfersBegun = 0u;
    uint64_t transferBytes = 0u;
    uint64_t transferFlushes = 0u;

    uint64_t primitivesSubmitted = 0u;
    uint64_t primitivesDrawn = 0u;
    uint64_t trianglesDrawn = 0u;
    uint64_t batches = 0u;
    uint64_t renderPasses = 0u;
    uint64_t drawCalls = 0u;

    // Places where GS semantics are approximated rather than reproduced. Each
    // one is a known gap; a nonzero count says how much a scene depends on it.
    uint64_t inexactBlends = 0u;
    // Blends whose source factor exceeds 1.0 because the GS divides alpha by
    // 128, not 255. A fixed-point colour attachment clamps blend factors to
    // [0,1], so these saturate; a floating-point render target would carry them.
    uint64_t saturatedBlendFactors = 0u;
    // Blends weighted by destination alpha. The same /128 scale applies, but
    // the value lives in the render target where the shader cannot reach it,
    // so the factor comes out at 128/255 of what the GS would use.
    uint64_t destinationAlphaFactors = 0u;
    uint64_t partialChannelMasks = 0u;
    uint64_t destinationAlphaTests = 0u;
    uint64_t alphaFailModes = 0u;
    uint64_t disabledColorClamps = 0u;
    uint64_t texturedPrimitives = 0u;
    uint64_t untranslatedTextures = 0u;
    // Primitives drawn with the anisotropic filter (SdlGpuAnisotropy). Counts the
    // requests: a framebuffer-fetch device draws them with the plain shader.
    uint64_t anisotropicDraws = 0u;
    // ScaleFX results rewritten (their passes recorded), not cache hits.
    uint64_t scaleFxRenders = 0u;
    // CRT filter (sdlgpu_crt.h): pictures filtered, pictures shown plain because the filter
    // failed, and the failure warnings printed (one per failed attempt, not per frame).
    uint64_t crtFrames = 0u;
    uint64_t crtFallbacks = 0u;
    uint64_t crtWarnings = 0u;
    // HD text font textures built: each is a full re-render of a text atlas
    // (sdlgpu_hdfont.h). Lookups that find one already built do not count.
    uint64_t hdFontBuilds = 0u;
    // HD HUD atlas (sdlgpu_hdfont.h): texture serials whose texels were read back
    // from local memory to be recognised, HD textures built, and sprite draws
    // that took the HD texture. A read is one per serial, not one per draw.
    uint64_t hdHudReads = 0u;
    uint64_t hdHudBuilds = 0u;
    uint64_t hdHudDraws = 0u;
    // HD texture pack (sdlgpu_texpack.h): sprites drawn from a replacement, region reads
    // made to key a region whose tile hashes were unknown, replacement textures uploaded,
    // and regions captured.
    uint64_t hdTextureDraws = 0u;
    uint64_t hdTextureReads = 0u;
    uint64_t hdTextureUploads = 0u;
    uint64_t hdTextureCaptures = 0u;
    // Regions the GPU owns texels of, keyed without reading them back first (hdTexRegionKey).
    // Shortcuts: keyed from local memory, with no replacement for that key, so no read at all.
    // Provisional reads: the local key was looked up. Precheck reads: it had a replacement, and
    // the texels were read for real. Local-copy reads: a GPU local copy wrote the region, so it
    // is read for real. Checks and check mismatches: DQ8_GFX_CHECK_HD_KEYS, see hdTexRegionKey.
    uint64_t hdTextureKeyShortcuts = 0u;
    uint64_t hdTextureKeyProvisionalReads = 0u;
    uint64_t hdTextureKeyPrecheckReads = 0u;
    uint64_t hdTextureKeyLocalCopyReads = 0u;
    uint64_t hdTextureKeyChecks = 0u;
    uint64_t hdTextureKeyCheckMismatches = 0u;
    // HD button icons (sdlgpu_hdicons.h): sprites over an icon cell drawn from its HD icon.
    uint64_t hdIconDraws = 0u;
    // Replacement textures freed to make room for another, and PNGs refused for their size
    // or budget, or that did not decode or upload.
    uint64_t hdTextureEvictions = 0u;
    uint64_t hdTextureDecodeFailures = 0u;
    uint64_t secondaryDisplayCircuits = 0u;
    // Alpha-only replays of a strict depth test, widened to pass at equal depth:
    // an equal-depth fragment that failed the colour pass can still write alpha.
    uint64_t widenedAlphaReplays = 0u;
    // Host writes that skipped resolving the pages their rectangle covers, then
    // met a draw or another transfer before their last pixel: the part not yet
    // written comes from local memory, which can be older than the GPU's copy.
    uint64_t interruptedCoveredTransfers = 0u;

    uint64_t colorResolves = 0u;
    uint64_t colorRefreshes = 0u;
    uint64_t resolvedPixels = 0u;
    uint64_t refreshedPixels = 0u;
    uint64_t surfacesCreated = 0u;
    uint64_t pipelinesCreated = 0u;

    uint64_t textureLookups = 0u;
    uint64_t textureHits = 0u;
    uint64_t textureBuilds = 0u;
    uint64_t textureInvalidations = 0u;
    uint64_t textureInvalidationsFromDraw = 0u;
    uint64_t textureInvalidationsFromHostWrite = 0u;
    uint64_t textureEvictions = 0u;
    uint64_t texelsExpanded = 0u;
    uint64_t texturePartialUpdates = 0u;
    uint64_t texelsUpdated = 0u;
    uint64_t texturesFromRenderTargets = 0u;
    // Of those, the indexed textures built on the GPU from their target.
    uint64_t texturesExpandedFromTargets = 0u;
    // Textured draws that bound a live render target instead of rebuilding a
    // native-resolution copy of it.
    uint64_t texturesFromLiveTargets = 0u;
    // Draws that sample their own target use a snapshot or local-memory copy.
    uint64_t textureFeedbackHazards = 0u;
    // Ordered target snapshots, including padded samples of other live targets.
    uint64_t feedbackCopies = 0u;

    double textureHitRate() const {
        return textureLookups == 0u ? 0.0
                                    : static_cast<double>(textureHits) /
                                          static_cast<double>(textureLookups);
    }

    double averageTrianglesPerDraw() const {
        return drawCalls == 0u ? 0.0
                               : static_cast<double>(trianglesDrawn) /
                                     static_cast<double>(drawCalls);
    }
};

// Where presentation time went, summed since the backend was created, in nanoseconds
// except for the frame count.
struct SdlGpuPresentTimings {
    // Game frames shown in the window. Overlay-only refreshes are not counted.
    uint64_t frames = 0u;
    // Time spent showing frames (DisplayPreparedPresentation).
    uint64_t displayNanos = 0u;
    // Time waiting for the GPU to finish earlier work: a presentation being
    // recycled, or the previous picture still on screen.
    uint64_t gpuWaitNanos = 0u;
    // Time waiting for a swapchain image.
    uint64_t swapchainWaitNanos = 0u;
};

// The GPU device's name and driver, as the driver reports them. Single line each.
struct SdlGpuDeviceInfo {
    std::string name;
    std::string driver;
};

class SdlGpuBackend final : public GSRasterBackend {
public:
    SdlGpuBackend();
    ~SdlGpuBackend() override;

    SdlGpuBackend(const SdlGpuBackend &) = delete;
    SdlGpuBackend &operator=(const SdlGpuBackend &) = delete;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void SubmitMany(const GSPrimitiveBatch *const *batches, size_t count) override;
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;
    bool SupportsPreparedPresentation() const override { return true; }
    GSPresentationTicket PreparePresentation(const GSPresentationRequest &request) override;
    PresentationFrame DisplayPreparedPresentation(const GSPresentationTicket &ticket) override;
    void CancelPreparedPresentations() noexcept override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // Internal render resolution, as a multiple of the GS's own. Changing it
    // discards every render target, so it is set once at startup in practice.
    void setResolutionScale(uint32_t scale);
    uint32_t resolutionScale() const;
    // A change while the game runs: the next PreparePresentation, which is
    // ordered with the GS work, resolves the targets and rebuilds them.
    void requestResolutionScale(uint32_t scale);
    // The scale in use; any thread, without the backend lock.
    uint32_t activeResolutionScale() const;
    // Xbox or Nintendo art over the button atlas, or Original for the PS2 art.
    // Any thread; the next presentation applies it, as with the scale, and
    // textures built from the atlas after that carry the new cells.
    void requestButtonIcons(GsButtonIcons style);
    // Tests only: treats any 256x256 8-bit texture as the button atlas.
    void setButtonIconsAnyAtlasForTests(bool any);
    // Tests only: any 512x512 4-bit half-table texture counts as the game's text
    // atlas, and the HD font takes its glyphs from these bytes, not the system's.
    void setHdFontAnyAtlasForTests(bool any);
    void setHdFontFontsForTests(std::vector<uint8_t> primary, std::vector<uint8_t> symbols);
    // Tests only: every 256x256 8-bit atlas is recognised as `set` (the HD HUD
    // draws its cells), and the HD HUD takes its glyphs from these bytes.
    void setHdHudAnyAtlasForTests(bool any, HdHudSet set = HdHudSet::Menu);
    void setHdHudFontForTests(std::vector<uint8_t> bytes);

    // Opens a window and claims it for the GPU device. Present() then composes
    // straight into the swapchain and reports BackendNative, so the frame never
    // makes a round trip through host memory.
    bool openWindow(const char *title, uint32_t width, uint32_t height, std::string &error);
    bool hasWindow() const;
    // Install before execution. The callback reads a thread-safe game counter.
    using CompletedRenderCounter = uint64_t (*)();
    void setCompletedRenderCounter(CompletedRenderCounter counter);
    // The game's Screen Size option for SdlGpuAspect::Auto, read on the
    // presenting thread: 1 for 16:9, 0 for 4:3, -1 unknown.
    using GameWidescreenQuery = int (*)();
    void setGameWidescreenQuery(GameWidescreenQuery query);
    int gameWidescreen() const;
    // Pumps SDL events into the overlay and the pad, and redraws the overlay
    // over the last frame while the game shows none. Returns false when the
    // window wants to close.
    bool pumpEvents();
    // Host keyboard/gamepad state in the runtime's pad encoding, sampled by
    // pumpEvents. Only meaningful when this backend owns the window.
    void hostPadState(uint32_t &held, uint32_t &pressed, uint32_t &sticks) const;

    // The rest belongs to the thread that opened the window. The overlay must
    // outlive its installation; install null before destroying it.
    void setOverlay(SdlGpuOverlay *overlay);
    void setDisplayOptions(const SdlGpuDisplayOptions &options);
    const SdlGpuDisplayOptions &displayOptions() const;
    // Tests only: makes the CRT filter fail on every frame, for the fallback tests. Called from
    // the thread that owns the window, as setDisplayOptions is.
    void setCrtFailureForTests(bool fail);
    // Tests only: makes the CRT textures fail to be made, for the fallback tests.
    void setCrtTextureFailureForTests(bool fail);
    // Tests only: whether the CRT filter holds any textures.
    bool crtResourcesHeldForTests() const;
    // HD texture pack (sdlgpu_texpack.h). The folder holds regioes.txt and the replacement
    // PNGs; the capture folder receives each declared region the game draws, as RGBA8.
    // Changing either, or the loading mode, drops the pack's textures first.
    void setHdTexturePackFolder(const std::string &folder);
    void setHdTextureCaptureFolder(const std::string &folder);
    // Decodes and uploads at once, with no frame budget: replays, where a frame must not
    // depend on when the loader thread finished.
    void setHdTextureSynchronous(bool synchronous);
    // Asks for the pack to be looked at again, taken when the next frame starts: the PNGs that were
    // missing or refused are looked for again, and a regions file that changed is read again with
    // the pack made anew. Textures on the GPU are kept. A sprite keeps the replacement it was given
    // when it was submitted. Called from the UI, as setDisplayOptions is.
    void requestHdTexturePackRefresh();
    // Asks for the whole pack to be read again, taken when the next frame starts: the pack is dropped
    // with its textures, so every PNG is read anew, and a PNG replaced on disk shows. Unlike the refresh,
    // textures on the GPU are not kept. A sprite submitted before the request keeps the replacement it
    // was given. Called from the UI, as requestHdTexturePackRefresh is.
    void requestHdTexturePackReload();
    // Tests only: how many times requestHdTexturePackReload has been called.
    uint64_t hdTextureReloadRequestsForTests() const;
    // Tests only: the pack's budgets in bytes, the decode reservation, the upload per frame
    // and the GPU cache. Kept here, so a pack made later has them too.
    void setHdTextureLimitsForTests(uint64_t decodeBytes, uint64_t uploadBytesPerFrame,
                                    uint64_t cacheBytes);
    // Tests only: while paused, the loader thread decodes nothing and queued requests wait.
    // waitHdTextureLoaderForTests returns once the loader is idle (see SdlGpuTexturePack).
    void setHdTextureLoaderPausedForTests(bool paused);
    void waitHdTextureLoaderForTests();
    // Submits or clears an external HD replacement video frame (RGBA8, alpha=0x80).
    // Safe to call from the EE/MPEG thread.
    void submitHdVideoFrame(const uint8_t *rgba, uint32_t width, uint32_t height, uint64_t generation);
    void clearHdVideoFrame();
    // False when the window cannot present in that mode; VSync is used instead.
    bool supportsPresentMode(SDL_GPUPresentMode mode) const;
    SDL_Window *window() const;
    SDL_GPUDevice *gpuDevice() const;
    SDL_GPUTextureFormat windowTextureFormat() const;
    SdlPadInput &padInput();
    // Where the game picture was drawn at the last frame, in window pixels.
    SdlGpuRect displayRect() const;
    // Delivers the next frame shown: the game picture as displayed, or the
    // whole window with the overlay.
    void requestCapture(bool withOverlay, SdlGpuCaptureCallback done);

    bool deviceReady() const;
    std::string driverName() const;
    // The device's name and driver, for the session log. Takes the backend lock, as
    // driverName does. Empty strings when there is no device or SDL is older than 3.4.
    SdlGpuDeviceInfo deviceInfo() const;
    // Counters of the presentation path. Any thread, without the backend lock.
    SdlGpuPresentTimings presentTimings() const;
    // SDL's video backend -- "wayland", "x11", "offscreen".
    std::string videoDriverName() const;
    std::string lastError() const;
    SdlGpuStats stats() const;
    void resetStats();

private:
    friend std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error);

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// Returns null and fills `error` when SDL cannot create a GPU device.
std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error);

} // namespace dq8::gfx
