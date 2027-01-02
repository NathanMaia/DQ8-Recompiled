#include "gfx/backends/sdlgpu/sdlgpu_backend.h"

#include "diag/redact.h"
#include "gfx/backends/sdlgpu/sdlgpu_crt.h"
#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_hdfont.h"
#include "gfx/backends/sdlgpu/sdlgpu_hdicons.h"
#include "gfx/backends/sdlgpu/sdlgpu_scalefx.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "gfx/backends/sdlgpu/sdlgpu_texpack.h"
#include "gfx/backends/sdlgpu/sdlgpu_textures.h"
#include "gfx/backends/sdlgpu/sdlgpu_video.h"
#include "gfx/gs/gs_anisotropy.h"
#include "gfx/gs/gs_sprite_map.h"
#include "gfx/gs/gs_state.h"
#include "gfx/gs/gs_transfer.h"
#include "gfx/gs/gs_video_detect.h"
#include "gfx/gs/gs_vram.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Debug accounting published by ps2xRuntime's GIF frontend (gs_frontend.cpp).
// Declared here rather than in a header so measuring costs no rebuild of the
// recompiled corpus, which includes those headers.
extern "C++" {
extern std::atomic<bool> g_gsFrontendTiming;
extern std::atomic<uint64_t> g_gsFrontendPacketNanos;
extern std::atomic<uint64_t> g_gsFrontendPacketCount;
extern std::atomic<uint64_t> g_gsUploadNativeNanos;
extern std::atomic<uint64_t> g_gsUploadNativeCount;
extern std::atomic<uint64_t> g_gsFrontendCulledZero;
}

// The movie and EE counters live in ps2xRuntime's MPEG stub and EE scheduler.
// The GS dump tools, which have neither, define them in guest_stubs.cpp: a
// weak definition here would do for GCC and Clang, but MSVC has none, and a
// second one breaks the game's link there.
extern "C++" {
extern std::atomic<uint64_t> g_mpegGetPictureNanos;
extern std::atomic<uint64_t> g_mpegGetPictureCount;
extern std::atomic<uint64_t> g_mpegWriteFrameNanos;
extern std::atomic<uint64_t> g_mpegWriteFrameCount;
extern std::atomic<uint64_t> g_mpegDemuxNanos;
extern std::atomic<uint64_t> g_mpegDemuxCount;
extern std::atomic<uint64_t> g_mpegDemuxRefusedCount;
extern std::atomic<uint64_t> g_mpegPendingEsPeakBytes;
extern std::atomic<uint64_t> g_eeGuestDispatchCount;
extern std::atomic<uint64_t> g_eeTransferThrowCount;
extern std::atomic<uint64_t> g_eeTransferSuspendCount;
extern std::atomic<uint64_t> g_eeRunLoopIterations;
extern std::atomic<uint64_t> g_eeRunLoopResumeCount;
extern std::atomic<uint64_t> g_eeProcessPendingEventsCount;
extern std::atomic<uint64_t> g_eeEnterGuestCount;
extern std::atomic<uint32_t> g_mpegDemuxThreadId;
extern std::atomic<uint32_t> g_mpegGetPictureThreadId;
extern std::atomic<uint64_t> g_eeVu0Calls;
extern std::atomic<uint64_t> g_eeVu0Nanos;
extern std::atomic<uint64_t> g_eeVifFlushCalls;
extern std::atomic<uint64_t> g_eeVifFlushNanos;
extern std::atomic<uint64_t> g_eeDispatchBranchCalls;
extern std::atomic<uint64_t> g_eeCheckpointCalls;
extern std::atomic<uint64_t> g_eeDmaChainCalls;
extern std::atomic<uint64_t> g_eeDmaChainNanos;
extern std::atomic<uint64_t> g_vu1StageBusyNanos;
extern std::atomic<uint64_t> g_vu1StageWaitNanos;
extern std::atomic<uint64_t> g_eeWaitEventNanos;
extern std::atomic<uint64_t> g_vif1UnpackNanos;
extern std::atomic<uint64_t> g_vif1UnpackFastCalls;
extern std::atomic<uint64_t> g_vif1UnpackSlowCalls;
extern std::atomic<uint64_t> g_vif1MpgCalls;
extern std::atomic<uint64_t> g_vif1MpgSameCalls;
extern std::atomic<uint64_t> g_vu1CompNanos;
extern std::atomic<uint64_t> g_vu1CompCalls;
extern std::atomic<uint64_t> g_vu1CompPairs;
extern std::atomic<uint64_t> g_vu1InterpNanos;
extern std::atomic<uint64_t> g_vu1InterpCalls;
extern std::atomic<uint64_t> g_vu1InterpPairs;
extern std::atomic<uint64_t> g_vu1ExactUpperCalls;
extern std::atomic<uint64_t> g_gifSubmitDirectCalls;
extern std::atomic<uint64_t> g_gifSubmitQueuedCalls;
}

namespace dq8::gfx {

namespace {

// DQ8_GFX_SCREENSHOT_DIR makes the runtime latch CPU-composed pixels, so the
// paths that would skip or discard that compose have to stand down.
bool gsScreenshotEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_SCREENSHOT_DIR");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

// DQ8_GFX_STATS_EVERY=N prints a counter delta every N presented frames; zero
// when unset. The timing behind those numbers is only taken when it is set.
uint32_t statsInterval() {
    static const uint32_t interval = [] {
        const char *value = std::getenv("DQ8_GFX_STATS_EVERY");
        const uint32_t every = value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        g_gsFrontendTiming.store(every != 0u, std::memory_order_relaxed);
        return every;
    }();
    return interval;
}

// SDL3 GPU normalises every backend onto a Y-up clip space, so a GS window
// coordinate (Y down from the top-left) is flipped on the way out of the
// vertex shader. Verified by sdlgpu_raster_tests' orientation case, which
// fails loudly rather than mirroring the image if this is wrong.
constexpr float kClipYDirection = -1.0f;

// GS samples at integer window coordinates; the host samples at n + 0.5.
// Without this shift, bilinear copies mix adjacent texels and corrupt the
// channel-shuffle passes which reinterpret framebuffer pixels as CT16.
constexpr float kSampleOffset = 0.5f;

uint32_t depthMaximumForPsm(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return 0xffffu;
    case GS_PSM_Z24:
        return 0xffffffu;
    case GS_PSM_Z32:
    default:
        return 0xffffffffu;
    }
}

// FBMSK masks individual bits; a host colour write mask is per channel. A
// channel is dropped only when every one of its bits is masked, and a partial
// mask is counted so a scene that depends on one is visible in the stats.
uint8_t colorWriteMaskFromFbmsk(uint32_t fbmsk, bool &partial) {
    uint8_t mask = 0u;
    partial = false;
    const uint32_t channels[4] = {fbmsk & 0xffu, (fbmsk >> 8u) & 0xffu,
                                  (fbmsk >> 16u) & 0xffu, (fbmsk >> 24u) & 0xffu};
    const uint8_t flags[4] = {SDL_GPU_COLORCOMPONENT_R, SDL_GPU_COLORCOMPONENT_G,
                              SDL_GPU_COLORCOMPONENT_B, SDL_GPU_COLORCOMPONENT_A};
    for (int i = 0; i < 4; ++i) {
        if (channels[i] == 0xffu)
            continue;
        if (channels[i] != 0u)
            partial = true;
        mask |= flags[i];
    }
    return mask;
}

struct FeedbackPadding {
    // The column tail and bottom row are separate: their bounding rectangle
    // would include source pixels still owned by the GPU.
    GsRegion uploads[2];
    bool rightColumn = false;

    bool operator==(const FeedbackPadding &other) const {
        auto sameRegion = [](const GsRegion &a, const GsRegion &b) {
            return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
        };
        return rightColumn == other.rightColumn &&
               sameRegion(uploads[0], other.uploads[0]) &&
               sameRegion(uploads[1], other.uploads[1]);
    }
};

struct DrawBatch {
    GsSurface *color = nullptr;
    GsSurface *depth = nullptr;
    GsPipelineKey pipeline{};
    GsVertexUniforms vertexUniforms{};
    GsFragmentUniforms fragmentUniforms{};
    SDL_GPUTexture *texture = nullptr;
    bool usesBlendConstant = false;
    float blendConstant = 0.0f;
    SDL_Rect scissor{};
    GsRegion written{};
    GsRegion overwritten{};
    GsPageSet writtenPages{};
    uint32_t firstVertex = 0u;
    uint32_t vertexCount = 0u;
    // A live target sampled directly. Its texture is bound when the batch is
    // flushed, after any queued draws into it.
    GsSurface *source = nullptr;
    // Samples its own colour target through a snapshot, which the flush takes
    // before this batch when `snapshot` is set and otherwise shares with the
    // batch before it.
    bool feedback = false;
    bool snapshot = false;
    GsRegion snapshotRegion{};
    uint32_t snapshotWidth = 0u;
    uint32_t snapshotHeight = 0u;
    FeedbackPadding snapshotPadding{};
    uint32_t snapshotTailOffset = 0u;
    uint32_t snapshotTailBytes = 0u;

    // Everything except the vertex range; two consecutive primitives with the
    // same answer here can share one draw call. One that needs a snapshot of
    // its own starts a new batch.
    bool sameStateAs(const DrawBatch &other) const {
        return !other.snapshot && feedback == other.feedback && source == other.source &&
               color == other.color && depth == other.depth &&
               pipeline == other.pipeline && texture == other.texture &&
               usesBlendConstant == other.usesBlendConstant &&
               blendConstant == other.blendConstant &&
               scissor.x == other.scissor.x && scissor.y == other.scissor.y &&
               scissor.w == other.scissor.w && scissor.h == other.scissor.h &&
               std::memcmp(&vertexUniforms, &other.vertexUniforms,
                           sizeof(vertexUniforms)) == 0 &&
               std::memcmp(&fragmentUniforms, &other.fragmentUniforms,
                           sizeof(fragmentUniforms)) == 0;
    }
};

GsRegion primitiveBounds(const GSPrimitiveBatch &batch) {
    const GSContext &context = batch.state.context;
    const GsRegion scissor{context.scissor.x0, context.scissor.y0,
                          context.scissor.x1 + 1u, context.scissor.y1 + 1u};
    const float offsetX = static_cast<float>(context.xyoffset.ofx) / 16.0f;
    const float offsetY = static_cast<float>(context.xyoffset.ofy) / 16.0f;
    float minX = batch.vertices[0].x - offsetX, maxX = minX;
    float minY = batch.vertices[0].y - offsetY, maxY = minY;
    for (uint8_t i = 0u; i < batch.vertexCount; ++i) {
        const float x = batch.vertices[i].x - offsetX;
        const float y = batch.vertices[i].y - offsetY;
        if (!std::isfinite(x) || !std::isfinite(y))
            return scissor;
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x);
        maxY = std::max(maxY, y);
    }
    // Include point/line expansion and fractional edges at every render scale.
    auto clipped = [](float value, uint32_t low, uint32_t high) {
        return static_cast<uint32_t>(std::clamp(value, static_cast<float>(low),
                                               static_cast<float>(high)));
    };
    return {clipped(std::floor(minX) - 1.0f, scissor.x0, scissor.x1),
            clipped(std::floor(minY) - 1.0f, scissor.y0, scissor.y1),
            clipped(std::ceil(maxX) + 1.0f, scissor.x0, scissor.x1),
            clipped(std::ceil(maxY) + 1.0f, scissor.y0, scissor.y1)};
}

GsRegion opaqueSpriteBounds(const GSPrimitiveBatch &batch, const GsSurface &surface,
                            const GsTestState &test) {
    const auto &state = batch.state;
    const auto &context = state.context;
    if (surface.scale != 1u || surface.psm != GS_PSM_CT32 ||
        state.prim.type != GS_PRIM_SPRITE || batch.vertexCount != 2u ||
        state.prim.tme || state.prim.abe ||
        context.frame.fbmsk != 0u || test.destinationAlphaTestEnabled ||
        (test.alphaTestEnabled && test.alphaTest != kAlphaAlways) ||
        (test.depthTestEnabled && test.depthTest != kDepthAlways))
        return {};

    const double x0 = batch.vertices[0].x - context.xyoffset.ofx / 16.0;
    const double y0 = batch.vertices[0].y - context.xyoffset.ofy / 16.0;
    const double x1 = batch.vertices[1].x - context.xyoffset.ofx / 16.0;
    const double y1 = batch.vertices[1].y - context.xyoffset.ofy / 16.0;
    for (double value : {x0, y0, x1, y1})
        if (!std::isfinite(value) || std::floor(value) != value) return {};
    auto clipped = [](double value, uint32_t low, uint32_t high) {
        return static_cast<uint32_t>(std::clamp(value, double(low), double(high)));
    };
    return {clipped(std::min(x0, x1), context.scissor.x0, context.scissor.x1 + 1u),
            clipped(std::min(y0, y1), context.scissor.y0, context.scissor.y1 + 1u),
            clipped(std::max(x0, x1), context.scissor.x0, context.scissor.x1 + 1u),
            clipped(std::max(y0, y1), context.scissor.y0, context.scissor.y1 + 1u)};
}

// True when a width x height display of this surface shows a page that only another surface
// holds on the GPU. The surface's texture is stale there, so local memory has to supply it.
bool showsHeldPages(const GsSurface &surface, uint32_t width, uint32_t height) {
    if (surface.heldPages.none())
        return false;
    GsPageSet shown;
    gsMarkPages(shown, surface.base, surface.bufferWidth, surface.psm, width, height);
    return (surface.heldPages & shown).any();
}

// The page cells a region touches, in pages of the format: the frame base is page aligned.
GsRegion pageCells(const GsRegion &region, uint32_t psm) {
    const GsPageExtent extent = gsPageExtent(psm);
    return {region.x0 / extent.width, region.y0 / extent.height,
            (region.x1 - 1u) / extent.width + 1u, (region.y1 - 1u) / extent.height + 1u};
}

bool samplesFitSurface(const GSPrimitiveBatch &batch, const GsSurface &surface,
                       GsRegion *coverage = nullptr) {
    const auto &state = batch.state;
    if (!coverage && state.textureWidth <= surface.width && state.textureHeight <= surface.height)
        return true;
    if (!state.prim.fst)
        return false;
    const auto clamp = gsDecodeClamp(state.context.clamp);
    if (clamp.wrapU > kWrapClamp || clamp.wrapV > kWrapClamp)
        return false;
    double minU = batch.vertices[0].u / 16.0, maxU = minU;
    double minV = batch.vertices[0].v / 16.0, maxV = minV;
    for (uint8_t i = 1u; i < batch.vertexCount; ++i) {
        minU = std::min(minU, batch.vertices[i].u / 16.0);
        maxU = std::max(maxU, batch.vertices[i].u / 16.0);
        minV = std::min(minV, batch.vertices[i].v / 16.0);
        maxV = std::max(maxV, batch.vertices[i].v / 16.0);
    }
    // How the fragment shader samples at a scale above 1: a draw on the
    // native grid samples each GS pixel at its own position, as the GS does;
    // any other bilinear draw filters the target's physical texels.
    const double scale = std::max(surface.scale, 1u);
    const uint32_t framePsm = state.context.frame.psm;
    const bool nativeGrid = scale > 1.0 &&
        (!state.linearFilter || framePsm == GS_PSM_CT16 || framePsm == GS_PSM_CT16S);
    const bool physicalTaps = scale > 1.0 && state.linearFilter && !nativeGrid;
    double nativeMinU = minU, nativeMaxU = maxU, nativeMinV = minV, nativeMaxV = maxV;
    if (state.prim.type == GS_PRIM_SPRITE) {
        // Sprite edges are exclusive. Check the samples actually covered,
        // including subpixels at higher scales, rather than the unused far edge.
        // The vertex shader moves geometry half a host pixel, so host pixel h
        // is covered from h = ceil(x * scale) and samples GS position h / scale.
        const auto &a = batch.vertices[0];
        const auto &b = batch.vertices[1];
        auto range = [&](double p0, double p1, double t0, double t1, uint32_t clip0, uint32_t clip1,
                         double &lo, double &hi, double &nativeLo, double &nativeHi) {
            if (p0 == p1 || !std::isfinite(p0) || !std::isfinite(p1)) return false;
            const double first = std::max(std::ceil(std::min(p0, p1) * scale), clip0 * scale);
            const double last = std::min(std::ceil(std::max(p0, p1) * scale) - 1.0,
                                         (clip1 + 1.0) * scale - 1.0);
            if (first > last) return false;
            auto sample = [&](double pixel) {
                const double position = nativeGrid ? std::floor(pixel / scale) : pixel / scale;
                return t0 + (t1 - t0) * (position - p0) / (p1 - p0);
            };
            lo = std::min(sample(first), sample(last));
            hi = std::max(sample(first), sample(last));
            // Where the GS's own samples end, at each covered GS pixel's
            // position: a bound the upscaled sub-pixels past it may clamp to.
            const auto native = [&](double pixel) {
                return t0 + (t1 - t0) * (std::floor(pixel / scale) - p0) / (p1 - p0);
            };
            nativeLo = std::min(native(first), native(last));
            nativeHi = std::max(native(first), native(last));
            return true;
        };
        const auto &c = state.context;
        if (!range(a.x - c.xyoffset.ofx / 16.0, b.x - c.xyoffset.ofx / 16.0,
                   a.u / 16.0, b.u / 16.0, c.scissor.x0, c.scissor.x1, minU, maxU, nativeMinU, nativeMaxU) ||
            !range(a.y - c.xyoffset.ofy / 16.0, b.y - c.xyoffset.ofy / 16.0,
                   a.v / 16.0, b.v / 16.0, c.scissor.y0, c.scissor.y1, minV, maxV, nativeMinV, nativeMaxV))
            return false;
    }
    auto fits = [&](double lo, double hi, double nativeLo, double nativeHi, uint32_t size,
                    uint32_t extent, GsWrapMode mode, uint32_t &first, uint32_t &end) {
        if (physicalTaps) {
            // The two physical texels about position * scale - 0.5, as GS
            // texels. A 1:1 copy lands exactly on a texel, leaving the next
            // one no weight: not a tap.
            lo = std::floor(std::floor(lo * scale - 0.5) / scale);
            hi = std::floor(std::ceil(hi * scale - 0.5 - 1.0 / 256.0) / scale);
            // Sub-pixels past the GS's last sample can reach a texel beyond
            // the target the GS never reads. The shader clamps them to the
            // bound texture, so they only count when the GS's own taps
            // already leave the target.
            if (std::floor(nativeLo - 0.5) >= 0.0)
                lo = std::max(lo, 0.0);
            if (std::ceil(nativeHi - 0.5) < extent)
                hi = std::min(hi, double(extent) - 1.0);
        } else if (state.linearFilter) {
            lo = std::floor(lo - 0.5);
            hi = std::ceil(hi - 0.5);
        } else {
            // The shader's point-sample bias.
            lo = std::floor(lo);
            hi = std::floor(hi + 1.0 / 256.0);
        }
        if (mode == kWrapClamp) {
            lo = std::clamp(lo, 0.0, double(size - 1u));
            hi = std::clamp(hi, 0.0, double(size - 1u));
        } else {
            if (std::floor(lo / size) != std::floor(hi / size)) {
                lo = 0.0;
                hi = size - 1u;
            } else {
                const double wrap = std::floor(lo / size) * size;
                lo -= wrap;
                hi -= wrap;
            }
        }
        first = uint32_t(lo);
        end = uint32_t(hi) + 1u;
        return lo >= 0.0 && hi < extent;
    };
    GsRegion taps;
    const bool fitsU = fits(minU, maxU, nativeMinU, nativeMaxU, std::max<uint16_t>(state.textureWidth, 1u),
                           surface.width, clamp.wrapU, taps.x0, taps.x1);
    const bool fitsV = fits(minV, maxV, nativeMinV, nativeMaxV, std::max<uint16_t>(state.textureHeight, 1u),
                           surface.height, clamp.wrapV, taps.y0, taps.y1);
    if (coverage) *coverage = taps;
    return fitsU && fitsV;
}

// The pixels a draw can write: exact for a sprite, where the vertex
// shader's half-pixel shift covers [ceil(x0 * scale), ceil(x1 * scale)) as
// samplesFitSurface assumes, and padded like primitiveBounds otherwise.
GsRegion drawnPixels(const GSPrimitiveBatch &batch, const GsSurface &surface) {
    const GSContext &context = batch.state.context;
    if (batch.state.prim.type != GS_PRIM_SPRITE || batch.vertexCount != 2u)
        return primitiveBounds(batch);
    const double offsetX = context.xyoffset.ofx / 16.0, offsetY = context.xyoffset.ofy / 16.0;
    const double x0 = batch.vertices[0].x - offsetX, x1 = batch.vertices[1].x - offsetX;
    const double y0 = batch.vertices[0].y - offsetY, y1 = batch.vertices[1].y - offsetY;
    for (double value : {x0, x1, y0, y1})
        if (!std::isfinite(value))
            return primitiveBounds(batch);
    const double scale = std::max(surface.scale, 1u);
    auto span = [scale](double a, double b, uint32_t low, uint32_t high, uint32_t &first, uint32_t &end) {
        const double hostFirst = std::max(std::ceil(std::min(a, b) * scale), double(low) * scale);
        const double hostLast = std::min(std::ceil(std::max(a, b) * scale) - 1.0,
                                         double(high) * scale - 1.0);
        if (hostFirst > hostLast) {
            first = end = 0u;
            return;
        }
        first = static_cast<uint32_t>(std::floor(hostFirst / scale));
        end = static_cast<uint32_t>(std::floor(hostLast / scale)) + 1u;
    };
    GsRegion region;
    span(x0, x1, context.scissor.x0, context.scissor.x1 + 1u, region.x0, region.x1);
    span(y0, y1, context.scissor.y0, context.scissor.y1 + 1u, region.y0, region.y1);
    return region;
}

// The texels a draw can sample from a surface, or all of them when its
// coordinates cannot be bounded. Padded reads clamp inside the surface so
// non-overlapping padded strips can still share one snapshot.
GsRegion sampledTexels(const GSPrimitiveBatch &batch, const GsSurface &surface) {
    GsRegion taps;
    samplesFitSurface(batch, surface, &taps);
    if (!taps.empty()) {
        taps.x0 = std::min(taps.x0, surface.width);
        taps.y0 = std::min(taps.y0, surface.height);
        taps.x1 = std::min(taps.x1, surface.width);
        taps.y1 = std::min(taps.y1, surface.height);
        return taps;
    }
    return surface.wholeRegion();
}

bool canSnapshotFeedback(const GSPrimitiveBatch &batch, const GsSurface &surface,
                          FeedbackPadding &padding) {
    padding = {};
    if (surface.psm != GS_PSM_CT32 && surface.psm != GS_PSM_CT16 &&
        surface.psm != GS_PSM_CT16S) return false;
    if (samplesFitSurface(batch, surface)) return true;
    GsRegion taps;
    samplesFitSurface(batch, surface, &taps);
    if (taps.empty() || taps.x1 > surface.width + 1u ||
        taps.y1 > surface.height + 1u) return false;
    const bool rightColumn = taps.x1 > surface.width;
    const bool bottomRow = taps.y1 > surface.height;
    if (rightColumn) {
        if (surface.psm != GS_PSM_CT32 || surface.width != surface.bufferWidth * 64u ||
            surface.height < 32u || surface.height % 32u != 0u) return false;
        // CT32 pages are 64x32. At the complete GS row pitch, (width,y)
        // aliases (0,y+32): most padding belongs to the live GPU source.
        // Only the last page row lies outside that source and can use VRAM.
        padding.rightColumn = true;
        padding.uploads[0] = {surface.width, surface.height - 32u,
                             surface.width + 1u, surface.height};
    }
    if (bottomRow)
        padding.uploads[1] = {0u, surface.height, surface.width + uint32_t(rightColumn),
                             surface.height + 1u};
    GsPageSet tailPages;
    for (const auto &region : padding.uploads)
        gsMarkPages(tailPages, surface.base, surface.bufferWidth, surface.psm,
                    region.width(), region.height(), region.x0, region.y0);
    // CPU-supplied padding must not alias any live source page, even when
    // the GS address wraps around VRAM or the base is inside a page.
    if ((tailPages & surface.pages).any()) return false;
    return true;
}

// DQ8_GFX_TRACE_BATCHES prints one line per draw call: which target, which
// pipeline state, how much geometry. The question it answers is "why is this
// buffer empty" -- either nothing targets it, or something does and is being
// rejected by a test.
bool batchTraceEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_TRACE_BATCHES");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

bool fastFeedbackEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_FAST_FEEDBACK");
        return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

// Read on every call, as DQ8_GFX_DISABLE_GPU_COMPOSE is, so a test can take the
// unfused path and the fused one in turn within one process.
bool fusedBlurDisabled() {
    const char *value = std::getenv("DQ8_GFX_DISABLE_FUSED_BLUR");
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

// The kernel goes to bits 8-9 of control[0], which gs_draw.frag reads as
// 0 bicubic, 1 sharp, 2 MMPX or 3 ScaleFX. A ScaleFX draw that cannot get its
// result falls back to sharp (see scaleFxTexture).
uint32_t smooth2dKernel(SdlGpuSmooth2d mode) {
    switch (mode) {
    case SdlGpuSmooth2d::Bicubic: return 0u;
    case SdlGpuSmooth2d::Mmpx: return 2u;
    case SdlGpuSmooth2d::ScaleFx: return 3u;
    default: return 1u;
    }
}

// The anisotropic tap count as log2, for bits 13-15 of control[0]: 2x takes 2
// taps and 16x takes 16. gs_draw.frag clamps it to 1..4.
uint32_t anisotropyLog2(SdlGpuAnisotropy level) {
    switch (level) {
    case SdlGpuAnisotropy::X2: return 1u;
    case SdlGpuAnisotropy::X4: return 2u;
    case SdlGpuAnisotropy::X8: return 3u;
    case SdlGpuAnisotropy::X16: return 4u;
    default: return 0u;
    }
}

inline bool sameDrawState(const GSDrawState &a, const GSDrawState &b,
                          bool ignoreFbFetchState = false) noexcept {
    const GSContext &ca = a.context;
    const GSContext &cb = b.context;
    return ca.frame.fbp == cb.frame.fbp &&
           ca.frame.fbw == cb.frame.fbw &&
           ca.frame.psm == cb.frame.psm &&
           ca.frame.fbmsk == cb.frame.fbmsk &&
           ca.scissor.x0 == cb.scissor.x0 &&
           ca.scissor.x1 == cb.scissor.x1 &&
           ca.scissor.y0 == cb.scissor.y0 &&
           ca.scissor.y1 == cb.scissor.y1 &&
           ca.tex0.tbp0 == cb.tex0.tbp0 &&
           ca.tex0.tbw == cb.tex0.tbw &&
           ca.tex0.psm == cb.tex0.psm &&
           ca.tex0.tw == cb.tex0.tw &&
           ca.tex0.th == cb.tex0.th &&
           ca.tex0.tcc == cb.tex0.tcc &&
           ca.tex0.tfx == cb.tex0.tfx &&
           ca.tex0.cbp == cb.tex0.cbp &&
           ca.tex0.cpsm == cb.tex0.cpsm &&
           ca.tex0.csm == cb.tex0.csm &&
           ca.tex0.csa == cb.tex0.csa &&
           ca.tex0.cld == cb.tex0.cld &&
           ca.xyoffset.ofx == cb.xyoffset.ofx &&
           ca.xyoffset.ofy == cb.xyoffset.ofy &&
           ca.zbuf.zbp == cb.zbuf.zbp &&
           ca.zbuf.psm == cb.zbuf.psm &&
           ca.zbuf.zmask == cb.zbuf.zmask &&
           ca.tex1 == cb.tex1 &&
           ca.miptbp1 == cb.miptbp1 &&
           ca.miptbp2 == cb.miptbp2 &&
           ca.clamp == cb.clamp &&
           ca.alpha == cb.alpha &&
           ca.test == cb.test &&
           (ignoreFbFetchState || ca.fba == cb.fba) &&
           a.prim.type == b.prim.type &&
           a.prim.iip == b.prim.iip &&
           a.prim.tme == b.prim.tme &&
           a.prim.fge == b.prim.fge &&
           a.prim.abe == b.prim.abe &&
           a.prim.aa1 == b.prim.aa1 &&
           a.prim.fst == b.prim.fst &&
           a.prim.ctxt == b.prim.ctxt &&
           a.prim.fix == b.prim.fix &&
           a.texa.ta0 == b.texa.ta0 &&
           a.texa.aem == b.texa.aem &&
           a.texa.ta1 == b.texa.ta1 &&
           a.texclut.cbw == b.texclut.cbw &&
           a.texclut.cou == b.texclut.cou &&
           a.texclut.cov == b.texclut.cov &&
           (ignoreFbFetchState || a.pabe == b.pabe) &&
           a.scanmsk == b.scanmsk &&
           a.dimx == b.dimx &&
           a.dthe == b.dthe &&
           a.colclamp == b.colclamp &&
           a.fogR == b.fogR &&
           a.fogG == b.fogG &&
           a.fogB == b.fogB &&
           a.textureWidth == b.textureWidth &&
           a.textureHeight == b.textureHeight &&
           a.linearFilter == b.linearFilter;
}

inline bool isUnitStencilBlendAlpha(uint64_t alpha) noexcept {
    // 0x48: Cs*As + Cd (ADD), 0x42: Cd - Cs*As (REV_SUB)
    return alpha == 0x48ull || alpha == 0x42ull;
}

inline bool isUnitStencilVertices(const GSPrimitiveBatch &batch) noexcept {
    if (batch.vertexCount != 3u)
        return false;
    for (uint8_t i = 0u; i < 3u; ++i) {
        const auto &v = batch.vertices[i];
        if (v.r != 1u || v.g != 1u || v.b != 1u || v.a != 0x80u)
            return false;
    }
    return true;
}

bool isBlockAlignedIndexedTransfer(const GSTransferCommand &command) {
    if (command.direction != 0u || command.trxreg.rrw == 0u || command.trxreg.rrh == 0u)
        return false;
    const uint32_t psm = command.bitbltbuf.dpsm & 0x3fu;
    if (psm == GS_PSM_T4)
        return (command.trxpos.dsax & 31u) == 0u && (command.trxreg.rrw & 31u) == 0u &&
               (command.trxpos.dsay & 15u) == 0u && (command.trxreg.rrh & 15u) == 0u;
    if (psm == GS_PSM_T8)
        return (command.trxpos.dsax & 15u) == 0u && (command.trxreg.rrw & 15u) == 0u &&
               (command.trxpos.dsay & 15u) == 0u && (command.trxreg.rrh & 15u) == 0u;
    return false;
}

bool sampledTextureBounds(const GSPrimitiveBatch &batch, GsRegion &outRegion) {
    outRegion.clear();
    if (batch.vertexCount == 0u || !batch.state.prim.tme)
        return false;
    const auto clamp = gsDecodeClamp(batch.state.context.clamp);
    if (clamp.wrapU != kWrapClamp || clamp.wrapV != kWrapClamp)
        return false;

    const uint32_t texW = std::max<uint16_t>(batch.state.textureWidth, 1u);
    const uint32_t texH = std::max<uint16_t>(batch.state.textureHeight, 1u);
    double minU = 0.0, maxU = 0.0, minV = 0.0, maxV = 0.0;
    for (uint8_t i = 0u; i < batch.vertexCount; ++i) {
        const auto &v = batch.vertices[i];
        double u = 0.0;
        double tv = 0.0;
        if (batch.state.prim.fst) {
            u = static_cast<double>(v.u) / 16.0;
            tv = static_cast<double>(v.v) / 16.0;
        } else {
            if (!std::isfinite(v.q) || v.q <= 1e-6f || !std::isfinite(v.s) || !std::isfinite(v.t))
                return false;
            u = (static_cast<double>(v.s) / static_cast<double>(v.q)) * texW;
            tv = (static_cast<double>(v.t) / static_cast<double>(v.q)) * texH;
        }
        if (i == 0u) {
            minU = maxU = u;
            minV = maxV = tv;
        } else {
            minU = std::min(minU, u);
            maxU = std::max(maxU, u);
            minV = std::min(minV, tv);
            maxV = std::max(maxV, tv);
        }
    }
    const double loU = std::clamp(std::floor(minU - 1.0), 0.0, static_cast<double>(texW - 1u));
    const double hiU = std::clamp(std::ceil(maxU + 1.0), 0.0, static_cast<double>(texW - 1u));
    const double loV = std::clamp(std::floor(minV - 1.0), 0.0, static_cast<double>(texH - 1u));
    const double hiV = std::clamp(std::ceil(maxV + 1.0), 0.0, static_cast<double>(texH - 1u));
    outRegion = {static_cast<uint32_t>(loU), static_cast<uint32_t>(loV),
                 static_cast<uint32_t>(hiU) + 1u, static_cast<uint32_t>(hiV) + 1u};
    return !outRegion.empty();
}

// The text of an environment variable, empty when it is unset.
std::string envText(const char *name) {
    const char *value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

// One sprite drawn from an HD texture pack replacement (sdlgpu_texpack.h). `texture` is
// null when the sprite keeps the PS2's texels.
struct HdTexDraw {
    SDL_GPUTexture *texture = nullptr;
    // Texel density of the replacement, and its texel grid: the region plus its border.
    uint32_t scale = 1u;
    uint32_t gridWidth = 1u;
    uint32_t gridHeight = 1u;
    // Moves the sprite's texels onto that grid: one texel before the region, on both axes.
    float shiftU = 0.0f;
    float shiftV = 0.0f;
    bool linear = false;
    // True for an HD button icon (sdlgpu_hdicons.h), not a pack texture.
    bool icon = false;
    // True for a part read of a parcial region: the sprite samples only the grid texels
    // [clampMin, clampMax] (inclusive) it reads, and the taps clamp to them.
    bool partial = false;
    uint32_t clampMinU = 0u;
    uint32_t clampMaxU = 0u;
    uint32_t clampMinV = 0u;
    uint32_t clampMaxV = 0u;
};

} // namespace

struct SdlGpuBackend::Impl {
    struct CancelCommands {
        void operator()(SDL_GPUCommandBuffer *commands) const {
            SDL_CancelGPUCommandBuffer(commands);
        }
    };
    using CommandBuffer = std::unique_ptr<SDL_GPUCommandBuffer, CancelCommands>;
    mutable std::mutex mutex;
    SdlGpuDevice device;
    GsVram vram;
    std::unique_ptr<GsTransferEngine> transfer;
    GSTransferCommand transferCommand{};
    GsPageSet transferPages{};
    GsPageSet transferCoveredPages{};
    bool transferPagesValid = false;
    bool transferCoveredValid = false;
    bool patchingHostWrite = false;
    // True only while UploadImage hands a covered CT24 write to local memory: invalidatePages
    // then keeps the GPU's alpha on the pages that write covers whole.
    bool ct24Uploading = false;
    // A host write that skipped resolving the pages it covers is still arriving.
    bool coveredTransferOpen = false;
    bool indexedPatchTransferOpen = false;
    uint32_t indexedPatchCompletedBands = 0u;
    // Something came between the payloads of an indexed patch write: the rest of it resolves.
    bool indexedPatchAbandoned = false;
    // A host write has sent part of its pixels and not the rest.
    bool hostUploadOpen = false;

    // Ends the patching of an open indexed host write before anything else looks at its pages.
    // Rows of an unfinished 16-row band are in local memory only, while the GPU still owns
    // their pages: bring the pages back, put those texels on top again and release them.
    void abandonIndexedPatch() {
        if (!indexedPatchTransferOpen)
            return;
        indexedPatchTransferOpen = false;
        const GSTransferSnapshot state = transfer ? transfer->snapshot() : GSTransferSnapshot{};
        if (state.direction != 0u || state.copiedPixels >= state.totalPixels)
            return;
        indexedPatchAbandoned = true;
        const uint32_t rrw = transferCommand.trxreg.rrw;
        const uint32_t done = indexedPatchCompletedBands * 16u * rrw;
        if (rrw == 0u || !targets || state.copiedPixels <= done)
            return;
        const uint32_t dbp = transferCommand.bitbltbuf.dbp;
        const uint32_t dbw = std::max<uint32_t>(transferCommand.bitbltbuf.dbw, 1u);
        const uint32_t dpsm = transferCommand.bitbltbuf.dpsm;
        std::vector<uint32_t> written(state.copiedPixels - done);
        const auto x = [&](uint32_t pixel) { return transferCommand.trxpos.dsax + pixel % rrw; };
        const auto y = [&](uint32_t pixel) { return transferCommand.trxpos.dsay + pixel / rrw; };
        for (uint32_t pixel = done; pixel < state.copiedPixels; ++pixel)
            written[pixel - done] = vram.read(dpsm, dbp, dbw, x(pixel), y(pixel));
        GsPageSet pages;
        gsMarkPages(pages, dbp, dbw, dpsm, rrw, (state.copiedPixels - done + rrw - 1u) / rrw,
                    transferCommand.trxpos.dsax, y(done));
        std::string error;
        if (!targets->resolve(pages, error)) {
            setError(std::move(error));
            return;
        }
        for (uint32_t pixel = done; pixel < state.copiedPixels; ++pixel)
            vram.write(dpsm, dbp, dbw, x(pixel), y(pixel), written[pixel - done]);
        invalidatePages(pages);
    }

    // Called before a draw or another transfer. When it lands between two payloads of a host
    // write, the rest of that write can no longer count on replacing whole pages, nor be patched
    // in by 16-row bands: what comes in between may draw over pixels already sent.
    void noteTransferInterrupted() {
        if (!hostUploadOpen && !coveredTransferOpen)
            return;
        const GSTransferSnapshot state = transfer ? transfer->snapshot() : GSTransferSnapshot{};
        const bool unfinished = state.direction == 0u && state.copiedPixels < state.totalPixels;
        if (unfinished && (coveredTransferOpen || indexedPatchTransferOpen))
            ++stats.interruptedCoveredTransfers;
        coveredTransferOpen = false;
        hostUploadOpen = false;
        if (!unfinished || state.copiedPixels == 0u)
            return;
        transferCoveredPages.reset();
        transferCoveredValid = true;
        abandonIndexedPatch();
        indexedPatchAbandoned = true;
    }
    std::unique_ptr<GsTargetCache> targets;
    std::unique_ptr<GsTextureCache> textures;

    // Video: the detector finds the frame in the block uploads, and the
    // enhancer filters it. The enhancer is created on first use, after the device.
    GsVideoDetector videoDetector;
    // Whether local memory holds every texel of the video frame of this generation, for a
    // frame over pages a render target owns. DQ8 draws a frame as 224 sprites, so the answer
    // is kept: a later write to the frame's pages ends the video or starts a new generation.
    uint64_t videoCurrentGeneration = 0u;
    bool videoCurrent = false;
    std::unique_ptr<SdlGpuVideoEnhancer> videoEnhancer;
    // The source and generation the enhancer last ran on. A change means its
    // output is about to be rewritten, so queued draws must be recorded first.
    SDL_GPUTexture *videoSource = nullptr;
    uint64_t videoGeneration = 0u;
    SdlGpuVideoQuality videoLastQuality = SdlGpuVideoQuality::Off;
    bool videoFailureReported = false;

    // External HD replacement movie frame (from MPEG.cpp).
    std::mutex hdVideoMutex;
    bool hdVideoActive = false;
    uint32_t hdVideoWidth = 0u;
    uint32_t hdVideoHeight = 0u;
    uint64_t hdVideoGeneration = 0u;
    std::vector<uint8_t> hdVideoPixels;
    SDL_GPUTexture *hdVideoTexture = nullptr;
    SDL_GPUTransferBuffer *hdVideoTransfer = nullptr;
    uint32_t hdVideoTexW = 0u;
    uint32_t hdVideoTexH = 0u;
    uint32_t hdVideoTransferSize = 0u;
    uint64_t hdVideoUploadedGen = 0u;

    void releaseHdVideoGpu() {
        SDL_GPUDevice *handle = device.handle();
        if (handle) {
            if (hdVideoTexture)
                SDL_ReleaseGPUTexture(handle, hdVideoTexture);
            if (hdVideoTransfer)
                SDL_ReleaseGPUTransferBuffer(handle, hdVideoTransfer);
        }
        hdVideoTexture = nullptr;
        hdVideoTransfer = nullptr;
        hdVideoTexW = 0u;
        hdVideoTexH = 0u;
        hdVideoTransferSize = 0u;
        hdVideoUploadedGen = 0u;
    }

    bool ensureHdVideoTexture(SDL_GPUTexture *&outTex) {
        outTex = nullptr;
        uint32_t w = 0u;
        uint32_t h = 0u;
        uint64_t gen = 0u;
        std::vector<uint8_t> uploadPixels;
        {
            std::lock_guard<std::mutex> lock(hdVideoMutex);
            if (!hdVideoActive || hdVideoWidth == 0u || hdVideoHeight == 0u || hdVideoPixels.empty())
                return true;
            w = hdVideoWidth;
            h = hdVideoHeight;
            gen = hdVideoGeneration;
            if (hdVideoTexture && hdVideoTexW == w && hdVideoTexH == h && hdVideoUploadedGen == gen) {
                outTex = hdVideoTexture;
                return true;
            }
            uploadPixels = hdVideoPixels;
        }

        if (!batches.empty() && !flushDraws())
            return false;

        SDL_GPUDevice *handle = device.handle();
        if (!handle)
            return true;

        const uint64_t neededBytes64 = uint64_t(w) * uint64_t(h) * 4ull;
        if (neededBytes64 == 0ull || neededBytes64 > std::numeric_limits<uint32_t>::max())
            return setError("hd video: frame exceeds transfer buffer size limit");
        const uint32_t neededBytes = static_cast<uint32_t>(neededBytes64);
        if (!hdVideoTexture || hdVideoTexW != w || hdVideoTexH != h) {
            if (hdVideoTexture)
                SDL_ReleaseGPUTexture(handle, hdVideoTexture);
            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
            info.width = w;
            info.height = h;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            hdVideoTexture = SDL_CreateGPUTexture(handle, &info);
            if (!hdVideoTexture) {
                hdVideoTexW = hdVideoTexH = 0u;
                return setError(std::string("SDL_CreateGPUTexture(hd video): ") + SDL_GetError());
            }
            hdVideoTexW = w;
            hdVideoTexH = h;
        }
        if (!hdVideoTransfer || hdVideoTransferSize < neededBytes) {
            if (hdVideoTransfer)
                SDL_ReleaseGPUTransferBuffer(handle, hdVideoTransfer);
            SDL_GPUTransferBufferCreateInfo tbInfo{};
            tbInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            tbInfo.size = neededBytes;
            hdVideoTransfer = SDL_CreateGPUTransferBuffer(handle, &tbInfo);
            if (!hdVideoTransfer) {
                hdVideoTransferSize = 0u;
                return setError(std::string("SDL_CreateGPUTransferBuffer(hd video): ") + SDL_GetError());
            }
            hdVideoTransferSize = neededBytes;
        }

        void *mapped = SDL_MapGPUTransferBuffer(handle, hdVideoTransfer, true);
        if (!mapped)
            return setError(std::string("SDL_MapGPUTransferBuffer(hd video): ") + SDL_GetError());
        std::memcpy(mapped, uploadPixels.data(), neededBytes);
        SDL_UnmapGPUTransferBuffer(handle, hdVideoTransfer);

        std::string error;
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return setError(std::move(error));
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy)
            return setError(std::string("SDL_BeginGPUCopyPass(hd video): ") + SDL_GetError());
        SDL_GPUTextureTransferInfo from{};
        from.transfer_buffer = hdVideoTransfer;
        from.pixels_per_row = w;
        from.rows_per_layer = h;
        SDL_GPUTextureRegion to{};
        to.texture = hdVideoTexture;
        to.w = w;
        to.h = h;
        to.d = 1u;
        SDL_UploadToGPUTexture(copy, &from, &to, false);
        SDL_EndGPUCopyPass(copy);

        hdVideoUploadedGen = gen;
        outTex = hdVideoTexture;
        return true;
    }

    // ScaleFX results for the smooth 2D palette textures. Created on first use,
    // after the device; released on Reset, Initialize, cancel and destruction.
    std::unique_ptr<SdlGpuScaleFx> scaleFx;
    bool scaleFxFailureReported = false;
    uint32_t scaleFxRendersThisFrame = 0u;
    static constexpr uint32_t kScaleFxMaxRendersPerFrame = 2u;

    // HD text font (sdlgpu_hdfont.h). Created on first use, after the device;
    // released where ScaleFX is. At most one texture is built a frame.
    std::unique_ptr<SdlGpuHdFont> hdFont;
    uint32_t hdFontBuildsThisFrame = 0u;
    static constexpr uint32_t kHdFontMaxBuildsPerFrame = 1u;
    // Serials whose build waited for the frame's limit: their draws keep the
    // PS2 atlas without re-reading it, and the next frame tries again.
    std::vector<uint64_t> hdFontDeferredSerials;
    bool hdFontFailureReported = false;
    // Hashes of unknown atlases already reported, so each is named once.
    std::vector<uint64_t> hdFontReportedAtlases;

    // HD HUD (sdlgpu_hdfont.h): the menu's 256 x 256 8-bit atlas. Created on first
    // use, released where the HD font is. At most one texture is built a frame.
    std::unique_ptr<SdlGpuHdHud> hdHud;
    uint32_t hdHudBuildsThisFrame = 0u;
    static constexpr uint32_t kHdHudMaxBuildsPerFrame = 1u;
    std::vector<uint64_t> hdHudDeferredSerials;
    bool hdHudFailureReported = false;
    bool hdHudFontReported = false;

    // HD button icons (sdlgpu_hdicons.h): made per style and scale on first use, released
    // where the HD HUD is.
    std::unique_ptr<SdlGpuHdIcons> hdIcons;
    bool hdIconsFailureReported = false;

    // HD texture pack (sdlgpu_texpack.h). Made on first use, when the option is on or a
    // capture folder is set. Until then the folder, capture folder and loading mode wait
    // here. The memo answers, per texture serial and cell, the key of a region whose tile
    // hashes the cache does not hold; a region is read at most kHdTexMaxReadsPerFrame times a
    // frame. A cell past that limit keeps its PS2 texels for the frame.
    std::unique_ptr<SdlGpuTexturePack> hdTexPack;
    std::atomic<bool> hdTexturesEnabled{false};
    // Set when the option turns on. The next use makes the pack again if its regions file
    // failed to load (ensureHdTexPack); a pack that loaded is kept.
    std::atomic<bool> hdTexReloadRequested{false};
    // Set by requestHdTexturePackRefresh; taken at the start of the next frame (refreshHdTexturePack).
    std::atomic<bool> hdTexRefreshRequested{false};
    // Set by requestHdTexturePackReload; taken at the start of the next frame (dropHdTexturePack), so
    // the pack is read again from its folder with no texture kept.
    std::atomic<bool> hdTexFullReloadRequested{false};
    // Counts the calls of requestHdTexturePackReload, for the tests (hdTextureReloadRequestsForTests).
    std::atomic<uint64_t> hdTexReloadRequests{0};
    std::string hdTexFolder;
    std::string hdTexCaptureFolder = envText("DQ8_HD_TEXTURES_CAPTURE");
    bool hdTexSynchronous = false;
    // The pack's budgets: the defaults, or what a test set (setHdTextureLimitsForTests).
    SdlGpuTexturePackLimits hdTexLimits;
    // Tests only: the loader thread takes no request while this is set (setHdTextureLoaderPausedForTests).
    bool hdTexLoaderPaused = false;
    uint32_t hdTexReadsThisFrame = 0u;
    // A frame reads one region for each cell it draws from a render target (no tile hashes).
    // The limit is above the cells a HUD frame draws. A cell past it keeps its PS2 texels for
    // that frame, which shows as flicker.
    static constexpr uint32_t kHdTexMaxReadsPerFrame = 256u;
    std::unordered_map<uint64_t, uint64_t> hdTexKeyMemo;
    // Regions a provisional key showed to have no replacement, by the same memo key (serial, cell).
    // Cleared with hdTexKeyMemo. A region answered here is Skipped without any read.
    std::unordered_set<uint64_t> hdTexNoArtMemo;

    // Runs the video enhancer on a detected frame. Returns false on an error
    // (lastError is set). On success `out` is the enhanced texture, or nullptr
    // to draw the source unfiltered.
    bool enhanceVideoFrame(SDL_GPUTexture *source, uint32_t texW, uint32_t texH, uint32_t frameW,
                           uint32_t frameH, uint64_t generation, SdlGpuVideoQuality quality,
                           SDL_GPUTexture *&out, uint32_t &outScale) {
        out = nullptr;
        outScale = 2u;
        if (!videoEnhancer)
            videoEnhancer = std::make_unique<SdlGpuVideoEnhancer>(device);
        const bool changed =
            source != videoSource || generation != videoGeneration || quality != videoLastQuality ||
            videoEnhancer->wouldRecreate(texW, texH, frameW, frameH, quality);
        if (changed) {
            videoSource = source;
            videoGeneration = generation;
            videoLastQuality = quality;
            if (!batches.empty() && !flushDraws())
                return false;
        }
        std::string error;
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return setError(std::move(error));
        if (!textures->flushUploads(error))
            return setError(std::move(error));
        out = videoEnhancer->enhance(commands, source, texW, texH, frameW, frameH, generation,
                                     quality, outScale, error);
        if (!out && !videoFailureReported) {
            videoFailureReported = true;
            std::fprintf(stderr, "[gfx] video enhancement unavailable: %s\n", error.c_str());
        }
        return true;
    }

    // ScaleFX for a palette texture drawn by a smooth 2D sprite. `out` is the
    // texture to sample, or nullptr to draw Sharp when the result cannot be
    // made (reported once). Returns false on an error (lastError is set).
    // A rewritten result may still be sampled by queued draws, so those are
    // recorded first; the texels the result is built from must be uploaded.
    bool scaleFxTexture(SDL_GPUTexture *source, uint32_t texW, uint32_t texH, uint64_t serial,
                        bool useAlpha, SDL_GPUTexture *&out) {
        out = nullptr;
        if (!scaleFx)
            scaleFx = std::make_unique<SdlGpuScaleFx>(device);
        const bool render = scaleFx->needsRender(source, serial, useAlpha);
        // Cap per-frame ScaleFX rebuilds: textures rewritten from render targets
        // every frame would otherwise flush draws/uploads and run 4 passes many
        // times per frame. Uncached draws fall back cleanly to Sharp while static
        // textures still cache and render full ScaleFX.
        if (render && scaleFxRendersThisFrame >= kScaleFxMaxRendersPerFrame)
            return true;
        if (render && !batches.empty() && !flushDraws())
            return false;
        std::string error;
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return setError(std::move(error));
        if (render && !textures->flushUploads(error))
            return setError(std::move(error));
        out = scaleFx->prepare(commands, source, texW, texH, serial, useAlpha, error);
        if (!out) {
            if (!scaleFxFailureReported) {
                scaleFxFailureReported = true;
                std::fprintf(stderr, "[gfx] ScaleFX unavailable, drawing Sharp: %s\n", error.c_str());
            }
            return true;
        }
        if (render) {
            ++scaleFxRendersThisFrame;
            ++stats.scaleFxRenders;
        }
        return true;
    }

    // HD text font for a 4-bit text atlas that a sprite draws. `out` is the
    // re-rendered texture, or nullptr to draw the atlas as the PS2 made it. The
    // memo answers every later draw that reads the same serial. A build first
    // records the queued draws, and only one is made a frame: a frame that finds
    // the limit reached draws the PS2 atlas and tries again next frame. False on
    // an error (lastError is set).
    // DQ8_GFX_TRACE_RESOLVES only: calls and wall time of the HD reads the draw path
    // makes outside the texture cache's acquire, with the resolves they make inside.
    uint64_t hdFontReadCalls = 0u, hdFontReadNanos = 0u;
    uint64_t hdHudReadCalls = 0u, hdHudReadNanos = 0u;
    uint64_t hdPackKeyCalls = 0u, hdPackKeyNanos = 0u;
    struct TracedHdRead {
        uint64_t &calls;
        uint64_t &nanos;
        bool on = resolveTraceEnabled();
        std::chrono::steady_clock::time_point start =
            on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        TracedHdRead(uint64_t &callCount, uint64_t &nanoCount) : calls(callCount), nanos(nanoCount) {}
        ~TracedHdRead() {
            if (!on)
                return;
            ++calls;
            nanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count());
        }
    };

    bool hdFontTexture(const GSDrawState &state, uint64_t serial, SDL_GPUTexture *&out) {
        TracedHdRead traced(hdFontReadCalls, hdFontReadNanos);
        out = nullptr;
        if (!hdFont)
            hdFont = std::make_unique<SdlGpuHdFont>(device);
        if (hdFont->failed() || hdFont->remembered(serial, out))
            return true;
        if (std::find(hdFontDeferredSerials.begin(), hdFontDeferredSerials.end(), serial) !=
            hdFontDeferredSerials.end())
            return true;

        std::vector<uint8_t> indices;
        std::array<uint32_t, 16> colours{};
        std::string error;
        if (!textures->readFourBitAtlas(state, kHdFontRegionH, indices, colours, error))
            return setError(std::move(error));
        HdFontPalette palette{};
        for (size_t i = 0u; i < palette.size(); ++i) {
            palette[i].r = static_cast<uint8_t>(colours[i]);
            palette[i].g = static_cast<uint8_t>(colours[i] >> 8u);
            palette[i].b = static_cast<uint8_t>(colours[i] >> 16u);
            palette[i].a = static_cast<uint8_t>(colours[i] >> 24u);
        }
        HdFontSource source;
        source.atlas = indices;
        source.atlasWidth = kHdFontAtlasSide;
        source.format = HdFontIndexFormat::Byte;
        const uint64_t regionHash = hdFontRegionHash(source, palette);
        const uint64_t palHash = SdlGpuHdFont::paletteHash(palette);
        if (SDL_GPUTexture *known = hdFont->find(regionHash, palHash)) {
            hdFont->remember(serial, known);
            out = known;
            return true;
        }
        if (!hdFont->recognised(regionHash)) {
            if (std::find(hdFontReportedAtlases.begin(), hdFontReportedAtlases.end(), regionHash) ==
                hdFontReportedAtlases.end()) {
                hdFontReportedAtlases.push_back(regionHash);
                std::fprintf(stderr,
                             "[hdfont] unknown text atlas %016llx (psm %02x, cbp %04x): not replaced\n",
                             static_cast<unsigned long long>(regionHash), state.context.tex0.psm,
                             state.context.tex0.cbp);
            }
            hdFont->remember(serial, nullptr);
            return true;
        }
        if (hdFontBuildsThisFrame >= kHdFontMaxBuildsPerFrame) {
            hdFontDeferredSerials.push_back(serial);
            return true;
        }

        const HdFontResult result = hdFontUpscale(source, palette, hdFont->faces());
        if (result.status != HdFontStatus::Ok) {
            // A palette with more than one colour is not single-colour text, so
            // the atlas keeps the PS2 art. That is not a failure to report.
            if (result.status == HdFontStatus::BadSource && !hdFontFailureReported) {
                hdFontFailureReported = true;
                std::fprintf(stderr, "[gfx] HD font unavailable: the text atlas does not fit its region\n");
            }
            hdFont->remember(serial, nullptr);
            return true;
        }

        // Draws already queued may sample the textures a full cache drops.
        if (!batches.empty() && !flushDraws())
            return false;
        if (hdFont->full())
            hdFont->release();
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return setError(std::move(error));
        SDL_GPUTexture *texture = hdFont->create(commands, result, regionHash, palHash, error);
        if (!texture) {
            hdFont->markFailed();
            if (!hdFontFailureReported) {
                hdFontFailureReported = true;
                std::fprintf(stderr, "[gfx] HD font unavailable, drawing the PS2 atlas: %s\n",
                             error.c_str());
            }
            return true;
        }
        ++hdFontBuildsThisFrame;
        ++stats.hdFontBuilds;
        hdFont->remember(serial, texture);
        out = texture;
        return true;
    }

    // HD HUD for the 256 x 256 8-bit atlas a sprite draws (sdlgpu_hdfont.h). When
    // the atlas is a HUD content, `set` and `out` are its set and HD texture; `out`
    // is nullptr to draw the atlas as the PS2 made it. The memo answers every later
    // draw that reads the same serial, so the texels are read once per serial, and
    // a content that comes back at another serial keeps its texture. A build first
    // records the queued draws, and only one is made a frame, as for the HD text
    // font. False on an error (lastError is set).
    bool hdHudTexture(const GSDrawState &state, uint64_t serial, HdHudSet &set, SDL_GPUTexture *&out) {
        TracedHdRead traced(hdHudReadCalls, hdHudReadNanos);
        out = nullptr;
        if (!hdHud)
            hdHud = std::make_unique<SdlGpuHdHud>(device);
        if (hdHud->failed())
            return true;
        SdlGpuHdHud::Entry entry;
        if (hdHud->remembered(serial, entry)) {
            set = entry.set;
            out = entry.texture;
            return true;
        }
        if (std::find(hdHudDeferredSerials.begin(), hdHudDeferredSerials.end(), serial) !=
            hdHudDeferredSerials.end())
            return true;

        // The atlas is 256 wide and as tall as its texture: 256 for Menu and Text18, 512 for
        // Titles (hdHudAtlasHeight). The height is what hdHudRecognise picks the set by, so it
        // is read from the texture, which the draw only lets be one of those two.
        const uint32_t atlasHeight = state.textureHeight;
        std::vector<uint8_t> rgba;
        std::string error;
        if (!textures->readRgbaTexture(state, kHdHudAtlasSize, atlasHeight, rgba, error))
            return setError(std::move(error));
        ++stats.hdHudReads;
        // An empty or short read is no atlas: it is not recognised or hashed.
        if (rgba.size() < static_cast<size_t>(kHdHudAtlasSize) * atlasHeight * 4u) {
            hdHud->remember(serial, SdlGpuHdHud::Entry{});
            return true;
        }
        HdHudSource source;
        source.rgba = rgba;
        source.height = atlasHeight;
        HdHudSet found = HdHudSet::Menu;
        uint64_t cellHash = 0u;
        if (!hdHud->recognise(source, found, cellHash)) {
            hdHud->remember(serial, SdlGpuHdHud::Entry{});
            return true;
        }
        if (SDL_GPUTexture *known = hdHud->find(found, cellHash)) {
            hdHud->remember(serial, SdlGpuHdHud::Entry{found, known});
            set = found;
            out = known;
            return true;
        }
        if (hdHudBuildsThisFrame >= kHdHudMaxBuildsPerFrame) {
            hdHudDeferredSerials.push_back(serial);
            return true;
        }

        const HdHudResult result = hdHudUpscale(found, source, hdHud->font(found));
        if (result.status != HdHudStatus::Ok) {
            // No usable font: the HUD keeps the PS2 art, which is named once.
            if (result.status == HdHudStatus::NoFont && !hdHudFontReported) {
                hdHudFontReported = true;
                std::fprintf(stderr, "[gfx] HD HUD unavailable: no usable font (%%SystemRoot%%\\Fonts, DQ8_HD_FONT_FILE, DQ8_HD_HUD_FONT_FILE, built-in (Linux))\n");
            }
            hdHud->remember(serial, SdlGpuHdHud::Entry{});
            return true;
        }

        // Draws already queued may sample the textures a full cache drops.
        if (!batches.empty() && !flushDraws())
            return false;
        if (hdHud->full())
            hdHud->release();
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return setError(std::move(error));
        SDL_GPUTexture *texture = hdHud->create(commands, result, found, cellHash, error);
        if (!texture) {
            hdHud->markFailed();
            if (!hdHudFailureReported) {
                hdHudFailureReported = true;
                std::fprintf(stderr, "[gfx] HD HUD unavailable, drawing the PS2 atlas: %s\n",
                             error.c_str());
            }
            return true;
        }
        ++hdHudBuildsThisFrame;
        ++stats.hdHudBuilds;
        hdHud->remember(serial, SdlGpuHdHud::Entry{found, texture});
        set = found;
        out = texture;
        return true;
    }

    // The HD texture pack, made on first use with what was set: its folder, its
    // capture folder (or DQ8_HD_TEXTURES_CAPTURE), its regions file (or
    // DQ8_HD_TEXTURES_REGIONS) and its loading mode. Null when the device is gone.
    // A pack whose regions file failed holds no textures, nor queued work, so the option
    // turning on again drops it here, with no flush, and it is made anew below.
    SdlGpuTexturePack *ensureHdTexPack() {
        const bool reload = hdTexReloadRequested.exchange(false, std::memory_order_relaxed);
        if (hdTexPack && reload && !hdTexPack->hasIndex()) {
            releaseHdTexturePack();
            hdTexPack.reset();
        }
        if (hdTexPack)
            return hdTexPack.get();
        if (!device.valid())
            return nullptr;
        hdTexPack = std::make_unique<SdlGpuTexturePack>(device);
        hdTexPack->setHooks(
            [this](std::string &error) { return ensureStagedCommands(error); },
            [this]() { return batches.empty() || flushDraws(); });
        hdTexPack->setSynchronous(hdTexSynchronous);
        hdTexPack->setLimits(hdTexLimits);
        hdTexPack->setLoaderPaused(hdTexLoaderPaused);
        if (!hdTexCaptureFolder.empty())
            hdTexPack->setCaptureFolder(hdTexCaptureFolder);
        std::string error;
        bool loaded = true;
        if (const std::string regions = envText("DQ8_HD_TEXTURES_REGIONS"); !regions.empty())
            loaded = hdTexPack->setRegionsFile(regions, error);
        if (!hdTexFolder.empty())
            loaded = hdTexPack->setFolder(hdTexFolder, error) && loaded;
        for (const std::string &warning : hdTexPack->warnings())
            std::fprintf(stderr, "[hdtex] %s\n", dq8::diag::redact(warning).c_str());
        if (!loaded && !error.empty())
            std::fprintf(stderr, "[hdtex] texture pack not loaded, the PS2 textures are drawn: %s\n",
                         dq8::diag::redact(error).c_str());
        return hdTexPack.get();
    }

    // Frees the pack's textures and the key memo. Callers have flushed any queued draw
    // that samples them, or have cancelled the staged commands that made them.
    void releaseHdTexturePack() {
        if (hdTexPack)
            hdTexPack->release();
        hdTexKeyMemo.clear();
        hdTexNoArtMemo.clear();
    }

    // Drops the pack altogether, flushing queued draws first; it is made again on next use.
    void dropHdTexturePack() {
        if (!hdTexPack)
            return;
        if (!batches.empty())
            flushDraws();
        releaseHdTexturePack();
        hdTexPack.reset();
    }

    // The refresh a frame starts with. A pack whose regions file changed, or was refused, is
    // dropped and made anew on its next use, so its index is read again. Otherwise the PNGs
    // that were missing or refused are looked for again, and the textures on the GPU stay.
    void refreshHdTexturePack() {
        if (!hdTexPack)
            return;
        if (!hdTexPack->hasIndex() || hdTexPack->regionsChanged()) {
            dropHdTexturePack();
            return;
        }
        hdTexPack->retryMissing();
        // A skip is remembered for the PNGs that were missing. One that appeared must be read.
        hdTexNoArtMemo.clear();
    }

    enum class HdTexKey : uint8_t { Keyed, Skip, Failed };

    // The content key of a declared region at `serial`. Known from the cache's tile hashes
    // when it holds them. Otherwise the region is read (`rgba` then holds it), once per
    // serial and at most kHdTexMaxReadsPerFrame times a frame (past that, Skip for the frame).
    // Skip when the region, or the texture, has a deferred upload in it: its texels are not
    // the ones drawn.
    //
    // A read of texels the GPU owns would resolve them back. For T8 and T4 they are keyed from
    // local memory first (a provisional key). Unless a GPU local copy wrote them, what the GPU
    // holds there is a draw's, not replacement art, so no replacement for the provisional key
    // means none for the region: Skip, with no resolve. A replacement for it reads the texels
    // for real, as before. The shortcut is not taken while capturing.
    static bool hdKeyCheckEnabled() {
        // DQ8_GFX_CHECK_HD_KEYS: every shortcut also reads its region for real, and logs
        // [hdkey-check] when that key has a replacement. Read once.
        static const bool enabled = [] {
            const char *value = std::getenv("DQ8_GFX_CHECK_HD_KEYS");
            return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
        }();
        return enabled;
    }

    HdTexKey hdTexRegionKey(const GSDrawState &state, const GsTexturePackCell &cell, uint64_t serial,
                            uint64_t &key, std::vector<uint8_t> &rgba) {
        TracedHdRead traced(hdPackKeyCalls, hdPackKeyNanos);
        rgba.clear();
        const GsRegion rect{cell.rect.x0, cell.rect.y0, cell.rect.x1, cell.rect.y1};
        std::vector<uint64_t> hashes;
        switch (textures->tileHashesFor(state, rect, hashes)) {
        case GsTextureCache::TileHashes::Known:
            key = gsTexturePackRegionKeyFromTiles(rect.width(), rect.height(), hashes.data());
            return HdTexKey::Keyed;
        case GsTextureCache::TileHashes::Dirty:
            return HdTexKey::Skip;
        case GsTextureCache::TileHashes::Unknown:
            break;
        }
        const uint64_t cellIndex = static_cast<uint64_t>(&cell - hdTexPack->index().cells().data());
        const uint64_t memoKey = (serial << 13u) | cellIndex;
        if (const auto found = hdTexKeyMemo.find(memoKey); found != hdTexKeyMemo.end()) {
            key = found->second;
            return HdTexKey::Keyed;
        }
        if (hdTexNoArtMemo.count(memoKey) != 0u)
            return HdTexKey::Skip;
        if (hdTexReadsThisFrame >= kHdTexMaxReadsPerFrame)
            return HdTexKey::Skip;
        // One read for the region, whichever way it is keyed: a provisional key and the real read
        // that a replacement for it leads to count together.
        ++hdTexReadsThisFrame;
        std::string error;
        bool localCopied = false;
        if (!hdTexPack->capturing() && textures->gpuOwnsTexels(state, rect, localCopied)) {
            if (localCopied) {
                ++stats.hdTextureKeyLocalCopyReads;
            } else {
                std::vector<uint8_t> local;
                if (!textures->readRgbaRegionLocal(state, rect, local, error)) {
                    setError(std::move(error));
                    return HdTexKey::Failed;
                }
                ++stats.hdTextureKeyProvisionalReads;
                if (local.size() == static_cast<size_t>(rect.width()) * rect.height() * 4u) {
                    const uint64_t provisional =
                        gsTexturePackRegionKey(local.data(), rect.width(), rect.height());
                    if (!hdTexPack->hasReplacement(cell, provisional, textures->buttonIcons())) {
                        ++stats.hdTextureKeyShortcuts;
                        if (hdKeyCheckEnabled()) {
                            // The real key, read for real, must have no replacement either.
                            std::vector<uint8_t> real;
                            std::string checkError;
                            ++stats.hdTextureKeyChecks;
                            if (!textures->readRgbaRegion(state, rect, real, checkError)) {
                                std::fprintf(stderr, "[hdkey-check] group=%s read failed: %s\n",
                                             cell.group.c_str(), dq8::diag::redact(checkError).c_str());
                            } else if (real.size() == static_cast<size_t>(rect.width()) * rect.height() * 4u) {
                                const uint64_t realKey =
                                    gsTexturePackRegionKey(real.data(), rect.width(), rect.height());
                                if (hdTexPack->hasReplacement(cell, realKey, textures->buttonIcons())) {
                                    ++stats.hdTextureKeyCheckMismatches;
                                    std::fprintf(stderr,
                                                 "[hdkey-check] group=%s rect=%u,%u,%u,%u provisional=%016llx "
                                                 "real=%016llx has a replacement, the shortcut skipped it\n",
                                                 cell.group.c_str(), rect.x0, rect.y0, rect.x1, rect.y1,
                                                 static_cast<unsigned long long>(provisional),
                                                 static_cast<unsigned long long>(realKey));
                                }
                            }
                        }
                        if (hdTexNoArtMemo.size() >= 65536u)
                            hdTexNoArtMemo.clear();
                        hdTexNoArtMemo.insert(memoKey);
                        return HdTexKey::Skip;
                    }
                    ++stats.hdTextureKeyPrecheckReads;
                }
            }
        }
        ++stats.hdTextureReads;
        if (!textures->readRgbaRegion(state, rect, rgba, error)) {
            setError(std::move(error));
            return HdTexKey::Failed;
        }
        if (rgba.size() != static_cast<size_t>(rect.width()) * rect.height() * 4u) {
            rgba.clear();
            return HdTexKey::Skip;
        }
        key = gsTexturePackRegionKey(rgba.data(), rect.width(), rect.height());
        if (hdTexKeyMemo.size() >= 65536u)
            hdTexKeyMemo.clear();
        hdTexKeyMemo[memoKey] = key;
        return HdTexKey::Keyed;
    }

    // The HD button icon of the slot that holds the sprite's texels, for `style` at `scale`,
    // clamped to the scales the icons are made at (gsButtonIconsHd). Its grid is the slot with
    // its one-texel border, as a pack replacement's is, and `out.icon` marks it. The set of
    // the style and scale is made on first use: queued draws are flushed first, and a full
    // cache is emptied. False with lastError set when the frame cannot go on.
    bool hdIconTexture(GsButtonIcons style, uint32_t scale, const GsRegion &rect, bool linear,
                       HdTexDraw &out) {
        out = HdTexDraw{};
        if (style == GsButtonIcons::Original)
            return true;
        const uint32_t iconScale =
            std::clamp<uint32_t>(scale, kButtonIconHdMinScale, kButtonIconHdMaxScale);
        if (!hdIcons)
            hdIcons = std::make_unique<SdlGpuHdIcons>(device);
        if (hdIcons->failed())
            return true;
        if (!hdIcons->built(style, iconScale)) {
            // Draws already queued may sample the textures a full cache drops.
            if (!batches.empty() && !flushDraws())
                return false;
            if (hdIcons->full())
                hdIcons->release();
            std::string error;
            SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
            if (!commands)
                return setError(std::move(error));
            if (!hdIcons->create(commands, style, iconScale, error)) {
                hdIcons->markFailed();
                if (!hdIconsFailureReported) {
                    hdIconsFailureReported = true;
                    std::fprintf(stderr, "[gfx] HD button icons unavailable, drawing the PS2 icons: %s\n",
                                 error.c_str());
                }
                return true;
            }
        }
        const SdlGpuHdIcons::Cell *cell =
            hdIcons->find(style, iconScale, rect.x0, rect.y0, rect.x1, rect.y1);
        if (!cell)
            return true;
        out.texture = cell->texture;
        out.scale = iconScale;
        out.gridWidth = cell->width + 2u;
        out.gridHeight = cell->height + 2u;
        out.shiftU = 1.0f - static_cast<float>(cell->x);
        out.shiftV = 1.0f - static_cast<float>(cell->y);
        out.linear = linear;
        out.icon = true;
        return true;
    }

    // The replacement a sprite draws from, in `out`, when it reads a whole declared region
    // with replacement art, or part of a region marked parcial in an indexed texture. `replace`
    // is false when the pack only captures. The texels a sprite reads are the ones its corners
    // span, widened to whole texels; a part read takes gsSpriteMap's range where it has one (a
    // mirrored sprite reads one texel further on). A sprite whose span is neither one region's
    // rect nor a part of a parcial one neither replaces nor captures that region. When a
    // declared region has exactly the span the sprite reads, a parcial region that only holds
    // that span is passed over: the whole region takes the sprite, and of the whole regions
    // the first one with art. A sprite that reads a button icon cell takes the HD icon of its
    // slot instead, with or without a pack. False with lastError set when the frame cannot go on.
    bool hdTexturePackSprite(const GSPrimitiveBatch &batch, bool replace, uint32_t scale,
                             HdTexDraw &out) {
        out = HdTexDraw{};
        const GSDrawState &state = batch.state;
        SdlGpuTexturePack *pack = ensureHdTexPack();
        // UV is in 1/16 texel units.
        const uint32_t u0 = std::min<uint32_t>(batch.vertices[0].u, batch.vertices[1].u);
        const uint32_t u1 = std::max<uint32_t>(batch.vertices[0].u, batch.vertices[1].u);
        const uint32_t v0 = std::min<uint32_t>(batch.vertices[0].v, batch.vertices[1].v);
        const uint32_t v1 = std::max<uint32_t>(batch.vertices[0].v, batch.vertices[1].v);
        const GsTexturePackRect used{u0 / 16u, v0 / 16u, (u1 + 15u) / 16u, (v1 + 15u) / 16u};
        if (used.empty())
            return true;
        const uint32_t texW = std::max<uint32_t>(state.textureWidth, 1u);
        const uint32_t texH = std::max<uint32_t>(state.textureHeight, 1u);
        const uint64_t serial = textures->lastSerial();
        // The button icons drawn over this texture would be covered by a replacement, which is
        // the PS2 art: a sprite that reads one of their cells takes the HD icon of its slot, or
        // keeps its PS2 texels when no slot holds it. The capture of its regions goes on.
        const GsRegion usedRegion{used.x0, used.y0, used.x1, used.y1};
        const bool iconsOver = textures->buttonIconsOverlap(state, usedRegion);
        // A pack that captures keeps the sprite to its capture below, as before.
        if (replace && iconsOver && pack && !pack->capturing()) {
            if (!hdIconTexture(textures->buttonIcons(), scale, usedRegion, state.linearFilter, out))
                return false;
            if (out.texture)
                return true;
        }
        if (!pack || !pack->hasIndex())
            return true;
        // A part read is taken only from an indexed texture, and only for a cell marked parcial.
        const bool indexed = gsIsIndexedPsm(state.context.tex0.psm);
        const std::vector<const GsTexturePackCell *> candidates =
            pack->index().candidates(texW, texH, used);
        // anyWhole: a declared region has exactly the span the sprite reads. Then no parcial
        // region takes a part read of that span, whatever the order of the file.
        bool anyWhole = false;
        for (const GsTexturePackCell *cell : candidates)
            anyWhole = anyWhole || (cell->rect.x0 == used.x0 && cell->rect.y0 == used.y0 &&
                                    cell->rect.x1 == used.x1 && cell->rect.y1 == used.y1);
        for (const GsTexturePackCell *cell : candidates) {
            // A sprite that reads the whole region replaces or captures it. A part read keeps
            // the PS2 texels, unless the region is parcial (indexed texture) and no whole region
            // has the span: then it replaces and captures the region as a whole, and samples only
            // the texels it reads. This is checked before the key, so it costs no VRAM read.
            const GsTexturePackRect &cellRect = cell->rect;
            const bool whole = cellRect.x0 == used.x0 && cellRect.y0 == used.y0 &&
                               cellRect.x1 == used.x1 && cellRect.y1 == used.y1;
            // The texels the GS reads: gsSpriteMap's inclusive range, which for a mirrored
            // sprite is one texel further on than the corners span (the GS takes the texel on
            // the far side of each pixel's edge). Without a map (linear, or a stretch that
            // gsSpriteMap does not take) the corners' span stands. A part read must lie inside
            // the region, or the sprite keeps its PS2 texels.
            GsTexturePackRect read = used;
            if (!whole && cell->partial && indexed) {
                const GsSpriteMap readMap = gsSpriteMap(batch, scale);
                if (readMap.valid)
                    read = GsTexturePackRect{readMap.minU, readMap.minV, readMap.maxU + 1u,
                                             readMap.maxV + 1u};
            }
            const bool inside = cellRect.x0 <= read.x0 && cellRect.y0 <= read.y0 &&
                                read.x1 <= cellRect.x1 && read.y1 <= cellRect.y1;
            const bool part = !whole && cell->partial && indexed && inside;
            if (!whole && !part)
                continue;
            // A part read gives way to a whole region with the same span (see anyWhole).
            if (!whole && anyWhole)
                continue;
            uint64_t key = 0u;
            std::vector<uint8_t> rgba;
            const HdTexKey keyed = hdTexRegionKey(state, *cell, serial, key, rgba);
            if (keyed == HdTexKey::Failed)
                return false;
            if (keyed == HdTexKey::Skip)
                continue;
            if (pack->capturing() && pack->capturePending(cell->group, key)) {
                if (rgba.empty()) {
                    if (hdTexReadsThisFrame >= kHdTexMaxReadsPerFrame)
                        continue;
                    ++hdTexReadsThisFrame;
                    ++stats.hdTextureReads;
                    std::string readError;
                    const GsRegion rect{cell->rect.x0, cell->rect.y0, cell->rect.x1, cell->rect.y1};
                    if (!textures->readRgbaRegion(state, rect, rgba, readError))
                        return setError(std::move(readError));
                }
                std::string captureError;
                if (!pack->capture(*cell, key, rgba, captureError))
                    std::fprintf(stderr, "[hdtex] %s\n", dq8::diag::redact(captureError).c_str());
            }
            if (!replace || iconsOver)
                continue;
            SDL_GPUTexture *texture = nullptr;
            uint32_t scale = 0u;
            std::string error;
            if (!pack->find(*cell, key, textures->buttonIcons(), texture, scale, error))
                return setError(std::move(error));
            if (!texture)
                continue;
            out.texture = texture;
            out.scale = scale;
            out.gridWidth = cell->rect.width() + 2u;
            out.gridHeight = cell->rect.height() + 2u;
            out.shiftU = 1.0f - static_cast<float>(cell->rect.x0);
            out.shiftV = 1.0f - static_cast<float>(cell->rect.y0);
            out.linear = state.linearFilter;
            out.partial = part;
            if (part) {
                // The grid holds the region from texel 1 on, so texel x of the texture is grid
                // texel x - x0 + 1, and the read texels [read.x0, read.x1) are the grid texels
                // [read.x0 - x0 + 1, read.x1 - x0] (inclusive). read lies inside the region.
                out.clampMinU = read.x0 - cellRect.x0 + 1u;
                out.clampMaxU = read.x1 - cellRect.x0;
                out.clampMinV = read.y0 - cellRect.y0 + 1u;
                out.clampMaxV = read.y1 - cellRect.y0;
            }
            return true;
        }
        return true;
    }

    std::vector<GsGpuVertex> vertices;
    // First vertex of each edge strip appendPrimitive emitted, ascending. The fused blur
    // absorbs those quads into the sprite that owns them. Cleared with vertices.
    std::vector<uint32_t> edgeStripQuads;
    std::vector<DrawBatch> batches;
    // The pages the queued batches write, in total and per target: every
    // primitive asks whether queued draws touch what it reads or writes, and
    // scanning hundreds of batches for each one was a tenth of the worker.
    struct PendingTarget {
        const GsSurface *color;
        GsPageSet pages;
    };
    GsPageSet pendingPages{};
    GsPageSet pendingSurfacePages{};
    GsPageSet pendingReadPages{};
    std::vector<PendingTarget> pendingTargets;
    std::vector<GsSurface *> pendingRefreshSurfaces;
    void notePending(const GsSurface *color, const GsPageSet &pages) {
        pendingPages |= pages;
        for (auto &target : pendingTargets) {
            if (target.color == color) {
                target.pages |= pages;
                return;
            }
        }
        pendingTargets.push_back({color, pages});
    }
    void flushStencilRun() {
        if (!stencilRunActive)
            return;
        stencilRunActive = false;
        if (stencilAddVerts.empty() && stencilSubVerts.empty())
            return;
        if (!stencilWritten.empty() && stencilBaseBatch.color) {
            GsPageSet wp;
            gsMarkPages(wp, stencilBaseBatch.color->base, stencilBaseBatch.color->bufferWidth,
                        stencilBaseBatch.color->psm, stencilWritten.width(), stencilWritten.height(),
                        stencilWritten.x0, stencilWritten.y0);
            notePending(stencilBaseBatch.color, wp);
            pendingSurfacePages |= stencilBaseBatch.color->pages;
            if (!stencilAddVerts.empty()) {
                DrawBatch addBatch = stencilBaseBatch;
                addBatch.pipeline.blendOperation = static_cast<uint8_t>(SDL_GPU_BLENDOP_ADD);
                addBatch.firstVertex = static_cast<uint32_t>(vertices.size());
                addBatch.vertexCount = static_cast<uint32_t>(stencilAddVerts.size());
                addBatch.written = stencilWritten;
                addBatch.writtenPages = wp;
                vertices.insert(vertices.end(), stencilAddVerts.begin(), stencilAddVerts.end());
                batches.push_back(addBatch);
                ++stats.batches;
            }
            if (!stencilSubVerts.empty()) {
                DrawBatch subBatch = stencilBaseBatch;
                subBatch.pipeline.blendOperation = static_cast<uint8_t>(SDL_GPU_BLENDOP_REVERSE_SUBTRACT);
                subBatch.firstVertex = static_cast<uint32_t>(vertices.size());
                subBatch.vertexCount = static_cast<uint32_t>(stencilSubVerts.size());
                subBatch.written = stencilWritten;
                subBatch.writtenPages = wp;
                vertices.insert(vertices.end(), stencilSubVerts.begin(), stencilSubVerts.end());
                batches.push_back(subBatch);
                ++stats.batches;
            }
        }
        stencilAddVerts.clear();
        stencilSubVerts.clear();
        stencilWritten.clear();
        lastSubmitValid = false;
    }
    void clearBatches() {
        stencilRunActive = false;
        stencilAddVerts.clear();
        stencilSubVerts.clear();
        stencilWritten.clear();
        midtoneClearColor = nullptr;
        batches.clear();
        pendingPages.reset();
        pendingSurfacePages.reset();
        pendingReadPages.reset();
        pendingTargets.clear();
        pendingFeedbackTailSize = 0u;
        feedbackSnapshotBatch = SIZE_MAX;
        lastSubmitValid = false;
        lastSubmitDeferredDirty.clear();
    }

    GsSurface *midtoneClearColor = nullptr;
    bool stencilRunActive = false;
    GSDrawState stencilBaseState{};
    DrawBatch stencilBaseBatch{};
    float stencilOffsetX = 0.0f;
    float stencilOffsetY = 0.0f;
    float stencilDepthScale = 1.0f;
    GsRegion stencilWritten{};
    std::vector<GsGpuVertex> stencilAddVerts;
    std::vector<GsGpuVertex> stencilSubVerts;

    bool lastSubmitValid = false;
    // Page cells already in the open batch's writtenPages (see pageCells).
    GsRegion lastSubmitCells{};
    GSDrawState lastSubmitState{};
    GsSurface *lastSubmitColor = nullptr;
    GsSurface *lastSubmitSource = nullptr;
    GsRegion lastSubmitDeferredDirty{};
    bool lastSubmitAlphaPass = false;
    bool lastSubmitScaleAlpha = false;
    bool lastSubmitCheckConstAlpha = false;
    bool lastSubmitUsesConstAlpha = false;
    uint8_t lastSubmitConstAlpha = 0u;
    float lastSubmitOffsetX = 0.0f;
    float lastSubmitOffsetY = 0.0f;
    float lastSubmitDepthScale = 0.0f;
    bool lastSubmitAniso = false;
    SdlGpuAnisotropy lastSubmitAnisoLevel = SdlGpuAnisotropy::Off;

    CommandBuffer stagedCommands;
    bool stagedHasTargetUpload = false;
    bool stagedHasLocalCopy = false;
    uint32_t stagedSubFlushes = 0u;
    uint32_t stagedRenderPasses = 0u;
    uint32_t stagedUploadCycles = 0u;
    uint32_t vertexCursor = 0u;
    uint32_t feedbackUploadCursor = 0u;

    void resetStagedState() {
        // Cancelling staged commands can drop ScaleFX or video-enhancer passes
        // the caches count as done, so their results are released with them.
        if (stagedCommands) {
            if (scaleFx)
                scaleFx->release();
            if (hdFont)
                hdFont->release();
            if (hdHud)
                hdHud->release();
            if (hdIcons)
                hdIcons->release();
            // Replacement textures uploaded into the cancelled commands hold no texels.
            releaseHdTexturePack();
            if (videoEnhancer)
                videoEnhancer->release();
            videoSource = nullptr;
            videoGeneration = 0u;
            videoLastQuality = SdlGpuVideoQuality::Off;
        }
        stagedCommands.reset();
        stagedHasTargetUpload = false;
        stagedHasLocalCopy = false;
        stagedSubFlushes = 0u;
        stagedRenderPasses = 0u;
        stagedUploadCycles = 0u;
        vertexCursor = 0u;
        feedbackUploadCursor = 0u;
        device.resetStagedUploadCursors();
        if (targets)
            targets->resetUploadCursor();
        if (textures)
            textures->resetUploadCursor();
    }

    SDL_GPUCommandBuffer *ensureStagedCommands(std::string &error) {
        if (!stagedCommands) {
            stagedCommands.reset(SDL_AcquireGPUCommandBuffer(device.handle()));
            if (!stagedCommands) {
                error = std::string("SDL_AcquireGPUCommandBuffer(staged): ") + SDL_GetError();
                return nullptr;
            }
        }
        return stagedCommands.get();
    }

    static bool alphaTestAlwaysFailsPrimitive(const GSPrimitiveBatch &batch) {
        const GSDrawState &state = batch.state;
        const GsTestState test = gsDecodeTest(state.context.test);
        if (!test.alphaTestEnabled || test.alphaFail != kAfailKeep || batch.vertexCount == 0u)
            return false;
        if (test.alphaTest == kAlphaNever)
            return true;
        if (test.alphaTest == kAlphaAlways)
            return false;

        uint32_t lo = 255u;
        uint32_t hi = 0u;
        if (state.prim.type == GS_PRIM_SPRITE && batch.vertexCount >= 2u) {
            lo = hi = batch.vertices[1].a;
        } else {
            for (uint8_t i = 0u; i < batch.vertexCount; ++i) {
                const uint32_t a = batch.vertices[i].a;
                lo = std::min(lo, a);
                hi = std::max(hi, a);
            }
        }

        uint32_t outLo = 0u;
        uint32_t outHi = 0u;
        if (!state.prim.tme || !state.context.tex0.tcc) {
            outLo = lo;
            outHi = hi;
        } else if (state.context.tex0.tfx == 0u) { // TFX_MODULATE
            outLo = 0u;
            // Exact 0 stays 0; for non-zero alpha leave +1 margin for float rounding.
            outHi = (hi == 0u) ? 0u : std::min<uint32_t>(255u, (255u * hi + 127u) / 128u + 1u);
        } else {
            return false;
        }

        const uint32_t ref = test.alphaReference;
        switch (test.alphaTest) {
        case kAlphaLess:     return outLo >= ref;
        case kAlphaLEqual:   return outLo > ref;
        case kAlphaEqual:    return ref < outLo || ref > outHi;
        case kAlphaGEqual:   return outHi < ref;
        case kAlphaGreater:  return outHi <= ref;
        case kAlphaNotEqual: return outLo == ref && outHi == ref;
        default:             return false;
        }
    }

    static constexpr size_t kMaxInFlightSubmits = 8u;
    std::array<SDL_GPUFence *, kMaxInFlightSubmits> submitFences{};
    size_t submitFenceCursor = 0u;
    // DQ8_GFX_TRACE_RESOLVES only: waits on an occupied ring slot, how many of them
    // found the GPU still busy, and the time in SDL's submit call and in those waits.
    uint64_t submitRingWaits = 0u;
    uint64_t submitRingBlocked = 0u;
    uint64_t submitRingWaitNanos = 0u;
    uint64_t submitCallNanos = 0u;

    void retireAllSubmitFences() {
        if (!device.valid())
            return;
        for (SDL_GPUFence *&fence : submitFences) {
            if (!fence)
                continue;
            SDL_WaitForGPUFences(device.handle(), true, &fence, 1u);
            SDL_ReleaseGPUFence(device.handle(), fence);
            fence = nullptr;
        }
        submitFenceCursor = 0u;
    }

    bool submitStagedCommands() {
        if (!stagedCommands) {
            resetStagedState();
            return true;
        }
        SDL_GPUCommandBuffer *commands = stagedCommands.release();
        stagedHasTargetUpload = false;
        stagedHasLocalCopy = false;
        stagedSubFlushes = 0u;
        stagedRenderPasses = 0u;
        stagedUploadCycles = 0u;
        vertexCursor = 0u;
        feedbackUploadCursor = 0u;
        device.resetStagedUploadCursors();
        if (targets)
            targets->resetUploadCursor();
        if (textures)
            textures->resetUploadCursor();
        const bool traced = resolveTraceEnabled();
        const auto submitStart = traced ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        if (traced)
            submitCallNanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - submitStart).count());
        if (!fence)
            return setError(std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(staged): ") + SDL_GetError());
        SDL_GPUFence *&slot = submitFences[submitFenceCursor];
        if (slot) {
            const bool busy = traced && !SDL_QueryGPUFence(device.handle(), slot);
            const auto waitStart = traced ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            SDL_WaitForGPUFences(device.handle(), true, &slot, 1u);
            if (traced) {
                ++submitRingWaits;
                if (busy)
                    ++submitRingBlocked;
                submitRingWaitNanos += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - waitStart).count());
            }
            SDL_ReleaseGPUFence(device.handle(), slot);
            slot = nullptr;
        }
        slot = fence;
        submitFenceCursor = (submitFenceCursor + 1u) % kMaxInFlightSubmits;
        ++gpuSubmits;
        return true;
    }

    SDL_GPUBuffer *vertexBuffer = nullptr;
    uint32_t vertexBufferCapacity = 0u;
    SDL_GPUTransferBuffer *vertexUpload = nullptr;
    uint32_t vertexUploadCapacity = 0u;
    SDL_GPUTransferBuffer *feedbackUpload = nullptr;
    uint32_t feedbackUploadCapacity = 0u;
    std::vector<uint8_t> pendingFeedbackTailBytes;
    size_t pendingFeedbackTailSize = 0u;
    std::vector<uint32_t> feedbackTailScratch;
    SDL_GPUTexture *dummyTexture = nullptr;
    // Snapshot textures, one per size. Copies into them cycle, so each draw
    // keeps the snapshot it sampled while later ones are taken.
    struct FeedbackTexture {
        uint32_t width, height;
        SDL_GPUTexture *texture;
    };
    std::vector<FeedbackTexture> feedbackTextures;
    // What the feedback batches at the end of the queue have drawn since their
    // snapshot. A draw that reads none of it can share that snapshot.
    GsRegion feedbackWritten;
    size_t feedbackSnapshotBatch = SIZE_MAX;

    // Set when this backend owns the window. Present() then composes into the
    // swapchain instead of handing pixels back through host memory.
    SDL_Window *window = nullptr;
    // Staging for the fallback path, where the frame had to be composed on the
    // CPU and has to get back onto the GPU to be shown.
    SDL_GPUTexture *presentUpload = nullptr;
    uint32_t presentUploadWidth = 0u;
    uint32_t presentUploadHeight = 0u;
    struct PresentationSlot {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        // The internal scale the picture was composed at: its native frame is width / scale.
        uint32_t scale = 1u;
        SDL_GPUFence *prepared = nullptr, *displayed = nullptr;
        bool leased = false;
    };
    struct PresentationPool {
        std::mutex mutex;
        std::condition_variable available;
        std::array<PresentationSlot, 3> slots{};
        bool closing = false;
    };
    struct PreparedFrame final : GSPreparedPresentation {
        std::shared_ptr<PresentationPool> pool;
        size_t slot;
        PresentationFrame frame;
        bool haveFrame = false, gsActive = false, download = false;
        PreparedFrame(std::shared_ptr<PresentationPool> pool, size_t slot)
            : pool(std::move(pool)), slot(slot) {}
        ~PreparedFrame() override {
            std::lock_guard lock(pool->mutex);
            pool->slots[slot].leased = false;
            pool->available.notify_one();
        }
    };
    std::shared_ptr<PresentationPool> presentationPool = std::make_shared<PresentationPool>();
    PresentationSlot *preparingSlot = nullptr;
    // Worker-only aliases into the slot currently being prepared.
    SDL_GPUTexture *presentSource = nullptr;
    uint32_t presentSourceWidth = 0u;
    uint32_t presentSourceHeight = 0u;
    bool windowCloseRequested = false;
    SdlPadInput pad;

    // Window-thread state: the overlay, how the picture is fitted, and the
    // textures the fitting and captures need.
    SdlGpuOverlay *overlay = nullptr;
    bool overlayCaptured = false;
    SdlGpuDisplayOptions displayOptions{};
    SDL_GPUPresentMode appliedPresentMode = SDL_GPU_PRESENTMODE_VSYNC;
    SdlGpuBackend::GameWidescreenQuery widescreenQuery = nullptr;
    size_t lastDisplayedSlot = SIZE_MAX;
    // Anything shown, and the last frame the game itself presented.
    std::chrono::steady_clock::time_point lastShown{};
    std::chrono::steady_clock::time_point lastGameFrame{};
    SdlGpuRect lastRect{};
    struct ScratchTexture {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
    };
    ScratchTexture sharpTexture, compositeTexture, captureTexture;
    ScratchTexture resampleTexture;
    bool resampleFailureReported = false;
    // The picture without its edge border, for hideEdgeBorder.
    ScratchTexture borderTexture;
    bool borderFailureReported = false;
    // The CRT filter (displayOptions.crt): the picture is drawn into pictureTexture, and the
    // filter writes crtTexture. After a failure the plain picture is shown until the
    // filter changes, or the picture's size when it was the textures that failed.
    ScratchTexture pictureTexture, crtTexture;
    SdlGpuCrt crt{device};
    const std::chrono::steady_clock::time_point crtClockStart = std::chrono::steady_clock::now();
    bool crtFailed = false;
    SdlGpuCrtFilter crtFailedFilter = SdlGpuCrtFilter::Off;
    uint32_t crtFailedWidth = 0u, crtFailedHeight = 0u; // size whose textures failed; 0 otherwise
    bool crtTextureFailureForTests = false;
    std::atomic<uint64_t> crtFrames{0u};
    std::atomic<uint64_t> crtFallbacks{0u};
    std::atomic<uint64_t> crtWarnings{0u};
    SDL_GPUTexture *ct16TailCt32 = nullptr;
    uint32_t ct16TailCt32W = 0u, ct16TailCt32H = 0u;
    SDL_GPUTexture *ct16TailCt16 = nullptr;
    uint32_t ct16TailCt16W = 0u, ct16TailCt16H = 0u;
    struct CaptureRequest {
        bool withOverlay = false;
        SdlGpuCaptureCallback done;
    };
    std::vector<CaptureRequest> captureRequests;
    std::string lastWindowError;
    std::atomic<uint32_t> requestedScale{0u};
    std::atomic<uint32_t> activeScale{1u};
    // The button icon style plus one, so zero means no request is waiting.
    std::atomic<uint32_t> requestedButtonIcons{0u};
    // Removes the PS2's one-line display blend; read by the composing thread.
    // DQ8_GFX_REMOVE_LINE_BLEND sets it for the trace replay, which has no menu.
    std::atomic<bool> removeLineBlend{std::getenv("DQ8_GFX_REMOVE_LINE_BLEND") != nullptr};
    // Menu options for the 2D filter and the video enhancer.
    std::atomic<SdlGpuSmooth2d> smooth2d{SdlGpuSmooth2d::Off};
    std::atomic<SdlGpuAnisotropy> anisotropy{SdlGpuAnisotropy::Off};
    std::atomic<SdlGpuVideoQuality> videoQuality{SdlGpuVideoQuality::Off};
    std::atomic<bool> hdMovies{true};
    std::atomic<bool> hdFontEnabled{false};
    uint64_t previousPresentDraws = 0u;
    uint64_t previousPresentTransfers = 0u;
    uint64_t titlePresents = 0u;
    uint64_t titleActiveFrames = 0u;
    uint64_t titleCompletedStart = 0u;
    bool nativeCaptureAttempted = false;
    uint32_t nativeCaptureNumber = 0u;
    SdlGpuBackend::CompletedRenderCounter completedRenderCounter = nullptr;
    std::chrono::steady_clock::time_point titleSampleStart{};

    uint32_t scale = 1u;
    SdlGpuStats stats{};
    std::string lastError;

    // Wall time spent inside backend entry points, so a slow frame can be
    // attributed to the renderer or to everything else -- guest code, the GIF
    // frontend, the movie decoder -- without a profiler.
    uint64_t backendNanos = 0u;
    std::atomic<uint64_t> displayNanos{0u};
    // Presentation counters read by presentTimings from any thread, so atomic.
    std::atomic<uint64_t> displayedFrames{0u};
    std::atomic<uint64_t> gpuWaitNanos{0u};
    std::atomic<uint64_t> swapchainWaitNanos{0u};
    uint64_t flushNanos = 0u;
    uint64_t flushCalls = 0u;
    uint64_t gpuSubmits = 0u;
    uint64_t recordSnapshotCalls = 0u;
    uint64_t snapshotFeedbackCalls = 0u;
    uint64_t presentRetireNanos = 0u;
    uint64_t presentComposeNanos = 0u;
    uint64_t snapFbNanos = 0u;
    uint64_t prepViewNanos = 0u;
    uint64_t texAcquireNanos = 0u;
    uint64_t transferNanos = 0u;
    uint64_t gpuLocalNanos = 0u;
    uint64_t gpuLocalCalls = 0u;
    uint64_t fbSnapSelfCalls = 0u;
    uint64_t fbSnapOtherCalls = 0u;
    uint64_t fbSnapRightColCalls = 0u;
    uint64_t fbSnapUploadCalls = 0u;
    uint64_t culledZeroPrimitives = 0u;

    // Only the stats report reads the total, and two clock reads per command
    // cost the worker a couple of percent.
    struct ScopedTimer {
        uint64_t &sink;
        bool timed = statsInterval() != 0u;
        std::chrono::steady_clock::time_point start =
            timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        explicit ScopedTimer(uint64_t &target) : sink(target) {}
        ~ScopedTimer() {
            if (!timed)
                return;
            sink += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
        }
    };
    struct DisplayTimer {
        std::atomic<uint64_t> &sink;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        explicit DisplayTimer(std::atomic<uint64_t> &sink) : sink(sink) {}
        ~DisplayTimer() {
            sink.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
        }
    };

    bool setError(std::string message) {
        lastError = std::move(message);
        return false;
    }

    // -----------------------------------------------------------------
    // Local-memory synchronisation
    // -----------------------------------------------------------------

    // Draws are deferred, so anything that touches local memory has to land
    // them first: otherwise a transfer would overwrite a region whose pending
    // draws had not happened yet, and the draws would then be applied on top.
    bool settleFor(const GsPageSet &pages, bool hostWrite = false, const GsPageSet &covered = {}) {
        abandonIndexedPatch();
        flushStencilRun();
        const bool touchesDraws =
            !batches.empty() && ((pendingSurfacePages | pendingReadPages) & pages).any();
        const bool touchesIdx8 =
            textures && textures->hasPendingIndex8() && textures->pendingIndex8Touches(pages);
        if (touchesDraws || touchesIdx8) {
            if (!flushDraws(false))
                return false;
        }
        if (!hostWrite && !targets->ownsAny(pages))
            return true;
        std::string error;
        if (!(hostWrite ? targets->resolveForHostWrite(pages, error, covered) : targets->resolve(pages, error)))
            return setError(std::move(error));
        return true;
    }

    bool settleAll() {
        abandonIndexedPatch();
        if (!flushDraws(true))
            return false;
        std::string error;
        if (!targets->resolveAll(error))
            return setError(std::move(error));
        return true;
    }

    // True when a queued batch draws into any of these pages, so their content
    // is not yet in the render target -- let alone in local memory.
    bool pendingDrawsTouch(const GsPageSet &pages) const {
        return (pendingPages & pages).any();
    }

    bool pendingDrawsTouchOthers(const GsPageSet &pages, const GsSurface *surface) const {
        for (const auto &target : pendingTargets) {
            if (target.color != surface && (target.pages & pages).any())
                return true;
        }
        return false;
    }

    struct LocalCopyKey {
        uint32_t psm, sbp, sbw, ssax, ssay, dbp, dbw, dsax, dsay, width, height;
        uint32_t fromBase, fromBw, fromW, fromH, toBase, toBw, toW, toH;
        bool fromCpu = false;
        bool operator==(const LocalCopyKey &) const = default;
    };
    struct LocalCopyCacheEntry {
        LocalCopyKey key{};
        bool valid = false;
        GsRegion box{};
        std::vector<uint32_t> mapping;
    };
    std::vector<LocalCopyCacheEntry> localCopyCache;
    SDL_GPUTexture *cpuLocalSource = nullptr;
    SDL_GPUTransferBuffer *cpuLocalUpload = nullptr;

    // A local-to-local transfer between CT32 render targets, done on the GPU.
    // The CPU path reads both targets back -- a stall each, and at a scale
    // above 1 a downsample -- and DQ8 copies 8-bit texture strips inside its
    // character layer for every frame of a dialogue close-up. The swizzle
    // tables say which source byte lands in which destination byte; the GPU
    // applies that per sub-sample plane. Anything else keeps the CPU path.
    bool gpuLocalCopy(const GSTransferCommand &command) {
        static const bool disabled = std::getenv("DQ8_GFX_CPU_LOCAL_COPY") != nullptr;
        const GSBitBltBuf &blt = command.bitbltbuf;
        const uint32_t psm = blt.spsm & 0x3fu;
        if (disabled || command.direction != 2u || psm != (blt.dpsm & 0x3fu))
            return false;
        uint32_t bytesPerPixel = 0u;
        switch (psm) {
        case GS_PSM_T8: bytesPerPixel = 1u; break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S: bytesPerPixel = 2u; break;
        case GS_PSM_CT24: bytesPerPixel = 3u; break;
        case GS_PSM_CT32: bytesPerPixel = 4u; break;
        default: return false;
        }
        const uint32_t width = command.trxreg.rrw, height = command.trxreg.rrh;
        if (width == 0u || height == 0u || width * height > 512u * 512u)
            return false;
        const uint32_t sbw = std::max<uint32_t>(blt.sbw, 1u), dbw = std::max<uint32_t>(blt.dbw, 1u);
        GsPageSet sourcePages, destinationPages;
        gsMarkPages(sourcePages, blt.sbp, sbw, psm, width, height, command.trxpos.ssax, command.trxpos.ssay);
        gsMarkPages(destinationPages, blt.dbp, dbw, psm, width, height, command.trxpos.dsax, command.trxpos.dsay);
        GsSurface *from = targets->nativeOwner(sourcePages, true);
        GsSurface *to = targets->nativeOwner(destinationPages, true);
        // Pages that several GPU surfaces own, none of which holds all of a side, are merged into
        // one native owner by GPU page copies, so the copy still runs on the GPU instead of
        // resolving both sides to local memory. Overlapping source and destination keep the CPU
        // path, as they always did.
        if (((!from && targets->ownsAny(sourcePages)) || (!to && targets->ownsAny(destinationPages))) &&
            (sourcePages & destinationPages).none()) {
            if (stagedUploadCycles >= 128u && !submitStagedCommands())
                return false;
            std::string error;
            SDL_GPUCommandBuffer *merge = ensureStagedCommands(error);
            if (!merge)
                return setError(std::move(error));
            std::string mergeError;
            bool merged = false;
            if (!from && targets->ownsAny(sourcePages))
                merged |= targets->consolidateNativeOwner(sourcePages, true, mergeError, merge) != nullptr;
            // A merge moves pages between owners, so each side is looked up again before the next.
            from = targets->nativeOwner(sourcePages, true);
            to = targets->nativeOwner(destinationPages, true);
            if (!to && targets->ownsAny(destinationPages) && mergeError.empty())
                merged |= targets->consolidateNativeOwner(destinationPages, true, mergeError, merge) != nullptr;
            if (!mergeError.empty())
                return setError(std::move(mergeError));
            if (merged)
                ++stagedUploadCycles;
            from = targets->nativeOwner(sourcePages, true);
            to = targets->nativeOwner(destinationPages, true);
        }
        const bool fromCpu = !from && to && to->texture &&
                             vram.attached() && width <= 512u && height <= 512u &&
                             !targets->ownsAny(sourcePages) && (sourcePages & destinationPages).none();
        if (!fromCpu && (!from || !to || from->scale != to->scale || !from->texture || !to->texture))
            return false;

        const LocalCopyKey key{
            psm, blt.sbp, sbw, command.trxpos.ssax, command.trxpos.ssay,
            blt.dbp, dbw, command.trxpos.dsax, command.trxpos.dsay, width, height,
            fromCpu ? 0u : from->base, fromCpu ? 0u : from->bufferWidth,
            fromCpu ? 0u : from->width, fromCpu ? 0u : from->height,
            to->base, to->bufferWidth, to->width, to->height,
            fromCpu,
        };
        size_t cacheIdx = SIZE_MAX;
        for (size_t i = 0u; i < localCopyCache.size(); ++i) {
            if (localCopyCache[i].key == key) {
                cacheIdx = i;
                break;
            }
        }
        if (cacheIdx == SIZE_MAX) {
            constexpr uint32_t kGsVramBytes = 4u * 1024u * 1024u;
            auto address = [psm](uint32_t base, uint32_t bw, uint32_t x, uint32_t y) {
                switch (psm) {
                case GS_PSM_T8: return GSPSMT8::addrPSMT8(base, bw, x, y);
                case GS_PSM_CT16: return GSPSMCT16::addrPSMCT16(base, bw, x, y);
                case GS_PSM_CT16S: return GSPSMCT16::addrPSMCT16S(base, bw, x, y);
                default: return GSPSMCT32::addrPSMCT32(base, bw, x, y);
                }
            };
            // Where each word of a page sits in a CT32 page: the inverse swizzle.
            static const std::array<uint16_t, 2048> wordPixel = [] {
                std::array<uint16_t, 2048> table{};
                for (uint32_t y = 0u; y < 32u; ++y)
                    for (uint32_t x = 0u; x < 64u; ++x)
                        table[GSPSMCT32::addrPSMCT32(0u, 1u, x, y) >> 2u] = static_cast<uint16_t>(x | (y << 8u));
                return table;
            }();
            // A byte address as (pixel, byte) of a CT32 surface covering whole pages.
            auto place = [](const GsSurface &surface, uint32_t byteAddress, uint32_t &x, uint32_t &y) {
                const uint32_t page = (byteAddress >> 13u) % kGsPageCount;
                const uint32_t relative = (page + kGsPageCount - (surface.base >> 5u)) % kGsPageCount;
                const uint16_t pixel = wordPixel[(byteAddress & 8191u) >> 2u];
                x = (relative % surface.bufferWidth) * 64u + (pixel & 0xffu);
                y = (relative / surface.bufferWidth) * 32u + (pixel >> 8u);
                return x < surface.width && y < surface.height;
            };

            struct Byte {
                uint32_t x, y, byte, code;
            };
            std::vector<Byte> bytes;
            std::vector<uint32_t> sourceAddresses, destinationAddresses;
            bytes.reserve(size_t(width) * height * bytesPerPixel);
            GsRegion box{~0u, ~0u, 0u, 0u};
            bool ok = true;
            for (uint32_t row = 0u; row < height && ok; ++row) {
                for (uint32_t column = 0u; column < width; ++column) {
                    const uint32_t source = address(blt.sbp, sbw, command.trxpos.ssax + column, command.trxpos.ssay + row);
                    const uint32_t destination = address(blt.dbp, dbw, command.trxpos.dsax + column, command.trxpos.dsay + row);
                    for (uint32_t i = 0u; i < bytesPerPixel; ++i) {
                        const uint32_t sourceByte = (source + i) & (kGsVramBytes - 1u);
                        const uint32_t destinationByte = (destination + i) & (kGsVramBytes - 1u);
                        uint32_t sx = column, sy = row, dx = 0u, dy = 0u;
                        uint32_t srcLane = i;
                        if (fromCpu) {
                            if (!place(*to, destinationByte, dx, dy)) {
                                ok = false;
                                break;
                            }
                        } else {
                            if (!place(*from, sourceByte, sx, sy) || !place(*to, destinationByte, dx, dy)) {
                                ok = false;
                                break;
                            }
                            srcLane = sourceByte & 3u;
                        }
                        bytes.push_back({dx, dy, destinationByte & 3u,
                                         0x80000000u | (srcLane << 24u) | (sy << 12u) | sx});
                        if (!fromCpu)
                            sourceAddresses.push_back(sourceByte);
                        destinationAddresses.push_back(destinationByte);
                        box.x0 = std::min(box.x0, dx);
                        box.y0 = std::min(box.y0, dy);
                        box.x1 = std::max(box.x1, dx + 1u);
                        box.y1 = std::max(box.y1, dy + 1u);
                    }
                    if (!ok)
                        break;
                }
            }
            if (ok) {
                // Overlapping ranges depend on the GS's scan order; the CPU follows it.
                std::sort(sourceAddresses.begin(), sourceAddresses.end());
                for (uint32_t destination : destinationAddresses) {
                    if (std::binary_search(sourceAddresses.begin(), sourceAddresses.end(), destination)) {
                        ok = false;
                        break;
                    }
                }
            }
            LocalCopyCacheEntry entry{};
            entry.key = key;
            entry.valid = ok;
            if (ok) {
                entry.box = box;
                entry.mapping.assign(size_t(box.width()) * box.height() * 4u, 0u);
                for (const Byte &byte : bytes)
                    entry.mapping[(size_t(byte.y - box.y0) * box.width() + (byte.x - box.x0)) * 4u + byte.byte] = byte.code;
            }
            if (localCopyCache.size() >= 64u)
                localCopyCache.erase(localCopyCache.begin());
            localCopyCache.push_back(std::move(entry));
            cacheIdx = localCopyCache.size() - 1u;
        }
        const LocalCopyCacheEntry &cached = localCopyCache[cacheIdx];
        if (!cached.valid)
            return false;

        std::string error;
        const bool needRefreshFrom = !fromCpu && (!from->cpuPatches.empty() || !from->needsUpload.empty());
        const bool needRefreshTo = (fromCpu || to != from) && (!to->cpuPatches.empty() || !to->needsUpload.empty());
        if (stagedUploadCycles >= 128u && !submitStagedCommands())
            return false;
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return setError(std::move(error));
        if (needRefreshFrom || needRefreshTo) {
            std::vector<GsSurface *> refreshList;
            if (needRefreshFrom) refreshList.push_back(from);
            if (needRefreshTo) refreshList.push_back(to);
            if (!targets->recordRefreshes(refreshList, commands, error))
                return setError(std::move(error));
            ++stagedUploadCycles;
        }
        SDL_GPUTexture *sourceTexture = fromCpu ? nullptr : from->texture;
        if (fromCpu) {
            if (!cpuLocalSource) {
                SDL_GPUTextureCreateInfo texInfo{};
                texInfo.type = SDL_GPU_TEXTURETYPE_2D;
                texInfo.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
                texInfo.width = 512u;
                texInfo.height = 512u;
                texInfo.layer_count_or_depth = 1u;
                texInfo.num_levels = 1u;
                texInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
                texInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
                cpuLocalSource = SDL_CreateGPUTexture(device.handle(), &texInfo);
                if (!cpuLocalSource)
                    return setError(std::string("SDL_CreateGPUTexture(cpu local copy): ") + SDL_GetError());
            }
            if (!cpuLocalUpload) {
                SDL_GPUTransferBufferCreateInfo bufInfo{};
                bufInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
                bufInfo.size = 512u * 512u * 4u;
                cpuLocalUpload = SDL_CreateGPUTransferBuffer(device.handle(), &bufInfo);
                if (!cpuLocalUpload)
                    return setError(std::string("SDL_CreateGPUTransferBuffer(cpu local copy): ") + SDL_GetError());
            }
            void *mapped = SDL_MapGPUTransferBuffer(device.handle(), cpuLocalUpload, true);
            if (!mapped)
                return setError(std::string("SDL_MapGPUTransferBuffer(cpu local copy): ") + SDL_GetError());
            auto *dstPixels = static_cast<uint8_t *>(mapped);
            const uint8_t *vramBytes = vram.data();
            constexpr uint32_t kVramMask = 4u * 1024u * 1024u - 1u;
            auto address = [psm](uint32_t base, uint32_t bw, uint32_t x, uint32_t y) {
                switch (psm) {
                case GS_PSM_T8: return GSPSMT8::addrPSMT8(base, bw, x, y);
                case GS_PSM_CT16: return GSPSMCT16::addrPSMCT16(base, bw, x, y);
                case GS_PSM_CT16S: return GSPSMCT16::addrPSMCT16S(base, bw, x, y);
                default: return GSPSMCT32::addrPSMCT32(base, bw, x, y);
                }
            };
            for (uint32_t row = 0u; row < height; ++row) {
                uint8_t *rowOut = dstPixels + size_t(row) * width * 4u;
                for (uint32_t column = 0u; column < width; ++column) {
                    const uint32_t srcAddr = address(blt.sbp, sbw, command.trxpos.ssax + column, command.trxpos.ssay + row);
                    uint8_t *px = rowOut + column * 4u;
                    px[0] = vramBytes[srcAddr & kVramMask];
                    px[1] = bytesPerPixel > 1u ? vramBytes[(srcAddr + 1u) & kVramMask] : 0u;
                    px[2] = bytesPerPixel > 2u ? vramBytes[(srcAddr + 2u) & kVramMask] : 0u;
                    px[3] = bytesPerPixel > 3u ? vramBytes[(srcAddr + 3u) & kVramMask] : 0u;
                }
            }
            SDL_UnmapGPUTransferBuffer(device.handle(), cpuLocalUpload);
            SDL_GPUCopyPass *copyPass = SDL_BeginGPUCopyPass(commands);
            if (!copyPass)
                return setError(std::string("SDL_BeginGPUCopyPass(cpu local copy): ") + SDL_GetError());
            SDL_GPUTextureTransferInfo transferInfo{};
            transferInfo.transfer_buffer = cpuLocalUpload;
            transferInfo.offset = 0u;
            transferInfo.pixels_per_row = width;
            transferInfo.rows_per_layer = height;
            SDL_GPUTextureRegion region{};
            region.texture = cpuLocalSource;
            region.w = width;
            region.h = height;
            region.d = 1u;
            SDL_UploadToGPUTexture(copyPass, &transferInfo, &region, true);
            SDL_EndGPUCopyPass(copyPass);
            sourceTexture = cpuLocalSource;
        }
        const SDL_Rect rect{int(cached.box.x0), int(cached.box.y0), int(cached.box.width()), int(cached.box.height())};
        if (!device.localCopy(sourceTexture, to->texture, to->width, to->height, to->scale, rect,
                              cached.mapping, error, commands, fromCpu ? 1u : to->scale))
            return setError(std::move(error));
        stagedHasLocalCopy = true;
        ++stagedUploadCycles;
        ++stagedRenderPasses;
        // The box can cover pages the copy did not write, so only destinationPages are owned here.
        targets->markDrawn(*to, cached.box, destinationPages);
        // Other views of those pages are stale now; the destination keeps them.
        targets->invalidate(destinationPages, true);
        // What the destination now holds was copied, not drawn: its key cannot come from local memory.
        targets->markLocalCopy(destinationPages);
        if (textures)
            textures->invalidate(destinationPages, GsTextureCache::InvalidationSource::Draw);
        ++stats.gpuLocalCopies;
        return true;
    }

    // A write to local memory invalidates both caches: a render target holding
    // that region is now stale, and so is any texture built from it.
    void invalidatePages(const GsPageSet &pages) {
        lastSubmitValid = false;
        if (!patchingHostWrite) {
            // A covered CT24 host write keeps the high byte of the pages it covers, so the
            // GPU-owned ones among them take colour-only patches and keep their alpha.
            GsPageSet rgbOnly;
            if (ct24Uploading)
                rgbOnly = targets->gpuAlphaPages() & pages & transferCoveredPages;
            targets->invalidate(pages, false, rgbOnly);
        }
        if (textures)
            textures->invalidate(pages, GsTextureCache::InvalidationSource::HostWrite);
    }

    // -----------------------------------------------------------------
    // Primitive assembly
    // -----------------------------------------------------------------

    static GsGpuVertex makeVertex(const GSVertex &vertex,
                                  const GSDrawState &state,
                                  float offsetX,
                                  float offsetY,
                                  float depthScale) {
        GsGpuVertex out{};
        out.x = vertex.x - offsetX;
        out.y = vertex.y - offsetY;
        out.z = std::clamp(static_cast<float>(vertex.z * depthScale), 0.0f, 1.0f);
        out.q = vertex.q;
        if (state.prim.fst) {
            // UV is a 1/16-texel fixed-point pair.
            out.s = static_cast<float>(vertex.u) / 16.0f;
            out.t = static_cast<float>(vertex.v) / 16.0f;
        } else {
            out.s = vertex.s;
            out.t = vertex.t;
        }
        out.r = static_cast<float>(vertex.r) / 255.0f;
        out.g = static_cast<float>(vertex.g) / 255.0f;
        out.b = static_cast<float>(vertex.b) / 255.0f;
        out.a = static_cast<float>(vertex.a) / 255.0f;
        out.fog = static_cast<float>(vertex.fog) / 255.0f;
        return out;
    }

    // Texel limits of the anisotropic triangles appended from `first` on. Each
    // takes the rectangle sampledTextureBounds gives its batch, maximum inclusive
    // and packed as u + v * 1024, so no tap leaves the texels the texture cache
    // updated for it. Without one, the sentinel (minimum above maximum) means no
    // limit. gs_draw.frag reads them with kFragFlagAnisotropic.
    void setAnisoTexelLimits(const GSPrimitiveBatch &batch, uint32_t first) {
        float minTexel = 1025.0f;
        float maxTexel = 0.0f;
        GsRegion bounds;
        if (sampledTextureBounds(batch, bounds)) {
            minTexel = static_cast<float>(bounds.x0 + bounds.y0 * 1024u);
            maxTexel = static_cast<float>((bounds.x1 - 1u) + (bounds.y1 - 1u) * 1024u);
        }
        for (size_t index = first; index < vertices.size(); ++index) {
            vertices[index].texelMin = minTexel;
            vertices[index].texelMax = maxTexel;
        }
    }

    // Expands one GS primitive into triangles. Points and lines become thin
    // quads rather than host points and lines, whose rasterisation rules and
    // width limits vary by driver.
    // texelShiftU/V move a sprite's texels (in texels, after the map) onto an HD
    // replacement's grid. Zero for everything else. scale is the target's resolution
    // scale: the edge strips need it to find the device pixels the quad leaves out.
    void appendPrimitive(const GSPrimitiveBatch &batch,
                         float offsetX,
                         float offsetY,
                         float depthScale,
                         const GsSpriteMap *spriteMap = nullptr,
                         float texelShiftU = 0.0f,
                         float texelShiftV = 0.0f,
                         uint32_t scale = 1u) {
        const GSDrawState &state = batch.state;
        auto convert = [&](const GSVertex &vertex) {
            return makeVertex(vertex, state, offsetX, offsetY, depthScale);
        };
        auto quad = [&](GsGpuVertex a, GsGpuVertex b, GsGpuVertex c, GsGpuVertex d) {
            vertices.push_back(a);
            vertices.push_back(b);
            vertices.push_back(c);
            vertices.push_back(a);
            vertices.push_back(c);
            vertices.push_back(d);
        };

        switch (state.prim.type) {
        case GS_PRIM_POINT: {
            const GsGpuVertex v = convert(batch.vertices[0]);
            GsGpuVertex a = v, b = v, c = v, d = v;
            a.x = std::floor(v.x);
            a.y = std::floor(v.y);
            b.x = a.x + 1.0f;
            b.y = a.y;
            c.x = a.x + 1.0f;
            c.y = a.y + 1.0f;
            d.x = a.x;
            d.y = a.y + 1.0f;
            quad(a, b, c, d);
            break;
        }
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP: {
            const GsGpuVertex v0 = convert(batch.vertices[0]);
            const GsGpuVertex v1 = convert(batch.vertices[1]);
            float dx = v1.x - v0.x;
            float dy = v1.y - v0.y;
            const float length = std::sqrt(dx * dx + dy * dy);
            if (length < 1.0e-6f) {
                GsGpuVertex a = v0, b = v0, c = v0, d = v0;
                b.x += 1.0f;
                c.x += 1.0f;
                c.y += 1.0f;
                d.y += 1.0f;
                quad(a, b, c, d);
                break;
            }
            // Half a pixel either side of the centre line.
            const float nx = -dy / length * 0.5f;
            const float ny = dx / length * 0.5f;
            GsGpuVertex a = v0, b = v0, c = v1, d = v1;
            a.x = v0.x + nx;
            a.y = v0.y + ny;
            b.x = v0.x - nx;
            b.y = v0.y - ny;
            c.x = v1.x - nx;
            c.y = v1.y - ny;
            d.x = v1.x + nx;
            d.y = v1.y + ny;
            quad(a, b, c, d);
            break;
        }
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
            vertices.push_back(convert(batch.vertices[0]));
            vertices.push_back(convert(batch.vertices[1]));
            vertices.push_back(convert(batch.vertices[2]));
            break;
        case GS_PRIM_SPRITE: {
            GsGpuVertex v0 = convert(batch.vertices[0]);
            GsGpuVertex v1 = convert(batch.vertices[1]);
            // s and t are texels here (fst: UV / 16). The map's offsets move
            // each corner onto the texel the GS reads, before the corners are
            // reordered below.
            const bool mapped = spriteMap != nullptr && spriteMap->valid;
            if (mapped) {
                v0.s += spriteMap->deltaU0;
                v0.t += spriteMap->deltaV0;
                v1.s += spriteMap->deltaU1;
                v1.t += spriteMap->deltaV1;
            }
            if (texelShiftU != 0.0f || texelShiftV != 0.0f) {
                v0.s += texelShiftU;
                v1.s += texelShiftU;
                v0.t += texelShiftV;
                v1.t += texelShiftV;
            }
            // A sprite takes its colour, depth and fog from the second vertex;
            // only position and texture coordinates come from both.
            GsGpuVertex corner = v1;
            if (mapped) {
                // Written before the copies below, so all four vertices carry it.
                corner.texelMin = static_cast<float>(spriteMap->minU + spriteMap->minV * 1024u);
                corner.texelMax = static_cast<float>(spriteMap->maxU + spriteMap->maxV * 1024u);
            }
            const float x0 = std::min(v0.x, v1.x);
            const float x1 = std::max(v0.x, v1.x);
            const float y0 = std::min(v0.y, v1.y);
            const float y1 = std::max(v0.y, v1.y);
            const float s0 = (v0.x <= v1.x) ? v0.s : v1.s;
            const float s1 = (v0.x <= v1.x) ? v1.s : v0.s;
            const float t0 = (v0.y <= v1.y) ? v0.t : v1.t;
            const float t1 = (v0.y <= v1.y) ? v1.t : v0.t;

            GsGpuVertex a = corner, b = corner, c = corner, d = corner;
            a.x = x0; a.y = y0; a.s = s0; a.t = t0;
            b.x = x1; b.y = y0; b.s = s1; b.t = t0;
            c.x = x1; c.y = y1; c.s = s1; c.t = t1;
            d.x = x0; d.y = y1; d.s = s0; d.t = t1;
            quad(a, b, c, d);
            // Scissor ends are inclusive, so its last column and row are target pixels. When the
            // sprite ends inside one of them, the quad stops short of that pixel's far edge, and
            // the GS still fills the pixel. The quad covers device pixels [ceil(x0 * k), ceil(x1 * k))
            // (see drawnPixels), so a strip is needed only if device pixels are left over before the
            // scissor's far edge at scale k. Strips cover those, each with the texel the GS samples
            // at the scissor's edge (constant across the strip). They do not overlap the quad or
            // each other.
            const float k = static_cast<float>(std::max<uint32_t>(scale, 1u));
            const float sx = static_cast<float>(state.context.scissor.x1);
            const float sy = static_cast<float>(state.context.scissor.y1);
            const bool stripX = x1 > sx && x0 <= sx && std::ceil(x1 * k) < (sx + 1.0f) * k;
            const bool stripY = y1 > sy && y0 <= sy && std::ceil(y1 * k) < (sy + 1.0f) * k;
            const float sEdge = stripX ? s0 + (s1 - s0) * (sx - x0) / (x1 - x0) : 0.0f;
            const float tEdge = stripY ? t0 + (t1 - t0) * (sy - y0) / (y1 - y0) : 0.0f;
            if (stripX) {
                GsGpuVertex e = corner, f = corner, g = corner, h = corner;
                e.x = x1; e.y = y0; e.s = sEdge; e.t = t0;
                f.x = sx + 1.0f; f.y = y0; f.s = sEdge; f.t = t0;
                g.x = sx + 1.0f; g.y = y1; g.s = sEdge; g.t = t1;
                h.x = x1; h.y = y1; h.s = sEdge; h.t = t1;
                edgeStripQuads.push_back(static_cast<uint32_t>(vertices.size()));
                quad(e, f, g, h);
            }
            if (stripY) {
                GsGpuVertex e = corner, f = corner, g = corner, h = corner;
                e.x = x0; e.y = y1; e.s = s0; e.t = tEdge;
                f.x = x1; f.y = y1; f.s = s1; f.t = tEdge;
                g.x = x1; g.y = sy + 1.0f; g.s = s1; g.t = tEdge;
                h.x = x0; h.y = sy + 1.0f; h.s = s0; h.t = tEdge;
                edgeStripQuads.push_back(static_cast<uint32_t>(vertices.size()));
                quad(e, f, g, h);
            }
            if (stripX && stripY) {
                GsGpuVertex e = corner, f = corner, g = corner, h = corner;
                e.x = x1; e.y = y1; e.s = sEdge; e.t = tEdge;
                f.x = sx + 1.0f; f.y = y1; f.s = sEdge; f.t = tEdge;
                g.x = sx + 1.0f; g.y = sy + 1.0f; g.s = sEdge; g.t = tEdge;
                h.x = x1; h.y = sy + 1.0f; h.s = sEdge; h.t = tEdge;
                edgeStripQuads.push_back(static_cast<uint32_t>(vertices.size()));
                quad(e, f, g, h);
            }
            break;
        }
        default:
            break;
        }
    }

    // -----------------------------------------------------------------
    // Batching
    // -----------------------------------------------------------------

    SDL_GPUTexture *feedbackTextureFor(uint32_t width, uint32_t height, std::string &error) {
        for (const FeedbackTexture &feedback : feedbackTextures)
            if (feedback.width == width && feedback.height == height)
                return feedback.texture;
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        SDL_GPUTexture *texture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!texture) {
            error = std::string("SDL_CreateGPUTexture(feedback): ") + SDL_GetError();
            return nullptr;
        }
        feedbackTextures.push_back({width, height, texture});
        return texture;
    }

    bool ensureFeedbackUpload(uint32_t uploadBytes, std::string &error) {
        if (feedbackUpload && feedbackUploadCapacity >= uploadBytes)
            return true;
        if (feedbackUpload && stagedCommands && feedbackUploadCursor != 0u) {
            if (!submitStagedCommands()) {
                error = lastError;
                return false;
            }
        }
        if (feedbackUpload)
            SDL_ReleaseGPUTransferBuffer(device.handle(), feedbackUpload);
        feedbackUpload = nullptr;
        feedbackUploadCapacity = 0u;
        feedbackUploadCursor = 0u;
        uint32_t capacity = std::max<uint32_t>(uploadBytes, 512u * 1024u);
        capacity = (capacity + 0xffffu) & ~0xffffu;
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        info.size = capacity;
        feedbackUpload = SDL_CreateGPUTransferBuffer(device.handle(), &info);
        if (!feedbackUpload) {
            error = std::string("SDL_CreateGPUTransferBuffer(feedback tail): ") + SDL_GetError();
            return false;
        }
        feedbackUploadCapacity = capacity;
        return true;
    }

    bool mapFeedbackUploadSlice(uint32_t totalBytes, std::string &error,
                                uint32_t &outBaseOffset, uint8_t *&outMapped) {
        if (!ensureFeedbackUpload(totalBytes, error))
            return false;
        const uint32_t aligned = (totalBytes + 255u) & ~255u;
        if (feedbackUploadCursor + aligned > feedbackUploadCapacity) {
            if (stagedCommands && feedbackUploadCursor != 0u && !submitStagedCommands()) {
                error = lastError;
                return false;
            }
            feedbackUploadCursor = 0u;
        }
        outBaseOffset = feedbackUploadCursor;
        const bool cycle = (outBaseOffset == 0u);
        auto *mapped = static_cast<uint8_t *>(
            SDL_MapGPUTransferBuffer(device.handle(), feedbackUpload, cycle));
        if (!mapped) {
            error = std::string("SDL_MapGPUTransferBuffer(feedback tail): ") + SDL_GetError();
            return false;
        }
        outMapped = mapped + outBaseOffset;
        feedbackUploadCursor = outBaseOffset + aligned;
        return true;
    }

    void fillFeedbackTailPixels(const GsSurface &surface, const FeedbackPadding &padding,
                                uint8_t *dstBase) {
        const uint32_t scale = std::max(surface.scale, 1u);
        uint32_t offset = 0u;
        for (const auto &region : padding.uploads) {
            if (region.empty())
                continue;
            auto *pixels = reinterpret_cast<uint32_t *>(dstBase + offset);
            const uint32_t rowPixels = region.width() * scale;
            feedbackTailScratch.resize(rowPixels);
            for (uint32_t y = region.y0; y < region.y1; ++y) {
                uint32_t *row = pixels + static_cast<size_t>(y - region.y0) * scale * rowPixels;
                for (uint32_t x = region.x0; x < region.x1; ++x) {
                    uint32_t color = vram.read(surface.psm, surface.base, surface.bufferWidth, x, y);
                    if (surface.psm != GS_PSM_CT32) {
                        const uint32_t r = color & 31u, g = (color >> 5u) & 31u, b = (color >> 10u) & 31u;
                        color = ((r << 3u) | (r >> 2u)) | (((g << 3u) | (g >> 2u)) << 8u) |
                                (((b << 3u) | (b >> 2u)) << 16u) | ((color & 0x8000u) << 16u);
                    }
                    for (uint32_t sx = 0u; sx < scale; ++sx)
                        feedbackTailScratch[(x - region.x0) * scale + sx] = color;
                }
                // Built aside and only written out: the upload buffer is
                // write-combined, and reading a row back out of it is slow.
                for (uint32_t sy = 0u; sy < scale; ++sy)
                    std::memcpy(row + static_cast<size_t>(sy) * rowPixels,
                                feedbackTailScratch.data(), rowPixels * 4u);
            }
            offset += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
        }
    }

    struct FeedbackGpuCopy {
        SDL_GPUTexture *texture = nullptr;
        uint32_t srcX = 0u;
        uint32_t srcY = 0u;
        uint32_t dstX = 0u;
        uint32_t dstY = 0u;
        uint32_t w = 0u;
        uint32_t h = 0u;
        uint32_t srcScale = 1u;
    };

    void recordFeedbackCopyOps(SDL_GPUCopyPass *copy, const GsSurface &surface,
                               SDL_GPUTexture *snapshot, uint32_t snapW, uint32_t snapH,
                               const GsRegion &copyRegion, const FeedbackPadding &padding,
                               uint32_t tailOffset, uint32_t tailBytes,
                               const std::vector<FeedbackGpuCopy> *gpuTailCopies = nullptr,
                               const std::vector<GsRegion> *cpuTailSlices = nullptr) {
        (void)snapW;
        (void)snapH;
        const uint32_t scale = std::max(surface.scale, 1u);
        const uint32_t sourceWidth = surface.width * scale;
        const uint32_t sourceHeight = surface.height * scale;
        const uint32_t sx = copyRegion.x0 * scale;
        const uint32_t sy = copyRegion.y0 * scale;
        const uint32_t sw = copyRegion.width() * scale;
        const uint32_t sh = copyRegion.height() * scale;

        SDL_GPUTextureLocation source{}, destination{};
        source.texture = surface.texture;
        source.x = sx;
        source.y = sy;
        destination.texture = snapshot;
        destination.x = sx;
        destination.y = sy;
        SDL_CopyGPUTextureToTexture(copy, &source, &destination, sw, sh, 1u, false);
        if (padding.rightColumn && sourceHeight > 32u * scale) {
            source.x = 0u;
            source.y = 32u * scale;
            destination.x = sourceWidth;
            destination.y = 0u;
            SDL_CopyGPUTextureToTexture(copy, &source, &destination, scale, sourceHeight - 32u * scale, 1u, false);
            ++fbSnapRightColCalls;
        }
        if (gpuTailCopies) {
            for (const FeedbackGpuCopy &item : *gpuTailCopies) {
                if (!item.texture || item.w == 0u || item.h == 0u || item.srcScale != scale)
                    continue;
                source.texture = item.texture;
                source.x = item.srcX * scale;
                source.y = item.srcY * scale;
                destination.texture = snapshot;
                destination.x = item.dstX * scale;
                destination.y = item.dstY * scale;
                SDL_CopyGPUTextureToTexture(copy, &source, &destination,
                                            item.w * scale, item.h * scale, 1u, false);
            }
        }
        if (tailBytes != 0u && feedbackUpload) {
            uint32_t offset = tailOffset;
            if (cpuTailSlices) {
                for (const auto &region : *cpuTailSlices) {
                    if (region.empty()) continue;
                    SDL_GPUTextureTransferInfo from{};
                    from.transfer_buffer = feedbackUpload;
                    from.offset = offset;
                    from.pixels_per_row = region.width() * scale;
                    from.rows_per_layer = region.height() * scale;
                    SDL_GPUTextureRegion to{};
                    to.texture = snapshot;
                    to.x = region.x0 * scale;
                    to.y = region.y0 * scale;
                    to.w = region.width() * scale;
                    to.h = region.height() * scale;
                    to.d = 1u;
                    SDL_UploadToGPUTexture(copy, &from, &to, false);
                    offset += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
                }
                ++fbSnapUploadCalls;
            } else {
                for (const auto &region : padding.uploads) {
                    if (region.empty()) continue;
                    SDL_GPUTextureTransferInfo from{};
                    from.transfer_buffer = feedbackUpload;
                    from.offset = offset;
                    from.pixels_per_row = region.width() * scale;
                    from.rows_per_layer = region.height() * scale;
                    SDL_GPUTextureRegion to{};
                    to.texture = snapshot;
                    to.x = region.x0 * scale;
                    to.y = region.y0 * scale;
                    to.w = region.width() * scale;
                    to.h = region.height() * scale;
                    to.d = 1u;
                    SDL_UploadToGPUTexture(copy, &from, &to, false);
                    offset += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
                }
                ++fbSnapUploadCalls;
            }
        }
    }

    // Copies a surface into its snapshot texture as part of a flush, after
    // the batches recorded before it.
    SDL_GPUTexture *recordSnapshot(SDL_GPUCommandBuffer *commands, const DrawBatch &batch,
                                   uint32_t feedbackTailBase = 0u) {
        const GsSurface &surface = *batch.color;
        const uint32_t scale = std::max(surface.scale, 1u);
        const uint32_t snapW = batch.snapshotWidth != 0u ? batch.snapshotWidth : surface.width * scale;
        const uint32_t snapH = batch.snapshotHeight != 0u ? batch.snapshotHeight : surface.height * scale;
        std::string error;
        SDL_GPUTexture *snapshot = feedbackTextureFor(snapW, snapH, error);
        if (!snapshot) {
            setError(std::move(error));
            return nullptr;
        }
        GsRegion copyRegion = batch.snapshotRegion;
        copyRegion.x0 = std::min(copyRegion.x0, surface.width);
        copyRegion.y0 = std::min(copyRegion.y0, surface.height);
        copyRegion.x1 = std::min(copyRegion.x1, surface.width);
        copyRegion.y1 = std::min(copyRegion.y1, surface.height);
        if (copyRegion.empty())
            copyRegion = surface.wholeRegion();

        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            setError(std::string("SDL_BeginGPUCopyPass(snapshot): ") + SDL_GetError());
            return nullptr;
        }
        recordFeedbackCopyOps(copy, surface, snapshot, snapW, snapH, copyRegion,
                              batch.snapshotPadding, feedbackTailBase + batch.snapshotTailOffset,
                              batch.snapshotTailBytes);
        SDL_EndGPUCopyPass(copy);
        ++stats.feedbackCopies;
        ++recordSnapshotCalls;
        return snapshot;
    }

    void writeFeedbackTailRegions(const GsSurface &surface,
                                  const GsRegion *regions, size_t regionCount,
                                  uint8_t *dstBase) {
        const uint32_t scale = std::max(surface.scale, 1u);
        uint32_t offset = 0u;
        for (size_t i = 0u; i < regionCount; ++i) {
            const GsRegion &region = regions[i];
            if (region.empty())
                continue;
            auto *pixels = reinterpret_cast<uint32_t *>(dstBase + offset);
            const uint32_t rowPixels = region.width() * scale;
            feedbackTailScratch.resize(rowPixels);
            for (uint32_t y = region.y0; y < region.y1; ++y) {
                uint32_t *row = pixels + static_cast<size_t>(y - region.y0) * scale * rowPixels;
                for (uint32_t x = region.x0; x < region.x1; ++x) {
                    uint32_t color = vram.read(surface.psm, surface.base, surface.bufferWidth, x, y);
                    if (surface.psm != GS_PSM_CT32) {
                        const uint32_t r = color & 31u, g = (color >> 5u) & 31u, b = (color >> 10u) & 31u;
                        color = ((r << 3u) | (r >> 2u)) | (((g << 3u) | (g >> 2u)) << 8u) |
                                (((b << 3u) | (b >> 2u)) << 16u) | ((color & 0x8000u) << 16u);
                    }
                    for (uint32_t sx = 0u; sx < scale; ++sx)
                        feedbackTailScratch[(x - region.x0) * scale + sx] = color;
                }
                for (uint32_t sy = 0u; sy < scale; ++sy)
                    std::memcpy(row + static_cast<size_t>(sy) * rowPixels,
                                feedbackTailScratch.data(), rowPixels * 4u);
            }
            offset += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
        }
    }

    bool ensureCt16TailScratch(uint32_t pagesW, uint32_t scale, std::string &error) {
        const uint32_t needW = pagesW * 64u * scale;
        const uint32_t need32H = 32u * scale;
        const uint32_t need16H = 64u * scale;
        const auto ensureTex = [&](SDL_GPUTexture *&tex, uint32_t &curW, uint32_t &curH,
                                   uint32_t w, uint32_t h, const char *label) -> bool {
            if (tex && curW >= w && curH >= h)
                return true;
            if (tex) {
                if (stagedCommands) {
                    if (!submitStagedCommands()) {
                        error = lastError;
                        return false;
                    }
                }
                SDL_ReleaseGPUTexture(device.handle(), tex);
                tex = nullptr;
                curW = curH = 0u;
            }
            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.width = w;
            info.height = h;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            tex = SDL_CreateGPUTexture(device.handle(), &info);
            if (!tex) {
                error = std::string("SDL_CreateGPUTexture(") + label + "): " + SDL_GetError();
                return false;
            }
            curW = w;
            curH = h;
            return true;
        };
        return ensureTex(ct16TailCt32, ct16TailCt32W, ct16TailCt32H, needW, need32H, "ct16 tail ct32") &&
               ensureTex(ct16TailCt16, ct16TailCt16W, ct16TailCt16H, needW, need16H, "ct16 tail ct16");
    }

    SDL_GPUTexture *snapshotFeedback(GsSurface &surface, std::string &error,
                                     const FeedbackPadding &padding, bool allowCt24Tail = false) {
        if (!flushDraws(false))
            return nullptr;
        if (stagedUploadCycles >= 128u && !submitStagedCommands())
            return nullptr;
        ScopedTimer snapTimer(snapFbNanos);
        // Padding regions are in GS pixels; an upscaled snapshot holds each
        // of them as a scale x scale block, like the target's own pixels.
        const uint32_t scale = std::max(surface.scale, 1u);
        const uint32_t sourceWidth = surface.width * scale;
        const uint32_t sourceHeight = surface.height * scale;
        uint32_t width = sourceWidth, height = sourceHeight, uploadBytes = 0u;
        for (const auto &region : padding.uploads) {
            if (region.empty())
                continue;
            width = std::max(width, region.x1 * scale);
            height = std::max(height, region.y1 * scale);
        }

        std::vector<GsSurface *> refreshSurfaces;
        if (!surface.cpuPatches.empty() || !surface.needsUpload.empty())
            refreshSurfaces.push_back(&surface);

        std::vector<FeedbackGpuCopy> gpuTailCopies;
        std::vector<GsRegion> cpuTailSlices;
        struct Ct16ReinterpretCol {
            GsSurface *owner;
            uint32_t srcX;
            uint32_t srcY;
            uint32_t col;
        };
        std::vector<Ct16ReinterpretCol> ct16ReinterpretCols;
        uint32_t ct16ReinterpretColsCount = 0u;
        uint32_t tailBase = 0u;
        const bool ct32WholePage =
            surface.psm == GS_PSM_CT32 && (surface.base & 31u) == 0u &&
            surface.width == surface.bufferWidth * 64u &&
            surface.height >= 32u && (surface.height % 32u) == 0u;
        const bool ct16BottomTail =
            surface.psm == GS_PSM_CT16 && (surface.base & 31u) == 0u &&
            surface.width == surface.bufferWidth * 64u &&
            surface.height >= 64u && (surface.height % 64u) == 0u &&
            padding.uploads[0].empty() && !padding.uploads[1].empty() &&
            padding.uploads[1].x0 == 0u && padding.uploads[1].x1 <= surface.width &&
            padding.uploads[1].y0 == surface.height && padding.uploads[1].y1 == surface.height + 1u;

        bool usedCt16GpuTail = false;
        if (ct16BottomTail) {
            const uint32_t basePage = surface.base >> 5u;
            const uint32_t pageRows = surface.height / 64u;
            const uint32_t cols = (padding.uploads[1].width() + 63u) / 64u;
            std::vector<Ct16ReinterpretCol> matchedCols;
            std::vector<GsRegion> cpuCols;
            uint32_t cpuColsBytes = 0u;
            bool allOwnedMatched = true;
            for (uint32_t col = 0u; col < cols; ++col) {
                const uint32_t rowPage = (basePage + pageRows * surface.bufferWidth + col) % kGsPageCount;
                if (targets->ownsPage(rowPage)) {
                    uint32_t srcX = 0u, srcY = 0u, srcScale = 1u;
                    GsSurface *owner = targets->findOwnedFeedbackTailPage(
                        rowPage, 0u, 0u, 64u, 32u, false, srcX, srcY, srcScale);
                    if (!owner || srcScale != scale) {
                        allOwnedMatched = false;
                        break;
                    }
                    matchedCols.push_back({owner, srcX, srcY, col});
                } else {
                    const GsRegion slice{col * 64u, surface.height,
                                         std::min((col + 1u) * 64u, padding.uploads[1].x1),
                                         surface.height + 1u};
                    cpuCols.push_back(slice);
                    cpuColsBytes += (slice.width() * slice.height() * scale * scale * 4u + 255u) & ~255u;
                }
            }
            if (allOwnedMatched && !matchedCols.empty()) {
                usedCt16GpuTail = true;
                ct16ReinterpretCols = std::move(matchedCols);
                ct16ReinterpretColsCount = cols;
                for (const auto &item : ct16ReinterpretCols) {
                    if ((!item.owner->cpuPatches.empty() || !item.owner->needsUpload.empty()) &&
                        std::find(refreshSurfaces.begin(), refreshSurfaces.end(), item.owner) == refreshSurfaces.end())
                        refreshSurfaces.push_back(item.owner);
                }
                cpuTailSlices = std::move(cpuCols);
                uploadBytes = cpuColsBytes;
                if (!ensureCt16TailScratch(cols, scale, error))
                    return nullptr;
                if (uploadBytes != 0u) {
                    uint8_t *mapped = nullptr;
                    if (!mapFeedbackUploadSlice(uploadBytes, error, tailBase, mapped))
                        return nullptr;
                    writeFeedbackTailRegions(surface, cpuTailSlices.data(), cpuTailSlices.size(), mapped);
                    SDL_UnmapGPUTransferBuffer(device.handle(), feedbackUpload);
                }
            }
        }

        if (usedCt16GpuTail) {
            // Handled via GPU reinterpret below without resolving owned tail pages.
        } else if (ct32WholePage && (!padding.uploads[0].empty() || !padding.uploads[1].empty())) {
            const uint32_t basePage = surface.base >> 5u;
            const uint32_t pageRows = surface.height / 32u;
            GsPageSet fallbackResolvePages;
            auto addTailSlice = [&](uint32_t page, uint32_t lx, uint32_t ly,
                                    uint32_t dstX, uint32_t dstY, uint32_t sw, uint32_t sh) {
                uint32_t srcX = 0u, srcY = 0u, srcScale = 1u;
                if (GsSurface *owner = targets->findOwnedFeedbackTailPage(
                        page, lx, ly, sw, sh, allowCt24Tail, srcX, srcY, srcScale)) {
                    gpuTailCopies.push_back({owner->texture, srcX, srcY, dstX, dstY, sw, sh, srcScale});
                    if (!owner->cpuPatches.empty() || !owner->needsUpload.empty())
                        refreshSurfaces.push_back(owner);
                } else {
                    if (targets->ownsPage(page))
                        fallbackResolvePages.set(page);
                    cpuTailSlices.push_back({dstX, dstY, dstX + sw, dstY + sh});
                    uploadBytes += (sw * sh * scale * scale * 4u + 255u) & ~255u;
                }
            };
            if (!padding.uploads[0].empty()) {
                const GsRegion &r = padding.uploads[0];
                const uint32_t colPage = (basePage + pageRows * surface.bufferWidth) % kGsPageCount;
                addTailSlice(colPage, 0u, 0u, r.x0, r.y0, r.width(), r.height());
            }
            if (!padding.uploads[1].empty()) {
                const GsRegion &r = padding.uploads[1];
                const uint32_t mainW = std::min(r.width(), surface.width - r.x0);
                for (uint32_t col = 0u; col * 64u < mainW; ++col) {
                    const uint32_t segW = std::min(64u, mainW - col * 64u);
                    const uint32_t rowPage = (basePage + pageRows * surface.bufferWidth + col) % kGsPageCount;
                    addTailSlice(rowPage, 0u, 0u, r.x0 + col * 64u, r.y0, segW, r.height());
                }
                if (r.x1 > surface.width) {
                    const uint32_t cornerPage =
                        (basePage + (pageRows + 1u) * surface.bufferWidth) % kGsPageCount;
                    addTailSlice(cornerPage, 0u, 0u, surface.width, r.y0,
                                 r.x1 - surface.width, r.height());
                }
            }
            if (fallbackResolvePages.any()) {
                if (!targets->resolve(fallbackResolvePages, error, ResolveCaller::FeedbackTail))
                    return nullptr;
            }
            if (uploadBytes != 0u) {
                uint8_t *mapped = nullptr;
                if (!mapFeedbackUploadSlice(uploadBytes, error, tailBase, mapped))
                    return nullptr;
                writeFeedbackTailRegions(surface, cpuTailSlices.data(), cpuTailSlices.size(), mapped);
                SDL_UnmapGPUTransferBuffer(device.handle(), feedbackUpload);
            }
        } else {
            GsPageSet tailPages;
            for (const auto &region : padding.uploads) {
                if (region.empty()) continue;
                uploadBytes += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
                gsMarkPages(tailPages, surface.base, surface.bufferWidth, surface.psm,
                            region.width(), region.height(), region.x0, region.y0);
            }
            if (uploadBytes != 0u) {
                if (!targets->resolve(tailPages, error, ResolveCaller::FeedbackTail))
                    return nullptr;
                uint8_t *mapped = nullptr;
                if (!mapFeedbackUploadSlice(uploadBytes, error, tailBase, mapped))
                    return nullptr;
                writeFeedbackTailRegions(surface, padding.uploads, 2u, mapped);
                SDL_UnmapGPUTransferBuffer(device.handle(), feedbackUpload);
            }
        }

        SDL_GPUTexture *feedbackTexture = feedbackTextureFor(width, height, error);
        if (!feedbackTexture)
            return nullptr;
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return nullptr;
        if (!refreshSurfaces.empty()) {
            if (!targets->recordRefreshes(refreshSurfaces, commands, error))
                return nullptr;
        }
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            error = std::string("SDL_BeginGPUCopyPass(feedback): ") + SDL_GetError();
            return nullptr;
        }
        recordFeedbackCopyOps(copy, surface, feedbackTexture, width, height,
                              surface.wholeRegion(), padding, tailBase, uploadBytes,
                              gpuTailCopies.empty() ? nullptr : &gpuTailCopies,
                              cpuTailSlices.empty() ? nullptr : &cpuTailSlices);
        if (!ct16ReinterpretCols.empty()) {
            for (const auto &item : ct16ReinterpretCols) {
                SDL_GPUTextureLocation srcLoc{}, dstLoc{};
                srcLoc.texture = item.owner->texture;
                srcLoc.x = item.srcX * scale;
                srcLoc.y = item.srcY * scale;
                dstLoc.texture = ct16TailCt32;
                dstLoc.x = item.col * 64u * scale;
                dstLoc.y = 0u;
                SDL_CopyGPUTextureToTexture(copy, &srcLoc, &dstLoc, 64u * scale, 32u * scale, 1u, false);
            }
        }
        SDL_EndGPUCopyPass(copy);
        if (!ct16ReinterpretCols.empty()) {
            if (!device.reinterpretColor(ct16TailCt32, ct16TailCt16,
                                         ct16ReinterpretColsCount * 64u, 64u, true, scale,
                                         error, commands))
                return nullptr;
            SDL_GPUCopyPass *tailCopy = SDL_BeginGPUCopyPass(commands);
            if (!tailCopy) {
                error = std::string("SDL_BeginGPUCopyPass(ct16 feedback tail): ") + SDL_GetError();
                return nullptr;
            }
            for (const auto &item : ct16ReinterpretCols) {
                const uint32_t colW = std::min(64u, padding.uploads[1].x1 - item.col * 64u);
                SDL_GPUTextureLocation srcLoc{}, dstLoc{};
                srcLoc.texture = ct16TailCt16;
                srcLoc.x = item.col * 64u * scale;
                srcLoc.y = 0u;
                dstLoc.texture = feedbackTexture;
                dstLoc.x = item.col * 64u * scale;
                dstLoc.y = surface.height * scale;
                SDL_CopyGPUTextureToTexture(tailCopy, &srcLoc, &dstLoc, colW * scale, 1u * scale, 1u, false);
            }
            SDL_EndGPUCopyPass(tailCopy);
            ++stagedRenderPasses;
        }
        for (const FeedbackGpuCopy &item : gpuTailCopies) {
            if (!item.texture || item.w == 0u || item.h == 0u || item.srcScale == scale)
                continue;
            SDL_GPUBlitInfo blit{};
            blit.source.texture = item.texture;
            blit.source.x = item.srcX * item.srcScale;
            blit.source.y = item.srcY * item.srcScale;
            blit.source.w = item.w * item.srcScale;
            blit.source.h = item.h * item.srcScale;
            blit.destination.texture = feedbackTexture;
            blit.destination.x = item.dstX * scale;
            blit.destination.y = item.dstY * scale;
            blit.destination.w = item.w * scale;
            blit.destination.h = item.h * scale;
            blit.load_op = SDL_GPU_LOADOP_LOAD;
            blit.filter = SDL_GPU_FILTER_NEAREST;
            SDL_BlitGPUTexture(commands, &blit);
        }
        if (uploadBytes != 0u)
            ++stagedUploadCycles;
        ++stats.feedbackCopies;
        ++snapshotFeedbackCalls;
        return feedbackTexture;
    }

    void submit(const GSPrimitiveBatch &batch) {
        ++stats.primitivesSubmitted;
        noteTransferInterrupted();
        if (!device.valid() || !vram.attached() || batch.vertexCount == 0u)
            return;

        const GSDrawState &state = batch.state;
        const GSContext &context = state.context;
        if (context.scissor.x0 > context.scissor.x1 ||
            context.scissor.y0 > context.scissor.y1)
            return;
        if (!gsIsColorFramePsm(context.frame.psm))
            return;

        const GsRegion written = primitiveBounds(batch);
        if (written.empty())
            return;

        if (state.prim.type == GS_PRIM_SPRITE && batch.vertexCount == 2u) {
            const double offsetX = context.xyoffset.ofx / 16.0;
            const double offsetY = context.xyoffset.ofy / 16.0;
            const double x0 = batch.vertices[0].x - offsetX;
            const double y0 = batch.vertices[0].y - offsetY;
            const double x1 = batch.vertices[1].x - offsetX;
            const double y1 = batch.vertices[1].y - offsetY;
            if (std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1)) {
                const double minX = std::min(x0, x1);
                const double maxX = std::max(x0, x1);
                const double minY = std::min(y0, y1);
                const double maxY = std::max(y0, y1);
                if (minX == maxX || minY == maxY ||
                    maxX <= static_cast<double>(context.scissor.x0) ||
                    minX >= static_cast<double>(context.scissor.x1 + 1u) ||
                    maxY <= static_cast<double>(context.scissor.y0) ||
                    minY >= static_cast<double>(context.scissor.y1 + 1u)) {
                    ++culledZeroPrimitives;
                    return;
                }
            }
        } else if ((state.prim.type == GS_PRIM_TRIANGLE || state.prim.type == GS_PRIM_TRISTRIP ||
                    state.prim.type == GS_PRIM_TRIFAN) &&
                   batch.vertexCount == 3u) {
            const auto &v0 = batch.vertices[0];
            const auto &v1 = batch.vertices[1];
            const auto &v2 = batch.vertices[2];
            if ((v0.x == v1.x && v0.y == v1.y) ||
                (v1.x == v2.x && v1.y == v2.y) ||
                (v0.x == v2.x && v0.y == v2.y)) {
                ++culledZeroPrimitives;
                return;
            }
        }
        if (alphaTestAlwaysFailsPrimitive(batch)) {
            ++culledZeroPrimitives;
            return;
        }

        if (stencilRunActive) {
            if (isUnitStencilBlendAlpha(state.context.alpha) &&
                !state.prim.tme && state.prim.abe &&
                (state.prim.type == GS_PRIM_TRIANGLE || state.prim.type == GS_PRIM_TRISTRIP ||
                 state.prim.type == GS_PRIM_TRIFAN) &&
                isUnitStencilVertices(batch)) {
                GSDrawState cmpState = state;
                cmpState.context.alpha = stencilBaseState.context.alpha;
                cmpState.prim.type = stencilBaseState.prim.type;
                if (sameDrawState(cmpState, stencilBaseState, !device.framebufferFetch())) {
                    auto &dst = (state.context.alpha == 0x48ull) ? stencilAddVerts : stencilSubVerts;
                    dst.push_back(makeVertex(batch.vertices[0], state, stencilOffsetX, stencilOffsetY, stencilDepthScale));
                    dst.push_back(makeVertex(batch.vertices[1], state, stencilOffsetX, stencilOffsetY, stencilDepthScale));
                    dst.push_back(makeVertex(batch.vertices[2], state, stencilOffsetX, stencilOffsetY, stencilDepthScale));
                    stencilWritten.merge(written);
                    ++stats.primitivesDrawn;
                    ++stats.trianglesDrawn;
                    return;
                }
            }
            flushStencilRun();
            midtoneClearColor = nullptr;
        }

        // Read once, here, so the fast path and the draw below use the same level.
        // A level change must not extend an open batch built at the old one.
        const SdlGpuAnisotropy anisoLevel = anisotropy.load(std::memory_order_relaxed);
        if (lastSubmitValid && !batches.empty() &&
            sameDrawState(state, lastSubmitState, !device.framebufferFetch()) &&
            anisoLevel == lastSubmitAnisoLevel) {
            const size_t open = batches.size();
            const size_t minBatches = lastSubmitAlphaPass ? 2u : 1u;
            bool canFastPath = open >= minBatches;
            if (canFastPath && lastSubmitCheckConstAlpha) {
                const uint8_t a = batch.vertices[batch.vertexCount - 1u].a;
                const bool constant = !state.prim.iip || state.prim.type == GS_PRIM_SPRITE ||
                    std::all_of(batch.vertices.begin(), batch.vertices.begin() + batch.vertexCount,
                                [a](const GSVertex &v) { return v.a == a; });
                const bool curConstAlpha = constant && a <= 0x80u;
                if (curConstAlpha != lastSubmitUsesConstAlpha ||
                    (curConstAlpha && a != lastSubmitConstAlpha)) {
                    canFastPath = false;
                }
            }
            if (canFastPath && lastSubmitSource != nullptr &&
                !samplesFitSurface(batch, *lastSubmitSource)) {
                canFastPath = false;
            }
            if (canFastPath && !lastSubmitDeferredDirty.empty()) {
                GsRegion usedBounds;
                if (!sampledTextureBounds(batch, usedBounds) ||
                    usedBounds.intersects(lastSubmitDeferredDirty)) {
                    canFastPath = false;
                }
            }
            if (canFastPath) {
                if (lastSubmitScaleAlpha) {
                    for (uint8_t index = 0u; index < batch.vertexCount; ++index) {
                        if (batch.vertices[index].a > 0x80u) {
                            ++stats.saturatedBlendFactors;
                            break;
                        }
                    }
                }
                if (lastSubmitSource != nullptr)
                    ++stats.texturesFromLiveTargets;
                const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());
                appendPrimitive(batch, lastSubmitOffsetX, lastSubmitOffsetY, lastSubmitDepthScale,
                                nullptr, 0.0f, 0.0f, lastSubmitColor->scale);
                // The open batch decides the filter, so the new triangles follow it.
                if (lastSubmitAniso)
                    setAnisoTexelLimits(batch, firstVertex);
                const uint32_t addedVertices = static_cast<uint32_t>(vertices.size()) - firstVertex;
                if (addedVertices == 0u)
                    return;
                ++stats.primitivesDrawn;
                if (lastSubmitAniso)
                    ++stats.anisotropicDraws;
                stats.trianglesDrawn += addedVertices / 3u;
                const size_t startIdx = open - minBatches;
                for (size_t index = startIdx; index < open; ++index)
                    batches[index].vertexCount += addedVertices;
                for (size_t index = startIdx; index < open; ++index)
                    batches[index].written.merge(written);
                // `written` is a bounding box: a primitive inside it can still reach a page
                // that no earlier one touched.
                const GsRegion cells = pageCells(written, lastSubmitColor->psm);
                if (!lastSubmitCells.contains(cells)) {
                    GsPageSet wp;
                    gsMarkPages(wp, lastSubmitColor->base, lastSubmitColor->bufferWidth,
                                lastSubmitColor->psm, written.width(), written.height(),
                                written.x0, written.y0);
                    for (size_t index = startIdx; index < open; ++index)
                        batches[index].writtenPages |= wp;
                    notePending(lastSubmitColor, wp);
                    lastSubmitCells = cells;
                }
                return;
            }
        }
        lastSubmitValid = false;
        lastSubmitDeferredDirty.clear();

        const uint32_t neededWidth = static_cast<uint32_t>(context.scissor.x1) + 1u;
        const uint32_t neededHeight = static_cast<uint32_t>(context.scissor.y1) + 1u;

        std::string error;
        GsSurface *color = targets->acquire(context.frame.fbp << 5u, context.frame.fbw,
                                            context.frame.psm, false, neededWidth,
                                            neededHeight, error);
        if (!color) {
            setError(std::move(error));
            return;
        }
        if (state.prim.type == GS_PRIM_SPRITE && batch.vertexCount == 2u &&
            drawnPixels(batch, *color).empty()) {
            ++culledZeroPrimitives;
            return;
        }

        // Distinct FRAME views can name the same GS pages. Finish the old
        // view before importing its pixels into the new one.
        const bool pendingAlias = pendingDrawsTouchOthers(color->pages, color);
        if (pendingAlias && !flushDraws())
            return;
        if (textures && textures->hasPendingIndex8() && textures->pendingIndex8Touches(color->pages)) {
            if (!textures->flushUploads(error)) {
                setError(std::move(error));
                return;
            }
        }
        {
            ScopedTimer prepTimer(prepViewNanos);
            if (targets->needsPrepareColorView(*color)) {
                if (stagedUploadCycles >= 128u && !submitStagedCommands())
                    return;
                SDL_GPUCommandBuffer *prepCommands = ensureStagedCommands(error);
                if (!prepCommands || !targets->prepareColorView(*color, error, prepCommands)) {
                    setError(std::move(error));
                    return;
                }
                stagedHasTargetUpload = true;
            }
        }

        const GsTestState test = gsDecodeTest(context.test);
        // Inactive depth must not grow/discard a live surface during colour-only passes.
        const bool wantsDepth = gsIsDepthPsm(context.zbuf.psm) && test.depthTestEnabled &&
            (!context.zbuf.zmask || test.depthTest != kDepthAlways);
        GsSurface *depth = nullptr;
        if (wantsDepth) {
            depth = targets->acquire(context.zbuf.zbp << 5u, context.frame.fbw,
                                     context.zbuf.psm, true, neededWidth,
                                     neededHeight, error);
            if (!depth) {
                setError(std::move(error));
                return;
            }
        }

        DrawBatch draw{};
        draw.color = color;
        draw.depth = depth;
        draw.written = written;
        draw.overwritten = opaqueSpriteBounds(batch, *color, test);
        gsMarkPages(draw.writtenPages, color->base, color->bufferWidth, color->psm,
                    written.width(), written.height(), written.x0, written.y0);
        // A draw that writes local memory ends any video detected over it. Only
        // what it writes counts: a fully masked colour write (FBMSK all ones)
        // or a depth write with ZMSK set leaves the pages alone.
        if (context.frame.fbmsk != 0xffffffffu)
            videoDetector.invalidatePages(draw.writtenPages);
        if (depth && !context.zbuf.zmask) {
            GsPageSet depthPages;
            gsMarkPages(depthPages, depth->base, depth->bufferWidth, depth->psm,
                        written.width(), written.height(), written.x0, written.y0);
            videoDetector.invalidatePages(depthPages);
        }

        GsAlphaState alpha = gsDecodeAlpha(context.alpha);
        const bool framebufferFetch = device.framebufferFetch();
        const bool rawConstAlphaCheck = !framebufferFetch && state.prim.abe && alpha.c == kBlendAlphaSource &&
            (!state.prim.tme || !context.tex0.tcc);
        bool usedConstAlpha = false;
        uint8_t usedConstAlphaVal = 0u;
        // A constant factor leaves the shader free to store the original alpha.
        if (rawConstAlphaCheck) {
            const uint8_t a = batch.vertices[batch.vertexCount - 1u].a;
            const bool constant = !state.prim.iip || state.prim.type == GS_PRIM_SPRITE ||
                std::all_of(batch.vertices.begin(), batch.vertices.begin() + batch.vertexCount,
                            [a](const GSVertex &v) { return v.a == a; });
            if (constant && a <= 0x80u) {
                alpha.c = kBlendAlphaFixed;
                alpha.fix = a;
                usedConstAlpha = true;
                usedConstAlphaVal = a;
            }
        }
        // CT24 has no destination alpha of its own. The GS supplies 0x80 (the CPU
        // backend's fbrgba |= 0x80000000), not the high byte the texture carries
        // as VRAM data, so Ad becomes the fixed 0x80 (a factor of exactly one).
        if (color->psm == GS_PSM_CT24 && alpha.c == kBlendAlphaDest) {
            alpha.c = kBlendAlphaFixed;
            alpha.fix = 0x80u;
        }
        const GsBlendTranslation blend = gsTranslateBlend(alpha, state.prim.abe);
        bool anyInexactStat = false;
        if (!framebufferFetch && blend.enabled && !blend.exact) {
            ++stats.inexactBlends;
            anyInexactStat = true;
        }
        if (!framebufferFetch && state.colclamp == 0u) {
            ++stats.disabledColorClamps;
            anyInexactStat = true;
        }
        if (!framebufferFetch && test.destinationAlphaTestEnabled) {
            ++stats.destinationAlphaTests;
            anyInexactStat = true;
        }
        if (test.alphaTestEnabled && test.alphaFail != kAfailKeep) {
            ++stats.alphaFailModes;
            anyInexactStat = true;
        }

        // A CT24 target's alpha byte is VRAM data the GS never writes from a
        // draw, so the alpha channel is masked off here. That also removes the
        // alpha pass below for these targets.
        bool partialMask = false;
        const uint32_t frameMask = color->psm == GS_PSM_CT24
            ? (context.frame.fbmsk | 0xff000000u) : context.frame.fbmsk;
        uint8_t writeMask = colorWriteMaskFromFbmsk(frameMask, partialMask);
        if (!framebufferFetch && partialMask) {
            ++stats.partialChannelMasks;
            anyInexactStat = true;
        }

        // The GS blend factor is A/128 while the host reads the emitted alpha
        // as A/255, so the shader scales it. That makes the stored alpha wrong,
        // which only matters if the alpha channel is written at all -- so it is
        // dropped from the write mask instead. Framebuffer fetch avoids this
        // fallback limitation, including later effects which sample alpha.
        if (!framebufferFetch && blend.enabled && alpha.c == kBlendAlphaDest) {
            ++stats.destinationAlphaFactors;
            anyInexactStat = true;
        }
        const bool scaleAlpha = !framebufferFetch && blend.enabled && alpha.c == kBlendAlphaSource;
        // Those draws still write their alpha on the GS, and games read it
        // back: DQ8 draws its characters into a layer whose alpha becomes the
        // shadow mask. A second pass over the same primitives stores it.
        const bool alphaPass = scaleAlpha && (writeMask & SDL_GPU_COLORCOMPONENT_A) != 0u;
        if (scaleAlpha) {
            writeMask &= static_cast<uint8_t>(~SDL_GPU_COLORCOMPONENT_A);
            // Alpha above 0x80 asks for a blend factor greater than one, which
            // a fixed-point attachment cannot carry.
            for (uint8_t index = 0u; index < batch.vertexCount; ++index) {
                if (batch.vertices[index].a > 0x80u) {
                    ++stats.saturatedBlendFactors;
                    break;
                }
            }
        }

        draw.pipeline.colorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        draw.pipeline.depthFormat = device.depthFormat();
        draw.pipeline.hasDepth = depth != nullptr ? 1u : 0u;
        draw.pipeline.depthCompare =
            static_cast<uint8_t>(gsTranslateDepthCompare(test.depthTest, test.depthTestEnabled));
        draw.pipeline.depthWrite = (depth != nullptr && !context.zbuf.zmask) ? 1u : 0u;
        draw.pipeline.colorWriteMask = writeMask;
        draw.pipeline.blendEnabled = !framebufferFetch && blend.enabled ? 1u : 0u;
        draw.pipeline.sourceFactor = static_cast<uint8_t>(blend.sourceFactor);
        draw.pipeline.destinationFactor = static_cast<uint8_t>(blend.destinationFactor);
        draw.pipeline.blendOperation = static_cast<uint8_t>(blend.operation);
        draw.usesBlendConstant = !framebufferFetch && blend.usesConstant;
        draw.blendConstant = framebufferFetch ? 0.0f : blend.constant;
        if (framebufferFetch) {
            draw.fragmentUniforms.blend[0] = uint32_t(context.alpha & 0xffu) |
                (uint32_t((context.alpha >> 32u) & 0xffu) << 8u);
            draw.fragmentUniforms.blend[1] = context.frame.fbmsk;
            draw.fragmentUniforms.blend[2] = uint32_t(context.test);
            draw.fragmentUniforms.blend[3] = (state.prim.abe ? 1u : 0u) |
                (state.colclamp ? 2u : 0u) | (state.pabe ? 4u : 0u) |
                ((context.fba & 1u) ? 8u : 0u) | (uint32_t(context.frame.psm) << 8u);
        }

        draw.vertexUniforms.targetSize[0] = static_cast<float>(color->width);
        draw.vertexUniforms.targetSize[1] = static_cast<float>(color->height);
        draw.vertexUniforms.targetSize[2] = 1.0f / static_cast<float>(color->width);
        draw.vertexUniforms.targetSize[3] = 1.0f / static_cast<float>(color->height);
        // In GS pixels, before the viewport scales them: half a host pixel,
        // so GS pixel p covers exactly host pixels [p*scale, (p+1)*scale) and
        // its sample point lands on the first of them. Half a GS pixel would
        // be right only at 1x; above it every primitive, and every copy DQ8
        // makes of the frame, sat half a native pixel off.
        const float sampleOffset = kSampleOffset / static_cast<float>(std::max(color->scale, 1u));
        draw.vertexUniforms.adjust[0] = sampleOffset;
        draw.vertexUniforms.adjust[1] = sampleOffset;
        draw.vertexUniforms.adjust[2] = kClipYDirection;

        uint32_t control = 0u;
        if (state.prim.fge)
            control |= kFragFlagFge;
        if (test.alphaTestEnabled)
            control |= kFragFlagAte;

        float textureWidth = 1.0f;
        float textureHeight = 1.0f;
        bool usedCopyFeedback = false;
        // The texture was built from local memory by textures->acquire: no live
        // target, snapshot or copy stood in for it.
        bool fromCache = false;
        // Set below when this draw takes the anisotropic filter.
        bool anisoDraw = false;
        // Video: decided before the texture is acquired, so the cache is
        // told to read the whole frame (see the acquire call below).
        bool isVideo = false;
        uint32_t frameWidth = 0u, frameHeight = 0u;
        uint64_t frameGeneration = 0u;
        GsSpriteMap spriteMap;
        bool eagerSelfFeedback = false;
        GsClampState clampState{};
        draw.texture = dummyTexture;
        float textureScale = 1.0f;
        HdTexDraw hdTex;
        GsPageSet readPages;
        GsPageSet sampledSourcePages;
        GsRegion deferredTexDirty{};
        bool hadSampledNonDirect = false;
        bool hadCopyFeedback = false;
        if (state.prim.tme) {
            ++stats.texturedPrimitives;

            // A texture read of a region a render target already holds can
            // bind that target instead of resolving it to local memory and
            // rebuilding a native-resolution copy. It is the common case for
            // render-to-texture, and at a render scale above 1 it is also the
            // more accurate one: the copy would be downsampled.
            //
            // Not when it is the target being drawn into -- reading and
            // writing one attachment in a single draw is undefined.
            SDL_GPUTexture *texture = nullptr;
            GsSurface *sampled = nullptr;
            FeedbackPadding feedbackPadding;
            GsPageSet sourcePages;
            // For clamped point-sampled sprites, derive hazard pages from the
            // covered texels rather than the full power-of-two TEX0 extent so
            // a 512x448 screen copy does not falsely alias the buffer at row 448.
            if (state.prim.type == GS_PRIM_SPRITE && batch.vertexCount == 2u &&
                state.prim.fst && !state.linearFilter && !gsIsIndexedPsm(context.tex0.psm)) {
                const GsClampState wrap = gsDecodeClamp(context.clamp);
                if (wrap.wrapU == kWrapClamp && wrap.wrapV == kWrapClamp) {
                    const uint32_t texW = std::max<uint32_t>(state.textureWidth, 1u);
                    const uint32_t texH = std::max<uint32_t>(state.textureHeight, 1u);
                    const auto &a = batch.vertices[0];
                    const auto &b = batch.vertices[1];
                    const double ox = context.xyoffset.ofx / 16.0;
                    const double oy = context.xyoffset.ofy / 16.0;
                    auto spriteAxis = [](double p0, double p1, double t0, double t1,
                                         uint32_t clip0, uint32_t clip1, uint32_t size,
                                         uint32_t &out0, uint32_t &out1) -> bool {
                        if (p0 == p1 || !std::isfinite(p0) || !std::isfinite(p1))
                            return false;
                        const double first = std::max(std::ceil(std::min(p0, p1)), double(clip0));
                        const double last = std::min(std::ceil(std::max(p0, p1)) - 1.0, double(clip1));
                        if (first > last)
                            return false;
                        const double s0 = t0 + (t1 - t0) * (first - p0) / (p1 - p0);
                        const double s1 = t0 + (t1 - t0) * (last - p0) / (p1 - p0);
                        const double lo = std::clamp(std::floor(std::min(s0, s1)), 0.0, double(size - 1u));
                        const double hi = std::clamp(std::floor(std::max(s0, s1) + 1.0 / 256.0), 0.0, double(size - 1u));
                        out0 = static_cast<uint32_t>(lo);
                        out1 = static_cast<uint32_t>(hi) + 1u;
                        return out1 > out0;
                    };
                    uint32_t sx0 = 0u, sx1 = 0u, sy0 = 0u, sy1 = 0u;
                    if (spriteAxis(a.x - ox, b.x - ox, a.u / 16.0, b.u / 16.0,
                                   context.scissor.x0, context.scissor.x1, texW, sx0, sx1) &&
                        spriteAxis(a.y - oy, b.y - oy, a.v / 16.0, b.v / 16.0,
                                   context.scissor.y0, context.scissor.y1, texH, sy0, sy1)) {
                        gsMarkPages(sourcePages, context.tex0.tbp0,
                                    std::max<uint32_t>(context.tex0.tbw, 1u),
                                    context.tex0.psm, sx1 - sx0, sy1 - sy0, sx0, sy0);
                    }
                }
            }
            if (sourcePages.none())
                sourcePages = textures->sourcePagesFor(state);
            sampledSourcePages = sourcePages;
            // A live target that owes nothing to local memory needs no flush:
            // draws queued into it stay ahead of this one within the flush. The
            // target being drawn into is read through a snapshot taken there.
            GsSurface *const candidate = gsIsIndexedPsm(context.tex0.psm) ? nullptr
                : targets->sampleCandidate(context.tex0.tbp0, context.tex0.psm, context.tex0.tbw);
            // The candidate's pages that only another surface holds and this read samples. Read
            // again after a flush, since the flush can take them.
            const auto heldSampled = [&]() -> GsPageSet {
                if (!candidate || candidate->heldPages.none() || candidate == color)
                    return {};
                return candidate->heldPages & sourcePages;
            };
            const bool inOrder = candidate && candidate->cpuPatches.empty() && candidate->needsUpload.empty() &&
                                 heldSampled().none() &&
                                 !pendingDrawsTouchOthers(sourcePages, candidate);
            const bool canSnap = inOrder && candidate == color &&
                                 canSnapshotFeedback(batch, *color, feedbackPadding);
            const uint32_t fbScale = std::max(color->scale, 1u);
            GsPageSet fbTailPages;
            uint32_t fbTailBytes = 0u;
            uint32_t fbSnapWidth = color->width * fbScale;
            uint32_t fbSnapHeight = color->height * fbScale;
            if (canSnap) {
                for (const auto &region : feedbackPadding.uploads) {
                    if (region.empty()) continue;
                    fbSnapWidth = std::max(fbSnapWidth, region.x1 * fbScale);
                    fbSnapHeight = std::max(fbSnapHeight, region.y1 * fbScale);
                    fbTailBytes += (region.width() * region.height() * fbScale * fbScale * 4u + 255u) & ~255u;
                    gsMarkPages(fbTailPages, color->base, color->bufferWidth, color->psm,
                                region.width(), region.height(), region.x0, region.y0);
                }
            }
            const bool readsItself = canSnap &&
                (fbTailPages.none() || (!targets->ownsAny(fbTailPages) && !pendingDrawsTouch(fbTailPages)));
            GsRegion selfSampledBounds;
            if (canSnap) {
                selfSampledBounds = sampledTexels(batch, *color);
                if (feedbackPadding.rightColumn && color->height > 32u)
                    selfSampledBounds.merge({0u, 32u, 1u, color->height});
            }
            const bool canReuseEagerSelfSnap =
                canSnap && !readsItself && !batches.empty() && batches.back().feedback &&
                batches.back().color == color && feedbackSnapshotBatch < batches.size() &&
                batches[feedbackSnapshotBatch].texture != nullptr &&
                !batches[feedbackSnapshotBatch].snapshot &&
                batches[feedbackSnapshotBatch].snapshotWidth == fbSnapWidth &&
                batches[feedbackSnapshotBatch].snapshotHeight == fbSnapHeight &&
                batches[feedbackSnapshotBatch].snapshotPadding == feedbackPadding &&
                (fastFeedbackEnabled() || !selfSampledBounds.intersects(feedbackWritten));
            if (inOrder && candidate != color && samplesFitSurface(batch, *candidate)) {
                sampled = candidate;
            } else if (!readsItself && !canReuseEagerSelfSnap) {
                // Refreshing the candidate gathers all of its pages, not only the sampled ones:
                // a queued draw on another surface has to write its page before that.
                const bool refreshes = candidate && (!candidate->needsUpload.empty() ||
                    !candidate->cpuPatches.empty() || heldSampled().any());
                const bool landFirst = pendingDrawsTouch(sourcePages) ||
                    (refreshes && pendingDrawsTouchOthers(candidate->pages, candidate));
                if (landFirst && !flushDraws())
                    return;
                if (!gsIsIndexedPsm(context.tex0.psm)) {
                    sampled = targets->findSampleSource(context.tex0.tbp0, context.tex0.psm,
                                                        context.tex0.tbw, heldSampled());
                    // The refresh can move pages of the drawn target into the sampled one:
                    // take them back before this draw.
                    if (targets->needsPrepareColorView(*color)) {
                        if (stagedUploadCycles >= 128u && !submitStagedCommands())
                            return;
                        SDL_GPUCommandBuffer *again = ensureStagedCommands(error);
                        if (!again || !targets->prepareColorView(*color, error, again)) {
                            setError(std::move(error));
                            return;
                        }
                        stagedHasTargetUpload = true;
                    }
                    // A 16-bit view that shares pages with the drawn target is stale again
                    // once they are taken back, and it is refreshed whole, from local memory:
                    // build the texture from local memory instead.
                    if (sampled && sampled != color && !gsIsDepthPsm(sampled->psm) &&
                        (sampled->psm == GS_PSM_CT16 || sampled->psm == GS_PSM_CT16S) &&
                        (sampled->pages & color->pages).any())
                        sampled = nullptr;
                }
            }
            const bool directSample = sampled && sampled != color && samplesFitSurface(batch, *sampled);
            const bool copyFeedback = !readsItself && sampled && !directSample &&
                canSnapshotFeedback(batch, *sampled, feedbackPadding);
            // Live targets have not passed through texture-cache TEXA expansion.
            const auto liveTargetTexa = [&] {
                if (context.tex0.psm == GS_PSM_CT24 || context.tex0.psm == GS_PSM_CT16 ||
                    context.tex0.psm == GS_PSM_CT16S) {
                    draw.fragmentUniforms.misc[2] = context.tex0.psm == GS_PSM_CT24 ? 1.0f : 2.0f;
                    draw.fragmentUniforms.misc[3] = static_cast<float>(
                        uint32_t(state.texa.ta0) | (uint32_t(state.texa.ta1) << 8u) |
                        (state.texa.aem ? 0x10000u : 0u));
                }
            };
            if (readsItself) {
                ++stats.textureFeedbackHazards;
                texture = feedbackTextureFor(fbSnapWidth, fbSnapHeight, error);
                if (!texture) {
                    setError(std::move(error));
                    return;
                }
                // The strips of one blur or channel-shuffle pass mostly read
                // pixels no earlier strip of the pass has drawn, so they can
                // share one snapshot, and then one draw call.
                draw.feedback = true;
                GsRegion sampledBounds = sampledTexels(batch, *color);
                if (feedbackPadding.rightColumn && color->height > 32u)
                    sampledBounds.merge({0u, 32u, 1u, color->height});
                const bool sameSnapLayout =
                    !batches.empty() && batches.back().feedback && batches.back().color == color &&
                    feedbackSnapshotBatch < batches.size() &&
                    batches[feedbackSnapshotBatch].snapshotWidth == fbSnapWidth &&
                    batches[feedbackSnapshotBatch].snapshotHeight == fbSnapHeight &&
                    batches[feedbackSnapshotBatch].snapshotPadding == feedbackPadding;
                draw.snapshot = !sameSnapLayout ||
                                (!fastFeedbackEnabled() && sampledBounds.intersects(feedbackWritten));
                if (!sampledBounds.empty()) {
                    GsRegion paddedBounds{
                        sampledBounds.x0 > 0u ? sampledBounds.x0 - 1u : 0u,
                        sampledBounds.y0 > 0u ? sampledBounds.y0 - 1u : 0u,
                        std::min(sampledBounds.x1 + 1u, color->width),
                        std::min(sampledBounds.y1 + 1u, color->height)
                    };
                    draw.snapshotRegion = paddedBounds;
                }
                if (draw.snapshot) {
                    draw.snapshotWidth = fbSnapWidth;
                    draw.snapshotHeight = fbSnapHeight;
                    draw.snapshotPadding = feedbackPadding;
                    if (fbTailBytes != 0u) {
                        const size_t tailOffset = (pendingFeedbackTailSize + 255u) & ~size_t(255u);
                        const size_t newSize = tailOffset + fbTailBytes;
                        if (pendingFeedbackTailBytes.size() < newSize)
                            pendingFeedbackTailBytes.resize(newSize);
                        fillFeedbackTailPixels(*color, feedbackPadding,
                                               pendingFeedbackTailBytes.data() + tailOffset);
                        pendingFeedbackTailSize = newSize;
                        draw.snapshotTailOffset = static_cast<uint32_t>(tailOffset);
                        draw.snapshotTailBytes = fbTailBytes;
                    }
                }
                if (fbTailPages.any())
                    readPages = fbTailPages;
                textureScale = static_cast<float>(fbScale);
                liveTargetTexa();
            } else if (canReuseEagerSelfSnap) {
                ++stats.textureFeedbackHazards;
                texture = batches[feedbackSnapshotBatch].texture;
                draw.feedback = true;
                draw.snapshot = false;
                textureScale = static_cast<float>(fbScale);
                liveTargetTexa();
            } else if (directSample) {
                texture = sampled->texture;
                draw.source = sampled;
                textureScale = static_cast<float>(sampled->scale);
                ++stats.texturesFromLiveTargets;
                liveTargetTexa();
            } else if (copyFeedback) {
                hadCopyFeedback = true;
                if (sampled == color) {
                    ++stats.textureFeedbackHazards;
                    ++fbSnapSelfCalls;
                } else {
                    ++stats.texturesFromLiveTargets;
                    ++fbSnapOtherCalls;
                }
                texture = snapshotFeedback(*sampled, error, feedbackPadding,
                                           context.tex0.tcc == 0u || sampled->psm == GS_PSM_CT24);
                if (!texture) {
                    if (!error.empty())
                        setError(std::move(error));
                    return;
                }
                if (sampled == color) {
                    draw.feedback = true;
                    draw.snapshot = false;
                    draw.snapshotWidth = fbSnapWidth;
                    draw.snapshotHeight = fbSnapHeight;
                    draw.snapshotPadding = feedbackPadding;
                    eagerSelfFeedback = true;
                } else {
                    usedCopyFeedback = true;
                }
                textureScale = static_cast<float>(sampled->scale);
                liveTargetTexa();
            } else {
                if (sampled != nullptr)
                    hadSampledNonDirect = true;
                if (sampled == color && sampled != nullptr)
                    ++stats.textureFeedbackHazards;

                // Two reasons a queued batch has to land before a texture is
                // built. Building one reads local memory, so anything still
                // queued that draws into the region it reads owes it content.
                // And a full cache clears itself on the next miss, which would
                // leave every queued batch holding a released texture.
                if (!batches.empty() &&
                    (textures->evictionImminent() ||
                     pendingDrawsTouch(sourcePages))) {
                    if (!flushDraws())
                        return;
                }

                // Video: a frame the game uploaded as 16x16 CT32 blocks and draws
                // with point-sampled sprites. It is enhanced when the option is on,
                // and never gets the 2D filter. Not when the sprite reads a texel whose
                // current value only a render target holds: that is not a frame from
                // local memory. A target the blocks were written over keeps owning its
                // pages with the same texels patched in (patchHostWrite), and DQ8 plays
                // its in-map movies over such a page, so ownership alone does not rule
                // a frame out.
                isVideo = false;
                if (sampled == nullptr && state.prim.type == GS_PRIM_SPRITE && state.prim.fst) {
                    const uint32_t texW = std::max<uint32_t>(state.textureWidth, 1u);
                    const uint32_t texH = std::max<uint32_t>(state.textureHeight, 1u);
                    isVideo = videoDetector.match(context.tex0.tbp0, context.tex0.tbw, context.tex0.psm,
                                                  frameWidth, frameHeight, frameGeneration) &&
                              frameWidth <= texW && frameHeight <= texH;
                    if (isVideo && targets->ownsAny(sourcePages)) {
                        const GSVertex &a = batch.vertices[0];
                        const GSVertex &b = batch.vertices[1];
                        const bool readsFrameOnly =
                            batch.vertexCount == 2u &&
                            std::max<uint32_t>(a.u, b.u) <= frameWidth * 16u &&
                            std::max<uint32_t>(a.v, b.v) <= frameHeight * 16u;
                        if (readsFrameOnly && videoCurrentGeneration == frameGeneration) {
                            isVideo = videoCurrent;
                        } else {
                            GsPageSet stalePages;
                            targets->markReadPagesCt32(
                                stalePages, context.tex0.tbp0, context.tex0.tbw,
                                {0u, 0u, readsFrameOnly ? frameWidth : texW,
                                 readsFrameOnly ? frameHeight : texH});
                            isVideo = !targets->ownsAny(stalePages);
                            if (readsFrameOnly) {
                                videoCurrentGeneration = frameGeneration;
                                videoCurrent = isVideo;
                            }
                        }
                    }
                }

                std::string textureError;
                {
                    ScopedTimer texAcqTimer(texAcquireNanos);
                    GsRegion sampledBounds;
                    const bool hasSampledBounds = sampledTextureBounds(batch, sampledBounds);
                    // A video is read whole. A partial region would let the cache
                    // skip a re-upload, and the enhancer would then work on the old
                    // frame under the new generation.
                    texture = textures->acquire(state, textureError,
                                                !isVideo && hasSampledBounds ? &sampledBounds : nullptr,
                                                &deferredTexDirty);
                }
                if (!texture && !textureError.empty())
                    setError(std::move(textureError));
                // Building it from a target can gather pages there, pages of the drawn
                // target among them, as the refresh above can: take them back before this draw.
                if (targets->needsPrepareColorView(*color)) {
                    if (textures->hasPendingIndex8() && textures->pendingIndex8Touches(color->pages) &&
                        !textures->flushUploads(error)) {
                        setError(std::move(error));
                        return;
                    }
                    if (stagedUploadCycles >= 128u && !submitStagedCommands())
                        return;
                    SDL_GPUCommandBuffer *again = ensureStagedCommands(error);
                    if (!again || !targets->prepareColorView(*color, error, again)) {
                        setError(std::move(error));
                        return;
                    }
                    stagedHasTargetUpload = true;
                }
                if (texture) {
                    readPages = sourcePages;
                    fromCache = sampled == nullptr;
                }
            }

            // Video: HD replacement takes priority when available and enabled;
            // otherwise the multi-level real-time enhancer runs when scale >= 2x.
            SDL_GPUTexture *hdVideoTex = nullptr;
            bool useHdVideo = false;
            SDL_GPUTexture *videoTexture = nullptr;
            uint32_t videoScale = 2u;
            if (texture && fromCache && isVideo) {
                if (hdMovies.load(std::memory_order_relaxed)) {
                    if (!ensureHdVideoTexture(hdVideoTex))
                        return;
                    if (hdVideoTex) {
                        useHdVideo = true;
                        if (!state.linearFilter) {
                            const GsSpriteMap videoMap = gsSpriteMap(batch, color->scale);
                            if (videoMap.valid)
                                spriteMap = videoMap;
                        }
                    }
                }
                const SdlGpuVideoQuality quality = videoQuality.load(std::memory_order_relaxed);
                if (!useHdVideo && color->scale >= 2u && quality != SdlGpuVideoQuality::Off) {
                    // A video sprite that is not point sampled (linear) is enhanced
                    // too, but without the texel mapping: there is none to undo. Only
                    // a point-sampled sprite takes the mapping, for its draw.
                    const uint32_t texW = std::max<uint32_t>(state.textureWidth, 1u);
                    const uint32_t texH = std::max<uint32_t>(state.textureHeight, 1u);
                    const GsSpriteMap videoMap = gsSpriteMap(batch, color->scale);
                    if (state.linearFilter || videoMap.valid) {
                        if (!enhanceVideoFrame(texture, texW, texH, frameWidth, frameHeight,
                                               frameGeneration, quality, videoTexture, videoScale))
                            return;
                        if (videoTexture && !state.linearFilter && videoMap.valid)
                            spriteMap = videoMap;
                    }
                }
            }

            if (texture) {
                control |= kFragFlagTme;
                if (state.prim.fst)
                    control |= kFragFlagFst;
                if (context.tex0.tcc != 0u)
                    control |= kFragFlagTcc;
                if (state.linearFilter)
                    control |= kFragFlagLinear;
                // A sprite's UVs can span a texel more than its pixels (DQ8's
                // font: 23 texels over 22 pixels), so the GS never reaches the
                // last one. Sampling between native pixels would, and pull in
                // the neighbouring glyph as thin lines and dots.
                // Draws into a CT16 view are channel shuffles: bit-exact
                // copies of reinterpreted pixels. Filtering between native
                // pixels would blend neighbouring halfwords, so they sample
                // on the native grid too, bilinear or not.
                // Smooth 2D: a sprite of a palette texture built from local
                // memory, drawn into a 32-bit frame at 2x or more. The shader
                // filters over the texels the sprite reads, so the native grid
                // and the scale bits stay off. Wrap REGION_* is left out.
                const GsClampState wrap = gsDecodeClamp(context.clamp);
                const SdlGpuSmooth2d smooth2dMode = smooth2d.load(std::memory_order_relaxed);
                // Skip large tiled background sprites (e.g. 256x128 repeating menu
                // backdrops) so the 2D filter focuses on text, borders, icons and
                // portraits instead of multiplying heavy kernels across fullscreen overdraw.
                const bool isLargeBgSprite =
                    batch.vertexCount == 2u &&
                    std::fabs(batch.vertices[1].x - batch.vertices[0].x) *
                        std::fabs(batch.vertices[1].y - batch.vertices[0].y) >= 256.0f * 128.0f;
                const bool smoothCandidate =
                    fromCache && !isVideo && !isLargeBgSprite && smooth2dMode != SdlGpuSmooth2d::Off &&
                    state.prim.type == GS_PRIM_SPRITE && state.prim.fst && !state.linearFilter &&
                    gsIsIndexedPsm(context.tex0.psm) &&
                    (color->psm == GS_PSM_CT32 || color->psm == GS_PSM_CT24) &&
                    (!test.depthTestEnabled || test.depthTest == kDepthAlways) &&
                    (wrap.wrapU == kWrapRepeat || wrap.wrapU == kWrapClamp) &&
                    (wrap.wrapV == kWrapRepeat || wrap.wrapV == kWrapClamp) &&
                    color->scale >= 2u;
                // HD text font: a point-sampled sprite of a known 4-bit text atlas
                // drawn at 2x or more. The HD texture re-renders the glyphs at
                // kHdFontScale times the texel density. gsSpriteMap puts each host
                // pixel on the centre of its HD texel, so the linear fetch at
                // textureScale reads that texel exactly. It never takes the 2D
                // filter or ScaleFX, and sprites outside the glyph grid keep the PS2 path.
                bool hdFontDraw = false;
                if (texture && fromCache && !isVideo && hdFontEnabled.load(std::memory_order_relaxed) &&
                    state.prim.type == GS_PRIM_SPRITE && state.prim.fst && !state.linearFilter &&
                    ((context.tex0.psm & 0x3fu) == GS_PSM_T4HH || (context.tex0.psm & 0x3fu) == GS_PSM_T4HL) &&
                    state.textureWidth == kHdFontAtlasSide && state.textureHeight == kHdFontAtlasSide &&
                    context.tex0.tcc != 0u && color->scale >= 2u) {
                    const GsSpriteMap hdMap = gsSpriteMap(batch, color->scale);
                    if (hdMap.valid && hdMap.maxU < kHdFontRegionW && hdMap.maxV < kHdFontRegionH) {
                        SDL_GPUTexture *hdTexture = nullptr;
                        if (!hdFontTexture(state, textures->lastSerial(), hdTexture))
                            return;
                        if (hdTexture) {
                            texture = hdTexture;
                            spriteMap = hdMap;
                            textureScale = static_cast<float>(kHdFontScale);
                            hdFontDraw = true;
                        }
                    }
                }
                // HD HUD: a point-sampled 8-bit sprite of the 256 x 256 menu atlas,
                // drawn at 2x or more, whose texels lie in a declared digit or label
                // cell (gs_hd_hud.h) and whose wrap is REPEAT or CLAMP. Its texture is
                // four times the texel density. The sprite filters bilinearly over the
                // HD texels, through textureScale, at the texels gsSpriteMap maps each
                // host pixel to, with its taps clamped to the HD texels of its texel
                // rectangle (FLAG_HD_HUD_CLAMP). Like the HD text font, it takes neither
                // the 2D filter nor ScaleFX. Other sprites keep the PS2 path.
                bool hudDraw = false;
                if (texture && fromCache && !isVideo && !hdFontDraw &&
                    hdFontEnabled.load(std::memory_order_relaxed) &&
                    state.prim.type == GS_PRIM_SPRITE && state.prim.fst && !state.linearFilter &&
                    (context.tex0.psm & 0x3fu) == GS_PSM_T8 &&
                    state.textureWidth == kHdHudAtlasSize &&
                    (state.textureHeight == hdHudAtlasHeight(HdHudSet::Menu) ||
                     state.textureHeight == hdHudAtlasHeight(HdHudSet::Titles)) &&
                    context.tex0.tcc != 0u && color->scale >= 2u &&
                    (wrap.wrapU == kWrapRepeat || wrap.wrapU == kWrapClamp) &&
                    (wrap.wrapV == kWrapRepeat || wrap.wrapV == kWrapClamp)) {
                    const GsSpriteMap hudMap = gsSpriteMap(batch, color->scale);
                    const bool inCell =
                        hudMap.valid &&
                        (hdHudRectInsideCell(HdHudSet::Menu, hudMap.minU, hudMap.maxU, hudMap.minV,
                                             hudMap.maxV) ||
                         hdHudRectInsideCell(HdHudSet::Text18, hudMap.minU, hudMap.maxU, hudMap.minV,
                                             hudMap.maxV) ||
                         hdHudRectInsideCell(HdHudSet::Titles, hudMap.minU, hudMap.maxU, hudMap.minV,
                                             hudMap.maxV));
                    if (inCell) {
                        HdHudSet hudSet = HdHudSet::Menu;
                        SDL_GPUTexture *hudTexture = nullptr;
                        if (!hdHudTexture(state, textures->lastSerial(), hudSet, hudTexture))
                            return;
                        if (hudTexture && hdHudRectInsideCell(hudSet, hudMap.minU, hudMap.maxU,
                                                              hudMap.minV, hudMap.maxV)) {
                            texture = hudTexture;
                            spriteMap = hudMap;
                            textureScale = static_cast<float>(kHdHudScale);
                            hudDraw = true;
                            ++stats.hdHudDraws;
                        }
                    }
                }
                // HD texture pack (sdlgpu_texpack.h): a sprite of a cached texture that reads
                // a whole declared region, or part of a parcial one. With the option on
                // and drawn at 2x or more, its replacement is drawn at textureScale times
                // the texel density, point sampled or, for a linear sprite, bilinear. It takes
                // neither the 2D filter nor ScaleFX, and the HD font and HUD keep their
                // precedence. At any scale, a capture folder set makes the pack capture the
                // regions drawn.
                const bool hdTexOption = hdTexturesEnabled.load(std::memory_order_relaxed);
                if (texture && fromCache && !isVideo && !hdFontDraw && !hudDraw &&
                    (hdTexOption || !hdTexCaptureFolder.empty()) &&
                    state.prim.type == GS_PRIM_SPRITE && batch.vertexCount == 2u && state.prim.fst &&
                    (wrap.wrapU == kWrapRepeat || wrap.wrapU == kWrapClamp) &&
                    (wrap.wrapV == kWrapRepeat || wrap.wrapV == kWrapClamp)) {
                    // A replacement is drawn at 2x or more; a capture is taken at any scale.
                    const bool hdTexReplace = hdTexOption && color->scale >= 2u;
                    const GsSpriteMap texMap = gsSpriteMap(batch, color->scale);
                    if (!hdTexturePackSprite(batch, hdTexReplace, color->scale, hdTex))
                        return;
                    if (hdTex.texture) {
                        texture = hdTex.texture;
                        if (!state.linearFilter)
                            spriteMap = texMap;
                        textureScale = static_cast<float>(hdTex.scale);
                        if (hdTex.icon)
                            ++stats.hdIconDraws;
                        else
                            ++stats.hdTextureDraws;
                    }
                }
                if (smoothCandidate)
                    spriteMap = gsSpriteMap(batch, color->scale);
                if (useHdVideo) {
                    texture = hdVideoTex;
                    control |= kFragFlagHdVideo | kFragFlagLinear;
                } else if (videoTexture) {
                    // Bilinear across the 2x/4x texels of the enhanced frame. The
                    // native grid and the scale bits stay off: they would undo it.
                    texture = videoTexture;
                    textureScale = static_cast<float>(videoScale);
                    control |= kFragFlagLinear;
                } else if (hdFontDraw) {
                    // Bilinear over the HD texels, which the shader reaches through
                    // textureScale. The native grid and the scale bits stay off.
                    control |= kFragFlagLinear;
                } else if (hudDraw) {
                    // Bilinear over the HD texels, as the HD font: at 4x each host
                    // pixel lands on one HD texel, so the filter returns it as it
                    // is; at 2x and 3x it blends the HD texels under the pixel, so
                    // none is skipped. The taps are clamped to the sprite's HD texels
                    // (clampState below). The native grid and the 2D filter stay off.
                    control |= kFragFlagLinear;
                } else if (hdTex.texture) {
                    // Point sampled over the replacement's texels (textureScale reads
                    // them). Bilinear over them for a linear sprite, and also when the frame
                    // is coarser than the replacement: each host pixel then covers several
                    // HD texels, and a point sample would keep one and drop the rest. The
                    // native grid and the 2D filter stay off.
                    if (hdTex.linear || color->scale < hdTex.scale)
                        control |= kFragFlagLinear;
                } else if (spriteMap.valid) {
                    uint32_t kernel = smooth2dKernel(smooth2dMode);
                    if (smooth2dMode == SdlGpuSmooth2d::ScaleFx) {
                        // The draw samples the ScaleFX result of this texture
                        // (same texel size; the labels sit under the texels).
                        SDL_GPUTexture *scaled = nullptr;
                        if (!scaleFxTexture(texture, std::max<uint32_t>(state.textureWidth, 1u),
                                            std::max<uint32_t>(state.textureHeight, 1u),
                                            textures->lastSerial(), context.tex0.tcc != 0u, scaled))
                            return;
                        if (scaled)
                            texture = scaled;
                        else
                            kernel = 1u; // Sharp
                    }
                    control |= kFragFlagSmooth2d | (kernel << 8u);
                } else if (state.prim.fst && color->scale > 1u &&
                    (!state.linearFilter || color->psm == GS_PSM_CT16 || color->psm == GS_PSM_CT16S)) {
                    control |= kFragFlagNativeGrid |
                               (std::min<uint32_t>(color->scale, 15u) << kFragTargetScaleShift);
                }
                textureWidth = static_cast<float>(std::max<uint16_t>(state.textureWidth, 1u));
                textureHeight = static_cast<float>(std::max<uint16_t>(state.textureHeight, 1u));
                clampState = wrap;
                if (hdTex.texture) {
                    // The replacement's grid is the region with its border, so the sprite
                    // reads it as a clamped texture: the region's own edges are inside it.
                    textureWidth = static_cast<float>(hdTex.gridWidth);
                    textureHeight = static_cast<float>(hdTex.gridHeight);
                    clampState.wrapU = kWrapClamp;
                    clampState.wrapV = kWrapClamp;
                    if (hdTex.partial) {
                        // A part read samples only the texels it reads: the taps clamp to them
                        // (REGION_CLAMP, with FLAG_HD_HUD_CLAMP in gs_draw.frag), as the HD HUD
                        // does. Inside those texels nothing changes.
                        control |= kFragFlagHdHudClamp;
                        clampState.wrapU = kWrapRegionClamp;
                        clampState.wrapV = kWrapRegionClamp;
                        clampState.minU = hdTex.clampMinU;
                        clampState.maxU = hdTex.clampMaxU;
                        clampState.minV = hdTex.clampMinV;
                        clampState.maxV = hdTex.clampMaxV;
                    }
                }
                if (hudDraw) {
                    // The sprite reads only its cell's texels. Its bilinear taps clamp
                    // to the HD texels of its GS texel range (REGION_CLAMP, with
                    // FLAG_HD_HUD_CLAMP in gs_draw.frag): a tap past the sprite takes the
                    // edge HD texel, never the neighbouring cell or the far quarter of
                    // the edge texel. Inside the range nothing changes.
                    control |= kFragFlagHdHudClamp;
                    clampState.wrapU = kWrapRegionClamp;
                    clampState.wrapV = kWrapRegionClamp;
                    clampState.minU = spriteMap.minU;
                    clampState.maxU = spriteMap.maxU;
                    clampState.minV = spriteMap.minV;
                    clampState.maxV = spriteMap.maxV;
                }
                // Anisotropic filter (gs_anisotropy.h): a triangle that reads a texture from
                // the cache, not a video. Live targets, snapshots and feedback copies are not
                // fromCache, so they never take it.
                if (anisoLevel != SdlGpuAnisotropy::Off && fromCache && !isVideo &&
                    gsIsAnisotropicCandidate(state)) {
                    control |= kFragFlagAnisotropic | (anisotropyLog2(anisoLevel) << kFragAnisoLog2Shift);
                    anisoDraw = true;
                }
                draw.texture = texture;
            } else {
                // A texture that cannot be built leaves the primitive drawing
                // with vertex colour alone rather than dropping it, so the
                // geometry stays visible and the count says how often.
                ++stats.untranslatedTextures;
                anyInexactStat = true;
            }
        }

        draw.pipeline.smooth2d = (control & kFragFlagSmooth2d) != 0u ? 1u : 0u;
        draw.pipeline.anisotropic = (control & kFragFlagAnisotropic) != 0u ? 1u : 0u;
        draw.fragmentUniforms.control[0] = control;
        draw.fragmentUniforms.control[1] = static_cast<uint32_t>(test.alphaTest);
        draw.fragmentUniforms.control[2] = context.tex0.tfx;
        draw.fragmentUniforms.control[3] = static_cast<uint32_t>(clampState.wrapU) |
                                           (static_cast<uint32_t>(clampState.wrapV) << 2u);
        draw.fragmentUniforms.fog[0] = static_cast<float>(state.fogR) / 255.0f;
        draw.fragmentUniforms.fog[1] = static_cast<float>(state.fogG) / 255.0f;
        draw.fragmentUniforms.fog[2] = static_cast<float>(state.fogB) / 255.0f;
        draw.fragmentUniforms.fog[3] = static_cast<float>(test.alphaReference) / 255.0f;
        draw.fragmentUniforms.textureSize[0] = textureWidth;
        draw.fragmentUniforms.textureSize[1] = textureHeight;
        draw.fragmentUniforms.textureSize[2] = 1.0f / textureWidth;
        draw.fragmentUniforms.textureSize[3] = 1.0f / textureHeight;
        draw.fragmentUniforms.region[0] = static_cast<float>(clampState.minU);
        draw.fragmentUniforms.region[1] = static_cast<float>(clampState.maxU);
        draw.fragmentUniforms.region[2] = static_cast<float>(clampState.minV);
        draw.fragmentUniforms.region[3] = static_cast<float>(clampState.maxV);
        if ((control & kFragFlagHdVideo) != 0u) {
            draw.fragmentUniforms.region[0] = static_cast<float>(std::max<uint32_t>(frameWidth, 1u));
            draw.fragmentUniforms.region[1] = static_cast<float>(std::max<uint32_t>(frameHeight, 1u));
        }
        draw.fragmentUniforms.misc[0] = scaleAlpha ? (255.0f / 128.0f) : 1.0f;
        draw.fragmentUniforms.misc[1] = textureScale;

        const uint32_t scissorScale = color->scale;
        draw.scissor.x = static_cast<int>(context.scissor.x0 * scissorScale);
        draw.scissor.y = static_cast<int>(context.scissor.y0 * scissorScale);
        draw.scissor.w = static_cast<int>((context.scissor.x1 - context.scissor.x0 + 1u) * scissorScale);
        draw.scissor.h = static_cast<int>((context.scissor.y1 - context.scissor.y0 + 1u) * scissorScale);

        const float offsetX = static_cast<float>(context.xyoffset.ofx) / 16.0f;
        const float offsetY = static_cast<float>(context.xyoffset.ofy) / 16.0f;
        const float depthScale =
            1.0f / static_cast<float>(depthMaximumForPsm(context.zbuf.psm));

        const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());
        appendPrimitive(batch, offsetX, offsetY, depthScale,
                        spriteMap.valid ? &spriteMap : nullptr, hdTex.shiftU, hdTex.shiftV,
                        color->scale);
        if (anisoDraw)
            setAnisoTexelLimits(batch, firstVertex);
        const uint32_t addedVertices = static_cast<uint32_t>(vertices.size()) - firstVertex;
        if (addedVertices == 0u)
            return;

        ++stats.primitivesDrawn;
        if (anisoDraw)
            ++stats.anisotropicDraws;
        stats.trianglesDrawn += addedVertices / 3u;

        // The alpha half of a source-alpha blend: the same primitives with
        // blending off, writing exact alpha only, where the colour pass wrote.
        // Colour blending here never reads destination alpha, so drawing all
        // the colour and then all the alpha matches the GS's per-primitive
        // order; with depth write off and the test widened to equality, each
        // pixel takes the alpha of the primitive that won it.
        DrawBatch alphaDraw;
        bool widenedAlpha = false;
        if (alphaPass) {
            alphaDraw = draw;
            // Its alpha is the centre bilinear's with or without the filter, so the
            // alpha-only pass takes the plain shader.
            alphaDraw.pipeline.anisotropic = 0u;
            alphaDraw.fragmentUniforms.control[0] &= ~(kFragFlagAnisotropic | kFragAnisoLog2Mask);
            alphaDraw.pipeline.blendEnabled = 0u;
            alphaDraw.pipeline.colorWriteMask = SDL_GPU_COLORCOMPONENT_A;
            alphaDraw.pipeline.depthWrite = 0u;
            if (alphaDraw.pipeline.depthCompare == SDL_GPU_COMPAREOP_GREATER) {
                alphaDraw.pipeline.depthCompare = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
                ++stats.widenedAlphaReplays;
                widenedAlpha = true;
            } else if (alphaDraw.pipeline.depthCompare == SDL_GPU_COMPAREOP_LESS) {
                alphaDraw.pipeline.depthCompare = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
                ++stats.widenedAlphaReplays;
                widenedAlpha = true;
            }
            alphaDraw.usesBlendConstant = false;
            alphaDraw.blendConstant = 0.0f;
            alphaDraw.fragmentUniforms.misc[0] = 1.0f;
            alphaDraw.overwritten = {};
            alphaDraw.snapshot = false;
        }

        if (midtoneClearColor == color && !framebufferFetch && !state.prim.tme &&
            state.prim.abe && depth != nullptr && context.zbuf.zmask &&
            context.frame.fbmsk == 0u && state.colclamp != 0u &&
            !test.destinationAlphaTestEnabled &&
            (!test.alphaTestEnabled || test.alphaFail == kAfailKeep) &&
            isUnitStencilBlendAlpha(context.alpha) &&
            (state.prim.type == GS_PRIM_TRIANGLE || state.prim.type == GS_PRIM_TRISTRIP ||
             state.prim.type == GS_PRIM_TRIFAN) &&
            isUnitStencilVertices(batch)) {
            stencilRunActive = true;
            stencilBaseState = state;
            stencilBaseBatch = draw;
            stencilBaseBatch.usesBlendConstant = true;
            stencilBaseBatch.blendConstant = 1.0f;
            stencilOffsetX = offsetX;
            stencilOffsetY = offsetY;
            stencilDepthScale = depthScale;
            stencilWritten = written;
            stencilAddVerts.clear();
            stencilSubVerts.clear();
            auto &dst = (context.alpha == 0x48ull) ? stencilAddVerts : stencilSubVerts;
            dst.push_back(vertices[firstVertex + 0u]);
            dst.push_back(vertices[firstVertex + 1u]);
            dst.push_back(vertices[firstVertex + 2u]);
            vertices.resize(firstVertex);
            pendingSurfacePages |= color->pages;
            notePending(color, draw.writtenPages);
            lastSubmitValid = false;
            return;
        }
        if (color == midtoneClearColor)
            midtoneClearColor = nullptr;
        if (!framebufferFetch && color->psm == GS_PSM_CT32 &&
            state.prim.type == GS_PRIM_SPRITE && batch.vertexCount == 2u &&
            !state.prim.tme && !state.prim.abe && context.frame.fbmsk == 0u &&
            !test.destinationAlphaTestEnabled &&
            (!test.alphaTestEnabled || test.alphaTest == kAlphaAlways) &&
            (!test.depthTestEnabled || test.depthTest == kDepthAlways)) {
            const double ox = context.xyoffset.ofx / 16.0;
            const double oy = context.xyoffset.ofy / 16.0;
            const double x0 = batch.vertices[0].x - ox;
            const double y0 = batch.vertices[0].y - oy;
            const double x1 = batch.vertices[1].x - ox;
            const double y1 = batch.vertices[1].y - oy;
            if (std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1) &&
                std::floor(x0) == x0 && std::floor(y0) == y0 &&
                std::floor(x1) == x1 && std::floor(y1) == y1) {
                const double minX = std::max(std::min(x0, x1), double(context.scissor.x0));
                const double minY = std::max(std::min(y0, y1), double(context.scissor.y0));
                const double maxX = std::min(std::max(x0, x1), double(context.scissor.x1 + 1u));
                const double maxY = std::min(std::max(y0, y1), double(context.scissor.y1 + 1u));
                if (minX <= 0.0 && minY <= 0.0 &&
                    maxX >= double(color->width) && maxY >= double(color->height)) {
                    const auto &cv = batch.vertices[1];
                    const auto &v0 = batch.vertices[0];
                    const bool flatRgb = !state.prim.iip || (v0.r == cv.r && v0.g == cv.g && v0.b == cv.b);
                    if (flatRgb && cv.r >= 64u && cv.r <= 192u && cv.g >= 64u && cv.g <= 192u &&
                        cv.b >= 64u && cv.b <= 192u) {
                        midtoneClearColor = color;
                    }
                }
            }
        }

        // Merge into the open batch when nothing about the state changed. The
        // frontend hands over one primitive at a time, so without this every
        // triangle would be its own draw call. A colour/alpha pair grows as a
        // pair.
        pendingSurfacePages |= draw.color->pages;
        if (draw.source)
            pendingSurfacePages |= draw.source->pages;
        if (readPages.any())
            pendingReadPages |= readPages;

        const size_t open = batches.size();
        if (alphaPass && open >= 2u && batches[open - 2u].sameStateAs(draw) &&
            batches[open - 1u].sameStateAs(alphaDraw)) {
            for (size_t index = open - 2u; index < open; ++index) {
                batches[index].vertexCount += addedVertices;
                batches[index].written.merge(draw.written);
                batches[index].writtenPages |= draw.writtenPages;
            }
            if (draw.feedback && feedbackSnapshotBatch < batches.size())
                batches[feedbackSnapshotBatch].snapshotRegion.merge(draw.snapshotRegion);
            notePending(draw.color, draw.writtenPages);
        } else if (!alphaPass && open >= 1u && batches.back().sameStateAs(draw)) {
            batches.back().vertexCount += addedVertices;
            batches.back().written.merge(draw.written);
            batches.back().writtenPages |= draw.writtenPages;
            if (draw.feedback && feedbackSnapshotBatch < batches.size())
                batches[feedbackSnapshotBatch].snapshotRegion.merge(draw.snapshotRegion);
            notePending(draw.color, draw.writtenPages);
        } else {
            notePending(draw.color, draw.writtenPages);
            draw.firstVertex = firstVertex;
            draw.vertexCount = addedVertices;
            if (draw.feedback) {
                if (draw.snapshot || eagerSelfFeedback)
                    feedbackSnapshotBatch = batches.size();
                else if (feedbackSnapshotBatch < batches.size())
                    batches[feedbackSnapshotBatch].snapshotRegion.merge(draw.snapshotRegion);
            } else {
                feedbackSnapshotBatch = SIZE_MAX;
            }
            batches.push_back(draw);
            ++stats.batches;
            if (alphaPass) {
                alphaDraw.firstVertex = firstVertex;
                alphaDraw.vertexCount = addedVertices;
                batches.push_back(alphaDraw);
                ++stats.batches;
            }
        }
        if (draw.snapshot || eagerSelfFeedback)
            feedbackWritten.clear();
        if (draw.feedback)
            feedbackWritten.merge(drawnPixels(batch, *color));
        // Copy and consume the snapshot before another submission can change its source.
        if (usedCopyFeedback) {
            flushDraws(false);
        } else {
            bool readAliasesColor = (color->pages & readPages).any();
            if (!readAliasesColor && sampledSourcePages.any())
                readAliasesColor = (color->pages & sampledSourcePages).any();
            if (!readAliasesColor && draw.source)
                readAliasesColor = (color->pages & draw.source->pages).any();
            if (!draw.feedback && !hadCopyFeedback && !hadSampledNonDirect &&
                state.prim.type != GS_PRIM_SPRITE && !anyInexactStat &&
                !widenedAlpha && !readAliasesColor) {
                lastSubmitValid = true;
                lastSubmitCells = pageCells(draw.written, color->psm);
                lastSubmitState = state;
                lastSubmitColor = color;
                lastSubmitSource = draw.source;
                lastSubmitDeferredDirty =
                    (state.prim.tme && draw.source == nullptr) ? deferredTexDirty : GsRegion{};
                lastSubmitAlphaPass = alphaPass;
                lastSubmitScaleAlpha = scaleAlpha;
                lastSubmitCheckConstAlpha = rawConstAlphaCheck;
                lastSubmitUsesConstAlpha = usedConstAlpha;
                lastSubmitConstAlpha = usedConstAlphaVal;
                lastSubmitOffsetX = offsetX;
                lastSubmitOffsetY = offsetY;
                lastSubmitDepthScale = depthScale;
                lastSubmitAniso = anisoDraw;
                lastSubmitAnisoLevel = anisoLevel;
            }
        }
    }

    // -----------------------------------------------------------------
    // Submission
    // -----------------------------------------------------------------

    bool ensureVertexBuffer(uint32_t requiredBytes) {
        if (vertexBuffer && vertexBufferCapacity >= requiredBytes)
            return true;
        if (vertexBuffer)
            SDL_ReleaseGPUBuffer(device.handle(), vertexBuffer);
        vertexBuffer = nullptr;

        uint32_t capacity = std::max<uint32_t>(requiredBytes, 4u * 1024u * 1024u);
        // Round up so a slowly growing scene does not reallocate every frame.
        capacity = (capacity + 0xffffu) & ~0xffffu;
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        info.size = capacity;
        vertexBuffer = SDL_CreateGPUBuffer(device.handle(), &info);
        if (!vertexBuffer)
            return setError(std::string("SDL_CreateGPUBuffer(vertices): ") + SDL_GetError());
        vertexBufferCapacity = capacity;
        return true;
    }

    bool uploadVertices(SDL_GPUCommandBuffer *commands, uint32_t &outVertexOffset) {
        outVertexOffset = 0u;
        const uint32_t bytes =
            static_cast<uint32_t>(vertices.size() * sizeof(GsGpuVertex));
        if (bytes == 0u)
            return true;
        if (!ensureVertexBuffer(bytes))
            return false;

        if (!vertexUpload || vertexUploadCapacity < bytes) {
            if (vertexUpload)
                SDL_ReleaseGPUTransferBuffer(device.handle(), vertexUpload);
            SDL_GPUTransferBufferCreateInfo info{};
            info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            info.size = vertexBufferCapacity;
            vertexUpload = SDL_CreateGPUTransferBuffer(device.handle(), &info);
            if (!vertexUpload)
                return setError(std::string("SDL_CreateGPUTransferBuffer(vertices): ") + SDL_GetError());
            vertexUploadCapacity = info.size;
        }
        const uint32_t alignedBytes = (bytes + 255u) & ~255u;
        const uint32_t offset = vertexCursor;
        const bool cycle = (offset == 0u);
        // Cycle storage at cursor 0, or append into disjoint 256-byte slices.
        void *mapped = SDL_MapGPUTransferBuffer(device.handle(), vertexUpload, cycle);
        if (!mapped)
            return setError(std::string("SDL_MapGPUTransferBuffer(vertices): ") + SDL_GetError());
        std::memcpy(static_cast<uint8_t *>(mapped) + offset, vertices.data(), bytes);
        SDL_UnmapGPUTransferBuffer(device.handle(), vertexUpload);

        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy)
            return setError(std::string("SDL_BeginGPUCopyPass(vertices): ") + SDL_GetError());
        const SDL_GPUTransferBufferLocation source{vertexUpload, offset};
        const SDL_GPUBufferRegion destination{vertexBuffer, offset, bytes};
        SDL_UploadToGPUBuffer(copy, &source, &destination, cycle);
        SDL_EndGPUCopyPass(copy);
        outVertexOffset = offset;
        vertexCursor = offset + alignedBytes;
        return true;
    }

    bool flushDraws(bool submitNow = false) {
        flushStencilRun();
        midtoneClearColor = nullptr;
        std::string error;
        if (batches.empty()) {
            vertices.clear();
            edgeStripQuads.clear();
            if (textures && textures->hasPendingUploads()) {
                SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
                if (!commands)
                    return setError(std::move(error));
                if (!textures->recordUploads(commands, error))
                    return setError(std::move(error));
                ++stagedUploadCycles;
            }
            if (submitNow || stagedUploadCycles >= 128u || stagedSubFlushes >= 96u || stagedRenderPasses >= 512u) {
                if (!submitStagedCommands())
                    return false;
            }
            return true;
        }
        if (!device.valid())
            return setError("SDL GPU device is not available");

        ScopedTimer flushTimer(flushNanos);
        ++flushCalls;

        // Every target must agree with local memory before it is drawn into.
        pendingRefreshSurfaces.clear();
        for (DrawBatch &batch : batches) {
            // The first queued primitive can replace every pixel an upload would supply.
            if (batch.color && batch.overwritten.contains(batch.color->needsUpload))
                batch.color->needsUpload.clear();
            if (batch.color && (!batch.color->cpuPatches.empty() || !batch.color->needsUpload.empty()))
                pendingRefreshSurfaces.push_back(batch.color);
            // A sampled target that grew since the batch was queued reloads here too.
            if (batch.source && (!batch.source->cpuPatches.empty() || !batch.source->needsUpload.empty()))
                pendingRefreshSurfaces.push_back(batch.source);
        }

        const uint32_t vBytes = static_cast<uint32_t>(vertices.size() * sizeof(GsGpuVertex));
        const uint32_t vAligned = (vBytes + 255u) & ~255u;
        if (stagedCommands && vBytes != 0u &&
            (!vertexBuffer || !vertexUpload || vBytes > vertexBufferCapacity ||
             vBytes > vertexUploadCapacity || vertexCursor + vAligned > vertexBufferCapacity)) {
            if (!submitStagedCommands())
                return false;
        }
        if (pendingFeedbackTailSize != 0u) {
            const uint32_t fBytes = static_cast<uint32_t>(pendingFeedbackTailSize);
            if (!ensureFeedbackUpload(fBytes, error))
                return setError(std::move(error));
            const uint32_t fAligned = (fBytes + 255u) & ~255u;
            if (stagedCommands && feedbackUploadCursor + fAligned > feedbackUploadCapacity) {
                if (!submitStagedCommands())
                    return false;
            }
        }
        SDL_GPUCommandBuffer *commands = ensureStagedCommands(error);
        if (!commands)
            return setError(std::move(error));
        if (!pendingRefreshSurfaces.empty()) {
            if (!targets->recordRefreshes(pendingRefreshSurfaces, commands, error))
                return setError(std::move(error));
        }
        // Keep texture and vertex uploads ordered with their consumers without another submission.
        if (textures && textures->hasPendingUploads()) {
            if (!textures->recordUploads(commands, error))
                return setError(std::move(error));
        }
        uint32_t batchVertexOffset = 0u;
        if (!uploadVertices(commands, batchVertexOffset)) {
            return false;
        }
        uint32_t feedbackTailBase = 0u;
        if (pendingFeedbackTailSize != 0u) {
            uint8_t *mapped = nullptr;
            if (!mapFeedbackUploadSlice(static_cast<uint32_t>(pendingFeedbackTailSize),
                                        error, feedbackTailBase, mapped))
                return setError(std::move(error));
            std::memcpy(mapped, pendingFeedbackTailBytes.data(), pendingFeedbackTailSize);
            SDL_UnmapGPUTransferBuffer(device.handle(), feedbackUpload);
            ++stagedUploadCycles;
        }

        SDL_GPURenderPass *pass = nullptr;
        GsSurface *activeColor = nullptr;
        GsSurface *activeDepth = nullptr;
        GsPageSet drawnPages;
        bool hasBoundPipeline = false;
        GsPipelineKey boundPipelineKey{};
        bool hasBoundScissor = false;
        SDL_Rect boundScissor{};
        SDL_GPUTexture *boundTexture = nullptr;
        bool hasBoundBlendConst = false;
        float boundBlendConst = 0.0f;
        bool hasBoundVertexUniforms = false;
        GsVertexUniforms boundVertexUniforms{};
        bool hasBoundFragmentUniforms = false;
        GsFragmentUniforms boundFragmentUniforms{};

        auto endPass = [&]() {
            if (pass) {
                SDL_EndGPURenderPass(pass);
                pass = nullptr;
            }
            hasBoundPipeline = false;
            hasBoundScissor = false;
            boundTexture = nullptr;
            hasBoundBlendConst = false;
            hasBoundVertexUniforms = false;
            hasBoundFragmentUniforms = false;
        };

        auto isFusedBlurCandidate = [&](const DrawBatch &b, bool requireTcc, bool requireFst) {
            if (fusedBlurDisabled() || device.framebufferFetch())
                return false;
            if (!b.feedback || b.source != nullptr || b.color == nullptr ||
                b.color->psm != GS_PSM_CT32 || b.depth != nullptr)
                return false;
            if (b.snapshotPadding.rightColumn || !b.snapshotPadding.uploads[0].empty() ||
                !b.snapshotPadding.uploads[1].empty())
                return false;
            if (b.pipeline.blendEnabled == 0u || b.pipeline.blendOperation != SDL_GPU_BLENDOP_ADD ||
                b.pipeline.destinationFactor != SDL_GPU_BLENDFACTOR_ONE ||
                b.pipeline.colorWriteMask != 0xfu)
                return false;
            const bool validSrcFactor =
                b.pipeline.sourceFactor == SDL_GPU_BLENDFACTOR_ONE ||
                (b.pipeline.sourceFactor == SDL_GPU_BLENDFACTOR_CONSTANT_COLOR &&
                 b.usesBlendConstant && std::fabs(b.blendConstant - 1.0f) < 1e-4f);
            if (!validSrcFactor)
                return false;
            const uint32_t ctrl = b.fragmentUniforms.control[0];
            if ((ctrl & (kFragFlagTme | kFragFlagLinear | kFragFlagAte | kFragFlagFge | kFragFlagNativeGrid |
                         kFragFlagAnisotropic | kFragAnisoLog2Mask)) !=
                (kFragFlagTme | kFragFlagLinear))
                return false;
            if (((ctrl & kFragFlagTcc) != 0u) != requireTcc ||
                ((ctrl & kFragFlagFst) != 0u) != requireFst)
                return false;
            if (b.fragmentUniforms.control[2] != 0u ||
                b.fragmentUniforms.control[3] != (uint32_t(kWrapClamp) | (uint32_t(kWrapClamp) << 2u)) ||
                b.fragmentUniforms.misc[2] != 0.0f)
                return false;
            if (b.fragmentUniforms.textureSize[0] < static_cast<float>(b.color->width) ||
                b.fragmentUniforms.textureSize[1] < static_cast<float>(b.color->height))
                return false;
            const uint32_t s = std::max(b.color->scale, 1u);
            if (b.scissor.x != 0 || b.scissor.y != 0 ||
                static_cast<uint32_t>(b.scissor.w) != b.color->width * s ||
                static_cast<uint32_t>(b.scissor.h) != b.color->height * s)
                return false;
            if (b.vertexCount < 6u || (b.vertexCount % 6u) != 0u)
                return false;
            return true;
        };

        struct BlurQuadSpan {
            SdlGpuDevice::GsFeedbackBlurPass pass{};
            float s0 = 0.0f;
            float t0 = 0.0f;
            float s1 = 0.0f;
            float t1 = 0.0f;
        };

        auto extractBlurQuad = [&](const DrawBatch &b, uint32_t vertOffset, bool tcc, bool fst,
                                   BlurQuadSpan &outSpan) {
            const GsGpuVertex &a = vertices[vertOffset + 0u];
            const GsGpuVertex &c = vertices[vertOffset + 1u];
            const GsGpuVertex &d = vertices[vertOffset + 2u];
            const GsGpuVertex &f = vertices[vertOffset + 5u];
            if (std::fabs(a.y - c.y) > 1e-3f || std::fabs(c.x - d.x) > 1e-3f ||
                std::fabs(f.x - a.x) > 1e-3f || std::fabs(f.y - d.y) > 1e-3f ||
                d.x <= a.x + 1e-3f || d.y <= a.y + 1e-3f)
                return false;
            if (std::fabs(a.t - c.t) > 1e-3f || std::fabs(c.s - d.s) > 1e-3f ||
                std::fabs(f.s - a.s) > 1e-3f || std::fabs(f.t - d.t) > 1e-3f)
                return false;
            for (uint32_t k = 1u; k < 6u; ++k) {
                const GsGpuVertex &v = vertices[vertOffset + k];
                if (v.r != a.r || v.g != a.g || v.b != a.b || v.a != a.a)
                    return false;
            }
            float s0 = a.s, t0 = a.t, s1 = d.s, t1 = d.t;
            if (!fst) {
                if (std::fabs(a.q) <= 1e-6f || std::fabs(a.q - d.q) > 1e-5f)
                    return false;
                s0 = (s0 / a.q) * b.fragmentUniforms.textureSize[0];
                s1 = (s1 / d.q) * b.fragmentUniforms.textureSize[0];
                t0 = (t0 / a.q) * b.fragmentUniforms.textureSize[1];
                t1 = (t1 / d.q) * b.fragmentUniforms.textureSize[1];
            }
            outSpan.s0 = s0;
            outSpan.t0 = t0;
            outSpan.s1 = s1;
            outSpan.t1 = t1;
            outSpan.pass.scaleX = (s1 - s0) / (d.x - a.x);
            outSpan.pass.scaleY = (t1 - t0) / (d.y - a.y);
            outSpan.pass.offsetX = s0 - a.x * outSpan.pass.scaleX;
            outSpan.pass.offsetY = t0 - a.y * outSpan.pass.scaleY;
            outSpan.pass.x0 = a.x;
            outSpan.pass.y0 = a.y;
            outSpan.pass.x1 = d.x;
            outSpan.pass.y1 = d.y;
            constexpr float kTfxScale = 255.0f / 128.0f;
            outSpan.pass.r = a.r * kTfxScale;
            outSpan.pass.g = a.g * kTfxScale;
            outSpan.pass.b = a.b * kTfxScale;
            outSpan.pass.a = tcc ? (a.a * kTfxScale) : a.a;
            return true;
        };

        GsSurface *markColor = nullptr;
        GsRegion markRegion{};
        GsPageSet markPages{};
        auto flushMarked = [&]() {
            if (markColor) {
                targets->markDrawn(*markColor, markRegion, markPages);
                markColor = nullptr;
                markRegion.clear();
                markPages.reset();
            }
        };

        for (size_t i = 0u; i < batches.size(); ++i) {
            const DrawBatch &batch = batches[i];
            if (batch.feedback && batch.color != nullptr && !fusedBlurDisabled() && !device.framebufferFetch()) {
                const bool runTcc = (batch.fragmentUniforms.control[0] & kFragFlagTcc) != 0u;
                const bool runFst = (batch.fragmentUniforms.control[0] & kFragFlagFst) != 0u;
                if (isFusedBlurCandidate(batch, runTcc, runFst)) {
                    std::vector<BlurQuadSpan> spans;
                    GsSurface *blurSurface = batch.color;
                    size_t endIdx = i;
                    uint32_t snapshotCount = 0u;
                    bool validRun = true;
                    while (endIdx < batches.size()) {
                        const DrawBatch &cur = batches[endIdx];
                        if (cur.color != blurSurface || !isFusedBlurCandidate(cur, runTcc, runFst))
                            break;
                        if (cur.snapshot)
                            ++snapshotCount;
                        const uint32_t quads = cur.vertexCount / 6u;
                        for (uint32_t q = 0u; q < quads; ++q) {
                            BlurQuadSpan curSpan{};
                            if (!extractBlurQuad(cur, cur.firstVertex + q * 6u, runTcc, runFst, curSpan)) {
                                validRun = false;
                                break;
                            }
                            // The edge strips that finish this sprite's last column or row
                            // (appendPrimitive) follow its quad. Their pixels belong to the same
                            // blur, so they join the span, and each is skipped as it is absorbed.
                            bool absorbedStrip = false;
                            while (q + 1u < quads &&
                                   std::binary_search(edgeStripQuads.begin(), edgeStripQuads.end(),
                                                      cur.firstVertex + (q + 1u) * 6u)) {
                                const GsGpuVertex &farEdge = vertices[cur.firstVertex + (q + 1u) * 6u + 2u];
                                curSpan.pass.x1 = std::max(curSpan.pass.x1, farEdge.x);
                                curSpan.pass.y1 = std::max(curSpan.pass.y1, farEdge.y);
                                ++q;
                                absorbedStrip = true;
                            }
                            if (absorbedStrip) {
                                curSpan.s1 = curSpan.s0 + curSpan.pass.scaleX * (curSpan.pass.x1 - curSpan.pass.x0);
                                curSpan.t1 = curSpan.t0 + curSpan.pass.scaleY * (curSpan.pass.y1 - curSpan.pass.y0);
                            }
                            bool merged = false;
                            if (!spans.empty()) {
                                BlurQuadSpan &prev = spans.back();
                                if (std::fabs(prev.pass.x1 - curSpan.pass.x0) <= 1e-3f &&
                                    std::fabs(prev.pass.y0 - curSpan.pass.y0) <= 1e-3f &&
                                    std::fabs(prev.pass.y1 - curSpan.pass.y1) <= 1e-3f &&
                                    std::fabs(prev.s1 - curSpan.s0) <= 0.125f &&
                                    std::fabs(prev.t0 - curSpan.t0) <= 0.125f &&
                                    std::fabs(prev.t1 - curSpan.t1) <= 0.125f &&
                                    std::fabs(prev.pass.scaleX - curSpan.pass.scaleX) <= 0.01f &&
                                    std::fabs(prev.pass.scaleY - curSpan.pass.scaleY) <= 0.01f &&
                                    std::fabs(prev.pass.r - curSpan.pass.r) <= 1e-5f &&
                                    std::fabs(prev.pass.g - curSpan.pass.g) <= 1e-5f &&
                                    std::fabs(prev.pass.b - curSpan.pass.b) <= 1e-5f &&
                                    std::fabs(prev.pass.a - curSpan.pass.a) <= 1e-5f) {
                                    prev.pass.x1 = curSpan.pass.x1;
                                    prev.s1 = curSpan.s1;
                                    prev.pass.scaleX = (prev.s1 - prev.s0) / (prev.pass.x1 - prev.pass.x0);
                                    prev.pass.offsetX = prev.s0 - prev.pass.x0 * prev.pass.scaleX;
                                    merged = true;
                                }
                            }
                            if (!merged)
                                spans.push_back(curSpan);
                        }
                        if (!validRun)
                            break;
                        ++endIdx;
                    }
                    if (validRun && snapshotCount >= 2u && !spans.empty()) {
                        std::vector<SdlGpuDevice::GsFeedbackBlurPass> mergedPasses;
                        mergedPasses.reserve(spans.size());
                        for (const BlurQuadSpan &s : spans)
                            mergedPasses.push_back(s.pass);
                        endPass();
                        uint32_t passesRecorded = 0u;
                        if (!device.runFeedbackBlurChain(commands, blurSurface->texture,
                                                         blurSurface->width, blurSurface->height,
                                                         blurSurface->scale, runTcc, runFst,
                                                         mergedPasses.data(), mergedPasses.size(),
                                                         passesRecorded, error)) {
                            return setError(std::move(error));
                        }
                        stats.renderPasses += passesRecorded;
                        stagedRenderPasses += passesRecorded;
                        stats.drawCalls += passesRecorded;
                        for (size_t k = i; k < endIdx; ++k) {
                            if (markColor != blurSurface) {
                                flushMarked();
                                markColor = blurSurface;
                            }
                            markRegion.merge(batches[k].written);
                            markPages |= batches[k].writtenPages;
                            drawnPages |= batches[k].writtenPages;
                        }
                        activeColor = nullptr;
                        activeDepth = nullptr;
                        i = endIdx - 1u;
                        continue;
                    }
                }
            }
            SDL_GPUTexture *sampledTexture = batch.source ? batch.source->texture : batch.texture;
            if (batch.snapshot) {
                endPass();
                sampledTexture = recordSnapshot(commands, batch, feedbackTailBase);
                if (!sampledTexture)
                    return false;
            }
            const bool canReuseDepthPass =
                pass != nullptr && batch.color == activeColor && batch.depth == nullptr && activeDepth != nullptr;
            if (!pass || (!canReuseDepthPass && (batch.color != activeColor || batch.depth != activeDepth))) {
                endPass();
                SDL_GPUColorTargetInfo colorInfo{};
                colorInfo.texture = batch.color->texture;
                colorInfo.load_op = SDL_GPU_LOADOP_LOAD;
                colorInfo.store_op = SDL_GPU_STOREOP_STORE;

                SDL_GPUDepthStencilTargetInfo depthInfo{};
                if (batch.depth) {
                    depthInfo.texture = batch.depth->texture;
                    // A depth surface is never read back from local memory, so
                    // the first pass that touches one starts it at the far
                    // plane: GS Z counts up towards the viewer.
                    depthInfo.load_op = batch.depth->undefined ? SDL_GPU_LOADOP_CLEAR
                                                               : SDL_GPU_LOADOP_LOAD;
                    depthInfo.clear_depth = 0.0f;
                    depthInfo.store_op = SDL_GPU_STOREOP_STORE;
                    depthInfo.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                    depthInfo.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                    batch.depth->undefined = false;
                }

                pass = SDL_BeginGPURenderPass(commands, &colorInfo, 1u,
                                              batch.depth ? &depthInfo : nullptr);
                if (!pass) {
                    return setError(std::string("SDL_BeginGPURenderPass: ") + SDL_GetError());
                }
                activeColor = batch.color;
                activeDepth = batch.depth;
                ++stats.renderPasses;
                ++stagedRenderPasses;

                SDL_GPUViewport viewport{};
                viewport.x = 0.0f;
                viewport.y = 0.0f;
                viewport.w = static_cast<float>(batch.color->width * batch.color->scale);
                viewport.h = static_cast<float>(batch.color->height * batch.color->scale);
                viewport.min_depth = 0.0f;
                viewport.max_depth = 1.0f;
                SDL_SetGPUViewport(pass, &viewport);

                const SDL_GPUBufferBinding binding{vertexBuffer, batchVertexOffset};
                SDL_BindGPUVertexBuffers(pass, 0u, &binding, 1u);
            }

            GsPipelineKey effectivePipeline = batch.pipeline;
            if (canReuseDepthPass) {
                effectivePipeline.hasDepth = 1u;
                effectivePipeline.depthCompare = SDL_GPU_COMPAREOP_ALWAYS;
                effectivePipeline.depthWrite = 0u;
            }
            if (!hasBoundPipeline || !(effectivePipeline == boundPipelineKey)) {
                SDL_GPUGraphicsPipeline *pipeline = device.pipeline(effectivePipeline, error);
                if (!pipeline) {
                    endPass();
                    return setError(std::move(error));
                }
                SDL_BindGPUGraphicsPipeline(pass, pipeline);
                boundPipelineKey = effectivePipeline;
                hasBoundPipeline = true;
            }
            if (!hasBoundScissor || batch.scissor.x != boundScissor.x ||
                batch.scissor.y != boundScissor.y || batch.scissor.w != boundScissor.w ||
                batch.scissor.h != boundScissor.h) {
                SDL_SetGPUScissor(pass, &batch.scissor);
                boundScissor = batch.scissor;
                hasBoundScissor = true;
            }
            if (batch.usesBlendConstant &&
                (!hasBoundBlendConst || batch.blendConstant != boundBlendConst)) {
                const SDL_FColor constant{batch.blendConstant, batch.blendConstant,
                                          batch.blendConstant, batch.blendConstant};
                SDL_SetGPUBlendConstants(pass, constant);
                boundBlendConst = batch.blendConstant;
                hasBoundBlendConst = true;
            }

            SDL_GPUTexture *const resolvedTexture = sampledTexture ? sampledTexture : dummyTexture;
            if (resolvedTexture != boundTexture) {
                const SDL_GPUTextureSamplerBinding textureBinding{
                    resolvedTexture, device.sampler()};
                SDL_BindGPUFragmentSamplers(pass, 0u, &textureBinding, 1u);
                boundTexture = resolvedTexture;
            }

            if (!hasBoundVertexUniforms ||
                std::memcmp(&boundVertexUniforms, &batch.vertexUniforms, sizeof(boundVertexUniforms)) != 0) {
                SDL_PushGPUVertexUniformData(commands, 0u, &batch.vertexUniforms,
                                             sizeof(batch.vertexUniforms));
                boundVertexUniforms = batch.vertexUniforms;
                hasBoundVertexUniforms = true;
            }
            if (!hasBoundFragmentUniforms ||
                std::memcmp(&boundFragmentUniforms, &batch.fragmentUniforms, sizeof(boundFragmentUniforms)) != 0) {
                SDL_PushGPUFragmentUniformData(commands, 0u, &batch.fragmentUniforms,
                                               sizeof(batch.fragmentUniforms));
                boundFragmentUniforms = batch.fragmentUniforms;
                hasBoundFragmentUniforms = true;
            }
            SDL_DrawGPUPrimitives(pass, batch.vertexCount, 1u, batch.firstVertex, 0u);
            ++stats.drawCalls;

            if (batchTraceEnabled()) {
                std::fprintf(
                    stderr,
                    "[batch] target=%05x psm=%02x %ux%u depth=%s verts=%u tme=%d "
                    "ate=%d atst=%u aref=%.0f tfx=%u blend=%d src=%u dst=%u op=%u "
                    "mask=%x zcmp=%u zwrite=%d scissor=(%d,%d %dx%d)\n",
                    batch.color->base, batch.color->psm, batch.color->width,
                    batch.color->height, batch.depth ? "yes" : "no", batch.vertexCount,
                    (batch.fragmentUniforms.control[0] & kFragFlagTme) != 0u,
                    (batch.fragmentUniforms.control[0] & kFragFlagAte) != 0u,
                    batch.fragmentUniforms.control[1],
                    batch.fragmentUniforms.fog[3] * 255.0f,
                    batch.fragmentUniforms.control[2], batch.pipeline.blendEnabled,
                    batch.pipeline.sourceFactor, batch.pipeline.destinationFactor,
                    batch.pipeline.blendOperation, batch.pipeline.colorWriteMask,
                    batch.pipeline.depthCompare, batch.pipeline.depthWrite,
                    batch.scissor.x, batch.scissor.y, batch.scissor.w, batch.scissor.h);
            }

            if (markColor != batch.color) {
                flushMarked();
                markColor = batch.color;
            }
            markRegion.merge(batch.written);
            markPages |= batch.writtenPages;
            drawnPages |= batch.writtenPages;
        }

        flushMarked();
        endPass();
        ++stagedSubFlushes;
        clearBatches();
        vertices.clear();
        edgeStripQuads.clear();

        // Drawing into a render target changes what a texture built from that
        // region should contain. Without this the cache keeps serving the copy
        // it made earlier, which is how a render-to-texture blit ends up
        // showing the frame before last -- or, on the first frame, nothing.
        if (textures && drawnPages.any())
            textures->invalidate(drawnPages, GsTextureCache::InvalidationSource::Draw);

        if (submitNow || stagedSubFlushes >= 96u || stagedRenderPasses >= 512u || stagedUploadCycles >= 128u) {
            if (!submitStagedCommands())
                return false;
        }
        return true;
    }

    bool clearSurface(GsSurface &surface, float r, float g, float b, float a) {
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
        if (!commands)
            return setError(std::string("SDL_AcquireGPUCommandBuffer(clear): ") + SDL_GetError());
        SDL_GPUColorTargetInfo info{};
        info.texture = surface.texture;
        info.load_op = SDL_GPU_LOADOP_CLEAR;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = SDL_FColor{r, g, b, a};
        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &info, 1u, nullptr);
        if (!pass) {
            SDL_CancelGPUCommandBuffer(commands);
            return setError(std::string("SDL_BeginGPURenderPass(clear): ") + SDL_GetError());
        }
        SDL_EndGPURenderPass(pass);
        SDL_SubmitGPUCommandBuffer(commands);
        // A clear covers the whole surface and supersedes any pending upload.
        surface.needsUpload.clear();
        surface.cpuPatches.clear();
        targets->markDrawn(surface, surface.wholeRegion());
        return true;
    }

    // -----------------------------------------------------------------
    // Presentation
    // -----------------------------------------------------------------

    // Reads one CRT read circuit into a tightly packed RGBA8 image at `factor`
    // times its GS size. Preferring the render target over local memory is
    // what makes 4K real: nothing is downsampled on the way to the screen.
    void readCircuit(const GSPresentationRequest &request,
                     const GsDisplaySetup &setup,
                     bool halfHeightSource,
                     bool allowPreferred,
                     uint32_t factor,
                     std::vector<uint8_t> &out,
                     uint32_t &sourceFbp,
                     bool &usedPreferred) {
        const uint32_t width = setup.width * factor;
        const uint32_t height = setup.height * factor;
        out.assign(static_cast<size_t>(width) * height * 4u, 0u);

        uint32_t sourceBase = setup.fbp << 5u;
        uint32_t sourceWidth = setup.fbw;
        uint32_t sourcePsm = setup.psm;
        uint32_t originX = setup.originX;
        uint32_t originY = setup.originY;
        sourceFbp = setup.fbp;
        usedPreferred = false;

        // The frontend can point at the context frame that actually holds the
        // image when the CRTC's own DISPFB has not caught up.
        if (allowPreferred && request.hasPreferredSource &&
            request.preferredDestFbp == setup.fbp &&
            gsIsColorFramePsm(request.preferredSource.psm)) {
            sourceBase = request.preferredSource.fbp;
            sourceWidth = std::max<uint32_t>(request.preferredSource.fbw, 1u);
            sourcePsm = request.preferredSource.psm;
            originX = 0u;
            originY = 0u;
            sourceFbp = request.preferredSource.fbp;
            usedPreferred = true;
        }
        if (!gsIsColorFramePsm(sourcePsm))
            return;

        // Output row y maps to native row y/factor; the sub-row index is kept
        // so a scaled source contributes all of its detail.
        auto sourceRowFor = [&](uint32_t y) {
            const uint32_t nativeY = y / factor;
            const uint32_t sub = y % factor;
            // FFMD=1 reads a half-height buffer, so each source row covers two
            // output rows.
            const uint32_t nativeSource =
                originY + (halfHeightSource ? nativeY / 2u : nativeY);
            return nativeSource * factor + sub;
        };

        // DQ8_GFX_PRESENT_FROM_MEMORY forces the local-memory path, which is
        // what the software backend reads. It answers "is the difference in
        // what was drawn, or in how it was read back for display" in one run.
        static const bool forceMemoryPath = [] {
            const char *value = std::getenv("DQ8_GFX_PRESENT_FROM_MEMORY");
            return value != nullptr && *value != '\0';
        }();

        GsSurface *surface = forceMemoryPath
                                 ? nullptr
                                 : targets->findColorSurface(sourceBase, sourcePsm);
        // Host transfers can replace a cached target without another draw.
        // Read local memory until that target has consumed the new pixels.
        if (surface && !surface->undefined && surface->scale == factor &&
            surface->needsUpload.empty() &&
            !showsHeldPages(*surface, originX + setup.width, originY + setup.height)) {
            std::vector<uint8_t> scaled;
            std::string error;
            if (downloadSurfaceScaled(*surface, scaled, error)) {
                const uint32_t scaledWidth = surface->width * factor;
                const uint32_t scaledHeight = surface->height * factor;
                for (uint32_t y = 0u; y < height; ++y) {
                    const uint32_t sourceRow = sourceRowFor(y);
                    if (sourceRow >= scaledHeight)
                        break;
                    uint8_t *destination = out.data() + static_cast<size_t>(y) * width * 4u;
                    const uint8_t *source =
                        scaled.data() + static_cast<size_t>(sourceRow) * scaledWidth * 4u;
                    for (uint32_t x = 0u; x < width; ++x) {
                        const uint32_t sourceColumn = originX * factor + x;
                        if (sourceColumn >= scaledWidth)
                            break;
                        std::memcpy(destination + x * 4u, source + sourceColumn * 4u, 4u);
                        // A render target is RGBA8 whatever it represents, so
                        // it still carries the alpha the draws wrote. The GS
                        // buffer it stands for may have nowhere to keep that:
                        // CT24 has no alpha at all, and CT16 has one bit. The
                        // PCRTC blends the two circuits using this value, so
                        // handing it the leftover would tint every pixel the
                        // buffer's own format would have discarded.
                        destination[x * 4u + 3u] =
                            displayAlphaForPsm(sourcePsm, destination[x * 4u + 3u]);
                    }
                }
                return;
            }
            setError(std::move(error));
        }

        // Nothing owns the buffer on the GPU -- it was filled by transfers,
        // which is exactly how DQ8 shows a movie frame. Make sure any target
        // that owns part of it has resolved, then read local memory.
        GsPageSet pages;
        gsMarkPages(pages, sourceBase, sourceWidth, sourcePsm,
                    originX + setup.width, originY + setup.height);
        // A CT24 buffer shows colour only: pages whose colour local memory already holds need no resolve.
        if ((sourcePsm & 0x3fu) == GS_PSM_CT24)
            pages &= ~targets->cpuRgbPages();
        std::string error;
        if (!targets->resolve(pages, error))
            setError(std::move(error));

        for (uint32_t y = 0u; y < height; ++y) {
            const uint32_t sourceRow = sourceRowFor(y) / factor;
            uint8_t *destination = out.data() + static_cast<size_t>(y) * width * 4u;
            for (uint32_t x = 0u; x < width; ++x) {
                const uint32_t value =
                    vram.read(sourcePsm, sourceBase, sourceWidth, originX + x / factor, sourceRow);
                unpackDisplayColor(sourcePsm, value, destination + x * 4u);
            }
        }
    }

    // What alpha a display buffer of this PSM can actually hold.
    static uint8_t displayAlphaForPsm(uint32_t psm, uint8_t stored) {
        switch (psm & 0x3fu) {
        case GS_PSM_CT24:
            return 0u;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            // One bit, expanded the way the GS reads it back.
            return (stored >= 0x80u) ? 0x80u : 0u;
        case GS_PSM_CT32:
        default:
            return stored;
        }
    }

    // Alpha is kept, not forced opaque: the PCRTC blends the two read circuits
    // using circuit 1's alpha, so it is still live data at this point.
    static void unpackDisplayColor(uint32_t psm, uint32_t value, uint8_t *rgba) {
        if ((psm & 0x3fu) == GS_PSM_CT16 || (psm & 0x3fu) == GS_PSM_CT16S) {
            const uint32_t r = value & 31u;
            const uint32_t g = (value >> 5u) & 31u;
            const uint32_t b = (value >> 10u) & 31u;
            rgba[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
            rgba[1] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
            rgba[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
            rgba[3] = ((value & 0x8000u) != 0u) ? 0x80u : 0u;
        } else {
            rgba[0] = static_cast<uint8_t>(value);
            rgba[1] = static_cast<uint8_t>(value >> 8u);
            rgba[2] = static_cast<uint8_t>(value >> 16u);
            rgba[3] = (psm & 0x3fu) == GS_PSM_CT24
                          ? 0u
                          : static_cast<uint8_t>(value >> 24u);
        }
    }

    static uint8_t blendCircuitChannel(uint8_t source, uint8_t destination, uint32_t factor) {
        const int delta = static_cast<int>(source) - static_cast<int>(destination);
        const int result = static_cast<int>(destination) +
                           (delta * static_cast<int>(factor)) / 255;
        return static_cast<uint8_t>(std::clamp(result, 0, 255));
    }

    bool downloadSurfaceScaled(GsSurface &surface,
                               std::vector<uint8_t> &out,
                               std::string &error) {
        return targets->download(surface, out, error);
    }

    // DQ8_GFX_STATS_EVERY=N prints a counter delta every N presented frames.
    // The movie path is transfer-dominated rather than draw-dominated, so
    // "how many transfers per frame and how long did the frame take" is the
    // question a profile of the whole process answers badly.
    void reportStats() {
        const uint32_t interval = statsInterval();
        if (interval == 0u || (stats.presents % interval) != 0u)
            return;

        using Clock = std::chrono::steady_clock;
        static Clock::time_point last = Clock::now();
        static SdlGpuStats previous{};
        static bool primed = false;
        const Clock::time_point now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - last).count();
        last = now;
        // The first call establishes the baseline; reporting it would divide by
        // the time since this function was first entered, which is zero.
        if (!primed) {
            primed = true;
            previous = stats;
            return;
        }

        const auto delta = [](uint64_t a, uint64_t b) { return a - b; };
        static uint64_t previousWorkerNanos = 0u;
        static uint64_t previousDisplayNanos = 0u;
        const uint64_t currentWorkerNanos = backendNanos;
        const uint64_t currentDisplayNanos = displayNanos.load(std::memory_order_relaxed);
        const double workerSeconds =
            static_cast<double>(currentWorkerNanos - previousWorkerNanos) / 1e9;
        const double displaySeconds =
            static_cast<double>(currentDisplayNanos - previousDisplayNanos) / 1e9;
        const double backendSeconds = workerSeconds + displaySeconds;
        previousWorkerNanos = currentWorkerNanos;
        previousDisplayNanos = currentDisplayNanos;

        // Measured directly on GameThread (no cross-thread subtraction).
        static uint64_t previousFrontendNanos = 0u;
        static uint64_t previousFrontendPackets = 0u;
        const uint64_t frontendNanos =
            g_gsFrontendPacketNanos.load(std::memory_order_relaxed);
        const uint64_t frontendPackets =
            g_gsFrontendPacketCount.load(std::memory_order_relaxed);
        const double frontendSeconds =
            static_cast<double>(frontendNanos - previousFrontendNanos) / 1e9;
        previousFrontendNanos = frontendNanos;

        static uint64_t previousFlushCalls = 0u;
        static uint64_t previousFlushNanos = 0u;
        static uint64_t previousGpuSubmits = 0u;
        static uint64_t previousRecordSnap = 0u;
        static uint64_t previousFullSnap = 0u;
        static GsTargetCacheStats previousTarget{};
        static GsTextureCacheStats previousTexture{};
        const GsTargetCacheStats &curTarget = targetStats();
        const GsTextureCacheStats &curTexture = textureStats();
        const uint64_t dFlushCalls = flushCalls - previousFlushCalls;
        const double dFlushMs = static_cast<double>(flushNanos - previousFlushNanos) / 1e6;
        const uint64_t dGpuSubmits = gpuSubmits - previousGpuSubmits;
        const uint64_t dRecordSnap = recordSnapshotCalls - previousRecordSnap;
        const uint64_t dFullSnap = snapshotFeedbackCalls - previousFullSnap;
        const double dResolveMs =
            static_cast<double>(delta(curTarget.resolveNanos, previousTarget.resolveNanos)) / 1e6;
        const double dRefreshMs =
            static_cast<double>(delta(curTarget.refreshNanos, previousTarget.refreshNanos)) / 1e6;
        const double dTexExpandMs =
            static_cast<double>(delta(curTexture.expandNanos, previousTexture.expandNanos)) / 1e6;
        const uint64_t dResolveWaits = delta(curTarget.resolveFenceWaits, previousTarget.resolveFenceWaits);
        const uint64_t dResolveTex = delta(curTarget.resolveCallsTexture, previousTarget.resolveCallsTexture);
        const uint64_t dResolveHost = delta(curTarget.resolveCallsHostWrite, previousTarget.resolveCallsHostWrite);
        const uint64_t dResolveView = delta(curTarget.resolveCallsColorView, previousTarget.resolveCallsColorView);
        const uint64_t dResolveFb = delta(curTarget.resolveCallsFeedbackTail, previousTarget.resolveCallsFeedbackTail);
        const uint64_t dResolveOth = delta(curTarget.resolveCallsOther, previousTarget.resolveCallsOther);
        const uint64_t dRefreshSubmits = delta(curTarget.refreshSubmits, previousTarget.refreshSubmits);
        const uint64_t dPsmCt32 = delta(curTexture.updatePsmCt32, previousTexture.updatePsmCt32);
        const uint64_t dPsmT8 = delta(curTexture.updatePsmT8, previousTexture.updatePsmT8);
        const uint64_t dPsmT8h = delta(curTexture.updatePsmT8h, previousTexture.updatePsmT8h);
        const uint64_t dPsmT4 = delta(curTexture.updatePsmT4, previousTexture.updatePsmT4);
        const uint64_t dPsmOth = delta(curTexture.updatePsmOther, previousTexture.updatePsmOther);
        const uint64_t dFromTgt = delta(curTexture.expandedFromTargets, previousTexture.expandedFromTargets);
        const uint64_t dHashHits = delta(curTexture.hashCacheHits, previousTexture.hashCacheHits);
        const uint64_t dStagedTexFl = delta(curTexture.stagedUploadFlushes, previousTexture.stagedUploadFlushes);
        const uint64_t dStandaloneTexFl = delta(curTexture.standaloneUploadFlushes, previousTexture.standaloneUploadFlushes);
        static uint64_t previousRetireNanos = 0u, previousComposeNanos = 0u, previousSnapFbNanos = 0u;
        static uint64_t previousPrepViewNanos = 0u, previousTexAcqNanos = 0u, previousTransferNanos = 0u;
        static uint64_t previousGpuLocalNanos = 0u, previousGpuLocalCalls = 0u;
        static uint64_t previousFbSelf = 0u, previousFbOther = 0u, previousFbRcol = 0u, previousFbUp = 0u;
        static uint64_t previousCulledZero = 0u;
        static uint64_t previousFrontendCulledZero = 0u;
        const double dRetireMs = static_cast<double>(delta(presentRetireNanos, previousRetireNanos)) / 1e6;
        const double dPresMs = static_cast<double>(delta(presentComposeNanos, previousComposeNanos)) / 1e6;
        const double dSnapFbMs = static_cast<double>(delta(snapFbNanos, previousSnapFbNanos)) / 1e6;
        const double dPrepViewMs = static_cast<double>(delta(prepViewNanos, previousPrepViewNanos)) / 1e6;
        const double dTexAcqMs = static_cast<double>(delta(texAcquireNanos, previousTexAcqNanos)) / 1e6;
        const double dXferMs = static_cast<double>(delta(transferNanos, previousTransferNanos)) / 1e6;
        const double dGpuLocalMs = static_cast<double>(delta(gpuLocalNanos, previousGpuLocalNanos)) / 1e6;
        const uint64_t dGpuLocalCalls = delta(gpuLocalCalls, previousGpuLocalCalls);
        const uint64_t dFbSelf = delta(fbSnapSelfCalls, previousFbSelf);
        const uint64_t dFbOther = delta(fbSnapOtherCalls, previousFbOther);
        const uint64_t dFbRcol = delta(fbSnapRightColCalls, previousFbRcol);
        const uint64_t dFbUp = delta(fbSnapUploadCalls, previousFbUp);
        const uint64_t dCulledZero = delta(culledZeroPrimitives, previousCulledZero);
        const uint64_t frontendCulledZero = g_gsFrontendCulledZero.load(std::memory_order_relaxed);
        const uint64_t dFrontendCulledZero = delta(frontendCulledZero, previousFrontendCulledZero);
        // ScaleFX results rewritten in this window: a cache hit costs nothing,
        // so a steady screen should show none.
        static uint64_t previousScaleFxRenders = 0u;
        const uint64_t dScaleFxRenders = stats.scaleFxRenders - previousScaleFxRenders;
        previousScaleFxRenders = stats.scaleFxRenders;
        if (dScaleFxRenders != 0u)
            std::fprintf(stderr, "[scalefx] %llu renders\n", static_cast<unsigned long long>(dScaleFxRenders));
        previousFlushCalls = flushCalls;
        previousFlushNanos = flushNanos;
        previousGpuSubmits = gpuSubmits;
        previousRecordSnap = recordSnapshotCalls;
        previousFullSnap = snapshotFeedbackCalls;
        previousTarget = curTarget;
        previousTexture = curTexture;
        previousRetireNanos = presentRetireNanos;
        previousComposeNanos = presentComposeNanos;
        previousSnapFbNanos = snapFbNanos;
        previousPrepViewNanos = prepViewNanos;
        previousTexAcqNanos = texAcquireNanos;
        previousTransferNanos = transferNanos;
        previousGpuLocalNanos = gpuLocalNanos;
        previousGpuLocalCalls = gpuLocalCalls;
        previousFbSelf = fbSnapSelfCalls;
        previousFbOther = fbSnapOtherCalls;
        previousFbRcol = fbSnapRightColCalls;
        previousFbUp = fbSnapUploadCalls;
        previousCulledZero = culledZeroPrimitives;
        previousFrontendCulledZero = frontendCulledZero;

        // The native image-upload path is where DQ8's movie tiles arrive: one
        // DMA chain per 16x16 tile, never touching processGIFPacket.
        static uint64_t previousUploadNanos = 0u;
        static uint64_t previousUploadCount = 0u;
        const uint64_t uploadNanos = g_gsUploadNativeNanos.load(std::memory_order_relaxed);
        const uint64_t uploadCount = g_gsUploadNativeCount.load(std::memory_order_relaxed);
        const double uploadSeconds =
            static_cast<double>(uploadNanos - previousUploadNanos) / 1e9;
        previousUploadNanos = uploadNanos;

        // The movie path. get-picture contains write-frame, so the difference
        // is decode; demux is the ring feed that precedes both.
        auto sample = [&seconds](std::atomic<uint64_t> &nanos, std::atomic<uint64_t> &count,
                                 uint64_t &previousNanos, uint64_t &outCount) {
            (void)seconds;
            const uint64_t currentNanos = nanos.load(std::memory_order_relaxed);
            outCount = count.load(std::memory_order_relaxed);
            const double elapsed = static_cast<double>(currentNanos - previousNanos) / 1e9;
            previousNanos = currentNanos;
            return elapsed;
        };
        static uint64_t previousGetPictureNanos = 0u, previousGetPictureCount = 0u;
        static uint64_t previousWriteFrameNanos = 0u, previousWriteFrameCount = 0u;
        static uint64_t previousDemuxNanos = 0u, previousDemuxCount = 0u;
        uint64_t getPictureCount = 0u, writeFrameCount = 0u, demuxCount = 0u;
        const double getPictureSeconds =
            sample(g_mpegGetPictureNanos, g_mpegGetPictureCount, previousGetPictureNanos, getPictureCount);
        const double writeFrameSeconds =
            sample(g_mpegWriteFrameNanos, g_mpegWriteFrameCount, previousWriteFrameNanos, writeFrameCount);
        const double demuxSeconds =
            sample(g_mpegDemuxNanos, g_mpegDemuxCount, previousDemuxNanos, demuxCount);
        static uint64_t previousRefusedCount = 0u;
        const uint64_t refusedCount = g_mpegDemuxRefusedCount.load(std::memory_order_relaxed);
        static uint64_t previousDispatchCount = 0u;
        const uint64_t dispatchCount = g_eeGuestDispatchCount.load(std::memory_order_relaxed);
        static uint64_t previousThrowCount = 0u;
        const uint64_t throwCount = g_eeTransferThrowCount.load(std::memory_order_relaxed);
        static uint64_t previousSuspendCount = 0u;
        const uint64_t suspendCount = g_eeTransferSuspendCount.load(std::memory_order_relaxed);
        static uint64_t previousRunLoopCount = 0u;
        const uint64_t runLoopCount = g_eeRunLoopIterations.load(std::memory_order_relaxed);
        static uint64_t previousRunLoopResumeCount = 0u;
        const uint64_t runLoopResumeCount = g_eeRunLoopResumeCount.load(std::memory_order_relaxed);
        static uint64_t previousPumpCount = 0u;
        const uint64_t pumpCount = g_eeProcessPendingEventsCount.load(std::memory_order_relaxed);
        static uint64_t previousEnterGuestCount = 0u;
        const uint64_t enterGuestCount = g_eeEnterGuestCount.load(std::memory_order_relaxed);

        static uint64_t previousVu0Calls = 0u, previousVu0Nanos = 0u;
        static uint64_t previousVifFlushCalls = 0u, previousVifFlushNanos = 0u;
        static uint64_t previousDmaChainCalls = 0u, previousDmaChainNanos = 0u;
        static uint64_t previousBranchCalls = 0u, previousChkptCalls = 0u;
        static uint64_t previousVu1BusyNanos = 0u, previousVu1WaitNanos = 0u, previousEeWaitNanos = 0u;
        uint64_t vu0Calls = 0u, vifFlushCalls = 0u, dmaChainCalls = 0u;
        const double vu0Ms = sample(g_eeVu0Nanos, g_eeVu0Calls, previousVu0Nanos, vu0Calls) * 1e3;
        const double vifFlushMs = sample(g_eeVifFlushNanos, g_eeVifFlushCalls, previousVifFlushNanos, vifFlushCalls) * 1e3;
        const double dmaChainMs = sample(g_eeDmaChainNanos, g_eeDmaChainCalls, previousDmaChainNanos, dmaChainCalls) * 1e3;
        const uint64_t branchCalls = g_eeDispatchBranchCalls.load(std::memory_order_relaxed);
        const uint64_t chkptCalls = g_eeCheckpointCalls.load(std::memory_order_relaxed);
        const uint64_t vu1BusyNanos = g_vu1StageBusyNanos.load(std::memory_order_relaxed);
        const uint64_t vu1WaitNanos = g_vu1StageWaitNanos.load(std::memory_order_relaxed);
        const uint64_t eeWaitNanos = g_eeWaitEventNanos.load(std::memory_order_relaxed);
        const double vu1BusySec = static_cast<double>(vu1BusyNanos - previousVu1BusyNanos) / 1e9;
        const double vu1WaitMs = static_cast<double>(vu1WaitNanos - previousVu1WaitNanos) / 1e6;
        const double eeWaitSec = static_cast<double>(eeWaitNanos - previousEeWaitNanos) / 1e9;
        previousVu1BusyNanos = vu1BusyNanos;
        previousVu1WaitNanos = vu1WaitNanos;
        previousEeWaitNanos = eeWaitNanos;
        const double vu1BusyPct = seconds > 0.0 ? (vu1BusySec / seconds) * 100.0 : 0.0;
        const double eeBusyPct = seconds > 0.0 ? std::clamp((1.0 - eeWaitSec / seconds) * 100.0, 0.0, 100.0) : 0.0;
        static uint64_t prevVu1CompNanos = 0u, prevVu1CompCalls = 0u, prevVu1CompPairs = 0u;
        static uint64_t prevVu1InterpNanos = 0u, prevVu1InterpCalls = 0u, prevVu1InterpPairs = 0u;
        static uint64_t prevVu1ExactUpper = 0u, prevVif1UnpackNanos = 0u;
        static uint64_t prevVif1Fast = 0u, prevVif1Slow = 0u, prevVif1Mpg = 0u, prevVif1MpgSame = 0u;
        static uint64_t prevGifDirect = 0u, prevGifQueued = 0u;
        uint64_t vu1CompCalls = 0u, vu1InterpCalls = 0u, vif1Fast = 0u;
        const double vu1CompMs = sample(g_vu1CompNanos, g_vu1CompCalls, prevVu1CompNanos, vu1CompCalls) * 1e3;
        const double vu1InterpMs = sample(g_vu1InterpNanos, g_vu1InterpCalls, prevVu1InterpNanos, vu1InterpCalls) * 1e3;
        const double vif1UnpackMs = sample(g_vif1UnpackNanos, g_vif1UnpackFastCalls, prevVif1UnpackNanos, vif1Fast) * 1e3;
        const uint64_t vu1CompPairs = g_vu1CompPairs.load(std::memory_order_relaxed);
        const uint64_t vu1InterpPairs = g_vu1InterpPairs.load(std::memory_order_relaxed);
        const uint64_t vu1ExactUpper = g_vu1ExactUpperCalls.load(std::memory_order_relaxed);
        const uint64_t vif1Slow = g_vif1UnpackSlowCalls.load(std::memory_order_relaxed);
        const uint64_t vif1Mpg = g_vif1MpgCalls.load(std::memory_order_relaxed);
        const uint64_t vif1MpgSame = g_vif1MpgSameCalls.load(std::memory_order_relaxed);
        const uint64_t gifDirect = g_gifSubmitDirectCalls.load(std::memory_order_relaxed);
        const uint64_t gifQueued = g_gifSubmitQueuedCalls.load(std::memory_order_relaxed);
        const uint64_t dVu1CompCalls = vu1CompCalls - prevVu1CompCalls;
        const uint64_t dVu1InterpCalls = vu1InterpCalls - prevVu1InterpCalls;
        const uint64_t dCompPairs = vu1CompPairs - prevVu1CompPairs;
        const uint64_t dInterpPairs = vu1InterpPairs - prevVu1InterpPairs;
        const uint64_t dExactUpper = vu1ExactUpper - prevVu1ExactUpper;
        const uint64_t dVif1Fast = vif1Fast - prevVif1Fast;
        const uint64_t dVif1Slow = vif1Slow - prevVif1Slow;
        const uint64_t dVif1Mpg = vif1Mpg - prevVif1Mpg;
        const uint64_t dVif1MpgSame = vif1MpgSame - prevVif1MpgSame;
        const uint64_t dGifDirect = gifDirect - prevGifDirect;
        const uint64_t dGifQueued = gifQueued - prevGifQueued;
        prevVu1CompCalls = vu1CompCalls;
        prevVu1InterpCalls = vu1InterpCalls;
        prevVu1CompPairs = vu1CompPairs;
        prevVu1InterpPairs = vu1InterpPairs;
        prevVu1ExactUpper = vu1ExactUpper;
        prevVif1Fast = vif1Fast;
        prevVif1Slow = vif1Slow;
        prevVif1Mpg = vif1Mpg;
        prevVif1MpgSame = vif1MpgSame;
        prevGifDirect = gifDirect;
        prevGifQueued = gifQueued;

        std::fprintf(stderr,
                     "[gfx] %.1f fps (backend %.0f%% [worker %.0f%% display %.0f%%] of wall) over %u frames | transfers=%llu (%llu KiB, "
                     "%llu forced flushes) draws=%llu passes=%llu | resolves=%llu "
                     "(%llu Kpx) refreshes=%llu (%llu Kpx) | tex builds=%llu "
                     "(%llu Ktexels) bound-live=%llu feedback-copies=%llu | tex-inval draw=%llu write=%llu | "
                     "partial-updates=%llu (%llu Ktexels) | gif packets=%llu frontend=%.0f%% | "
                     "native-uploads=%llu upload-path=%.0f%%\n"
                     "  detail: flushes=%llu (%.1fms, submits=%llu) | resolve=%.1fms (waits=%llu tex=%llu host=%llu view=%llu fb=%llu other=%llu) | refresh=%.1fms (submits=%llu) | tex-expand=%.1fms (ct32=%llu t8=%llu t8h=%llu t4=%llu oth=%llu) | fb-snap inpass=%llu full=%llu\n"
                     "  detail2: retire=%.1fms pres=%.1fms snapfb=%.1fms (self=%llu oth=%llu rcol=%llu up=%llu) prepview=%.1fms texacq=%.1fms (from-tgt=%llu hcache=%llu) xfer=%.1fms gpulocal=%.1fms (%llu) texfl=%llu/%llu cull=%llu+%llu\n"
                     "  movie: get-picture=%llu (%.0f%%) write-frame=%llu (%.0f%%) "
                     "demux=%llu (%.0f%%) refused=%llu es-buffer-peak=%lluKiB | threads: demux=%u get-picture=%u"
                     " | ee-dispatches=%llu (%llu/frame) throws=%llu\n"
                     "  sched: loop=%llu (%.0f/s) resumes=%llu pumps=%llu enter-guest=%llu suspends=%llu"
                     " | presents native=%llu composed=%llu gpu-composed=%llu dual-circuit=%llu"
                     " | widened-alpha-replays=%llu interrupted-covered-transfers=%llu\n"
                     "  cpu: vu0=%.1fms (%llu) dma=%.1fms (%llu) vif-flush=%.1fms (%llu) branches=%llu chkpts=%llu vu1=%.0f%% (wait=%.1fms) ee=%.0f%%\n"
                     "  vu1: comp=%.1fms (%llu, %.2fMp, exact=%llu) interp=%.1fms (%llu, %.2fMp) unpack=%.1fms (fast=%llu slow=%llu) mpg=%llu (same=%llu) gif=%llu/%llu\n",
                     seconds > 0.0 ? static_cast<double>(interval) / seconds : 0.0,
                     seconds > 0.0 ? (backendSeconds / seconds) * 100.0 : 0.0,
                     seconds > 0.0 ? (workerSeconds / seconds) * 100.0 : 0.0,
                     seconds > 0.0 ? (displaySeconds / seconds) * 100.0 : 0.0,
                     interval,
                     static_cast<unsigned long long>(delta(stats.transfersBegun, previous.transfersBegun)),
                     static_cast<unsigned long long>(delta(stats.transferBytes, previous.transferBytes) / 1024u),
                     static_cast<unsigned long long>(delta(stats.transferFlushes, previous.transferFlushes)),
                     static_cast<unsigned long long>(delta(stats.drawCalls, previous.drawCalls)),
                     static_cast<unsigned long long>(delta(stats.renderPasses, previous.renderPasses)),
                     static_cast<unsigned long long>(delta(targetStats().colorResolves, previous.colorResolves)),
                     static_cast<unsigned long long>(delta(targetStats().resolvedPixels, previous.resolvedPixels) / 1024u),
                     static_cast<unsigned long long>(delta(targetStats().colorRefreshes, previous.colorRefreshes)),
                     static_cast<unsigned long long>(delta(targetStats().refreshedPixels, previous.refreshedPixels) / 1024u),
                     static_cast<unsigned long long>(delta(textureStats().builds, previous.textureBuilds)),
                     static_cast<unsigned long long>(delta(textureStats().texelsExpanded, previous.texelsExpanded) / 1024u),
                     static_cast<unsigned long long>(delta(stats.texturesFromLiveTargets, previous.texturesFromLiveTargets)),
                     static_cast<unsigned long long>(delta(stats.feedbackCopies, previous.feedbackCopies)),
                     static_cast<unsigned long long>(delta(textureStats().invalidationsFromDraw, previous.textureInvalidationsFromDraw)),
                     static_cast<unsigned long long>(delta(textureStats().invalidationsFromHostWrite, previous.textureInvalidationsFromHostWrite)),
                     static_cast<unsigned long long>(delta(textureStats().partialUpdates, previous.texturePartialUpdates)),
                     static_cast<unsigned long long>(delta(textureStats().texelsUpdated, previous.texelsUpdated) / 1024u),
                     static_cast<unsigned long long>(frontendPackets - previousFrontendPackets),
                     seconds > 0.0 ? (frontendSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(uploadCount - previousUploadCount),
                     seconds > 0.0 ? (uploadSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(dFlushCalls),
                     dFlushMs,
                     static_cast<unsigned long long>(dGpuSubmits),
                     dResolveMs,
                     static_cast<unsigned long long>(dResolveWaits),
                     static_cast<unsigned long long>(dResolveTex),
                     static_cast<unsigned long long>(dResolveHost),
                     static_cast<unsigned long long>(dResolveView),
                     static_cast<unsigned long long>(dResolveFb),
                     static_cast<unsigned long long>(dResolveOth),
                     dRefreshMs,
                     static_cast<unsigned long long>(dRefreshSubmits),
                     dTexExpandMs,
                     static_cast<unsigned long long>(dPsmCt32),
                     static_cast<unsigned long long>(dPsmT8),
                     static_cast<unsigned long long>(dPsmT8h),
                     static_cast<unsigned long long>(dPsmT4),
                     static_cast<unsigned long long>(dPsmOth),
                     static_cast<unsigned long long>(dRecordSnap),
                     static_cast<unsigned long long>(dFullSnap),
                     dRetireMs,
                     dPresMs,
                     dSnapFbMs,
                     static_cast<unsigned long long>(dFbSelf),
                     static_cast<unsigned long long>(dFbOther),
                     static_cast<unsigned long long>(dFbRcol),
                     static_cast<unsigned long long>(dFbUp),
                     dPrepViewMs,
                     dTexAcqMs,
                     static_cast<unsigned long long>(dFromTgt),
                     static_cast<unsigned long long>(dHashHits),
                     dXferMs,
                     dGpuLocalMs,
                     static_cast<unsigned long long>(dGpuLocalCalls),
                     static_cast<unsigned long long>(dStagedTexFl),
                     static_cast<unsigned long long>(dStandaloneTexFl),
                     static_cast<unsigned long long>(dCulledZero),
                     static_cast<unsigned long long>(dFrontendCulledZero),
                     static_cast<unsigned long long>(getPictureCount - previousGetPictureCount),
                     seconds > 0.0 ? (getPictureSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(writeFrameCount - previousWriteFrameCount),
                     seconds > 0.0 ? (writeFrameSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(demuxCount - previousDemuxCount),
                     seconds > 0.0 ? (demuxSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(refusedCount - previousRefusedCount),
                     static_cast<unsigned long long>(
                         g_mpegPendingEsPeakBytes.load(std::memory_order_relaxed) / 1024u),
                     g_mpegDemuxThreadId.load(std::memory_order_relaxed),
                     g_mpegGetPictureThreadId.load(std::memory_order_relaxed),
                     static_cast<unsigned long long>(dispatchCount - previousDispatchCount),
                     static_cast<unsigned long long>((dispatchCount - previousDispatchCount) /
                                                     std::max<uint32_t>(1u, interval)),
                     static_cast<unsigned long long>(throwCount - previousThrowCount),
                     static_cast<unsigned long long>(runLoopCount - previousRunLoopCount),
                     seconds > 0.0 ? static_cast<double>(runLoopCount - previousRunLoopCount) / seconds : 0.0,
                     static_cast<unsigned long long>(runLoopResumeCount - previousRunLoopResumeCount),
                     static_cast<unsigned long long>(pumpCount - previousPumpCount),
                     static_cast<unsigned long long>(enterGuestCount - previousEnterGuestCount),
                     static_cast<unsigned long long>(suspendCount - previousSuspendCount),
                     static_cast<unsigned long long>(stats.nativePresents),
                     static_cast<unsigned long long>(stats.composedPresents),
                     static_cast<unsigned long long>(stats.gpuComposedPresents),
                     static_cast<unsigned long long>(stats.secondaryDisplayCircuits),
                     static_cast<unsigned long long>(stats.widenedAlphaReplays),
                     static_cast<unsigned long long>(stats.interruptedCoveredTransfers),
                     vu0Ms, static_cast<unsigned long long>(vu0Calls - previousVu0Calls),
                     dmaChainMs, static_cast<unsigned long long>(dmaChainCalls - previousDmaChainCalls),
                     vifFlushMs, static_cast<unsigned long long>(vifFlushCalls - previousVifFlushCalls),
                     static_cast<unsigned long long>(branchCalls - previousBranchCalls),
                     static_cast<unsigned long long>(chkptCalls - previousChkptCalls),
                     vu1BusyPct, vu1WaitMs, eeBusyPct,
                     vu1CompMs, static_cast<unsigned long long>(dVu1CompCalls),
                     static_cast<double>(dCompPairs) / 1e6,
                     static_cast<unsigned long long>(dExactUpper),
                     vu1InterpMs, static_cast<unsigned long long>(dVu1InterpCalls),
                     static_cast<double>(dInterpPairs) / 1e6,
                     vif1UnpackMs,
                     static_cast<unsigned long long>(dVif1Fast),
                     static_cast<unsigned long long>(dVif1Slow),
                     static_cast<unsigned long long>(dVif1Mpg),
                     static_cast<unsigned long long>(dVif1MpgSame),
                     static_cast<unsigned long long>(dGifDirect),
                     static_cast<unsigned long long>(dGifQueued));

        if (resolveTraceEnabled()) {
            static uint64_t prevSubmits = 0u, prevRingWaits = 0u, prevRingBlocked = 0u;
            static uint64_t prevRingWaitNanos = 0u, prevSubmitCallNanos = 0u;
            std::fprintf(stderr,
                         "[gfx-submit] submits=%llu ring-waits=%llu ring-busy=%llu ring-wait=%.1fms submit-call=%.1fms\n",
                         static_cast<unsigned long long>(gpuSubmits - prevSubmits),
                         static_cast<unsigned long long>(submitRingWaits - prevRingWaits),
                         static_cast<unsigned long long>(submitRingBlocked - prevRingBlocked),
                         static_cast<double>(submitRingWaitNanos - prevRingWaitNanos) / 1e6,
                         static_cast<double>(submitCallNanos - prevSubmitCallNanos) / 1e6);
            prevSubmits = gpuSubmits;
            prevRingWaits = submitRingWaits;
            prevRingBlocked = submitRingBlocked;
            prevRingWaitNanos = submitRingWaitNanos;
            prevSubmitCallNanos = submitCallNanos;
            static uint64_t prevFontCalls = 0u, prevFontNanos = 0u, prevHudCalls = 0u, prevHudNanos = 0u;
            static uint64_t prevKeyCalls = 0u, prevKeyNanos = 0u;
            std::fprintf(stderr,
                         "[gfx-hd] font=%llu (%.2fms) hud=%llu (%.2fms) pack-key=%llu (%.2fms)\n",
                         static_cast<unsigned long long>(hdFontReadCalls - prevFontCalls),
                         static_cast<double>(hdFontReadNanos - prevFontNanos) / 1e6,
                         static_cast<unsigned long long>(hdHudReadCalls - prevHudCalls),
                         static_cast<double>(hdHudReadNanos - prevHudNanos) / 1e6,
                         static_cast<unsigned long long>(hdPackKeyCalls - prevKeyCalls),
                         static_cast<double>(hdPackKeyNanos - prevKeyNanos) / 1e6);
            std::fprintf(stderr,
                         "[gfx-hdkey] shortcuts=%llu provisional=%llu precheck=%llu local-copy=%llu checks=%llu mismatches=%llu\n",
                         static_cast<unsigned long long>(stats.hdTextureKeyShortcuts),
                         static_cast<unsigned long long>(stats.hdTextureKeyProvisionalReads),
                         static_cast<unsigned long long>(stats.hdTextureKeyPrecheckReads),
                         static_cast<unsigned long long>(stats.hdTextureKeyLocalCopyReads),
                         static_cast<unsigned long long>(stats.hdTextureKeyChecks),
                         static_cast<unsigned long long>(stats.hdTextureKeyCheckMismatches));
            prevFontCalls = hdFontReadCalls;
            prevFontNanos = hdFontReadNanos;
            prevHudCalls = hdHudReadCalls;
            prevHudNanos = hdHudReadNanos;
            prevKeyCalls = hdPackKeyCalls;
            prevKeyNanos = hdPackKeyNanos;
        }

        previousVu0Calls = vu0Calls;
        previousVifFlushCalls = vifFlushCalls;
        previousDmaChainCalls = dmaChainCalls;
        previousBranchCalls = branchCalls;
        previousChkptCalls = chkptCalls;

        previous = stats;
        previous.textureInvalidationsFromDraw = textureStats().invalidationsFromDraw;
        previous.textureInvalidationsFromHostWrite = textureStats().invalidationsFromHostWrite;
        previous.texturePartialUpdates = textureStats().partialUpdates;
        previous.texelsUpdated = textureStats().texelsUpdated;
        previousRefusedCount = refusedCount;
        previousDispatchCount = dispatchCount;
        previousThrowCount = throwCount;
        previousSuspendCount = suspendCount;
        previousRunLoopCount = runLoopCount;
        previousRunLoopResumeCount = runLoopResumeCount;
        previousPumpCount = pumpCount;
        previousEnterGuestCount = enterGuestCount;
        previousFrontendPackets = frontendPackets;
        previousUploadCount = uploadCount;
        previousGetPictureCount = getPictureCount;
        previousWriteFrameCount = writeFrameCount;
        previousDemuxCount = demuxCount;
        previous.colorResolves = targetStats().colorResolves;
        previous.resolvedPixels = targetStats().resolvedPixels;
        previous.colorRefreshes = targetStats().colorRefreshes;
        previous.refreshedPixels = targetStats().refreshedPixels;
        previous.textureBuilds = textureStats().builds;
        previous.texelsExpanded = textureStats().texelsExpanded;
    }

    const GsTargetCacheStats &targetStats() const {
        static const GsTargetCacheStats empty{};
        return targets ? targets->stats() : empty;
    }
    const GsTextureCacheStats &textureStats() const {
        static const GsTextureCacheStats empty{};
        return textures ? textures->stats() : empty;
    }

    std::shared_ptr<PreparedFrame> leasePresentation() {
        std::unique_lock lock(presentationPool->mutex);
        presentationPool->available.wait(lock, [&] {
            return presentationPool->closing || std::any_of(presentationPool->slots.begin(),
                presentationPool->slots.end(), [](const auto &slot) { return !slot.leased; });
        });
        if (presentationPool->closing)
            throw std::runtime_error("SDL GPU presentation cancelled");
        size_t selected = presentationPool->slots.size();
        for (size_t index = 0; index < presentationPool->slots.size(); ++index) {
            auto &slot = presentationPool->slots[index];
            if (slot.leased) continue;
            if (selected == presentationPool->slots.size()) selected = index;
            if ((!slot.prepared || SDL_QueryGPUFence(device.handle(), slot.prepared)) &&
                (!slot.displayed || SDL_QueryGPUFence(device.handle(), slot.displayed))) {
                selected = index;
                break;
            }
        }
        auto result = std::make_shared<PreparedFrame>(presentationPool, selected);
        presentationPool->slots[selected].leased = true;
        return result;
    }

    void retirePresentationFences(PresentationSlot &slot) {
        for (auto **fence : {&slot.prepared, &slot.displayed}) {
            if (!*fence) continue;
            bool waited = false;
            {
                DisplayTimer wait(gpuWaitNanos);
                waited = SDL_WaitForGPUFences(device.handle(), true, fence, 1);
            }
            if (!waited)
                throw std::runtime_error(std::string("SDL_WaitForGPUFences(presentation): ") + SDL_GetError());
            SDL_ReleaseGPUFence(device.handle(), *fence);
            *fence = nullptr;
        }
    }

    // A leased texture cannot be overwritten until both its CPU ticket and
    // all GPU reads are finished. Live render targets are never leased.
    bool ensurePresentSource(uint32_t width, uint32_t height) {
        if (presentSource != nullptr && presentSourceWidth == width &&
            presentSourceHeight == height)
            return true;
        if (presentSource)
            SDL_ReleaseGPUTexture(device.handle(), presentSource);
        presentSource = nullptr;
        preparingSlot->texture = nullptr;

        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        presentSource = SDL_CreateGPUTexture(device.handle(), &info);
        if (!presentSource)
            return setError(std::string("SDL_CreateGPUTexture(present source): ") + SDL_GetError());
        presentSourceWidth = width;
        presentSourceHeight = height;
        preparingSlot->texture = presentSource;
        preparingSlot->width = width;
        preparingSlot->height = height;
        return true;
    }

    // GPU-side copy of a render target into the present source. No swapchain,
    // no wait, so this is safe to do while holding the backend lock.
    bool copyToPresentSource(SDL_GPUTexture *source, uint32_t width, uint32_t height) {
        if (!ensurePresentSource(width, height))
            return false;
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
        if (!commands)
            return setError(std::string("SDL_AcquireGPUCommandBuffer(present copy): ") + SDL_GetError());
        SDL_GPUBlitInfo blit{};
        blit.source.texture = source;
        blit.source.w = width;
        blit.source.h = height;
        blit.destination.texture = presentSource;
        blit.destination.w = width;
        blit.destination.h = height;
        blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
        blit.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &blit);
        preparingSlot->prepared = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        if (!preparingSlot->prepared)
            return setError(std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(present copy): ") + SDL_GetError());
        return true;
    }

    bool ensureScratch(ScratchTexture &scratch, uint32_t width, uint32_t height,
                       SDL_GPUTextureFormat format) {
        if (scratch.texture && scratch.width == width && scratch.height == height &&
            scratch.format == format)
            return true;
        releaseScratch(scratch);
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        scratch.texture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!scratch.texture)
            return false;
        scratch.width = width;
        scratch.height = height;
        scratch.format = format;
        return true;
    }

    void releaseScratch(ScratchTexture &scratch) {
        if (scratch.texture)
            SDL_ReleaseGPUTexture(device.handle(), scratch.texture);
        scratch = {};
    }

    static void blitRegion(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, SdlGpuRect from,
                           SDL_GPUTexture *destination, SdlGpuRect to, SDL_GPUFilter filter,
                           SDL_GPULoadOp loadOp) {
        SDL_GPUBlitInfo blit{};
        blit.source.texture = source;
        blit.source.x = from.x;
        blit.source.y = from.y;
        blit.source.w = from.width;
        blit.source.h = from.height;
        blit.destination.texture = destination;
        blit.destination.x = to.x;
        blit.destination.y = to.y;
        blit.destination.w = to.width;
        blit.destination.h = to.height;
        blit.load_op = loadOp;
        blit.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        blit.filter = filter;
        SDL_BlitGPUTexture(commands, &blit);
    }

    // The game picture into `target` at `rect`. CLEAR, not LOAD: the bars
    // around it have to be painted, and swapchain images are recycled.
    void drawScaledPicture(SDL_GPUCommandBuffer *commands, const PresentationSlot &slot,
                           SDL_GPUTexture *target, SdlGpuRect rect) {
        SDL_GPUTexture *source = slot.texture;
        uint32_t width = slot.width;
        uint32_t height = slot.height;
        // The game's native frame has a one-pixel black border, slot.scale texels wide at
        // this internal scale. It is cut into a texture of its own, so the filters below
        // cannot sample past the crop; `rect` stays the one the whole picture would get.
        if (displayOptions.hideEdgeBorder && width > 2u * slot.scale && height > 2u * slot.scale) {
            const uint32_t border = slot.scale;
            const uint32_t cropWidth = width - 2u * border;
            const uint32_t cropHeight = height - 2u * border;
            if (ensureScratch(borderTexture, cropWidth, cropHeight, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
                blitRegion(commands, source, {border, border, cropWidth, cropHeight}, borderTexture.texture,
                           {0u, 0u, cropWidth, cropHeight}, SDL_GPU_FILTER_NEAREST, SDL_GPU_LOADOP_DONT_CARE);
                source = borderTexture.texture;
                width = cropWidth;
                height = cropHeight;
            } else if (!borderFailureReported) {
                borderFailureReported = true;
                std::fprintf(stderr, "[gfx] edge border not hidden: the crop texture could not be made\n");
            }
        }
        if (displayOptions.areaDownscale && displayOptions.filter != SdlGpuFilter::Nearest &&
            rect.width != 0u && rect.height != 0u && (width > rect.width || height > rect.height)) {
            std::string error;
            if (ensureScratch(resampleTexture, rect.width, rect.height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) &&
                device.resampleArea(commands, source, width, height, resampleTexture.texture,
                                    rect.width, rect.height, error)) {
                blitRegion(commands, resampleTexture.texture, {0u, 0u, rect.width, rect.height}, target,
                           rect, SDL_GPU_FILTER_NEAREST, SDL_GPU_LOADOP_CLEAR);
                return;
            }
            // Falls back to the plain blit below; reported once.
            if (!resampleFailureReported) {
                resampleFailureReported = true;
                std::fprintf(stderr, "[gfx] supersampling unavailable: %s\n", error.c_str());
            }
        }
        SDL_GPUFilter filter = SDL_GPU_FILTER_LINEAR;
        if (displayOptions.filter == SdlGpuFilter::Nearest) {
            filter = SDL_GPU_FILTER_NEAREST;
        } else if (displayOptions.filter == SdlGpuFilter::Sharp) {
            if (rect.width % width == 0u && rect.height % height == 0u) {
                filter = SDL_GPU_FILTER_NEAREST;
            } else if (rect.width > width || rect.height > height) {
                // A fractional nearest scale duplicates some columns and not
                // others, which shreds one-pixel font stems. Nearest to the
                // whole multiple above the output, then bilinear down to it.
                // Per axis: with one factor, a picture stretched more across
                // than down has its bilinear pass shrink rows below half.
                constexpr uint32_t kLimit = 8192u;
                const auto factorFor = [](uint32_t output, uint32_t size) {
                    return std::max(1u, static_cast<uint32_t>(std::ceil(double(output) / size)));
                };
                const uint32_t factorX = factorFor(rect.width, width);
                const uint32_t factorY = factorFor(rect.height, height);
                if (width * factorX <= kLimit && height * factorY <= kLimit &&
                    ensureScratch(sharpTexture, width * factorX, height * factorY,
                                  SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
                    blitRegion(commands, source, {0u, 0u, width, height}, sharpTexture.texture,
                               {0u, 0u, width * factorX, height * factorY}, SDL_GPU_FILTER_NEAREST,
                               SDL_GPU_LOADOP_DONT_CARE);
                    source = sharpTexture.texture;
                    width *= factorX;
                    height *= factorY;
                }
            }
        }
        blitRegion(commands, source, {0u, 0u, width, height}, target, rect, filter,
                   SDL_GPU_LOADOP_CLEAR);
    }

    // The game picture into `target` at `rect`, with the CRT filter over it when one is chosen.
    // With the filter off this is drawScaledPicture alone. Otherwise the picture is drawn at the
    // origin of pictureTexture, the filter writes crtTexture, and that is blitted over `rect`.
    void drawPicture(SDL_GPUCommandBuffer *commands, const PresentationSlot &slot,
                     SDL_GPUTexture *target, SdlGpuRect rect) {
        const SdlGpuCrtOptions &crtOptions = displayOptions.crt;
        // A newly chosen filter gets its own attempt. So does a new picture size when it was the
        // textures that failed.
        const bool resized = crtFailedWidth != 0u && rect.width != 0u && rect.height != 0u &&
                             (rect.width != crtFailedWidth || rect.height != crtFailedHeight);
        if (crtFailed && (crtOptions.filter != crtFailedFilter || resized)) {
            crt.release();
            crtFailed = false;
            crtFailedWidth = crtFailedHeight = 0u;
        }
        // Switching the filter off frees what it held. SDL keeps a released object alive until the
        // commands using it finish; with nothing held this is two pointer tests.
        if (crtOptions.filter == SdlGpuCrtFilter::Off && (pictureTexture.texture || crtTexture.texture)) {
            releaseScratch(pictureTexture);
            releaseScratch(crtTexture);
            crt.release();
        }
        if (crtOptions.filter == SdlGpuCrtFilter::Off || rect.width == 0u || rect.height == 0u) {
            drawScaledPicture(commands, slot, target, rect);
            return;
        }
        // Shows this frame plain, and warns once for the failure.
        const auto fail = [&](const std::string &reason) {
            crtFailed = true;
            crtFailedFilter = crtOptions.filter;
            crtFallbacks.fetch_add(1u, std::memory_order_relaxed);
            crtWarnings.fetch_add(1u, std::memory_order_relaxed);
            std::fprintf(stderr, "[gfx] CRT filter unavailable, showing the picture without it: %s\n",
                         reason.c_str());
        };
        if (crtFailed) {
            crtFallbacks.fetch_add(1u, std::memory_order_relaxed);
            drawScaledPicture(commands, slot, target, rect);
            return;
        }
        if (crtTextureFailureForTests ||
            !ensureScratch(pictureTexture, rect.width, rect.height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) ||
            !ensureScratch(crtTexture, rect.width, rect.height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
            fail(std::string("the textures could not be made: ") + SDL_GetError());
            crtFailedWidth = rect.width;
            crtFailedHeight = rect.height;
            drawScaledPicture(commands, slot, target, rect);
            return;
        }
        const SdlGpuRect whole{0u, 0u, rect.width, rect.height};
        drawScaledPicture(commands, slot, pictureTexture.texture, whole);
        // Wall-clock seconds, so the animation does not depend on the frame count.
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - crtClockStart).count();
        std::string error;
        if (!crt.render(commands, pictureTexture.texture, crtTexture.texture, rect.width, rect.height,
                        crtOptions, seconds, error)) {
            fail(error);
            blitRegion(commands, pictureTexture.texture, whole, target, rect, SDL_GPU_FILTER_NEAREST,
                       SDL_GPU_LOADOP_CLEAR);
            return;
        }
        crtFrames.fetch_add(1u, std::memory_order_relaxed);
        blitRegion(commands, crtTexture.texture, whole, target, rect, SDL_GPU_FILTER_NEAREST,
                   SDL_GPU_LOADOP_CLEAR);
    }

    void clearTarget(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *target) {
        SDL_GPUColorTargetInfo info{};
        info.texture = target;
        info.load_op = SDL_GPU_LOADOP_CLEAR;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &info, 1u, nullptr))
            SDL_EndGPURenderPass(pass);
    }

    int gameWidescreen() const { return widescreenQuery ? widescreenQuery() : -1; }

    void applyPresentMode() {
        if (displayOptions.presentMode == appliedPresentMode)
            return;
        SDL_GPUPresentMode mode = displayOptions.presentMode;
        if (!SDL_WindowSupportsGPUPresentMode(device.handle(), window, mode))
            mode = SDL_GPU_PRESENTMODE_VSYNC;
        if (SDL_SetGPUSwapchainParameters(device.handle(), window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode))
            appliedPresentMode = displayOptions.presentMode;
    }

    // Fits a frame into the window, draws the overlay over it, and serves any
    // pending capture. A null slot shows the overlay over black.
    //
    // Called with the backend lock released: acquiring a swapchain texture
    // waits for the display, and holding the lock across that wait blocks
    // every Submit and transfer the EE thread makes for the whole frame.
    // countWaits is true when a game frame is shown, so the waits count in presentTimings.
    // A window refresh shows no game frame and passes false.
    bool showInWindow(PresentationSlot *slot, std::string &error, bool countWaits) {
        std::atomic<uint64_t> ignoredWaitNanos{0u};
        if (!window || (slot && !slot->texture))
            return true;
        const auto fail = [&](const char *context) {
            error = std::string(context) + SDL_GetError();
            return false;
        };
        if (slot && slot->displayed) {
            bool waited = false;
            {
                DisplayTimer wait(countWaits ? gpuWaitNanos : ignoredWaitNanos);
                waited = SDL_WaitForGPUFences(device.handle(), true, &slot->displayed, 1);
            }
            if (!waited)
                return fail("SDL_WaitForGPUFences(previous display): ");
            SDL_ReleaseGPUFence(device.handle(), slot->displayed);
            slot->displayed = nullptr;
        }
        applyPresentMode();

        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
        if (!commands)
            return fail("SDL_AcquireGPUCommandBuffer(present): ");

        SDL_GPUTexture *swapchain = nullptr;
        uint32_t swapchainWidth = 0u;
        uint32_t swapchainHeight = 0u;
        bool acquired = false;
        {
            DisplayTimer wait(countWaits ? swapchainWaitNanos : ignoredWaitNanos);
            acquired = SDL_WaitAndAcquireGPUSwapchainTexture(commands, window, &swapchain,
                                                             &swapchainWidth, &swapchainHeight);
        }
        if (!acquired) {
            SDL_CancelGPUCommandBuffer(commands);
            return fail("SDL_WaitAndAcquireGPUSwapchainTexture: ");
        }
        // Also when minimised, so an idle overlay does not retry every pump.
        lastShown = std::chrono::steady_clock::now();
        if (!swapchain || swapchainWidth == 0u || swapchainHeight == 0u) {
            // Minimised or otherwise unavailable this frame; nothing to show.
            if (!SDL_SubmitGPUCommandBuffer(commands))
                return fail("SDL_SubmitGPUCommandBuffer(minimized): ");
            return true;
        }
        const SdlGpuRect whole{0u, 0u, swapchainWidth, swapchainHeight};

        // A capture composes off screen first, since a swapchain image cannot
        // be read back.
        SDL_GPUTexture *target = swapchain;
        std::optional<CaptureRequest> capture;
        if (!captureRequests.empty() &&
            ensureScratch(compositeTexture, swapchainWidth, swapchainHeight,
                          SDL_GetGPUSwapchainTextureFormat(device.handle(), window))) {
            capture = std::move(captureRequests.front());
            captureRequests.erase(captureRequests.begin());
            target = compositeTexture.texture;
        }

        SdlGpuRect rect{};
        if (slot) {
            rect = sdlGpuDisplayRect(displayOptions, slot->width, slot->height, swapchainWidth,
                                     swapchainHeight, gameWidescreen());
            drawPicture(commands, *slot, target, rect);
        } else {
            clearTarget(commands, target);
        }
        lastRect = rect;

        SdlGpuRect captured{};
        const auto copyOut = [&](SdlGpuRect from) {
            if (from.width != 0u && ensureScratch(captureTexture, from.width, from.height,
                                                  SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
                captured = {0u, 0u, from.width, from.height};
                blitRegion(commands, target, from, captureTexture.texture, captured,
                           SDL_GPU_FILTER_NEAREST, SDL_GPU_LOADOP_DONT_CARE);
            }
        };
        if (capture && !capture->withOverlay)
            copyOut(rect);
        if (overlay)
            overlay->render(commands, target, swapchainWidth, swapchainHeight);
        if (capture && capture->withOverlay)
            copyOut(whole);
        if (target != swapchain)
            blitRegion(commands, target, whole, swapchain, whole, SDL_GPU_FILTER_NEAREST,
                       SDL_GPU_LOADOP_DONT_CARE);

        SDL_GPUFence *displayed = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        if (!displayed)
            return fail("SDL_SubmitGPUCommandBufferAndAcquireFence(present): ");
        if (slot)
            slot->displayed = displayed;
        else
            SDL_ReleaseGPUFence(device.handle(), displayed);

        if (capture) {
            SdlGpuCapture result;
            std::string captureError;
            if (captured.width != 0u &&
                device.downloadTexture(captureTexture.texture, captured.width, captured.height,
                                       result.rgba, captureError)) {
                result.width = captured.width;
                result.height = captured.height;
            } else {
                std::fprintf(stderr, "[gfx] capture failed: %s\n",
                             captureError.empty() ? "nothing on screen" : captureError.c_str());
                result.rgba.clear();
            }
            if (capture->done)
                capture->done(std::move(result));
        }
        return true;
    }

    // Shows the last frame again under a fresh overlay, while the game shows
    // none: paused, loading, or not started yet.
    void refreshWindow() {
        PresentationSlot *slot = nullptr;
        {
            std::lock_guard lock(presentationPool->mutex);
            if (presentationPool->closing)
                return;
            if (lastDisplayedSlot < presentationPool->slots.size()) {
                PresentationSlot &candidate = presentationPool->slots[lastDisplayedSlot];
                // Leased means a new frame is on its way into it.
                if (candidate.leased)
                    return;
                if (candidate.texture) {
                    candidate.leased = true;
                    slot = &candidate;
                }
            }
        }
        std::string error;
        const bool shown = showInWindow(slot, error, false);
        if (slot) {
            std::lock_guard lock(presentationPool->mutex);
            slot->leased = false;
            presentationPool->available.notify_one();
        }
        if (!shown && error != lastWindowError)
            std::fprintf(stderr, "[gfx] window refresh: %s\n", error.c_str());
        lastWindowError = shown ? std::string() : error;
    }

    // Applied at the start of a presentation, an ordered point in the GS
    // command stream, so no draw of the frame in progress sees half a change.
    // Depth is never read back, so depth targets start clean at the new size.
    void applyRequestedScale() {
        const uint32_t requested = requestedScale.exchange(0u, std::memory_order_acq_rel);
        if (requested == 0u || !targets || requested == scale)
            return;
        if (!flushDraws(true))
            return;
        std::string error;
        if (!targets->resolveAll(error)) {
            std::fprintf(stderr, "[gfx] internal resolution stays %ux: %s\n", scale, error.c_str());
            return;
        }
        targets->setScale(requested);
        scale = targets->scale();
        activeScale.store(scale, std::memory_order_release);
        std::fprintf(stderr, "[gfx] internal resolution %ux\n", scale);
    }

    // The same point in the stream as applyRequestedScale. A change drops the
    // texture cache, so the atlas is rebuilt with the new cells on next use.
    void applyRequestedButtonIcons() {
        const uint32_t requested = requestedButtonIcons.exchange(0u, std::memory_order_acq_rel);
        if (requested == 0u || !textures)
            return;
        const auto style = static_cast<GsButtonIcons>(requested - 1u);
        if (style == textures->buttonIcons())
            return;
        if (!flushDraws(true)) {
            // Keep the request for the next presentation rather than drop it. A
            // newer request that arrived meanwhile takes the slot and wins.
            uint32_t expected = 0u;
            requestedButtonIcons.compare_exchange_strong(expected, requested, std::memory_order_acq_rel,
                                                         std::memory_order_acquire);
            return;
        }
        lastSubmitValid = false;
        textures->reset();
        textures->setButtonIcons(style);
        std::fprintf(stderr, "[gfx] button icons: %s\n", gsButtonIconsName(style));
    }

    // Uploads a CPU-composed frame into the present source. Only used when the
    // frame could not be taken straight from a render target.
    bool showHostPixels(const PresentationFrame &frame) {
        if (frame.pixels.empty() || frame.width == 0u || frame.height == 0u)
            return true;
        if (!ensurePresentSource(frame.width, frame.height))
            return false;

        SDL_GPUDevice *handle = device.handle();
        if (presentUpload == nullptr || presentUploadWidth != frame.width ||
            presentUploadHeight != frame.height) {
            if (presentUpload)
                SDL_ReleaseGPUTexture(handle, presentUpload);
            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.width = frame.width;
            info.height = frame.height;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            presentUpload = SDL_CreateGPUTexture(handle, &info);
            if (!presentUpload)
                return setError(std::string("SDL_CreateGPUTexture(present): ") + SDL_GetError());
            presentUploadWidth = frame.width;
            presentUploadHeight = frame.height;
        }

        const size_t bytes = static_cast<size_t>(frame.width) * frame.height * 4u;
        SDL_GPUTransferBufferCreateInfo transferInfo{};
        transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = static_cast<uint32_t>(bytes);
        SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(handle, &transferInfo);
        if (!upload)
            return setError(std::string("SDL_CreateGPUTransferBuffer(present): ") + SDL_GetError());
        void *mapped = SDL_MapGPUTransferBuffer(handle, upload, false);
        if (!mapped) {
            SDL_ReleaseGPUTransferBuffer(handle, upload);
            return setError(std::string("SDL_MapGPUTransferBuffer(present): ") + SDL_GetError());
        }
        std::memcpy(mapped, frame.pixels.data(), bytes);
        SDL_UnmapGPUTransferBuffer(handle, upload);

        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(handle);
        if (!commands) {
            SDL_ReleaseGPUTransferBuffer(handle, upload);
            return setError(std::string("SDL_AcquireGPUCommandBuffer(present upload): ") + SDL_GetError());
        }
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            SDL_CancelGPUCommandBuffer(commands);
            SDL_ReleaseGPUTransferBuffer(handle, upload);
            return setError(std::string("SDL_BeginGPUCopyPass(present): ") + SDL_GetError());
        }
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = upload;
        source.pixels_per_row = frame.width;
        source.rows_per_layer = frame.height;
        SDL_GPUTextureRegion destination{};
        destination.texture = presentUpload;
        destination.w = frame.width;
        destination.h = frame.height;
        destination.d = 1u;
        SDL_UploadToGPUTexture(copy, &source, &destination, false);
        SDL_EndGPUCopyPass(copy);
        const bool submitted = SDL_SubmitGPUCommandBuffer(commands);
        SDL_ReleaseGPUTransferBuffer(handle, upload);
        if (!submitted)
            return setError(std::string("SDL_SubmitGPUCommandBuffer(present upload): ") + SDL_GetError());

        return copyToPresentSource(presentUpload, frame.width, frame.height);
    }

    // Both composition stages run on the producer; window presentation only
    // reads the completed slot and never touches mutable GS state.
    struct PresentStage {
        bool haveFrame = false;
        bool gsActive = false;
        bool native = false;
        bool download = false;
        bool dualCircuit = false;
        GsPmodeState pmode{};
        GsDisplaySetup circuit1{}, circuit2{};
        uint32_t bgcolor = 0u;
        std::vector<uint8_t> crt1;
        std::vector<uint8_t> crt2;
        PresentationFrame frame{};
    };

    bool acquireGpuComposition(const GSPresentationRequest &request, const GsPmodeState &pmode,
                               const GsDisplaySetup &circuit1, const GsDisplaySetup &circuit2,
                               bool halfHeightSource, uint32_t factor, PresentStage &stage) {
        const char *disabled = std::getenv("DQ8_GFX_DISABLE_GPU_COMPOSE");
        const char *fromMemory = std::getenv("DQ8_GFX_PRESENT_FROM_MEMORY");
        if ((disabled && *disabled && std::strcmp(disabled, "0") != 0) ||
            (fromMemory && *fromMemory) || !gsIsColorFramePsm(circuit1.psm) ||
            !gsIsColorFramePsm(circuit2.psm))
            return false;
        GsSurface *surface1 = targets->findColorSurface(circuit1.fbp << 5u, circuit1.psm);
        GsSurface *surface2 = targets->findColorSurface(circuit2.fbp << 5u, circuit2.psm);
        const auto valid = [factor](const GsSurface *surface, const GsDisplaySetup &circuit) {
            return surface && !surface->undefined && surface->scale == factor &&
                   surface->needsUpload.empty() && surface->cpuPatches.empty() &&
                   !showsHeldPages(*surface, circuit.originX + circuit.width,
                                   circuit.originY + circuit.height);
        };
        // Mirror readCircuit's valid texture view without changing ownership or
        // importing CPU pixels. Pending transfers and aliases use its fallback.
        if (!valid(surface1, circuit1) || !valid(surface2, circuit2))
            return false;
        const uint32_t width = std::max(circuit1.width, circuit2.width) * factor;
        const uint32_t height = std::max(circuit1.height, circuit2.height) * factor;
        if (!ensurePresentSource(width, height))
            return false;
        GsDisplayUniforms uniforms{};
        uniforms.control[0] = factor;
        uniforms.control[1] = halfHeightSource;
        uniforms.control[2] = pmode.useFixedAlpha;
        uniforms.control[3] = pmode.blendWithBackground;
        const auto configure = [factor](uint32_t (&out)[4], const GsDisplaySetup &circuit) {
            out[0] = circuit.originX;
            out[1] = circuit.originY;
            out[2] = circuit.width * factor;
            out[3] = circuit.height * factor;
        };
        configure(uniforms.circuit1, circuit1);
        configure(uniforms.circuit2, circuit2);
        uniforms.format[0] = circuit1.psm;
        uniforms.format[1] = circuit2.psm;
        uniforms.format[2] = pmode.fixedAlpha;
        uniforms.format[3] = static_cast<uint32_t>(request.bgcolor);
        std::string error;
        if (!device.composeDisplay(surface1->texture, surface2->texture, presentSource,
                                   width, height, uniforms, preparingSlot->prepared, error)) {
            setError(std::move(error));
            return false;
        }
        PresentationFrame &frame = stage.frame;
        frame.width = width;
        frame.height = height;
        frame.displayFbp = frame.sourceFbp = circuit1.fbp;
        if (!window || gsScreenshotEnabled()) {
            // The display consumer can read its immutable slot after later GS
            // work has started, without observing either live display circuit.
            stage.download = true;
            frame.mode = GSPresentationMode::HostPixels;
            frame.rowPitchBytes = width * 4u;
        } else {
            frame.mode = GSPresentationMode::BackendNative;
            frame.rowPitchBytes = 0u;
            ++stats.nativePresents;
        }
        ++stats.gpuComposedPresents;
        stage.native = true;
        stage.haveFrame = true;
        return true;
    }

    void acquirePresentation(const GSPresentationRequest &request, PresentStage &stage) {
        PresentationFrame &frame = stage.frame;
        ++stats.presents;
        if (!flushDraws(true) || !device.valid())
            return;
        stage.gsActive = stats.drawCalls != previousPresentDraws ||
                         stats.transferBytes != previousPresentTransfers;
        previousPresentDraws = stats.drawCalls;
        previousPresentTransfers = stats.transferBytes;

        const GsPmodeState pmode = gsDecodePmode(request.pmode);
        const GsSmode2State smode2 = gsDecodeSmode2(request.smode2);
        const bool halfHeightSource = smode2.interlaced && smode2.frameMode;

        GsDisplaySetup circuit1 =
            gsDecodeDisplay(request.dispfb1, request.display1, pmode.enableCircuit1);
        const GsDisplaySetup circuit2 =
            gsDecodeDisplay(request.dispfb2, request.display2, pmode.enableCircuit2);
        // DQ8 shows the same buffer on both circuits a line apart and blends
        // them 50/50, which hid interlace flicker on a TV. On a progressive
        // display it only blurs, by a native line at every internal scale.
        // Reading both at one origin leaves the blend a no-op.
        if (removeLineBlend.load(std::memory_order_relaxed) && circuit1.valid && circuit2.valid &&
            circuit1.fbp == circuit2.fbp && circuit1.psm == circuit2.psm &&
            circuit1.fbw == circuit2.fbw && circuit1.originX == circuit2.originX &&
            (circuit1.originY == circuit2.originY + 1u || circuit2.originY == circuit1.originY + 1u))
            circuit1.originY = circuit2.originY;
        if (!circuit1.valid && !circuit2.valid)
            return;
        if (targets) {
            targets->setDisplayBases(
                circuit1.valid ? (circuit1.fbp << 5u) : UINT32_MAX,
                circuit2.valid ? (circuit2.fbp << 5u) : UINT32_MAX);
        }
        if (circuit1.valid && circuit2.valid)
            ++stats.secondaryDisplayCircuits;

        const uint32_t factor = std::max<uint32_t>(scale, 1u);
        frame.mode = GSPresentationMode::HostPixels;

        if (circuit1.valid && circuit2.valid &&
            acquireGpuComposition(request, pmode, circuit1, circuit2, halfHeightSource, factor, stage))
            return;

        // The path that makes owning the window worth it: when a single read
        // circuit is showing a buffer a render target still holds, the frame is
        // already on the GPU at full scale and goes straight to the swapchain.
        // No readback, no CPU compose, no upload.
        // Screenshots read the CPU-composed frame, which this path skips.
        if (window != nullptr && !gsScreenshotEnabled() && circuit1.valid != circuit2.valid) {
            const GsDisplaySetup &only = circuit1.valid ? circuit1 : circuit2;
            GsSurface *surface = targets->findColorSurface(only.fbp << 5u, only.psm);
            if (surface != nullptr && !surface->undefined && surface->scale == factor &&
                surface->needsUpload.empty() && surface->cpuPatches.empty() &&
                only.originX == 0u && only.originY == 0u &&
                !halfHeightSource && !showsHeldPages(*surface, only.width, only.height)) {
                frame.width = only.width * factor;
                frame.height = only.height * factor;
                frame.rowPitchBytes = 0u;
                frame.displayFbp = only.fbp;
                frame.sourceFbp = only.fbp;
                frame.mode = GSPresentationMode::BackendNative;
                ++stats.nativePresents;
                copyToPresentSource(surface->texture, surface->width * factor,
                                    surface->height * factor);
                stage.native = true;
                stage.haveFrame = true;
                return;
            }
        }

        if (circuit1.valid && circuit2.valid) {
            uint32_t fbp1 = 0u, fbp2 = 0u;
            bool preferred1 = false, preferred2 = false;
            // Neither circuit takes the preferred-source override when both are
            // live; it exists to rescue a single stale DISPFB.
            readCircuit(request, circuit1, halfHeightSource, false, factor, stage.crt1, fbp1, preferred1);
            readCircuit(request, circuit2, halfHeightSource, false, factor, stage.crt2, fbp2, preferred2);

            frame.width = std::max(circuit1.width, circuit2.width) * factor;
            frame.height = std::max(circuit1.height, circuit2.height) * factor;
            frame.rowPitchBytes = frame.width * 4u;
            frame.displayFbp = circuit1.fbp;
            frame.sourceFbp = fbp1;
        } else {
            const GsDisplaySetup &primary = circuit1.valid ? circuit1 : circuit2;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            readCircuit(request, primary, halfHeightSource, true, factor, frame.pixels,
                        sourceFbp, usedPreferred);
            frame.width = primary.width * factor;
            frame.height = primary.height * factor;
            frame.rowPitchBytes = frame.width * 4u;
            frame.displayFbp = primary.fbp;
            frame.sourceFbp = sourceFbp;
            frame.usedPreferred = usedPreferred;
        }

        stage.pmode = pmode;
        stage.circuit1 = circuit1;
        stage.circuit2 = circuit2;
        stage.bgcolor = request.bgcolor;
        stage.dualCircuit = circuit1.valid && circuit2.valid;
        stage.haveFrame = true;
    }

    void updatePerformanceTitle(bool gsActive) {
        static const bool enabled = [] {
            const char *value = std::getenv("DQ8_GFX_SHOW_FPS");
            return value && std::strcmp(value, "0") != 0;
        }();
        if (!enabled || !window)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (titleSampleStart == std::chrono::steady_clock::time_point{}) {
            titleSampleStart = now;
            titleCompletedStart = completedRenderCounter ? completedRenderCounter() : 0u;
            return;
        }
        ++titlePresents;
        titleActiveFrames += gsActive ? 1u : 0u;
        const double seconds = std::chrono::duration<double>(now - titleSampleStart).count();
        if (seconds < 2.0)
            return;
        char title[128];
        double renders = -1.0;
        if (completedRenderCounter) {
            const uint64_t completed = completedRenderCounter();
            renders = completed >= titleCompletedStart
                ? (completed - titleCompletedStart) / seconds : 0.0;
            std::snprintf(title, sizeof(title), "DQ8Recomp | %.1f render FPS | SDL GPU %.1f presents/s",
                          renders, titlePresents / seconds);
            titleCompletedStart = completed;
        } else {
            std::snprintf(title, sizeof(title), "DQ8Recomp | SDL GPU: %.1f presents/s (%.1f active/s)",
                          titlePresents / seconds, titleActiveFrames / seconds);
        }
        SDL_SetWindowTitle(window, title);
        if (renders >= 0.0) {
            std::fprintf(stderr, "[present] %.2f fps, %.2f GS-active/s, %.2f renders/s over %.3f s\n",
                         titlePresents / seconds, titleActiveFrames / seconds, renders, seconds);
        } else {
            std::fprintf(stderr, "[present] %.2f fps, %.2f GS-active/s over %.3f s\n",
                         titlePresents / seconds, titleActiveFrames / seconds, seconds);
        }
        titleSampleStart = now;
        titlePresents = titleActiveFrames = 0u;
    }

    void capturePresentedFrame(const PresentationSlot &slot, uint64_t tick) {
        static const char *path = std::getenv("DQ8_GFX_NATIVE_CAPTURE");
        static const bool series = std::getenv("DQ8_GFX_NATIVE_CAPTURE_SERIES") != nullptr;
        if (!path || !*path || (nativeCaptureAttempted && !series) || !slot.texture)
            return;
        const std::string trigger = std::string(path) + ".trigger";
        FILE *request = std::fopen(trigger.c_str(), "rb");
        if (!request)
            return;
        std::fclose(request);
        nativeCaptureAttempted = true;
        std::string output = path;
        if (series) {
            // Consume each request before readback so it cannot capture every frame.
            if (std::remove(trigger.c_str()) != 0)
                return;
            output += "." + std::to_string(++nativeCaptureNumber) + ".bmp";
        }

        // Read the leased snapshot that was actually displayed, after submission.
        // A one-shot request keeps readback stalls outside steady FPS measurements.
        std::vector<uint8_t> pixels;
        std::string error;
        if (device.downloadTexture(slot.texture, slot.width, slot.height, pixels, error)) {
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
                SDL_CreateSurfaceFrom(slot.width, slot.height, SDL_PIXELFORMAT_RGBA32,
                                      pixels.data(), slot.width * 4u), SDL_DestroySurface);
            if (surface && SDL_SaveBMP(surface.get(), output.c_str())) {
                std::fprintf(stderr, "[native-capture] %s %ux%u tick=%llu completed=%llu\n",
                             output.c_str(), slot.width, slot.height,
                             static_cast<unsigned long long>(tick),
                             static_cast<unsigned long long>(completedRenderCounter ? completedRenderCounter() : 0u));
                return;
            }
            error = SDL_GetError();
        }
        std::fprintf(stderr, "[native-capture] failed: %s\n", error.c_str());
    }

    void finishPresentation(PresentStage &stage) {
        PresentationFrame &frame = stage.frame;
        if (!stage.haveFrame || stage.native)
            return;

        if (stage.dualCircuit) {
            const GsPmodeState &pmode = stage.pmode;
            const GsDisplaySetup &circuit1 = stage.circuit1;
            const GsDisplaySetup &circuit2 = stage.circuit2;
            const uint32_t factor = std::max<uint32_t>(scale, 1u);

            // Background, then circuit 2, then circuit 1 blended over the top.
            const uint8_t background[3] = {static_cast<uint8_t>(stage.bgcolor),
                                           static_cast<uint8_t>(stage.bgcolor >> 8u),
                                           static_cast<uint8_t>(stage.bgcolor >> 16u)};
            frame.pixels.assign(static_cast<size_t>(frame.rowPitchBytes) * frame.height, 0u);
            for (uint32_t y = 0u; y < frame.height; ++y) {
                uint8_t *row = frame.pixels.data() + static_cast<size_t>(y) * frame.rowPitchBytes;
                for (uint32_t x = 0u; x < frame.width; ++x) {
                    row[x * 4u] = background[0];
                    row[x * 4u + 1u] = background[1];
                    row[x * 4u + 2u] = background[2];
                    row[x * 4u + 3u] = pmode.fixedAlpha;
                }
            }

            const uint32_t width2 = circuit2.width * factor;
            const uint32_t height2 = circuit2.height * factor;
            if (!pmode.blendWithBackground) {
                for (uint32_t y = 0u; y < std::min(height2, frame.height); ++y) {
                    std::memcpy(frame.pixels.data() + static_cast<size_t>(y) * frame.rowPitchBytes,
                                stage.crt2.data() + static_cast<size_t>(y) * width2 * 4u,
                                std::min(width2, frame.width) * 4u);
                }
            }

            const uint32_t width1 = circuit1.width * factor;
            const uint32_t height1 = circuit1.height * factor;
            for (uint32_t y = 0u; y < std::min(height1, frame.height); ++y) {
                const uint8_t *source = stage.crt1.data() + static_cast<size_t>(y) * width1 * 4u;
                uint8_t *destination = frame.pixels.data() +
                                       static_cast<size_t>(y) * frame.rowPitchBytes;
                for (uint32_t x = 0u; x < std::min(width1, frame.width); ++x) {
                    // MMOD picks ALP over circuit 1's own alpha; the doubling
                    // is the GS's /128 alpha convention again.
                    const uint32_t blendFactor =
                        pmode.useFixedAlpha
                            ? pmode.fixedAlpha
                            : std::min<uint32_t>(255u, static_cast<uint32_t>(source[x * 4u + 3u]) * 2u);
                    for (int channel = 0; channel < 3; ++channel) {
                        destination[x * 4u + channel] = blendCircuitChannel(
                            source[x * 4u + channel], destination[x * 4u + channel], blendFactor);
                    }
                    if (!pmode.alphaFromCircuit2)
                        destination[x * 4u + 3u] = source[x * 4u + 3u];
                }
            }
        }

        // The screen has no alpha channel; everything above needed it live.
        for (size_t offset = 3u; offset < frame.pixels.size(); offset += 4u)
            frame.pixels[offset] = 0xffu;

        // Composed on the CPU, but this backend still owns the window, so it
        // shows the frame itself rather than handing it back.
        if (window != nullptr) {
            ++stats.composedPresents;
            showHostPixels(frame);
            // Normally the pixels are dead once shown. While screenshots are on
            // the runtime wants them too, and it is this path -- not the native
            // one -- that it latches from.
            if (!gsScreenshotEnabled()) {
                frame.pixels.clear();
                frame.rowPitchBytes = 0u;
                frame.mode = GSPresentationMode::BackendNative;
            }
        }
    }

    bool pumpEvents() {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT ||
                event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                windowCloseRequested = true;
            if (overlay && overlay->handleEvent(event))
                continue;
            // Hotplug always reaches the pad; input only while the game has it.
            const bool hotplug = event.type == SDL_EVENT_GAMEPAD_ADDED ||
                                 event.type == SDL_EVENT_GAMEPAD_REMOVED;
            if (hotplug || !overlay || !overlay->capturesInput())
                pad.handleEvent(event);
        }
        const bool captured = overlay && overlay->capturesInput();
        if (overlayCaptured && !captured)
            pad.suppressHeld();
        overlayCaptured = captured;
        pad.poll(SDL_GetKeyboardState(nullptr), SDL_GetKeyboardFocus() == window && !captured);
        // Only once the game has stopped presenting: between its own frames a
        // refresh would double the presents and could hold the next one up.
        const auto now = std::chrono::steady_clock::now();
        if (overlay && overlay->wantsFrames() && now - lastGameFrame >= std::chrono::milliseconds(50) &&
            now - lastShown >= std::chrono::milliseconds(15))
            refreshWindow();
        return !windowCloseRequested;
    }

    bool createDummyTexture() {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = 1u;
        info.height = 1u;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        dummyTexture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!dummyTexture)
            return setError(std::string("SDL_CreateGPUTexture(placeholder): ") + SDL_GetError());
        return true;
    }
};

SdlGpuBackend::SdlGpuBackend() : m_impl(std::make_unique<Impl>()) {}

SdlGpuBackend::~SdlGpuBackend() {
    if (resolveTraceEnabled()) {
        // Totals for runs that never reach a stats interval, such as a replay.
        std::fprintf(stderr,
                     "[gfx-submit] total submits=%llu ring-waits=%llu ring-busy=%llu ring-wait=%.1fms submit-call=%.1fms\n",
                     static_cast<unsigned long long>(m_impl->gpuSubmits),
                     static_cast<unsigned long long>(m_impl->submitRingWaits),
                     static_cast<unsigned long long>(m_impl->submitRingBlocked),
                     static_cast<double>(m_impl->submitRingWaitNanos) / 1e6,
                     static_cast<double>(m_impl->submitCallNanos) / 1e6);
        std::fprintf(stderr,
                     "[gfx-hd] total font=%llu (%.2fms) hud=%llu (%.2fms) pack-key=%llu (%.2fms)\n",
                     static_cast<unsigned long long>(m_impl->hdFontReadCalls),
                     static_cast<double>(m_impl->hdFontReadNanos) / 1e6,
                     static_cast<unsigned long long>(m_impl->hdHudReadCalls),
                     static_cast<double>(m_impl->hdHudReadNanos) / 1e6,
                     static_cast<unsigned long long>(m_impl->hdPackKeyCalls),
                     static_cast<double>(m_impl->hdPackKeyNanos) / 1e6);
        std::fprintf(stderr,
                     "[gfx-hdkey] total shortcuts=%llu provisional=%llu precheck=%llu local-copy=%llu checks=%llu mismatches=%llu\n",
                     static_cast<unsigned long long>(m_impl->stats.hdTextureKeyShortcuts),
                     static_cast<unsigned long long>(m_impl->stats.hdTextureKeyProvisionalReads),
                     static_cast<unsigned long long>(m_impl->stats.hdTextureKeyPrecheckReads),
                     static_cast<unsigned long long>(m_impl->stats.hdTextureKeyLocalCopyReads),
                     static_cast<unsigned long long>(m_impl->stats.hdTextureKeyChecks),
                     static_cast<unsigned long long>(m_impl->stats.hdTextureKeyCheckMismatches));
    }
    CancelPreparedPresentations();
    if (m_impl->device.valid()) {
        m_impl->resetStagedState();
        m_impl->retireAllSubmitFences();
        // Frees the enhancer's GPU objects while the device still exists.
        m_impl->releaseHdVideoGpu();
        if (m_impl->videoEnhancer)
            m_impl->videoEnhancer->release();
        if (m_impl->scaleFx)
            m_impl->scaleFx->release();
        m_impl->crt.release();
        if (m_impl->hdFont)
            m_impl->hdFont->release();
        if (m_impl->hdHud)
            m_impl->hdHud->release();
        if (m_impl->hdIcons)
            m_impl->hdIcons->release();
        m_impl->releaseHdTexturePack();
        for (auto &slot : m_impl->presentationPool->slots) {
            for (auto *fence : {slot.prepared, slot.displayed}) {
                if (!fence) continue;
                SDL_WaitForGPUFences(m_impl->device.handle(), true, &fence, 1);
                SDL_ReleaseGPUFence(m_impl->device.handle(), fence);
            }
            if (slot.texture) SDL_ReleaseGPUTexture(m_impl->device.handle(), slot.texture);
            slot.texture = nullptr;
            slot.prepared = slot.displayed = nullptr;
        }
        m_impl->textures.reset();
        m_impl->targets.reset();
        if (m_impl->vertexBuffer)
            SDL_ReleaseGPUBuffer(m_impl->device.handle(), m_impl->vertexBuffer);
        if (m_impl->vertexUpload)
            SDL_ReleaseGPUTransferBuffer(m_impl->device.handle(), m_impl->vertexUpload);
        if (m_impl->feedbackUpload)
            SDL_ReleaseGPUTransferBuffer(m_impl->device.handle(), m_impl->feedbackUpload);
        if (m_impl->dummyTexture)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->dummyTexture);
        for (const auto &feedback : m_impl->feedbackTextures)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), feedback.texture);
        if (m_impl->presentUpload)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->presentUpload);
        for (auto *scratch : {&m_impl->sharpTexture, &m_impl->resampleTexture, &m_impl->borderTexture, &m_impl->compositeTexture, &m_impl->captureTexture, &m_impl->pictureTexture, &m_impl->crtTexture})
            m_impl->releaseScratch(*scratch);
        if (m_impl->cpuLocalSource)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->cpuLocalSource);
        if (m_impl->cpuLocalUpload)
            SDL_ReleaseGPUTransferBuffer(m_impl->device.handle(), m_impl->cpuLocalUpload);
        if (m_impl->ct16TailCt32)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->ct16TailCt32);
        if (m_impl->ct16TailCt16)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->ct16TailCt16);
        if (m_impl->window) {
            SDL_ReleaseWindowFromGPUDevice(m_impl->device.handle(), m_impl->window);
            SDL_DestroyWindow(m_impl->window);
            m_impl->window = nullptr;
        }
    }
    m_impl->device.destroy();
}

void SdlGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize) {
    std::lock_guard lock(m_impl->mutex);
    // Queued draws may sample the HD texture pack's textures, which are released below.
    if (m_impl->hdTexPack && !m_impl->batches.empty())
        m_impl->flushDraws();
    if (m_impl->device.valid())
        m_impl->retireAllSubmitFences();
    if (m_impl->scaleFx)
        m_impl->scaleFx->release();
    if (m_impl->videoEnhancer)
        m_impl->videoEnhancer->release();
    m_impl->videoSource = nullptr;
    m_impl->videoGeneration = 0u;
    m_impl->videoLastQuality = SdlGpuVideoQuality::Off;
    m_impl->scaleFxRendersThisFrame = 0u;
    if (m_impl->hdFont)
        m_impl->hdFont->release();
    m_impl->hdFontBuildsThisFrame = 0u;
    m_impl->hdFontDeferredSerials.clear();
    if (m_impl->hdHud)
        m_impl->hdHud->release();
    if (m_impl->hdIcons)
        m_impl->hdIcons->release();
    m_impl->hdHudBuildsThisFrame = 0u;
    m_impl->hdHudDeferredSerials.clear();
    m_impl->releaseHdTexturePack();
    m_impl->vram.attach(vram, vramSize);
    m_impl->transferCommand = {};
    m_impl->patchingHostWrite = false;
    m_impl->coveredTransferOpen = false;
    m_impl->indexedPatchTransferOpen = false;
    m_impl->indexedPatchCompletedBands = 0u;
    m_impl->transfer = std::make_unique<GsTransferEngine>(m_impl->vram);
    m_impl->videoDetector.reset();
    m_impl->releaseHdVideoGpu();
    m_impl->transfer->setResolveHook([impl = m_impl.get()](const GsPageSet &pages) {
        impl->settleFor(pages);
    });
    m_impl->transfer->setInvalidateHook([impl = m_impl.get()](const GsPageSet &pages) {
        impl->invalidatePages(pages);
    });
    if (!m_impl->targets)
        m_impl->targets = std::make_unique<GsTargetCache>(m_impl->device, m_impl->vram);
    if (!m_impl->textures) {
        m_impl->textures = std::make_unique<GsTextureCache>(m_impl->device, m_impl->vram,
                                                            *m_impl->targets);
    }
    const bool timed = statsInterval() != 0u;
    m_impl->targets->setScale(m_impl->scale);
    m_impl->targets->setTimingEnabled(timed);
    m_impl->targets->setBeforeStandaloneSubmit([impl = m_impl.get()](std::string &error) {
        if (!impl->submitStagedCommands()) {
            error = impl->lastError;
            return false;
        }
        return true;
    });
    m_impl->targets->reset();
    m_impl->textures->setDeferredUploads(true);
    m_impl->textures->setTimingEnabled(timed);
    m_impl->targets->setBeforeGrow([impl = m_impl.get()](std::string &error) {
        if (!impl->flushDraws()) {
            error = impl->lastError;
            return false;
        }
        return true;
    });
    m_impl->textures->setBeforeStandaloneSubmit([impl = m_impl.get()](std::string &error) {
        if (!impl->submitStagedCommands()) {
            error = impl->lastError;
            return false;
        }
        return true;
    });
    m_impl->textures->setActiveCommandProvider([impl = m_impl.get()](std::string &error) -> SDL_GPUCommandBuffer * {
        SDL_GPUCommandBuffer *commands = impl->ensureStagedCommands(error);
        if (commands)
            ++impl->stagedUploadCycles;
        return commands;
    });
    m_impl->textures->reset();
}

void SdlGpuBackend::Reset() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->resetStagedState();
    m_impl->retireAllSubmitFences();
    m_impl->clearBatches();
    m_impl->vertices.clear();
    m_impl->edgeStripQuads.clear();
    m_impl->localCopyCache.clear();
    m_impl->transferCommand = {};
    m_impl->patchingHostWrite = false;
    m_impl->coveredTransferOpen = false;
    m_impl->indexedPatchTransferOpen = false;
    m_impl->indexedPatchCompletedBands = 0u;
    // The staged passes of the enhancer may have just been cancelled.
    m_impl->videoDetector.reset();
    m_impl->releaseHdVideoGpu();
    if (m_impl->videoEnhancer)
        m_impl->videoEnhancer->release();
    if (m_impl->scaleFx)
        m_impl->scaleFx->release();
    if (m_impl->videoEnhancer)
        m_impl->videoEnhancer->release();
    m_impl->videoSource = nullptr;
    m_impl->videoGeneration = 0u;
    m_impl->videoLastQuality = SdlGpuVideoQuality::Off;
    m_impl->scaleFxRendersThisFrame = 0u;
    if (m_impl->hdFont)
        m_impl->hdFont->release();
    m_impl->hdFontBuildsThisFrame = 0u;
    m_impl->hdFontDeferredSerials.clear();
    if (m_impl->hdHud)
        m_impl->hdHud->release();
    if (m_impl->hdIcons)
        m_impl->hdIcons->release();
    m_impl->hdHudBuildsThisFrame = 0u;
    m_impl->hdHudDeferredSerials.clear();
    if (m_impl->hdTexPack && !m_impl->batches.empty())
        m_impl->flushDraws();
    m_impl->releaseHdTexturePack();
    if (m_impl->transfer)
        m_impl->transfer->reset();
    if (m_impl->textures)
        m_impl->textures->reset();
    if (m_impl->targets)
        m_impl->targets->reset();
}

void SdlGpuBackend::Submit(const GSPrimitiveBatch &batch) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->submit(batch);
}

void SdlGpuBackend::SubmitMany(const GSPrimitiveBatch *const *batches, size_t count) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ScopedTimer timer(m_impl->backendNanos);
    for (size_t i = 0; i < count; ++i)
        m_impl->submit(*batches[i]);
}

void SdlGpuBackend::BeginTransfer(const GSTransferCommand &command) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->lastSubmitValid = false;
    if (!m_impl->transfer)
        return;
    Impl::ScopedTimer timer(m_impl->backendNanos);
    Impl::ScopedTimer xferTimer(m_impl->transferNanos);
    ++m_impl->stats.transfersBegun;
    m_impl->videoDetector.noteTransfer(command);
    m_impl->noteTransferInterrupted();
    m_impl->transferPagesValid = false;
    m_impl->transferCoveredValid = false;
    m_impl->indexedPatchTransferOpen = false;
    m_impl->indexedPatchCompletedBands = 0u;
    m_impl->indexedPatchAbandoned = false;
    m_impl->hostUploadOpen = false;
    if (command.direction == 2u) {
        if (!m_impl->flushDraws()) return;
        bool localCopied = false;
        {
            Impl::ScopedTimer localTimer(m_impl->gpuLocalNanos);
            localCopied = m_impl->gpuLocalCopy(command);
        }
        if (localCopied) {
            ++m_impl->gpuLocalCalls;
            m_impl->transferCommand = command;
            return;
        }
    }
    if (command.direction == 0u || command.direction == 2u) {
        m_impl->transferPages.reset();
        gsMarkPages(m_impl->transferPages, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                    command.bitbltbuf.dpsm,
                    command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        m_impl->transferPagesValid = true;
        if (command.direction == 0u && !m_impl->batches.empty() &&
            ((m_impl->pendingSurfacePages | m_impl->pendingReadPages) & m_impl->transferPages).any()) {
            ++m_impl->stats.transferFlushes;
            if (!m_impl->flushDraws()) return;
        }
        const bool patchable =
            command.direction == 0u &&
            (command.bitbltbuf.dpsm == GS_PSM_CT32 || isBlockAlignedIndexedTransfer(command));
        if (!patchable || !m_impl->targets->canPatchHostWrite(m_impl->transferPages)) {
            m_impl->transferCoveredPages.reset();
            gsMarkCoveredPages(m_impl->transferCoveredPages, command.bitbltbuf.dbp,
                               std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                               command.bitbltbuf.dpsm, command.trxreg.rrw, command.trxreg.rrh,
                               command.trxpos.dsax, command.trxpos.dsay);
            m_impl->transferCoveredValid = true;
            if (!m_impl->settleFor(m_impl->transferPages, true, m_impl->transferCoveredPages)) return;
            m_impl->coveredTransferOpen = command.direction == 0u && m_impl->transferCoveredPages.any();
        }
    }
    m_impl->transferCommand = command;
    m_impl->transfer->begin(command);
}

void SdlGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->lastSubmitValid = false;
    m_impl->lastSubmitDeferredDirty.clear();
    Impl::ScopedTimer timer(m_impl->backendNanos);
    Impl::ScopedTimer xferTimer(m_impl->transferNanos);
    m_impl->stats.transferBytes += sizeBytes;
    if (!m_impl->transfer) return;
    const auto before = m_impl->transfer->snapshot();
    const auto &command = m_impl->transferCommand;
    const bool isCt32Patch = (command.bitbltbuf.dpsm == GS_PSM_CT32);
    const bool isIndexedPatch = isBlockAlignedIndexedTransfer(command);
    GsPageSet localPages;
    const GsPageSet *pagesPtr = nullptr;
    if (before.direction == 0u && before.totalPixels != 0u && data && sizeBytes != 0u) {
        if (m_impl->transferPagesValid) {
            pagesPtr = &m_impl->transferPages;
        } else {
            gsMarkPages(localPages, command.bitbltbuf.dbp,
                        std::max<uint32_t>(command.bitbltbuf.dbw, 1u), command.bitbltbuf.dpsm,
                        command.trxreg.rrw, command.trxreg.rrh,
                        command.trxpos.dsax, command.trxpos.dsay);
            pagesPtr = &localPages;
        }
        // Draws can occur between IMAGE fragments, so recheck ownership at
        // each payload before any CPU bytes change.
        if (!m_impl->batches.empty() &&
            ((m_impl->pendingSurfacePages | m_impl->pendingReadPages) & *pagesPtr).any() &&
            !m_impl->flushDraws())
            return;
        m_impl->patchingHostWrite =
            (isCt32Patch || (isIndexedPatch && !m_impl->indexedPatchAbandoned)) &&
            m_impl->targets->canPatchHostWrite(*pagesPtr);
        if (!m_impl->patchingHostWrite) {
            m_impl->indexedPatchTransferOpen = false;
            if (!m_impl->transferCoveredValid) {
                m_impl->transferCoveredPages.reset();
                gsMarkCoveredPages(m_impl->transferCoveredPages, command.bitbltbuf.dbp,
                                   std::max<uint32_t>(command.bitbltbuf.dbw, 1u), command.bitbltbuf.dpsm,
                                   command.trxreg.rrw, command.trxreg.rrh,
                                   command.trxpos.dsax, command.trxpos.dsay);
                m_impl->transferCoveredValid = true;
            }
            if (!m_impl->settleFor(*pagesPtr, true, m_impl->transferCoveredPages)) return;
            m_impl->coveredTransferOpen = m_impl->coveredTransferOpen || m_impl->transferCoveredPages.any();
        }
    }
    m_impl->ct24Uploading = m_impl->transferCoveredValid && command.direction == 0u &&
                            command.bitbltbuf.dpsm == GS_PSM_CT24;
    m_impl->transfer->upload(data, sizeBytes);
    m_impl->ct24Uploading = false;
    if (m_impl->coveredTransferOpen) {
        const auto state = m_impl->transfer->snapshot();
        m_impl->coveredTransferOpen = state.direction == 0u && state.copiedPixels < state.totalPixels;
    }
    if (m_impl->patchingHostWrite && pagesPtr != nullptr) {
        const auto after = m_impl->transfer->snapshot();
        if (isCt32Patch) {
            if (after.copiedPixels > before.copiedPixels)
                m_impl->targets->patchHostWrite(*pagesPtr, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                    command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw,
                    before.copiedPixels, after.copiedPixels);
        } else if (isIndexedPatch && !m_impl->indexedPatchAbandoned) {
            const uint32_t rrw = command.trxreg.rrw;
            const uint32_t completedRows =
                (after.direction != 0u || after.copiedPixels >= before.totalPixels)
                    ? command.trxreg.rrh
                    : (rrw != 0u ? after.copiedPixels / rrw : 0u);
            const uint32_t completedBands = completedRows / 16u;
            if (completedBands > m_impl->indexedPatchCompletedBands) {
                const uint32_t bandStartY = command.trxpos.dsay + m_impl->indexedPatchCompletedBands * 16u;
                const uint32_t bandHeight = (completedBands - m_impl->indexedPatchCompletedBands) * 16u;
                m_impl->targets->patchHostWriteIndexed(
                    *pagesPtr, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                    command.bitbltbuf.dpsm, command.trxpos.dsax, bandStartY, rrw, bandHeight);
                m_impl->indexedPatchCompletedBands = completedBands;
            }
        }
        m_impl->patchingHostWrite = false;
    }
    if (pagesPtr != nullptr) {
        const auto state = m_impl->transfer->snapshot();
        m_impl->hostUploadOpen = state.direction == 0u && state.copiedPixels < state.totalPixels;
        m_impl->indexedPatchTransferOpen =
            isIndexedPatch && !m_impl->indexedPatchAbandoned && m_impl->hostUploadOpen;
    }
}

void SdlGpuBackend::Flush() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->flushDraws(true);
}

void SdlGpuBackend::TextureFlush() {
    // The texture cache is keyed on local-memory ranges and invalidated by the
    // transfers that write them, so an explicit TEXFLUSH has nothing to do.
}

void SdlGpuBackend::Sync(GSSyncReason reason) {
    std::lock_guard lock(m_impl->mutex);
    switch (reason) {
    case GSSyncReason::LocalToHost:
    case GSSyncReason::DebugReadback:
    case GSSyncReason::Reset:
        m_impl->settleAll();
        break;
    case GSSyncReason::Finish:
    case GSSyncReason::Presentation:
    default:
        m_impl->flushDraws(true);
        break;
    }
}

PresentationFrame SdlGpuBackend::Present(const GSPresentationRequest &request) {
    return DisplayPreparedPresentation(PreparePresentation(request));
}

GSPresentationTicket SdlGpuBackend::PreparePresentation(const GSPresentationRequest &request) {
    auto prepared = m_impl->leasePresentation();
    prepared->sourceVsyncTick = request.vsyncTick;
    auto &slot = prepared->pool->slots[prepared->slot];
    Impl::PresentStage stage;
    {
        std::lock_guard lock(m_impl->mutex);
        Impl::ScopedTimer timer(m_impl->backendNanos);
        {
            Impl::ScopedTimer retireTimer(m_impl->presentRetireNanos);
            m_impl->retirePresentationFences(slot);
        }
        m_impl->preparingSlot = &slot;
        struct ClearPreparingSlot {
            Impl &impl;
            ~ClearPreparingSlot() { impl.preparingSlot = nullptr; }
        } clearPreparingSlot{*m_impl};
        m_impl->presentSource = slot.texture;
        m_impl->presentSourceWidth = slot.width;
        m_impl->presentSourceHeight = slot.height;
        m_impl->reportStats();
        m_impl->scaleFxRendersThisFrame = 0u;
        m_impl->hdFontBuildsThisFrame = 0u;
        m_impl->hdFontDeferredSerials.clear();
        m_impl->hdHudBuildsThisFrame = 0u;
        m_impl->hdHudDeferredSerials.clear();
        m_impl->hdTexReadsThisFrame = 0u;
        // Both requests are taken here, so a refresh that comes with a reload does not wait for the
        // next frame. A reload drops the pack, which makes a refresh needless.
        const bool hdTexReload = m_impl->hdTexFullReloadRequested.exchange(false, std::memory_order_relaxed);
        const bool hdTexRefresh = m_impl->hdTexRefreshRequested.exchange(false, std::memory_order_relaxed);
        if (hdTexReload)
            m_impl->dropHdTexturePack();
        else if (hdTexRefresh)
            m_impl->refreshHdTexturePack();
        if (m_impl->hdTexPack)
            m_impl->hdTexPack->beginFrame();
        m_impl->lastError.clear();
        m_impl->applyRequestedScale();
        m_impl->applyRequestedButtonIcons();
        // Every composition path below sizes the frame at this scale (acquirePresentation).
        slot.scale = std::max<uint32_t>(m_impl->scale, 1u);
        {
            Impl::ScopedTimer composeTimer(m_impl->presentComposeNanos);
            m_impl->acquirePresentation(request, stage);
            m_impl->finishPresentation(stage);
        }
        if (!m_impl->lastError.empty())
            throw std::runtime_error(m_impl->lastError);
    }
    prepared->haveFrame = stage.haveFrame;
    prepared->gsActive = stage.gsActive;
    prepared->download = stage.download;
    prepared->frame = std::move(stage.frame);
    return prepared;
}

PresentationFrame SdlGpuBackend::DisplayPreparedPresentation(const GSPresentationTicket &ticket) {
    const auto *prepared = dynamic_cast<const Impl::PreparedFrame *>(ticket.get());
    if (!prepared || prepared->pool != m_impl->presentationPool)
        throw std::invalid_argument("SDL GPU presentation ticket belongs to another backend");
    Impl::DisplayTimer timer(m_impl->displayNanos);
    {
        std::lock_guard lock(prepared->pool->mutex);
        if (prepared->pool->closing)
            throw std::runtime_error("SDL GPU presentation cancelled");
    }
    auto &slot = prepared->pool->slots[prepared->slot];
    if (prepared->haveFrame && m_impl->window != nullptr) {
        std::string error;
        if (!m_impl->showInWindow(&slot, error, true))
            throw std::runtime_error(error);
        m_impl->displayedFrames.fetch_add(1u, std::memory_order_relaxed);
        m_impl->lastDisplayedSlot = prepared->slot;
        m_impl->lastGameFrame = m_impl->lastShown;
        m_impl->updatePerformanceTitle(prepared->gsActive);
    }
    PresentationFrame frame = prepared->frame;
    if (prepared->download) {
        std::string error;
        if (!m_impl->device.downloadTexture(slot.texture, slot.width, slot.height, frame.pixels, error))
            throw std::runtime_error(error);
    }
    if (prepared->haveFrame)
        m_impl->capturePresentedFrame(slot, prepared->sourceVsyncTick);
    return frame;
}

void SdlGpuBackend::CancelPreparedPresentations() noexcept {
    std::lock_guard lock(m_impl->presentationPool->mutex);
    m_impl->presentationPool->closing = true;
    m_impl->presentationPool->available.notify_all();
}

bool SdlGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->lastSubmitValid = false;
    if (!m_impl->device.valid() || !gsIsColorFramePsm(context.frame.psm) || context.frame.fbw == 0u)
        return false;
    if (!m_impl->flushDraws(true))
        return false;

    const uint32_t psm = context.frame.psm & 0x3fu;
    const uint32_t x0 = context.scissor.x0;
    const uint32_t y0 = context.scissor.y0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    if ((context.fba & 1ull) != 0ull && psm != GS_PSM_CT24)
        rgba |= 0x80000000u;

    // The GPU clear replaces every pixel and channel of the surface, so it only stands
    // in for a CT32 clear that does the same.
    if (psm == GS_PSM_CT32 && context.frame.fbmsk == 0u && x0 == 0u && y0 == 0u) {
        std::string error;
        GsSurface *surface = m_impl->targets->acquire(context.frame.fbp << 5u, context.frame.fbw,
                                                      context.frame.psm, false, x1 + 1u, y1 + 1u, error);
        if (!surface) {
            m_impl->setError(std::move(error));
            return false;
        }
        if (x1 + 1u >= surface->width && y1 + 1u >= surface->height) {
            if (!m_impl->targets->prepareColorView(*surface, error)) {
                m_impl->setError(std::move(error));
                return false;
            }
            return m_impl->clearSurface(*surface,
                                        static_cast<float>(rgba & 0xffu) / 255.0f,
                                        static_cast<float>((rgba >> 8u) & 0xffu) / 255.0f,
                                        static_cast<float>((rgba >> 16u) & 0xffu) / 255.0f,
                                        static_cast<float>((rgba >> 24u) & 0xffu) / 255.0f);
        }
    }

    // Anything narrower goes to local memory over the same inclusive scissor rectangle
    // and FBMSK the CPU backend uses. Pages the GPU owns are brought back first; the
    // surface is then rebuilt on use. CT24 keeps its high byte: only colour is written.
    const uint32_t base = context.frame.fbp << 5u;
    const uint32_t bw = context.frame.fbw;
    GsPageSet pages;
    gsMarkPages(pages, base, bw, psm, x1 - x0 + 1u, y1 - y0 + 1u, x0, y0);
    if (!m_impl->settleFor(pages, true))
        return false;
    uint32_t colour = rgba;
    uint32_t mask = context.frame.fbmsk;
    if (psm == GS_PSM_CT24) {
        colour &= 0x00ffffffu;
        mask &= 0x00ffffffu;
    } else if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) {
        colour = ((rgba >> 3u) & 0x1fu) | (((rgba >> 11u) & 0x1fu) << 5u) |
                 (((rgba >> 19u) & 0x1fu) << 10u) | ((rgba >> 24u) >= 0x40u ? 0x8000u : 0u);
        mask &= 0xffffu;
    }
    for (uint32_t y = y0; y <= y1; ++y) {
        for (uint32_t x = x0; x <= x1; ++x) {
            uint32_t pixel = colour;
            if (mask != 0u) {
                const uint32_t old = m_impl->vram.read(psm, base, bw, x, y);
                pixel = (pixel & ~mask) | (old & mask);
            }
            m_impl->vram.write(psm, base, bw, x, y, pixel);
        }
    }
    m_impl->invalidatePages(pages);
    return true;
}

uint32_t SdlGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->transfer)
        return 0u;
    return m_impl->transfer->consumeLocalToHost(dst, maxBytes);
}

uint32_t SdlGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw,
                                 uint32_t x, uint32_t y) const {
    std::lock_guard lock(m_impl->mutex);
    GsPageSet pages;
    gsMarkPages(pages, base, bw, psm, x + 1u, y + 1u);
    m_impl->settleFor(pages);
    return m_impl->vram.read(psm, base, bw, x, y);
}

void SdlGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw,
                              uint32_t x, uint32_t y, uint32_t value) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->lastSubmitValid = false;
    GsPageSet pages;
    gsMarkPages(pages, base, bw, psm, x + 1u, y + 1u);
    m_impl->settleFor(pages, true);
    m_impl->vram.write(psm, base, bw, x, y, value);
    m_impl->invalidatePages(pages);
}

void SdlGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const {
    std::lock_guard lock(m_impl->mutex);
    m_impl->settleAll();
    out.assign(m_impl->vram.data(), m_impl->vram.data() + m_impl->vram.size());
}

GSTransferSnapshot SdlGpuBackend::GetTransferSnapshot() const {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->transfer)
        return {};
    return m_impl->transfer->snapshot();
}

void SdlGpuBackend::setCompletedRenderCounter(CompletedRenderCounter counter) {
    m_impl->completedRenderCounter = counter;
    m_impl->titleSampleStart = {};
    m_impl->titlePresents = m_impl->titleActiveFrames = 0u;
}

void SdlGpuBackend::setResolutionScale(uint32_t scale) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->lastSubmitValid = false;
    m_impl->flushDraws(true);
    std::string error;
    if (m_impl->targets) {
        m_impl->targets->resolveAll(error);
        m_impl->targets->setScale(scale);
        m_impl->scale = m_impl->targets->scale();
    } else {
        m_impl->scale = std::clamp<uint32_t>(scale, 1u, 8u);
    }
    m_impl->activeScale.store(m_impl->scale, std::memory_order_release);
}

uint32_t SdlGpuBackend::resolutionScale() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->scale;
}

void SdlGpuBackend::requestResolutionScale(uint32_t scale) {
    m_impl->requestedScale.store(std::clamp<uint32_t>(scale, 1u, 8u), std::memory_order_release);
}

uint32_t SdlGpuBackend::activeResolutionScale() const {
    return m_impl->activeScale.load(std::memory_order_acquire);
}

void SdlGpuBackend::requestButtonIcons(GsButtonIcons style) {
    m_impl->requestedButtonIcons.store(static_cast<uint32_t>(style) + 1u, std::memory_order_release);
}

void SdlGpuBackend::setHdFontAnyAtlasForTests(bool any) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->hdFont)
        m_impl->hdFont = std::make_unique<SdlGpuHdFont>(m_impl->device);
    m_impl->hdFont->setAnyAtlasForTests(any);
}

void SdlGpuBackend::setHdFontFontsForTests(std::vector<uint8_t> primary, std::vector<uint8_t> symbols) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->hdFont)
        m_impl->hdFont = std::make_unique<SdlGpuHdFont>(m_impl->device);
    m_impl->hdFont->setFontsForTests(std::move(primary), std::move(symbols));
}

void SdlGpuBackend::setHdHudAnyAtlasForTests(bool any, HdHudSet set) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->hdHud)
        m_impl->hdHud = std::make_unique<SdlGpuHdHud>(m_impl->device);
    m_impl->hdHud->setAnyAtlasForTests(any, set);
}

void SdlGpuBackend::setHdHudFontForTests(std::vector<uint8_t> bytes) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->hdHud)
        m_impl->hdHud = std::make_unique<SdlGpuHdHud>(m_impl->device);
    m_impl->hdHud->setFontForTests(std::move(bytes));
}

void SdlGpuBackend::setButtonIconsAnyAtlasForTests(bool any) {
    std::lock_guard lock(m_impl->mutex);
    if (m_impl->textures)
        m_impl->textures->setButtonIconsAnyAtlasForTests(any);
}

void SdlGpuBackend::setGameWidescreenQuery(GameWidescreenQuery query) {
    m_impl->widescreenQuery = query;
}

int SdlGpuBackend::gameWidescreen() const {
    return m_impl->gameWidescreen();
}

void SdlGpuBackend::setOverlay(SdlGpuOverlay *overlay) {
    m_impl->overlay = overlay;
    m_impl->overlayCaptured = false;
}

void SdlGpuBackend::setDisplayOptions(const SdlGpuDisplayOptions &options) {
    m_impl->displayOptions = options;
    m_impl->removeLineBlend.store(options.removeLineBlend, std::memory_order_relaxed);
    m_impl->smooth2d.store(options.smooth2d, std::memory_order_relaxed);
    m_impl->anisotropy.store(options.anisotropy, std::memory_order_relaxed);
    m_impl->videoQuality.store(options.videoQuality, std::memory_order_relaxed);
    m_impl->hdMovies.store(options.hdMovies, std::memory_order_relaxed);
    m_impl->hdFontEnabled.store(options.hdFont, std::memory_order_relaxed);
    // Turning the option on asks for a regions file that failed to load to be read again (see
    // ensureHdTexPack).
    const bool hdTexturesWereOn =
        m_impl->hdTexturesEnabled.exchange(options.hdTextures, std::memory_order_relaxed);
    if (options.hdTextures && !hdTexturesWereOn)
        m_impl->hdTexReloadRequested.store(true, std::memory_order_relaxed);
}

void SdlGpuBackend::setHdTexturePackFolder(const std::string &folder) {
    std::lock_guard lock(m_impl->mutex);
    if (m_impl->hdTexFolder == folder)
        return;
    m_impl->dropHdTexturePack();
    m_impl->hdTexFolder = folder;
}

void SdlGpuBackend::setHdTextureCaptureFolder(const std::string &folder) {
    std::lock_guard lock(m_impl->mutex);
    if (m_impl->hdTexCaptureFolder == folder)
        return;
    m_impl->dropHdTexturePack();
    m_impl->hdTexCaptureFolder = folder;
}

void SdlGpuBackend::setHdTextureSynchronous(bool synchronous) {
    std::lock_guard lock(m_impl->mutex);
    if (m_impl->hdTexSynchronous == synchronous)
        return;
    m_impl->dropHdTexturePack();
    m_impl->hdTexSynchronous = synchronous;
}

void SdlGpuBackend::requestHdTexturePackRefresh() {
    m_impl->hdTexRefreshRequested.store(true, std::memory_order_relaxed);
}

void SdlGpuBackend::requestHdTexturePackReload() {
    m_impl->hdTexFullReloadRequested.store(true, std::memory_order_relaxed);
    m_impl->hdTexReloadRequests.fetch_add(1, std::memory_order_relaxed);
}

uint64_t SdlGpuBackend::hdTextureReloadRequestsForTests() const {
    return m_impl->hdTexReloadRequests.load(std::memory_order_relaxed);
}

void SdlGpuBackend::setHdTextureLimitsForTests(uint64_t decodeBytes, uint64_t uploadBytesPerFrame,
                                               uint64_t cacheBytes) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->hdTexLimits = SdlGpuTexturePackLimits{decodeBytes, uploadBytesPerFrame, cacheBytes};
    if (m_impl->hdTexPack)
        m_impl->hdTexPack->setLimits(m_impl->hdTexLimits);
}

void SdlGpuBackend::setHdTextureLoaderPausedForTests(bool paused) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->hdTexLoaderPaused = paused;
    if (m_impl->hdTexPack)
        m_impl->hdTexPack->setLoaderPaused(paused);
}

void SdlGpuBackend::waitHdTextureLoaderForTests() {
    std::lock_guard lock(m_impl->mutex);
    if (m_impl->hdTexPack)
        m_impl->hdTexPack->waitForLoader();
}

void SdlGpuBackend::submitHdVideoFrame(const uint8_t *rgba, uint32_t width, uint32_t height,
                                       uint64_t generation) {
    if (!rgba || width == 0u || height == 0u) {
        clearHdVideoFrame();
        return;
    }
    const size_t bytes = size_t(width) * size_t(height) * 4u;
    std::lock_guard<std::mutex> lock(m_impl->hdVideoMutex);
    m_impl->hdVideoPixels.assign(rgba, rgba + bytes);
    m_impl->hdVideoWidth = width;
    m_impl->hdVideoHeight = height;
    m_impl->hdVideoGeneration = generation;
    m_impl->hdVideoActive = true;
}

void SdlGpuBackend::clearHdVideoFrame() {
    std::lock_guard<std::mutex> lock(m_impl->hdVideoMutex);
    m_impl->hdVideoActive = false;
    m_impl->hdVideoWidth = 0u;
    m_impl->hdVideoHeight = 0u;
    m_impl->hdVideoPixels.clear();
}

const SdlGpuDisplayOptions &SdlGpuBackend::displayOptions() const {
    return m_impl->displayOptions;
}

void SdlGpuBackend::setCrtFailureForTests(bool fail) {
    m_impl->crt.setFailureForTests(fail);
}

void SdlGpuBackend::setCrtTextureFailureForTests(bool fail) { m_impl->crtTextureFailureForTests = fail; }

bool SdlGpuBackend::crtResourcesHeldForTests() const {
    return m_impl->pictureTexture.texture || m_impl->crtTexture.texture || m_impl->crt.resourcesHeldForTests();
}

bool SdlGpuBackend::supportsPresentMode(SDL_GPUPresentMode mode) const {
    return m_impl->window &&
           SDL_WindowSupportsGPUPresentMode(m_impl->device.handle(), m_impl->window, mode);
}

SDL_Window *SdlGpuBackend::window() const {
    return m_impl->window;
}

SDL_GPUDevice *SdlGpuBackend::gpuDevice() const {
    return m_impl->device.handle();
}

SDL_GPUTextureFormat SdlGpuBackend::windowTextureFormat() const {
    return m_impl->window ? SDL_GetGPUSwapchainTextureFormat(m_impl->device.handle(), m_impl->window)
                          : SDL_GPU_TEXTUREFORMAT_INVALID;
}

SdlPadInput &SdlGpuBackend::padInput() {
    return m_impl->pad;
}

SdlGpuRect SdlGpuBackend::displayRect() const {
    return m_impl->lastRect;
}

void SdlGpuBackend::requestCapture(bool withOverlay, SdlGpuCaptureCallback done) {
    m_impl->captureRequests.push_back({withOverlay, std::move(done)});
}

bool SdlGpuBackend::openWindow(const char *title, uint32_t width, uint32_t height,
                               std::string &error) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }
    if (m_impl->window != nullptr)
        return true;

    if (width == 0u || height == 0u) {
        // 4:3, at the largest whole multiple of the GS height that leaves
        // room on the desktop.
        SDL_Rect usable{0, 0, 1280, 960};
        SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable);
        const uint32_t multiple = std::max<uint32_t>(
            1u, static_cast<uint32_t>(usable.h * 0.85 / 448.0));
        height = 448u * multiple;
        width = height * 4u / 3u;
    }
    // High pixel density: on a scaled desktop the swapchain is then as many
    // pixels as the window covers, rather than its logical size stretched by
    // the compositor, which would shrink a high internal resolution and blur
    // what is left.
    m_impl->window = SDL_CreateWindow(title, static_cast<int>(width), static_cast<int>(height),
                                      SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!m_impl->window) {
        error = std::string("SDL_CreateWindow: ") + SDL_GetError();
        return false;
    }
    setWindowIcon(m_impl->window);
    if (!SDL_ClaimWindowForGPUDevice(m_impl->device.handle(), m_impl->window)) {
        error = std::string("SDL_ClaimWindowForGPUDevice: ") + SDL_GetError();
        SDL_DestroyWindow(m_impl->window);
        m_impl->window = nullptr;
        return false;
    }
    SDL_ShowWindow(m_impl->window);
    SDL_RaiseWindow(m_impl->window);
    std::string inputError;
    if (!m_impl->pad.initialize(inputError))
        std::fprintf(stderr, "[pad] %s; keyboard remains available\n", inputError.c_str());
    return true;
}

bool SdlGpuBackend::hasWindow() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->window != nullptr;
}

// Window thread only, like everything the window and pad touch, so neither
// takes the backend lock: the overlay calls back into the backend from here.
bool SdlGpuBackend::pumpEvents() {
    if (!m_impl->window)
        return true;
    return m_impl->pumpEvents();
}

void SdlGpuBackend::hostPadState(uint32_t &held, uint32_t &pressed, uint32_t &sticks) const {
    m_impl->pad.read(held, pressed, sticks);
}

bool SdlGpuBackend::deviceReady() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->device.valid();
}

std::string SdlGpuBackend::driverName() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->device.driverName();
}

SdlGpuDeviceInfo SdlGpuBackend::deviceInfo() const {
    std::lock_guard lock(m_impl->mutex);
    SdlGpuDeviceInfo info;
#if SDL_VERSION_ATLEAST(3, 4, 0)
    if (!m_impl->device.valid())
        return info;
    const SDL_PropertiesID properties = SDL_GetGPUDeviceProperties(m_impl->device.handle());
    if (properties == 0u)
        return info;
    // The session log writes one line per entry, so no value may span lines.
    const auto singleLine = [](const char *text) {
        std::string line = text;
        for (char &c : line) {
            if (c == '\r' || c == '\n')
                c = ' ';
        }
        return line;
    };
    info.name = singleLine(SDL_GetStringProperty(properties, SDL_PROP_GPU_DEVICE_NAME_STRING, ""));
    info.driver =
        singleLine(SDL_GetStringProperty(properties, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, ""));
    std::string detail =
        singleLine(SDL_GetStringProperty(properties, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, ""));
    if (detail.empty())
        detail = singleLine(
            SDL_GetStringProperty(properties, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, ""));
    if (!detail.empty())
        info.driver = info.driver.empty() ? detail : info.driver + " " + detail;
#endif
    return info;
}

SdlGpuPresentTimings SdlGpuBackend::presentTimings() const {
    // Atomics only: the session log reads these from its own thread, which must not
    // queue behind the lock the game thread holds while it submits.
    SdlGpuPresentTimings timings;
    timings.frames = m_impl->displayedFrames.load(std::memory_order_relaxed);
    timings.displayNanos = m_impl->displayNanos.load(std::memory_order_relaxed);
    timings.gpuWaitNanos = m_impl->gpuWaitNanos.load(std::memory_order_relaxed);
    timings.swapchainWaitNanos = m_impl->swapchainWaitNanos.load(std::memory_order_relaxed);
    return timings;
}

std::string SdlGpuBackend::videoDriverName() const {
    const char *driver = SDL_GetCurrentVideoDriver();
    return driver != nullptr ? driver : "none";
}

std::string SdlGpuBackend::lastError() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->lastError;
}

SdlGpuStats SdlGpuBackend::stats() const {
    std::lock_guard lock(m_impl->mutex);
    SdlGpuStats result = m_impl->stats;
    if (m_impl->targets) {
        const GsTargetCacheStats &cache = m_impl->targets->stats();
        result.colorResolves = cache.colorResolves;
        result.colorRefreshes = cache.colorRefreshes;
        result.resolvedPixels = cache.resolvedPixels;
        result.refreshedPixels = cache.refreshedPixels;
        result.surfacesCreated = cache.surfacesCreated;
    }
    if (m_impl->textures) {
        const GsTextureCacheStats &cache = m_impl->textures->stats();
        result.textureLookups = cache.lookups;
        result.textureHits = cache.hits;
        result.textureBuilds = cache.builds;
        result.textureInvalidations = cache.invalidations;
        result.textureEvictions = cache.evictions;
        result.texelsExpanded = cache.texelsExpanded;
        result.texturesFromRenderTargets = cache.renderTargetSources;
        result.texturesExpandedFromTargets = cache.expandedFromTargets;
    }
    if (m_impl->hdTexPack) {
        result.hdTextureUploads = m_impl->hdTexPack->stats().uploads;
        result.hdTextureCaptures = m_impl->hdTexPack->stats().captures;
        result.hdTextureEvictions = m_impl->hdTexPack->stats().evictions;
        result.hdTextureDecodeFailures = m_impl->hdTexPack->stats().decodeFailures;
    }
    result.crtFrames = m_impl->crtFrames.load(std::memory_order_relaxed);
    result.crtFallbacks = m_impl->crtFallbacks.load(std::memory_order_relaxed);
    result.crtWarnings = m_impl->crtWarnings.load(std::memory_order_relaxed);
    result.pipelinesCreated = m_impl->device.pipelineCount();
    return result;
}

void SdlGpuBackend::resetStats() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->stats = {};
    m_impl->crtFrames.store(0u, std::memory_order_relaxed);
    m_impl->crtFallbacks.store(0u, std::memory_order_relaxed);
    m_impl->crtWarnings.store(0u, std::memory_order_relaxed);
    if (m_impl->targets)
        m_impl->targets->resetStats();
    if (m_impl->textures)
        m_impl->textures->resetStats();
}

std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        error = std::string("SDL_InitSubSystem(video): ") + SDL_GetError();
        return nullptr;
    }
    auto backend = std::make_unique<SdlGpuBackend>();
    if (!backend->m_impl->device.create(error))
        return nullptr;
    if (!backend->m_impl->createDummyTexture()) {
        error = backend->m_impl->lastError;
        return nullptr;
    }
    backend->m_impl->targets = std::make_unique<GsTargetCache>(
        backend->m_impl->device, backend->m_impl->vram);
    backend->m_impl->textures = std::make_unique<GsTextureCache>(
        backend->m_impl->device, backend->m_impl->vram, *backend->m_impl->targets);
    backend->m_impl->textures->setDeferredUploads(true);
    return backend;
}

} // namespace dq8::gfx
