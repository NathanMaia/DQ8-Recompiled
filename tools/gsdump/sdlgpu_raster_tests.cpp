// SDL GPU backend raster tests.
//
// Two kinds of assertion, deliberately:
//
//   * Structural checks with exact expectations -- which pixels a primitive
//     covers, which way up the image is, which of two overlapping sprites
//     wins. These pin down the conventions (clip-space Y, the half-pixel
//     sample offset, GS depth counting up towards the viewer) that are easy to
//     get backwards and that produce a plausible-looking but mirrored or
//     offset image when wrong.
//
//   * Tolerance comparisons against GSCpuBackend for colour. A hardware
//     rasteriser is not expected to be bit-identical to the software one --
//     that was the previous implementation's goal and the reason it could not
//     scale resolution -- so colour is compared within a threshold.

#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "gfx/backends/sdlgpu/sdlgpu_hdfont.h"
#include "gfx/backends/sdlgpu/sdlgpu_texpack.h"
#include "gfx/gs/gs_button_icons.h"
#include "gfx/gs/gs_vram.h"
#include "gfx/gs/gs_texture_pack.h"
#include "gfx/gs/gs_transfer.h"

#include "runtime/gs/gs_cpu_backend.h"

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_surface.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kVramBytes = dq8::gfx::kGsVramBytes;
constexpr int kSkipped = 77;

constexpr uint32_t kFramePage = 32u;
constexpr uint32_t kDepthPage = 320u;
constexpr uint32_t kFrameWidthBlocks = 2u;  // FBW=2 -> 128 pixels
constexpr uint32_t kSurfaceWidth = 128u;
constexpr uint32_t kSurfaceHeight = 64u;

// TEST with ZTE set and ZTST=ALWAYS.
constexpr uint64_t kDepthAlways = (1ull << 16u) | (1ull << 17u);
constexpr uint64_t kDepthGEqual = (1ull << 16u) | (2ull << 17u);

uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8u) |
           (static_cast<uint32_t>(b) << 16u) | (static_cast<uint32_t>(a) << 24u);
}

GSVertex vertex(float x, float y, uint32_t z, uint32_t color) {
    GSVertex result{};
    result.x = x;
    result.y = y;
    result.z = z;
    result.r = static_cast<uint8_t>(color);
    result.g = static_cast<uint8_t>(color >> 8u);
    result.b = static_cast<uint8_t>(color >> 16u);
    result.a = static_cast<uint8_t>(color >> 24u);
    result.q = 1.0f;
    result.fog = 0xffu;
    return result;
}

GSDrawState baseState() {
    GSDrawState state{};
    state.context.frame = {kFramePage, kFrameWidthBlocks, GS_PSM_CT32, 0u};
    state.context.zbuf = {kDepthPage, GS_PSM_Z32, true};
    state.context.scissor = {0u, static_cast<uint16_t>(kSurfaceWidth - 1u),
                             0u, static_cast<uint16_t>(kSurfaceHeight - 1u)};
    state.context.test = kDepthAlways;
    state.colclamp = 1u;
    return state;
}

GSPrimitiveBatch spriteBatch(const GSDrawState &state,
                             float x0, float y0, float x1, float y1,
                             uint32_t color, uint32_t z = 1u) {
    GSPrimitiveBatch batch{};
    batch.vertexCount = 2u;
    batch.vertices[0] = vertex(x0, y0, z, color);
    batch.vertices[1] = vertex(x1, y1, z, color);
    batch.state = state;
    batch.state.prim.type = GS_PRIM_SPRITE;
    return batch;
}

GSPrimitiveBatch triangleBatch(const GSDrawState &state,
                               float x0, float y0, float x1, float y1,
                               float x2, float y2, uint32_t color) {
    GSPrimitiveBatch batch{};
    batch.vertexCount = 3u;
    batch.vertices[0] = vertex(x0, y0, 1u, color);
    batch.vertices[1] = vertex(x1, y1, 1u, color);
    batch.vertices[2] = vertex(x2, y2, 1u, color);
    batch.state = state;
    batch.state.prim.type = GS_PRIM_TRIANGLE;
    return batch;
}

struct Harness {
    explicit Harness(std::unique_ptr<dq8::gfx::SdlGpuBackend> backend)
        : gpu(std::move(backend)), gpuVram(kVramBytes), cpuVram(kVramBytes) {}

    void begin(uint32_t fill = 0u) {
        std::fill(gpuVram.begin(), gpuVram.end(), static_cast<uint8_t>(fill));
        std::fill(cpuVram.begin(), cpuVram.end(), static_cast<uint8_t>(fill));
        gpu->Initialize(gpuVram.data(), kVramBytes);
        cpu.Initialize(cpuVram.data(), kVramBytes);
        gpu->resetStats();
        reader.attach(nullptr, 0u);
    }

    void submit(const GSPrimitiveBatch &batch) {
        gpu->Submit(batch);
        cpu.Submit(batch);
    }

    // Pulls GS local memory back from the GPU. Also the point at which any
    // render target has to have resolved.
    void finish() {
        gpu->SnapshotVram(snapshot);
        reader.attach(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
        cpuReader.attach(cpuVram.data(), kVramBytes);
    }

    uint32_t gpuPixel(uint32_t x, uint32_t y) {
        return reader.read(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks, x, y);
    }
    uint32_t cpuPixel(uint32_t x, uint32_t y) {
        return cpuReader.read(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks, x, y);
    }

    std::unique_ptr<dq8::gfx::SdlGpuBackend> gpu;
    GSCpuBackend cpu;
    std::vector<uint8_t> gpuVram;
    std::vector<uint8_t> cpuVram;
    std::vector<uint8_t> snapshot;
    dq8::gfx::GsVram reader;
    dq8::gfx::GsVram cpuReader;
};

bool reportBackendError(Harness &harness, const char *caseName) {
    const std::string error = harness.gpu->lastError();
    if (!error.empty()) {
        std::fprintf(stderr, "FAIL: %s: backend error: %s\n", caseName, error.c_str());
        return true;
    }
    return false;
}

// Which way is up, and where does a sprite's edge land? A sprite from (8,4) to
// (24,12) must cover exactly that half-open rectangle. Getting the clip-space
// Y direction wrong mirrors the image; getting the sample offset wrong shifts
// it by a pixel. Both look "nearly right" in a screenshot and are caught here.
bool orientationCase(Harness &harness) {
    harness.begin();
    const GSDrawState state = baseState();
    const uint32_t color = rgba(0xffu, 0x40u, 0x20u, 0x80u);
    harness.submit(spriteBatch(state, 8.0f, 4.0f, 24.0f, 12.0f, color));
    harness.finish();
    if (reportBackendError(harness, "sprite orientation"))
        return false;

    uint32_t covered = 0u;
    uint32_t stray = 0u;
    uint32_t missing = 0u;
    for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
        for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
            const bool inside = x >= 8u && x < 24u && y >= 4u && y < 12u;
            const bool drawn = harness.gpuPixel(x, y) != 0u;
            if (inside && drawn)
                ++covered;
            else if (inside && !drawn)
                ++missing;
            else if (drawn)
                ++stray;
        }
    }
    if (missing != 0u || stray != 0u) {
        std::fprintf(stderr,
                     "FAIL: sprite orientation: covered=%u missing=%u stray=%u "
                     "(expected 128/0/0). A mirrored image means the clip-space "
                     "Y direction is wrong; an offset one means the sample "
                     "offset is.\n",
                     covered, missing, stray);
        return false;
    }
    return true;
}

// The sprite's colour must survive the round trip through a scaled render
// target, a resolve and the PSMCT32 swizzle unchanged.
bool colorRoundTripCase(Harness &harness) {
    harness.begin();
    const GSDrawState state = baseState();
    const uint32_t color = rgba(0x12u, 0x34u, 0x56u, 0x78u);
    harness.submit(spriteBatch(state, 2.0f, 2.0f, 10.0f, 10.0f, color));
    harness.finish();
    if (reportBackendError(harness, "colour round trip"))
        return false;

    const uint32_t actual = harness.gpuPixel(5u, 5u);
    if (actual != color) {
        std::fprintf(stderr,
                     "FAIL: colour round trip: pixel is %08x, expected %08x\n",
                     actual, color);
        return false;
    }
    return true;
}

// GS depth counts up towards the viewer, so the larger Z must win a GEQUAL
// test regardless of submission order. Inverting the compare would let the
// second sprite win in one order and lose in the other.
bool depthOrderCase(Harness &harness) {
    for (int nearFirst = 0; nearFirst < 2; ++nearFirst) {
        harness.begin();
        GSDrawState state = baseState();
        state.context.test = kDepthGEqual;
        state.context.zbuf.zmask = false;

        const uint32_t nearColor = rgba(0x00u, 0xffu, 0x00u, 0x80u);
        const uint32_t farColor = rgba(0xffu, 0x00u, 0x00u, 0x80u);
        const GSPrimitiveBatch nearSprite =
            spriteBatch(state, 4.0f, 4.0f, 20.0f, 20.0f, nearColor, 5000u);
        const GSPrimitiveBatch farSprite =
            spriteBatch(state, 4.0f, 4.0f, 20.0f, 20.0f, farColor, 100u);

        if (nearFirst != 0) {
            harness.submit(nearSprite);
            harness.submit(farSprite);
        } else {
            harness.submit(farSprite);
            harness.submit(nearSprite);
        }
        harness.finish();
        if (reportBackendError(harness, "depth ordering"))
            return false;

        const uint32_t actual = harness.gpuPixel(10u, 10u);
        if (actual != nearColor) {
            std::fprintf(stderr,
                         "FAIL: depth ordering (near %s): pixel is %08x, "
                         "expected the nearer sprite %08x\n",
                         nearFirst != 0 ? "first" : "second", actual, nearColor);
            return false;
        }
    }
    return true;
}

// Two sprites at equal depth: the later one wins, so batching must not reorder
// primitives.
bool submissionOrderCase(Harness &harness) {
    harness.begin();
    const GSDrawState state = baseState();
    const uint32_t first = rgba(0xffu, 0x00u, 0x00u, 0x80u);
    const uint32_t second = rgba(0x00u, 0x00u, 0xffu, 0x80u);
    harness.submit(spriteBatch(state, 4.0f, 4.0f, 20.0f, 20.0f, first));
    harness.submit(spriteBatch(state, 8.0f, 8.0f, 24.0f, 24.0f, second));
    harness.finish();
    if (reportBackendError(harness, "submission order"))
        return false;

    if (harness.gpuPixel(10u, 10u) != second) {
        std::fprintf(stderr, "FAIL: submission order: overlap shows %08x, expected %08x\n",
                     harness.gpuPixel(10u, 10u), second);
        return false;
    }
    if (harness.gpuPixel(5u, 5u) != first) {
        std::fprintf(stderr, "FAIL: submission order: first sprite was overwritten outside the overlap\n");
        return false;
    }
    return true;
}

bool scissorCase(Harness &harness) {
    harness.begin();
    GSDrawState state = baseState();
    state.context.scissor = {10u, 20u, 6u, 14u};
    harness.submit(spriteBatch(state, 0.0f, 0.0f, 40.0f, 40.0f,
                               rgba(0x40u, 0xa0u, 0xf0u, 0x80u)));
    harness.finish();
    if (reportBackendError(harness, "scissor"))
        return false;

    uint32_t stray = 0u;
    uint32_t missing = 0u;
    for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
        for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
            // SCISSOR bounds are inclusive on both edges.
            const bool inside = x >= 10u && x <= 20u && y >= 6u && y <= 14u;
            const bool drawn = harness.gpuPixel(x, y) != 0u;
            if (inside && !drawn)
                ++missing;
            else if (!inside && drawn)
                ++stray;
        }
    }
    if (missing != 0u || stray != 0u) {
        std::fprintf(stderr, "FAIL: scissor: missing=%u stray=%u (expected 0/0)\n",
                     missing, stray);
        return false;
    }
    return true;
}

// XYOFFSET is subtracted from every vertex. The software backend truncates it
// to whole pixels; this one keeps the 1/16 fraction, so the offsets here are
// whole pixels to keep the two comparable.
bool xyOffsetCase(Harness &harness) {
    harness.begin();
    GSDrawState state = baseState();
    state.context.xyoffset = {static_cast<uint16_t>(16u << 4u),
                              static_cast<uint16_t>(8u << 4u)};
    harness.submit(spriteBatch(state, 16.0f + 4.0f, 8.0f + 6.0f,
                               16.0f + 12.0f, 8.0f + 14.0f,
                               rgba(0x20u, 0xd0u, 0x60u, 0x80u)));
    harness.finish();
    if (reportBackendError(harness, "XYOFFSET"))
        return false;

    if (harness.gpuPixel(6u, 8u) == 0u) {
        std::fprintf(stderr, "FAIL: XYOFFSET: expected coverage at (6,8) after the offset\n");
        return false;
    }
    if (harness.gpuPixel(20u, 14u) != 0u) {
        std::fprintf(stderr, "FAIL: XYOFFSET: drew at the unoffset position\n");
        return false;
    }
    return true;
}

// Colour against the software rasteriser, within a threshold. Geometry is
// compared as coverage; the interior colour is compared per channel.
bool softwareComparisonCase(Harness &harness) {
    harness.begin();
    GSDrawState state = baseState();
    state.prim.iip = true;

    harness.submit(triangleBatch(state, 10.0f, 6.0f, 50.0f, 10.0f, 24.0f, 40.0f,
                                 rgba(0xc0u, 0x30u, 0x40u, 0x80u)));
    harness.submit(spriteBatch(state, 60.0f, 20.0f, 90.0f, 45.0f,
                               rgba(0x20u, 0x80u, 0xd0u, 0x80u)));
    harness.finish();
    if (reportBackendError(harness, "software comparison"))
        return false;

    uint64_t compared = 0u;
    uint64_t coverageMismatch = 0u;
    uint32_t worstChannel = 0u;
    for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
        for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
            const uint32_t gpuValue = harness.gpuPixel(x, y);
            const uint32_t cpuValue = harness.cpuPixel(x, y);
            const bool gpuDrawn = gpuValue != 0u;
            const bool cpuDrawn = cpuValue != 0u;
            if (gpuDrawn != cpuDrawn) {
                ++coverageMismatch;
                continue;
            }
            if (!gpuDrawn)
                continue;
            ++compared;
            for (int shift = 0; shift < 32; shift += 8) {
                const int a = static_cast<int>((gpuValue >> shift) & 0xffu);
                const int b = static_cast<int>((cpuValue >> shift) & 0xffu);
                worstChannel = std::max(worstChannel,
                                        static_cast<uint32_t>(std::abs(a - b)));
            }
        }
    }

    // Edge pixels are where the two rasterisers legitimately disagree; a whole
    // triangle in the wrong place would be far more than this.
    const uint64_t total = static_cast<uint64_t>(kSurfaceWidth) * kSurfaceHeight;
    if (coverageMismatch * 100u > total) {
        std::fprintf(stderr,
                     "FAIL: software comparison: %llu of %llu pixels differ in "
                     "coverage (>1%%)\n",
                     static_cast<unsigned long long>(coverageMismatch),
                     static_cast<unsigned long long>(total));
        return false;
    }
    if (compared == 0u) {
        std::fprintf(stderr, "FAIL: software comparison: nothing was drawn\n");
        return false;
    }
    if (worstChannel > 2u) {
        std::fprintf(stderr,
                     "FAIL: software comparison: worst channel difference %u "
                     "(tolerance 2)\n",
                     worstChannel);
        return false;
    }
    return true;
}

// The point of the whole design: the same scene at 2x must resolve back to
// local memory as the same native-resolution image.
bool resolutionScaleCase(Harness &harness) {
    auto drawScene = [&](uint32_t scale, std::vector<uint32_t> &out) -> bool {
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        if (harness.gpu->resolutionScale() != scale) {
            std::fprintf(stderr, "FAIL: resolution scale: asked for %ux, backend reports %ux\n",
                         scale, harness.gpu->resolutionScale());
            return false;
        }
        GSDrawState state = baseState();
        harness.submit(spriteBatch(state, 8.0f, 8.0f, 40.0f, 32.0f,
                                   rgba(0xa0u, 0x50u, 0x20u, 0x80u)));
        harness.submit(triangleBatch(state, 50.0f, 10.0f, 100.0f, 16.0f,
                                     70.0f, 50.0f, rgba(0x10u, 0x90u, 0xe0u, 0x80u)));
        harness.finish();
        out.resize(static_cast<size_t>(kSurfaceWidth) * kSurfaceHeight);
        for (uint32_t y = 0u; y < kSurfaceHeight; ++y)
            for (uint32_t x = 0u; x < kSurfaceWidth; ++x)
                out[static_cast<size_t>(y) * kSurfaceWidth + x] = harness.gpuPixel(x, y);
        return true;
    };

    std::vector<uint32_t> native;
    std::vector<uint32_t> scaled;
    if (!drawScene(1u, native) || reportBackendError(harness, "resolution scale"))
        return false;
    if (!drawScene(2u, scaled) || reportBackendError(harness, "resolution scale"))
        return false;
    harness.gpu->setResolutionScale(1u);

    if (harness.gpu->resolutionScale() != 1u) {
        std::fprintf(stderr, "FAIL: resolution scale did not return to 1\n");
        return false;
    }

    // Point-sampling a 2x target back down lands on the same texels except
    // along primitive edges, where the extra samples change which side of the
    // edge the chosen sample falls on.
    uint64_t drawn = 0u;
    uint64_t differing = 0u;
    for (size_t i = 0u; i < native.size(); ++i) {
        if (native[i] == 0u && scaled[i] == 0u)
            continue;
        ++drawn;
        if (native[i] != scaled[i])
            ++differing;
    }
    if (drawn == 0u) {
        std::fprintf(stderr, "FAIL: resolution scale: nothing was drawn at either scale\n");
        return false;
    }
    if (differing * 20u > drawn) {
        std::fprintf(stderr,
                     "FAIL: resolution scale: %llu of %llu drawn pixels differ "
                     "between 1x and 2x (>5%%)\n",
                     static_cast<unsigned long long>(differing),
                     static_cast<unsigned long long>(drawn));
        return false;
    }
    return true;
}

// GS ALPHA against the software rasteriser, over a known destination.
//
// out = (A - B) * C / 128 + D. Each case is a real encoding: the standard
// source-over, additive, fixed-alpha and destination-weighted forms, at
// several alpha values including the 0x80 that means 1.0 on this hardware.
bool blendMatrixCase(Harness &harness) {
    struct Case {
        const char *name;
        uint64_t alpha;
    };
    const Case cases[] = {
        {"(Cs-Cd)*As+Cd", 0x44ull},
        {"Cs*As+Cd", 0x48ull},
        {"Cs*As", 0x88ull},
        {"(Cs-Cd)*FIX+Cd", 0x64ull | (0x60ull << 32u)},
        {"(Cd-Cs)*Ad+Cs", 0x11ull},
        {"Cd*As", 0x89ull},
    };
    const uint8_t alphaValues[] = {0x00u, 0x20u, 0x40u, 0x80u, 0xffu};
    const uint32_t destination = rgba(0xb0u, 0x70u, 0x30u, 0x40u);
    const uint32_t source = rgba(0x20u, 0x40u, 0xa0u, 0x00u);

    for (const Case &entry : cases) {
        for (uint8_t alphaValue : alphaValues) {
            harness.begin();
            dq8::gfx::GsVram writer;
            writer.attach(harness.gpuVram.data(), kVramBytes);
            dq8::gfx::GsVram cpuWriter;
            cpuWriter.attach(harness.cpuVram.data(), kVramBytes);
            for (uint32_t y = 0u; y < 8u; ++y) {
                for (uint32_t x = 0u; x < 8u; ++x) {
                    writer.write(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks, x, y,
                                 destination);
                    cpuWriter.write(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks, x, y,
                                    destination);
                }
            }

            GSDrawState state = baseState();
            state.prim.abe = true;
            state.context.alpha = entry.alpha;
            const uint32_t sourceColor =
                (source & 0x00ffffffu) | (static_cast<uint32_t>(alphaValue) << 24u);
            harness.submit(spriteBatch(state, 0.0f, 0.0f, 8.0f, 8.0f, sourceColor));
            harness.finish();
            if (reportBackendError(harness, "blend matrix"))
                return false;

            const uint32_t got = harness.gpuPixel(4u, 4u);
            const uint32_t want = harness.cpuPixel(4u, 4u);
            int worst = 0;
            for (int shift = 0; shift < 24; shift += 8) {
                const int a = static_cast<int>((got >> shift) & 0xffu);
                const int b = static_cast<int>((want >> shift) & 0xffu);
                worst = std::max(worst, std::abs(a - b));
            }
            // Fixed-function backends count unsupported factors; framebuffer
            // fetch can evaluate the /128 equation exactly, including As > 128.
            const uint32_t factorSelect = static_cast<uint32_t>((entry.alpha >> 4u) & 3ull);
            const bool usesDestinationAlpha = factorSelect == 1u;
            const bool factorExceedsOne = factorSelect == 0u && alphaValue > 0x80u;
            const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
            if ((usesDestinationAlpha || factorExceedsOne) && worst > 2) {
                const uint64_t counted = usesDestinationAlpha
                                             ? stats.destinationAlphaFactors
                                             : stats.saturatedBlendFactors;
                if (counted == 0u) {
                    std::fprintf(stderr,
                                 "FAIL: blend %s at alpha=%02x deviates without "
                                 "being counted\n",
                                 entry.name, alphaValue);
                    return false;
                }
                continue;
            }
            if (worst > 2) {
                std::fprintf(stderr,
                             "FAIL: blend %s at As=%02x: got %08x want %08x "
                             "(worst channel %d)\n",
                             entry.name, alphaValue, got, want, worst);
                return false;
            }
        }
    }
    return true;
}

// Texturing, from local memory through the CLUT to the fragment shader.
//
// DECAL first because it passes the texel straight through: if this fails the
// fault is in expansion, binding or sampling, not in the TFX arithmetic.
bool texturedSpriteCase(Harness &harness) {
    constexpr uint32_t kTexturePage = 200u;
    constexpr uint32_t kTextureBlock = kTexturePage << 5u;

    auto texel = [](uint32_t x, uint32_t y) {
        return rgba(static_cast<uint8_t>(16u + x * 24u),
                    static_cast<uint8_t>(32u + y * 20u),
                    static_cast<uint8_t>(200u - x * 8u), 0x80u);
    };

    struct Variant {
        const char *name;
        uint8_t tfx;
        uint8_t psm;
        uint8_t sizeShift;
    };
    const Variant variants[] = {
        {"CT32 DECAL", 1u, GS_PSM_CT32, 3u},
        {"CT32 MODULATE", 0u, GS_PSM_CT32, 3u},
        {"Z32 DECAL", 1u, GS_PSM_Z32, 6u},
        {"Z32 MODULATE", 0u, GS_PSM_Z32, 6u},
    };

    for (const Variant &variant : variants) {
        const uint32_t kTextureSize = 1u << variant.sizeShift;
        harness.begin();
        // Written through a GsVram view of the same buffer the backend was
        // initialised with, so the texture is in local memory before the draw.
        dq8::gfx::GsVram writer;
        writer.attach(harness.gpuVram.data(), kVramBytes);
        dq8::gfx::GsVram cpuWriter;
        cpuWriter.attach(harness.cpuVram.data(), kVramBytes);
        for (uint32_t y = 0u; y < kTextureSize; ++y) {
            for (uint32_t x = 0u; x < kTextureSize; ++x) {
                writer.write(variant.psm, kTextureBlock, 1u, x, y, texel(x, y));
                cpuWriter.write(variant.psm, kTextureBlock, 1u, x, y, texel(x, y));
            }
        }

        GSDrawState state = baseState();
        state.prim.tme = true;
        state.prim.fst = true;
        state.context.tex0.tbp0 = kTextureBlock;
        state.context.tex0.tbw = 1u;
        state.context.tex0.psm = variant.psm;
        state.context.tex0.tw = variant.sizeShift;
        state.context.tex0.th = variant.sizeShift;
        state.context.tex0.tfx = variant.tfx;
        state.context.tex0.tcc = 1u;
        // The frontend derives these from TW/TH; this test builds the state by
        // hand, so it has to supply them too.
        state.textureWidth = kTextureSize;
        state.textureHeight = kTextureSize;

        // One screen pixel per texel, crossing a page row in the Z32 cases.
        // The neutral vertex colour for MODULATE is 0x80, not 0xff: the GS
        // computes Ct * Cv >> 7, so 0x80 is unity and 0xff doubles.
        const uint32_t neutral = rgba(0x80u, 0x80u, 0x80u, 0x80u);
        GSPrimitiveBatch batch{};
        batch.vertexCount = 2u;
        batch.vertices[0] = vertex(0.0f, 0.0f, 1u, neutral);
        batch.vertices[1] = vertex(static_cast<float>(kTextureSize),
                                   static_cast<float>(kTextureSize), 1u, neutral);
        batch.vertices[0].u = 0u;
        batch.vertices[0].v = 0u;
        batch.vertices[1].u = static_cast<uint16_t>(kTextureSize * 16u);
        batch.vertices[1].v = static_cast<uint16_t>(kTextureSize * 16u);
        batch.state = state;
        batch.state.prim.type = GS_PRIM_SPRITE;

        harness.submit(batch);
        harness.finish();
        if (reportBackendError(harness, "textured sprite"))
            return false;

        uint32_t mismatches = 0u;
        uint32_t firstX = 0u, firstY = 0u, firstGot = 0u, firstWant = 0u;
        for (uint32_t y = 0u; y < kTextureSize; ++y) {
            for (uint32_t x = 0u; x < kTextureSize; ++x) {
                const uint32_t got = harness.gpuPixel(x, y) & 0x00ffffffu;
                // MODULATE against a white 0x80 vertex colour is identity: the
                // GS scale is /128, so 0x80 means 1.0.
                const uint32_t want = texel(x, y) & 0x00ffffffu;
                if (got != want) {
                    if (mismatches == 0u) {
                        firstX = x;
                        firstY = y;
                        firstGot = got;
                        firstWant = want;
                    }
                    ++mismatches;
                }
            }
        }
        if (mismatches != 0u) {
            std::fprintf(stderr,
                         "FAIL: textured sprite (%s): %u of %u texels wrong; "
                         "first at (%u,%u) got %06x want %06x\n",
                         variant.name, mismatches, kTextureSize * kTextureSize,
                         firstX, firstY, firstGot, firstWant);
            return false;
        }
    }
    return true;
}

// A framebuffer the game filled with a transfer must become drawable: the
// render target adopts local memory rather than starting blank.
bool transferThenDrawCase(Harness &harness) {
    harness.begin();
    const uint32_t background = rgba(0x11u, 0x22u, 0x33u, 0x44u);

    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = kFramePage << 5u;
    command.bitbltbuf.dbw = static_cast<uint8_t>(kFrameWidthBlocks);
    command.bitbltbuf.dpsm = GS_PSM_CT32;
    command.trxreg.rrw = static_cast<uint16_t>(kSurfaceWidth);
    command.trxreg.rrh = 16u;
    harness.gpu->BeginTransfer(command);

    std::vector<uint8_t> payload(static_cast<size_t>(kSurfaceWidth) * 16u * 4u);
    for (size_t i = 0u; i < payload.size(); i += 4u)
        std::memcpy(payload.data() + i, &background, 4u);
    harness.gpu->UploadImage(payload.data(), static_cast<uint32_t>(payload.size()));

    // Draw over part of it; the rest must still read back as the transfer left it.
    const GSDrawState state = baseState();
    const uint32_t drawn = rgba(0xf0u, 0x0fu, 0xa0u, 0x80u);
    harness.gpu->Submit(spriteBatch(state, 4.0f, 4.0f, 12.0f, 12.0f, drawn));
    harness.finish();
    if (reportBackendError(harness, "transfer then draw"))
        return false;

    if (harness.gpuPixel(8u, 8u) != drawn) {
        std::fprintf(stderr, "FAIL: transfer then draw: drawn pixel is %08x, expected %08x\n",
                     harness.gpuPixel(8u, 8u), drawn);
        return false;
    }
    if (harness.gpuPixel(40u, 8u) != background) {
        std::fprintf(stderr,
                     "FAIL: transfer then draw: transferred pixel is %08x, "
                     "expected %08x -- the render target discarded local memory\n",
                     harness.gpuPixel(40u, 8u), background);
        return false;
    }
    return true;
}

bool dualCircuitGpuCompositionCase(Harness &harness) {
    constexpr const char *disableVariable = "DQ8_GFX_DISABLE_GPU_COMPOSE";
    const char *savedValue = std::getenv(disableVariable);
    const std::string saved = savedValue ? savedValue : "";
    struct RestoreEnvironment {
        const char *name;
        bool present;
        std::string value;
        ~RestoreEnvironment() {
            if (present) SDL_setenv_unsafe(name, value.c_str(), 1);
            else SDL_unsetenv_unsafe(name);
        }
    } restore{disableVariable, savedValue != nullptr, saved};
    const auto display = [](uint32_t width, uint32_t height) {
        return (uint64_t(width - 1u) << 32u) | (uint64_t(height - 1u) << 44u);
    };
    const auto buffer = [](uint32_t page, uint32_t psm, uint32_t x, uint32_t y) {
        return uint64_t(page) | (uint64_t(kFrameWidthBlocks) << 9u) |
               (uint64_t(psm) << 15u) | (uint64_t(x) << 32u) | (uint64_t(y) << 43u);
    };
    const uint32_t formats[] = {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S};
    const uint32_t alphas[] = {0u, 1u, 63u, 64u, 127u, 128u, 254u, 255u};
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (uint32_t psm : formats) {
            harness.begin();
            for (uint32_t source = 0; source < 2u; ++source) {
                auto state = baseState();
                state.context.frame.fbp += source * 64u;
                state.context.frame.psm = source ? GS_PSM_CT32 : psm;
                for (uint32_t row = 0; row < 8u; ++row) {
                    for (uint32_t column = 0; column < 4u; ++column) {
                        const uint32_t color = rgba((row * 31u + source * 103u) & 255u,
                                                    (column * 67u + source * 41u) & 255u,
                                                    (255u - row * 17u - column * 11u) & 255u,
                                                    alphas[row]);
                        harness.gpu->Submit(spriteBatch(state, column * 32.0f, row * 8.0f,
                                                        (column + 1u) * 32.0f,
                                                        (row + 1u) * 8.0f, color));
                    }
                }
                // Distinct scaled subrows must survive FFMD row doubling.
                harness.gpu->Submit(spriteBatch(state, 0.0f, 5.5f, 128.0f, 6.0f,
                                                rgba(19u, 227u, 53u, 63u)));
            }
            for (uint32_t variant = 0; variant < 16u; ++variant) {
                GSPresentationRequest request{};
                const bool fixedAlpha = variant < 8u;
                request.pmode = 3u | (uint64_t(fixedAlpha) << 5u) |
                                (uint64_t((variant >> 1u) & 1u) << 6u) |
                                (uint64_t((variant >> 2u) & 1u) << 7u) |
                                (uint64_t(alphas[variant & 7u]) << 8u);
                request.smode2 = (variant & 1u) ? 3u : 0u;
                request.bgcolor = rgba(217u, 7u, 93u, 0u);
                request.dispfb1 = buffer(kFramePage, psm, 3u, 1u);
                request.dispfb2 = variant == 15u ? buffer(kFramePage, psm, 3u, 2u)
                                                : buffer(kFramePage + 64u, GS_PSM_CT32, 7u, 3u);
                request.display1 = display(96u, 64u);
                request.display2 = display(128u, 80u);
                SDL_setenv_unsafe(disableVariable, "0", 1);
                const uint64_t before = harness.gpu->stats().gpuComposedPresents;
                const PresentationFrame gpu = harness.gpu->Present(request);
                if (reportBackendError(harness, "GPU display composition") ||
                    !gpu.HasHostPixels() || harness.gpu->stats().gpuComposedPresents != before + 1u) {
                    std::fprintf(stderr, "FAIL: GPU display path was not used: scale=%u psm=%u variant=%u\n",
                                 scale, psm, variant);
                    return false;
                }
                if (variant == 0u) {
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, gpu.pixels.data() +
                                (size_t(10u * scale) * gpu.width + 10u * scale) * 4u, 4u);
                    if (pixel != rgba(134u, 41u, 238u, 255u)) {
                        std::fprintf(stderr, "FAIL: zero display alpha must retain circuit 2: %08x\n", pixel);
                        return false;
                    }
                }
                SDL_setenv_unsafe(disableVariable, "1", 1);
                const PresentationFrame cpu = harness.gpu->Present(request);
                if (reportBackendError(harness, "CPU display composition") ||
                    !cpu.HasHostPixels() || gpu.width != cpu.width || gpu.height != cpu.height ||
                    gpu.rowPitchBytes != cpu.rowPitchBytes || gpu.pixels != cpu.pixels) {
                    const auto mismatch = std::mismatch(gpu.pixels.begin(), gpu.pixels.end(),
                                                        cpu.pixels.begin(), cpu.pixels.end());
                    std::fprintf(stderr, "FAIL: GPU/CPU display mismatch: scale=%u psm=%u variant=%u byte=%zu\n",
                                 scale, psm, variant, size_t(mismatch.first - gpu.pixels.begin()));
                    return false;
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

bool preparedPresentationSlotsCase(Harness &harness) {
    harness.begin();
    GSPresentationRequest request{};
    request.pmode = 3u | (1u << 5u) | (255u << 8u);
    request.dispfb1 = request.dispfb2 = kFramePage | (uint64_t(kFrameWidthBlocks) << 9u);
    std::array<GSPresentationTicket, 3> tickets;
    const uint32_t colors[] = {rgba(21, 53, 187, 128), rgba(173, 37, 91, 128), rgba(77, 201, 17, 128)};
    const uint32_t widths[] = {128, 64, 128}, heights[] = {64, 64, 128};
    auto state = baseState();
    state.context.scissor.y1 = 127;
    for (size_t index = 0; index < tickets.size(); ++index) {
        request.display1 = request.display2 = (uint64_t(widths[index] - 1) << 32u) |
                                             (uint64_t(heights[index] - 1) << 44u);
        harness.gpu->Submit(spriteBatch(state, 0, 0, 128, 128, colors[index]));
        tickets[index] = harness.gpu->PreparePresentation(request);
    }
    if (harness.gpu->stats().gpuComposedPresents != 3u) {
        std::fprintf(stderr, "FAIL: presentation slots did not exercise GPU textures\n");
        return false;
    }
    const auto matches = [&](const GSPresentationTicket &ticket, uint32_t color, uint32_t width, uint32_t height) {
        const auto frame = harness.gpu->DisplayPreparedPresentation(ticket);
        if (frame.width != width || frame.height != height || frame.pixels.size() != width * height * 4) {
            std::fprintf(stderr, "FAIL: prepared size %ux%u, %zu bytes\n", frame.width, frame.height, frame.pixels.size());
            return false;
        }
        for (size_t pixel = 0; pixel < frame.pixels.size(); pixel += 4) {
            uint32_t actual = 0;
            std::memcpy(&actual, frame.pixels.data() + pixel, 4);
            if (actual != (color | 0xff000000u)) {
                std::fprintf(stderr, "FAIL: prepared pixel %zu = %08x, expected %08x\n", pixel / 4,
                             actual, color | 0xff000000u);
                return false;
            }
        }
        return true;
    };
    harness.gpu->Reset();
    request.display1 = request.display2 = (63ull << 32u) | (127ull << 44u);
    harness.gpu->Submit(spriteBatch(state, 0, 0, 128, 128, colors[0]));
    std::promise<void> started;
    auto fourth = std::async(std::launch::async, [&] {
        started.set_value();
        return harness.gpu->PreparePresentation(request);
    });
    started.get_future().wait();
    const bool bounded = fourth.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout;
    const bool firstCorrect = matches(tickets[0], colors[0], widths[0], heights[0]);
    tickets[0].reset();
    auto reused = fourth.get();
    if (!bounded || !firstCorrect || !matches(tickets[1], colors[1], widths[1], heights[1]) ||
        !matches(tickets[2], colors[2], widths[2], heights[2]) || !matches(reused, colors[0], 64, 128) ||
        !matches(tickets[1], colors[1], widths[1], heights[1])) {
        std::fprintf(stderr, "FAIL: retained GPU frame changed, or presentation slots were unbounded\n");
        return false;
    }
    return true;
}

bool preparedPresentationCancellationCase() {
    std::string error;
    auto backend = dq8::gfx::createSdlGpuBackend(error);
    if (!backend) return false;
    std::vector<uint8_t> vram(kVramBytes);
    backend->Initialize(vram.data(), kVramBytes);
    std::array<GSPresentationTicket, 3> held;
    for (auto &ticket : held) ticket = backend->PreparePresentation({});
    auto blocked = std::async(std::launch::async, [&] {
        try { backend->PreparePresentation({}); }
        catch (const std::runtime_error &) { return true; }
        return false;
    });
    const bool bounded = blocked.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout;
    backend->CancelPreparedPresentations();
    const bool cancelled = blocked.get();
    backend.reset();
    held = {};
    if (!bounded || !cancelled) {
        std::fprintf(stderr, "FAIL: shutdown did not wake blocked GPU frame preparation\n");
        return false;
    }
    return true;
}

bool drawThenTransferPresentCase(Harness &harness) {
    harness.begin();
    harness.gpu->Submit(spriteBatch(baseState(), 0.0f, 0.0f,
                                    kSurfaceWidth, kSurfaceHeight, rgba(0u, 0u, 0u, 0x80u)));
    harness.gpu->Flush();

    const uint32_t movieColor = rgba(0x20u, 0x90u, 0xe0u, 0x80u);
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = kFramePage << 5u;
    command.bitbltbuf.dbw = kFrameWidthBlocks;
    command.bitbltbuf.dpsm = GS_PSM_CT32;
    command.trxreg.rrw = kSurfaceWidth;
    command.trxreg.rrh = kSurfaceHeight;
    harness.gpu->BeginTransfer(command);
    std::vector<uint32_t> pixels(kSurfaceWidth * kSurfaceHeight, movieColor);
    harness.gpu->UploadImage(reinterpret_cast<const uint8_t *>(pixels.data()),
                             static_cast<uint32_t>(pixels.size() * sizeof(uint32_t)));

    GSPresentationRequest request{};
    request.pmode = 3u | (1ull << 5u) | (0x80ull << 8u);
    request.dispfb1 = request.dispfb2 = kFramePage | (static_cast<uint64_t>(kFrameWidthBlocks) << 9u);
    request.display1 = request.display2 = (static_cast<uint64_t>(kSurfaceWidth - 1u) << 32u) |
                                          (static_cast<uint64_t>(kSurfaceHeight - 1u) << 44u);
    const PresentationFrame frame = harness.gpu->Present(request);
    if (reportBackendError(harness, "draw then transfer present") || !frame.HasHostPixels())
        return false;
    for (size_t i = 0; i < frame.pixels.size(); i += 4u) {
        uint32_t got = 0u;
        std::memcpy(&got, frame.pixels.data() + i, sizeof(got));
        if ((got & 0xffffffu) != (movieColor & 0xffffffu)) {
            std::fprintf(stderr, "FAIL: draw then transfer present: got %08x expected %08x at pixel %zu\n",
                         got, movieColor, i / 4u);
            return false;
        }
    }
    // A partial upload can leave a pending patch on an otherwise valid target.
    harness.begin();
    harness.gpu->Submit(spriteBatch(baseState(), 0.0f, 0.0f, kSurfaceWidth, kSurfaceHeight,
                                    rgba(0u, 0u, 0u, 0x80u)));
    harness.gpu->Flush();
    command.trxpos.dsax = 7u;
    command.trxpos.dsay = 9u;
    command.trxreg.rrw = command.trxreg.rrh = 1u;
    harness.gpu->BeginTransfer(command);
    harness.gpu->UploadImage(reinterpret_cast<const uint8_t *>(&movieColor), sizeof(movieColor));
    const PresentationFrame patched = harness.gpu->Present(request);
    uint32_t pixel = 0u;
    if (reportBackendError(harness, "partial upload then present") || !patched.HasHostPixels())
        return false;
    std::memcpy(&pixel, patched.pixels.data() + (9u * patched.width + 7u) * 4u, 4u);
    if (harness.gpu->stats().gpuComposedPresents != 0u ||
        pixel != (movieColor | 0xff000000u)) {
        std::fprintf(stderr, "FAIL: display must consume a pending CPU patch: pixel=%08x GPU compositions=%llu\n",
                     pixel, static_cast<unsigned long long>(harness.gpu->stats().gpuComposedPresents));
        return false;
    }
    return true;
}

bool bilinearTexelCenterCase(Harness &harness) {
    harness.begin();
    constexpr uint32_t textureBase = 200u << 5u;
    const auto texel = [](uint32_t x, uint32_t y) {
        return rgba(x & 1u ? 0xe0u : 0x10u, y & 1u ? 0xd0u : 0x20u, 0x60u, 0x80u);
    };
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    for (uint32_t y = 0; y < 8u; ++y)
        for (uint32_t x = 0; x < 8u; ++x)
            writer.write(GS_PSM_CT32, textureBase, 1u, x, y, texel(x, y));
    auto state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.linearFilter = true;
    state.context.tex0.tbp0 = textureBase;
    state.context.tex0.tbw = 1u;
    state.context.tex0.psm = GS_PSM_CT32;
    state.context.tex0.tw = state.context.tex0.th = 3u;
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.context.clamp = 5u;
    state.textureWidth = state.textureHeight = 8u;
    auto batch = spriteBatch(state, 4, 4, 12, 12, rgba(0x80, 0x80, 0x80, 0x80));
    batch.vertices[0].u = batch.vertices[0].v = 8u;
    batch.vertices[1].u = batch.vertices[1].v = 8u * 16u + 8u;
    harness.gpu->Submit(batch);
    harness.finish();
    for (uint32_t y = 0; y < 8u; ++y)
        for (uint32_t x = 0; x < 8u; ++x)
            if (harness.gpuPixel(x + 4u, y + 4u) != texel(x, y)) {
                std::fprintf(stderr, "FAIL: bilinear texel center (%u,%u): got %08x expected %08x\n",
                    x, y, harness.gpuPixel(x + 4u, y + 4u), texel(x, y));
                return false;
            }
    return !reportBackendError(harness, "bilinear texel centers");
}

bool aliasedColorTargetsCase(Harness &harness) {
    harness.begin();
    GSDrawState state32 = baseState();
    GSDrawState state24 = state32;
    state24.context.frame.psm = GS_PSM_CT24;
    harness.submit(spriteBatch(state32, 0.0f, 0.0f, kSurfaceWidth, kSurfaceHeight,
                               rgba(0xa0u, 0x20u, 0x10u, 0x80u)));
    harness.submit(spriteBatch(state24, 8.0f, 8.0f, 24.0f, 24.0f,
                               rgba(0x10u, 0xb0u, 0x20u, 0u)));
    harness.submit(spriteBatch(state32, 32.0f, 8.0f, 48.0f, 24.0f,
                               rgba(0x20u, 0x10u, 0xc0u, 0x80u)));
    harness.finish();
    if (reportBackendError(harness, "aliased color targets"))
        return false;
    for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
        for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
            // Whole words: the CT24 high byte is part of what the CPU backend leaves in VRAM.
            const uint32_t got = harness.gpuPixel(x, y);
            const uint32_t want = harness.cpuPixel(x, y);
            if (got != want) {
                std::fprintf(stderr, "FAIL: aliased color targets: (%u,%u) got %08x expected %08x\n",
                             x, y, got, want);
                return false;
            }
        }
    }
    return true;
}

// CT24 keeps the high byte of each word in VRAM. No draw writes it, the texture
// carries it, and a resolve writes it back unchanged. The cases below compare
// the whole of VRAM with the CPU backend at 1x and 2x.
bool sameVramAsCpu(Harness &harness, const char *caseName, uint32_t scale) {
    if (reportBackendError(harness, caseName))
        return false;
    if (harness.snapshot != harness.cpuVram) {
        std::fprintf(stderr, "FAIL: %s scale=%u: VRAM differs from the CPU backend\n",
                     caseName, scale);
        return false;
    }
    return true;
}

bool ct24HighByteCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        harness.begin(0x5au);  // every byte 0x5a, so the high byte starts non-zero
        GSDrawState state = baseState();
        state.context.frame.psm = GS_PSM_CT24;
        // The vertex alpha of 0x80 must not reach the high byte.
        harness.submit(spriteBatch(state, 8.0f, 8.0f, 40.0f, 24.0f,
                                   rgba(0x10u, 0xb0u, 0x20u, 0x80u)));
        // FBMSK keeps the green byte: a partially masked CT24 write.
        GSDrawState masked = state;
        masked.context.frame.fbmsk = 0x0000ff00u;
        harness.submit(spriteBatch(masked, 20.0f, 12.0f, 56.0f, 32.0f,
                                   rgba(0xe0u, 0x40u, 0x90u, 0x10u)));
        harness.finish();
        if (!sameVramAsCpu(harness, "ct24 high byte", scale))
            return false;
        for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
            for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
                if ((harness.gpuPixel(x, y) >> 24u) != 0x5au) {
                    std::fprintf(stderr, "FAIL: ct24 high byte scale=%u: (%u,%u) lost its high byte\n",
                                 scale, x, y);
                    return false;
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// On a CT24 target Ad is the GS's 0x80, not the high byte the texture holds.
// (Cs - Cd) * Ad + Cd with Ad = 0x80 is exactly Cs.
bool ct24DestinationAlphaCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        harness.begin(0x5au);
        GSDrawState state = baseState();
        state.context.frame.psm = GS_PSM_CT24;
        state.prim.abe = true;
        state.context.alpha = 0x54u;  // A = Cs, B = Cd, C = Ad, D = Cd
        harness.submit(spriteBatch(state, 8.0f, 8.0f, 56.0f, 40.0f,
                                   rgba(0x30u, 0xa0u, 0x60u, 0x40u)));
        harness.finish();
        if (!sameVramAsCpu(harness, "ct24 destination alpha", scale))
            return false;
        for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
            for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
                if ((harness.gpuPixel(x, y) >> 24u) != 0x5au) {
                    std::fprintf(stderr, "FAIL: ct24 destination alpha scale=%u: (%u,%u) lost its high byte\n",
                                 scale, x, y);
                    return false;
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A CT24 clear writes colour bits over the scissor and FBMSK, as the CPU does,
// and leaves the high byte alone. A draw after it reads the cleared colour.
bool ct24ClearCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        for (uint32_t masked : {0u, 1u}) {
            harness.gpu->setResolutionScale(scale);
            harness.begin(0x5au);
            GSDrawState state = baseState();
            state.context.frame.psm = GS_PSM_CT24;
            // A draw first, so the clear has GPU-owned pixels to bring back.
            harness.submit(spriteBatch(state, 0.0f, 0.0f, 48.0f, 32.0f,
                                       rgba(0x12u, 0x34u, 0x56u, 0x80u)));
            auto clearContext = state.context;
            clearContext.frame.fbmsk = masked != 0u ? 0x000000ffu : 0u;
            harness.gpu->ClearFramebuffer(clearContext, rgba(0x80u, 0x40u, 0x20u, 0x00u));
            harness.cpu.ClearFramebuffer(clearContext, rgba(0x80u, 0x40u, 0x20u, 0x00u));
            harness.submit(spriteBatch(state, 16.0f, 16.0f, 80.0f, 56.0f,
                                       rgba(0x01u, 0x02u, 0x03u, 0x80u)));
            harness.finish();
            if (!sameVramAsCpu(harness, "ct24 clear", scale))
                return false;
            for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
                for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
                    if ((harness.gpuPixel(x, y) >> 24u) != 0x5au) {
                        std::fprintf(stderr, "FAIL: ct24 clear scale=%u masked=%u: (%u,%u) lost its high byte\n",
                                     scale, masked, x, y);
                        return false;
                    }
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A host write changes a CT24 target's high byte too. The next draw must
// refresh the texture with that byte rather than the one it held before.
bool ct24RefreshCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        harness.begin(0x5au);
        GSDrawState state = baseState();
        state.context.frame.psm = GS_PSM_CT24;
        harness.submit(spriteBatch(state, 0.0f, 0.0f, 64.0f, 32.0f,
                                   rgba(0x12u, 0x34u, 0x56u, 0x80u)));
        harness.gpu->Flush();
        harness.cpu.Flush();
        const uint32_t replacement = rgba(0xc0u, 0x40u, 0x10u, 0xc3u);
        harness.gpu->WriteVram(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks, 83, 51, replacement);
        harness.cpu.WriteVram(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks, 83, 51, replacement);
        harness.submit(spriteBatch(state, 72.0f, 40.0f, 96.0f, 56.0f,
                                   rgba(0x20u, 0x90u, 0x30u, 0x80u)));
        harness.finish();
        if (!sameVramAsCpu(harness, "ct24 refresh", scale))
            return false;
        if ((harness.gpuPixel(83, 51) >> 24u) != 0xc3u) {
            std::fprintf(stderr, "FAIL: ct24 refresh scale=%u: host-written high byte lost (got %02x)\n",
                         scale, harness.gpuPixel(83, 51) >> 24u);
            return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A CT24 view and a CT32 view of the same pages take each other's GPU-owned
// pages by copy, in either order. Neither may resolve before the readback, and
// the sprites leave part of each target to the import.
bool ct24CrossViewCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        for (uint32_t order : {0u, 1u}) {
            harness.gpu->setResolutionScale(scale);
            harness.begin(0x5au);
            GSDrawState first = baseState();
            GSDrawState second = baseState();
            first.context.frame.psm = order == 0u ? GS_PSM_CT24 : GS_PSM_CT32;
            second.context.frame.psm = order == 0u ? GS_PSM_CT32 : GS_PSM_CT24;
            harness.submit(spriteBatch(first, 8.0f, 8.0f, 56.0f, 40.0f,
                                       rgba(0x12u, 0x34u, 0x56u, 0x80u)));
            harness.submit(spriteBatch(second, 24.0f, 20.0f, 96.0f, 52.0f,
                                       rgba(0xa0u, 0x40u, 0x20u, 0x60u)));
            if (reportBackendError(harness, "ct24 cross view") ||
                harness.gpu->stats().colorResolves != 0u) {
                std::fprintf(stderr, "FAIL: ct24 cross view scale=%u order=%u: resolved before the readback\n",
                             scale, order);
                return false;
            }
            harness.finish();
            if (!sameVramAsCpu(harness, "ct24 cross view", scale))
                return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A CT32 target over one CT24 view and one CT16 view of the same pages. The CT24
// owner is copied on the GPU; the CT16 owner is not a whole-page CT32 view, so
// it is the one source that resolves.
bool ct24MixedViewsCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        harness.begin(0x5au);
        // The CT24 sprite stays in the second page row and the CT16 one in the
        // first, with a row to spare: a sprite's written bounds reach one row past
        // its edge, and that row must not make the two views share a page.
        GSDrawState state24 = baseState();
        state24.context.frame.psm = GS_PSM_CT24;
        harness.submit(spriteBatch(state24, 0.0f, 40.0f, 128.0f, 64.0f,
                                   rgba(0x12u, 0x34u, 0x56u, 0x80u)));
        GSDrawState state16 = baseState();
        state16.context.frame.psm = GS_PSM_CT16;
        harness.submit(spriteBatch(state16, 0.0f, 0.0f, 128.0f, 24.0f,
                                   rgba(0xc0u, 0x40u, 0x10u, 0x80u)));
        GSDrawState state32 = baseState();
        harness.submit(spriteBatch(state32, 4.0f, 4.0f, 60.0f, 28.0f,
                                   rgba(0x20u, 0x90u, 0x30u, 0x80u)));
        if (reportBackendError(harness, "ct24 mixed views") ||
            harness.gpu->stats().colorResolves != 1u) {
            std::fprintf(stderr, "FAIL: ct24 mixed views scale=%u: expected one resolve (the CT16 view)\n",
                         scale);
            return false;
        }
        harness.finish();
        if (!sameVramAsCpu(harness, "ct24 mixed views", scale))
            return false;
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// One host IMAGE transfer into the frame page, applied to the GPU backend and to
// the CPU backend alike. `blockOffset` moves the destination base in 256-byte
// blocks from the page's first block. A non-zero `bytes` stops the transfer early.
void hostImage(Harness &harness, uint32_t psm, uint32_t blockOffset, uint32_t x, uint32_t y,
               uint32_t width, uint32_t height, uint8_t seed, uint32_t bytes = 0u) {
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = (kFramePage << 5u) + blockOffset;
    command.bitbltbuf.dbw = static_cast<uint8_t>(kFrameWidthBlocks);
    command.bitbltbuf.dpsm = static_cast<uint8_t>(psm);
    command.trxpos.dsax = static_cast<uint16_t>(x);
    command.trxpos.dsay = static_cast<uint16_t>(y);
    command.trxreg.rrw = static_cast<uint16_t>(width);
    command.trxreg.rrh = static_cast<uint16_t>(height);
    // Z24 and CT24 pack three bytes a pixel, CT16 and CT16S two.
    const uint32_t bitsPerPixel =
        psm == GS_PSM_CT32 ? 32u
        : (psm == GS_PSM_Z24 || psm == GS_PSM_CT24) ? 24u
        : (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) ? 16u
        : (psm == GS_PSM_T8H ? 8u : 4u);
    std::vector<uint8_t> payload(size_t(width) * height * bitsPerPixel / 8u);
    if (bytes != 0u)
        payload.resize(std::min<size_t>(payload.size(), bytes));
    for (size_t i = 0u; i < payload.size(); ++i)
        payload[i] = static_cast<uint8_t>(seed + i * 29u);
    harness.gpu->BeginTransfer(command);
    harness.cpu.BeginTransfer(command);
    for (size_t offset = 0u; offset < payload.size();) {
        const size_t count = std::min<size_t>(71u, payload.size() - offset);
        harness.gpu->UploadImage(payload.data() + offset, static_cast<uint32_t>(count));
        offset += count;
    }
    // The CPU backend drops the bytes of a pixel that a call ends inside, where
    // the GPU transfer engine carries them into the next call. The CPU therefore
    // takes the whole image in one call; the GPU keeps the 71-byte slices above.
    harness.cpu.UploadImage(payload.data(), static_cast<uint32_t>(payload.size()));
}

// Host writes into pages the GPU owns as CT24: T8H, T4HL and T4HH uploads and a
// partial CT32 upload land on VRAM the CT24 texture holds. A draw before and
// after must leave all of VRAM as the CPU backend does, at 1x and 2x.
bool ct24HostWriteCase(Harness &harness) {
    struct Upload {
        uint32_t psm;
        uint32_t blockOffset;
        uint32_t x;
        uint32_t y;
        uint32_t width;
        uint32_t height;
    };
    // The CT32 partial sits 28 blocks into the page, as hostPatchOwnershipCase
    // places its partial. A base on the page boundary takes a different patch path.
    const std::array<Upload, 4> uploads{{
        {GS_PSM_T8H, 0u, 8u, 8u, 16u, 16u},
        {GS_PSM_T4HL, 0u, 40u, 16u, 16u, 16u},
        {GS_PSM_T4HH, 0u, 16u, 40u, 32u, 8u},
        {GS_PSM_CT32, 28u, 3u, 5u, 13u, 11u},
    }};
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (const Upload &upload : uploads) {
            harness.begin(0x5au);
            GSDrawState state = baseState();
            state.context.frame.psm = GS_PSM_CT24;
            harness.submit(spriteBatch(state, 0.0f, 0.0f, 128.0f, 64.0f,
                                       rgba(0x12u, 0x34u, 0x56u, 0x80u)));
            hostImage(harness, upload.psm, upload.blockOffset, upload.x, upload.y,
                      upload.width, upload.height, 0x21u);
            harness.submit(spriteBatch(state, 20.0f, 12.0f, 100.0f, 50.0f,
                                       rgba(0x90u, 0x30u, 0xc0u, 0x80u)));
            harness.finish();
            const std::string name = "ct24 host write psm=" + std::to_string(upload.psm) +
                                     " block=" + std::to_string(upload.blockOffset);
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A full-page T8H upload writes only the high byte of each CT32 word, a Z24
// upload only the low 24 bits, and T4HL and T4HH only their four index bits, so
// none of them replaces the colour the GPU owns on that page. Over a CT24 or CT32
// page, a draw before and after must leave all of VRAM as the CPU backend does,
// at 1x and 2x.
bool fullPageHostWriteCase(Harness &harness) {
    struct Upload {
        uint32_t frame;  // PSM of the colour page the GPU owns
        uint32_t psm;    // PSM of the host upload over it
    };
    const std::array<Upload, 5> uploads{{
        {GS_PSM_CT24, GS_PSM_T8H},
        {GS_PSM_CT32, GS_PSM_T8H},
        {GS_PSM_CT32, GS_PSM_Z24},
        {GS_PSM_CT32, GS_PSM_T4HL},
        {GS_PSM_CT32, GS_PSM_T4HH},
    }};
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (const Upload &upload : uploads) {
            harness.begin(0x5au);
            GSDrawState state = baseState();
            state.context.frame.psm = upload.frame;
            harness.submit(spriteBatch(state, 0.0f, 0.0f, 128.0f, 64.0f,
                                       rgba(0x12u, 0x34u, 0x56u, 0x80u)));
            // 64x32 at (0,0): exactly the first page of the frame.
            hostImage(harness, upload.psm, 0u, 0u, 0u, 64u, 32u, 0x21u);
            harness.submit(spriteBatch(state, 20.0f, 12.0f, 100.0f, 50.0f,
                                       rgba(0x90u, 0x30u, 0xc0u, 0x80u)));
            harness.finish();
            const std::string name = "full page host write frame=" + std::to_string(upload.frame) +
                                     " psm=" + std::to_string(upload.psm);
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A CT24 host write over a page whose alpha a CT32 draw, or a GPU copy, wrote on the GPU.
// A CT24 write keeps the high byte, so that alpha lives only on the GPU until a resolve: a
// write covering a page whole keeps it there, and a partial one resolves the page first.
// Each variant counts the colour resolves its draws and writes make, read before the
// readback, and the variants that copy or interrupt a write also count those. At 1x and 2x,
// VRAM must then match the CPU backend's.
//   0  draw, whole-page write, draw                               -> 0 resolves
//   1  draw, draw on the next page, GPU copy of the first onto it,
//      whole-page write there, draw                               -> 0 resolves, 1 local copy
//   2  draw, partial write, draw                                  -> 1 resolve
//   3  draw, whole-page write                                     -> 0 resolves
//   4  draw over 32x16, whole 128x64 write                        -> 0 resolves
//   5  draw over 128x16, 96x32 write                              -> 1 resolve
//   6  CT24 draw, a CT32 page copied onto the CT24 page, whole-
//      page CT24 write, draw                                      -> 0 resolves, 1 local copy
//   7  half a page written (3072 bytes), sprite on another page   -> 0 resolves, 1 interrupted write
//   8  draw, whole-page CT24 write, 16x8 CT32 write inside it, draw -> 0 resolves
//   9  draw over 32x16, whole 128x64 CT24 write, 64x64 CT16 write,
//      six 8x8 draws                                              -> 0 resolves
//   10 draw over 32x16, whole 128x64 CT24 write, 64x64 CT16 write,
//      a CT16 draw of 128x128 (scissor y 0..127), a 16x16 draw     -> 0 resolves
bool ct24AlphaHostWriteCase(Harness &harness) {
    constexpr uint32_t kCopyBlockOffset = 32u;      // the page after the frame's first one
    constexpr uint32_t kSourceBlockOffset = 512u;   // a page the frame never draws into
    constexpr uint32_t kUnchecked = ~0u;
    const uint32_t drawColour = rgba(0x12u, 0x34u, 0x56u, 0x80u);
    const uint32_t laterColour = rgba(0x90u, 0x30u, 0xc0u, 0x80u);
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (uint32_t variant : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u}) {
            harness.begin(0x5au);
            GSDrawState state = baseState();
            if (variant == 6u)
                state.context.frame.psm = GS_PSM_CT24;
            // Alpha 0x80 on the draws: the high byte the CPU backend holds is 0x80, not 0x5a.
            uint32_t resolves = 0u;
            uint32_t localCopies = kUnchecked;
            uint32_t interrupted = kUnchecked;
            if (variant == 7u) {
                hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, 64u, 32u, 0x21u, 3072u);
                harness.submit(spriteBatch(state, 72.0f, 40.0f, 96.0f, 56.0f, laterColour));
                interrupted = 1u;
            } else {
                if (variant == 4u || variant == 9u || variant == 10u)
                    harness.submit(spriteBatch(state, 0.0f, 0.0f, 32.0f, 16.0f, drawColour));
                else if (variant == 5u)
                    harness.submit(spriteBatch(state, 0.0f, 0.0f, 128.0f, 16.0f, drawColour));
                else
                    harness.submit(spriteBatch(state, 0.0f, 0.0f, 64.0f, 32.0f, drawColour));
                bool finalDraw = variant == 0u || variant == 1u || variant == 2u || variant == 6u ||
                                 variant == 8u;
                if (variant == 1u) {
                    // The next page is drawn first, so the GPU owns it when the copy lands there.
                    harness.submit(spriteBatch(state, 64.0f, 0.0f, 128.0f, 32.0f,
                                               rgba(0x40u, 0x80u, 0xa0u, 0x20u)));
                    GSTransferCommand copy{};
                    copy.direction = 2u;
                    copy.bitbltbuf.sbp = kFramePage << 5u;
                    copy.bitbltbuf.sbw = kFrameWidthBlocks;
                    copy.bitbltbuf.spsm = GS_PSM_CT32;
                    copy.bitbltbuf.dbp = (kFramePage << 5u) + kCopyBlockOffset;
                    copy.bitbltbuf.dbw = kFrameWidthBlocks;
                    copy.bitbltbuf.dpsm = GS_PSM_CT32;
                    copy.trxreg.rrw = 64u;
                    copy.trxreg.rrh = 32u;
                    harness.gpu->BeginTransfer(copy);
                    harness.cpu.BeginTransfer(copy);
                    localCopies = 1u;
                    hostImage(harness, GS_PSM_CT24, kCopyBlockOffset, 0u, 0u, 64u, 32u, 0x21u);
                } else if (variant == 6u) {
                    // A CT32 page written elsewhere, copied onto the CT24 page: its alpha is the GPU's.
                    hostImage(harness, GS_PSM_CT32, kSourceBlockOffset, 0u, 0u, 64u, 32u, 0x21u);
                    GSTransferCommand copy{};
                    copy.direction = 2u;
                    copy.bitbltbuf.sbp = (kFramePage << 5u) + kSourceBlockOffset;
                    copy.bitbltbuf.sbw = kFrameWidthBlocks;
                    copy.bitbltbuf.spsm = GS_PSM_CT32;
                    copy.bitbltbuf.dbp = kFramePage << 5u;
                    copy.bitbltbuf.dbw = kFrameWidthBlocks;
                    copy.bitbltbuf.dpsm = GS_PSM_CT32;
                    copy.trxreg.rrw = 64u;
                    copy.trxreg.rrh = 32u;
                    harness.gpu->BeginTransfer(copy);
                    harness.cpu.BeginTransfer(copy);
                    localCopies = 1u;
                    hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, 64u, 32u, 0x21u);
                } else if (variant == 2u) {
                    hostImage(harness, GS_PSM_CT24, 0u, 3u, 5u, 40u, 16u, 0x21u);
                } else if (variant == 4u) {
                    hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, 128u, 64u, 0x21u);
                } else if (variant == 5u) {
                    hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, 96u, 32u, 0x21u);
                } else if (variant == 8u) {
                    hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, 64u, 32u, 0x21u);
                    hostImage(harness, GS_PSM_CT32, 0u, 8u, 4u, 16u, 8u, 0x63u);
                } else if (variant == 9u || variant == 10u) {
                    hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, 128u, 64u, 0x21u);
                    hostImage(harness, GS_PSM_CT16, 0u, 0u, 0u, 64u, 64u, 0x47u);
                } else {
                    hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, 64u, 32u, 0x21u);
                }
                if (variant == 2u || variant == 5u)
                    resolves = 1u;
                if (finalDraw)
                    harness.submit(spriteBatch(state, 20.0f, 12.0f, 100.0f, 50.0f, laterColour));
                if (variant == 9u) {
                    // Six 8x8 draws, spread over the 128x64 frame.
                    const std::array<std::array<float, 2>, 6> origins{{
                        {64.0f, 0.0f}, {118.0f, 22.0f}, {0.0f, 32.0f},
                        {54.0f, 54.0f}, {64.0f, 32.0f}, {118.0f, 54.0f},
                    }};
                    for (const auto &origin : origins)
                        harness.submit(spriteBatch(state, origin[0], origin[1], origin[0] + 8.0f,
                                                   origin[1] + 8.0f, laterColour));
                }
                if (variant == 10u) {
                    // A CT16 draw over the whole frame, then a CT32 draw of 16x16.
                    GSDrawState ct16 = state;
                    ct16.context.frame.psm = GS_PSM_CT16;
                    ct16.context.scissor.y1 = 127;
                    harness.submit(spriteBatch(ct16, 0.0f, 0.0f, 128.0f, 128.0f,
                                               rgba(40u, 80u, 120u, 128u)));
                    harness.submit(spriteBatch(state, 0.0f, 0.0f, 16.0f, 16.0f, drawColour));
                }
            }
            harness.gpu->Flush();
            harness.cpu.Flush();
            const auto stats = harness.gpu->stats();
            const std::string name = "ct24 alpha host write variant=" + std::to_string(variant) +
                                     " scale=" + std::to_string(scale);
            if (reportBackendError(harness, name.c_str()) || stats.colorResolves != resolves ||
                (localCopies != kUnchecked && stats.gpuLocalCopies != localCopies) ||
                (interrupted != kUnchecked && stats.interruptedCoveredTransfers != interrupted)) {
                std::fprintf(stderr,
                             "FAIL: %s: resolves=%llu (expected %u) localCopies=%llu interrupted=%llu\n",
                             name.c_str(), static_cast<unsigned long long>(stats.colorResolves),
                             resolves, static_cast<unsigned long long>(stats.gpuLocalCopies),
                             static_cast<unsigned long long>(stats.interruptedCoveredTransfers));
                return false;
            }
            harness.finish();
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// Three targets whose pages overlap. P is 128x128 at kFramePage. T, a 64x32 target
// at kFramePage+4 (kFramePage+3 in variant 4), lies inside P's pages, and D is a
// 128x64 target of its own. While T owns that page on the GPU, P's local copy of it
// is stale, so each read of P must bring the page back first: a texture sample of
// P, a copy out of P, a readback of T, or a presentation of P.
//   0  P, T and D drawn, local copy P->D 128x32, P sampled whole  -> 0 resolves, 1 local copy
//   1  as 0, with the copy D->P 128x32 instead                    -> 0 resolves, 1 local copy
//   2  as 0, a readback of T's page before the sample              -> 1 resolve
//   3  as 0, the copy repeated five times; the refreshed pixels
//      after the five equal those after the first                  -> 0 resolves, 5 local copies
//   4  P drawn over its first row of pages only; T drawn at kFramePage+3
//      after it; copy D (64x64, a one-page stride) onto kFramePage+1,
//      whose bounding box reaches T's page without writing it; then that
//      page read back, and P sampled                              -> 1 resolve, 1 local copy
//   5  as 0 with no sample; P presented at 128x64, which composes on
//      the GPU with no resolve, then at 128x96, whose pixel (10,70) is
//      T's colour, read back by the CPU for each circuit          -> 2 resolves, 1 local copy
//   6  as 0, P drawn 80 rows; the sampling target starts at page kFramePage+6,
//      shares P's last pages, which nothing owns, and draws below them -> 0 resolves, 1 local copy
// At 1x and 2x, VRAM must match the CPU backend's. Failures accumulate across the variants.
bool thirdOwnerStalePagesCase(Harness &harness) {
    constexpr uint32_t kSamplePage = 64u;                    // the target that samples P
    constexpr uint32_t kDestinationPage = kFramePage + 16u;  // D
    const uint32_t colourP = rgba(0x30u, 0x60u, 0x90u, 0x80u);
    const uint32_t colourT = rgba(0xa0u, 0x20u, 0x10u, 0x80u);
    const uint32_t colourD = rgba(0x70u, 0x10u, 0x50u, 0x80u);
    const uint32_t neutral = rgba(0x80u, 0x80u, 0x80u, 0x80u);

    // A CT32 target of the given page, scissored to width x height.
    const auto target = [](uint32_t page, uint32_t width, uint32_t height) {
        GSDrawState state = baseState();
        state.context.frame.fbp = page;
        state.context.frame.fbw = kFrameWidthBlocks;
        state.context.frame.psm = GS_PSM_CT32;
        state.context.scissor.x1 = static_cast<uint16_t>(width - 1u);
        state.context.scissor.y1 = static_cast<uint16_t>(height - 1u);
        return state;
    };
    const auto localCopy = [&](uint32_t sourcePage, uint32_t sourceStride, uint32_t destPage,
                               uint32_t destStride, uint32_t width, uint32_t height) {
        GSTransferCommand copy{};
        copy.direction = 2u;
        copy.bitbltbuf.sbp = sourcePage << 5u;
        copy.bitbltbuf.sbw = static_cast<uint8_t>(sourceStride);
        copy.bitbltbuf.spsm = GS_PSM_CT32;
        copy.bitbltbuf.dbp = destPage << 5u;
        copy.bitbltbuf.dbw = static_cast<uint8_t>(destStride);
        copy.bitbltbuf.dpsm = GS_PSM_CT32;
        copy.trxreg.rrw = static_cast<uint16_t>(width);
        copy.trxreg.rrh = static_cast<uint16_t>(height);
        harness.gpu->BeginTransfer(copy);
        harness.cpu.BeginTransfer(copy);
    };
    // P sampled, nearest and decal, into a target of its own: whole (128x128), or with
    // beside set, P's rows 64..96 into a 128x64 target at kFramePage+6. FST coordinates
    // are in 1/16 texel: 8 starts half a texel in, and 128*16+8 is half a texel past the
    // last column.
    const auto sampleP = [&](bool beside) {
        GSDrawState state = beside ? target(kFramePage + 6u, 128u, 64u)
                                   : target(kSamplePage, 128u, 128u);
        state.prim.tme = true;
        state.prim.fst = true;
        state.context.tex0.tbp0 = kFramePage << 5u;
        state.context.tex0.tbw = static_cast<uint8_t>(kFrameWidthBlocks);
        state.context.tex0.psm = GS_PSM_CT32;
        state.context.tex0.tw = 7u;
        state.context.tex0.th = 7u;
        state.context.tex0.tfx = 1u;
        state.context.tex0.tcc = 1u;
        state.textureWidth = 128u;
        state.textureHeight = 128u;
        GSPrimitiveBatch batch{};
        batch.vertexCount = 2u;
        batch.vertices[0] = vertex(0.0f, beside ? 32.0f : 0.0f, 1u, neutral);
        batch.vertices[1] = vertex(128.0f, beside ? 64.0f : 128.0f, 1u, neutral);
        batch.vertices[0].u = 8u;
        batch.vertices[0].v = static_cast<uint16_t>(beside ? 64u * 16u + 8u : 8u);
        batch.vertices[1].u = static_cast<uint16_t>(128u * 16u + 8u);
        batch.vertices[1].v = static_cast<uint16_t>(beside ? 96u * 16u + 8u : 128u * 16u + 8u);
        batch.state = state;
        batch.state.prim.type = GS_PRIM_SPRITE;
        harness.submit(batch);
    };
    const auto presentP = [&](uint32_t width, uint32_t height) {
        GSPresentationRequest request{};
        request.pmode = 3u | (1ull << 5u) | (0x80ull << 8u);
        request.dispfb1 = request.dispfb2 = kFramePage | (static_cast<uint64_t>(kFrameWidthBlocks) << 9u);
        request.display1 = request.display2 = (static_cast<uint64_t>(width - 1u) << 32u) |
                                              (static_cast<uint64_t>(height - 1u) << 44u);
        return harness.gpu->Present(request);
    };

    uint32_t failures = 0u;
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (uint32_t variant = 0u; variant <= 6u; ++variant) {
            const uint32_t thirdPage = kFramePage + (variant == 4u ? 3u : 4u);
            const std::string name = "third owner stale pages variant=" + std::to_string(variant) +
                                     " scale=" + std::to_string(scale);
            bool runOk = true;
            auto report = [&](const std::string &reason) {
                std::fprintf(stderr, "FAIL: %s: %s\n", name.c_str(), reason.c_str());
                runOk = false;
            };
            harness.begin();
            // In variant 4 P draws only its first row of pages. In variant 6 P draws 80 rows, not
            // 96: 96 gives P 97 rows of pixels through the sprite's one-pixel slack, which claims
            // the pages the sampling target shares. A whole-P draw would give P the page the copy's
            // bounding box reaches, and the copy would then claim nothing new.
            const float pHeight = variant == 4u ? 32.0f : variant == 6u ? 80.0f : 128.0f;
            harness.submit(spriteBatch(target(kFramePage, 128u, 128u), 0.0f, 0.0f, 128.0f, pHeight, colourP));
            harness.submit(spriteBatch(target(thirdPage, 128u, 32u), 0.0f, 0.0f, 64.0f, 32.0f, colourT));
            harness.submit(spriteBatch(target(kDestinationPage, 128u, 64u), 0.0f, 0.0f, 128.0f, 64.0f, colourD));

            uint32_t resolves = 0u;
            uint32_t localCopies = 1u;
            if (variant == 4u) {
                // The copy's bounding box reaches T's first page, which nothing has drawn.
                localCopy(kDestinationPage, kFrameWidthBlocks, kFramePage + 1u, 1u, 64u, 64u);
                resolves = 1u; // the readback below
            } else if (variant == 1u) {
                localCopy(kDestinationPage, kFrameWidthBlocks, kFramePage, kFrameWidthBlocks, 128u, 32u);
            } else {
                localCopy(kFramePage, kFrameWidthBlocks, kDestinationPage, kFrameWidthBlocks, 128u, 32u);
                if (variant == 3u) {
                    harness.gpu->Flush();
                    const uint64_t refreshedAfterFirst = harness.gpu->stats().refreshedPixels;
                    for (uint32_t repeat = 1u; repeat < 5u; ++repeat)
                        localCopy(kFramePage, kFrameWidthBlocks, kDestinationPage, kFrameWidthBlocks, 128u, 32u);
                    harness.gpu->Flush();
                    const uint64_t refreshedAfterFive = harness.gpu->stats().refreshedPixels;
                    if (refreshedAfterFive != refreshedAfterFirst)
                        report("refreshed pixels after five copies " + std::to_string(refreshedAfterFive) +
                               ", after the first " + std::to_string(refreshedAfterFirst));
                    localCopies = 5u;
                }
            }
            if (variant == 4u) // reads the page the copy's box reaches, before P is sampled
                harness.gpu->ReadVram(GS_PSM_CT32, thirdPage << 5u, kFrameWidthBlocks, 10u, 10u);
            if (variant == 2u) {
                // A readback of T's page resolves it before P is sampled.
                harness.gpu->ReadVram(GS_PSM_CT32, thirdPage << 5u, kFrameWidthBlocks, 10u, 10u);
                resolves = 1u;
            }
            if (variant != 5u) {
                sampleP(variant == 6u);
            } else {
                // The 128x96 display covers T's page, which the CPU read of each circuit
                // resolves: two resolves in all. Before that and the 128x64 display, none.
                resolves = 2u;
                harness.gpu->Flush();
                if (harness.gpu->stats().colorResolves != 0u)
                    report("resolves before the presentations=" +
                           std::to_string(harness.gpu->stats().colorResolves) + " (expected 0)");
                const uint64_t composedBefore = harness.gpu->stats().gpuComposedPresents;
                const PresentationFrame shortFrame = presentP(128u, 64u);
                if (reportBackendError(harness, name.c_str()) || !shortFrame.HasHostPixels())
                    report("presentation at 128x64 produced no host pixels");
                else if (harness.gpu->stats().gpuComposedPresents != composedBefore + 1u)
                    report("presentation at 128x64 was not composed on the GPU");
                if (harness.gpu->stats().colorResolves != 0u)
                    report("resolves after the 128x64 presentation=" +
                           std::to_string(harness.gpu->stats().colorResolves) + " (expected 0)");
                const PresentationFrame tall = presentP(128u, 96u);
                const size_t offset = (size_t(70u * scale) * tall.width + 10u * scale) * 4u;
                if (reportBackendError(harness, name.c_str()) || !tall.HasHostPixels() ||
                    offset + 4u > tall.pixels.size()) {
                    report("presentation at 128x96 produced no host pixels");
                } else {
                    uint32_t pixel = 0u;
                    std::memcpy(&pixel, tall.pixels.data() + offset, 4u);
                    if ((pixel & 0xffffffu) != (colourT & 0xffffffu))
                        report("presentation at 128x96 shows " + std::to_string(pixel & 0xffffffu) +
                               " at (10,70), not T's colour");
                }
                if (harness.gpu->stats().colorResolves != resolves)
                    report("resolves after the 128x96 presentation=" +
                           std::to_string(harness.gpu->stats().colorResolves) + " (expected 2)");
            }
            harness.gpu->Flush();
            harness.cpu.Flush();
            const auto stats = harness.gpu->stats();
            if (reportBackendError(harness, name.c_str()))
                runOk = false;
            if (stats.colorResolves != resolves || stats.gpuLocalCopies != localCopies)
                report("resolves=" + std::to_string(stats.colorResolves) + " (expected " +
                       std::to_string(resolves) + ") local copies=" +
                       std::to_string(stats.gpuLocalCopies) + " (expected " +
                       std::to_string(localCopies) + ")");
            harness.finish();
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                runOk = false;
            if (!runOk)
                ++failures;
        }
    }
    harness.gpu->setResolutionScale(1u);
    if (failures != 0u) {
        std::fprintf(stderr, "FAIL: third owner stale pages: %u of 14 runs failed\n", failures);
        return false;
    }
    return true;
}

// A GPU local copy whose source or destination pages more than one GPU surface owns, none of
// them holding all of that side. Such a copy used to resolve both sides to local memory before
// it ran. Now each side is merged into one native owner by GPU page copies, and the copy runs
// on the GPU: no colour resolve may happen before the readback, and a later readback of the
// destination and the finish must leave VRAM as the CPU backend does.
//   0  source pages held by two surfaces, destination by one
//   1  source and destination pages each held by two surfaces
//   2  source held by one surface, destination by two
//   3  each side held by one surface: the copy already ran on the GPU (control)
bool localCopyMergedOwnersCase(Harness &harness) {
    constexpr uint32_t kSourceBase = kFramePage;             // pages 32 and 33
    constexpr uint32_t kSourceSecond = kFramePage + 1u;      // 33: its own surface in variants 0 and 1
    constexpr uint32_t kDestinationBase = kFramePage + 4u;   // pages 36 and 37
    constexpr uint32_t kDestinationSecond = kFramePage + 5u; // 37: its own surface in variants 1 and 2
    const uint32_t drawColour = rgba(0x12u, 0x34u, 0x56u, 0x80u);
    const uint32_t otherColour = rgba(0x40u, 0x80u, 0xa0u, 0x20u);
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (uint32_t variant : {0u, 1u, 2u, 3u}) {
            harness.begin(0x5au);
            const bool sourceTwo = variant == 0u || variant == 1u;
            const bool destinationTwo = variant == 1u || variant == 2u;
            GSDrawState state = baseState();
            // Each draw covers one whole 64x32 page, so every page is owned by the surface drawn into it.
            GSDrawState source = state;
            source.context.frame.fbp = kSourceBase;
            harness.submit(spriteBatch(source, 0.0f, 0.0f, 64.0f, 32.0f, drawColour));
            if (sourceTwo) {
                GSDrawState second = state;
                second.context.frame.fbp = kSourceSecond;
                harness.submit(spriteBatch(second, 0.0f, 0.0f, 64.0f, 32.0f, otherColour));
            }
            GSDrawState destination = state;
            destination.context.frame.fbp = kDestinationBase;
            harness.submit(spriteBatch(destination, 0.0f, 0.0f, 64.0f, 32.0f, rgba(0x90u, 0x30u, 0xc0u, 0x80u)));
            if (destinationTwo) {
                GSDrawState second = state;
                second.context.frame.fbp = kDestinationSecond;
                harness.submit(spriteBatch(second, 0.0f, 0.0f, 64.0f, 32.0f, rgba(0x20u, 0x60u, 0x10u, 0x80u)));
            }
            // A 128x32 copy: source pages 32-33 onto destination pages 36-37.
            GSTransferCommand copy{};
            copy.direction = 2u;
            copy.bitbltbuf.sbp = kSourceBase << 5u;
            copy.bitbltbuf.sbw = kFrameWidthBlocks;
            copy.bitbltbuf.spsm = GS_PSM_CT32;
            copy.bitbltbuf.dbp = kDestinationBase << 5u;
            copy.bitbltbuf.dbw = kFrameWidthBlocks;
            copy.bitbltbuf.dpsm = GS_PSM_CT32;
            copy.trxreg.rrw = 128u;
            copy.trxreg.rrh = 32u;
            harness.gpu->BeginTransfer(copy);
            harness.cpu.BeginTransfer(copy);
            harness.submit(spriteBatch(destination, 20.0f, 12.0f, 100.0f, 30.0f, otherColour));
            harness.gpu->Flush();
            harness.cpu.Flush();
            const auto stats = harness.gpu->stats();
            const std::string name = "local copy merged owners variant=" + std::to_string(variant) +
                                     " scale=" + std::to_string(scale);
            if (reportBackendError(harness, name.c_str()) || stats.colorResolves != 0u ||
                stats.gpuLocalCopies != 1u) {
                std::fprintf(stderr,
                             "FAIL: %s: colour resolves before the readback=%llu (expected 0) "
                             "local copies=%llu (expected 1)\n",
                             name.c_str(), static_cast<unsigned long long>(stats.colorResolves),
                             static_cast<unsigned long long>(stats.gpuLocalCopies));
                return false;
            }
            // Reading the destination back is a resolve; its pixel must match the CPU backend's.
            const uint32_t readBase = kDestinationBase << 5u;
            for (uint32_t x : {10u, 70u, 100u}) {
                const uint32_t gpuValue = harness.gpu->ReadVram(GS_PSM_CT32, readBase, kFrameWidthBlocks, x, 10u);
                const uint32_t cpuValue = harness.cpu.ReadVram(GS_PSM_CT32, readBase, kFrameWidthBlocks, x, 10u);
                if (gpuValue != cpuValue) {
                    std::fprintf(stderr, "FAIL: %s: destination pixel %u reads %08x, the CPU backend %08x\n",
                                 name.c_str(), x, gpuValue, cpuValue);
                    return false;
                }
            }
            harness.finish();
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A GPU local copy between a 128x128 owner P (pages 32..39) and a 128x32 surface D (pages 48
// and 49), while other GPU surfaces own pages inside P's extent. T (CT32, page 36) is a third
// owner that is not a side of the copy. S (page 33) is the second owner of the copy's side in
// the variants that name it. Merging that side imports the pages it lacks from the other
// owners, and the owner's upload region must keep the pages a third surface still holds: local
// memory does not hold them, so an upload there would write stale content. P is then sampled
// whole as a texture over FBP 64, and VRAM must match the CPU backend's.
//   0  B->D with S
//   1  B->D without S
//   2  D->B with S: the destination pages are held by P and S
//   3  D->B without S
//   4  B->D with S, and T2 (CT16) at T's base, an alias of T on the same pages
// Variants 0-3 also require exactly one GPU local copy and no colour resolve before the
// readback. Every variant requires the VRAM to match the CPU backend's.
bool localCopyThirdOwnerCase(Harness &harness) {
    constexpr uint32_t kOwnerBase = kFramePage;              // P: pages 32..39
    constexpr uint32_t kSecondBase = kFramePage + 1u;        // S: page 33
    constexpr uint32_t kThirdBase = kFramePage + 4u;         // T: page 36
    constexpr uint32_t kDestinationBase = kFramePage + 16u;  // D: pages 48 and 49
    constexpr uint32_t kSampleBase = 64u;                    // the textured sprite's target
    const uint32_t ownerColour = rgba(0x12u, 0x34u, 0x56u, 0x80u);
    const uint32_t secondColour = rgba(0x40u, 0x80u, 0xa0u, 0x20u);
    const uint32_t thirdColour = rgba(0xa0u, 0x20u, 0x10u, 0x80u);
    const uint32_t aliasColour = rgba(0x30u, 0xc0u, 0x50u, 0x80u);
    const uint32_t destinationColour = rgba(0x90u, 0x30u, 0xc0u, 0x80u);
    // A draw state on one surface, its scissor cut to the rows `bottom` (inclusive) of it.
    auto surfaceState = [](uint32_t fbp, uint32_t psm, uint32_t bottom) {
        GSDrawState state = baseState();
        state.context.frame.fbp = fbp;
        state.context.frame.psm = static_cast<uint8_t>(psm);
        state.context.scissor = {0u, 127u, 0u, static_cast<uint16_t>(bottom)};
        return state;
    };
    bool ok = true;
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (uint32_t variant : {0u, 1u, 2u, 3u, 4u}) {
            const std::string name = "local copy third owner variant=" + std::to_string(variant) +
                                     " scale=" + std::to_string(scale);
            const bool withSecond = variant == 0u || variant == 2u || variant == 4u;
            const bool fromOwner = variant == 0u || variant == 1u || variant == 4u;
            harness.begin(0x5au);
            // P: the whole 128x128 owner.
            harness.submit(spriteBatch(surfaceState(kOwnerBase, GS_PSM_CT32, 127u),
                                       0.0f, 0.0f, 128.0f, 128.0f, ownerColour));
            // T: the third owner, inside P's extent.
            harness.submit(spriteBatch(surfaceState(kThirdBase, GS_PSM_CT32, 31u),
                                       0.0f, 0.0f, 64.0f, 32.0f, thirdColour));
            if (variant == 4u) {
                harness.submit(spriteBatch(surfaceState(kThirdBase, GS_PSM_CT16, 63u),
                                           0.0f, 0.0f, 64.0f, 64.0f, aliasColour));
            }
            if (withSecond) {
                harness.submit(spriteBatch(surfaceState(kSecondBase, GS_PSM_CT32, 31u),
                                           0.0f, 0.0f, 64.0f, 32.0f, secondColour));
            }
            // D: the other side of the copy.
            harness.submit(spriteBatch(surfaceState(kDestinationBase, GS_PSM_CT32, 31u),
                                       0.0f, 0.0f, 128.0f, 32.0f, destinationColour));
            // A 128x32 local copy: pages B..B+1 onto D, or D onto B.
            GSTransferCommand copy{};
            copy.direction = 2u;
            copy.bitbltbuf.sbp = (fromOwner ? kOwnerBase : kDestinationBase) << 5u;
            copy.bitbltbuf.sbw = kFrameWidthBlocks;
            copy.bitbltbuf.spsm = GS_PSM_CT32;
            copy.bitbltbuf.dbp = (fromOwner ? kDestinationBase : kOwnerBase) << 5u;
            copy.bitbltbuf.dbw = kFrameWidthBlocks;
            copy.bitbltbuf.dpsm = GS_PSM_CT32;
            copy.trxreg.rrw = 128u;
            copy.trxreg.rrh = 32u;
            harness.gpu->BeginTransfer(copy);
            harness.cpu.BeginTransfer(copy);
            // P sampled whole, nearest filtered, one texel per pixel.
            GSDrawState sample = surfaceState(kSampleBase, GS_PSM_CT32, 127u);
            sample.prim.tme = sample.prim.fst = true;
            sample.textureWidth = 128u;
            sample.textureHeight = 128u;
            sample.linearFilter = false;
            sample.context.tex0.tbp0 = kOwnerBase << 5u;
            sample.context.tex0.tbw = kFrameWidthBlocks;
            sample.context.tex0.psm = GS_PSM_CT32;
            sample.context.tex0.tfx = sample.context.tex0.tcc = 1u;
            auto batch = spriteBatch(sample, 0.0f, 0.0f, 128.0f, 128.0f,
                                     rgba(0x80u, 0x80u, 0x80u, 0x80u));
            batch.vertices[0].u = batch.vertices[0].v = 8u;
            batch.vertices[1].u = batch.vertices[1].v = 128u * 16u + 8u;
            harness.submit(batch);
            harness.gpu->Flush();
            harness.cpu.Flush();
            const auto stats = harness.gpu->stats();
            if (variant < 4u && (stats.gpuLocalCopies != 1u || stats.colorResolves != 0u)) {
                std::fprintf(stderr,
                             "FAIL: %s: colour resolves before the readback=%llu (expected 0) "
                             "local copies=%llu (expected 1)\n",
                             name.c_str(), static_cast<unsigned long long>(stats.colorResolves),
                             static_cast<unsigned long long>(stats.gpuLocalCopies));
                ok = false;
            }
            harness.finish();
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                ok = false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return ok;
}

// The merged owners of localCopyThirdOwnerCase, copied again and again. P (128 wide, only its first
// 16 rows drawn, pages 32..39), D (128x32, pages 48 and 49) and two third owners, T (page 36) and U
// (page 39), are drawn once. T and U are 63 wide, so each stays in one page. Each of four rounds
// draws S (63x32, page 33, a second owner of the copy's source) again, copies P's pages 32-33 onto
// D and flushes both backends. Every round is one GPU local copy, and none resolves a colour. The
// refreshed pixels and colour refreshes are read after the first round and after the last. VRAM
// must match the CPU backend's at the end.
bool mergedCopyRefreshCase(Harness &harness) {
    constexpr uint32_t kOwnerBase = kFramePage;              // P: pages 32..39
    constexpr uint32_t kSecondBase = kFramePage + 1u;        // S: page 33
    constexpr uint32_t kThirdBase = kFramePage + 4u;         // T: page 36
    constexpr uint32_t kDestinationBase = kFramePage + 16u;  // D: pages 48 and 49
    constexpr uint32_t kFourthBase = kFramePage + 7u;        // U: page 39
    constexpr uint32_t kRounds = 4u;
    const uint32_t ownerColour = rgba(0x12u, 0x34u, 0x56u, 0x80u);
    const uint32_t secondColour = rgba(0x40u, 0x80u, 0xa0u, 0x20u);
    const uint32_t thirdColour = rgba(0xa0u, 0x20u, 0x10u, 0x80u);
    const uint32_t destinationColour = rgba(0x90u, 0x30u, 0xc0u, 0x80u);
    // A CT32 draw state on one surface, its scissor cut to the rows `bottom` (inclusive) of it.
    auto surfaceState = [](uint32_t fbp, uint32_t bottom) {
        GSDrawState state = baseState();
        state.context.frame.fbp = fbp;
        state.context.frame.psm = GS_PSM_CT32;
        state.context.scissor = {0u, 127u, 0u, static_cast<uint16_t>(bottom)};
        return state;
    };
    // The copy of P's pages 32-33 onto D, 128x32.
    GSTransferCommand copy{};
    copy.direction = 2u;
    copy.bitbltbuf.sbp = kOwnerBase << 5u;
    copy.bitbltbuf.sbw = kFrameWidthBlocks;
    copy.bitbltbuf.spsm = GS_PSM_CT32;
    copy.bitbltbuf.dbp = kDestinationBase << 5u;
    copy.bitbltbuf.dbw = kFrameWidthBlocks;
    copy.bitbltbuf.dpsm = GS_PSM_CT32;
    copy.trxreg.rrw = 128u;
    copy.trxreg.rrh = 32u;
    bool ok = true;
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        const std::string name = "merged copy refresh scale=" + std::to_string(scale);
        harness.begin(0x5au);
        harness.submit(spriteBatch(surfaceState(kOwnerBase, 127u), 0.0f, 0.0f, 128.0f, 16.0f, ownerColour));
        harness.submit(spriteBatch(surfaceState(kThirdBase, 31u), 0.0f, 0.0f, 63.0f, 32.0f, thirdColour));
        harness.submit(spriteBatch(surfaceState(kFourthBase, 31u), 0.0f, 0.0f, 63.0f, 32.0f, thirdColour));
        harness.submit(spriteBatch(surfaceState(kDestinationBase, 31u), 0.0f, 0.0f, 128.0f, 32.0f,
                                   destinationColour));
        uint64_t refreshed[kRounds] = {};
        uint64_t refreshes[kRounds] = {};
        for (uint32_t round = 0u; round < kRounds; ++round) {
            harness.submit(spriteBatch(surfaceState(kSecondBase, 31u), 0.0f, 0.0f, 63.0f, 32.0f, secondColour));
            harness.gpu->BeginTransfer(copy);
            harness.cpu.BeginTransfer(copy);
            harness.gpu->Flush();
            harness.cpu.Flush();
            refreshed[round] = harness.gpu->stats().refreshedPixels;
            refreshes[round] = harness.gpu->stats().colorRefreshes;
        }
        const auto stats = harness.gpu->stats();
        std::fprintf(stderr, "merged copy refresh: scale=%u refreshed pixels after rounds 1-4: %llu %llu %llu %llu\n",
                     scale, static_cast<unsigned long long>(refreshed[0]),
                     static_cast<unsigned long long>(refreshed[1]), static_cast<unsigned long long>(refreshed[2]),
                     static_cast<unsigned long long>(refreshed[3]));
        if (reportBackendError(harness, name.c_str()))
            ok = false;
        if (stats.gpuLocalCopies != kRounds || stats.colorResolves != 0u) {
            std::fprintf(stderr,
                         "FAIL: %s: local copies=%llu (expected %u) colour resolves=%llu (expected 0)\n",
                         name.c_str(), static_cast<unsigned long long>(stats.gpuLocalCopies), kRounds,
                         static_cast<unsigned long long>(stats.colorResolves));
            ok = false;
        }
        if (refreshed[kRounds - 1] != refreshed[0] || refreshes[kRounds - 1] != refreshes[0]) {
            std::fprintf(stderr,
                         "FAIL: %s: refreshed pixels after the last round %llu, after the first %llu; "
                         "colour refreshes after the last round %llu, after the first %llu\n",
                         name.c_str(), static_cast<unsigned long long>(refreshed[kRounds - 1]),
                         static_cast<unsigned long long>(refreshed[0]),
                         static_cast<unsigned long long>(refreshes[kRounds - 1]),
                         static_cast<unsigned long long>(refreshes[0]));
            ok = false;
        }
        harness.finish();
        if (!sameVramAsCpu(harness, name.c_str(), scale))
            ok = false;
    }
    harness.gpu->setResolutionScale(1u);
    return ok;
}

// A GPU local copy leaves the drawn view owning pages of the sampled owner P, while a third
// surface holds a page of P that the draw samples. P (128x128, pages 32..39) is drawn, then the
// views at pages 34 and 35, then T (page 36). 48->34 is copied, 32->56 leaves page 36 in P's
// heldPages, and the view at 34 draws with P's rows 64..96 (page 36).
//   0  the copy's destination is held by two surfaces (34 and 35)
//   1  the copy's destination is held by one surface (34, 128 wide)
//   2  the view at 34 is created before P and drawn again after T; only 32->56 is copied and the
//      view draws a 63x31 sprite with P's rows 64..95, so it writes only page 34. Without the
//      prepare after findSampleSource, P would keep the pages the view draws and resolve over them.
// Variants 0 and 1 run both copies and variant 2 one, all on the GPU with no colour resolve before
// the readback, and VRAM must match the CPU backend's at 1x and 2x.
bool mergedCopyHeldSampleCase(Harness &harness) {
    constexpr uint32_t kOwnerBase = kFramePage;              // P: pages 32..39
    constexpr uint32_t kViewBase = kFramePage + 2u;          // page 34
    constexpr uint32_t kViewSecondBase = kFramePage + 3u;    // page 35
    constexpr uint32_t kThirdBase = kFramePage + 4u;         // T: page 36
    constexpr uint32_t kSourceBase = kFramePage + 16u;       // D: pages 48 and 49
    constexpr uint32_t kRenewBase = kFramePage + 24u;        // pages 56 and 57
    auto surfaceState = [](uint32_t fbp) {
        GSDrawState state = baseState();
        state.context.frame.fbp = fbp;
        state.context.frame.psm = GS_PSM_CT32;
        state.context.scissor = {0u, 127u, 0u, static_cast<uint16_t>(fbp == kFramePage ? 127u : 31u)};
        return state;
    };
    auto copyPages = [&](uint32_t from, uint32_t to) {
        GSTransferCommand copy{};
        copy.direction = 2u;
        copy.bitbltbuf.sbp = from << 5u;
        copy.bitbltbuf.sbw = kFrameWidthBlocks;
        copy.bitbltbuf.spsm = GS_PSM_CT32;
        copy.bitbltbuf.dbp = to << 5u;
        copy.bitbltbuf.dbw = kFrameWidthBlocks;
        copy.bitbltbuf.dpsm = GS_PSM_CT32;
        copy.trxreg.rrw = 128u;
        copy.trxreg.rrh = 32u;
        harness.gpu->BeginTransfer(copy);
        harness.cpu.BeginTransfer(copy);
    };
    bool ok = true;
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (uint32_t variant : {0u, 1u, 2u}) {
            const std::string name = "merged copy held sample variant=" + std::to_string(variant) +
                                     " scale=" + std::to_string(scale);
            auto draw = [&](uint32_t base, float width, float height, uint32_t colour) {
                harness.submit(spriteBatch(surfaceState(base), 0.0f, 0.0f, width, height, colour));
            };
            harness.begin(0x5au);
            if (variant == 2u) {
                // The view is created before P, so a resolve writes it first and P after it.
                draw(kViewBase, 127.0f, 32.0f, rgba(0x40u, 0x80u, 0xa0u, 0x20u));
                draw(kOwnerBase, 128.0f, 128.0f, rgba(0x12u, 0x34u, 0x56u, 0x80u));
                draw(kThirdBase, 63.0f, 32.0f, rgba(0xa0u, 0x20u, 0x10u, 0x80u));
                draw(kViewBase, 127.0f, 32.0f, rgba(0x30u, 0xc0u, 0x50u, 0x80u));
                draw(kRenewBase, 128.0f, 32.0f, rgba(0x40u, 0x80u, 0xa0u, 0x20u));
                copyPages(kOwnerBase, kRenewBase);
            } else {
                draw(kOwnerBase, 128.0f, 128.0f, rgba(0x12u, 0x34u, 0x56u, 0x80u));
                draw(kSourceBase, 128.0f, 32.0f, rgba(0x90u, 0x30u, 0xc0u, 0x80u));
                draw(kRenewBase, 128.0f, 32.0f, rgba(0x40u, 0x80u, 0xa0u, 0x20u));
                // 63 wide is one page with the sprite's one-pixel slack, 127 wide is two.
                draw(kViewBase, variant == 0u ? 63.0f : 127.0f, 32.0f, rgba(0x40u, 0x80u, 0xa0u, 0x20u));
                if (variant == 0u)
                    draw(kViewSecondBase, 63.0f, 32.0f, rgba(0x30u, 0xc0u, 0x50u, 0x80u));
                draw(kThirdBase, 63.0f, 32.0f, rgba(0xa0u, 0x20u, 0x10u, 0x80u));
                copyPages(kSourceBase, kViewBase);
                copyPages(kOwnerBase, kRenewBase);
            }
            GSDrawState sample = surfaceState(kViewBase);
            sample.prim.tme = sample.prim.fst = true;
            sample.textureWidth = 128u;
            sample.textureHeight = 128u;
            sample.linearFilter = false;
            sample.context.tex0.tbp0 = kOwnerBase << 5u;
            sample.context.tex0.tbw = kFrameWidthBlocks;
            sample.context.tex0.psm = GS_PSM_CT32;
            sample.context.tex0.tw = sample.context.tex0.th = 7u;
            sample.context.tex0.tfx = sample.context.tex0.tcc = 1u;
            // Variant 2 writes only page 34 of the view, so P keeps page 35 either way.
            const uint32_t sampleWidth = variant == 2u ? 63u : 64u;
            const uint32_t sampleHeight = variant == 2u ? 31u : 32u;
            auto batch = spriteBatch(sample, 0.0f, 0.0f, static_cast<float>(sampleWidth),
                                     static_cast<float>(sampleHeight), rgba(0x80u, 0x80u, 0x80u, 0x80u));
            batch.vertices[0].u = 8u;
            batch.vertices[0].v = 64u * 16u + 8u;
            batch.vertices[1].u = static_cast<uint16_t>(sampleWidth * 16u + 8u);
            batch.vertices[1].v = static_cast<uint16_t>((64u + sampleHeight) * 16u + 8u);
            harness.submit(batch);
            harness.gpu->Flush();
            harness.cpu.Flush();
            const auto stats = harness.gpu->stats();
            const uint32_t expectedCopies = variant == 2u ? 1u : 2u;
            if (reportBackendError(harness, name.c_str()) || stats.gpuLocalCopies != expectedCopies ||
                stats.colorResolves != 0u) {
                std::fprintf(stderr,
                             "FAIL: %s: local copies=%llu (expected %u) colour resolves=%llu (expected 0)\n",
                             name.c_str(), static_cast<unsigned long long>(stats.gpuLocalCopies), expectedCopies,
                             static_cast<unsigned long long>(stats.colorResolves));
                ok = false;
            }
            harness.finish();
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                ok = false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return ok;
}

bool smallDrawReadbackCase(Harness &harness) {
    harness.begin();
    const GSDrawState state = baseState();
    harness.submit(spriteBatch(state, 8.0f, 8.0f, 16.0f, 16.0f,
                               rgba(0x20u, 0x40u, 0x60u, 0x80u)));
    harness.submit(spriteBatch(state, 24.0f, 8.0f, 32.0f, 16.0f,
                               rgba(0x60u, 0x40u, 0x20u, 0x80u)));
    harness.submit(spriteBatch(state, -32.0f, -32.0f, -16.0f, -16.0f,
                               rgba(0xffu, 0xffu, 0xffu, 0x80u)));
    harness.finish();
    if (reportBackendError(harness, "small draw readback"))
        return false;
    for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
        for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
            if (harness.gpuPixel(x, y) != harness.cpuPixel(x, y)) {
                std::fprintf(stderr, "FAIL: small draw readback: pixel (%u,%u)\n", x, y);
                return false;
            }
        }
    }
    const auto stats = harness.gpu->stats();
    if (stats.resolvedPixels > 512u || stats.primitivesDrawn != 2u) {
        std::fprintf(stderr, "FAIL: small draw readback: resolved=%llu drawn=%llu\n",
                     static_cast<unsigned long long>(stats.resolvedPixels),
                     static_cast<unsigned long long>(stats.primitivesDrawn));
        return false;
    }
    return true;
}

bool partialTargetRefreshCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        const auto state = baseState();
        harness.submit(spriteBatch(state, 0, 0, kSurfaceWidth, kSurfaceHeight,
                                   rgba(24, 64, 96, 128)));
        harness.gpu->Flush();
        harness.cpu.Flush();
        const uint32_t replacement = rgba(192, 48, 16, 64);
        harness.gpu->WriteVram(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks,
                               83, 51, replacement);
        harness.cpu.WriteVram(GS_PSM_CT32, kFramePage << 5u, kFrameWidthBlocks,
                              83, 51, replacement);
        // A refresh at a nonzero origin must retain the target's other pages.
        harness.submit(spriteBatch(state, 8, 8, 16, 16, rgba(48, 160, 32, 128)));
        harness.finish();
        if (reportBackendError(harness, "partial target refresh") ||
            harness.gpu->stats().colorRefreshes != (scale == 1u ? 1u : 2u)) {
            std::fprintf(stderr, "FAIL: partial target refresh upload count\n");
            return false;
        }
        for (uint32_t y = 0; y < kSurfaceHeight; ++y) {
            for (uint32_t x = 0; x < kSurfaceWidth; ++x) {
                if (harness.gpuPixel(x, y) != harness.cpuPixel(x, y)) {
                    std::fprintf(stderr, "FAIL: partial target refresh scale=%u at (%u,%u)\n",
                                 scale, x, y);
                    return false;
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

bool opaqueSpriteRefreshCase(Harness &harness) {
    for (uint32_t mode = 0; mode < 6; ++mode) {
        harness.begin(0x20);
        auto state = baseState();
        if (mode == 1u) {
            state.prim.abe = true;
            state.context.alpha = 0x44u;
        } else if (mode == 2u) {
            state.context.frame.fbmsk = 0xffu;
        } else if (mode == 3u) {
            state.context.test |= 1u; // Alpha NEVER.
        } else if (mode == 4u) {
            state.context.test = 1u << 16u; // Depth NEVER.
        }
        const float x0 = mode == 5u ? 1.0f : 0.0f;
        harness.submit(spriteBatch(state, x0, 0, kSurfaceWidth, kSurfaceHeight,
                                   rgba(96, 64, 48, 128)));
        harness.finish();
        // Mode 0 overwrites the entire target opaquely; mode 3 (Alpha NEVER with
        // AFAIL=KEEP) is culled before touching the target, so neither refreshes.
        const uint32_t expectedRefreshes = (mode == 0u || mode == 3u) ? 0u : 1u;
        if (reportBackendError(harness, "opaque sprite refresh") ||
            harness.gpu->stats().colorRefreshes != expectedRefreshes) {
            std::fprintf(stderr, "FAIL: opaque sprite refresh mode=%u upload count\n", mode);
            return false;
        }
        for (uint32_t y = 0; y < kSurfaceHeight; ++y) {
            for (uint32_t x = 0; x < kSurfaceWidth; ++x) {
                if (harness.gpuPixel(x, y) != harness.cpuPixel(x, y)) {
                    std::fprintf(stderr, "FAIL: opaque sprite refresh mode=%u at (%u,%u)\n", mode, x, y);
                    return false;
                }
            }
        }
    }
    return true;
}

bool independentTargetResolveCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        for (uint32_t target = 0; target < 3u; ++target) {
            auto state = baseState();
            state.context.frame.fbp += target * 16u;
            state.context.frame.psm = target == 2u ? GS_PSM_CT24 : GS_PSM_CT32;
            harness.submit(spriteBatch(state, 9, 13, 18 + target, 24 + target,
                                       rgba(32 + target * 48, 96, 24, 128)));
        }
        harness.finish();
        if (reportBackendError(harness, "independent target resolve") ||
            harness.gpu->stats().colorResolves != 3u)
            return false;
        // Different sizes exercise transfer offsets; CT24 preserves the VRAM alpha byte.
        for (uint32_t target = 0; target < 3u; ++target) {
            const uint32_t base = (kFramePage + target * 16u) << 5u;
            for (uint32_t y = 0; y < kSurfaceHeight; ++y) {
                for (uint32_t x = 0; x < kSurfaceWidth; ++x) {
                    // Point-downsampling can select either side of a scaled edge.
                    if (scale != 1u &&
                        ((x >= 8u && x <= 10u) || (x >= 17u + target && x <= 19u + target) ||
                         (y >= 12u && y <= 14u) || (y >= 23u + target && y <= 25u + target)))
                        continue;
                    const auto got = harness.reader.read(GS_PSM_CT32, base, kFrameWidthBlocks, x, y);
                    const auto want = harness.cpuReader.read(GS_PSM_CT32, base, kFrameWidthBlocks, x, y);
                    if (got != want) {
                        std::fprintf(stderr, "FAIL: independent target resolve scale=%u target=%u at (%u,%u)\n",
                                     scale, target, x, y);
                        return false;
                    }
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

bool feedbackSnapshotCase(Harness &harness) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        const auto state = baseState();
        harness.submit(spriteBatch(state, 8.0f, 8.0f, 16.0f, 16.0f,
                                   rgba(0xc0u, 0x40u, 0x20u, 0x40u)));
        auto textureState = state;
        textureState.prim.tme = true;
        textureState.prim.fst = true;
        // Bilinear feedback at 2x retains subpixel edge detail absent in software.
        textureState.linearFilter = scale == 1u;
        textureState.textureWidth = 256u;
        textureState.textureHeight = 128u;
        textureState.context.tex0.tbp0 = kFramePage << 5u;
        textureState.context.tex0.tbw = kFrameWidthBlocks;
        textureState.context.tex0.psm = GS_PSM_CT32;
        textureState.context.tex0.tfx = 1u;
        textureState.context.tex0.tcc = 1u;
        auto copy = [&](uint16_t fromX, uint16_t fromY, float toX) {
            auto batch = spriteBatch(textureState, toX, 8.0f, toX + 8.0f, 16.0f,
                                      rgba(0x80u, 0x80u, 0x80u, 0x80u));
            batch.vertices[0].u = fromX * 16u + 8u;
            batch.vertices[0].v = fromY * 16u + 8u;
            batch.vertices[1].u = (fromX + 8u) * 16u + 8u;
            batch.vertices[1].v = (fromY + 8u) * 16u + 8u;
            harness.submit(batch);
        };
        copy(8u, 8u, 40.0f);
        copy(40u, 8u, 56.0f);
        harness.gpu->Flush();
        const auto stats = harness.gpu->stats();
        if (stats.feedbackCopies != 2u || stats.colorResolves != 0u) {
            std::fprintf(stderr, "FAIL: feedback snapshot: copies=%llu resolves=%llu\n",
                         static_cast<unsigned long long>(stats.feedbackCopies),
                         static_cast<unsigned long long>(stats.colorResolves));
            return false;
        }
        // TEX0 is bigger than the target: taps outside it must use local memory.
        copy(8u, 80u, 72.0f);
        harness.finish();
        if (reportBackendError(harness, "feedback snapshot") ||
            harness.gpu->stats().feedbackCopies != 2u)
            return false;
        for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
            for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
                if (harness.gpuPixel(x, y) != harness.cpuPixel(x, y)) {
                    std::fprintf(stderr, "FAIL: feedback snapshot: scale=%u pixel (%u,%u)\n",
                                 scale, x, y);
                    return false;
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

bool liveTargetTexaCase(Harness &harness) {
    for (uint32_t psm : {uint32_t(GS_PSM_CT24), uint32_t(GS_PSM_CT16), uint32_t(GS_PSM_CT32)}) {
        harness.begin();
        auto source = baseState();
        source.context.frame.fbp += 8u;
        source.context.frame.psm = psm;
        harness.submit(spriteBatch(source, 0.0f, 0.0f, kSurfaceWidth, kSurfaceHeight, 0u));
        harness.submit(spriteBatch(source, 8.0f, 8.0f, 16.0f, 16.0f,
                                   rgba(0xffu, 0x43u, 0x27u, 0u)));
        harness.submit(spriteBatch(source, 24.0f, 8.0f, 32.0f, 16.0f,
                                   rgba(0x27u, 0xffu, 0x43u, 0x80u)));
        auto state = baseState();
        state.prim.tme = state.prim.fst = true;
        state.linearFilter = true;
        state.textureWidth = kSurfaceWidth;
        state.textureHeight = kSurfaceHeight;
        state.context.tex0.tbp0 = source.context.frame.fbp << 5u;
        state.context.tex0.tbw = kFrameWidthBlocks;
        state.context.tex0.psm = psm == GS_PSM_CT32 ? GS_PSM_CT24 : psm;
        state.context.tex0.tfx = state.context.tex0.tcc = 1u;
        state.texa.ta0 = 0x20u;
        state.texa.ta1 = 0xa0u;
        state.texa.aem = true;
        auto batch = spriteBatch(state, 0.0f, 0.0f, kSurfaceWidth, kSurfaceHeight,
                                  rgba(0x80u, 0x80u, 0x80u, 0x80u));
        batch.vertices[0].u = batch.vertices[0].v = 8u;
        batch.vertices[1].u = kSurfaceWidth * 16u + 8u;
        batch.vertices[1].v = kSurfaceHeight * 16u + 8u;
        harness.submit(batch);
        harness.finish();
        if (reportBackendError(harness, "live target TEXA") ||
            harness.gpu->stats().texturesFromLiveTargets != 1u)
            return false;
        for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
            for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
                const uint32_t got = harness.gpuPixel(x, y), want = harness.cpuPixel(x, y);
                if (got != want) {
                    std::fprintf(stderr, "FAIL: live target TEXA: psm=%u (%u,%u) got=%08x want=%08x\n",
                                 psm, x, y, got, want);
                    return false;
                }
            }
        }
    }
    return true;
}

bool blendAlphaStorageCase(Harness &harness) {
    for (const uint64_t equation : {0x44ull, 0x8000000068ull, 0x4000000064ull}) {
        harness.begin();
        auto state = baseState();
        harness.submit(spriteBatch(state, 0, 0, 32, 32, rgba(30, 40, 50, 128)));
        state.prim.abe = true;
        state.context.alpha = equation;
        harness.submit(spriteBatch(state, 0, 0, 32, 32, rgba(80, 64, 48, 32)));
        harness.finish();
        if (reportBackendError(harness, "blend alpha storage")) return false;
        const auto got = harness.gpuPixel(8, 8), want = harness.cpuPixel(8, 8);
        if ((got >> 24u) != 32u || (want >> 24u) != 32u) {
            std::fprintf(stderr, "FAIL: GS blending must store source alpha: ALPHA=%llx got=%08x want=%08x\n",
                         static_cast<unsigned long long>(equation), got, want);
            return false;
        }
    }
    return true;
}

bool feedbackEdgeSamplesCase(Harness &harness) {
    harness.begin();
    auto state = baseState();
    const uint32_t background = rgba(32, 64, 96, 128);
    const uint32_t lastRow = rgba(192, 48, 24, 128);
    harness.submit(spriteBatch(state, 0, 0, kSurfaceWidth, kSurfaceHeight, background));
    harness.submit(spriteBatch(state, 0, 63, kSurfaceWidth, 64, lastRow));
    state.prim.tme = state.prim.fst = true;
    state.linearFilter = true;
    state.textureWidth = state.textureHeight = 128u;
    state.context.tex0.tbp0 = kFramePage << 5u;
    state.context.tex0.tbw = kFrameWidthBlocks;
    state.context.tex0.psm = GS_PSM_CT32;
    state.context.tex0.tfx = state.context.tex0.tcc = 1u;
    state.context.clamp = 5u;
    auto copy = spriteBatch(state, 0.625f, -0.5f, 32.625f, 63.5f, 0x80808080u);
    copy.vertices[1].u = 32u * 16u;
    copy.vertices[1].v = 64u * 16u;
    harness.submit(copy);
    harness.gpu->Flush();
    if (harness.gpu->stats().feedbackCopies != 1u || harness.gpu->stats().colorResolves != 0u) {
        std::fprintf(stderr, "FAIL: covered sprite samples should fit the GPU snapshot\n");
        return false;
    }
    harness.finish();
    if (harness.gpuPixel(16, 0) != background || harness.gpuPixel(16, 63) != lastRow) {
        std::fprintf(stderr, "FAIL: feedback must preserve the first and last filter samples\n");
        return false;
    }
    // More than one outside row exceeds the bounded padding path.
    copy.vertices[1].v += 32u;
    harness.submit(copy);
    harness.gpu->Flush();
    if (reportBackendError(harness, "feedback edge samples") ||
        harness.gpu->stats().feedbackCopies != 1u) {
        std::fprintf(stderr, "FAIL: taps beyond the padded row must use local memory\n");
        return false;
    }
    return true;
}

bool programmableBlendCase(Harness &harness) {
#if defined(__aarch64__)
    if (harness.gpu->driverName() != "metal" ||
        std::getenv("DQ8_GFX_DISABLE_FRAMEBUFFER_FETCH")) return true;
    struct Case {
        const char *name;
        uint64_t equation, test, fba;
        uint32_t source, mask, expected;
        bool clamp, pabe;
    };
    const Case cases[] = {
        {"destination alpha", 0x54, kDepthAlways, 0, rgba(160,48,80,192), 0,
         rgba(140,60,100,192), true, false},
        {"super-unity wrap", 0x48, kDepthAlways, 0, rgba(160,48,80,192), 0,
         rgba(64,168,24,192), false, false},
        {"partial FBMSK", 0x54, kDepthAlways, 0, rgba(160,48,80,192), 0x0ff00ff0,
         rgba(92,48,164,192), true, false},
        {"PABE and FBA", 0x44, kDepthAlways, 1, rgba(160,48,80,32), 0,
         rgba(160,48,80,160), true, true},
        {"DATE reject", 0x54, kDepthAlways | (3ull << 14u), 0, rgba(160,48,80,192), 0,
         rgba(80,96,160,96), true, false},
        {"DATE accept", 0x54, kDepthAlways | (1ull << 14u), 0, rgba(160,48,80,192), 0,
         rgba(140,60,100,192), true, false},
    };
    for (const auto &entry : cases) {
        harness.begin();
        auto state = baseState();
        harness.submit(spriteBatch(state, 0, 0, 16, 16, rgba(80,96,160,96)));
        state.prim.abe = true;
        state.context.alpha = entry.equation;
        state.context.test = entry.test;
        state.context.fba = entry.fba;
        state.context.frame.fbmsk = entry.mask;
        state.colclamp = entry.clamp;
        state.pabe = entry.pabe;
        harness.submit(spriteBatch(state, 0, 0, 16, 16, entry.source));
        harness.finish();
        const auto got = harness.gpuPixel(8, 8);
        if (reportBackendError(harness, entry.name) || got != entry.expected) {
            std::fprintf(stderr, "FAIL: %s: got=%08x want=%08x\n",
                         entry.name, got, entry.expected);
            return false;
        }
    }
#endif
    return true;
}

bool feedbackTailRowCase(Harness &harness) {
    for (const uint32_t psm : {uint32_t(GS_PSM_CT32), uint32_t(GS_PSM_CT16)}) {
        for (const bool gpuTail : {false, true}) {
            harness.begin();
            auto state = baseState();
            state.context.frame.psm = psm;
            dq8::gfx::GsVram writer;
            writer.attach(harness.gpuVram.data(), kVramBytes);
            for (uint32_t x = 0; x < kSurfaceWidth; ++x)
                writer.write(psm, kFramePage << 5u, kFrameWidthBlocks, x, kSurfaceHeight,
                             psm == GS_PSM_CT32 ? (gpuTail ? rgba(0,248,0,128) : rgba(0,0,248,128))
                                                : (gpuTail ? 0x83e0u : 0xfc00u));
            harness.submit(spriteBatch(state, 0, 0, kSurfaceWidth, kSurfaceHeight, rgba(248,0,0,128)));
            if (gpuTail) {
                auto neighbor = state;
                neighbor.context.frame.fbp += psm == GS_PSM_CT32 ? 4u : 2u;
                harness.submit(spriteBatch(neighbor, 0, 0, kSurfaceWidth, kSurfaceHeight, rgba(0,0,248,128)));
            }
            state.prim.tme = state.prim.fst = true;
            state.linearFilter = true;
            state.textureWidth = state.textureHeight = 128;
            state.context.tex0.tbp0 = kFramePage << 5u;
            state.context.tex0.tbw = kFrameWidthBlocks;
            state.context.tex0.psm = psm;
            state.context.tex0.tfx = state.context.tex0.tcc = 1;
            state.texa.ta0 = state.texa.ta1 = 128;
            auto copy = spriteBatch(state, 0, 16, 16, 32, 0x80808080);
            copy.vertices[0].u = 8;
            copy.vertices[1].u = 16 * 16 + 8;
            copy.vertices[0].v = copy.vertices[1].v = 64 * 16 + 4;
            harness.submit(copy);
            harness.gpu->Flush();
            if (harness.gpu->stats().feedbackCopies != 1 ||
                harness.gpu->stats().colorResolves != ((gpuTail && psm != GS_PSM_CT32) ? 1u : 0u)) {
                std::fprintf(stderr, "FAIL: feedback tail should upload padding without reading back the source\n");
                return false;
            }
            harness.finish();
            const uint32_t got = harness.reader.read(psm, kFramePage << 5u, kFrameWidthBlocks, 8, 24);
            const uint32_t want = psm == GS_PSM_CT32 ? rgba(62,0,186,128) : 0xdc07u;
            if (reportBackendError(harness, "feedback tail row") || got != want) {
                std::fprintf(stderr, "FAIL: feedback tail psm=%u got=%08x want=%08x\n", psm, got, want);
                return false;
            }
        }
    }
    return true;
}

bool feedbackRightColumnCase(Harness &harness) {
    harness.begin();
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    // Check the page-row mapping through the scalar GS swizzle, including
    // unaligned bases and the VRAM wrap, rather than assuming linear storage.
    for (uint32_t base : {1024u, 1025u, 16352u}) {
        for (uint32_t bw : {1u, 3u, 8u}) {
            for (uint32_t y = 0; y < 224u; ++y) {
                for (uint32_t x = 0; x < 64u; ++x) {
                    const uint32_t value = 0x80000000u | (y << 8u) | x;
                    writer.write(GS_PSM_CT32, base, bw, x, y + 32u, value);
                    if (writer.read(GS_PSM_CT32, base, bw, bw * 64u + x, y) != value) {
                        std::fprintf(stderr, "FAIL: CT32 right column must alias the next page row\n");
                        return false;
                    }
                }
            }
        }
    }

    for (bool gpuTail : {false, true}) {
        for (bool extraColumn : {false, true}) {
            harness.begin();
            auto state = baseState();
            state.context.frame.fbw = 3u;
            state.context.scissor = {0u, 191u, 0u, 191u};
            const uint32_t base = state.context.frame.fbp << 5u;
            for (auto *storage : {&harness.gpuVram, &harness.cpuVram}) {
                writer.attach(storage->data(), kVramBytes);
                for (uint32_t y = 192u; y < 224u; ++y)
                    for (uint32_t x = 0; x < 3u; ++x)
                        writer.write(GS_PSM_CT32, base, 3u, x, y,
                                     gpuTail ? rgba(0,248,0,128) : rgba(0,0,248,128));
            }
            // GPU rows must supply the aliased column: their backing VRAM is
            // still zero. The tail is either CPU data or a separate live target.
            harness.submit(spriteBatch(state, 0, 0, 192, 192, rgba(248,0,0,128)));
            harness.submit(spriteBatch(state, 0, 32, 3, 192, rgba(0,248,0,128)));
            if (gpuTail) {
                auto neighbor = baseState();
                neighbor.context.frame.fbp += 18u;
                neighbor.context.frame.fbw = 1u;
                neighbor.context.scissor = {0u, 63u, 0u, 31u};
                harness.submit(spriteBatch(neighbor, 0, 0, 64, 32, rgba(0,0,248,128)));
            }
            state.prim.tme = state.prim.fst = true;
            state.linearFilter = true;
            state.textureWidth = state.textureHeight = 256u;
            state.context.tex0.tbp0 = base;
            state.context.tex0.tbw = 3u;
            state.context.tex0.psm = GS_PSM_CT32;
            state.context.tex0.tfx = state.context.tex0.tcc = 1u;
            state.context.clamp = 5u;
            auto copy = spriteBatch(state, 160, 0, 176, 192, 0x80808080u);
            copy.vertices[0].u = copy.vertices[1].u = (extraColumn ? 193u : 192u) * 16u + 4u;
            copy.vertices[0].v = 8u;
            copy.vertices[1].v = 192u * 16u + 8u;
            harness.submit(copy);
            harness.gpu->Flush();
            const auto stats = harness.gpu->stats();
            if (stats.feedbackCopies != (extraColumn ? 0u : 1u) ||
                stats.colorResolves != (extraColumn ? (uint32_t(gpuTail) + 1u) : 0u)) {
                std::fprintf(stderr, "FAIL: one-column feedback must copy GPU rows and settle only its tail "
                                     "(gpuTail=%u extra=%u copies=%llu resolves=%llu)\n",
                             gpuTail, extraColumn, static_cast<unsigned long long>(stats.feedbackCopies),
                             static_cast<unsigned long long>(stats.colorResolves));
                return false;
            }
            harness.finish();
            for (uint32_t y = 0; y < 192u; ++y) {
                const uint32_t got = harness.reader.read(GS_PSM_CT32, base, 3u, 168u, y);
                const uint32_t want = extraColumn
                    ? (y < 160u ? rgba(0,248,0,128) : rgba(0,0,248,128))
                    : (y < 160u ? rgba(62,186,0,128) : rgba(62,0,186,128));
                if (reportBackendError(harness, "feedback right column") || got != want) {
                    std::fprintf(stderr, "FAIL: feedback right column: gpuTail=%u extra=%u y=%u "
                                         "got=%08x want=%08x\n", gpuTail, extraColumn, y, got, want);
                    return false;
                }
            }
        }
    }
    return true;
}

bool reinterpretedColorTargetsCase(Harness &harness) {
    for (uint32_t variant = 0u; variant < 4u; ++variant) {
        const bool compatible = variant == 0u || variant == 3u;
        harness.begin();
        // Every halfword participates, including alpha and low channel bits.
        // A round trip alone could hide mutually inverse mapping mistakes, so
        // compare complete VRAM independently after each conversion direction.
        uint32_t random = 0x763a2905u;
        for (uint32_t i = 0u; i < kVramBytes; i += 4u) {
            random ^= random << 13u;
            random ^= random >> 17u;
            random ^= random << 5u;
            std::memcpy(harness.gpuVram.data() + i, &random, sizeof(random));
        }
        harness.cpuVram = harness.gpuVram;
        // Assignment must not leave the CPU backend pointing at old storage.
        harness.cpu.Initialize(harness.cpuVram.data(), kVramBytes);
        auto source = baseState();
        if (variant == 3u) source.context.frame.fbp = 510u; // wraps through VRAM page zero
        harness.submit(spriteBatch(source, 8, 4, 16, 12, rgba(48,96,144,160)));
        auto target = source;
        target.context.frame.psm = GS_PSM_CT16;
        target.context.frame.fbmsk = 0xffffffffu;
        target.context.scissor.y1 = variant == 2u ? 126u : 127u;
        if (variant == 1u) {
            target.context.frame.fbw = 1u;
            target.context.scissor.x1 = 63u;
        }
        harness.submit(spriteBatch(target, 0, 0, 16, 16, 0u));
        harness.gpu->Flush();
        if (reportBackendError(harness, "CT32 to CT16") ||
            harness.gpu->stats().colorResolves != (compatible ? 0u : 1u)) {
            std::fprintf(stderr, "FAIL: exact CT32/CT16 views should transfer ownership on GPU; "
                                 "mismatched pitches or extents must resolve (variant=%u)\n", variant);
            return false;
        }
        harness.finish();
        if (harness.snapshot != harness.cpuVram) {
            std::fprintf(stderr, "FAIL: CT32 to CT16 must preserve every GS byte (variant=%u)\n", variant);
            return false;
        }
        const auto before = harness.gpu->stats().colorResolves;
        target.context.frame.fbmsk = 0u;
        harness.submit(spriteBatch(target, 9, 17, 31, 39, rgba(40,80,120,128)));
        source.context.frame.fbmsk = 0xffffffffu;
        harness.submit(spriteBatch(source, 0, 0, 16, 16, 0u));
        harness.gpu->Flush();
        if (reportBackendError(harness, "CT16 to CT32") ||
            harness.gpu->stats().colorResolves != before + (compatible ? 0u : 1u)) {
            std::fprintf(stderr, "FAIL: CT16 to CT32 ownership must follow the compatible view\n");
            return false;
        }
        if (variant == 0u) {
            // A CPU write after ownership moved must survive later aliases.
            GSTransferCommand command{};
            command.direction = 0u;
            command.bitbltbuf.dbp = source.context.frame.fbp << 5u;
            command.bitbltbuf.dbw = kFrameWidthBlocks;
            command.bitbltbuf.dpsm = GS_PSM_CT32;
            command.trxpos.dsax = 64u;
            command.trxpos.dsay = 32u;
            command.trxreg.rrw = command.trxreg.rrh = 8u;
            const std::vector<uint32_t> payload(64u, rgba(17,34,51,68));
            harness.gpu->BeginTransfer(command);
            harness.cpu.BeginTransfer(command);
            harness.gpu->UploadImage(reinterpret_cast<const uint8_t *>(payload.data()), 256u);
            harness.cpu.UploadImage(reinterpret_cast<const uint8_t *>(payload.data()), 256u);
            target.context.frame.fbmsk = 0xffffffffu;
            harness.submit(spriteBatch(target, 0, 0, 16, 16, 0u));
            harness.submit(spriteBatch(source, 0, 0, 16, 16, 0u));
        }
        harness.finish();
        if (harness.snapshot != harness.cpuVram) {
            std::fprintf(stderr, "FAIL: CT16 to CT32 must preserve every GS byte (variant=%u)\n", variant);
            return false;
        }
    }
    return true;
}

bool hostPatchOwnershipCase(Harness &harness) {
    for (uint32_t variant = 0u; variant < 6u; ++variant) {
        harness.begin();
        dq8::gfx::GsVram cpuMemory;
        cpuMemory.attach(harness.cpuVram.data(), kVramBytes);
        dq8::gfx::GsTransferEngine cpuTransfer(cpuMemory);
        auto source = baseState();
        source.context.frame.fbw = 3u;
        source.context.scissor = {0u, 191u, 0u, 191u};
        if (variant == 1u) source.context.frame.fbp = 510u;
        const uint32_t base = source.context.frame.fbp << 5u;
        harness.submit(spriteBatch(source, 0, 0, 192, 192, rgba(24,48,96,128)));
        GSTransferCommand command{};
        command.direction = 0u;
        command.bitbltbuf.dbp = (base + 28u) & 0x3fffu;
        command.bitbltbuf.dbw = 1u;
        command.bitbltbuf.dpsm = GS_PSM_CT32;
        command.trxpos.dsax = 3u;
        command.trxpos.dsay = 5u;
        command.trxreg.rrw = 13u;
        command.trxreg.rrh = 11u;
        std::vector<uint32_t> payload(143u);
        for (uint32_t i = 0u; i < payload.size(); ++i) payload[i] = 0x80402010u + i * 0x010203u;
        harness.gpu->BeginTransfer(command);
        cpuTransfer.begin(command);
        auto upload = [&](uint32_t offset, uint32_t count) {
            const auto *data = reinterpret_cast<const uint8_t *>(payload.data()) + offset;
            harness.gpu->UploadImage(data, count);
            cpuTransfer.upload(data, count);
        };
        upload(0u, 3u); // no complete pixel yet
        upload(3u, 62u); // one carried byte and a partial row
        if (variant == 2u)
            harness.submit(spriteBatch(source, 8, 8, 24, 24, rgba(96,48,24,128)));
        if (variant == 3u) {
            // Starting another transfer abandons the byte carry, but retains
            // the already completed writes in the old transfer.
            command.trxpos.dsax = 19u;
            harness.gpu->BeginTransfer(command);
            cpuTransfer.begin(command);
            upload(0u, 133u);
        } else {
            upload(65u, 133u);
            upload(198u, static_cast<uint32_t>(payload.size() * 4u) - 198u);
        }
        if (harness.gpu->stats().colorResolves != 0u) {
            std::fprintf(stderr, "FAIL: pitched partial uploads should retain GPU neighbours (variant=%u)\n", variant);
            return false;
        }
        if (variant == 5u) {
            harness.gpu->ClearFramebuffer(source.context, rgba(16,32,48,128));
            harness.cpu.ClearFramebuffer(source.context, rgba(16,32,48,128));
        } else if (variant == 4u) {
            // An unsupported transfer must materialize pending CPU patches
            // before reading or modifying their neighbouring GPU pixels.
            command.direction = 2u;
            command.bitbltbuf.sbp = base;
            command.bitbltbuf.sbw = 3u;
            command.bitbltbuf.spsm = GS_PSM_CT32;
            command.bitbltbuf.dbp = base + 32u;
            command.trxpos.dsax = command.trxpos.dsay = 0u;
            harness.gpu->BeginTransfer(command);
            cpuTransfer.begin(command);
        }
        harness.finish();
        if (reportBackendError(harness, "host patch ownership") || harness.snapshot != harness.cpuVram) {
            std::fprintf(stderr, "FAIL: host patches must preserve every GS byte (variant=%u)\n", variant);
            for (uint32_t i = 0u; i < kVramBytes; ++i) {
                if (harness.snapshot[i] != harness.cpuVram[i]) {
                    std::fprintf(stderr, "first mismatch at %x: gpu=%02x cpu=%02x\n", i,
                                 harness.snapshot[i], harness.cpuVram[i]);
                    break;
                }
            }
            return false;
        }
    }
    return true;
}

bool gpuPageOwnershipCase(Harness &harness) {
    for (uint32_t variant = 0u; variant < 4u; ++variant) {
        const bool supported = variant < 2u;
        harness.begin(0x63u);
        auto source = baseState();
        source.context.scissor.y1 = variant == 2u ? 94u : 95u;
        if (variant == 1u) source.context.frame.fbp = 510u;
        harness.submit(spriteBatch(source, 0, 0, 128, 96, rgba(32,64,96,128)));
        auto target = source;
        target.context.frame.fbp = (source.context.frame.fbp + 1u) % 512u;
        target.context.frame.fbw = 1u;
        target.context.scissor = {0u, 63u, 0u, 127u};
        if (variant == 3u) target.context.frame.psm = GS_PSM_CT16;
        harness.submit(spriteBatch(target, 9, 13, 41, 51, rgba(96,64,32,128)));
        harness.gpu->Flush();
        if ((harness.gpu->stats().colorResolves == 0u) != supported) {
            std::fprintf(stderr, "FAIL: page import must gate partial pages and formats (variant=%u)\n", variant);
            return false;
        }
        // The old owner retains disconnected first and last physical pages.
        // A later write must re-adopt the middle without an old view winning
        // over either the new draw or the two surviving islands.
        if (variant == 1u) {
            harness.submit(spriteBatch(source, 2, 3, 7, 9, rgba(16,48,80,128)));
            harness.gpu->Flush();
            if (harness.gpu->stats().colorResolves != 0u) {
                std::fprintf(stderr, "FAIL: returning to a split GPU owner should copy its shared pages\n");
                return false;
            }
        }
        harness.finish();
        if (reportBackendError(harness, "GPU page ownership") || harness.snapshot != harness.cpuVram) {
            std::fprintf(stderr, "FAIL: split GPU page ownership must preserve all GS bytes (variant=%u)\n", variant);
            return false;
        }
    }
    return true;
}

bool hostPaletteOwnershipCase(Harness &harness) {
    harness.begin();
    dq8::gfx::GsVram cpuMemory;
    cpuMemory.attach(harness.cpuVram.data(), kVramBytes);
    dq8::gfx::GsTransferEngine cpuTransfer(cpuMemory);
    auto source = baseState();
    harness.submit(spriteBatch(source, 0, 0, 128, 64, rgba(32,64,96,128)));
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = (kFramePage << 5u) + 28u;
    command.bitbltbuf.dbw = 1u;
    command.bitbltbuf.dpsm = GS_PSM_CT32;
    command.trxreg.rrw = command.trxreg.rrh = 16u;
    std::vector<uint32_t> palette(256u);
    for (uint32_t i = 0u; i < palette.size(); ++i) palette[i] = rgba(i, 255u - i, i / 2u, 128u);
    harness.gpu->BeginTransfer(command);
    cpuTransfer.begin(command);
    for (uint32_t offset = 0u; offset < 1024u;) {
        const uint32_t count = std::min(71u, 1024u - offset);
        const auto *data = reinterpret_cast<const uint8_t *>(palette.data()) + offset;
        harness.gpu->UploadImage(data, count);
        cpuTransfer.upload(data, count);
        offset += count;
    }
    auto destination = baseState();
    destination.context.frame.fbp += 32u;
    destination.prim.tme = destination.prim.fst = true;
    destination.textureWidth = destination.textureHeight = 16u;
    destination.context.tex0.tbp0 = 0x2000u;
    destination.context.tex0.tbw = 2u;
    destination.context.tex0.psm = GS_PSM_T8;
    destination.context.tex0.cbp = command.bitbltbuf.dbp;
    destination.context.tex0.cpsm = GS_PSM_CT32;
    destination.context.tex0.tfx = destination.context.tex0.tcc = 1u;
    auto batch = spriteBatch(destination, 8, 8, 24, 24, 0x80808080u);
    batch.vertices[1].u = batch.vertices[1].v = 16u * 16u;
    harness.submit(batch);
    harness.gpu->Flush();
    if (harness.gpu->stats().colorResolves != 0u) {
        std::fprintf(stderr, "FAIL: CPU-current palette words must not resolve their GPU-owned neighbours\n");
        return false;
    }
    harness.finish();
    if (reportBackendError(harness, "host palette ownership") || harness.snapshot != harness.cpuVram) {
        std::fprintf(stderr, "FAIL: palette upload/read must preserve every GS byte\n");
        return false;
    }
    return true;
}

bool disjointHostInvalidationCase(Harness &harness) {
    for (uint32_t variant = 0u; variant < 2u; ++variant) {
        harness.gpu->setResolutionScale(variant == 0u ? 1u : 2u);
        harness.begin();
        auto state = baseState();
        state.context.frame.fbw = 3u;
        state.context.frame.psm = variant == 0u ? GS_PSM_CT16 : GS_PSM_CT32;
        const uint32_t height = variant == 0u ? 64u : 32u;
        state.context.scissor = {64u, 127u, 0u, static_cast<uint16_t>(height - 1u)};
        harness.submit(spriteBatch(state, 64, 0, 128, height, rgba(32,64,96,128)));
        GSTransferCommand command{};
        command.direction = 0u;
        command.bitbltbuf.dbw = 1u;
        command.bitbltbuf.dpsm = GS_PSM_CT32;
        command.trxreg.rrw = command.trxreg.rrh = 8u;
        std::vector<uint32_t> payload(64u, rgba(96,64,32,128));
        for (uint32_t page : {0u, 2u}) {
            command.bitbltbuf.dbp = (state.context.frame.fbp + page) << 5u;
            harness.gpu->BeginTransfer(command);
            harness.cpu.BeginTransfer(command);
            harness.gpu->UploadImage(reinterpret_cast<const uint8_t *>(payload.data()), 256u);
            harness.cpu.UploadImage(reinterpret_cast<const uint8_t *>(payload.data()), 256u);
        }
        // The two invalidated rectangles enclose an untouched GPU-owned page.
        // Unsupported patch formats must materialize it before that merge.
        state.context.scissor.x0 = 0u;
        state.context.scissor.x1 = 191u;
        state.context.frame.fbmsk = 0xffffffffu;
        harness.submit(spriteBatch(state, 0, 0, 192, height, rgba(16,48,80,128)));
        harness.finish();
        if (reportBackendError(harness, "disjoint host invalidation") || harness.snapshot != harness.cpuVram) {
            std::fprintf(stderr, "FAIL: disjoint CPU writes must preserve the intervening GPU page (variant=%u)\n", variant);
            for (uint32_t i = 0u; i < kVramBytes; ++i) {
                if (harness.snapshot[i] != harness.cpuVram[i]) {
                    std::fprintf(stderr, "first mismatch at %x: gpu=%02x cpu=%02x\n", i,
                                 harness.snapshot[i], harness.cpuVram[i]);
                    break;
                }
            }
            return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

bool paddedLiveTargetCase(Harness &harness) {
    for (uint32_t variant = 0u; variant < 4u; ++variant) {
        const bool gpuTail = (variant & 1u) != 0u;
        const bool texture24 = (variant & 2u) != 0u;
        harness.begin();
        auto source = baseState();
        source.context.frame.fbp += 32u;
        source.context.frame.fbw = 3u;
        source.context.scissor = {0u, 191u, 0u, 191u};
        const uint32_t base = source.context.frame.fbp << 5u;
        dq8::gfx::GsVram writer;
        for (auto *storage : {&harness.gpuVram, &harness.cpuVram}) {
            writer.attach(storage->data(), kVramBytes);
            for (uint32_t y = 192u; y < 256u; ++y)
                for (uint32_t x = 0; x < 192u; ++x)
                    writer.write(GS_PSM_CT32, base, 3u, x, y,
                                 gpuTail ? rgba(128,128,0,128) : rgba(0,0,128,128));
            if (!gpuTail) {
                for (uint32_t x = 0; x < 192u; ++x)
                    writer.write(GS_PSM_CT32, base, 3u, x, 192u, rgba(0,128,0,128));
                for (uint32_t y = 192u; y < 224u; ++y)
                    writer.write(GS_PSM_CT32, base, 3u, 0u, y, rgba(0,0,128,128));
                writer.write(GS_PSM_CT32, base, 3u, 0u, 224u, rgba(128,128,128,128));
            }
        }
        harness.submit(spriteBatch(source, 0, 0, 192, 192, rgba(128,0,0,128)));
        harness.submit(spriteBatch(source, 0, 32, 1, 192, rgba(0,128,0,128)));
        if (gpuTail) {
            auto neighbor = source;
            neighbor.context.frame.fbp += 18u;
            neighbor.context.scissor.y1 = 63u;
            harness.submit(spriteBatch(neighbor, 0, 0, 192, 64, rgba(0,0,128,128)));
            harness.submit(spriteBatch(neighbor, 0, 0, 192, 1, rgba(0,128,0,128)));
            harness.submit(spriteBatch(neighbor, 0, 0, 1, 32, rgba(0,0,128,128)));
            harness.submit(spriteBatch(neighbor, 0, 32, 1, 33, rgba(128,128,128,128)));
        }
        auto state = baseState();
        state.prim.tme = state.prim.fst = true;
        state.linearFilter = true;
        state.textureWidth = state.textureHeight = 256u;
        state.context.tex0.tbp0 = base;
        state.context.tex0.tbw = 3u;
        state.context.tex0.psm = texture24 ? GS_PSM_CT24 : GS_PSM_CT32;
        state.context.tex0.tfx = state.context.tex0.tcc = 1u;
        state.texa.ta0 = 64u;
        state.context.clamp = 5u;
        auto sample = [&](float x, uint16_t u, uint16_t v) {
            auto batch = spriteBatch(state, x, 8, x + 16, 24, 0x80808080u);
            batch.vertices[0].u = batch.vertices[1].u = u;
            batch.vertices[0].v = batch.vertices[1].v = v;
            harness.submit(batch);
        };
        sample(8, 192u * 16u + 4u, 192u * 16u + 4u); // four corner taps
        sample(24, 192u * 16u + 4u, 64u * 16u + 8u); // live aliased column
        sample(40, 64u * 16u + 8u, 192u * 16u + 4u); // CPU-supplied bottom row
        harness.gpu->Flush();
        auto stats = harness.gpu->stats();
        if (reportBackendError(harness, "padded live target") || stats.feedbackCopies != 3u ||
            stats.texturesFromLiveTargets != 3u || stats.textureFeedbackHazards != 0u ||
            stats.colorResolves != 0u) {
            std::fprintf(stderr, "FAIL: padded live targets must snapshot without resolving the source\n");
            return false;
        }
        sample(56, 193u * 16u + 4u, 64u * 16u + 8u); // unsupported second column
        harness.gpu->Flush();
        stats = harness.gpu->stats();
        if (stats.feedbackCopies != 3u || stats.colorResolves != 1u + uint32_t(gpuTail)) {
            std::fprintf(stderr, "FAIL: wider live-target samples must retain readback\n");
            return false;
        }
        harness.finish();
        const uint8_t alpha = texture24 ? 64u : 128u;
        const uint32_t expected[] = {rgba(80,96,96,alpha), rgba(32,96,0,alpha),
                                     rgba(32,96,0,alpha), rgba(96,32,0,alpha)};
        for (uint32_t i = 0u; i < 4u; ++i) {
            const uint32_t got = harness.gpuPixel(16u + i * 16u, 16u);
            if (got != expected[i]) {
                std::fprintf(stderr, "FAIL: padded live sample %u variant=%u got=%08x want=%08x\n",
                             i, variant, got, expected[i]);
                return false;
            }
        }
    }
    return true;
}

bool disabledDepthWriteCase(Harness &harness) {
    harness.begin();
    auto state = baseState();
    state.context.zbuf.zmask = false;
    harness.submit(spriteBatch(state, 0, 0, 16, 16, rgba(64,0,0,128), 100));
    state.context.test = 0u;
    harness.submit(spriteBatch(state, 0, 0, 16, 16, rgba(0,64,0,128), 300));
    state.context.test = kDepthGEqual;
    harness.submit(spriteBatch(state, 0, 0, 16, 16, rgba(0,0,64,128), 200));
    harness.finish();
    if (reportBackendError(harness, "ZTE disabled") ||
        harness.gpuPixel(8, 8) != rgba(0,0,64,128)) {
        std::fprintf(stderr, "FAIL: disabling ZTE must also disable depth writes\n");
        return false;
    }
    return true;
}

bool inactiveDepthAttachmentCase(Harness &harness) {
    harness.begin();
    auto state = baseState();
    state.context.test = kDepthGEqual;
    state.context.zbuf.zmask = false;
    const uint32_t nearColor = rgba(0, 128, 0, 128);
    harness.submit(spriteBatch(state, 0, 0, 16, 16, nearColor, 5000));
    harness.finish();

    // A larger colour-only pass must not resize and discard the live depth.
    auto colorOnly = baseState();
    colorOnly.context.scissor.y1 = 127;
    harness.submit(spriteBatch(colorOnly, 32, 32, 48, 48, rgba(0, 0, 128, 128)));
    harness.submit(spriteBatch(state, 0, 0, 16, 16, rgba(128, 0, 0, 128), 100));
    harness.finish();
    if (reportBackendError(harness, "inactive depth attachment") ||
        harness.gpuPixel(8, 8) != nearColor || harness.cpuPixel(8, 8) != nearColor) {
        std::fprintf(stderr, "FAIL: masked ALWAYS depth must preserve earlier depth writes\n");
        return false;
    }
    return true;
}

bool undersizedLiveTargetCase(Harness &harness) {
    harness.begin();
    const uint32_t outside = rgba(192,48,24,128);
    auto source = baseState();
    source.context.frame.fbp += 8u;
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    for (uint32_t y = 64; y < 128; ++y)
        for (uint32_t x = 0; x < 128; ++x)
            writer.write(GS_PSM_CT32, source.context.frame.fbp << 5u,
                         kFrameWidthBlocks, x, y, outside);
    harness.submit(spriteBatch(source, 0, 0, 128, 64, rgba(32,64,96,128)));
    auto state = baseState();
    state.prim.tme = state.prim.fst = true;
    state.textureWidth = state.textureHeight = 128;
    state.context.tex0.tbp0 = source.context.frame.fbp << 5u;
    state.context.tex0.tbw = kFrameWidthBlocks;
    state.context.tex0.psm = GS_PSM_CT24;
    state.context.tex0.tfx = state.context.tex0.tcc = 1;
    state.texa.ta0 = 128;
    auto copy = spriteBatch(state, 0, 0, 16, 16, 0x80808080);
    copy.vertices[0].v = 80 * 16;
    copy.vertices[1].v = 96 * 16;
    copy.vertices[1].u = 16 * 16;
    harness.submit(copy);
    harness.finish();
    if (reportBackendError(harness, "undersized live target") ||
        harness.gpuPixel(8, 8) != outside || harness.gpu->stats().texturesFromLiveTargets != 0) {
        std::fprintf(stderr, "FAIL: live texture taps outside a target must read local memory\n");
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------
// Smooth 2D sprites. Palette textures from local memory, drawn at 4x and
// read back through Present (SnapshotVram is 1x). The option is set with
// setDisplayOptions and read by the draw path as an atomic.
// -----------------------------------------------------------------------

constexpr uint32_t kSmoothTextureBlock = 200u << 5u;
constexpr uint32_t kSmoothClutBlock = 232u << 5u;
constexpr uint32_t kSmoothTargetPage = 96u;
constexpr uint32_t kSmoothScale = 4u;
constexpr uint32_t kSmoothFrameWidth = kSurfaceWidth;
constexpr uint32_t kSmoothFrameHeight = kSurfaceHeight;

// Palette index i is entry (i & 15, i >> 4) of a 16x16 CT32 block: the CSM1
// layout with no offset, which is what the texture cache reads back.
void writePaletteTexture(Harness &harness, const std::vector<uint32_t> &palette,
                         uint32_t width, uint32_t height,
                         const std::function<uint32_t(uint32_t, uint32_t)> &indexAt) {
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    for (uint32_t i = 0u; i < 256u; ++i)
        writer.write(GS_PSM_CT32, kSmoothClutBlock, 1u, i & 15u, i >> 4u,
                     i < palette.size() ? palette[i] : 0u);
    for (uint32_t y = 0u; y < height; ++y)
        for (uint32_t x = 0u; x < width; ++x)
            writer.write(GS_PSM_T8, kSmoothTextureBlock, 1u, x, y, indexAt(x, y));
}

GSDrawState paletteState(uint32_t width, uint32_t height) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.context.tex0.tbp0 = kSmoothTextureBlock;
    state.context.tex0.tbw = 1u;
    state.context.tex0.psm = GS_PSM_T8;
    state.context.tex0.cbp = kSmoothClutBlock;
    state.context.tex0.cpsm = GS_PSM_CT32;
    state.context.tex0.csm = 0u;
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.textureWidth = width;
    state.textureHeight = height;
    return state;
}

// A sprite from screen (x0,y0) to (x1,y1) reading texels (0,0) to (u1,v1).
GSPrimitiveBatch texelSprite(const GSDrawState &state, float x0, float y0,
                             float x1, float y1, float u1, float v1) {
    GSPrimitiveBatch batch = spriteBatch(state, x0, y0, x1, y1, rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.vertices[0].u = 0u;
    batch.vertices[0].v = 0u;
    batch.vertices[1].u = static_cast<uint16_t>(u1 * 16.0f);
    batch.vertices[1].v = static_cast<uint16_t>(v1 * 16.0f);
    return batch;
}

// Shows the frame page through circuit 1 at its native size, read as `psm`.
PresentationFrame presentFrame(Harness &harness, uint32_t psm = GS_PSM_CT32) {
    GSPresentationRequest request{};
    request.pmode = 1u;
    request.dispfb1 = uint64_t(kFramePage) | (uint64_t(kFrameWidthBlocks) << 9u) |
                      (uint64_t(psm) << 15u);
    request.display1 = (uint64_t(kSmoothFrameWidth - 1u) << 32u) |
                       (uint64_t(kSmoothFrameHeight - 1u) << 44u);
    return harness.gpu->Present(request);
}

uint32_t hostPixel(const PresentationFrame &frame, uint32_t x, uint32_t y) {
    const size_t pitch = frame.rowPitchBytes != 0u ? frame.rowPitchBytes : size_t(frame.width) * 4u;
    uint32_t pixel = 0u;
    std::memcpy(&pixel, frame.pixels.data() + size_t(y) * pitch + size_t(x) * 4u, 4u);
    return pixel;
}

uint32_t channel(uint32_t pixel, uint32_t shift) {
    return (pixel >> shift) & 0xffu;
}

// A CT24 host write over a page whose alpha a CT32 draw wrote on the GPU, then read back.
// The colour of that page is current in local memory, so a CT24 texture read of it needs no
// resolve, while a CT32 read does. A draw over the page makes the next CT24 read resolve.
// Variants: a CT24 read (0 resolves); a CT32 read (1); a draw over the page, then a CT24
// read (1); a 128x64 draw and a 128x64 CT24 write, then a CT24 presentation (0 resolves),
// whose pixels must match the CPU backend's VRAM. At 1x and 2x, every variant must end
// with VRAM equal to the CPU backend's.
bool ct24RgbReadCase(Harness &harness) {
    constexpr uint32_t kSamplerFramePage = 64u;  // a page the frame never uses
    const auto sample = [&](uint32_t psm) {
        GSDrawState sampler = baseState();
        sampler.context.frame = {kSamplerFramePage, kFrameWidthBlocks, GS_PSM_CT32, 0u};
        sampler.prim.tme = true;
        sampler.prim.fst = true;
        sampler.textureWidth = 64u;
        sampler.textureHeight = 32u;
        sampler.context.tex0.tbp0 = kFramePage << 5u;
        sampler.context.tex0.tbw = 1u;
        sampler.context.tex0.psm = psm;
        sampler.context.tex0.tfx = 1u;
        sampler.context.tex0.tcc = 1u;
        harness.submit(texelSprite(sampler, 0.0f, 0.0f, 64.0f, 32.0f, 64.0f, 32.0f));
    };
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        for (uint32_t variant : {0u, 1u, 2u, 3u}) {
            harness.begin(0x5au);
            const GSDrawState state = baseState();
            // Variant 3 draws and uploads the whole 128x64 frame; the others use the first 64x32.
            const float drawWidth = variant == 3u ? 128.0f : 64.0f;
            const float drawHeight = variant == 3u ? 64.0f : 32.0f;
            const uint32_t writeWidth = variant == 3u ? 128u : 64u;
            const uint32_t writeHeight = variant == 3u ? 64u : 32u;
            harness.submit(spriteBatch(state, 0.0f, 0.0f, drawWidth, drawHeight,
                                       rgba(0x12u, 0x34u, 0x56u, 0x80u)));
            hostImage(harness, GS_PSM_CT24, 0u, 0u, 0u, writeWidth, writeHeight, 0x21u);
            const std::string name = "ct24 rgb read variant=" + std::to_string(variant) +
                                     " scale=" + std::to_string(scale);
            if (variant == 3u) {
                // The draw and the CT24 write both cover the frame whole, so local memory holds the
                // colour of every page while the GPU keeps only alpha. A CT24 presentation reads
                // colour alone, so it resolves nothing.
                const PresentationFrame frame = presentFrame(harness, GS_PSM_CT24);
                if (reportBackendError(harness, name.c_str()) || !frame.HasHostPixels() ||
                    harness.gpu->stats().colorResolves != 0u) {
                    std::fprintf(stderr, "FAIL: %s: resolves=%llu (expected 0)\n", name.c_str(),
                                 static_cast<unsigned long long>(harness.gpu->stats().colorResolves));
                    return false;
                }
                harness.cpu.Flush();
                harness.cpuReader.attach(harness.cpuVram.data(), kVramBytes);
                if (frame.width < kSurfaceWidth * scale || frame.height < kSurfaceHeight * scale) {
                    std::fprintf(stderr, "FAIL: %s: presented %ux%u, expected at least %ux%u\n",
                                 name.c_str(), frame.width, frame.height,
                                 kSurfaceWidth * scale, kSurfaceHeight * scale);
                    return false;
                }
                // Each GS pixel is a scale x scale block; its centre stands for it.
                for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
                    for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
                        const uint32_t got = hostPixel(frame, x * scale + scale / 2u,
                                                       y * scale + scale / 2u) & 0x00ffffffu;
                        const uint32_t want = harness.cpuReader.read(
                            GS_PSM_CT24, kFramePage << 5u, kFrameWidthBlocks, x, y) & 0x00ffffffu;
                        if (got != want) {
                            std::fprintf(stderr, "FAIL: %s: pixel (%u,%u) presents %06x, the CPU backend %06x\n",
                                         name.c_str(), x, y, got, want);
                            return false;
                        }
                    }
                }
                harness.finish();
                if (!sameVramAsCpu(harness, name.c_str(), scale))
                    return false;
                continue;
            }
            const uint32_t expected = variant == 0u ? 0u : 1u;
            if (variant == 0u)
                sample(GS_PSM_CT24);
            else if (variant == 1u)
                sample(GS_PSM_CT32);
            else {
                harness.submit(spriteBatch(state, 20.0f, 12.0f, 40.0f, 24.0f,
                                           rgba(0x90u, 0x30u, 0xc0u, 0x80u)));
                sample(GS_PSM_CT24);
            }
            harness.gpu->Flush();
            harness.cpu.Flush();
            if (reportBackendError(harness, name.c_str()) ||
                harness.gpu->stats().colorResolves != expected) {
                std::fprintf(stderr, "FAIL: %s: resolves=%llu (expected %u)\n", name.c_str(),
                             static_cast<unsigned long long>(harness.gpu->stats().colorResolves),
                             expected);
                return false;
            }
            harness.finish();
            if (!sameVramAsCpu(harness, name.c_str(), scale))
                return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// Live CT24/CT16/CT16S targets sampled bilinearly at 2x-8x. Sampling a live target
// expands its texels through TEXA (the path that sets misc.z in the shader). Two
// oracles:
//   * Fast path against general path, exact. REPEAT and CLAMP may take the fast
//     path; a region wrap that covers the whole texture gives the same texel
//     indices through the general path. The two must match bit for bit.
//   * The same texels stored already expanded in a CT32 target (no TEXA). Its
//     texels are UNORM reads, while TEXA divides the stored byte by 255 in
//     float, so the two can differ by one step in the last bit: one step per
//     channel is allowed here. Region wraps are checked this way.
constexpr uint32_t kTexaTexels = 16u;        // GS texture size, a power of two
constexpr uint32_t kTexaSourcePage = 40u;    // the CT24/CT16 live target
constexpr uint32_t kTexaExpandedPage = 72u;  // the same texels, expanded, in CT32
constexpr uint32_t kTexaTa0 = 0x40u;
constexpr uint32_t kTexaTa1 = 0xc0u;

// TEXA expansion of one stored live texel, as expandLiveTexel does it in gs_draw.frag
// for each fetched tap. CT16 and CT16S share one layout, so both expand the same way.
uint32_t expandLiveTexel(uint32_t raw, uint32_t psm, bool aem) {
    uint32_t r = raw & 0xffu;
    uint32_t g = (raw >> 8u) & 0xffu;
    uint32_t b = (raw >> 16u) & 0xffu;
    const uint32_t a = raw >> 24u;
    const bool ct16 = psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    const bool alphaBit = ct16 && a >= 128u;
    if (ct16) {
        r &= ~7u;
        g &= ~7u;
        b &= ~7u;
    }
    const bool transparent = !alphaBit && aem && r == 0u && g == 0u && b == 0u;
    const uint32_t alpha = transparent ? 0u : alphaBit ? kTexaTa1 : kTexaTa0;
    return rgba(static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b),
                static_cast<uint8_t>(alpha));
}

// Stored content, per triangle: each GS texel is split on its diagonal, and the two
// triangles hold different content, so the physical texels inside one GS texel are
// not all equal. Half 0 is the triangle above the diagonal, half 1 the one below.
// Full 8-bit rgb (CT16 keeps only the top five bits, so its expansion changes
// these), black texels for AEM, and alpha at 0, below and above the CT16 alpha bit.
uint32_t liveTexel(uint32_t x, uint32_t y, uint32_t half) {
    const uint32_t s = 2u * x + half;  // one index per triangle
    const bool black = (s + y) % 5u == 0u;
    const uint32_t r = black ? 0u : (s * 37u + y * 11u) & 0xffu;
    const uint32_t g = black ? 0u : (s * 5u + y * 29u + 3u) & 0xffu;
    const uint32_t b = black ? 0u : (s * 17u + y * 3u + 5u) & 0xffu;
    const uint32_t alphas[3] = {0x00u, 0x80u, 0xffu};
    return rgba(static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b),
                static_cast<uint8_t>(alphas[(s * 5u + y * 7u) % 3u]));
}

// Each GS texel is two triangles split on its diagonal, in `page` as `psm`. A flat
// sprite per texel would give every physical texel inside it one colour, so a
// sampler that dropped the sub-texel position would still match. The triangles are
// flat rather than Gouraud: the expanded copy must match the source per pixel, and
// TEXA expansion is not linear, so interpolated colours would not expand to the same
// values.
void drawLiveTexels(Harness &harness, uint32_t page, uint32_t psm,
                    const std::function<uint32_t(uint32_t, uint32_t, uint32_t)> &colorAt) {
    auto state = baseState();
    state.context.frame.fbp = page;
    state.context.frame.psm = psm;
    for (uint32_t y = 0u; y < kTexaTexels; ++y) {
        for (uint32_t x = 0u; x < kTexaTexels; ++x) {
            const float x0 = float(x);
            const float y0 = float(y);
            const float x1 = x0 + 1.0f;
            const float y1 = y0 + 1.0f;
            harness.gpu->Submit(triangleBatch(state, x0, y0, x1, y0, x1, y1, colorAt(x, y, 0u)));
            harness.gpu->Submit(triangleBatch(state, x0, y0, x1, y1, x0, y1, colorAt(x, y, 1u)));
        }
    }
}

// Draws the content, then samples it over the whole surface at `scale` with texel
// coordinates running past the texture edge, and presents the result. `expanded`
// picks the CT32 copy of the TEXA-expanded texels instead of the live target.
bool texaSampleScene(Harness &harness, uint32_t scale, uint32_t psm, bool aem, uint64_t wrap,
                     bool expanded, PresentationFrame &out, std::vector<uint32_t> &vram) {
    harness.gpu->setResolutionScale(scale);
    harness.begin();
    if (expanded) {
        drawLiveTexels(harness, kTexaExpandedPage, GS_PSM_CT32,
                       [&](uint32_t x, uint32_t y, uint32_t half) {
                           return expandLiveTexel(liveTexel(x, y, half), psm, aem);
                       });
    } else {
        drawLiveTexels(harness, kTexaSourcePage, psm,
                       [](uint32_t x, uint32_t y, uint32_t half) { return liveTexel(x, y, half); });
    }
    auto state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.linearFilter = true;
    state.textureWidth = static_cast<uint16_t>(kTexaTexels);
    state.textureHeight = static_cast<uint16_t>(kTexaTexels);
    state.context.tex0.tbp0 = (expanded ? kTexaExpandedPage : kTexaSourcePage) << 5u;
    state.context.tex0.tbw = kFrameWidthBlocks;
    state.context.tex0.psm = expanded ? GS_PSM_CT32 : psm;
    state.context.tex0.tw = 4u;
    state.context.tex0.th = 4u;
    state.context.tex0.tfx = 0u;
    state.context.tex0.tcc = 1u;
    state.texa.ta0 = static_cast<uint8_t>(kTexaTa0);
    state.texa.ta1 = static_cast<uint8_t>(kTexaTa1);
    state.texa.aem = aem;
    state.context.clamp = wrap;
    auto batch = spriteBatch(state, 0.0f, 0.0f, float(kSurfaceWidth), float(kSurfaceHeight),
                             rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.vertices[0].u = 0u;
    batch.vertices[0].v = 0u;
    batch.vertices[1].u = static_cast<uint16_t>((kTexaTexels + 8u) * 16u);
    batch.vertices[1].v = static_cast<uint16_t>((kTexaTexels + 8u) * 16u);
    harness.gpu->Submit(batch);
    out = presentFrame(harness);
    harness.gpu->setResolutionScale(1u);
    // The presented screen has no alpha, so the frame page is also read back from VRAM.
    harness.finish();
    vram.resize(static_cast<size_t>(kSurfaceWidth) * kSurfaceHeight);
    for (uint32_t y = 0u; y < kSurfaceHeight; ++y)
        for (uint32_t x = 0u; x < kSurfaceWidth; ++x)
            vram[static_cast<size_t>(y) * kSurfaceWidth + x] = harness.gpuPixel(x, y);
    if (reportBackendError(harness, "live target TEXA scaled"))
        return false;
    const uint64_t sampled = harness.gpu->stats().texturesFromLiveTargets;
    if (sampled != 1u) {
        std::fprintf(stderr, "FAIL: live target TEXA scaled: %llu texture(s) from live targets, expected 1\n",
                     static_cast<unsigned long long>(sampled));
        return false;
    }
    return out.HasHostPixels();
}

// Wraps of the sampled texture (16 texels). The region wraps that cover the whole
// texture give the same texel indices as REPEAT and CLAMP, but never take the fast
// path, so they stand for the general path.
constexpr uint64_t kTexaRepeat = 0u;
constexpr uint64_t kTexaClamp = 1u | (1ull << 2u);
constexpr uint64_t kTexaRegionRepeatAll = 3u | (3ull << 2u) | (0xfull << 4u) | (0xfull << 24u);
constexpr uint64_t kTexaRegionClampAll = 2u | (2ull << 2u) | (15ull << 14u) | (15ull << 34u);
// Region wraps that cut into the texture: a clamp to inner edges, and a mask with an OR.
constexpr uint64_t kTexaRegionClampInner = 2u | (2ull << 2u) | (2ull << 4u) | (13ull << 14u) |
                                           (3ull << 24u) | (12ull << 34u);
constexpr uint64_t kTexaRegionRepeatInner = 3u | (3ull << 2u) | (0x7ull << 4u) | (0x8ull << 14u) |
                                            (0x3ull << 24u) | (0x4ull << 34u);

std::string hexOf(uint64_t value) {
    char buffer[24];
    std::snprintf(buffer, sizeof buffer, "%llx", static_cast<unsigned long long>(value));
    return buffer;
}

// Largest difference over the four channels of two presented pixels.
uint32_t maxChannelDiff(uint32_t a, uint32_t b) {
    uint32_t worst = 0u;
    for (uint32_t shift = 0u; shift < 32u; shift += 8u) {
        const uint32_t ca = channel(a, shift);
        const uint32_t cb = channel(b, shift);
        worst = std::max(worst, ca > cb ? ca - cb : cb - ca);
    }
    return worst;
}

// The colour channels of a packed pixel; the top byte is alpha (see rgba).
constexpr uint32_t kColourBits = 0x00ffffffu;

// Pixel by pixel within `tolerance` per channel. Nothing sampled is a failure, since
// a comparison of two empty frames proves nothing. Only colour counts toward that:
// alpha alone is not sampled content, and a frame whose alpha is set everywhere
// would otherwise always count as sampled.
bool framesMatch(const PresentationFrame &got, const PresentationFrame &want, uint32_t tolerance,
                 const std::string &label) {
    if (got.width != want.width || got.height != want.height) {
        std::fprintf(stderr, "FAIL: live target TEXA scaled [%s]: %ux%u against %ux%u\n", label.c_str(),
                     got.width, got.height, want.width, want.height);
        return false;
    }
    uint32_t lit = 0u;
    for (uint32_t y = 0u; y < want.height; ++y) {
        for (uint32_t x = 0u; x < want.width; ++x) {
            const uint32_t g = hostPixel(got, x, y);
            const uint32_t w = hostPixel(want, x, y);
            if ((w & kColourBits) != 0u)
                ++lit;
            if (maxChannelDiff(g, w) > tolerance) {
                std::fprintf(stderr, "FAIL: live target TEXA scaled [%s] (%u,%u) got=%08x want=%08x\n",
                             label.c_str(), x, y, g, w);
                return false;
            }
        }
    }
    if (lit == 0u) {
        std::fprintf(stderr, "FAIL: live target TEXA scaled [%s]: nothing sampled\n", label.c_str());
        return false;
    }
    return true;
}

// The VRAM frame page, pixel by pixel within `tolerance` per channel. Alpha is in it,
// but the empty check counts colour only, as framesMatch does.
bool vramMatch(const std::vector<uint32_t> &got, const std::vector<uint32_t> &want, uint32_t tolerance,
               const std::string &label) {
    uint32_t lit = 0u;
    for (size_t i = 0u; i < want.size(); ++i) {
        if ((want[i] & kColourBits) != 0u)
            ++lit;
        if (maxChannelDiff(got[i], want[i]) > tolerance) {
            std::fprintf(stderr, "FAIL: live target TEXA scaled [%s] VRAM (%zu,%zu) got=%08x want=%08x\n",
                         label.c_str(), i % kSurfaceWidth, i / kSurfaceWidth, got[i], want[i]);
            return false;
        }
    }
    if (lit == 0u) {
        std::fprintf(stderr, "FAIL: live target TEXA scaled [%s]: VRAM frame empty\n", label.c_str());
        return false;
    }
    return true;
}

bool liveTargetTexaScaledCase(Harness &harness) {
    constexpr uint32_t scales[] = {2u, 3u, 4u, 6u, 8u};
    constexpr uint32_t psms[] = {GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S};
    constexpr uint64_t expandedWraps[] = {kTexaRepeat, kTexaClamp, kTexaRegionClampInner,
                                          kTexaRegionRepeatInner};
    const std::pair<uint64_t, uint64_t> fastAgainstGeneral[] = {
        {kTexaRepeat, kTexaRegionRepeatAll},
        {kTexaClamp, kTexaRegionClampAll},
    };
    for (const uint32_t scale : scales) {
        for (const uint32_t psm : psms) {
            for (const bool aem : {false, true}) {
                const std::string where = "scale " + std::to_string(scale) + " psm " +
                                          std::to_string(psm) + (aem ? " aem" : " no-aem");
                for (const auto &[fast, general] : fastAgainstGeneral) {
                    PresentationFrame a;
                    PresentationFrame b;
                    std::vector<uint32_t> va;
                    std::vector<uint32_t> vb;
                    const std::string label = where + " wrap " + hexOf(fast) + " vs general " + hexOf(general);
                    if (!texaSampleScene(harness, scale, psm, aem, fast, false, a, va) ||
                        !texaSampleScene(harness, scale, psm, aem, general, false, b, vb) ||
                        !framesMatch(a, b, 0u, label) || !vramMatch(va, vb, 0u, label)) {
                        harness.gpu->setResolutionScale(1u);
                        return false;
                    }
                }
                for (const uint64_t wrap : expandedWraps) {
                    PresentationFrame source;
                    PresentationFrame expanded;
                    std::vector<uint32_t> vs;
                    std::vector<uint32_t> ve;
                    const std::string label = where + " wrap " + hexOf(wrap) + " vs expanded CT32";
                    if (!texaSampleScene(harness, scale, psm, aem, wrap, false, source, vs) ||
                        !texaSampleScene(harness, scale, psm, aem, wrap, true, expanded, ve) ||
                        !framesMatch(source, expanded, 1u, label) || !vramMatch(vs, ve, 1u, label)) {
                        harness.gpu->setResolutionScale(1u);
                        return false;
                    }
                }
            }
        }
    }
    harness.gpu->setResolutionScale(1u);
    return !reportBackendError(harness, "live target TEXA scaled");
}

// Runs one scene at `scale` with the 2D filter on or off, then presents it as
// `psm`. The scene picks the framebuffer format; `psm` must match it.
PresentationFrame renderSmoothAs(Harness &harness, dq8::gfx::SdlGpuSmooth2d mode, uint32_t scale, uint32_t psm,
                                 const std::function<void(Harness &)> &scene) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.smooth2d = mode;
    harness.gpu->setDisplayOptions(options);
    harness.gpu->setResolutionScale(scale);
    harness.begin();
    scene(harness);
    PresentationFrame frame = presentFrame(harness, psm);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

PresentationFrame renderSmooth(Harness &harness, dq8::gfx::SdlGpuSmooth2d mode,
                               const std::function<void(Harness &)> &scene) {
    return renderSmoothAs(harness, mode, kSmoothScale, GS_PSM_CT32, scene);
}

// Sets smooth2d back to off when a case ends, whatever the case left it at.
struct SmoothOffOnExit {
    explicit SmoothOffOnExit(Harness &h) : harness(h) {}
    ~SmoothOffOnExit() {
        dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
        options.smooth2d = dq8::gfx::SdlGpuSmooth2d::Off;
        harness.gpu->setDisplayOptions(options);
    }
    Harness &harness;
};

bool smoothBackendOk(Harness &harness, const char *caseName, const PresentationFrame &frame) {
    if (reportBackendError(harness, caseName) || !frame.HasHostPixels()) {
        std::fprintf(stderr, "FAIL: %s: no host pixels\n", caseName);
        return false;
    }
    return true;
}

// A sharp edge in the texels: 22 white texels and one red, sprite 22 px wide
// reading U 0..23. The GS never reaches the red texel, so no pixel may be red.
bool smoothSharpEdgeCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(255u, 255u, 255u, 255u);
    palette[2] = rgba(255u, 0u, 0u, 255u);
    palette[3] = rgba(0u, 0u, 0u, 255u);
    const auto indexAt = [](uint32_t x, uint32_t) -> uint32_t {
        return x < 22u ? 1u : (x == 22u ? 2u : 3u);
    };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 32u, 32u, indexAt);
        h.gpu->Submit(texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 22.0f, 16.0f, 23.0f, 16.0f));
    };
    const auto reddish = [](const PresentationFrame &frame) {
        uint32_t count = 0u;
        for (uint32_t y = 0u; y < 16u * kSmoothScale; ++y)
            for (uint32_t x = 0u; x < 22u * kSmoothScale; ++x) {
                const uint32_t pixel = hostPixel(frame, x, y);
                if (int(channel(pixel, 0)) - int(channel(pixel, 8)) > 32) ++count;
            }
        return count;
    };
    const PresentationFrame off = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Off, scene);
    if (!smoothBackendOk(harness, "smooth sharp edge (off)", off)) return false;
    const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Bicubic, scene);
    if (!smoothBackendOk(harness, "smooth sharp edge (on)", on)) return false;
    std::printf("smooth sharp edge: reddish pixels off=%u on=%u\n", reddish(off), reddish(on));
    if (reddish(on) != 0u) {
        std::fprintf(stderr, "FAIL: smooth sharp edge: %u reddish pixels with the 2D filter on\n",
                     reddish(on));
        return false;
    }
    return true;
}

// A black/white border between texels 9 and 10, 1:1 sprite. Host x=39 is in
// texel 9 and x=40 in texel 10 at 4x.
bool smoothBorderCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(0u, 0u, 0u, 255u);
    palette[2] = rgba(255u, 255u, 255u, 255u);
    const auto indexAt = [](uint32_t x, uint32_t) -> uint32_t { return x < 10u ? 1u : 2u; };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 32u, 32u, indexAt);
        h.gpu->Submit(texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    const uint32_t row = 34u;
    const PresentationFrame off = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Off, scene);
    if (!smoothBackendOk(harness, "smooth border (off)", off)) return false;
    const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Bicubic, scene);
    if (!smoothBackendOk(harness, "smooth border (on)", on)) return false;
    const uint32_t offLeft = channel(hostPixel(off, 39u, row), 0u);
    const uint32_t offRight = channel(hostPixel(off, 40u, row), 0u);
    const uint32_t onLeft = channel(hostPixel(on, 39u, row), 0u);
    const uint32_t onRight = channel(hostPixel(on, 40u, row), 0u);
    std::printf("smooth border R: off x39=%u x40=%u, on x39=%u x40=%u\n",
                offLeft, offRight, onLeft, onRight);
    if (offLeft != 0u || offRight != 255u) {
        std::fprintf(stderr, "FAIL: smooth border: point sampling should give 0 and 255\n");
        return false;
    }
    if (!(40u < onLeft && onLeft < 128u && 128u < onRight && onRight < 215u)) {
        std::fprintf(stderr, "FAIL: smooth border: on gives x39=%u x40=%u\n", onLeft, onRight);
        return false;
    }
    return true;
}

// A staircase of 2x2 white texel blocks along the diagonal on black, with a red
// column at texel 16 just outside the 16 texels the sprite reads. MMPX only
// draws texels from the sprite, so every output pixel must stay pure black or
// white, no red may show, and the diagonal must change from point sampling.
bool mmpxDiagonalCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(255u, 255u, 255u, 255u);
    palette[2] = rgba(255u, 0u, 0u, 255u);
    palette[3] = rgba(0u, 0u, 0u, 255u);
    const auto indexAt = [](uint32_t x, uint32_t y) -> uint32_t {
        if (x >= 16u)
            return 2u;
        return (x / 2u == y / 2u) ? 1u : 3u;
    };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 32u, 32u, indexAt);
        h.gpu->Submit(texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    const PresentationFrame off = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Off, scene);
    if (!smoothBackendOk(harness, "mmpx diagonal (off)", off)) return false;
    const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Mmpx, scene);
    if (!smoothBackendOk(harness, "mmpx diagonal (mmpx)", on)) return false;

    const uint32_t size = 16u * kSmoothScale;
    uint32_t changed = 0u;
    uint32_t reddish = 0u;
    bool paletteOnly = true;
    for (uint32_t y = 0u; y < size; ++y)
        for (uint32_t x = 0u; x < size; ++x) {
            const uint32_t pixel = hostPixel(on, x, y);
            const uint32_t r = channel(pixel, 0u);
            const uint32_t g = channel(pixel, 8u);
            const uint32_t b = channel(pixel, 16u);
            if (!((r == 0u || r == 255u) && g == r && b == r)) paletteOnly = false;
            if (int(r) - int(g) > 32) ++reddish;
            if (pixel != hostPixel(off, x, y)) ++changed;
        }
    std::printf("mmpx diagonal: changed=%u reddish=%u palette-only=%d\n", changed, reddish,
                paletteOnly ? 1 : 0);
    if (reddish != 0u) {
        std::fprintf(stderr, "FAIL: mmpx diagonal: %u reddish pixels outside the sprite\n", reddish);
        return false;
    }
    if (!paletteOnly) {
        std::fprintf(stderr, "FAIL: mmpx diagonal: output has colours that are not in the texels\n");
        return false;
    }
    if (changed == 0u) {
        std::fprintf(stderr, "FAIL: mmpx diagonal: MMPX output equals point sampling\n");
        return false;
    }
    return true;
}

// A one-texel diagonal: texel (x,x) is white at alpha 128, every other texel is
// white at alpha 0. Present forces the output opaque, so an alpha test (keep
// alpha >= 64, the rest stays black) shows which texels MMPX drew. Host (20,18)
// is the bottom-left quadrant of texel (5,4); the rule draws it from the diagonal
// texel (5,5). Host (22,16) is the top-right quadrant, drawn from (5,4) itself,
// which is transparent. Swapping K and L, a 180 degree quadrant turn, or ignoring
// alpha in the comparison key each reverses one of the two.
bool mmpxAlphaDiagonalCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    // Alpha test GEQUAL with reference 64 (the TEST register: ATE, ATST, AREF).
    constexpr uint64_t kAlphaGEqual64 = 1ull | (5ull << 1u) | (64ull << 4u);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(255u, 255u, 255u, 128u);
    palette[2] = rgba(255u, 255u, 255u, 0u);
    const auto indexAt = [](uint32_t x, uint32_t y) -> uint32_t { return x == y ? 1u : 2u; };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 32u, 32u, indexAt);
        GSPrimitiveBatch batch =
            texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f);
        batch.state.context.test = kDepthAlways | kAlphaGEqual64;
        h.gpu->Submit(batch);
    };
    const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Mmpx, scene);
    if (!smoothBackendOk(harness, "mmpx alpha diagonal", on)) return false;
    const uint32_t lit = channel(hostPixel(on, 20u, 18u), 0u);
    const uint32_t dark = channel(hostPixel(on, 22u, 16u), 0u);
    std::printf("mmpx alpha diagonal: host (20,18) r=%u, host (22,16) r=%u\n", lit, dark);
    if (lit < 128u) {
        std::fprintf(stderr, "FAIL: mmpx alpha diagonal: host (20,18) should be visible\n");
        return false;
    }
    if (dark >= 128u) {
        std::fprintf(stderr, "FAIL: mmpx alpha diagonal: host (22,16) should be transparent\n");
        return false;
    }
    return true;
}

// The sprite reads texels 8..23 only. The texels outside that rectangle are white
// in one frame and black in the other, the two colours the inside uses. MMPX must
// not read them: a neighbour outside the rectangle has to be ignored, so the two
// frames match pixel for pixel. Red and blue outside would not test this, since
// no rule compares them with an inside colour.
bool mmpxRectCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(255u, 255u, 255u, 255u);
    palette[3] = rgba(0u, 0u, 0u, 255u);
    const auto renderWithFill = [&](uint32_t outside) {
        const auto indexAt = [outside](uint32_t x, uint32_t y) -> uint32_t {
            const bool inside = x >= 8u && x < 24u && y >= 8u && y < 24u;
            if (!inside)
                return outside;
            return ((x + y) & 3u) < 2u ? 1u : 3u;
        };
        const auto scene = [&](Harness &h) {
            writePaletteTexture(h, palette, 32u, 32u, indexAt);
            GSPrimitiveBatch batch =
                texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 24.0f, 24.0f);
            batch.vertices[0].u = static_cast<uint16_t>(8u * 16u);
            batch.vertices[0].v = static_cast<uint16_t>(8u * 16u);
            h.gpu->Submit(batch);
        };
        return renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Mmpx, scene);
    };
    const PresentationFrame white = renderWithFill(1u);
    if (!smoothBackendOk(harness, "mmpx rect (white fill)", white)) return false;
    const PresentationFrame black = renderWithFill(3u);
    if (!smoothBackendOk(harness, "mmpx rect (black fill)", black)) return false;

    uint32_t differ = 0u;
    for (uint32_t y = 0u; y < 16u * kSmoothScale; ++y)
        for (uint32_t x = 0u; x < 16u * kSmoothScale; ++x)
            if (hostPixel(white, x, y) != hostPixel(black, x, y)) ++differ;
    std::printf("mmpx rect: pixels differing between white and black outside=%u\n", differ);
    if (differ != 0u) {
        std::fprintf(stderr,
                     "FAIL: mmpx rect: %u pixels change with the texels outside the sprite\n",
                     differ);
        return false;
    }
    return true;
}

// A plain 8x8 white square on black, drawn 1:1. There is no diagonal to fill and
// no corner MMPX rounds here, so its output must equal point sampling exactly.
bool mmpxSquareCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(255u, 255u, 255u, 255u);
    palette[3] = rgba(0u, 0u, 0u, 255u);
    const auto indexAt = [](uint32_t x, uint32_t y) -> uint32_t {
        return (x >= 4u && x < 12u && y >= 4u && y < 12u) ? 1u : 3u;
    };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 32u, 32u, indexAt);
        h.gpu->Submit(texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    const PresentationFrame off = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Off, scene);
    if (!smoothBackendOk(harness, "mmpx square (off)", off)) return false;
    const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Mmpx, scene);
    if (!smoothBackendOk(harness, "mmpx square (mmpx)", on)) return false;

    uint32_t differ = 0u;
    for (uint32_t y = 0u; y < 16u * kSmoothScale; ++y)
        for (uint32_t x = 0u; x < 16u * kSmoothScale; ++x)
            if (hostPixel(on, x, y) != hostPixel(off, x, y)) ++differ;
    std::printf("mmpx square: pixels differing from off=%u\n", differ);
    if (differ != 0u) {
        std::fprintf(stderr, "FAIL: mmpx square: MMPX differs from off in %u pixels\n", differ);
        return false;
    }
    return true;
}

// The sprite reads texels 8..23 of a striped square ringed by red texels, which
// it never reads. Clamping the filter to that square keeps every red texel out
// of the sprite (12 reddish pixels at 4x without the clamp). The stripes are
// (x-y) mod 5 < 3: 45-degree edges, the only edges ScaleFX changes, so the edge
// must differ from point sampling. The two corners of a 45-degree edge hold the
// same colour when the period is a power of two, so a transposed decode grid
// gave the same output; with period 5 they differ, and the pinned 6x pixels
// catch the transposition.
bool scaleFxDiagonalCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(255u, 255u, 255u, 255u);
    palette[2] = rgba(255u, 0u, 0u, 255u);
    palette[3] = rgba(0u, 0u, 0u, 255u);
    const auto indexAt = [](uint32_t x, uint32_t y) -> uint32_t {
        const bool inside = x >= 8u && x < 24u && y >= 8u && y < 24u;
        if (!inside)
            return 2u;
        return ((x + 4u * y) % 5u) < 3u ? 1u : 3u;
    };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 32u, 32u, indexAt);
        GSPrimitiveBatch batch =
            texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 24.0f, 24.0f);
        batch.vertices[0].u = static_cast<uint16_t>(8u * 16u);
        batch.vertices[0].v = static_cast<uint16_t>(8u * 16u);
        h.gpu->Submit(batch);
    };
    const PresentationFrame off = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Off, scene);
    if (!smoothBackendOk(harness, "scalefx diagonal (off)", off)) return false;
    const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::ScaleFx, scene);
    if (!smoothBackendOk(harness, "scalefx diagonal (scalefx)", on)) return false;

    const uint32_t size = 16u * kSmoothScale;
    uint32_t changed = 0u;
    uint32_t reddish = 0u;
    for (uint32_t y = 0u; y < size; ++y)
        for (uint32_t x = 0u; x < size; ++x) {
            const uint32_t pixel = hostPixel(on, x, y);
            if (int(channel(pixel, 0u)) - int(channel(pixel, 8u)) > 32) ++reddish;
            if (pixel != hostPixel(off, x, y)) ++changed;
        }
    std::printf("scalefx diagonal: changed=%u reddish=%u\n", changed, reddish);
    if (reddish != 0u) {
        std::fprintf(stderr, "FAIL: scalefx diagonal: %u reddish pixels outside the sprite\n", reddish);
        return false;
    }
    if (changed == 0u) {
        std::fprintf(stderr, "FAIL: scalefx diagonal: ScaleFX output equals point sampling\n");
        return false;
    }

    // Pinned 6x pixels, taken from this build: each is pure white or pure black
    // (the palette colours), and each differs from the output of a transposed
    // decode grid.
    const PresentationFrame on6 = renderSmoothAs(harness, dq8::gfx::SdlGpuSmooth2d::ScaleFx, 6u,
                                                 GS_PSM_CT32, scene);
    struct Pin {
        uint32_t x;
        uint32_t y;
        bool white;
    };
    const Pin pins[] = {{22u, 0u, false},  {31u, 16u, true}, {55u, 28u, false}, {85u, 40u, true},
                        {19u, 53u, false}, {61u, 65u, false}, {47u, 76u, true}, {17u, 85u, false}};
    for (const Pin &pin : pins) {
        const uint32_t pixel = hostPixel(on6, pin.x, pin.y);
        const uint32_t want = pin.white ? 255u : 0u;
        if (channel(pixel, 0u) != want || channel(pixel, 8u) != want || channel(pixel, 16u) != want) {
            std::fprintf(stderr,
                         "FAIL: scalefx diagonal: 6x pixel (%u,%u) is %02x%02x%02x, expected %s\n",
                         pin.x, pin.y, channel(pixel, 16u), channel(pixel, 8u), channel(pixel, 0u),
                         pin.white ? "white" : "black");
            return false;
        }
    }
    return true;
}

// A white glyph on transparent texels. The filter must give partial alpha at
// the edge, and no visible pixel may be darkened.
// Host writes through the transfer path. That is what invalidates the texture
// cache (the direct VRAM writes of writePaletteTexture are only seen by a build).
void transferPalette(Harness &harness, const std::vector<uint32_t> &palette) {
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = kSmoothClutBlock;
    command.bitbltbuf.dbw = 1u;
    command.bitbltbuf.dpsm = GS_PSM_CT32;
    command.trxreg.rrw = command.trxreg.rrh = 16u;
    harness.gpu->BeginTransfer(command);
    for (uint32_t offset = 0u; offset < 1024u;) {
        const uint32_t count = std::min(71u, 1024u - offset);
        harness.gpu->UploadImage(reinterpret_cast<const uint8_t *>(palette.data()) + offset, count);
        offset += count;
    }
}

// Writes a width x height rectangle of 8-bit indices at the texture's origin, in a
// texture `blocksWide` 64-texel blocks across.
void transferTexels(Harness &harness, uint32_t blocksWide, uint32_t width, uint32_t height,
                    const std::function<uint32_t(uint32_t, uint32_t)> &indexAt) {
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = kSmoothTextureBlock;
    command.bitbltbuf.dbw = static_cast<uint8_t>(blocksWide);
    command.bitbltbuf.dpsm = GS_PSM_T8;
    command.trxreg.rrw = static_cast<uint16_t>(width);
    command.trxreg.rrh = static_cast<uint16_t>(height);
    std::vector<uint8_t> payload(static_cast<size_t>(width) * height);
    for (uint32_t y = 0u; y < height; ++y)
        for (uint32_t x = 0u; x < width; ++x)
            payload[static_cast<size_t>(y) * width + x] = static_cast<uint8_t>(indexAt(x, y));
    harness.gpu->BeginTransfer(command);
    for (size_t offset = 0u; offset < payload.size();) {
        const size_t count = std::min<size_t>(71u, payload.size() - offset);
        harness.gpu->UploadImage(payload.data() + offset, static_cast<uint32_t>(count));
        offset += count;
    }
}

// The ScaleFX output of one sprite must follow the texture: the palette and the
// texels are changed by host writes after the sprite was drawn, without a
// Reset, and the next draw has to show the change. Without the serial moving,
// ScaleFX keeps the result of the old texels and the frame does not change.
bool scaleFxSerialCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> paletteA(256u, 0u);
    paletteA[1] = rgba(255u, 255u, 255u, 255u);
    paletteA[3] = rgba(0u, 0u, 0u, 255u);
    std::vector<uint32_t> paletteB(256u, 0u);
    paletteB[1] = rgba(0u, 160u, 255u, 255u);
    paletteB[3] = rgba(255u, 200u, 0u, 255u);
    const auto stripes = [](uint32_t x, uint32_t y) -> uint32_t {
        return ((x + 4u * y) % 5u) < 3u ? 1u : 3u;
    };
    const auto bars = [](uint32_t x, uint32_t) -> uint32_t { return (x & 4u) ? 1u : 3u; };
    // 256x128 texels, four blocks across: two page cells across and two down. A
    // write inside one cell dirties only that cell, so it is a partial update.
    constexpr uint32_t kBlocksWide = 4u;
    GSDrawState state = paletteState(256u, 128u);
    state.context.tex0.tbw = kBlocksWide;
    const auto scene = [&](Harness &h) {
        h.gpu->Submit(texelSprite(state, 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.smooth2d = dq8::gfx::SdlGpuSmooth2d::ScaleFx;
    harness.gpu->setDisplayOptions(options);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    transferPalette(harness, paletteA);
    transferTexels(harness, kBlocksWide, 256u, 128u, stripes);
    scene(harness);
    const PresentationFrame first = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (first)", first)) return false;

    // Palette and texels change, then a draw in the same frame: a whole update.
    transferPalette(harness, paletteB);
    transferTexels(harness, kBlocksWide, 64u, 32u, bars);
    scene(harness);
    const PresentationFrame second = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (changed)", second)) return false;

    // The next frame, with nothing written: the output stays as it was.
    scene(harness);
    const PresentationFrame third = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (unchanged)", third)) return false;

    // Back to the first contents: the output must be the first frame again.
    transferPalette(harness, paletteA);
    transferTexels(harness, kBlocksWide, 64u, 32u, stripes);
    scene(harness);
    const PresentationFrame fourth = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (restored)", fourth)) return false;

    // Eight texels at the corner change with the palette as it is: a partial
    // update, which must still move the serial.
    transferTexels(harness, kBlocksWide, 8u, 8u, bars);
    scene(harness);
    const PresentationFrame fifth = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (partial)", fifth)) return false;
    scene(harness);
    const PresentationFrame sixth = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (partial unchanged)", sixth)) return false;
    transferTexels(harness, kBlocksWide, 8u, 8u, stripes);
    scene(harness);
    const PresentationFrame seventh = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (partial restored)", seventh)) return false;

    // (b) A whole write of bars, then a partial write of stripes over 128x64. The
    // tile hashes of the whole write must be known, or the partial write is taken
    // for unchanged and the output keeps the bars.
    transferTexels(harness, kBlocksWide, 256u, 128u, bars);
    scene(harness);
    const PresentationFrame barsWhole = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (bars whole)", barsWhole)) return false;
    transferTexels(harness, kBlocksWide, 128u, 64u, stripes);
    scene(harness);
    const PresentationFrame stripesPartial = presentFrame(harness, GS_PSM_CT32);
    if (!smoothBackendOk(harness, "scalefx serial (stripes partial)", stripesPartial)) return false;

    // (c) A-B-A-B-A on the whole texture: the repeats are served by the hash cache
    // and must show the same contents as the first pass.
    const auto wholeStripes = [&] {
        transferTexels(harness, kBlocksWide, 256u, 128u, stripes);
        scene(harness);
        return presentFrame(harness, GS_PSM_CT32);
    };
    const auto wholeBars = [&] {
        transferTexels(harness, kBlocksWide, 256u, 128u, bars);
        scene(harness);
        return presentFrame(harness, GS_PSM_CT32);
    };
    const PresentationFrame cycleA1 = wholeStripes();
    const PresentationFrame cycleB1 = wholeBars();
    const PresentationFrame cycleA2 = wholeStripes();
    const PresentationFrame cycleB2 = wholeBars();
    const PresentationFrame cycleA3 = wholeStripes();
    if (!smoothBackendOk(harness, "scalefx serial (cycle A3)", cycleA3)) return false;
    if (!smoothBackendOk(harness, "scalefx serial (cycle B2)", cycleB2)) return false;

    // (a) Alpha alone differs. Index 1 is black at alpha 0, index 2 the same black
    // at alpha 0x80. The 2x2 write changes the alpha of texels (1,0) and (1,1) only:
    // in the old hashBytes those two changes cancelled and the tile hash did not move.
    std::vector<uint32_t> paletteC(256u, 0u);
    paletteC[1] = rgba(0u, 0u, 0u, 0u);
    paletteC[2] = rgba(0u, 0u, 0u, 0x80u);
    const auto allOne = [](uint32_t, uint32_t) -> uint32_t { return 1u; };
    const auto alphaCorner = [](uint32_t x, uint32_t) -> uint32_t { return x == 1u ? 2u : 1u; };
    // Sum of the alpha of texels 0..3 square, read from the 1x snapshot of a 4x draw as
    // smoothGlyphCase does: Present forces the frame opaque, so it cannot show alpha.
    // No harness.begin() here: it clears the VRAM the texels were written to.
    const auto cornerAlpha = [&]() {
        scene(harness);
        harness.finish();
        harness.gpu->setResolutionScale(1u);
        uint32_t sum = 0u;
        for (uint32_t y = 0u; y < 4u; ++y)
            for (uint32_t x = 0u; x < 4u; ++x)
                sum += channel(harness.gpuPixel(x, y), 24u);
        harness.gpu->setResolutionScale(kSmoothScale);
        return sum;
    };
    transferPalette(harness, paletteC);
    transferTexels(harness, kBlocksWide, 16u, 16u, allOne);
    const uint32_t alphaBefore = cornerAlpha();
    transferTexels(harness, kBlocksWide, 2u, 2u, alphaCorner);
    const uint32_t alphaAfter = cornerAlpha();

    // (d) An identical partial rewrite does not start a new ScaleFX result; a real
    // change does. Present first so the per-frame ScaleFX render budget resets
    // between (a) and (d), matching separate gameplay frames.
    (void)presentFrame(harness, GS_PSM_CT32);
    const uint64_t rendersBefore = harness.gpu->stats().scaleFxRenders;
    transferTexels(harness, kBlocksWide, 2u, 2u, alphaCorner);
    const uint32_t alphaIdentical = cornerAlpha();
    const uint64_t rendersAfterIdentical = harness.gpu->stats().scaleFxRenders;
    transferTexels(harness, kBlocksWide, 2u, 2u, allOne);
    const uint32_t alphaReverted = cornerAlpha();
    const uint64_t rendersAfterChange = harness.gpu->stats().scaleFxRenders;
    harness.gpu->setResolutionScale(1u);

    const uint32_t size = 16u * kSmoothScale;
    const auto differing = [&](const PresentationFrame &a, const PresentationFrame &b) {
        uint32_t count = 0u;
        for (uint32_t y = 0u; y < size; ++y)
            for (uint32_t x = 0u; x < size; ++x)
                if (hostPixel(a, x, y) != hostPixel(b, x, y)) ++count;
        return count;
    };
    const uint32_t changed = differing(first, second);
    const uint32_t stable = differing(second, third);
    const uint32_t restored = differing(first, fourth);
    const uint32_t partialChanged = differing(fourth, fifth);
    const uint32_t partialStable = differing(fifth, sixth);
    const uint32_t partialRestored = differing(fourth, seventh);
    std::printf("scalefx serial: changed=%u stable=%u restored=%u partial=%u partial-stable=%u "
                "partial-restored=%u\n",
                changed, stable, restored, partialChanged, partialStable, partialRestored);
    if (changed == 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: writes to the palette and texels did not reach the output\n");
        return false;
    }
    if (stable != 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: %u pixels changed with no writes\n", stable);
        return false;
    }
    if (restored != 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: %u pixels differ from the first frame after the writes were undone\n",
                     restored);
        return false;
    }
    if (partialChanged == 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: a partial texel write did not reach the output\n");
        return false;
    }
    if (partialStable != 0u || partialRestored != 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: partial update: %u pixels unstable, %u not restored\n",
                     partialStable, partialRestored);
        return false;
    }

    const uint32_t stripesOverBars = differing(barsWhole, stripesPartial);
    const uint32_t cycleStripes = differing(cycleA1, cycleA3);
    const uint32_t cycleBars = differing(cycleB1, cycleB2);
    const uint32_t cycleChanged = differing(cycleA1, cycleB1);
    // Alpha sums of the corner: 1 when they differ from the expected sum, else 0.
    const uint32_t alphaChanged = alphaAfter != alphaBefore ? 1u : 0u;
    const uint32_t identicalChanged = alphaIdentical != alphaAfter ? 1u : 0u;
    const uint32_t revertedChanged = alphaReverted != alphaBefore ? 1u : 0u;
    const uint64_t identicalRenders = rendersAfterIdentical - rendersBefore;
    const uint64_t changeRenders = rendersAfterChange - rendersAfterIdentical;
    std::printf("scalefx serial: stripes-over-bars=%u cycle-changed=%u cycle-stable=%u/%u "
                "alpha sums before=%u after=%u identical=%u reverted=%u renders identical=%llu change=%llu\n",
                stripesOverBars, cycleChanged, cycleStripes, cycleBars, alphaBefore, alphaAfter,
                alphaIdentical, alphaReverted, static_cast<unsigned long long>(identicalRenders),
                static_cast<unsigned long long>(changeRenders));
    if (stripesOverBars == 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: a partial write over a whole write did not reach the output\n");
        return false;
    }
    if (cycleChanged == 0u || cycleStripes != 0u || cycleBars != 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: A-B-A-B-A cycle: changed=%u stripes=%u bars=%u\n",
                     cycleChanged, cycleStripes, cycleBars);
        return false;
    }
    if (alphaChanged == 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: an alpha-only partial write did not reach the output\n");
        return false;
    }
    if (identicalChanged != 0u || revertedChanged != 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: identical rewrite changed the output (%u), or revert mismatched (%u)\n",
                     identicalChanged, revertedChanged);
        return false;
    }
    if (identicalRenders != 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: an identical partial rewrite started %llu ScaleFX results\n",
                     static_cast<unsigned long long>(identicalRenders));
        return false;
    }
    if (changeRenders == 0u) {
        std::fprintf(stderr, "FAIL: scalefx serial: a real change started no ScaleFX result\n");
        return false;
    }
    return true;
}

bool smoothGlyphCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    palette[1] = rgba(255u, 255u, 255u, 255u);
    const auto indexAt = [](uint32_t x, uint32_t y) -> uint32_t {
        return (x >= 4u && x < 12u && y >= 4u && y < 12u) ? 1u : 0u;
    };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 32u, 32u, indexAt);
        h.gpu->Submit(texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    // Present forces the output alpha opaque, so the glyph's alpha is read from
    // the 1x VRAM snapshot taken after the 4x draw. The resolve keeps the halo
    // the filter puts around the glyph: partial alpha with white rgb.
    const auto snapshotCensus = [&](dq8::gfx::SdlGpuSmooth2d mode, uint32_t &partial, uint32_t &darkened) {
        dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
        options.smooth2d = mode;
        harness.gpu->setDisplayOptions(options);
        harness.gpu->setResolutionScale(kSmoothScale);
        harness.begin();
        scene(harness);
        harness.finish();
        harness.gpu->setResolutionScale(1u);
        if (reportBackendError(harness, "smooth glyph snapshot"))
            return false;
        partial = 0u;
        darkened = 0u;
        for (uint32_t y = 0u; y < 16u; ++y)
            for (uint32_t x = 0u; x < 16u; ++x) {
                const uint32_t pixel = harness.gpuPixel(x, y);
                const uint32_t a = channel(pixel, 24u);
                if (a > 0u && a < 255u) ++partial;
                if (a > 0u && std::min({channel(pixel, 0u), channel(pixel, 8u), channel(pixel, 16u)}) < 253u)
                    ++darkened;
            }
        return true;
    };
    uint32_t offPartial = 0u, offDarkened = 0u, onPartial = 0u, onDarkened = 0u;
    if (!snapshotCensus(dq8::gfx::SdlGpuSmooth2d::Off, offPartial, offDarkened) ||
        !snapshotCensus(dq8::gfx::SdlGpuSmooth2d::Bicubic, onPartial, onDarkened)) {
        std::fprintf(stderr, "FAIL: smooth glyph: snapshot failed\n");
        return false;
    }
    std::printf("smooth glyph: off partial=%u darkened=%u, on partial=%u darkened=%u\n",
                offPartial, offDarkened, onPartial, onDarkened);
    if (onPartial == 0u) {
        std::fprintf(stderr, "FAIL: smooth glyph: no partial alpha with the filter on\n");
        return false;
    }
    if (onDarkened != 0u) {
        std::fprintf(stderr, "FAIL: smooth glyph: %u visible pixels darkened\n", onDarkened);
        return false;
    }
    return true;
}

// With the filter off every 4x4 host block of a texel is uniform.
bool smoothPointGridCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    std::vector<uint32_t> palette(256u, 0u);
    for (uint32_t i = 0u; i < 16u; ++i)
        palette[i] = rgba(static_cast<uint8_t>(i * 16u), static_cast<uint8_t>(255u - i * 16u),
                          static_cast<uint8_t>(i * 37u), 255u);
    const auto indexAt = [](uint32_t x, uint32_t y) -> uint32_t { return (x * 5u + y * 3u) & 15u; };
    const auto scene = [&](Harness &h) {
        writePaletteTexture(h, palette, 16u, 16u, indexAt);
        h.gpu->Submit(texelSprite(paletteState(16u, 16u), 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    const auto nonUniformBlocks = [](const PresentationFrame &frame) {
        uint32_t count = 0u;
        for (uint32_t by = 0u; by < 16u; ++by)
            for (uint32_t bx = 0u; bx < 16u; ++bx) {
                const uint32_t first = hostPixel(frame, bx * 4u, by * 4u);
                for (uint32_t y = 0u; y < 4u; ++y)
                    for (uint32_t x = 0u; x < 4u; ++x)
                        if (hostPixel(frame, bx * 4u + x, by * 4u + y) != first) {
                            ++count;
                            x = y = 4u;
                        }
            }
        return count;
    };
    const PresentationFrame off = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Off, scene);
    if (!smoothBackendOk(harness, "smooth point grid (off)", off)) return false;
    const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Bicubic, scene);
    if (!smoothBackendOk(harness, "smooth point grid (on)", on)) return false;
    std::printf("smooth point grid: non-uniform blocks off=%u on=%u\n",
                nonUniformBlocks(off), nonUniformBlocks(on));
    if (nonUniformBlocks(off) != 0u) {
        std::fprintf(stderr, "FAIL: smooth point grid: filter off must keep 4x4 blocks uniform\n");
        return false;
    }
    return true;
}

// Sprites the filter must leave alone: one reading a render target, one
// reading a CT32 texture, and one with the linear filter. Each frame is the
// same with the option on and off.
bool smoothUnchangedCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    const auto renderTargetScene = [](Harness &h) {
        GSDrawState target = baseState();
        target.context.frame.fbp = kSmoothTargetPage;
        for (uint32_t cy = 0u; cy < 8u; ++cy)
            for (uint32_t cx = 0u; cx < 8u; ++cx)
                h.gpu->Submit(spriteBatch(target, cx * 4.0f, cy * 4.0f, cx * 4.0f + 4.0f, cy * 4.0f + 4.0f,
                                          rgba(static_cast<uint8_t>(cx * 32u), static_cast<uint8_t>(cy * 32u),
                                               static_cast<uint8_t>((cx ^ cy) * 16u), 255u)));
        GSDrawState reader = baseState();
        reader.prim.tme = true;
        reader.prim.fst = true;
        reader.context.tex0.tbp0 = kSmoothTargetPage << 5u;
        reader.context.tex0.tbw = 2u;
        reader.context.tex0.psm = GS_PSM_CT32;
        reader.context.tex0.tfx = 1u;
        reader.context.tex0.tcc = 1u;
        reader.textureWidth = 32u;
        reader.textureHeight = 32u;
        h.gpu->Submit(texelSprite(reader, 0.0f, 0.0f, 32.0f, 32.0f, 32.0f, 32.0f));
    };
    const auto directScene = [](Harness &h) {
        dq8::gfx::GsVram writer;
        writer.attach(h.gpuVram.data(), kVramBytes);
        for (uint32_t y = 0u; y < 16u; ++y)
            for (uint32_t x = 0u; x < 16u; ++x)
                writer.write(GS_PSM_CT32, kSmoothTextureBlock, 1u, x, y,
                             rgba(static_cast<uint8_t>(x * 16u), static_cast<uint8_t>(255u - y * 16u),
                                  static_cast<uint8_t>(x * y * 3u), 255u));
        GSDrawState direct = baseState();
        direct.prim.tme = true;
        direct.prim.fst = true;
        direct.context.tex0.tbp0 = kSmoothTextureBlock;
        direct.context.tex0.tbw = 1u;
        direct.context.tex0.psm = GS_PSM_CT32;
        direct.context.tex0.tfx = 1u;
        direct.context.tex0.tcc = 1u;
        direct.textureWidth = 16u;
        direct.textureHeight = 16u;
        h.gpu->Submit(texelSprite(direct, 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    const auto linearScene = [](Harness &h) {
        std::vector<uint32_t> palette(256u, 0u);
        for (uint32_t i = 0u; i < 16u; ++i)
            palette[i] = rgba(static_cast<uint8_t>(i * 16u), 128u, 255u - static_cast<uint8_t>(i * 16u), 255u);
        writePaletteTexture(h, palette, 16u, 16u,
                            [](uint32_t x, uint32_t y) -> uint32_t { return (x * 5u + y * 3u) & 15u; });
        GSDrawState linear = paletteState(16u, 16u);
        linear.linearFilter = true;
        h.gpu->Submit(texelSprite(linear, 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    const struct {
        const char *name;
        std::function<void(Harness &)> scene;
    } scenes[] = {
        {"render target", renderTargetScene},
        {"CT32 texture", directScene},
        {"linear filter", linearScene},
    };
    for (const auto &entry : scenes) {
        const PresentationFrame off = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Off, entry.scene);
        if (!smoothBackendOk(harness, entry.name, off)) return false;
        const PresentationFrame on = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Bicubic, entry.scene);
        if (!smoothBackendOk(harness, entry.name, on)) return false;
        bool drawn = false;
        for (size_t i = 0u; i < off.pixels.size() && !drawn; ++i) drawn = off.pixels[i] != 0u;
        if (!drawn || off.pixels != on.pixels) {
            std::fprintf(stderr, "FAIL: smooth filter changed %s (drawn=%d)\n", entry.name, int(drawn));
            return false;
        }
    }
    return true;
}

// A 32x32 texture in which every texel differs from its neighbours, so a
// filter that touches texel edges changes the picture.
void writeSharpTexture(Harness &harness) {
    std::vector<uint32_t> palette(256u, 0u);
    for (uint32_t i = 0u; i < 16u; ++i)
        palette[i] = rgba(static_cast<uint8_t>(i * 83u), static_cast<uint8_t>(255u - i * 16u),
                          static_cast<uint8_t>(i * 47u), 255u);
    writePaletteTexture(harness, palette, 32u, 32u,
                        [](uint32_t x, uint32_t y) -> uint32_t { return (x * 5u + y * 3u) & 15u; });
}

// A 22 px sprite reading U 0..23 must draw the same as U 0..22 with the filter
// on: the GS reads one texel per pixel either way.
bool smoothSpanCase(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    const auto sprite = [](float u1) {
        return [u1](Harness &h) {
            writeSharpTexture(h);
            h.gpu->Submit(texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 22.0f, 16.0f, u1, 16.0f));
        };
    };
    const PresentationFrame exact = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Bicubic, sprite(22.0f));
    if (!smoothBackendOk(harness, "smooth span U22", exact)) return false;
    const PresentationFrame extra = renderSmooth(harness, dq8::gfx::SdlGpuSmooth2d::Bicubic, sprite(23.0f));
    if (!smoothBackendOk(harness, "smooth span U23", extra)) return false;
    bool drawn = false;
    for (size_t i = 0u; i < exact.pixels.size() && !drawn; ++i) drawn = exact.pixels[i] != 0u;
    std::printf("smooth span 22 px: drawn=%d identical=%d\n", int(drawn),
                int(exact.pixels == extra.pixels));
    if (!drawn || exact.pixels != extra.pixels) {
        std::fprintf(stderr, "FAIL: smooth span: U 0..23 differs from U 0..22 on a 22 px sprite\n");
        return false;
    }
    return true;
}

// The frame with the filter on must equal the frame with it off, and the scene
// must draw something so an empty frame cannot pass.
bool smoothSameWithFilter(Harness &harness, const char *caseName, uint32_t scale, uint32_t psm,
                          const std::function<void(Harness &)> &scene) {
    const PresentationFrame off = renderSmoothAs(harness, dq8::gfx::SdlGpuSmooth2d::Off, scale, psm, scene);
    if (!smoothBackendOk(harness, caseName, off)) return false;
    const PresentationFrame on = renderSmoothAs(harness, dq8::gfx::SdlGpuSmooth2d::Bicubic, scale, psm, scene);
    if (!smoothBackendOk(harness, caseName, on)) return false;
    bool drawn = false;
    for (size_t i = 0u; i < off.pixels.size() && !drawn; ++i) drawn = off.pixels[i] != 0u;
    std::printf("smooth %s: drawn=%d identical=%d\n", caseName, int(drawn),
                int(off.pixels == on.pixels));
    if (!drawn || off.pixels != on.pixels) {
        std::fprintf(stderr, "FAIL: smooth %s: filter on differs from off (drawn=%d)\n",
                     caseName, int(drawn));
        return false;
    }
    return true;
}

// Sprites the filter must not touch: a depth test other than ALWAYS, REGION_CLAMP
// wrap, a 1x sprite with ratio 0.75, and a CT16 framebuffer. Each scene is a
// sharp texture, so the filter would change the picture if it were applied.
bool smoothSameWithFilterCases(Harness &harness) {
    SmoothOffOnExit restoreOff(harness);
    // Depth buffer clears to 0 and the sprite is at Z=1, so GEQUAL passes.
    const auto depthScene = [](Harness &h) {
        writeSharpTexture(h);
        GSDrawState state = paletteState(32u, 32u);
        state.context.test = kDepthGEqual;
        h.gpu->Submit(texelSprite(state, 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    // REGION_CLAMP (WMS/WMT = 2) on both axes, region covering the whole texture.
    const auto regionScene = [](Harness &h) {
        writeSharpTexture(h);
        GSDrawState state = paletteState(32u, 32u);
        state.context.clamp = 2ull | (2ull << 2u) | (31ull << 14u) | (31ull << 34u);
        h.gpu->Submit(texelSprite(state, 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    // 16 px reading 12 texels: ratio 0.75, at scale 1.
    const auto ratioScene = [](Harness &h) {
        writeSharpTexture(h);
        h.gpu->Submit(texelSprite(paletteState(32u, 32u), 0.0f, 0.0f, 16.0f, 16.0f, 12.0f, 12.0f));
    };
    const auto ct16Scene = [](Harness &h) {
        writeSharpTexture(h);
        GSDrawState state = paletteState(32u, 32u);
        state.context.frame = {kFramePage, kFrameWidthBlocks, GS_PSM_CT16, 0u};
        h.gpu->Submit(texelSprite(state, 0.0f, 0.0f, 16.0f, 16.0f, 16.0f, 16.0f));
    };
    return smoothSameWithFilter(harness, "depth GEQUAL", kSmoothScale, GS_PSM_CT32, depthScene) &&
           smoothSameWithFilter(harness, "region clamp", kSmoothScale, GS_PSM_CT32, regionScene) &&
           smoothSameWithFilter(harness, "ratio 0.75 at 1x", 1u, GS_PSM_CT32, ratioScene) &&
           smoothSameWithFilter(harness, "CT16 target", kSmoothScale, GS_PSM_CT16, ct16Scene);
}

// Video: a 256x256 frame sent as 256 blocks of 16x16 CT32 at page 128, with a
// black/white step at x = 128, drawn 1:1 by a sprite into page 64.
constexpr uint32_t kVideoBlock = 128u << 5u;
constexpr uint32_t kVideoPages = 4u;  // dbw in pages: 256 pixels wide
constexpr uint32_t kVideoSize = 256u;
constexpr uint32_t kVideoTargetPage = 64u;

GSDrawState videoState() {
    GSDrawState state = baseState();
    state.context.frame = {kVideoTargetPage, kVideoPages, GS_PSM_CT32, 0u};
    state.context.scissor = {0u, static_cast<uint16_t>(kVideoSize - 1u), 0u,
                             static_cast<uint16_t>(kVideoSize - 1u)};
    state.prim.tme = true;
    state.prim.fst = true;
    state.context.tex0.tbp0 = kVideoBlock;
    state.context.tex0.tbw = kVideoPages;
    state.context.tex0.psm = GS_PSM_CT32;
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.textureWidth = static_cast<uint16_t>(kVideoSize);
    state.textureHeight = static_cast<uint16_t>(kVideoSize);
    return state;
}

uint32_t videoStep(uint32_t x, uint32_t) {
    return x < 128u ? rgba(0u, 0u, 0u, 255u) : rgba(255u, 255u, 255u, 255u);
}

// blocks: the frame as 256 transfers of 16x16 blocks, the way a movie sends it.
// Otherwise one transfer of the whole frame.
using VideoPixelFn = uint32_t (*)(uint32_t, uint32_t);

void uploadVideo(Harness &harness, bool blocks, VideoPixelFn pixelAt = videoStep) {
    if (!blocks) {
        GSTransferCommand command{};
        command.direction = 0u;
        command.bitbltbuf.dbp = kVideoBlock;
        command.bitbltbuf.dbw = static_cast<uint8_t>(kVideoPages);
        command.bitbltbuf.dpsm = GS_PSM_CT32;
        command.trxreg.rrw = static_cast<uint16_t>(kVideoSize);
        command.trxreg.rrh = static_cast<uint16_t>(kVideoSize);
        harness.gpu->BeginTransfer(command);
        std::vector<uint8_t> payload(size_t(kVideoSize) * kVideoSize * 4u);
        for (uint32_t y = 0u; y < kVideoSize; ++y)
            for (uint32_t x = 0u; x < kVideoSize; ++x) {
                const uint32_t pixel = pixelAt(x, y);
                std::memcpy(payload.data() + (size_t(y) * kVideoSize + x) * 4u, &pixel, 4u);
            }
        harness.gpu->UploadImage(payload.data(), static_cast<uint32_t>(payload.size()));
        return;
    }
    for (uint32_t by = 0u; by < kVideoSize / 16u; ++by)
        for (uint32_t bx = 0u; bx < kVideoSize / 16u; ++bx) {
            GSTransferCommand command{};
            command.direction = 0u;
            command.bitbltbuf.dbp = kVideoBlock;
            command.bitbltbuf.dbw = static_cast<uint8_t>(kVideoPages);
            command.bitbltbuf.dpsm = GS_PSM_CT32;
            command.trxreg.rrw = 16u;
            command.trxreg.rrh = 16u;
            command.trxpos.dsax = static_cast<uint16_t>(bx * 16u);
            command.trxpos.dsay = static_cast<uint16_t>(by * 16u);
            harness.gpu->BeginTransfer(command);
            std::vector<uint8_t> payload(16u * 16u * 4u);
            for (uint32_t y = 0u; y < 16u; ++y)
                for (uint32_t x = 0u; x < 16u; ++x) {
                    const uint32_t pixel = pixelAt(bx * 16u + x, by * 16u + y);
                    std::memcpy(payload.data() + (y * 16u + x) * 4u, &pixel, 4u);
                }
            harness.gpu->UploadImage(payload.data(), static_cast<uint32_t>(payload.size()));
        }
}

// Runs the video scene with the video option on or off, then presents page 64.
// linear: the sprite is drawn with bilinear filtering instead of point sampling.
PresentationFrame renderVideo(Harness &harness, bool enhance, bool blocks,
                              VideoPixelFn pixelAt = videoStep, bool linear = false) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.videoQuality = enhance ? dq8::gfx::SdlGpuVideoQuality::Low : dq8::gfx::SdlGpuVideoQuality::Off;
    harness.gpu->setDisplayOptions(options);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    uploadVideo(harness, blocks, pixelAt);
    GSDrawState state = videoState();
    state.linearFilter = linear;
    harness.gpu->Submit(texelSprite(state, 0.0f, 0.0f, 256.0f, 256.0f, 256.0f, 256.0f));
    GSPresentationRequest request{};
    request.pmode = 1u;
    request.dispfb1 = uint64_t(kVideoTargetPage) | (uint64_t(kVideoPages) << 9u) |
                      (uint64_t(GS_PSM_CT32) << 15u);
    request.display1 = (uint64_t(kVideoSize - 1u) << 32u) | (uint64_t(kVideoSize - 1u) << 44u);
    PresentationFrame frame = harness.gpu->Present(request);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

// Pixels strictly between black and white, and pixels that are near white.
void countLevels(const PresentationFrame &frame, uint32_t &middle, uint32_t &white) {
    middle = 0u;
    white = 0u;
    for (uint32_t y = 0u; y < frame.height; ++y)
        for (uint32_t x = 0u; x < frame.width; ++x) {
            const uint32_t value = channel(hostPixel(frame, x, y), 0u);
            if (value > 16u && value < 239u) ++middle;
            if (value >= 239u) ++white;
        }
}

struct VideoOffOnExit {
    explicit VideoOffOnExit(Harness &h) : harness(h) {}
    ~VideoOffOnExit() {
        dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
        options.videoQuality = dq8::gfx::SdlGpuVideoQuality::Off;
        harness.gpu->setDisplayOptions(options);
    }
    Harness &harness;
};

// A soft step: 100 left of the edge, 110 right of it. Bilinear filtering of the
// raw texels moves the centre of texel 127 only a little, if at all; the
// enhancer has to change it.
uint32_t videoSoftStep(uint32_t x, uint32_t) {
    return x < 128u ? rgba(100u, 100u, 100u, 255u) : rgba(110u, 110u, 110u, 255u);
}

uint32_t videoFlatA(uint32_t, uint32_t) {
    return rgba(40u, 40u, 40u, 255u);
}

uint32_t videoFlatB(uint32_t, uint32_t) {
    return rgba(200u, 200u, 200u, 255u);
}

// Pixel at the centre of texel (x, y) of the 256x256 frame, in a presentation
// scaled by kSmoothScale.
uint32_t texelCentre(const PresentationFrame &frame, uint32_t x, uint32_t y) {
    const uint32_t k = frame.width / kVideoSize;
    if (k == 0u || frame.height < kVideoSize * k)
        return 0u;
    return hostPixel(frame, x * k + k / 2u, y * k + k / 2u);
}

uint32_t countDiffering(const PresentationFrame &a, const PresentationFrame &b) {
    uint32_t count = 0u;
    if (a.width != b.width || a.height != b.height)
        return UINT32_MAX;
    for (uint32_t y = 0u; y < a.height; ++y)
        for (uint32_t x = 0u; x < a.width; ++x)
            if (hostPixel(a, x, y) != hostPixel(b, x, y)) ++count;
    return count;
}

// Draws over the video's own pages, then samples them again. Those pages are no
// longer a video frame, so the option must not change what they show.
PresentationFrame renderOverVideo(Harness &harness, bool enhance) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.videoQuality = enhance ? dq8::gfx::SdlGpuVideoQuality::Low : dq8::gfx::SdlGpuVideoQuality::Off;
    harness.gpu->setDisplayOptions(options);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    uploadVideo(harness, true);
    harness.gpu->Submit(texelSprite(videoState(), 0.0f, 0.0f, 256.0f, 256.0f, 256.0f, 256.0f));

    // Two solid halves written into the video's pages as a render target.
    GSDrawState solid = baseState();
    solid.context.frame = {kVideoBlock >> 5u, kVideoPages, GS_PSM_CT32, 0u};
    solid.context.scissor = videoState().context.scissor;
    harness.gpu->Submit(spriteBatch(solid, 0.0f, 0.0f, 128.0f, 256.0f, rgba(60u, 60u, 60u, 255u)));
    harness.gpu->Submit(spriteBatch(solid, 128.0f, 0.0f, 256.0f, 256.0f, rgba(200u, 200u, 200u, 255u)));
    // Resolves the render target, so the pages are read back from local memory
    // and the sample below reaches the texture cache.
    harness.finish();

    harness.gpu->Submit(texelSprite(videoState(), 0.0f, 0.0f, 256.0f, 256.0f, 256.0f, 256.0f));
    GSPresentationRequest request{};
    request.pmode = 1u;
    request.dispfb1 = uint64_t(kVideoTargetPage) | (uint64_t(kVideoPages) << 9u) |
                      (uint64_t(GS_PSM_CT32) << 15u);
    request.display1 = (uint64_t(kVideoSize - 1u) << 32u) | (uint64_t(kVideoSize - 1u) << 44u);
    PresentationFrame frame = harness.gpu->Present(request);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

// Frame A is drawn on the left and frame B on the right, with no Present between.
// Each sprite must read the frame that was uploaded when it was submitted.
PresentationFrame renderTwoFrames(Harness &harness, bool enhance) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.videoQuality = enhance ? dq8::gfx::SdlGpuVideoQuality::Low : dq8::gfx::SdlGpuVideoQuality::Off;
    harness.gpu->setDisplayOptions(options);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    const GSDrawState state = videoState();
    uploadVideo(harness, true, videoFlatA);
    harness.gpu->Submit(texelSprite(state, 0.0f, 0.0f, 128.0f, 256.0f, 128.0f, 256.0f));
    uploadVideo(harness, true, videoFlatB);
    GSPrimitiveBatch right = texelSprite(state, 128.0f, 0.0f, 256.0f, 256.0f, 256.0f, 256.0f);
    right.vertices[0].u = static_cast<uint16_t>(128u * 16u);
    harness.gpu->Submit(right);
    GSPresentationRequest request{};
    request.pmode = 1u;
    request.dispfb1 = uint64_t(kVideoTargetPage) | (uint64_t(kVideoPages) << 9u) |
                      (uint64_t(GS_PSM_CT32) << 15u);
    request.display1 = (uint64_t(kVideoSize - 1u) << 32u) | (uint64_t(kVideoSize - 1u) << 44u);
    PresentationFrame frame = harness.gpu->Present(request);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

// With the option on, the block-sent frame's step gains intermediate values;
// off, it stays point sampled. The same frame sent as one transfer is not video
// and must draw exactly as it does with the option off.
bool videoEnhanceCase(Harness &harness) {
    VideoOffOnExit restoreOff(harness);
    const PresentationFrame off = renderVideo(harness, false, true);
    if (!smoothBackendOk(harness, "video enhance (off)", off)) return false;
    const PresentationFrame on = renderVideo(harness, true, true);
    if (!smoothBackendOk(harness, "video enhance (on)", on)) return false;
    const PresentationFrame single = renderVideo(harness, true, false);
    if (!smoothBackendOk(harness, "video enhance (one upload)", single)) return false;

    uint32_t offMiddle = 0u, offWhite = 0u, onMiddle = 0u, onWhite = 0u;
    countLevels(off, offMiddle, offWhite);
    countLevels(on, onMiddle, onWhite);
    const bool identical = single.pixels == off.pixels;
    std::printf("video enhance: middle pixels off=%u on=%u, white off=%u, one upload identical=%d\n",
                offMiddle, onMiddle, offWhite, int(identical));
    if (offWhite == 0u) {
        std::fprintf(stderr, "FAIL: video enhance: the frame drew nothing\n");
        return false;
    }
    if (offMiddle != 0u) {
        std::fprintf(stderr, "FAIL: video enhance: %u middle pixels with the option off\n", offMiddle);
        return false;
    }
    if (onMiddle == 0u) {
        std::fprintf(stderr, "FAIL: video enhance: no smoothing of the step with the option on\n");
        return false;
    }
    if (!identical) {
        std::fprintf(stderr, "FAIL: video enhance: one upload draws differently from the option-off frame\n");
        return false;
    }

    // (a) The soft step: the centre of texel 127 must move with the enhancer on.
    const PresentationFrame softOff = renderVideo(harness, false, true, videoSoftStep);
    if (!smoothBackendOk(harness, "video enhance soft step (off)", softOff)) return false;
    const PresentationFrame softOn = renderVideo(harness, true, true, videoSoftStep);
    if (!smoothBackendOk(harness, "video enhance soft step (on)", softOn)) return false;
    if (softOn.width != kVideoSize * kSmoothScale || softOff.width != softOn.width) {
        std::fprintf(stderr, "FAIL: video enhance: presented width %u, expected %u\n",
                     softOn.width, kVideoSize * kSmoothScale);
        return false;
    }
    const uint32_t centreOff = channel(texelCentre(softOff, 127u, 128u), 0u);
    const uint32_t centreOn = channel(texelCentre(softOn, 127u, 128u), 0u);
    std::printf("video enhance: texel 127 centre off=%u on=%u\n", centreOff, centreOn);
    if (centreOff != 100u) {
        std::fprintf(stderr, "FAIL: video enhance: point-sampled centre of texel 127 is %u, expected 100\n",
                     centreOff);
        return false;
    }
    if (centreOn == centreOff) {
        std::fprintf(stderr, "FAIL: video enhance: the centre of texel 127 did not change with the enhancer\n");
        return false;
    }

    // (b) Two frames drawn with no Present between: each half shows its own frame.
    const PresentationFrame twoOn = renderTwoFrames(harness, true);
    if (!smoothBackendOk(harness, "video enhance two frames (on)", twoOn)) return false;
    const uint32_t leftLevel = channel(texelCentre(twoOn, 10u, 128u), 0u);
    const uint32_t rightLevel = channel(texelCentre(twoOn, 240u, 128u), 0u);
    std::printf("video enhance: two frames left=%u right=%u (expected 40 and 200)\n",
                leftLevel, rightLevel);
    // The sprite's modulate rounds by a level or so; a stale frame is 160 away.
    const auto near = [](uint32_t value, uint32_t expected) {
        return value + 2u >= expected && value <= expected + 2u;
    };
    if (!near(leftLevel, 40u) || !near(rightLevel, 200u)) {
        std::fprintf(stderr, "FAIL: video enhance: two frames drawn without Present show %u and %u, expected 40 and 200\n",
                     leftLevel, rightLevel);
        return false;
    }

    // (c) Draws over the video's pages: the option must not change the output.
    const PresentationFrame overOff = renderOverVideo(harness, false);
    if (!smoothBackendOk(harness, "video enhance over video (off)", overOff)) return false;
    const PresentationFrame overOn = renderOverVideo(harness, true);
    if (!smoothBackendOk(harness, "video enhance over video (on)", overOn)) return false;
    const uint32_t overDiffering = countDiffering(overOff, overOn);
    std::printf("video enhance: pixels differing after draws over the video: %u\n", overDiffering);
    if (overDiffering != 0u) {
        std::fprintf(stderr, "FAIL: video enhance: %u pixels differ after draws over the video pages\n",
                     overDiffering);
        return false;
    }

    // (d) A linear-filtered video sprite is enhanced too.
    const PresentationFrame linearOff = renderVideo(harness, false, true, videoStep, true);
    if (!smoothBackendOk(harness, "video enhance linear (off)", linearOff)) return false;
    const PresentationFrame linearOn = renderVideo(harness, true, true, videoStep, true);
    if (!smoothBackendOk(harness, "video enhance linear (on)", linearOn)) return false;
    const uint32_t linearDiffering = countDiffering(linearOff, linearOn);
    std::printf("video enhance: linear sprite pixels differing with the enhancer: %u\n", linearDiffering);
    if (linearDiffering == 0u) {
        std::fprintf(stderr, "FAIL: video enhance: the enhancer changed no pixel of a linear-filtered sprite\n");
        return false;
    }
    return true;
}

// A video frame sent over a page that a render target still owns. textureHeight is the
// texture's height (the frame's is 256), and the sprite reads rows 0 to readRows.
PresentationFrame renderVideoOverTarget(Harness &harness, bool enhance, uint32_t ownedPage,
                                        uint32_t textureHeight, uint32_t readRows) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.videoQuality = enhance ? dq8::gfx::SdlGpuVideoQuality::Low : dq8::gfx::SdlGpuVideoQuality::Off;
    harness.gpu->setDisplayOptions(options);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    GSDrawState owner = baseState();
    owner.context.frame = {ownedPage, 1u, GS_PSM_CT32, 0u};
    owner.context.scissor = {0u, 63u, 0u, 31u};
    harness.gpu->Submit(spriteBatch(owner, 0.0f, 0.0f, 64.0f, 32.0f, rgba(90u, 90u, 90u, 255u)));
    uploadVideo(harness, true);
    GSDrawState state = videoState();
    state.textureHeight = static_cast<uint16_t>(textureHeight);
    harness.gpu->Submit(texelSprite(state, 0.0f, 0.0f, 256.0f, 256.0f, 256.0f, static_cast<float>(readRows)));
    GSPresentationRequest request{};
    request.pmode = 1u;
    request.dispfb1 = uint64_t(kVideoTargetPage) | (uint64_t(kVideoPages) << 9u) |
                      (uint64_t(GS_PSM_CT32) << 15u);
    request.display1 = (uint64_t(kVideoSize - 1u) << 32u) | (uint64_t(kVideoSize - 1u) << 44u);
    PresentationFrame frame = harness.gpu->Present(request);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

// DQ8 plays its in-map movies over a page an earlier target still owns. The blocks replace
// every texel of that page, so the frame is video. A target that owns only texels outside the
// frame does not matter either, unless the sprite reads them.
bool videoOverOwnedPageCase(Harness &harness) {
    VideoOffOnExit restoreOff(harness);
    constexpr uint32_t kFramePage = kVideoBlock >> 5u;
    constexpr uint32_t kBelowFrame = kFramePage + kVideoPages * (kVideoSize / 32u);
    struct Scene {
        const char *name;
        uint32_t ownedPage, textureHeight, readRows;
        bool video;
    };
    const Scene scenes[] = {
        {"owned page inside the frame", kFramePage + 1u, 256u, 256u, true},
        {"owned page below the frame", kBelowFrame, 512u, 256u, true},
        {"sprite reads the owned page below the frame", kBelowFrame, 512u, 288u, false},
    };
    for (const Scene &scene : scenes) {
        const PresentationFrame off = renderVideoOverTarget(harness, false, scene.ownedPage,
                                                            scene.textureHeight, scene.readRows);
        if (!smoothBackendOk(harness, scene.name, off)) return false;
        const PresentationFrame on = renderVideoOverTarget(harness, true, scene.ownedPage,
                                                           scene.textureHeight, scene.readRows);
        if (!smoothBackendOk(harness, scene.name, on)) return false;
        uint32_t middle = 0u, white = 0u;
        countLevels(off, middle, white);
        const uint32_t differing = countDiffering(off, on);
        std::printf("video over target: %s: white=%u differing=%u\n", scene.name, white, differing);
        if (white == 0u) {
            std::fprintf(stderr, "FAIL: video over target: %s: the frame drew nothing\n", scene.name);
            return false;
        }
        if ((differing != 0u) != scene.video) {
            std::fprintf(stderr, "FAIL: video over target: %s: %u pixels changed with the enhancer, expected %s\n",
                         scene.name, differing, scene.video ? "some" : "none");
            return false;
        }
    }
    return true;
}

} // namespace

bool hdVideoReplacementCase(Harness &harness) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdMovies = true;
    options.videoQuality = dq8::gfx::SdlGpuVideoQuality::Off;
    harness.gpu->setDisplayOptions(options);
    harness.gpu->setResolutionScale(kSmoothScale);

    // 192x108 HD texture: left half green, right half blue, alpha = 0x80.
    constexpr uint32_t kHdW = 192u;
    constexpr uint32_t kHdH = 108u;
    std::vector<uint8_t> hdPixels(size_t(kHdW) * kHdH * 4u);
    for (uint32_t y = 0u; y < kHdH; ++y) {
        for (uint32_t x = 0u; x < kHdW; ++x) {
            uint8_t *p = hdPixels.data() + (size_t(y) * kHdW + x) * 4u;
            p[0] = 0u;
            p[1] = x < kHdW / 2u ? 220u : 10u;
            p[2] = x < kHdW / 2u ? 10u : 220u;
            p[3] = 0x80u;
        }
    }
    harness.gpu->submitHdVideoFrame(hdPixels.data(), kHdW, kHdH, 42u);

    harness.begin();
    uploadVideo(harness, true, videoFlatA);
    harness.gpu->Submit(texelSprite(videoState(), 0.0f, 0.0f, 256.0f, 256.0f, 256.0f, 256.0f));
    GSPresentationRequest request{};
    request.pmode = 1u;
    request.dispfb1 = uint64_t(kVideoTargetPage) | (uint64_t(kVideoPages) << 9u) |
                      (uint64_t(GS_PSM_CT32) << 15u);
    request.display1 = (uint64_t(kVideoSize - 1u) << 32u) | (uint64_t(kVideoSize - 1u) << 44u);
    PresentationFrame hdFrame = harness.gpu->Present(request);

    const uint32_t left = texelCentre(hdFrame, 48u, 128u);
    const uint32_t right = texelCentre(hdFrame, 208u, 128u);
    const bool hdOk = channel(left, 8u) > 180u && channel(left, 16u) < 40u &&
                      channel(right, 16u) > 180u && channel(right, 8u) < 40u;

    harness.gpu->clearHdVideoFrame();
    harness.begin();
    uploadVideo(harness, true, videoFlatA);
    harness.gpu->Submit(texelSprite(videoState(), 0.0f, 0.0f, 256.0f, 256.0f, 256.0f, 256.0f));
    PresentationFrame rawFrame = harness.gpu->Present(request);
    harness.gpu->setResolutionScale(1u);

    const uint32_t rawCenter = texelCentre(rawFrame, 48u, 128u);
    const bool rawOk = std::abs(int(channel(rawCenter, 0u)) - 40) < 4 &&
                       std::abs(int(channel(rawCenter, 8u)) - 40) < 4;
    if (!hdOk) {
        std::fprintf(stderr, "FAIL: HD video replacement did not override frame (left=0x%08x right=0x%08x)\n",
                     left, right);
        return false;
    }
    if (!rawOk) {
        std::fprintf(stderr, "FAIL: clearing HD video did not revert to source frame (center=0x%08x)\n",
                     rawCenter);
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------
// Button icons over the controller atlas. A synthetic 256x256 8-bit texture
// stands in for the real atlas. With the test hook on, the cache lets any such
// texture through, whatever its palette; a texture with no texel hash must still
// sit at the atlas's base address. Expectations come from a CPU model of the
// indices and the palette, never from the PS2 art.
// -----------------------------------------------------------------------

namespace {

using dq8::gfx::GsButtonIcon;
using dq8::gfx::GsButtonIcons;
using AtlasModel = std::vector<uint8_t>;

constexpr uint32_t kAtlasSize = 256u;
// The real atlas's base: TBP0 0x2a00, which is page 336. Texels span pages 336..343.
constexpr uint32_t kAtlasPage = dq8::gfx::kButtonAtlasTbp0 >> 5u;
// A base the atlas does not sit at, for the render target case that must keep the PS2 art.
constexpr uint32_t kAtlasElsewherePage = 400u;
constexpr uint32_t kAtlasBw = 4u;      // 256 texels = 4 blocks of 64
constexpr uint32_t kAtlasClutPage = 480u;
// The whole frame: the face and shoulder cells sit inside it, with plain
// atlas texels around them.
constexpr uint32_t kAtlasViewW = 128u;
constexpr uint32_t kAtlasViewH = 64u;

uint8_t atlasIndexAt(uint32_t x, uint32_t y, uint32_t generation) {
    return static_cast<uint8_t>(x * 7u + y * 13u + (x >> 3u) * 5u + generation * 31u);
}

uint32_t atlasPaletteAt(uint32_t index) {
    return rgba(static_cast<uint8_t>(index * 3u + 17u), static_cast<uint8_t>(255u - index),
                static_cast<uint8_t>(index * 7u + 5u), 0x80u);
}

// A texel index reads CLUT slot clutSlot(index): CSM1 swaps index bits 3 and 4.
uint32_t clutSlot(uint32_t index) {
    return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
}

void seedAtlasPalette(Harness &harness) {
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint32_t slot = clutSlot(i);
        writer.write(GS_PSM_CT32, kAtlasClutPage << 5u, 1u, slot & 15u, slot >> 4u, atlasPaletteAt(i));
    }
}

// Writes every index into local memory before anything is cached.
void seedAtlasTexels(Harness &harness, AtlasModel &model, uint32_t generation) {
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    for (uint32_t y = 0u; y < kAtlasSize; ++y) {
        for (uint32_t x = 0u; x < kAtlasSize; ++x) {
            const uint8_t index = atlasIndexAt(x, y, generation);
            model[y * kAtlasSize + x] = index;
            writer.write(GS_PSM_T8, kAtlasPage << 5u, kAtlasBw, x, y, index);
        }
    }
}

// A host write through the backend, so the texture cache hears about it.
void hostWriteAtlasTexel(Harness &harness, AtlasModel &model, uint32_t x, uint32_t y, uint8_t index) {
    harness.gpu->WriteVram(GS_PSM_T8, kAtlasPage << 5u, kAtlasBw, x, y, index);
    model[y * kAtlasSize + x] = index;
}

GSDrawState atlasState(uint32_t page = kAtlasPage) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.context.tex0.tbp0 = page << 5u;
    state.context.tex0.tbw = kAtlasBw;
    state.context.tex0.psm = GS_PSM_T8;
    state.context.tex0.cbp = kAtlasClutPage << 5u;
    state.context.tex0.cpsm = GS_PSM_CT32;
    state.context.tex0.csm = 0u;
    state.context.tex0.tfx = 1u;  // DECAL: the texel colour goes straight through
    state.context.tex0.tcc = 1u;
    state.textureWidth = kAtlasSize;
    state.textureHeight = kAtlasSize;
    return state;
}

// Draws the top-left view of the atlas 1:1 into the frame and reads it back.
void drawAtlasView(Harness &harness, uint32_t page = kAtlasPage) {
    harness.gpu->Submit(texelSprite(atlasState(page), 0.0f, 0.0f, static_cast<float>(kAtlasViewW),
                                    static_cast<float>(kAtlasViewH), static_cast<float>(kAtlasViewW),
                                    static_cast<float>(kAtlasViewH)));
    harness.finish();
}

// The colour the frame should show at atlas texel (x, y): the icon's texel in
// a replaced cell, or the palette entry of the texel's index elsewhere.
uint32_t expectedAtlasRgb(const AtlasModel &model, const std::vector<GsButtonIcon> &icons,
                          uint32_t x, uint32_t y) {
    for (const GsButtonIcon &icon : icons) {
        if (x < icon.x || y < icon.y || x >= icon.x + icon.width || y >= icon.y + icon.height)
            continue;
        const size_t texel = (static_cast<size_t>(y - icon.y) * icon.width + (x - icon.x)) * 4u;
        return rgba(icon.rgba[texel], icon.rgba[texel + 1u], icon.rgba[texel + 2u], 0u);
    }
    return atlasPaletteAt(model[y * kAtlasSize + x]) & 0x00ffffffu;
}

// Counts view texels whose colour differs from the model and reports the first.
uint32_t atlasViewMismatches(Harness &harness, const AtlasModel &model, GsButtonIcons style,
                             const char *label) {
    const std::vector<GsButtonIcon> icons = dq8::gfx::gsButtonIcons(style);
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < kAtlasViewH; ++y) {
        for (uint32_t x = 0u; x < kAtlasViewW; ++x) {
            const uint32_t got = harness.gpuPixel(x, y) & 0x00ffffffu;
            const uint32_t want = expectedAtlasRgb(model, icons, x, y) & 0x00ffffffu;
            if (got == want)
                continue;
            if (mismatches == 0u) {
                std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) got %06x want %06x\n",
                             label, x, y, got, want);
            }
            ++mismatches;
        }
    }
    return mismatches;
}

// Icons change at a presentation, as they do in the game.
void applyIconStyle(Harness &harness, GsButtonIcons style) {
    harness.gpu->requestButtonIcons(style);
    (void)presentFrame(harness);
}

// Ends a case with the test hook off and the backend asked for the PS2 art.
struct IconCaseGuard {
    Harness &harness;
    ~IconCaseGuard() {
        harness.gpu->setButtonIconsAnyAtlasForTests(false);
        harness.gpu->requestButtonIcons(GsButtonIcons::Original);
    }
};

// Without the test hook, a 256x256 8-bit texture is the atlas only when its
// palette and texels are the atlas's own. This one is not, so it keeps the PS2
// art even though Xbox is asked for.
bool buttonIconsUnrecognisedAtlasCase(Harness &harness) {
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    IconCaseGuard guard{harness};
    harness.gpu->setButtonIconsAnyAtlasForTests(false);
    seedAtlasPalette(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedAtlasTexels(harness, model, 0u);

    applyIconStyle(harness, GsButtonIcons::Xbox);
    drawAtlasView(harness);
    if (reportBackendError(harness, "button icons unrecognised"))
        return false;
    return atlasViewMismatches(harness, model, GsButtonIcons::Original, "button icons unrecognised") == 0u;
}

// The PS2 art, then Xbox, then Nintendo. Each change lands at the next
// presentation, and the atlas is rebuilt with the new cells.
bool buttonIconsFirstBuildCase(Harness &harness) {
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    IconCaseGuard guard{harness};
    harness.gpu->setButtonIconsAnyAtlasForTests(true);
    seedAtlasPalette(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedAtlasTexels(harness, model, 0u);

    drawAtlasView(harness);
    if (reportBackendError(harness, "button icons original"))
        return false;
    if (atlasViewMismatches(harness, model, GsButtonIcons::Original, "button icons original") != 0u)
        return false;

    applyIconStyle(harness, GsButtonIcons::Xbox);
    drawAtlasView(harness);
    if (reportBackendError(harness, "button icons xbox"))
        return false;
    if (atlasViewMismatches(harness, model, GsButtonIcons::Xbox, "button icons xbox") != 0u)
        return false;

    applyIconStyle(harness, GsButtonIcons::Nintendo);
    drawAtlasView(harness);
    if (reportBackendError(harness, "button icons nintendo"))
        return false;
    return atlasViewMismatches(harness, model, GsButtonIcons::Nintendo, "button icons nintendo") == 0u;
}

// Every index re-sent after the icons are in: the cells come back, and the
// rest of the view shows the new indices. Then partial writes, one beside the
// cells and one inside a cell.
bool buttonIconsResendCase(Harness &harness) {
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    IconCaseGuard guard{harness};
    harness.gpu->setButtonIconsAnyAtlasForTests(true);
    seedAtlasPalette(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedAtlasTexels(harness, model, 0u);
    applyIconStyle(harness, GsButtonIcons::Xbox);
    drawAtlasView(harness);
    if (atlasViewMismatches(harness, model, GsButtonIcons::Xbox, "button icons before resend") != 0u)
        return false;

    for (uint32_t y = 0u; y < kAtlasSize; ++y)
        for (uint32_t x = 0u; x < kAtlasSize; ++x)
            hostWriteAtlasTexel(harness, model, x, y, atlasIndexAt(x, y, 1u));
    drawAtlasView(harness);
    if (reportBackendError(harness, "button icons resend"))
        return false;
    if (atlasViewMismatches(harness, model, GsButtonIcons::Xbox, "button icons after full resend") != 0u)
        return false;

    // Beside the cells: plain texels under the new indices.
    for (uint32_t y = 48u; y < 64u; ++y)
        for (uint32_t x = 0u; x < 16u; ++x)
            hostWriteAtlasTexel(harness, model, x, y, atlasIndexAt(x, y, 2u));
    // Inside the circle cell: the icon must cover the write again.
    for (uint32_t y = 24u; y < 28u; ++y)
        for (uint32_t x = 8u; x < 12u; ++x)
            hostWriteAtlasTexel(harness, model, x, y, atlasIndexAt(x, y, 2u));
    drawAtlasView(harness);
    if (reportBackendError(harness, "button icons partial"))
        return false;
    return atlasViewMismatches(harness, model, GsButtonIcons::Xbox, "button icons after partial writes") == 0u;
}

// The indices of `model` arrive as a host transfer into the atlas pages at `page`, through a
// 256x256 colour target over those pages, so the target owns them. A texture the cache builds
// from them is expanded from that target and has no texel hashes.
void transferAtlasThroughTarget(Harness &harness, uint32_t page, const AtlasModel &model) {
    // A 256x256 colour target over the atlas pages, so it owns them.
    GSDrawState target = baseState();
    target.context.frame = {page, 4u, GS_PSM_CT32, 0u};
    target.context.scissor = {0u, static_cast<uint16_t>(kAtlasSize - 1u), 0u,
                              static_cast<uint16_t>(kAtlasSize - 1u)};
    harness.gpu->Submit(spriteBatch(target, 0.0f, 0.0f, static_cast<float>(kAtlasSize),
                                    static_cast<float>(kAtlasSize), rgba(0x80u, 0x80u, 0x80u, 0x80u)));

    // The indices arrive as a host transfer into those pages, as the game's
    // atlas upload does, in raster order.
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = page << 5u;
    command.bitbltbuf.dbw = kAtlasBw;
    command.bitbltbuf.dpsm = GS_PSM_T8;
    command.trxreg.rrw = kAtlasSize;
    command.trxreg.rrh = kAtlasSize;
    harness.gpu->BeginTransfer(command);
    for (uint32_t offset = 0u; offset < model.size();) {
        const uint32_t count = std::min<uint32_t>(4096u, static_cast<uint32_t>(model.size()) - offset);
        harness.gpu->UploadImage(model.data() + offset, count);
        offset += count;
    }
}

// The atlas as the game has it, built over the pages at `page`: indices that a
// host transfer put into a colour target over those pages. The cache expands the
// texture from that target on the GPU, so its texels carry no hash, and only the
// palette and the base address identify it. The style is asked for before the
// first build: a rebuild after a style change reads VRAM and hashes the texels,
// which would skip the base address check. At the atlas's base the Xbox cells go
// on; anywhere else the PS2 art stays.
bool renderTargetAtlasCase(Harness &harness, uint32_t page, bool isAtlas) {
    const std::string label = isAtlas ? "button icons target" : "button icons target elsewhere";
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Xbox);
    IconCaseGuard guard{harness};
    harness.gpu->setButtonIconsAnyAtlasForTests(true);
    seedAtlasPalette(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    for (uint32_t y = 0u; y < kAtlasSize; ++y)
        for (uint32_t x = 0u; x < kAtlasSize; ++x)
            model[y * kAtlasSize + x] = atlasIndexAt(x, y, 0u);
    transferAtlasThroughTarget(harness, page, model);

    drawAtlasView(harness, page);
    if (reportBackendError(harness, label.c_str()))
        return false;
    const GsButtonIcons shown = isAtlas ? GsButtonIcons::Xbox : GsButtonIcons::Original;
    if (atlasViewMismatches(harness, model, shown, label.c_str()) != 0u)
        return false;
    if (harness.gpu->stats().texturesFromRenderTargets == 0u) {
        std::fprintf(stderr, "FAIL: %s: the atlas was not sourced from a render target\n", label.c_str());
        return false;
    }
    return true;
}

bool buttonIconsRenderTargetCase(Harness &harness) {
    return renderTargetAtlasCase(harness, kAtlasPage, true);
}

// The same render target atlas at another base: it is not the button atlas, so
// Xbox is never applied and the cells stay original.
bool buttonIconsRenderTargetElsewhereCase(Harness &harness) {
    return renderTargetAtlasCase(harness, kAtlasElsewherePage, false);
}

// Xbox, then back to the PS2 art: the cells return to the atlas's own texels.
bool buttonIconsOriginalCase(Harness &harness) {
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    IconCaseGuard guard{harness};
    harness.gpu->setButtonIconsAnyAtlasForTests(true);
    seedAtlasPalette(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedAtlasTexels(harness, model, 0u);

    applyIconStyle(harness, GsButtonIcons::Xbox);
    drawAtlasView(harness);
    if (atlasViewMismatches(harness, model, GsButtonIcons::Xbox, "button icons back: xbox") != 0u)
        return false;

    applyIconStyle(harness, GsButtonIcons::Original);
    drawAtlasView(harness);
    if (reportBackendError(harness, "button icons back to original"))
        return false;
    return atlasViewMismatches(harness, model, GsButtonIcons::Original, "button icons back to original") == 0u;
}

} // namespace

// ---------------------------------------------------------------------------
// HD text font (sdlgpu_hdfont.h): a 4-bit text atlas re-rendered at 4x texels.
// The expected pixels come from hdFontUpscale over the same indices and
// palette, so a case passes only when the draw samples the HD texel that
// matches each host pixel.
// ---------------------------------------------------------------------------
namespace {

using dq8::gfx::HdFontFaces;
using dq8::gfx::HdFontFileSet;
using dq8::gfx::HdFontPalette;
using dq8::gfx::HdFontResult;
using dq8::gfx::HdFontSource;

// 512x512 4-bit atlas: pages 128..183 hold its top 208 rows, clear of the frame
// (32), depth (320) and the CLUT (480).
constexpr uint32_t kHdAtlasPage = 128u;
constexpr uint32_t kHdClutPage = 480u;
constexpr uint32_t kHdAtlasBw = 8u; // 512 texels = 8 blocks of 64
// Grid cell (col 2, row 1): the glyph's sprite spans 23x27 texels over 22x26
// pixels, as the game's sprites do.
constexpr uint32_t kHdGlyphU = 44u;
constexpr uint32_t kHdGlyphV = 26u;
constexpr uint32_t kHdCellW = 22u;
constexpr uint32_t kHdCellH = 26u;
constexpr uint32_t kHdColourA = 0xd02020u;
constexpr uint32_t kHdColourB = 0x20c040u;
constexpr uint32_t kHdAtlasRows = dq8::gfx::kHdFontRegionH;

// Ink inside the glyph's cell, zero everywhere else. Entry 0 is transparent and
// the others share one colour, so the palette passes the single-colour check.
uint8_t hdIndexAt(uint32_t x, uint32_t y) {
    if (x >= kHdGlyphU && x < kHdGlyphU + kHdCellW && y >= kHdGlyphV && y < kHdGlyphV + kHdCellH)
        return static_cast<uint8_t>(1u + (x * 7u + y * 3u) % 15u);
    return 0u;
}

uint32_t hdPaletteEntry(uint32_t index, uint32_t colour) {
    if (index == 0u)
        return 0u;
    return rgba(static_cast<uint8_t>(colour >> 16u), static_cast<uint8_t>(colour >> 8u),
                static_cast<uint8_t>(colour), 0x80u);
}

// Palette and texels, written before anything is drawn. The index sits in the
// top nibble of each word for PSMT4HH and in bits 24 to 27 for PSMT4HL.
void seedHdAtlas(Harness &harness, uint32_t colour, uint32_t psm = GS_PSM_T4HH) {
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t slot = clutSlot(i);
        writer.write(GS_PSM_CT32, kHdClutPage << 5u, 1u, slot & 15u, slot >> 4u,
                     hdPaletteEntry(i, colour));
    }
    const uint32_t shift = psm == GS_PSM_T4HL ? 24u : 28u;
    for (uint32_t y = 0u; y < kHdAtlasRows; ++y)
        for (uint32_t x = 0u; x < dq8::gfx::kHdFontRegionW; ++x)
            writer.write(GS_PSM_CT32, kHdAtlasPage << 5u, kHdAtlasBw, x, y,
                         static_cast<uint32_t>(hdIndexAt(x, y)) << shift);
}

GSDrawState hdAtlasState(uint32_t psm) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.context.tex0.tbp0 = kHdAtlasPage << 5u;
    state.context.tex0.tbw = kHdAtlasBw;
    state.context.tex0.psm = psm;
    state.context.tex0.cbp = kHdClutPage << 5u;
    state.context.tex0.cpsm = GS_PSM_CT32;
    state.context.tex0.csm = 0u;
    state.context.tex0.tfx = 0u; // MODULATE, as the game's text draws
    state.context.tex0.tcc = 1u;
    state.textureWidth = 512u;
    state.textureHeight = 512u;
    return state;
}

// The flat backdrop the glyph blends over: one colour, so the glyph's alpha is
// what shows. Present forces the output opaque, so alpha must reach the colour.
uint32_t hdBackdropPixel() { return rgba(0x30u, 0x60u, 0x90u, 0x80u); }

// The glyph drawn 1:1 at the origin, from the grid cell at (u0, v0), blended
// source-alpha as the game's text is (ALPHA 0x44).
GSPrimitiveBatch hdGlyphBatch(uint32_t u0, uint32_t v0, uint32_t psm) {
    GSPrimitiveBatch batch = spriteBatch(hdAtlasState(psm), 0.0f, 0.0f, static_cast<float>(kHdCellW),
                                         static_cast<float>(kHdCellH), rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.state.prim.abe = true;
    batch.state.context.alpha = 0x44u;
    batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
    batch.vertices[0].v = static_cast<uint16_t>(v0 * 16u);
    batch.vertices[1].u = static_cast<uint16_t>((u0 + kHdCellW + 1u) * 16u);
    batch.vertices[1].v = static_cast<uint16_t>((v0 + kHdCellH + 1u) * 16u);
    return batch;
}

// Restores the HD font to off, and the test hook to its default, however a case ended.
struct HdFontOffOnExit {
    explicit HdFontOffOnExit(Harness &h) : harness(h) {}
    ~HdFontOffOnExit() {
        harness.gpu->setHdFontAnyAtlasForTests(false);
        dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
        options.hdFont = false;
        harness.gpu->setDisplayOptions(options);
    }
    Harness &harness;
};

void setHdFont(Harness &harness, bool on, dq8::gfx::SdlGpuSmooth2d smooth = dq8::gfx::SdlGpuSmooth2d::Off) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdFont = on;
    options.smooth2d = smooth;
    harness.gpu->setDisplayOptions(options);
}

HdFontFileSet injectHdFonts(Harness &harness) {
    HdFontFileSet files = dq8::gfx::hdFontLoadFiles();
    harness.gpu->setHdFontFontsForTests(files.primary, files.symbols);
    return files;
}

// The backdrop, then the glyph over it.
void submitHdScene(Harness &harness, uint32_t u0, uint32_t v0 = kHdGlyphV, uint32_t psm = GS_PSM_T4HH) {
    harness.gpu->Submit(spriteBatch(baseState(), 0.0f, 0.0f, static_cast<float>(kHdCellW),
                                    static_cast<float>(kHdCellH), hdBackdropPixel()));
    harness.gpu->Submit(hdGlyphBatch(u0, v0, psm));
}

// Draws the glyph at `scale` with the HD font on or off, then presents it.
PresentationFrame renderGlyph(Harness &harness, bool hdFont, uint32_t scale, uint32_t u0, uint32_t colour,
                              dq8::gfx::SdlGpuSmooth2d smooth = dq8::gfx::SdlGpuSmooth2d::Off,
                              uint32_t v0 = kHdGlyphV, uint32_t psm = GS_PSM_T4HH) {
    setHdFont(harness, hdFont, smooth);
    harness.gpu->setResolutionScale(scale);
    harness.begin();
    seedHdAtlas(harness, colour, psm);
    submitHdScene(harness, u0, v0, psm);
    PresentationFrame frame = presentFrame(harness);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

// The HD texels the backend should show for the atlas in `colour`.
HdFontResult expectedHdFont(uint32_t colour, const HdFontFileSet &files) {
    // Rows are the atlas's own width, as the backend reads them.
    std::vector<uint8_t> index(static_cast<size_t>(dq8::gfx::kHdFontAtlasSide) * kHdAtlasRows);
    for (uint32_t y = 0u; y < kHdAtlasRows; ++y)
        for (uint32_t x = 0u; x < dq8::gfx::kHdFontAtlasSide; ++x)
            index[static_cast<size_t>(y) * dq8::gfx::kHdFontAtlasSide + x] = hdIndexAt(x, y);
    HdFontPalette palette{};
    for (uint32_t i = 0u; i < palette.size(); ++i) {
        const uint32_t entry = hdPaletteEntry(i, colour);
        palette[i].r = static_cast<uint8_t>(channel(entry, 0u));
        palette[i].g = static_cast<uint8_t>(channel(entry, 8u));
        palette[i].b = static_cast<uint8_t>(channel(entry, 16u));
        palette[i].a = static_cast<uint8_t>(channel(entry, 24u));
    }
    HdFontSource source;
    source.atlas = index;
    source.atlasWidth = dq8::gfx::kHdFontAtlasSide;
    source.format = dq8::gfx::HdFontIndexFormat::Byte;
    HdFontFaces faces;
    faces.primary = files.primary;
    faces.symbols = files.symbols;
    return dq8::gfx::hdFontUpscale(source, palette, faces);
}

// Host pixels of the 4x glyph that differ from the HD texels by more than one.
uint32_t hdGlyphMismatches(const PresentationFrame &frame, const HdFontResult &hd, uint32_t u0,
                           const char *label) {
    uint32_t mismatches = 0u;
    const uint32_t width = kHdCellW * kSmoothScale;
    const uint32_t height = kHdCellH * kSmoothScale;
    for (uint32_t y = 0u; y < height; ++y) {
        for (uint32_t x = 0u; x < width; ++x) {
            const uint32_t got = hostPixel(frame, x, y);
            const size_t texel = (static_cast<size_t>(kHdGlyphV * kSmoothScale + y) * hd.width +
                                  (u0 * kSmoothScale + x)) * 4u;
            // Source-alpha blend over the backdrop: the texel's alpha (0 to 0x80) is the weight.
            const uint32_t alpha = hd.rgba[texel + 3u];
            for (uint32_t c = 0u; c < 3u; ++c) {
                const double src = hd.rgba[texel + c];
                const double dst = channel(hdBackdropPixel(), 8u * c);
                const long want = std::lround(dst + (src - dst) * alpha / 128.0);
                if (std::labs(static_cast<long>(channel(got, 8u * c)) - want) > 1) {
                    if (mismatches == 0u)
                        std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) channel %u got %u want %ld\n",
                                     label, x, y, c, channel(got, 8u * c), want);
                    ++mismatches;
                    break;
                }
            }
        }
    }
    return mismatches;
}

// The glyph at 4x is the HD atlas, texel for texel, for an atlas in `psm`.
bool hdFontGlyphFor(Harness &harness, uint32_t psm, const char *label) {
    HdFontOffOnExit restore(harness);
    const HdFontFileSet files = injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(true);
    const PresentationFrame on = renderGlyph(harness, true, kSmoothScale, kHdGlyphU, kHdColourA,
                                             dq8::gfx::SdlGpuSmooth2d::Off, kHdGlyphV, psm);
    if (reportBackendError(harness, label))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 1u) {
        std::fprintf(stderr, "FAIL: %s: %llu builds, want 1\n", label,
                     static_cast<unsigned long long>(harness.gpu->stats().hdFontBuilds));
        return false;
    }
    const HdFontResult hd = expectedHdFont(kHdColourA, files);
    if (hd.status != dq8::gfx::HdFontStatus::Ok) {
        std::fprintf(stderr, "FAIL: %s: expected atlas not built\n", label);
        return false;
    }
    if (hdGlyphMismatches(on, hd, kHdGlyphU, label) != 0u)
        return false;
    // With fonts the HD glyph differs from the 4x copy the PS2 path draws. Without
    // them the copy is the expected answer, so there is nothing to tell apart.
    if (!files.primary.empty()) {
        const PresentationFrame off = renderGlyph(harness, false, kSmoothScale, kHdGlyphU, kHdColourA,
                                                  dq8::gfx::SdlGpuSmooth2d::Off, kHdGlyphV, psm);
        if (countDiffering(on, off) == 0u) {
            std::fprintf(stderr, "FAIL: %s: HD output equals the PS2 4x output\n", label);
            return false;
        }
    }
    return true;
}

bool hdFontGlyphCase(Harness &harness) { return hdFontGlyphFor(harness, GS_PSM_T4HH, "hd font glyph"); }

// The menus draw from a PSMT4HL atlas, whose index sits in bits 24 to 27.
bool hdFontGlyphHlCase(Harness &harness) { return hdFontGlyphFor(harness, GS_PSM_T4HL, "hd font glyph HL"); }

// Off, or an atlas the font does not recognise: the frame is the PS2 frame.
bool hdFontUnchangedCase(Harness &harness) {
    HdFontOffOnExit restore(harness);
    injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(false);
    const PresentationFrame unknown = renderGlyph(harness, true, kSmoothScale, kHdGlyphU, kHdColourA);
    if (reportBackendError(harness, "hd font unknown atlas"))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 0u) {
        std::fprintf(stderr, "FAIL: hd font unknown atlas: built a texture\n");
        return false;
    }
    harness.gpu->setHdFontAnyAtlasForTests(true);
    const PresentationFrame off = renderGlyph(harness, false, kSmoothScale, kHdGlyphU, kHdColourA);
    if (reportBackendError(harness, "hd font off"))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 0u) {
        std::fprintf(stderr, "FAIL: hd font off: built a texture\n");
        return false;
    }
    const uint32_t differing = countDiffering(unknown, off);
    if (differing != 0u) {
        std::fprintf(stderr, "FAIL: hd font unchanged: %u pixels differ from the PS2 frame\n", differing);
        return false;
    }
    return true;
}

// At 1x there is no finer texel grid to show: the frame is the same either way.
bool hdFontScaleOneCase(Harness &harness) {
    HdFontOffOnExit restore(harness);
    injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(true);
    const PresentationFrame on = renderGlyph(harness, true, 1u, kHdGlyphU, kHdColourA);
    if (reportBackendError(harness, "hd font 1x"))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 0u) {
        std::fprintf(stderr, "FAIL: hd font 1x: built a texture\n");
        return false;
    }
    const PresentationFrame off = renderGlyph(harness, false, 1u, kHdGlyphU, kHdColourA);
    if (countDiffering(on, off) != 0u) {
        std::fprintf(stderr, "FAIL: hd font 1x: frame changed at 1x\n");
        return false;
    }
    return true;
}

// ScaleFX on: the text takes the HD texture and not the filter.
bool hdFontScaleFxCase(Harness &harness) {
    HdFontOffOnExit restore(harness);
    injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(true);
    const PresentationFrame filtered =
        renderGlyph(harness, true, kSmoothScale, kHdGlyphU, kHdColourA, dq8::gfx::SdlGpuSmooth2d::ScaleFx);
    if (reportBackendError(harness, "hd font scalefx"))
        return false;
    if (harness.gpu->stats().scaleFxRenders != 0u) {
        std::fprintf(stderr, "FAIL: hd font scalefx: %llu ScaleFX renders for the text\n",
                     static_cast<unsigned long long>(harness.gpu->stats().scaleFxRenders));
        return false;
    }
    const PresentationFrame plain = renderGlyph(harness, true, kSmoothScale, kHdGlyphU, kHdColourA);
    if (countDiffering(filtered, plain) != 0u) {
        std::fprintf(stderr, "FAIL: hd font scalefx: the filter changed the HD text\n");
        return false;
    }
    return true;
}

// A write below the HD region changes the atlas's serial but not its hash, so
// the texture is kept and no second build happens.
bool hdFontWriteBelowCase(Harness &harness) {
    HdFontOffOnExit restore(harness);
    injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(true);
    setHdFont(harness, true);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    seedHdAtlas(harness, kHdColourA);
    submitHdScene(harness, kHdGlyphU);
    const PresentationFrame first = presentFrame(harness);
    if (harness.gpu->stats().hdFontBuilds != 1u) {
        std::fprintf(stderr, "FAIL: hd font write below: first draw built %llu\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdFontBuilds));
        return false;
    }
    harness.gpu->WriteVram(GS_PSM_CT32, kHdAtlasPage << 5u, kHdAtlasBw, 10u, 300u, 0x70000000u);
    submitHdScene(harness, kHdGlyphU);
    const PresentationFrame second = presentFrame(harness);
    harness.gpu->setResolutionScale(1u);
    if (reportBackendError(harness, "hd font write below"))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 1u) {
        std::fprintf(stderr, "FAIL: hd font write below: rebuilt after a write at y=300\n");
        return false;
    }
    if (countDiffering(first, second) != 0u) {
        std::fprintf(stderr, "FAIL: hd font write below: frame changed\n");
        return false;
    }
    return true;
}

// A new palette recolours the text: a new texture, the new colour on screen.
bool hdFontPaletteCase(Harness &harness) {
    HdFontOffOnExit restore(harness);
    const HdFontFileSet files = injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(true);
    setHdFont(harness, true);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    seedHdAtlas(harness, kHdColourA);
    submitHdScene(harness, kHdGlyphU);
    const PresentationFrame before = presentFrame(harness);
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t slot = clutSlot(i);
        harness.gpu->WriteVram(GS_PSM_CT32, kHdClutPage << 5u, 1u, slot & 15u, slot >> 4u,
                               hdPaletteEntry(i, kHdColourB));
    }
    submitHdScene(harness, kHdGlyphU);
    const PresentationFrame after = presentFrame(harness);
    harness.gpu->setResolutionScale(1u);
    if (reportBackendError(harness, "hd font palette"))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 2u) {
        std::fprintf(stderr, "FAIL: hd font palette: %llu builds, want 2\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdFontBuilds));
        return false;
    }
    if (countDiffering(before, after) == 0u) {
        std::fprintf(stderr, "FAIL: hd font palette: the colour did not change\n");
        return false;
    }
    const HdFontResult hd = expectedHdFont(kHdColourB, files);
    return hdGlyphMismatches(after, hd, kHdGlyphU, "hd font palette") == 0u;
}

// A sprite that reads past the HD grid keeps the PS2 path.
bool hdFontOutsideGridCase(Harness &harness) {
    HdFontOffOnExit restore(harness);
    injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(true);
    const PresentationFrame on = renderGlyph(harness, true, kSmoothScale, 490u, kHdColourA);
    if (reportBackendError(harness, "hd font outside"))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 0u) {
        std::fprintf(stderr, "FAIL: hd font outside: built a texture for a sprite off the grid\n");
        return false;
    }
    const PresentationFrame off = renderGlyph(harness, false, kSmoothScale, 490u, kHdColourA);
    if (countDiffering(on, off) != 0u) {
        std::fprintf(stderr, "FAIL: hd font outside: sprite off the grid changed\n");
        return false;
    }
    return true;
}

// A sprite whose last texel row is the first past the grid exceeds maxV and
// nothing else, so it keeps the PS2 path. Its 27 texel rows over 26 pixels
// sample rows up to kHdFontRegionH - 25 + 25 = kHdFontRegionH, which is out.
bool hdFontOutsideGridVCase(Harness &harness) {
    HdFontOffOnExit restore(harness);
    injectHdFonts(harness);
    harness.gpu->setHdFontAnyAtlasForTests(true);
    const uint32_t v0 = dq8::gfx::kHdFontRegionH - 25u;
    const PresentationFrame on = renderGlyph(harness, true, kSmoothScale, kHdGlyphU, kHdColourA,
                                             dq8::gfx::SdlGpuSmooth2d::Off, v0);
    if (reportBackendError(harness, "hd font outside v"))
        return false;
    if (harness.gpu->stats().hdFontBuilds != 0u) {
        std::fprintf(stderr, "FAIL: hd font outside v: built a texture for a sprite past the grid's last row\n");
        return false;
    }
    const PresentationFrame off = renderGlyph(harness, false, kSmoothScale, kHdGlyphU, kHdColourA,
                                              dq8::gfx::SdlGpuSmooth2d::Off, v0);
    if (countDiffering(on, off) != 0u) {
        std::fprintf(stderr, "FAIL: hd font outside v: sprite past the grid's last row changed\n");
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// HD HUD (sdlgpu_hdfont.h, gs_hd_hud.h): the 256 x 256 8-bit menu atlas at its
// own address, re-rendered in its declared cells. The texels are synthetic and
// the test hook takes them for a HUD set. The expected pixels come from
// hdHudUpscale over the same texels: under each host pixel, a cell sprite shows
// the bilinear sample of the HD texels at the point the GS would have sampled that
// pixel from, with its taps clamped to the sprite's own HD texels.
// ---------------------------------------------------------------------------
namespace {

using dq8::gfx::HdHudResult;
using dq8::gfx::HdHudSet;
using dq8::gfx::HdHudSource;
using dq8::gfx::HdHudStatus;
using dq8::gfx::SdlGpuSmooth2d;

struct HudCellRect {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
};

// A dark digit of the menu set, and the Text18 cell of the "1" at (21, 69), as
// gs_hd_hud.cpp declares them (outside that set's reserved regions).
constexpr HudCellRect kHudMenuDigit{160u, 142u, 8u, 18u};
constexpr HudCellRect kHudText18Digit{21u, 69u, 6u, 18u};

// One sprite: its screen rectangle in native pixels, its texel rectangle
// (u0, v0) to (u1, v1), and the vertex colour it is modulated by.
struct HudDrawn {
    float sx = 0.0f;
    float sy = 0.0f;
    float sw = 0.0f;
    float sh = 0.0f;
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 0.0f;
    float v1 = 0.0f;
    uint32_t colour = rgba(0x80u, 0x80u, 0x80u, 0x80u);
};

// The opaque, contrasting ring one texel outside each cell (hudIndexAt). It is
// the neighbour a tap past the sprite's texels would read if the clamp were missing.
constexpr uint8_t kHudNeighbourIndex = 16u;

uint32_t hudPaletteEntry(uint32_t index, uint32_t colour) {
    if (index == 0u)
        return 0u;
    if (index == kHudNeighbourIndex)
        return rgba(0xffu, 0x00u, 0xffu, 0x80u);
    return rgba(static_cast<uint8_t>((colour >> 16u) + 3u * index),
                static_cast<uint8_t>((colour >> 8u) - index),
                static_cast<uint8_t>(colour + 5u * index), 0x80u);
}

// Ink inside the cell, the neighbour ring around it, transparent elsewhere.
// Indices 1 to 15 each have their own colour.
uint8_t hudIndexAt(const HudCellRect &c, uint32_t x, uint32_t y) {
    if (x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h)
        return static_cast<uint8_t>(1u + (x * 7u + y * 3u) % 15u);
    if (x + 1u >= c.x && x <= c.x + c.w && y + 1u >= c.y && y <= c.y + c.h)
        return kHudNeighbourIndex;
    return 0u;
}

void writeHudClut(dq8::gfx::GsVram &writer, uint32_t colour) {
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint32_t slot = clutSlot(i);
        writer.write(GS_PSM_CT32, kAtlasClutPage << 5u, 1u, slot & 15u, slot >> 4u,
                     hudPaletteEntry(i, colour));
    }
}

// Palette and texels, written before anything is drawn.
void seedHudAtlas(Harness &harness, const HudCellRect &cell, uint32_t colour) {
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    writeHudClut(writer, colour);
    for (uint32_t y = 0u; y < kAtlasSize; ++y)
        for (uint32_t x = 0u; x < kAtlasSize; ++x)
            writer.write(GS_PSM_T8, kAtlasPage << 5u, kAtlasBw, x, y, hudIndexAt(cell, x, y));
}

// The same content as seedHudAtlas, written through the backend so the texture
// cache hears of each change: the palette, then the cell's texels.
void hostWriteHudAtlas(Harness &harness, const HudCellRect &cell, uint32_t colour) {
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint32_t slot = clutSlot(i);
        harness.gpu->WriteVram(GS_PSM_CT32, kAtlasClutPage << 5u, 1u, slot & 15u, slot >> 4u,
                               hudPaletteEntry(i, colour));
    }
    for (uint32_t y = cell.y; y < cell.y + cell.h; ++y)
        for (uint32_t x = cell.x; x < cell.x + cell.w; ++x)
            harness.gpu->WriteVram(GS_PSM_T8, kAtlasPage << 5u, kAtlasBw, x, y, hudIndexAt(cell, x, y));
}

// The texels the atlas expands to: RGBA8 rows from the top, as the CLUT gives them.
std::vector<uint8_t> hudExpectedRgba(const HudCellRect &cell, uint32_t colour) {
    std::vector<uint8_t> out(static_cast<size_t>(kAtlasSize) * kAtlasSize * 4u);
    for (uint32_t y = 0u; y < kAtlasSize; ++y)
        for (uint32_t x = 0u; x < kAtlasSize; ++x) {
            const uint32_t texel = hudPaletteEntry(hudIndexAt(cell, x, y), colour);
            for (uint32_t k = 0u; k < 4u; ++k)
                out[(static_cast<size_t>(y) * kAtlasSize + x) * 4u + k] =
                    static_cast<uint8_t>(texel >> (8u * k));
        }
    return out;
}

// The HD texels hdHudUpscale makes of the atlas seeded with `cell` in `colour`.
HdHudResult hudExpected(HdHudSet set, const HudCellRect &cell, uint32_t colour,
                        const std::vector<uint8_t> &font) {
    const std::vector<uint8_t> rgba = hudExpectedRgba(cell, colour);
    HdHudSource source;
    source.rgba = rgba;
    return dq8::gfx::hdHudUpscale(set, source, font);
}

// The HUD atlas as a draw reads it: MODULATE with its vertex colour, texture alpha.
// The wrap is REPEAT on both axes unless `clamp` (the CLAMP register) says otherwise.
GSDrawState hudAtlasState(uint64_t clamp = 0u) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.context.tex0.tbp0 = kAtlasPage << 5u;
    state.context.tex0.tbw = kAtlasBw;
    state.context.tex0.psm = GS_PSM_T8;
    state.context.tex0.cbp = kAtlasClutPage << 5u;
    state.context.tex0.cpsm = GS_PSM_CT32;
    state.context.tex0.csm = 0u;
    state.context.tex0.tfx = 0u;
    state.context.tex0.tcc = 1u;
    state.context.clamp = clamp;
    state.textureWidth = kAtlasSize;
    state.textureHeight = kAtlasSize;
    return state;
}

// The sprite blends source-alpha over what is behind it, as the game's text does.
GSPrimitiveBatch hudSpriteBatch(const HudDrawn &d, uint64_t clamp = 0u) {
    GSPrimitiveBatch batch = spriteBatch(hudAtlasState(clamp), d.sx, d.sy, d.sx + d.sw, d.sy + d.sh, d.colour);
    batch.state.prim.abe = true;
    batch.state.context.alpha = 0x44u;
    batch.vertices[0].u = static_cast<uint16_t>(d.u0 * 16.0f);
    batch.vertices[0].v = static_cast<uint16_t>(d.v0 * 16.0f);
    batch.vertices[1].u = static_cast<uint16_t>(d.u1 * 16.0f);
    batch.vertices[1].v = static_cast<uint16_t>(d.v1 * 16.0f);
    return batch;
}

// The backdrop each sprite blends over, then the sprites, then the frame.
PresentationFrame presentHudScene(Harness &harness, const std::vector<HudDrawn> &draws, uint64_t clamp = 0u) {
    for (const HudDrawn &d : draws)
        harness.gpu->Submit(spriteBatch(baseState(), d.sx, d.sy, d.sx + d.sw, d.sy + d.sh, hdBackdropPixel()));
    for (const HudDrawn &d : draws)
        harness.gpu->Submit(hudSpriteBatch(d, clamp));
    return presentFrame(harness);
}

// The scene from a fresh backend, with the HUD on or off at `scale`, the atlas
// seeded with `cell` in `colour`, and presented.
PresentationFrame renderHudScene(Harness &harness, bool hud, uint32_t scale, const HudCellRect &cell,
                                 uint32_t colour, const std::vector<HudDrawn> &draws,
                                 SdlGpuSmooth2d smooth = SdlGpuSmooth2d::Off, uint64_t clamp = 0u) {
    setHdFont(harness, hud, smooth);
    harness.gpu->setResolutionScale(scale);
    harness.begin();
    seedHudAtlas(harness, cell, colour);
    PresentationFrame frame = presentHudScene(harness, draws, clamp);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

// The HD texel of tap p (an HD column or row) of a HUD sprite, clamped to the HD
// texels of the sprite's texel range [lo, hi]: [lo * scale, hi * scale + scale - 1].
// A tap past the range takes the edge HD texel, the one a clamp at HD density
// gives; the GS texel it falls in is not the edge's own quarter.
uint32_t hudClampedTap(int64_t p, uint32_t lo, uint32_t hi) {
    const int64_t scale = static_cast<int64_t>(dq8::gfx::kHdHudScale);
    const int64_t first = static_cast<int64_t>(lo) * scale;
    const int64_t last = static_cast<int64_t>(hi) * scale + scale - 1;
    return static_cast<uint32_t>(std::clamp<int64_t>(p, first, last));
}

// The HUD's linear sample at atlas coordinates (tu, tv): bilinear over the HD
// texels, whose centres sit at kHdHudScale per atlas texel, with each tap clamped
// to the sprite's texel rectangle. Returns RGBA, not normalised.
std::array<double, 4> hudLinearSample(const HdHudResult &hd, double tu, double tv, uint32_t minU,
                                      uint32_t maxU, uint32_t minV, uint32_t maxV) {
    const double scale = static_cast<double>(dq8::gfx::kHdHudScale);
    const double pu = tu * scale - 0.5;
    const double pv = tv * scale - 0.5;
    const double fu = pu - std::floor(pu);
    const double fv = pv - std::floor(pv);
    const int64_t iu = static_cast<int64_t>(std::floor(pu));
    const int64_t iv = static_cast<int64_t>(std::floor(pv));
    std::array<double, 4> out{0.0, 0.0, 0.0, 0.0};
    for (int j = 0; j < 2; ++j)
        for (int i = 0; i < 2; ++i) {
            const uint32_t x = hudClampedTap(iu + i, minU, maxU);
            const uint32_t y = hudClampedTap(iv + j, minV, maxV);
            const double w = (i == 0 ? 1.0 - fu : fu) * (j == 0 ? 1.0 - fv : fv);
            const size_t texel = (static_cast<size_t>(y) * hd.width + x) * 4u;
            for (size_t c = 0; c < 4u; ++c)
                out[c] += w * hd.rgba[texel + c];
        }
    return out;
}

// The texels per native pixel the backend steps by (gsSpriteMap): one texel a
// pixel when the sprite reads its texels in order, the plain ratio when it does not.
double hudTexelStep(double t0, double t1, double pixels) {
    const double ratio = (t1 - t0) / pixels;
    const double first = std::floor(t0 + 1.0 / 256.0);
    const double last = std::floor(t0 + ratio * (pixels - 1.0) + 1.0 / 256.0);
    return std::fabs(last - first) == pixels - 1.0 ? 1.0 : ratio;
}

// Host pixels of a sprite that differ by more than one from the HUD's linear sample
// under each pixel's centre (hudLinearSample, the taps clamped to the sprite's
// texels), blended over the backdrop with the sample's alpha as weight.
uint32_t hudSpriteMismatches(const PresentationFrame &frame, const HdHudResult &hd, const HudDrawn &d,
                             const char *label, uint32_t scale = kSmoothScale) {
    const double du = hudTexelStep(d.u0, d.u1, d.sw);
    const double dv = hudTexelStep(d.v0, d.v1, d.sh);
    // The texel range gsSpriteMap gives the sprite: its first texel to its last.
    const uint32_t minU = static_cast<uint32_t>(std::floor(d.u0 + 1.0 / 256.0));
    const uint32_t maxU = static_cast<uint32_t>(std::floor(d.u0 + du * (d.sw - 1.0) + 1.0 / 256.0));
    const uint32_t minV = static_cast<uint32_t>(std::floor(d.v0 + 1.0 / 256.0));
    const uint32_t maxV = static_cast<uint32_t>(std::floor(d.v0 + dv * (d.sh - 1.0) + 1.0 / 256.0));
    const uint32_t x0 = static_cast<uint32_t>(d.sx) * scale;
    const uint32_t y0 = static_cast<uint32_t>(d.sy) * scale;
    const uint32_t width = static_cast<uint32_t>(d.sw) * scale;
    const uint32_t height = static_cast<uint32_t>(d.sh) * scale;
    uint32_t mismatches = 0u;
    for (uint32_t y = y0; y < y0 + height; ++y) {
        for (uint32_t x = x0; x < x0 + width; ++x) {
            const double cx = (static_cast<double>(x - x0) + 0.5) / scale;
            const double cy = (static_cast<double>(y - y0) + 0.5) / scale;
            const std::array<double, 4> sample =
                hudLinearSample(hd, d.u0 + cx * du, d.v0 + cy * dv, minU, maxU, minV, maxV);
            const uint32_t got = hostPixel(frame, x, y);
            // Neutral vertex colour: the sample alpha (0 to 0x80) is the blend weight, as in hdGlyphMismatches.
            const double weight = sample[3] / 128.0;
            for (uint32_t c = 0u; c < 3u; ++c) {
                const double src = sample[c];
                const double dst = channel(hdBackdropPixel(), 8u * c);
                const long want = std::lround(dst + (src - dst) * weight);
                if (std::labs(static_cast<long>(channel(got, 8u * c)) - want) > 1) {
                    if (mismatches == 0u)
                        std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) channel %u got %u want %ld\n",
                                     label, x, y, c, channel(got, 8u * c), want);
                    ++mismatches;
                    break;
                }
            }
        }
    }
    return mismatches;
}

// Restores the HUD test hook, the HD text option and the scale, however a case ended.
struct HudOffOnExit {
    explicit HudOffOnExit(Harness &h) : harness(h) {}
    ~HudOffOnExit() {
        harness.gpu->setHdHudAnyAtlasForTests(false);
        dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
        options.hdFont = false;
        options.smooth2d = SdlGpuSmooth2d::Off;
        harness.gpu->setDisplayOptions(options);
        harness.gpu->setResolutionScale(1u);
    }
    Harness &harness;
};

// The cases need the system font the module draws the cells with. Without one
// they fail, as the HD text font cases do, rather than pass with nothing checked.
bool noHudFont(const char *label) {
    std::fprintf(stderr, "FAIL: %s: no usable font for the HUD (%%SystemRoot%%\\Fonts)\n", label);
    return false;
}

// A digit cell at 4x, two sprites in one frame: every host pixel shows the HD
// texel under its centre. The atlas is read and built once for both draws.
bool hudCellCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud cell");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {
        {0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
        {10.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
    };
    const PresentationFrame on = renderHudScene(harness, true, kSmoothScale, kHudMenuDigit, kHdColourA, draws);
    if (reportBackendError(harness, "hud cell"))
        return false;
    const auto s = harness.gpu->stats();
    if (s.hdHudReads != 1u || s.hdHudBuilds != 1u || s.hdHudDraws != 2u) {
        std::fprintf(stderr, "FAIL: hud cell: reads %llu builds %llu draws %llu, want 1 1 2\n",
                     static_cast<unsigned long long>(s.hdHudReads),
                     static_cast<unsigned long long>(s.hdHudBuilds),
                     static_cast<unsigned long long>(s.hdHudDraws));
        return false;
    }
    const HdHudResult hd = hudExpected(HdHudSet::Menu, kHudMenuDigit, kHdColourA, font);
    if (hd.status != HdHudStatus::Ok) {
        std::fprintf(stderr, "FAIL: hud cell: expected HUD not built\n");
        return false;
    }
    for (const HudDrawn &d : draws)
        if (hudSpriteMismatches(on, hd, d, "hud cell") != 0u)
            return false;
    const PresentationFrame off = renderHudScene(harness, false, kSmoothScale, kHudMenuDigit, kHdColourA, draws);
    if (countDiffering(on, off) == 0u) {
        std::fprintf(stderr, "FAIL: hud cell: the HD frame equals the PS2 4x frame\n");
        return false;
    }
    return true;
}

// The Text18 set: its own cells, the same rule.
bool hudText18Case(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud text18");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Text18);
    const std::vector<HudDrawn> draws = {{0.0f, 0.0f, 6.0f, 18.0f, 21.0f, 69.0f, 27.0f, 87.0f}};
    const PresentationFrame on = renderHudScene(harness, true, kSmoothScale, kHudText18Digit, kHdColourB, draws);
    if (reportBackendError(harness, "hud text18"))
        return false;
    const auto s = harness.gpu->stats();
    if (s.hdHudBuilds != 1u || s.hdHudDraws != 1u) {
        std::fprintf(stderr, "FAIL: hud text18: builds %llu draws %llu, want 1 1\n",
                     static_cast<unsigned long long>(s.hdHudBuilds),
                     static_cast<unsigned long long>(s.hdHudDraws));
        return false;
    }
    const HdHudResult hd = hudExpected(HdHudSet::Text18, kHudText18Digit, kHdColourB, font);
    return hudSpriteMismatches(on, hd, draws[0], "hud text18") == 0u;
}

// A cell drawn smaller, 8 x 18 texels into 7 x 17 pixels: each pixel takes the
// texel the GS samples, through gsSpriteMap, not a stretch of the cell.
bool hudReducedCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud reduced");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {{0.0f, 0.0f, 7.0f, 17.0f, 160.0f, 142.0f, 168.0f, 160.0f}};
    const PresentationFrame on = renderHudScene(harness, true, kSmoothScale, kHudMenuDigit, kHdColourA, draws);
    if (reportBackendError(harness, "hud reduced"))
        return false;
    if (harness.gpu->stats().hdHudDraws != 1u) {
        std::fprintf(stderr, "FAIL: hud reduced: %llu HUD draws, want 1\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdHudDraws));
        return false;
    }
    const HdHudResult hd = hudExpected(HdHudSet::Menu, kHudMenuDigit, kHdColourA, font);
    return hudSpriteMismatches(on, hd, draws[0], "hud reduced") == 0u;
}

// At 1x there is no finer grid: no read, no build, and the frame is the PS2 frame.
bool hudScaleOneCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud 1x");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {{0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f}};
    const PresentationFrame on = renderHudScene(harness, true, 1u, kHudMenuDigit, kHdColourA, draws);
    if (reportBackendError(harness, "hud 1x"))
        return false;
    const auto s = harness.gpu->stats();
    if (s.hdHudBuilds != 0u || s.hdHudDraws != 0u) {
        std::fprintf(stderr, "FAIL: hud 1x: built %llu, drew %llu HUD sprites\n",
                     static_cast<unsigned long long>(s.hdHudBuilds),
                     static_cast<unsigned long long>(s.hdHudDraws));
        return false;
    }
    const PresentationFrame off = renderHudScene(harness, false, 1u, kHudMenuDigit, kHdColourA, draws);
    if (countDiffering(on, off) != 0u) {
        std::fprintf(stderr, "FAIL: hud 1x: frame changed at 1x\n");
        return false;
    }
    return true;
}

// Without the test hook the atlas hashes to no known HUD content: the PS2 frame.
bool hudUnknownCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud unknown");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(false);
    const std::vector<HudDrawn> draws = {{0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f}};
    const PresentationFrame on = renderHudScene(harness, true, kSmoothScale, kHudMenuDigit, kHdColourA, draws);
    if (reportBackendError(harness, "hud unknown"))
        return false;
    if (harness.gpu->stats().hdHudBuilds != 0u || harness.gpu->stats().hdHudDraws != 0u) {
        std::fprintf(stderr, "FAIL: hud unknown: built or drew for an unknown atlas\n");
        return false;
    }
    const PresentationFrame off = renderHudScene(harness, false, kSmoothScale, kHudMenuDigit, kHdColourA, draws);
    return countDiffering(on, off) == 0u;
}

// A sprite over texels that no cell declares keeps the PS2 path, on the HUD atlas too.
bool hudOutsideCellCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud outside");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {{0.0f, 0.0f, 8.0f, 18.0f, 0.0f, 0.0f, 8.0f, 18.0f}};
    const PresentationFrame on = renderHudScene(harness, true, kSmoothScale, kHudMenuDigit, kHdColourA, draws);
    if (reportBackendError(harness, "hud outside"))
        return false;
    if (harness.gpu->stats().hdHudBuilds != 0u || harness.gpu->stats().hdHudDraws != 0u) {
        std::fprintf(stderr, "FAIL: hud outside: a sprite off the cells took the HD texture\n");
        return false;
    }
    const PresentationFrame off = renderHudScene(harness, false, kSmoothScale, kHudMenuDigit, kHdColourA, draws);
    return countDiffering(on, off) == 0u;
}

// The Titles atlas is 256 x 512: the cell is seeded as in seedHudAtlas, over all 512 rows.
void seedTitlesAtlas(Harness &harness, const HudCellRect &cell, uint32_t colour, uint32_t page) {
    constexpr uint32_t kTitlesRows = 512u;
    dq8::gfx::GsVram writer;
    writer.attach(harness.gpuVram.data(), kVramBytes);
    writeHudClut(writer, colour);
    for (uint32_t y = 0u; y < kTitlesRows; ++y)
        for (uint32_t x = 0u; x < kAtlasSize; ++x)
            writer.write(GS_PSM_T8, page << 5u, kAtlasBw, x, y, hudIndexAt(cell, x, y));
}

// A Titles cell (158,284) to (256,314) at 4x, drawn from a 256 x 512 texture. With the atlas
// recognised as Titles, the HUD builds it once and draws the sprite from that texture. Unknown
// content, with the hook off, keeps the PS2 texels: no build and no draw.
bool hudTitlesCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud titles");
    harness.gpu->setHdHudFontForTests(font);
    constexpr HudCellRect kTitles{158u, 284u, 98u, 30u};
    // Page 400: the 256 x 512 texture spans 16 pages (400 to 415), clear of the CLUT at page 480.
    constexpr uint32_t kTitlesPage = 400u;
    const auto render = [&harness, kTitles, kTitlesPage](bool recognised) {
        harness.gpu->setHdHudAnyAtlasForTests(recognised, HdHudSet::Titles);
        setHdFont(harness, true);
        harness.gpu->setResolutionScale(kSmoothScale);
        harness.begin();
        seedTitlesAtlas(harness, kTitles, kHdColourA, kTitlesPage);
        GSDrawState state = hudAtlasState(0u);
        state.context.tex0.tbp0 = kTitlesPage << 5u;
        state.textureHeight = 512u;
        GSPrimitiveBatch batch = spriteBatch(state, 0.0f, 0.0f, 98.0f, 30.0f,
                                             rgba(0x80u, 0x80u, 0x80u, 0x80u));
        batch.vertices[0].u = static_cast<uint16_t>(kTitles.x * 16u);
        batch.vertices[0].v = static_cast<uint16_t>(kTitles.y * 16u);
        batch.vertices[1].u = static_cast<uint16_t>((kTitles.x + kTitles.w) * 16u);
        batch.vertices[1].v = static_cast<uint16_t>((kTitles.y + kTitles.h) * 16u);
        harness.gpu->Submit(batch);
        presentFrame(harness);
        harness.gpu->setResolutionScale(1u);
    };
    // Harness::begin resets the stats, so each render's counts are read as they stand after it.
    render(true);
    if (reportBackendError(harness, "hud titles"))
        return false;
    const dq8::gfx::SdlGpuStats on = harness.gpu->stats();
    if (on.hdHudReads != 1u || on.hdHudBuilds != 1u || on.hdHudDraws != 1u) {
        std::fprintf(stderr, "FAIL: hud titles: %llu reads, %llu builds, %llu draws for a recognised 256x512 atlas (want 1, 1, 1)\n",
                     static_cast<unsigned long long>(on.hdHudReads),
                     static_cast<unsigned long long>(on.hdHudBuilds),
                     static_cast<unsigned long long>(on.hdHudDraws));
        return false;
    }
    render(false);
    if (reportBackendError(harness, "hud titles unknown"))
        return false;
    const dq8::gfx::SdlGpuStats unknown = harness.gpu->stats();
    if (unknown.hdHudBuilds != 0u || unknown.hdHudDraws != 0u) {
        std::fprintf(stderr, "FAIL: hud titles: unknown 256x512 content was built or drawn (want the PS2 texels)\n");
        return false;
    }
    return true;
}

// The icon view of the button atlas at 4x, for one style, with the HUD on or off.
// The view is the PS2 icon art over the same texels, drawn 1:1 at scale 4.
PresentationFrame iconViewFrame(Harness &harness, bool hud, GsButtonIcons style) {
    setHdFont(harness, hud);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    harness.gpu->setButtonIconsAnyAtlasForTests(true);
    seedAtlasPalette(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedAtlasTexels(harness, model, 0u);
    applyIconStyle(harness, style);
    harness.gpu->Submit(texelSprite(atlasState(kAtlasPage), 0.0f, 0.0f, static_cast<float>(kAtlasViewW),
                                    static_cast<float>(kAtlasViewH), static_cast<float>(kAtlasViewW),
                                    static_cast<float>(kAtlasViewH)));
    PresentationFrame frame = presentFrame(harness);
    harness.gpu->setResolutionScale(1u);
    return frame;
}

// The button icons are not changed by the HUD: the icon view is the same frame
// with the HUD on or off, for each style. The HUD changes only sprites over
// declared cells, and the icon view has none. The styles must differ, so the
// icons were drawn at all.
bool hudIconStylesCase(Harness &harness) {
    HudOffOnExit restore(harness);
    IconCaseGuard guard{harness};
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud icons");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    PresentationFrame original;
    PresentationFrame xbox;
    for (GsButtonIcons style : {GsButtonIcons::Original, GsButtonIcons::Xbox, GsButtonIcons::Nintendo}) {
        const PresentationFrame on = iconViewFrame(harness, true, style);
        if (reportBackendError(harness, "hud icons on"))
            return false;
        const PresentationFrame off = iconViewFrame(harness, false, style);
        if (reportBackendError(harness, "hud icons off"))
            return false;
        if (countDiffering(on, off) != 0u) {
            std::fprintf(stderr, "FAIL: hud icons: the icon view changed with the HUD on (style %d)\n",
                         static_cast<int>(style));
            return false;
        }
        if (style == GsButtonIcons::Original)
            original = on;
        else if (style == GsButtonIcons::Xbox)
            xbox = on;
    }
    if (countDiffering(original, xbox) == 0u) {
        std::fprintf(stderr, "FAIL: hud icons: the icon styles look the same, so the case proves nothing\n");
        return false;
    }
    return true;
}

// Two contents at one address, back and forth, and a write outside the cells:
// each content is built once and kept; a change outside the cells rebuilds nothing.
bool hudAlternateCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud alternate");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {
        {0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
        {10.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
    };
    const uint32_t colourA = kHdColourA;
    const uint32_t colourB = kHdColourB;
    setHdFont(harness, true);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    seedHudAtlas(harness, kHudMenuDigit, colourA);
    const HdHudResult hdA = hudExpected(HdHudSet::Menu, kHudMenuDigit, colourA, font);
    const HdHudResult hdB = hudExpected(HdHudSet::Menu, kHudMenuDigit, colourB, font);
    const auto check = [&](const char *label, uint32_t colour, const HdHudResult &hd) {
        const PresentationFrame frame = presentHudScene(harness, draws);
        if (reportBackendError(harness, label))
            return false;
        for (const HudDrawn &d : draws)
            if (hudSpriteMismatches(frame, hd, d, label) != 0u)
                return false;
        (void)colour;
        return true;
    };
    if (!check("hud A", colourA, hdA))
        return false;
    const uint64_t builtA = harness.gpu->stats().hdHudBuilds;
    hostWriteHudAtlas(harness, kHudMenuDigit, colourB);
    if (!check("hud B", colourB, hdB))
        return false;
    hostWriteHudAtlas(harness, kHudMenuDigit, colourA);
    if (!check("hud A again", colourA, hdA))
        return false;
    hostWriteHudAtlas(harness, kHudMenuDigit, colourB);
    if (!check("hud B again", colourB, hdB))
        return false;
    // A texel outside every cell: a new serial, the same cell content.
    harness.gpu->WriteVram(GS_PSM_T8, kAtlasPage << 5u, kAtlasBw, 10u, 200u, 5u);
    if (!check("hud B outside write", colourB, hdB))
        return false;
    harness.gpu->setResolutionScale(1u);
    const auto s = harness.gpu->stats();
    if (builtA != 1u || s.hdHudBuilds != 2u || s.hdHudDraws != 10u) {
        std::fprintf(stderr, "FAIL: hud alternate: built %llu (A %llu), drew %llu, want 2 (1), 10\n",
                     static_cast<unsigned long long>(s.hdHudBuilds),
                     static_cast<unsigned long long>(builtA),
                     static_cast<unsigned long long>(s.hdHudDraws));
        return false;
    }
    return true;
}

// One build a frame: a second content in the same frame keeps the PS2 atlas
// and is built on the next frame.
bool hudBuildLimitCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud limit");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const HudDrawn first{0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f};
    const HudDrawn second{10.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f};
    setHdFont(harness, true);
    harness.gpu->setResolutionScale(kSmoothScale);
    harness.begin();
    seedHudAtlas(harness, kHudMenuDigit, kHdColourA);
    harness.gpu->Submit(spriteBatch(baseState(), first.sx, first.sy, first.sx + first.sw, first.sy + first.sh,
                                    hdBackdropPixel()));
    harness.gpu->Submit(hudSpriteBatch(first));
    hostWriteHudAtlas(harness, kHudMenuDigit, kHdColourB);
    harness.gpu->Submit(spriteBatch(baseState(), second.sx, second.sy, second.sx + second.sw,
                                    second.sy + second.sh, hdBackdropPixel()));
    harness.gpu->Submit(hudSpriteBatch(second));
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hud limit frame"))
        return false;
    if (harness.gpu->stats().hdHudBuilds != 1u || harness.gpu->stats().hdHudDraws != 1u) {
        std::fprintf(stderr, "FAIL: hud limit: same frame built %llu, drew %llu HUD sprites, want 1 and 1\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdHudBuilds),
                     static_cast<unsigned long long>(harness.gpu->stats().hdHudDraws));
        return false;
    }
    // The next frame draws the second content: built now, and its sprite is HUD.
    harness.gpu->Submit(spriteBatch(baseState(), second.sx, second.sy, second.sx + second.sw,
                                    second.sy + second.sh, hdBackdropPixel()));
    harness.gpu->Submit(hudSpriteBatch(second));
    const PresentationFrame next = presentFrame(harness);
    harness.gpu->setResolutionScale(1u);
    if (reportBackendError(harness, "hud limit next"))
        return false;
    if (harness.gpu->stats().hdHudBuilds != 2u) {
        std::fprintf(stderr, "FAIL: hud limit: next frame built %llu, want 2\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdHudBuilds));
        return false;
    }
    const HdHudResult hdB = hudExpected(HdHudSet::Menu, kHudMenuDigit, kHdColourB, font);
    if (hudSpriteMismatches(next, hdB, second, "hud limit next") != 0u)
        return false;
    (void)frame;
    return true;
}

// At 2x a HUD sprite samples the HD texels bilinearly, so every HD texel under a
// host pixel counts: the nearest fetch read only every other one. The first sprite
// is a whole digit cell. The second has a 0.4 texel step from the cell's first
// texel, so its first pixel's taps reach the texel left of the cell: they clamp to
// the sprite's own texels, and the neighbouring ring (opaque and contrasting in this
// atlas, kHudNeighbourIndex) does not show.
bool hudTwoXCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud 2x");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {
        {0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
        {10.0f, 0.0f, 10.0f, 18.0f, 160.0f, 142.0f, 164.0f, 160.0f},
    };
    const PresentationFrame on = renderHudScene(harness, true, 2u, kHudMenuDigit, kHdColourA, draws);
    if (reportBackendError(harness, "hud 2x"))
        return false;
    const dq8::gfx::SdlGpuStats s = harness.gpu->stats();
    if (s.hdHudBuilds != 1u || s.hdHudDraws != 2u) {
        std::fprintf(stderr, "FAIL: hud 2x: built %llu, drew %llu HUD sprites, want 1 and 2\n",
                     static_cast<unsigned long long>(s.hdHudBuilds),
                     static_cast<unsigned long long>(s.hdHudDraws));
        return false;
    }
    const HdHudResult hd = hudExpected(HdHudSet::Menu, kHudMenuDigit, kHdColourA, font);
    if (hd.status != HdHudStatus::Ok) {
        std::fprintf(stderr, "FAIL: hud 2x: expected HUD not built\n");
        return false;
    }
    for (const HudDrawn &d : draws)
        if (hudSpriteMismatches(on, hd, d, "hud 2x", 2u) != 0u)
            return false;
    return true;
}

// At 8x a host pixel is an eighth of a texel and an HD texel covers two host pixels.
// The first and last host pixels of a sprite take taps one HD texel past its
// texels. Those taps clamp to the edge HD texel: the opaque ring and the far quarter
// of the edge GS texel must not show in the sprite's edge pixels.
bool hudEightXCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud 8x");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {
        {0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
        {10.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
    };
    const PresentationFrame on = renderHudScene(harness, true, 8u, kHudMenuDigit, kHdColourA, draws);
    if (reportBackendError(harness, "hud 8x"))
        return false;
    const dq8::gfx::SdlGpuStats s = harness.gpu->stats();
    if (s.hdHudBuilds != 1u || s.hdHudDraws != 2u) {
        std::fprintf(stderr, "FAIL: hud 8x: built %llu, drew %llu HUD sprites, want 1 and 2\n",
                     static_cast<unsigned long long>(s.hdHudBuilds),
                     static_cast<unsigned long long>(s.hdHudDraws));
        return false;
    }
    const HdHudResult hd = hudExpected(HdHudSet::Menu, kHudMenuDigit, kHdColourA, font);
    if (hd.status != HdHudStatus::Ok) {
        std::fprintf(stderr, "FAIL: hud 8x: expected HUD not built\n");
        return false;
    }
    for (const HudDrawn &d : draws)
        if (hudSpriteMismatches(on, hd, d, "hud 8x", 8u) != 0u)
            return false;
    return true;
}

// ScaleFX is on: the cells take the HD texture and not the filter.
bool hudScaleFxCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud scalefx");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    const std::vector<HudDrawn> draws = {
        {0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
        {10.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f},
    };
    const PresentationFrame filtered =
        renderHudScene(harness, true, kSmoothScale, kHudMenuDigit, kHdColourA, draws, SdlGpuSmooth2d::ScaleFx);
    if (reportBackendError(harness, "hud scalefx"))
        return false;
    if (harness.gpu->stats().scaleFxRenders != 0u || harness.gpu->stats().hdHudDraws != 2u) {
        std::fprintf(stderr, "FAIL: hud scalefx: %llu ScaleFX renders, %llu HUD draws, want 0 and 2\n",
                     static_cast<unsigned long long>(harness.gpu->stats().scaleFxRenders),
                     static_cast<unsigned long long>(harness.gpu->stats().hdHudDraws));
        return false;
    }
    const PresentationFrame plain =
        renderHudScene(harness, true, kSmoothScale, kHudMenuDigit, kHdColourA, draws, SdlGpuSmooth2d::Off);
    if (countDiffering(filtered, plain) != 0u) {
        std::fprintf(stderr, "FAIL: hud scalefx: the filter changed the HUD\n");
        return false;
    }
    return true;
}

// The HUD takes a sprite only under REPEAT or CLAMP on both axes. The clamp register
// holds WMS in bits 0-1 and WMT in bits 2-3: CLAMP is 1, REGION_CLAMP 2, REGION_REPEAT
// 3. Both REGION modes keep the sprite on the PS2 path; CLAMP takes the HD texture.
bool hudWrapCase(Harness &harness) {
    HudOffOnExit restore(harness);
    const std::vector<uint8_t> font = dq8::gfx::hdHudLoadFont().bytes;
    if (font.empty())
        return noHudFont("hud wrap");
    harness.gpu->setHdHudFontForTests(font);
    harness.gpu->setHdHudAnyAtlasForTests(true, HdHudSet::Menu);
    struct WrapCase {
        const char *name;
        uint64_t clamp;
        uint64_t wantDraws;
    };
    const WrapCase cases[] = {
        {"REGION_REPEAT", 0xfu, 0u},
        {"REGION_CLAMP", 0xau, 0u},
        {"CLAMP", 0x5u, 1u},
    };
    const std::vector<HudDrawn> draws = {{0.0f, 0.0f, 8.0f, 18.0f, 160.0f, 142.0f, 168.0f, 160.0f}};
    // Every wrap is run, so each one that is wrong is reported.
    bool ok = true;
    for (const WrapCase &c : cases) {
        renderHudScene(harness, true, kSmoothScale, kHudMenuDigit, kHdColourA, draws, SdlGpuSmooth2d::Off,
                       c.clamp);
        if (reportBackendError(harness, c.name))
            return false;
        const uint64_t hudDraws = harness.gpu->stats().hdHudDraws;
        if (hudDraws != c.wantDraws) {
            std::fprintf(stderr, "FAIL: hud wrap %s: %llu HUD draws, want %llu\n", c.name,
                         static_cast<unsigned long long>(hudDraws),
                         static_cast<unsigned long long>(c.wantDraws));
            ok = false;
        }
    }
    return ok;
}

// ---- HD texture pack (sdlgpu_texpack.h) ----
//
// Each case writes a synthetic pack into a temp folder: regioes.txt with one 16x16
// region of group "g", and PNGs of 72x72 (S = 4) keyed by the region's content. The
// texture is one CT32 block, written with host writes so the cache sees each change.

constexpr uint32_t kHdTexBlock = 200u << 5u;
constexpr uint32_t kHdTexSide = 16u;
constexpr uint32_t kHdTexScale = 4u;
constexpr uint32_t kHdTexPngSide = (kHdTexSide + 2u) * kHdTexScale;
constexpr uint32_t kHdTexHostSide = kHdTexSide * kHdTexScale;

// The PS2 texels of content `seed`: CT32, alpha on the GS scale (0x80 is opaque).
std::vector<uint32_t> hdTexContent(uint32_t seed) {
    std::vector<uint32_t> texels(kHdTexSide * kHdTexSide);
    for (uint32_t y = 0u; y < kHdTexSide; ++y)
        for (uint32_t x = 0u; x < kHdTexSide; ++x)
            texels[y * kHdTexSide + x] = rgba(static_cast<uint8_t>(16u + x * 24u + seed * 37u),
                                              static_cast<uint8_t>(32u + y * 20u + seed * 61u),
                                              static_cast<uint8_t>(200u - x * 8u + seed * 17u), 0x80u);
    return texels;
}

// The replacement art for content `seed`: opaque, every texel distinct, so a wrong
// texel shows as a wrong colour.
uint32_t hdTexArt(uint32_t seed, uint32_t x, uint32_t y) {
    return rgba(static_cast<uint8_t>(x * 3u + seed * 53u), static_cast<uint8_t>(y * 3u + seed * 11u),
                static_cast<uint8_t>((x + y) * 2u + seed * 29u), 0xffu);
}

// The region key of a content, as the backend computes it.
uint64_t hdTexKey(const std::vector<uint32_t> &texels) {
    std::vector<uint8_t> bytes(texels.size() * 4u);
    std::memcpy(bytes.data(), texels.data(), bytes.size());
    return dq8::gfx::gsTexturePackRegionKey(bytes.data(), kHdTexSide, kHdTexSide);
}

// Writes a PNG of width x height, each texel given as rgba().
bool writeHdTexPng(const std::filesystem::path &path, uint32_t width, uint32_t height,
                   const std::function<uint32_t(uint32_t, uint32_t)> &pixelAt) {
    SDL_Surface *surface = SDL_CreateSurface(static_cast<int>(width), static_cast<int>(height),
                                             SDL_PIXELFORMAT_RGBA32);
    if (!surface)
        return false;
    SDL_LockSurface(surface);
    for (uint32_t y = 0u; y < height; ++y) {
        auto *row = static_cast<uint8_t *>(surface->pixels) + size_t(y) * size_t(surface->pitch);
        for (uint32_t x = 0u; x < width; ++x) {
            const uint32_t texel = pixelAt(x, y);
            for (uint32_t k = 0u; k < 4u; ++k)
                row[size_t(x) * 4u + k] = static_cast<uint8_t>(texel >> (8u * k));
        }
    }
    SDL_UnlockSurface(surface);
    const bool saved = SDL_SavePNG(surface, path.string().c_str());
    SDL_DestroySurface(surface);
    return saved;
}

// A fresh pack folder: regioes.txt declares the test region of `group`, and the group's folder exists.
std::filesystem::path makeHdTexFolder(const char *name, const char *group = "g") {
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / "dq8_hd_texpack_raster" / name;
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder / group, ec);
    std::ofstream regions(folder / "regioes.txt", std::ios::binary);
    regions << "version 1\n" << group << " 16 16 0 0 16 16 16 16 linear\n";
    return folder;
}

// The replacement of content `contentSeed`, with the art of `artSeed`, written where the pack looks
// for it in `group`'s folder. A button variant replaces the same content as its base, so its PNG sits
// under the base's key, whatever its own art is.
bool writeHdTexArtFor(const std::filesystem::path &folder, uint32_t contentSeed, uint32_t artSeed,
                      const char *group) {
    std::error_code ec;
    std::filesystem::create_directories(folder / group, ec);
    return writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, group, hdTexKey(hdTexContent(contentSeed))),
                         kHdTexPngSide, kHdTexPngSide,
                         [artSeed](uint32_t x, uint32_t y) { return hdTexArt(artSeed, x, y); });
}

// The replacement of content `seed`, written where the pack looks for it in `group`'s folder.
bool writeHdTexArt(const std::filesystem::path &folder, uint32_t seed, const char *group = "g") {
    return writeHdTexArtFor(folder, seed, seed, group);
}

// Points the backend at `folder` (empty for none), with the option `on`. The pack decodes at
// once when `synchronous`, and on its loader thread otherwise.
void useHdTexPackMode(Harness &harness, const std::filesystem::path &folder, bool on, bool synchronous) {
    harness.gpu->setHdTextureCaptureFolder("");
    harness.gpu->setHdTextureSynchronous(synchronous);
    harness.gpu->setHdTexturePackFolder(folder.string());
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdTextures = on;
    harness.gpu->setDisplayOptions(options);
}

// Points the backend at `folder` (empty for none), decoding at once, with the option `on`.
void useHdTexPack(Harness &harness, const std::filesystem::path &folder, bool on) {
    useHdTexPackMode(harness, folder, on, true);
}

// Puts the backend back to the PS2 textures, with no pack, 1x, the default budgets and a
// running loader, however a case ended.
struct HdTexRestore {
    explicit HdTexRestore(Harness &h) : harness(h) {}
    ~HdTexRestore() {
        harness.gpu->setResolutionScale(1u);
        harness.gpu->setHdTextureLoaderPausedForTests(false);
        harness.gpu->setHdTextureLimitsForTests(dq8::gfx::kHdTexturePackDecodeBytes,
                                                dq8::gfx::kHdTexturePackUploadBytesPerFrame,
                                                dq8::gfx::kHdTexturePackCacheBytes);
        useHdTexPack(harness, {}, false);
    }
    Harness &harness;
};

// The regions file and the capture folder are read from the environment when the pack
// is made. A developer's own setting must not reach these tests.
void clearHdTexEnvironment() {
#ifdef _WIN32
    _putenv_s("DQ8_HD_TEXTURES_REGIONS", "");
    _putenv_s("DQ8_HD_TEXTURES_CAPTURE", "");
#else
    unsetenv("DQ8_HD_TEXTURES_REGIONS");
    unsetenv("DQ8_HD_TEXTURES_CAPTURE");
#endif
}

// Writes the 16 x 16 texels of a texture whose page is at `block` (a TBP0).
void writeHdTexelsAt(Harness &harness, uint32_t block, const std::vector<uint32_t> &texels) {
    for (uint32_t y = 0u; y < kHdTexSide; ++y)
        for (uint32_t x = 0u; x < kHdTexSide; ++x)
            harness.gpu->WriteVram(GS_PSM_CT32, block, 1u, x, y, texels[y * kHdTexSide + x]);
}

void writeHdTexels(Harness &harness, const std::vector<uint32_t> &texels) {
    writeHdTexelsAt(harness, kHdTexBlock, texels);
}

// One sprite over the whole 16 x 16 texture at `block`, drawn with its corner at PS2 pixel
// (x0, y0). `linear` picks the sprite's filter.
void submitHdTexSpriteAt(Harness &harness, uint32_t block, bool linear, float x0 = 0.0f, float y0 = 0.0f) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.linearFilter = linear;
    state.context.tex0.tbp0 = block;
    state.context.tex0.tbw = 1u;
    state.context.tex0.psm = GS_PSM_CT32;
    state.context.tex0.tw = 4u;
    state.context.tex0.th = 4u;
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.textureWidth = kHdTexSide;
    state.textureHeight = kHdTexSide;
    const uint32_t neutral = rgba(0x80u, 0x80u, 0x80u, 0x80u);
    GSPrimitiveBatch batch = spriteBatch(state, x0, y0, x0 + static_cast<float>(kHdTexSide),
                                         y0 + static_cast<float>(kHdTexSide), neutral);
    batch.vertices[0].u = 0u;
    batch.vertices[0].v = 0u;
    batch.vertices[1].u = static_cast<uint16_t>(kHdTexSide * 16u);
    batch.vertices[1].v = static_cast<uint16_t>(kHdTexSide * 16u);
    harness.gpu->Submit(batch);
}

// One sprite over the test texture at kHdTexBlock, at the PS2 pixel origin.
void submitHdTexSprite(Harness &harness, bool linear) {
    submitHdTexSpriteAt(harness, kHdTexBlock, linear);
}

// The PS2 texels of `texels` drawn with the option off: the frame the replacement must
// match when it is refused. Leaves the option on again.
PresentationFrame presentHdTexOriginal(Harness &harness, const std::vector<uint32_t> &texels,
                                       bool linear) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdTextures = false;
    harness.gpu->setDisplayOptions(options);
    writeHdTexels(harness, texels);
    submitHdTexSprite(harness, linear);
    PresentationFrame frame = presentFrame(harness);
    options.hdTextures = true;
    harness.gpu->setDisplayOptions(options);
    return frame;
}

// Host pixels (RGB) that the 4x test texture gets wrong against the replacement of `seed`,
// the texture drawn with its host origin at column `hostX0`. The PNG border is one texel, so
// the region's texel (x, y) is PNG (x+S, y+S).
uint32_t hdTexArtMismatchesAt(const PresentationFrame &frame, uint32_t seed, uint32_t hostX0, const char *label) {
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < kHdTexHostSide; ++y)
        for (uint32_t x = 0u; x < kHdTexHostSide; ++x) {
            const uint32_t got = hostPixel(frame, hostX0 + x, y) & 0x00ffffffu;
            const uint32_t want = hdTexArt(seed, x + kHdTexScale, y + kHdTexScale) & 0x00ffffffu;
            if (got != want) {
                if (mismatches == 0u)
                    std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) got %06x want %06x\n",
                                 label, x, y, got, want);
                ++mismatches;
            }
        }
    return mismatches;
}

uint32_t hdTexArtMismatches(const PresentationFrame &frame, uint32_t seed, const char *label) {
    return hdTexArtMismatchesAt(frame, seed, 0u, label);
}

// Host pixels (RGB) of the 4x test texture that differ between two frames.
uint32_t hdTexRgbDiffers(const PresentationFrame &a, const PresentationFrame &b) {
    uint32_t differing = 0u;
    for (uint32_t y = 0u; y < kHdTexHostSide; ++y)
        for (uint32_t x = 0u; x < kHdTexHostSide; ++x)
            if (((hostPixel(a, x, y) ^ hostPixel(b, x, y)) & 0x00ffffffu) != 0u)
                ++differing;
    return differing;
}

// Host pixels (RGB) that stray from one colour by more than one step.
uint32_t hdTexUniformMismatches(const PresentationFrame &frame, uint32_t colour, const char *label) {
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < kHdTexHostSide; ++y)
        for (uint32_t x = 0u; x < kHdTexHostSide; ++x) {
            const uint32_t got = hostPixel(frame, x, y);
            for (uint32_t c = 0u; c < 3u; ++c)
                if (std::labs(static_cast<long>(channel(got, 8u * c)) -
                              static_cast<long>(channel(colour, 8u * c))) > 1) {
                    if (mismatches == 0u)
                        std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) got %06x want %06x\n",
                                     label, x, y, got & 0x00ffffffu, colour & 0x00ffffffu);
                    ++mismatches;
                    break;
                }
        }
    return mismatches;
}

// The 4x texture gets its replacement, texel for texel: one PNG texel per host pixel.
bool hdTexNearestCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("nearest");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture nearest: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture nearest"))
        return false;
    const uint32_t wrong = hdTexArtMismatches(frame, 1u, "hd texture nearest");
    if (wrong != 0u) {
        std::fprintf(stderr, "FAIL: hd texture nearest: %u host pixels are not the replacement's texels\n", wrong);
        return false;
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureDraws == 0u || stats.hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture nearest: %llu draws, %llu uploads (want >=1, 1)\n",
                     static_cast<unsigned long long>(stats.hdTextureDraws),
                     static_cast<unsigned long long>(stats.hdTextureUploads));
        return false;
    }
    return true;
}

// With the option off, the frame is the PS2's, whatever pack is set.
bool hdTexOffCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("off");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture off: the test PNG could not be written\n");
        return false;
    }
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    useHdTexPack(harness, {}, false);
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    const PresentationFrame reference = presentFrame(harness);
    useHdTexPack(harness, folder, false);
    submitHdTexSprite(harness, false);
    const PresentationFrame off = presentFrame(harness);
    if (reportBackendError(harness, "hd texture off"))
        return false;
    if (hdTexRgbDiffers(reference, off) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture off: the frame changed with the option off\n");
        return false;
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureDraws != 0u || stats.hdTextureUploads != 0u) {
        std::fprintf(stderr, "FAIL: hd texture off: %llu draws, %llu uploads (want 0, 0)\n",
                     static_cast<unsigned long long>(stats.hdTextureDraws),
                     static_cast<unsigned long long>(stats.hdTextureUploads));
        return false;
    }
    return true;
}

// Two contents at one address each keep their own art, and each art is uploaded once.
bool hdTexAlternateCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("alternate");
    if (!writeHdTexArt(folder, 1u) || !writeHdTexArt(folder, 2u)) {
        std::fprintf(stderr, "FAIL: hd texture alternate: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    const uint32_t order[] = {1u, 2u, 1u, 2u};
    for (const uint32_t seed : order) {
        writeHdTexels(harness, hdTexContent(seed));
        submitHdTexSprite(harness, false);
        const PresentationFrame frame = presentFrame(harness);
        if (reportBackendError(harness, "hd texture alternate"))
            return false;
        if (hdTexArtMismatches(frame, seed, "hd texture alternate") != 0u) {
            std::fprintf(stderr, "FAIL: hd texture alternate: content %u did not draw its own art\n", seed);
            return false;
        }
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureDraws < 4u || stats.hdTextureUploads != 2u) {
        std::fprintf(stderr, "FAIL: hd texture alternate: %llu draws, %llu uploads (want >=4, 2)\n",
                     static_cast<unsigned long long>(stats.hdTextureDraws),
                     static_cast<unsigned long long>(stats.hdTextureUploads));
        return false;
    }
    return true;
}

// A region whose content changes loses its replacement in the same frame: a draw made
// before the change, in that frame, does not leave the old art on screen.
bool hdTexRevertCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("revert");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture revert: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    const std::vector<uint32_t> plain = hdTexContent(3u);
    const PresentationFrame reference = presentHdTexOriginal(harness, plain, false);
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    writeHdTexels(harness, plain);
    submitHdTexSprite(harness, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture revert"))
        return false;
    if (hdTexRgbDiffers(reference, frame) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture revert: the changed region did not show its PS2 texels\n");
        return false;
    }
    return true;
}

// Draws the test texture with the option on and checks that the frame is the PS2's: the
// replacement was refused, and the refusal is not undone by a later write of the PNG.
bool hdTexOriginalWhenRefused(Harness &harness, const std::filesystem::path &folder, const char *label) {
    const std::vector<uint32_t> texels = hdTexContent(1u);
    useHdTexPack(harness, folder, false);
    const PresentationFrame reference = presentHdTexOriginal(harness, texels, false);
    useHdTexPack(harness, folder, true);
    submitHdTexSprite(harness, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, label))
        return false;
    if (hdTexRgbDiffers(reference, frame) != 0u) {
        std::fprintf(stderr, "FAIL: %s: a refused replacement did not leave the PS2 texels\n", label);
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 0u) {
        std::fprintf(stderr, "FAIL: %s: a refused replacement was uploaded\n", label);
        return false;
    }
    return true;
}

// A missing, corrupt or wrong-size PNG keeps the PS2 texels, and a missing one is not
// looked for again.
bool hdTexBadPngCase(Harness &harness) {
    HdTexRestore restore(harness);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    const uint64_t key = hdTexKey(hdTexContent(1u));

    const std::filesystem::path missing = makeHdTexFolder("missing");
    if (!hdTexOriginalWhenRefused(harness, missing, "hd texture missing"))
        return false;
    if (!writeHdTexArt(missing, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture missing: the test PNG could not be written\n");
        return false;
    }
    if (!hdTexOriginalWhenRefused(harness, missing, "hd texture missing then written"))
        return false;

    const std::filesystem::path corrupt = makeHdTexFolder("corrupt");
    {
        std::ofstream file(dq8::gfx::gsTexturePackPngPath(corrupt, "g", key), std::ios::binary);
        file << "this is not a png file";
    }
    if (!hdTexOriginalWhenRefused(harness, corrupt, "hd texture corrupt"))
        return false;

    const std::filesystem::path wrongSize = makeHdTexFolder("wrong-size");
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(wrongSize, "g", key), kHdTexSide, kHdTexSide,
                       [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture wrong size: the test PNG could not be written\n");
        return false;
    }
    return hdTexOriginalWhenRefused(harness, wrongSize, "hd texture wrong size");
}

// A linear sprite is sampled from the replacement: a uniform replacement gives its colour
// everywhere, the clamped edges included.
bool hdTexLinearCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("linear");
    const uint32_t colour = rgba(10u, 200u, 30u, 0xffu);
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "g", hdTexKey(hdTexContent(1u))),
                       kHdTexPngSide, kHdTexPngSide, [colour](uint32_t, uint32_t) { return colour; })) {
        std::fprintf(stderr, "FAIL: hd texture linear: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, true);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture linear"))
        return false;
    if (hdTexUniformMismatches(frame, colour, "hd texture linear") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture linear: the frame is not the replacement's colour\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture linear: no sprite was drawn from the replacement\n");
        return false;
    }
    return true;
}

// Host pixels (RGB) of the top-left side x side square that are not 127 or 128 to within one
// step.
uint32_t hdTexMidGreyMismatches(const PresentationFrame &frame, uint32_t side, const char *label) {
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < side; ++y)
        for (uint32_t x = 0u; x < side; ++x) {
            const uint32_t got = hostPixel(frame, x, y);
            for (uint32_t c = 0u; c < 3u; ++c) {
                const uint32_t value = channel(got, 8u * c);
                if (value < 126u || value > 129u) {
                    if (mismatches == 0u)
                        std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) got %06x\n", label, x, y,
                                     got & 0x00ffffffu);
                    ++mismatches;
                    break;
                }
            }
        }
    return mismatches;
}

// A checkerboard of HD texels, black and white, drawn at 2x: each host pixel lies on the
// corner of four HD texels, and the bilinear filter averages them to 127 or 128. A point
// sample would show black or white.
bool hdTexDownscaleCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("downscale");
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "g", hdTexKey(hdTexContent(1u))),
                       kHdTexPngSide, kHdTexPngSide, [](uint32_t x, uint32_t y) {
                           return ((x + y) & 1u) == 0u ? rgba(0u, 0u, 0u, 0xffu) : rgba(0xffu, 0xffu, 0xffu, 0xffu);
                       })) {
        std::fprintf(stderr, "FAIL: hd texture downscale: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(2u);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture downscale"))
        return false;
    if (hdTexMidGreyMismatches(frame, kHdTexSide * 2u, "hd texture downscale") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture downscale: the 2x frame is not the average of the replacement's texels\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture downscale: no sprite was drawn from the replacement\n");
        return false;
    }
    return true;
}

// The decode reservation is the size the PNG decodes to, read from its header. With 30000
// bytes of budget, the region's 4x PNG (72 x 72 x 4 = 20736 bytes) is decoded and drawn,
// and the 8x PNG (144 x 144 x 4 = 82944 bytes) is refused, so the PS2 texels stay.
bool hdTexDecodeReservationCase(Harness &harness) {
    HdTexRestore restore(harness);
    harness.gpu->setHdTextureLimitsForTests(30000u, dq8::gfx::kHdTexturePackUploadBytesPerFrame,
                                            dq8::gfx::kHdTexturePackCacheBytes);
    const std::filesystem::path folder = makeHdTexFolder("reservation");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture reservation: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture reservation"))
        return false;
    if (hdTexArtMismatches(frame, 1u, "hd texture reservation") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture reservation: the 4x PNG was not drawn within the budget\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture reservation: %llu uploads (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    const std::filesystem::path large = makeHdTexFolder("reservation-8x");
    constexpr uint32_t kLargeSide = (kHdTexSide + 2u) * 8u;
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(large, "g", hdTexKey(hdTexContent(1u))),
                       kLargeSide, kLargeSide, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture reservation: the 8x test PNG could not be written\n");
        return false;
    }
    harness.begin();
    return hdTexOriginalWhenRefused(harness, large, "hd texture reservation 8x");
}

// Files directly in `dir`, or none when it does not exist.
uint32_t fileCount(const std::filesystem::path &dir) {
    uint32_t files = 0u;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
        return 0u;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
        if (entry.is_regular_file(ec))
            ++files;
    return files;
}

// A region with a texel above alpha 0x80 is not captured: nothing is written for it and the
// capture count stays at zero. The next region, with ordinary alpha, is captured as usual.
bool hdTexCaptureHighAlphaCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("capture-alpha");
    const std::filesystem::path captures = folder / "captures";
    std::error_code ec;
    std::filesystem::create_directories(captures, ec);
    std::vector<uint32_t> high = hdTexContent(1u);
    high[5] = (high[5] & 0x00ffffffu) | 0xff000000u;
    useHdTexPack(harness, folder, false);
    harness.gpu->setHdTextureCaptureFolder(captures.string());
    harness.begin();
    writeHdTexels(harness, high);
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture capture alpha"))
        return false;
    if (fileCount(captures / "g") != 0u || harness.gpu->stats().hdTextureCaptures != 0u) {
        std::fprintf(stderr, "FAIL: hd texture capture alpha: a region above alpha 0x80 was written (%u files, %llu captures)\n",
                     fileCount(captures / "g"),
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureCaptures));
        return false;
    }

    const std::vector<uint32_t> plain = hdTexContent(2u);
    writeHdTexels(harness, plain);
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture capture alpha after refusal"))
        return false;
    const std::filesystem::path written =
        captures / "g" / (dq8::gfx::gsTexturePackKeyName(hdTexKey(plain)) + "_16x16.png");
    if (!std::filesystem::exists(written, ec) || harness.gpu->stats().hdTextureCaptures != 1u) {
        std::fprintf(stderr, "FAIL: hd texture capture alpha: the ordinary region after the refusal was not captured\n");
        return false;
    }
    return true;
}

// Capture: a declared region drawn once is written once, as <group>/<key>_16x16.png.
bool hdTexCaptureCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("capture");
    const std::filesystem::path captures = folder / "captures";
    std::error_code ec;
    std::filesystem::create_directories(captures, ec);
    const std::vector<uint32_t> texels = hdTexContent(1u);
    useHdTexPack(harness, folder, false);
    // At 1x, the replay's default scale: the capture must not depend on a 2x draw.
    harness.gpu->setHdTextureCaptureFolder(captures.string());
    harness.begin();
    writeHdTexels(harness, texels);
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture capture"))
        return false;
    const std::filesystem::path written =
        captures / "g" / (dq8::gfx::gsTexturePackKeyName(hdTexKey(texels)) + "_16x16.png");
    uint32_t files = 0u;
    for (const auto &entry : std::filesystem::directory_iterator(captures / "g", ec))
        if (entry.is_regular_file(ec))
            ++files;
    if (!std::filesystem::exists(written, ec) || files != 1u) {
        std::fprintf(stderr, "FAIL: hd texture capture: expected %s alone, found %u files\n",
                     written.string().c_str(), files);
        return false;
    }
    if (harness.gpu->stats().hdTextureCaptures != 1u) {
        std::fprintf(stderr, "FAIL: hd texture capture: %llu captures (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureCaptures));
        return false;
    }
    return true;
}

// A fresh pack folder with no regioes.txt, so the built-in regions apply.
std::filesystem::path makeHdTexFolderBare(const char *name) {
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / "dq8_hd_texpack_raster" / name;
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder, ec);
    return folder;
}

// The built-in regions (no regioes.txt in the folder) declare `icones`: a 256 x 256 texture cut
// into 32 x 32 linear cells. The cases read its cell at (0, 0), drawn at 2x from page 400.
// `paineis` declares that cell too, for the window tiles.
constexpr uint32_t kHdBuiltinBlock = 400u << 5u;
constexpr uint32_t kHdBuiltinTexSide = 256u;
constexpr uint32_t kHdBuiltinCell = 32u;
constexpr uint32_t kHdBuiltinScale = 2u;
constexpr uint32_t kHdBuiltinPngSide = (kHdBuiltinCell + 2u) * kHdBuiltinScale;

// The PS2 texels of the cell: CT32, alpha on the GS scale (0x80 is opaque).
std::vector<uint32_t> hdBuiltinContent() {
    std::vector<uint32_t> texels(kHdBuiltinCell * kHdBuiltinCell);
    for (uint32_t y = 0u; y < kHdBuiltinCell; ++y)
        for (uint32_t x = 0u; x < kHdBuiltinCell; ++x)
            texels[y * kHdBuiltinCell + x] = rgba(static_cast<uint8_t>(20u + x * 5u),
                                                  static_cast<uint8_t>(40u + y * 6u),
                                                  static_cast<uint8_t>(180u - x - y), 0x80u);
    return texels;
}

// The region key of the cell, as the backend computes it.
uint64_t hdBuiltinKey(const std::vector<uint32_t> &texels) {
    std::vector<uint8_t> bytes(texels.size() * 4u);
    std::memcpy(bytes.data(), texels.data(), bytes.size());
    return dq8::gfx::gsTexturePackRegionKey(bytes.data(), kHdBuiltinCell, kHdBuiltinCell);
}

// Writes the cell's texels at the texture's origin. A 256 wide texture is four 64-texel rows.
void writeHdBuiltinTexels(Harness &harness, const std::vector<uint32_t> &texels) {
    for (uint32_t y = 0u; y < kHdBuiltinCell; ++y)
        for (uint32_t x = 0u; x < kHdBuiltinCell; ++x)
            harness.gpu->WriteVram(GS_PSM_CT32, kHdBuiltinBlock, kHdBuiltinTexSide / 64u, x, y,
                                   texels[y * kHdBuiltinCell + x]);
}

// One linear sprite over the cell, from PS2 pixel (0, 0) to (32, 32): 64 x 64 host pixels at 2x.
void submitHdBuiltinSprite(Harness &harness) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.linearFilter = true;
    state.context.tex0.tbp0 = kHdBuiltinBlock;
    state.context.tex0.tbw = kHdBuiltinTexSide / 64u;
    state.context.tex0.psm = GS_PSM_CT32;
    state.context.tex0.tw = 8u;  // log2(256)
    state.context.tex0.th = 8u;
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.textureWidth = kHdBuiltinTexSide;
    state.textureHeight = kHdBuiltinTexSide;
    const uint32_t neutral = rgba(0x80u, 0x80u, 0x80u, 0x80u);
    GSPrimitiveBatch batch = spriteBatch(state, 0.0f, 0.0f, static_cast<float>(kHdBuiltinCell),
                                         static_cast<float>(kHdBuiltinCell), neutral);
    batch.vertices[0].u = 0u;
    batch.vertices[0].v = 0u;
    batch.vertices[1].u = static_cast<uint16_t>(kHdBuiltinCell * 16u);
    batch.vertices[1].v = static_cast<uint16_t>(kHdBuiltinCell * 16u);
    harness.gpu->Submit(batch);
}

// A folder with no regioes.txt declares the built-in regions. With the option off and a capture
// folder set, the cell's texels are written under their key, once in each group that declares the
// cell; with the option on, the PNG under the same key replaces the PS2 texels.
bool hdTexBuiltinRegionsCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolderBare("builtin");
    const std::filesystem::path captures = folder / "_captura";
    const std::vector<uint32_t> texels = hdBuiltinContent();
    const uint64_t key = hdBuiltinKey(texels);

    useHdTexPack(harness, folder, false);
    harness.gpu->setHdTextureCaptureFolder(captures.string());
    harness.gpu->setResolutionScale(kHdBuiltinScale);
    harness.begin();
    writeHdBuiltinTexels(harness, texels);
    submitHdBuiltinSprite(harness);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture builtin capture"))
        return false;
    std::error_code ec;
    const std::string captureName = dq8::gfx::gsTexturePackKeyName(key) + "_32x32.png";
    for (const char *group : {"icones", "paineis"}) {
        const std::filesystem::path written = captures / group / captureName;
        if (!std::filesystem::exists(written, ec)) {
            std::fprintf(stderr, "FAIL: hd texture builtin: no capture at %s\n",
                         written.string().c_str());
            return false;
        }
    }
    if (harness.gpu->stats().hdTextureCaptures != 2u) {
        std::fprintf(stderr, "FAIL: hd texture builtin: %llu captures (want 2)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureCaptures));
        return false;
    }

    // The replacement under the same key, in the folder that has no regioes.txt.
    const uint32_t art = rgba(0x34u, 0xabu, 0x12u, 0xffu);
    std::filesystem::create_directories(folder / "icones", ec);
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "icones", key), kHdBuiltinPngSide,
                       kHdBuiltinPngSide, [art](uint32_t, uint32_t) { return art; })) {
        std::fprintf(stderr, "FAIL: hd texture builtin: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdBuiltinScale);
    harness.begin();
    writeHdBuiltinTexels(harness, texels);
    submitHdBuiltinSprite(harness);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture builtin"))
        return false;
    if (hdTexUniformMismatches(frame, art, "hd texture builtin") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture builtin: the cell was not drawn from its replacement\n");
        return false;
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureDraws == 0u || stats.hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture builtin: %llu draws, %llu uploads (want >=1, 1)\n",
                     static_cast<unsigned long long>(stats.hdTextureDraws),
                     static_cast<unsigned long long>(stats.hdTextureUploads));
        return false;
    }
    return true;
}

// A regions file that is there but refused draws the PS2 texels. Once it is fixed, the option
// off and on again loads it: the replacement is drawn, with no restart.
bool hdTexReloadCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("reload");
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 2\n" << "g 16 16 0 0 16 16 16 16 linear\n";
    }
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture reload: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture reload refused"))
        return false;
    if (harness.gpu->stats().hdTextureDraws != 0u) {
        std::fprintf(stderr, "FAIL: hd texture reload: a refused regions file drew a replacement\n");
        return false;
    }

    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "g 16 16 0 0 16 16 16 16 linear\n";
    }
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdTextures = false;
    harness.gpu->setDisplayOptions(options);
    options.hdTextures = true;
    harness.gpu->setDisplayOptions(options);
    submitHdTexSprite(harness, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture reload"))
        return false;
    if (hdTexArtMismatches(frame, 1u, "hd texture reload") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture reload: turning the option on again did not load the fixed regions file\n");
        return false;
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureDraws == 0u || stats.hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture reload: %llu draws, %llu uploads (want >=1, 1)\n",
                     static_cast<unsigned long long>(stats.hdTextureDraws),
                     static_cast<unsigned long long>(stats.hdTextureUploads));
        return false;
    }
    return true;
}

// The page after the test texture's own: where a second 16 x 16 texture sits.
constexpr uint32_t kHdTexOtherBlock = kHdTexBlock + 32u;

// Writes regioes.txt of a pack folder: `text` as it is.
void writeHdTexRegions(const std::filesystem::path &folder, const char *text) {
    std::ofstream regions(folder / "regioes.txt", std::ios::binary);
    regions << text;
}

// Host pixels (RGB) of the 4x test texture at column `hostX0` that differ between two frames.
uint32_t hdTexRgbDiffersAt(const PresentationFrame &a, const PresentationFrame &b, uint32_t hostX0) {
    uint32_t differing = 0u;
    for (uint32_t y = 0u; y < kHdTexHostSide; ++y)
        for (uint32_t x = 0u; x < kHdTexHostSide; ++x)
            if (((hostPixel(a, hostX0 + x, y) ^ hostPixel(b, hostX0 + x, y)) & 0x00ffffffu) != 0u)
                ++differing;
    return differing;
}

// Two 16 x 16 textures, at host columns 0 (block kHdTexBlock) and 64 (kHdTexOtherBlock). The
// content at the first address keeps its PNG from the start. The second address takes three
// contents in turn: the third has its PNG from the start, the second's PNG is written later.
// Without a refresh the late PNG keeps its region on the PS2 texels, and the refresh draws it.
// The first content is on the GPU before the refresh and is not uploaded again: the upload
// count goes from 2 to 3 and nothing is evicted. A pack made anew would upload it again (2).
bool hdTexRefreshCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("refresh");
    if (!writeHdTexArt(folder, 1u) || !writeHdTexArt(folder, 3u)) {
        std::fprintf(stderr, "FAIL: hd texture refresh: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    const std::vector<uint32_t> first = hdTexContent(1u);
    const std::vector<uint32_t> second = hdTexContent(2u);
    const std::vector<uint32_t> third = hdTexContent(3u);
    writeHdTexelsAt(harness, kHdTexBlock, first);
    writeHdTexelsAt(harness, kHdTexOtherBlock, second);
    const auto submitBoth = [&harness] {
        submitHdTexSpriteAt(harness, kHdTexBlock, false, 0.0f, 0.0f);
        submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    };
    // The PS2 texels of both regions, with the option off.
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdTextures = false;
    harness.gpu->setDisplayOptions(options);
    submitBoth();
    const PresentationFrame reference = presentFrame(harness);
    options.hdTextures = true;
    harness.gpu->setDisplayOptions(options);

    // The first content draws its PNG; the second has none, so it keeps the PS2 texels.
    submitBoth();
    const PresentationFrame one = presentFrame(harness);
    if (reportBackendError(harness, "hd texture refresh first"))
        return false;
    if (hdTexArtMismatchesAt(one, 1u, 0u, "hd texture refresh first") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: the first content was not drawn from its replacement\n");
        return false;
    }
    if (hdTexRgbDiffersAt(reference, one, kHdTexHostSide) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: a content without a PNG did not keep the PS2 texels\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: %llu uploads in the first frame (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    // The third content, with its PNG: it is uploaded, and the first stays on the GPU.
    writeHdTexelsAt(harness, kHdTexOtherBlock, third);
    submitBoth();
    const PresentationFrame two = presentFrame(harness);
    if (reportBackendError(harness, "hd texture refresh third"))
        return false;
    if (hdTexArtMismatchesAt(two, 1u, 0u, "hd texture refresh third") != 0u ||
        hdTexArtMismatchesAt(two, 3u, kHdTexHostSide, "hd texture refresh third") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: the third content was not drawn from its replacement\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 2u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: %llu uploads after the third content (want 2)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    // The second content again; its PNG appears now. Without a refresh it is not looked at again.
    writeHdTexelsAt(harness, kHdTexOtherBlock, second);
    if (!writeHdTexArt(folder, 2u)) {
        std::fprintf(stderr, "FAIL: hd texture refresh: the late test PNG could not be written\n");
        return false;
    }
    submitBoth();
    const PresentationFrame waiting = presentFrame(harness);
    if (reportBackendError(harness, "hd texture refresh waiting"))
        return false;
    if (hdTexArtMismatchesAt(waiting, 1u, 0u, "hd texture refresh waiting") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: the first content was lost without a refresh\n");
        return false;
    }
    if (hdTexRgbDiffersAt(reference, waiting, kHdTexHostSide) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: a PNG that appeared was drawn without a refresh\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 2u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: %llu uploads without a refresh (want 2)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    // The refresh is taken as the next frame starts. A sprite's replacement is chosen when the
    // sprite is submitted, so the sprites submitted before that frame keep their choice; the
    // frame after it draws the late PNG, and the first content is kept.
    harness.gpu->requestHdTexturePackRefresh();
    submitBoth();
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture refresh taken"))
        return false;
    submitBoth();
    const PresentationFrame refreshed = presentFrame(harness);
    if (reportBackendError(harness, "hd texture refresh"))
        return false;
    if (hdTexArtMismatchesAt(refreshed, 1u, 0u, "hd texture refresh kept") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: the content on the GPU was not kept\n");
        return false;
    }
    if (hdTexArtMismatchesAt(refreshed, 2u, kHdTexHostSide, "hd texture refresh late") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: the refresh did not draw the PNG that appeared\n");
        return false;
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureUploads != 3u || stats.hdTextureEvictions != 0u) {
        std::fprintf(stderr, "FAIL: hd texture refresh: %llu uploads, %llu evictions (want 3, 0)\n",
                     static_cast<unsigned long long>(stats.hdTextureUploads),
                     static_cast<unsigned long long>(stats.hdTextureEvictions));
        return false;
    }
    return true;
}

// A regions file that changed, or was refused, is read again by a refresh: the pack is made
// anew with its index. The PNG is there from the start, so only the index decides whether the
// texture has a region. A sprite submitted before the refresh is taken keeps the replacement it
// was given, so the new index shows from the frame after.
bool hdTexRegionsChangedCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("regions-changed");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture regions changed: the test PNG could not be written\n");
        return false;
    }
    writeHdTexRegions(folder, "version 2\ng 16 16 0 0 16 16 16 16 linear\n");
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    const std::vector<uint32_t> texels = hdTexContent(1u);
    const PresentationFrame reference = presentHdTexOriginal(harness, texels, false);
    writeHdTexels(harness, texels);

    // A refused regions file draws the PS2 texels.
    submitHdTexSprite(harness, false);
    const PresentationFrame refused = presentFrame(harness);
    if (reportBackendError(harness, "hd texture regions refused"))
        return false;
    if (hdTexRgbDiffers(reference, refused) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture regions changed: a refused regions file drew a replacement\n");
        return false;
    }

    // A valid file that declares no region for this 16 x 16 texture: still the PS2 texels.
    writeHdTexRegions(folder, "version 1\ng 32 32 0 0 32 32 16 16 linear\n");
    harness.gpu->requestHdTexturePackRefresh();
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture regions other refresh"))
        return false;
    submitHdTexSprite(harness, false);
    const PresentationFrame other = presentFrame(harness);
    if (reportBackendError(harness, "hd texture regions other"))
        return false;
    if (hdTexRgbDiffers(reference, other) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture regions changed: a file with no region for the texture drew a replacement\n");
        return false;
    }

    // The file declares the texture's region. The pack with the 32 x 32 index exists now, so the
    // refresh drops it: the sprite submitted before the refresh is taken keeps its PS2 texels,
    // and the sprite after it reads the new index.
    writeHdTexRegions(folder, "version 1\ng 16 16 0 0 16 16 16 16 linear\n");
    harness.gpu->requestHdTexturePackRefresh();
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture regions changed"))
        return false;
    submitHdTexSprite(harness, false);
    const PresentationFrame declared = presentFrame(harness);
    if (reportBackendError(harness, "hd texture regions changed next"))
        return false;
    if (hdTexArtMismatches(declared, 1u, "hd texture regions changed") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture regions changed: the refresh did not read the changed regions file\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture regions changed: no sprite was drawn from the replacement\n");
        return false;
    }
    return true;
}

// A PNG replaced on disk is not drawn by a refresh: the texture on the GPU is kept and nothing is
// uploaded. A reload drops the pack, so the replaced PNG is read and uploaded again. The sprite
// submitted before the reload is taken keeps the replacement it was given.
bool hdTexFullReloadCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("full-reload");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture full reload: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    const PresentationFrame first = presentFrame(harness);
    if (reportBackendError(harness, "hd texture full reload first"))
        return false;
    if (hdTexArtMismatches(first, 1u, "hd texture full reload first") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture full reload: the first content was not drawn from its replacement\n");
        return false;
    }

    // The PNG of the same content is replaced on disk with the art of seed 3.
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "g", hdTexKey(hdTexContent(1u))),
                       kHdTexPngSide, kHdTexPngSide,
                       [](uint32_t x, uint32_t y) { return hdTexArt(3u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture full reload: the replaced test PNG could not be written\n");
        return false;
    }

    // A refresh keeps the texture on the GPU: the replaced PNG is not read, and nothing is uploaded.
    harness.gpu->requestHdTexturePackRefresh();
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture full reload refresh taken"))
        return false;
    submitHdTexSprite(harness, false);
    const PresentationFrame refreshed = presentFrame(harness);
    if (reportBackendError(harness, "hd texture full reload refresh"))
        return false;
    if (hdTexArtMismatches(refreshed, 1u, "hd texture full reload refresh") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture full reload: a refresh drew the replaced PNG or lost the texture on the GPU\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture full reload: %llu uploads after a refresh (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    // The reload is taken as the next frame starts. The sprite submitted before that frame keeps
    // the art it was given; the frame after it draws the replaced PNG, uploaded again.
    harness.gpu->requestHdTexturePackReload();
    submitHdTexSprite(harness, false);
    const PresentationFrame taken = presentFrame(harness);
    if (reportBackendError(harness, "hd texture full reload taken"))
        return false;
    if (hdTexArtMismatches(taken, 1u, "hd texture full reload taken") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture full reload: the sprite submitted before the reload lost its replacement\n");
        return false;
    }
    submitHdTexSprite(harness, false);
    const PresentationFrame reloaded = presentFrame(harness);
    if (reportBackendError(harness, "hd texture full reload"))
        return false;
    if (hdTexArtMismatches(reloaded, 3u, "hd texture full reload") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture full reload: the reload did not read the replaced PNG\n");
        return false;
    }
    // The upload count belongs to the pack, and the reload made a new one: it uploads the replaced
    // PNG once, and nothing else.
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture full reload: %llu uploads by the reloaded pack (want 1)\n",
                     static_cast<unsigned long long>(stats.hdTextureUploads));
        return false;
    }
    return true;
}

// The RGBA8 texels of a 16 x 16 cell of the atlas model, as the palette expands them.
std::vector<uint8_t> atlasCellRgba(const AtlasModel &model, uint32_t x0, uint32_t y0) {
    std::vector<uint8_t> rgba(kHdTexSide * kHdTexSide * 4u);
    for (uint32_t y = 0u; y < kHdTexSide; ++y)
        for (uint32_t x = 0u; x < kHdTexSide; ++x) {
            const uint32_t texel = atlasPaletteAt(model[(y0 + y) * kAtlasSize + x0 + x]);
            std::memcpy(rgba.data() + (y * kHdTexSide + x) * 4u, &texel, 4u);
        }
    return rgba;
}

// The atlas cell at (x0, y0), 16 x 16 texels, drawn over the frame's top-left corner with
// the pack on or off. The frame is 4x: the cell fills 64 x 64 host pixels.
PresentationFrame presentAtlasCell(Harness &harness, uint32_t x0, uint32_t y0, bool hdOn) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdTextures = hdOn;
    harness.gpu->setDisplayOptions(options);
    GSPrimitiveBatch batch = spriteBatch(atlasState(), 0.0f, 0.0f, static_cast<float>(kHdTexSide),
                                         static_cast<float>(kHdTexSide),
                                         rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.vertices[0].u = static_cast<uint16_t>(x0 * 16u);
    batch.vertices[0].v = static_cast<uint16_t>(y0 * 16u);
    batch.vertices[1].u = static_cast<uint16_t>((x0 + kHdTexSide) * 16u);
    batch.vertices[1].v = static_cast<uint16_t>((y0 + kHdTexSide) * 16u);
    harness.gpu->Submit(batch);
    return presentFrame(harness);
}

// The HD texture pack over the button atlas. The pack declares two cells: one over the
// circle icon (y 16..32 overlaps the icon's y 20..42) and one far from every icon. Over the
// icon with Xbox art the replacement would cover the icon, so the sprite keeps the PS2
// texels and its frame is the one with the pack off. The far cell, and the icon cell with
// the PS2 art (Original), show the replacement.
bool buttonIconsHdTexPackCase(Harness &harness) {
    HdTexRestore restore(harness);
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    IconCaseGuard guard{harness};
    harness.gpu->setButtonIconsAnyAtlasForTests(true);
    seedAtlasPalette(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedAtlasTexels(harness, model, 0u);

    constexpr uint32_t kIconX = 0u;
    constexpr uint32_t kIconY = 16u;
    constexpr uint32_t kFarX = 128u;
    constexpr uint32_t kFarY = 128u;
    constexpr uint32_t kIconSeed = 3u;
    constexpr uint32_t kFarSeed = 4u;
    const std::filesystem::path folder = makeHdTexFolder("button-atlas");
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "g 256 256 0 16 16 16 16 16 nearest\n"
                << "g 256 256 128 128 16 16 16 16 nearest\n";
    }
    const uint64_t iconKey = dq8::gfx::gsTexturePackRegionKey(
        atlasCellRgba(model, kIconX, kIconY).data(), kHdTexSide, kHdTexSide);
    const uint64_t farKey = dq8::gfx::gsTexturePackRegionKey(
        atlasCellRgba(model, kFarX, kFarY).data(), kHdTexSide, kHdTexSide);
    const auto writeArt = [&folder](uint64_t key, uint32_t seed) {
        return writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "g", key), kHdTexPngSide,
                             kHdTexPngSide, [seed](uint32_t x, uint32_t y) { return hdTexArt(seed, x, y); });
    };
    if (!writeArt(iconKey, kIconSeed) || !writeArt(farKey, kFarSeed)) {
        std::fprintf(stderr, "FAIL: button icons hd texture: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);

    // Xbox over the icon cell: the frame is the PS2 texels with the icon, as with the pack off.
    applyIconStyle(harness, GsButtonIcons::Xbox);
    const PresentationFrame plain = presentAtlasCell(harness, kIconX, kIconY, false);
    const uint64_t drawsBeforeIcon = harness.gpu->stats().hdTextureDraws;
    const PresentationFrame overIcon = presentAtlasCell(harness, kIconX, kIconY, true);
    if (reportBackendError(harness, "button icons hd texture over icon"))
        return false;
    if (hdTexRgbDiffers(plain, overIcon) != 0u) {
        std::fprintf(stderr, "FAIL: button icons hd texture: the replacement covered an Xbox icon\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws != drawsBeforeIcon) {
        std::fprintf(stderr, "FAIL: button icons hd texture: the icon cell was drawn from the replacement\n");
        return false;
    }

    // Xbox over the far cell: no icon there, so the replacement shows.
    const PresentationFrame far = presentAtlasCell(harness, kFarX, kFarY, true);
    if (reportBackendError(harness, "button icons hd texture far cell"))
        return false;
    if (hdTexArtMismatches(far, kFarSeed, "button icons hd texture far cell") != 0u) {
        std::fprintf(stderr, "FAIL: button icons hd texture: the far cell did not show its replacement\n");
        return false;
    }

    // The PS2 art (Original): the icon cell has no icon, so its replacement shows.
    applyIconStyle(harness, GsButtonIcons::Original);
    const PresentationFrame original = presentAtlasCell(harness, kIconX, kIconY, true);
    if (reportBackendError(harness, "button icons hd texture original"))
        return false;
    if (hdTexArtMismatches(original, kIconSeed, "button icons hd texture original") != 0u) {
        std::fprintf(stderr, "FAIL: button icons hd texture: the Original icon cell did not show its replacement\n");
        return false;
    }
    return true;
}

// HD button icons (sdlgpu_hdicons.h): a sprite over an icon slot, with the HD interface art on,
// is drawn from the slot's HD icon. The slot is the circle, the first face cell of either style.
constexpr uint32_t kIconSlotX = 0u;
constexpr uint32_t kIconSlotY = 20u;
constexpr uint32_t kIconSlotSize = 22u;

// One slot of the button atlas, drawn 1:1 from its own texels, with the HD interface art on or
// off. The slot is w x h native texels at (x0, y0), and the frame is at the resolution scale.
PresentationFrame presentIconSlot(Harness &harness, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
                                  bool hdOn) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.hdTextures = hdOn;
    harness.gpu->setDisplayOptions(options);
    GSPrimitiveBatch batch = spriteBatch(atlasState(), 0.0f, 0.0f, static_cast<float>(w),
                                         static_cast<float>(h), rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.vertices[0].u = static_cast<uint16_t>(x0 * 16u);
    batch.vertices[0].v = static_cast<uint16_t>(y0 * 16u);
    batch.vertices[1].u = static_cast<uint16_t>((x0 + w) * 16u);
    batch.vertices[1].v = static_cast<uint16_t>((y0 + h) * 16u);
    harness.gpu->Submit(batch);
    return presentFrame(harness);
}

// Host pixels (RGB) of the slot's frame that differ from the HD icon at its scale. The slot's
// host pixel (x, y) is the icon's HD texel (x + S, y + S): the image starts one native texel
// before the slot, so the border is S host pixels wide.
uint32_t hdIconMismatches(const PresentationFrame &frame, const dq8::gfx::GsButtonIconHd &icon,
                          const char *label) {
    const uint32_t s = icon.scale;
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < icon.height * s; ++y)
        for (uint32_t x = 0u; x < icon.width * s; ++x) {
            const size_t texel = (static_cast<size_t>(y + s) * icon.imageWidth + (x + s)) * 4u;
            const uint32_t want =
                rgba(icon.rgba[texel], icon.rgba[texel + 1u], icon.rgba[texel + 2u], 0u) & 0x00ffffffu;
            const uint32_t got = hostPixel(frame, x, y) & 0x00ffffffu;
            if (got != want) {
                if (mismatches == 0u)
                    std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) got %06x want %06x\n",
                                 label, x, y, got, want);
                ++mismatches;
            }
        }
    return mismatches;
}

// Host pixels (RGB) of the slot's frame at `scale` that differ from the PS2 cell of `style`,
// nearest: host (x, y) shows atlas texel (x0 + x / scale, y0 + y / scale), with the icon texel
// where the style draws one over it.
uint32_t ps2SlotMismatches(const PresentationFrame &frame, const AtlasModel &model, GsButtonIcons style,
                           uint32_t scale, const char *label) {
    const std::vector<GsButtonIcon> icons = dq8::gfx::gsButtonIcons(style);
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < kIconSlotSize * scale; ++y)
        for (uint32_t x = 0u; x < kIconSlotSize * scale; ++x) {
            const uint32_t got = hostPixel(frame, x, y) & 0x00ffffffu;
            const uint32_t want = expectedAtlasRgb(model, icons, kIconSlotX + x / scale,
                                                   kIconSlotY + y / scale) & 0x00ffffffu;
            if (got != want) {
                if (mismatches == 0u)
                    std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) at %ux got %06x want %06x\n",
                                 label, x, y, scale, got, want);
                ++mismatches;
            }
        }
    return mismatches;
}

// Seeds the button atlas with the PS2 art (Original) and the test hook on, as the icon cases do.
void seedIconCaseAtlas(Harness &harness, AtlasModel &model) {
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    harness.gpu->setButtonIconsAnyAtlasForTests(true);
    seedAtlasPalette(harness);
    seedAtlasTexels(harness, model, 0u);
}

// The circle of `style` at 2x and at 4x, with the HD interface art on: the frame is the HD icon's
// texels, drawn twice per scale from the set made once. With it off, the same slot is the PS2 cell.
bool buttonIconsHdStyleCase(Harness &harness, GsButtonIcons style, const char *label) {
    HdTexRestore restore(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedIconCaseAtlas(harness, model);
    IconCaseGuard guard{harness};
    applyIconStyle(harness, style);
    for (const uint32_t scale : {2u, kSmoothScale}) {
        harness.gpu->setResolutionScale(scale);
        const uint64_t drawsBefore = harness.gpu->stats().hdIconDraws;
        const PresentationFrame plain =
            presentIconSlot(harness, kIconSlotX, kIconSlotY, kIconSlotSize, kIconSlotSize, false);
        const PresentationFrame on =
            presentIconSlot(harness, kIconSlotX, kIconSlotY, kIconSlotSize, kIconSlotSize, true);
        const PresentationFrame again =
            presentIconSlot(harness, kIconSlotX, kIconSlotY, kIconSlotSize, kIconSlotSize, true);
        if (reportBackendError(harness, label))
            return false;
        const uint64_t draws = harness.gpu->stats().hdIconDraws - drawsBefore;
        if (draws != 2u) {
            std::fprintf(stderr, "FAIL: %s: %llu HD icon draws at %ux, want 2 (the option on, twice)\n", label,
                         static_cast<unsigned long long>(draws), scale);
            return false;
        }
        const std::vector<dq8::gfx::GsButtonIconHd> icons = dq8::gfx::gsButtonIconsHd(style, scale);
        if (icons.empty()) {
            std::fprintf(stderr, "FAIL: %s: no HD icons at %ux\n", label, scale);
            return false;
        }
        if (hdIconMismatches(on, icons[0], label) != 0u || hdIconMismatches(again, icons[0], label) != 0u) {
            std::fprintf(stderr, "FAIL: %s: the frame is not the HD icon at %ux\n", label, scale);
            return false;
        }
        if (countDiffering(on, plain) == 0u) {
            std::fprintf(stderr, "FAIL: %s: the HD icon did not change the PS2 cell at %ux\n", label, scale);
            return false;
        }
    }
    return true;
}

bool buttonIconsHdXboxCase(Harness &harness) {
    return buttonIconsHdStyleCase(harness, GsButtonIcons::Xbox, "button icons hd xbox");
}

bool buttonIconsHdNintendoCase(Harness &harness) {
    return buttonIconsHdStyleCase(harness, GsButtonIcons::Nintendo, "button icons hd nintendo");
}

// The option off draws the PS2 cell at any scale, and the option on at 1x draws it too: a
// replacement needs 2x or more. No HD icon is drawn in either.
bool buttonIconsHdOffCase(Harness &harness) {
    HdTexRestore restore(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedIconCaseAtlas(harness, model);
    IconCaseGuard guard{harness};
    applyIconStyle(harness, GsButtonIcons::Xbox);
    for (const uint32_t scale : {1u, kSmoothScale}) {
        harness.gpu->setResolutionScale(scale);
        const PresentationFrame off =
            presentIconSlot(harness, kIconSlotX, kIconSlotY, kIconSlotSize, kIconSlotSize, false);
        if (reportBackendError(harness, "button icons hd off"))
            return false;
        if (ps2SlotMismatches(off, model, GsButtonIcons::Xbox, scale, "button icons hd off") != 0u)
            return false;
    }
    harness.gpu->setResolutionScale(1u);
    const PresentationFrame oneX =
        presentIconSlot(harness, kIconSlotX, kIconSlotY, kIconSlotSize, kIconSlotSize, true);
    if (reportBackendError(harness, "button icons hd 1x"))
        return false;
    if (ps2SlotMismatches(oneX, model, GsButtonIcons::Xbox, 1u, "button icons hd 1x") != 0u)
        return false;
    if (harness.gpu->stats().hdIconDraws != 0u) {
        std::fprintf(stderr, "FAIL: button icons hd off: %llu HD icon draws, want 0\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdIconDraws));
        return false;
    }
    return true;
}

// Xbox with the HD icon drawn, then the PS2 art again: the cell is the PS2 art and no HD icon
// is drawn after the change.
bool buttonIconsHdRevertCase(Harness &harness) {
    HdTexRestore restore(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedIconCaseAtlas(harness, model);
    IconCaseGuard guard{harness};
    harness.gpu->setResolutionScale(kSmoothScale);
    applyIconStyle(harness, GsButtonIcons::Xbox);
    (void)presentIconSlot(harness, kIconSlotX, kIconSlotY, kIconSlotSize, kIconSlotSize, true);
    if (reportBackendError(harness, "button icons hd revert xbox"))
        return false;
    const uint64_t drawsAsXbox = harness.gpu->stats().hdIconDraws;
    if (drawsAsXbox != 1u) {
        std::fprintf(stderr, "FAIL: button icons hd revert: %llu HD icon draws as Xbox, want 1\n",
                     static_cast<unsigned long long>(drawsAsXbox));
        return false;
    }
    applyIconStyle(harness, GsButtonIcons::Original);
    const PresentationFrame original =
        presentIconSlot(harness, kIconSlotX, kIconSlotY, kIconSlotSize, kIconSlotSize, true);
    if (reportBackendError(harness, "button icons hd revert original"))
        return false;
    if (harness.gpu->stats().hdIconDraws != drawsAsXbox) {
        std::fprintf(stderr, "FAIL: button icons hd revert: an HD icon was drawn after the PS2 art was asked for\n");
        return false;
    }
    return ps2SlotMismatches(original, model, GsButtonIcons::Original, kSmoothScale,
                             "button icons hd revert") == 0u;
}

// The HD icons of two slots of the atlas at 4x: the square, a face cell, and L1, a 32 x 20
// shoulder slot whose 22 x 20 bar is centred. Each style is asked for at a presentation, as in
// the game, and then each slot is drawn once with the HD interface art on: one HD icon draw, and
// the frame is that slot's HD icon. The atlas is seeded once, before both styles.
bool buttonIconsHdSlotsCase(Harness &harness) {
    HdTexRestore restore(harness);
    AtlasModel model(kAtlasSize * kAtlasSize);
    seedIconCaseAtlas(harness, model);
    IconCaseGuard guard{harness};
    harness.gpu->setResolutionScale(kSmoothScale);
    struct HdSlot {
        uint32_t index;
        uint32_t x;
        uint32_t y;
        uint32_t width;
        uint32_t height;
        const char *name;
    };
    const HdSlot slots[] = {
        {2u, 44u, 20u, 22u, 22u, "square"},
        {5u, 32u, 0u, 32u, 20u, "L1"},
    };
    for (const GsButtonIcons style : {GsButtonIcons::Xbox, GsButtonIcons::Nintendo}) {
        applyIconStyle(harness, style);
        const std::vector<dq8::gfx::GsButtonIconHd> icons =
            dq8::gfx::gsButtonIconsHd(style, kSmoothScale);
        if (icons.size() != 8u) {
            std::fprintf(stderr, "FAIL: button icons hd slots %s: %zu HD icons, want 8\n",
                         dq8::gfx::gsButtonIconsName(style), icons.size());
            return false;
        }
        for (const HdSlot &slot : slots) {
            const dq8::gfx::GsButtonIconHd &icon = icons[slot.index];
            const std::string label = std::string("button icons hd slots ") +
                                      dq8::gfx::gsButtonIconsName(style) + " " + slot.name;
            if (icon.x != slot.x || icon.y != slot.y || icon.width != slot.width ||
                icon.height != slot.height) {
                std::fprintf(stderr, "FAIL: %s: the HD icon is at %u,%u %ux%u, want %u,%u %ux%u\n",
                             label.c_str(), icon.x, icon.y, icon.width, icon.height, slot.x, slot.y,
                             slot.width, slot.height);
                return false;
            }
            const uint64_t drawsBefore = harness.gpu->stats().hdIconDraws;
            const PresentationFrame frame =
                presentIconSlot(harness, slot.x, slot.y, slot.width, slot.height, true);
            if (reportBackendError(harness, label.c_str()))
                return false;
            const uint64_t draws = harness.gpu->stats().hdIconDraws - drawsBefore;
            if (draws != 1u) {
                std::fprintf(stderr, "FAIL: %s: %llu HD icon draws, want 1\n", label.c_str(),
                             static_cast<unsigned long long>(draws));
                return false;
            }
            if (hdIconMismatches(frame, icon, label.c_str()) != 0u) {
                std::fprintf(stderr, "FAIL: %s: the frame is not the HD icon\n", label.c_str());
                return false;
            }
        }
    }
    return true;
}

// The replacement of one 16 x 16 texture: a 4x PNG's bytes, the decode and cache unit of
// the budget cases below.
constexpr uint64_t kHdTexOneTextureBytes = uint64_t{kHdTexPngSide} * kHdTexPngSide * 4u;

// Off the loader thread, a region is decoded after the draw that asks for it. While the
// loader is paused the frame shows the PS2 texels; once it is idle, the next draw uploads
// the art.
bool hdTexAsyncCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("async");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture async: the test PNG could not be written\n");
        return false;
    }
    useHdTexPackMode(harness, folder, true, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.gpu->setHdTextureLoaderPausedForTests(true);
    harness.begin();
    const std::vector<uint32_t> plain = hdTexContent(1u);
    const PresentationFrame reference = presentHdTexOriginal(harness, plain, false);
    writeHdTexels(harness, plain);
    submitHdTexSprite(harness, false);
    const PresentationFrame paused = presentFrame(harness);
    if (reportBackendError(harness, "hd texture async paused"))
        return false;
    if (hdTexRgbDiffers(reference, paused) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture async: the frame drawn while the loader is paused is not the PS2 texels\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 0u) {
        std::fprintf(stderr, "FAIL: hd texture async: a region was uploaded before its decode\n");
        return false;
    }

    harness.gpu->setHdTextureLoaderPausedForTests(false);
    harness.gpu->waitHdTextureLoaderForTests();
    submitHdTexSprite(harness, false);
    const PresentationFrame decoded = presentFrame(harness);
    if (reportBackendError(harness, "hd texture async"))
        return false;
    if (hdTexArtMismatches(decoded, 1u, "hd texture async") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture async: the decoded region was not drawn from its replacement\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture async: %llu uploads (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// Each window between two presents may start uploads worth one texture. The loader is paused
// for the first window, so both decodes wait and nothing goes up. Once it runs, the first draw
// uploads the first texture and the second waits for the next window.
bool hdTexUploadBudgetCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("upload-budget");
    if (!writeHdTexArt(folder, 1u) || !writeHdTexArt(folder, 2u)) {
        std::fprintf(stderr, "FAIL: hd texture upload budget: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPackMode(harness, folder, true, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.gpu->setHdTextureLimitsForTests(dq8::gfx::kHdTexturePackDecodeBytes, kHdTexOneTextureBytes,
                                            dq8::gfx::kHdTexturePackCacheBytes);
    harness.gpu->setHdTextureLoaderPausedForTests(true);
    harness.begin();
    writeHdTexelsAt(harness, kHdTexBlock, hdTexContent(1u));
    writeHdTexelsAt(harness, kHdTexOtherBlock, hdTexContent(2u));

    // Window 1: both are asked for and wait for the loader.
    submitHdTexSpriteAt(harness, kHdTexBlock, false, 0.0f, 0.0f);
    submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture upload budget first window"))
        return false;
    if (harness.gpu->stats().hdTextureUploads != 0u) {
        std::fprintf(stderr, "FAIL: hd texture upload budget: %llu uploads while the loader was paused (want 0)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    harness.gpu->setHdTextureLoaderPausedForTests(false);
    harness.gpu->waitHdTextureLoaderForTests();

    // Window 2: the first draw uploads the first texture; the budget is spent, so the second
    // draw still shows the PS2 texels.
    submitHdTexSpriteAt(harness, kHdTexBlock, false, 0.0f, 0.0f);
    submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    const PresentationFrame second = presentFrame(harness);
    if (reportBackendError(harness, "hd texture upload budget second window"))
        return false;
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture upload budget: %llu uploads in the second window (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    if (hdTexArtMismatchesAt(second, 1u, 0u, "hd texture upload budget first") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture upload budget: the first texture was not drawn from its replacement\n");
        return false;
    }

    // Window 3: the second texture goes up on its draw.
    submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    const PresentationFrame third = presentFrame(harness);
    if (reportBackendError(harness, "hd texture upload budget third window"))
        return false;
    if (harness.gpu->stats().hdTextureUploads != 2u) {
        std::fprintf(stderr, "FAIL: hd texture upload budget: %llu uploads in all (want 2)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    if (hdTexArtMismatchesAt(third, 2u, kHdTexHostSide, "hd texture upload budget second") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture upload budget: the second texture was not drawn from its replacement\n");
        return false;
    }
    return true;
}

// The cache holds one replacement. The second texture drawn in a frame evicts the first, whose
// sprite that frame has already queued: the eviction flushes it before the texture is freed,
// so the first sprite still shows its own art.
bool hdTexEvictFlushCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("evict-flush");
    if (!writeHdTexArt(folder, 1u) || !writeHdTexArt(folder, 2u)) {
        std::fprintf(stderr, "FAIL: hd texture evict flush: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPackMode(harness, folder, true, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.gpu->setHdTextureLimitsForTests(dq8::gfx::kHdTexturePackDecodeBytes,
                                            dq8::gfx::kHdTexturePackUploadBytesPerFrame,
                                            kHdTexOneTextureBytes);
    harness.begin();
    writeHdTexelsAt(harness, kHdTexBlock, hdTexContent(1u));
    writeHdTexelsAt(harness, kHdTexOtherBlock, hdTexContent(2u));
    // The second sprite sits 16 PS2 pixels to the right: host column 64.
    submitHdTexSpriteAt(harness, kHdTexBlock, false, 0.0f, 0.0f);
    submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture evict flush"))
        return false;
    if (hdTexArtMismatchesAt(frame, 1u, 0u, "hd texture evict flush first") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture evict flush: the first sprite lost its texture when it was evicted\n");
        return false;
    }
    if (hdTexArtMismatchesAt(frame, 2u, kHdTexHostSide, "hd texture evict flush second") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture evict flush: the second sprite was not drawn from its replacement\n");
        return false;
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureEvictions != 1u || stats.hdTextureUploads != 2u) {
        std::fprintf(stderr, "FAIL: hd texture evict flush: %llu evictions, %llu uploads (want 1, 2)\n",
                     static_cast<unsigned long long>(stats.hdTextureEvictions),
                     static_cast<unsigned long long>(stats.hdTextureUploads));
        return false;
    }
    return true;
}

// The decode budget holds one 4x decode at a time, and a decode's reservation is released when
// its texture goes up. The loader is paused for the first window, so the first decode holds the
// budget and the second is refused. The second window uploads the first, which frees the budget,
// and only then is the second asked for. The third window uploads the second.
bool hdTexDecodeBudgetCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("decode-budget");
    if (!writeHdTexArt(folder, 1u) || !writeHdTexArt(folder, 2u)) {
        std::fprintf(stderr, "FAIL: hd texture decode budget: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPackMode(harness, folder, true, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.gpu->setHdTextureLimitsForTests(kHdTexOneTextureBytes, dq8::gfx::kHdTexturePackUploadBytesPerFrame,
                                            dq8::gfx::kHdTexturePackCacheBytes);
    harness.gpu->setHdTextureLoaderPausedForTests(true);
    harness.begin();
    writeHdTexelsAt(harness, kHdTexBlock, hdTexContent(1u));
    writeHdTexelsAt(harness, kHdTexOtherBlock, hdTexContent(2u));

    // Window 1: the first is asked for; the second has no decode room, so it is not.
    submitHdTexSpriteAt(harness, kHdTexBlock, false, 0.0f, 0.0f);
    submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture decode budget first window"))
        return false;
    if (harness.gpu->stats().hdTextureUploads != 0u) {
        std::fprintf(stderr, "FAIL: hd texture decode budget: %llu uploads while the loader was paused (want 0)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    harness.gpu->setHdTextureLoaderPausedForTests(false);
    harness.gpu->waitHdTextureLoaderForTests();

    // Window 2: the first goes up and releases its reservation, so the second is asked for.
    submitHdTexSpriteAt(harness, kHdTexBlock, false, 0.0f, 0.0f);
    submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    const PresentationFrame second = presentFrame(harness);
    if (reportBackendError(harness, "hd texture decode budget second window"))
        return false;
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture decode budget: %llu uploads in the second window (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    if (hdTexArtMismatchesAt(second, 1u, 0u, "hd texture decode budget first") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture decode budget: the first texture was not drawn from its replacement\n");
        return false;
    }
    harness.gpu->waitHdTextureLoaderForTests();

    // Window 3: the second goes up.
    submitHdTexSpriteAt(harness, kHdTexOtherBlock, false, static_cast<float>(kHdTexSide), 0.0f);
    const PresentationFrame third = presentFrame(harness);
    if (reportBackendError(harness, "hd texture decode budget third window"))
        return false;
    if (harness.gpu->stats().hdTextureUploads != 2u ||
        hdTexArtMismatchesAt(third, 2u, kHdTexHostSide, "hd texture decode budget second") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture decode budget: the second texture did not follow its first decode\n");
        return false;
    }
    return true;
}

// The folder changes while a decode is queued behind a paused loader: the pack, with its
// queued decode, is dropped. The frame after the change shows the PS2 texels, and the art is
// asked for again by the new pack, which decodes it afresh.
bool hdTexDropPendingCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("drop-pending");
    const std::filesystem::path empty = makeHdTexFolder("drop-empty");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture drop pending: the test PNG could not be written\n");
        return false;
    }
    useHdTexPackMode(harness, folder, true, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.gpu->setHdTextureLoaderPausedForTests(true);
    harness.begin();
    const std::vector<uint32_t> plain = hdTexContent(1u);
    const PresentationFrame reference = presentHdTexOriginal(harness, plain, false);
    writeHdTexels(harness, plain);
    submitHdTexSprite(harness, false);
    presentFrame(harness);

    useHdTexPackMode(harness, empty, true, false);
    submitHdTexSprite(harness, false);
    const PresentationFrame dropped = presentFrame(harness);
    if (reportBackendError(harness, "hd texture drop pending"))
        return false;
    if (hdTexRgbDiffers(reference, dropped) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture drop pending: the frame after the folder change is not the PS2 texels\n");
        return false;
    }

    useHdTexPackMode(harness, folder, true, false);
    harness.gpu->setHdTextureLoaderPausedForTests(false);
    submitHdTexSprite(harness, false);
    presentFrame(harness);
    harness.gpu->waitHdTextureLoaderForTests();
    submitHdTexSprite(harness, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture drop pending again"))
        return false;
    if (hdTexArtMismatches(frame, 1u, "hd texture drop pending") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture drop pending: the region was not drawn from its replacement after the change\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture drop pending: %llu uploads (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// A texture expanded from a render target has no tile hashes (Known is never returned for
// it), so its region is keyed from the texels read back: hdTextureReads counts those reads,
// and the replacement is drawn. The atlas is the render target case's: its cells come from
// the palette and the indices, at 4x.
bool hdTexNoTileHashCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("no-tile-hash");
    AtlasModel model(kAtlasSize * kAtlasSize);
    for (uint32_t y = 0u; y < kAtlasSize; ++y)
        for (uint32_t x = 0u; x < kAtlasSize; ++x)
            model[y * kAtlasSize + x] = atlasIndexAt(x, y, 0u);
    const uint64_t key =
        dq8::gfx::gsTexturePackRegionKey(atlasCellRgba(model, 128u, 128u).data(), kHdTexSide, kHdTexSide);
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "g 256 256 128 128 16 16 16 16 nearest\n";
    }
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "g", key), kHdTexPngSide, kHdTexPngSide,
                       [](uint32_t x, uint32_t y) { return hdTexArt(5u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture no tile hash: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    seedAtlasPalette(harness);
    transferAtlasThroughTarget(harness, kAtlasPage, model);

    const PresentationFrame frame = presentAtlasCell(harness, 128u, 128u, true);
    if (reportBackendError(harness, "hd texture no tile hash"))
        return false;
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (hdTexArtMismatches(frame, 5u, "hd texture no tile hash") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture no tile hash: the render target texture was not drawn from its replacement\n");
        return false;
    }
    if (stats.texturesFromRenderTargets == 0u || stats.hdTextureReads == 0u || stats.hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture no tile hash: %llu target textures, %llu reads, %llu draws (want >0 each)\n",
                     static_cast<unsigned long long>(stats.texturesFromRenderTargets),
                     static_cast<unsigned long long>(stats.hdTextureReads),
                     static_cast<unsigned long long>(stats.hdTextureDraws));
        return false;
    }
    return true;
}

// Several regions of a texture without tile hashes, drawn in one frame: every one of them
// takes its replacement, on each frame the texture is uploaded again.
bool hdTexManyTargetRegionsCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("many-target-regions");
    AtlasModel model(kAtlasSize * kAtlasSize);
    for (uint32_t y = 0u; y < kAtlasSize; ++y)
        for (uint32_t x = 0u; x < kAtlasSize; ++x)
            model[y * kAtlasSize + x] = atlasIndexAt(x, y, 0u);
    constexpr uint32_t kCells = 3u;
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "g 256 256 128 128 48 16 16 16 nearest\n";
    }
    for (uint32_t i = 0u; i < kCells; ++i) {
        const uint64_t key = dq8::gfx::gsTexturePackRegionKey(
            atlasCellRgba(model, 128u + i * kHdTexSide, 128u).data(), kHdTexSide, kHdTexSide);
        if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "g", key), kHdTexPngSide, kHdTexPngSide,
                           [i](uint32_t x, uint32_t y) { return hdTexArt(5u + i, x, y); }))
            return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    seedAtlasPalette(harness);
    for (uint32_t round = 0u; round < 2u; ++round) {
        transferAtlasThroughTarget(harness, kAtlasPage, model);
        for (uint32_t i = 0u; i < kCells; ++i) {
            const float left = static_cast<float>(i * kHdTexSide);
            GSPrimitiveBatch batch = spriteBatch(atlasState(), left, 0.0f, left + static_cast<float>(kHdTexSide),
                                                 static_cast<float>(kHdTexSide), rgba(0x80u, 0x80u, 0x80u, 0x80u));
            batch.vertices[0].u = static_cast<uint16_t>((128u + i * kHdTexSide) * 16u);
            batch.vertices[0].v = static_cast<uint16_t>(128u * 16u);
            batch.vertices[1].u = static_cast<uint16_t>((128u + (i + 1u) * kHdTexSide) * 16u);
            batch.vertices[1].v = static_cast<uint16_t>((128u + kHdTexSide) * 16u);
            harness.gpu->Submit(batch);
        }
        const PresentationFrame frame = presentFrame(harness);
        if (reportBackendError(harness, "hd texture many target regions"))
            return false;
        for (uint32_t i = 0u; i < kCells; ++i)
            if (hdTexArtMismatchesAt(frame, 5u + i, i * kHdTexHostSide, "hd texture many target regions") != 0u) {
                std::fprintf(stderr, "FAIL: hd texture many target regions: frame %u, cell %u kept the PS2 texels\n",
                             round, i);
                return false;
            }
    }
    std::printf("hd texture many target regions: ok\n");
    return true;
}

// A 64 x 32 texture (one CT32 page) whose 16 x 16 region sits at (16, 16). The region holds
// the test content; the rest of the page holds other texels.
constexpr uint32_t kHdTexWideWidth = 64u;
constexpr uint32_t kHdTexWideHeight = 32u;
constexpr uint32_t kHdTexRegionX = 16u;
constexpr uint32_t kHdTexRegionY = 16u;

void writeHdTexWide(Harness &harness, uint32_t block, uint32_t seed) {
    const std::vector<uint32_t> content = hdTexContent(seed);
    for (uint32_t y = 0u; y < kHdTexWideHeight; ++y)
        for (uint32_t x = 0u; x < kHdTexWideWidth; ++x) {
            const bool inRegion = x >= kHdTexRegionX && x < kHdTexRegionX + kHdTexSide &&
                                  y >= kHdTexRegionY && y < kHdTexRegionY + kHdTexSide;
            const uint32_t texel = inRegion
                ? content[(y - kHdTexRegionY) * kHdTexSide + (x - kHdTexRegionX)]
                : rgba(static_cast<uint8_t>(250u - x * 3u), static_cast<uint8_t>(y * 7u), 0x40u, 0x80u);
            harness.gpu->WriteVram(GS_PSM_CT32, block, 1u, x, y, texel);
        }
}

uint32_t log2Texels(uint32_t texels) {
    uint32_t bits = 0u;
    while ((1u << bits) < texels)
        ++bits;
    return bits;
}

// One sprite over the texels [u0, u1) x [v0, v1) of a texW x texH CT32 texture at `block`,
// drawn from PS2 pixel (x0, y0) to (x1, y1). Texel ends given in reverse draw it mirrored.
void submitHdTexRect(Harness &harness, uint32_t block, uint32_t texW, uint32_t texH, uint32_t u0,
                     uint32_t v0, uint32_t u1, uint32_t v1, float x0, float y0, float x1, float y1,
                     bool linear, uint32_t tbw = 1u) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = true;
    state.linearFilter = linear;
    state.context.tex0.tbp0 = block;
    state.context.tex0.tbw = tbw;  // 1: both widths fit one 64-texel row
    state.context.tex0.psm = GS_PSM_CT32;
    state.context.tex0.tw = log2Texels(texW);
    state.context.tex0.th = log2Texels(texH);
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.textureWidth = texW;
    state.textureHeight = texH;
    const uint32_t neutral = rgba(0x80u, 0x80u, 0x80u, 0x80u);
    GSPrimitiveBatch batch = spriteBatch(state, x0, y0, x1, y1, neutral);
    batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
    batch.vertices[0].v = static_cast<uint16_t>(v0 * 16u);
    batch.vertices[1].u = static_cast<uint16_t>(u1 * 16u);
    batch.vertices[1].v = static_cast<uint16_t>(v1 * 16u);
    harness.gpu->Submit(batch);
}

// Host pixels (RGB) of the top-left width x height that differ from the replacement of `seed`
// when the drawn texels start at region texel (ox, oy): host (x, y) lies on region texel
// (ox + x / S, oy + y / S), whose PNG pixel is (x + (ox + 1) * S, y + (oy + 1) * S).
uint32_t hdTexRectArtMismatches(const PresentationFrame &frame, uint32_t seed, uint32_t width,
                                uint32_t height, uint32_t ox, uint32_t oy, const char *label) {
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < height; ++y)
        for (uint32_t x = 0u; x < width; ++x) {
            const uint32_t got = hostPixel(frame, x, y) & 0x00ffffffu;
            const uint32_t want = hdTexArt(seed, x + (ox + 1u) * kHdTexScale, y + (oy + 1u) * kHdTexScale) &
                                  0x00ffffffu;
            if (got != want) {
                if (mismatches == 0u)
                    std::fprintf(stderr, "FAIL: %s: first mismatch at (%u,%u) got %06x want %06x\n",
                                 label, x, y, got, want);
                ++mismatches;
            }
        }
    return mismatches;
}

// The region sits at (16, 16) of a 64 x 32 texture, and a sprite draws all of it, the texels
// (16, 16) to (32, 32), at 4x. The replacement must be drawn at that offset: a pack that reads
// the region at the texture's origin shows the PS2 texels instead. A part of the region is not
// replaced: see hdTexPartialSpriteCase.
bool hdTexOffsetRegionCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("offset-region");
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "g 64 32 16 16 16 16 16 16 nearest\n";
    }
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture offset region: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexWide(harness, kHdTexBlock, 1u);
    submitHdTexRect(harness, kHdTexBlock, kHdTexWideWidth, kHdTexWideHeight, kHdTexRegionX, kHdTexRegionY,
                    kHdTexRegionX + kHdTexSide, kHdTexRegionY + kHdTexSide, 0.0f, 0.0f,
                    static_cast<float>(kHdTexSide), static_cast<float>(kHdTexSide), false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture offset region"))
        return false;
    if (hdTexRectArtMismatches(frame, 1u, kHdTexHostSide, kHdTexHostSide, 0u, 0u,
                               "hd texture offset region") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture offset region: the region was not drawn from the replacement at its offset\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture offset region: no sprite was drawn from the replacement\n");
        return false;
    }
    return true;
}

// A sprite that reads part of a declared region keeps the PS2 texels. Two such sprites are
// drawn: the 8 x 8 texels at the region's offset, (24, 24) to (32, 32), and the left half of
// the region, (16, 16) to (24, 32). Neither is keyed, read or captured: the frame equals the
// one with the pack off, no VRAM read or upload happens, and a capture writes nothing. The
// whole region, drawn after them, shows its replacement.
bool hdTexPartialSpriteCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("partial-sprite");
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "g 64 32 16 16 16 16 16 16 nearest\n";
    }
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture partial sprite: the test PNG could not be written\n");
        return false;
    }
    const auto drawParts = [&harness]() {
        submitHdTexRect(harness, kHdTexBlock, kHdTexWideWidth, kHdTexWideHeight, 24u, 24u, 32u, 32u,
                        0.0f, 0.0f, 8.0f, 8.0f, false);
        submitHdTexRect(harness, kHdTexBlock, kHdTexWideWidth, kHdTexWideHeight, 16u, 16u, 24u, 32u,
                        8.0f, 0.0f, 16.0f, 16.0f, false);
    };

    useHdTexPack(harness, folder, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexWide(harness, kHdTexBlock, 1u);
    drawParts();
    const PresentationFrame reference = presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial sprite reference"))
        return false;

    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexWide(harness, kHdTexBlock, 1u);
    drawParts();
    const PresentationFrame partial = presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial sprite"))
        return false;
    if (hdTexRgbDiffers(reference, partial) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial sprite: a part read of a region did not keep the PS2 texels\n");
        return false;
    }
    const dq8::gfx::SdlGpuStats partialStats = harness.gpu->stats();
    if (partialStats.hdTextureDraws != 0u || partialStats.hdTextureReads != 0u ||
        partialStats.hdTextureUploads != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial sprite: %llu draws, %llu reads, %llu uploads (want 0, 0, 0)\n",
                     static_cast<unsigned long long>(partialStats.hdTextureDraws),
                     static_cast<unsigned long long>(partialStats.hdTextureReads),
                     static_cast<unsigned long long>(partialStats.hdTextureUploads));
        return false;
    }

    submitHdTexRect(harness, kHdTexBlock, kHdTexWideWidth, kHdTexWideHeight, kHdTexRegionX, kHdTexRegionY,
                    kHdTexRegionX + kHdTexSide, kHdTexRegionY + kHdTexSide, 0.0f, 0.0f,
                    static_cast<float>(kHdTexSide), static_cast<float>(kHdTexSide), false);
    const PresentationFrame whole = presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial sprite whole"))
        return false;
    if (hdTexRectArtMismatches(whole, 1u, kHdTexHostSide, kHdTexHostSide, 0u, 0u,
                               "hd texture partial sprite whole") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial sprite: the whole region after the part reads was not drawn from its replacement\n");
        return false;
    }

    const std::filesystem::path captures = folder / "captures";
    std::error_code ec;
    std::filesystem::create_directories(captures, ec);
    useHdTexPack(harness, folder, false);
    harness.gpu->setHdTextureCaptureFolder(captures.string());
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexWide(harness, kHdTexBlock, 1u);
    drawParts();
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial sprite capture"))
        return false;
    if (fileCount(captures / "g") != 0u || harness.gpu->stats().hdTextureCaptures != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial sprite: a part read was captured (%u files, %llu captures)\n",
                     fileCount(captures / "g"),
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureCaptures));
        return false;
    }
    submitHdTexRect(harness, kHdTexBlock, kHdTexWideWidth, kHdTexWideHeight, kHdTexRegionX, kHdTexRegionY,
                    kHdTexRegionX + kHdTexSide, kHdTexRegionY + kHdTexSide, 0.0f, 0.0f,
                    static_cast<float>(kHdTexSide), static_cast<float>(kHdTexSide), false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial sprite capture whole"))
        return false;
    if (fileCount(captures / "g") != 1u || harness.gpu->stats().hdTextureCaptures != 1u) {
        std::fprintf(stderr, "FAIL: hd texture partial sprite: the whole region was not captured once (%u files)\n",
                     fileCount(captures / "g"));
        return false;
    }
    return true;
}

// A fresh pack folder whose regioes.txt declares the 16 x 16 region of group g, with `filter`, and
// with the parcial mark when `marked`.
std::filesystem::path makePartFolder(const char *name, const char *filter, bool marked,
                                     const char *group = "g") {
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / "dq8_hd_texpack_raster" / name;
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder / group, ec);
    std::ofstream regions(folder / "regioes.txt", std::ios::binary);
    regions << "version 1\n" << group << " 16 16 0 0 16 16 16 16 " << filter << (marked ? " parcial" : "")
            << "\n";
    return folder;
}

// The replacement of content `seed` for the 16 x 16 region, written in `group`'s folder under
// `folder`, from pixelAt.
bool writePartArt(const std::filesystem::path &folder, uint32_t seed,
                  const std::function<uint32_t(uint32_t, uint32_t)> &pixelAt, const char *group = "g") {
    std::error_code ec;
    std::filesystem::create_directories(folder / group, ec);
    return writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, group, hdTexKey(hdTexContent(seed))),
                         kHdTexPngSide, kHdTexPngSide, pixelAt);
}

// The art of the stretched part-read case: the 6 x 8 texels it reads (PNG columns 4 to 27, rows 4 to
// 35) are dark and varied. Outside them it is white, or, with `whiteOutside` false, the nearest
// texel the read texels have, so the frame shows whether a tap past the texels read is clamped.
uint32_t hdTexPartArt(uint32_t x, uint32_t y, bool whiteOutside) {
    if (x >= 4u && x <= 27u && y >= 4u && y <= 35u)
        return rgba(static_cast<uint8_t>(20u + (x * 5u) % 120u), static_cast<uint8_t>(20u + (y * 7u) % 120u),
                    0x60u, 0xffu);
    if (whiteOutside)
        return rgba(0xffu, 0xffu, 0xffu, 0xffu);
    return hdTexPartArt(std::min(std::max(x, 4u), 27u), std::min(std::max(y, 4u), 35u), true);
}

// A 16 x 16 T8 texture for the part-read cases: texel (x, y) holds index y * 16 + x, and its colour
// is hdTexContent(seed)'s, the content writeHdTexArt keys. The texture cache reads palette index j
// from the CLUT entry j with bits 3 and 4 swapped (CSM1, swizzleClutIndexCsm1), and
// writePaletteTexture puts entry k at k. So the palette is written permuted the same way: entry k
// holds the colour of index k with bits 3 and 4 swapped, and the two swaps cancel.
void writeHdIndexedTexture(Harness &harness, uint32_t seed) {
    const std::vector<uint32_t> content = hdTexContent(seed);
    std::vector<uint32_t> palette(256u);
    for (uint32_t k = 0u; k < 256u; ++k) {
        const uint32_t swapped = (k & ~0x18u) | ((k & 0x08u) << 1u) | ((k & 0x10u) >> 1u);
        palette[k] = content[swapped];
    }
    writePaletteTexture(harness, palette, kHdTexSide, kHdTexSide,
                        [](uint32_t x, uint32_t y) { return y * kHdTexSide + x; });
}

// One sprite over the texels [u0, u1) x [v0, v1) of the 16 x 16 indexed texture, from PS2 pixel
// (x0, y0) to (x1, y1). Texel ends given in reverse draw it mirrored.
void submitIndexedRect(Harness &harness, uint32_t u0, uint32_t v0, uint32_t u1, uint32_t v1, float x0,
                       float y0, float x1, float y1, bool linear) {
    GSDrawState state = paletteState(kHdTexSide, kHdTexSide);
    state.linearFilter = linear;
    state.context.tex0.tw = log2Texels(kHdTexSide);
    state.context.tex0.th = log2Texels(kHdTexSide);
    GSPrimitiveBatch batch = spriteBatch(state, x0, y0, x1, y1, rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
    batch.vertices[0].v = static_cast<uint16_t>(v0 * 16u);
    batch.vertices[1].u = static_cast<uint16_t>(u1 * 16u);
    batch.vertices[1].v = static_cast<uint16_t>(v1 * 16u);
    harness.gpu->Submit(batch);
}

// A sprite over the texels 0 to 8 x 0 to 8 of an indexed 16 x 16 region, marked parcial, reads part
// of it. In an indexed texture the part is drawn from the replacement, texel for texel, and a capture
// of it writes the whole region once. The same part is refused without the mark, and in a CT32
// texture even with it: the frame then equals the PS2 frame, and no replacement is drawn.
bool hdTexPartialIndexedCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makePartFolder("partial-indexed", "nearest", true);
    if (!writePartArt(folder, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture partial indexed: the test PNG could not be written\n");
        return false;
    }
    const auto drawPart = [&harness]() {
        harness.begin();
        writeHdIndexedTexture(harness, 1u);
        submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
        return presentFrame(harness);
    };

    useHdTexPack(harness, folder, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame reference = drawPart();
    if (reportBackendError(harness, "hd texture partial indexed reference"))
        return false;

    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    // The stats are reset by each harness.begin(), which drawPart calls, so the count read after
    // the frame is this frame's.
    const PresentationFrame partial = drawPart();
    if (reportBackendError(harness, "hd texture partial indexed"))
        return false;
    if (hdTexRectArtMismatches(partial, 1u, 32u, 32u, 0u, 0u, "hd texture partial indexed") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial indexed: the part read was not drawn from the replacement\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial indexed: no sprite was drawn from the replacement\n");
        return false;
    }

    // A region without the mark keeps the PS2 texels for the same part read.
    const std::filesystem::path plain = makePartFolder("partial-indexed-plain", "nearest", false);
    if (!writePartArt(plain, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture partial indexed: the plain test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, plain, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame unmarked = drawPart();
    if (reportBackendError(harness, "hd texture partial indexed unmarked"))
        return false;
    if (hdTexRgbDiffers(reference, unmarked) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial indexed: an unmarked part read was not the PS2 texels\n");
        return false;
    }

    // A CT32 texture takes no part read, marked or not: the frame equals the PS2 frame.
    const auto drawCt32 = [&harness]() {
        harness.begin();
        writeHdTexels(harness, hdTexContent(1u));
        submitHdTexRect(harness, kHdTexBlock, kHdTexSide, kHdTexSide, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f,
                        8.0f, false);
        return presentFrame(harness);
    };
    useHdTexPack(harness, folder, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame ct32Reference = drawCt32();
    if (reportBackendError(harness, "hd texture partial ct32 reference"))
        return false;
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame ct32 = drawCt32();
    if (reportBackendError(harness, "hd texture partial ct32"))
        return false;
    if (hdTexRgbDiffers(ct32Reference, ct32) != 0u || harness.gpu->stats().hdTextureDraws != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial indexed: a part read of a CT32 texture was replaced\n");
        return false;
    }

    // The part read captures the whole region, once, under its key.
    const std::filesystem::path captures = folder / "captures";
    std::error_code ec;
    std::filesystem::create_directories(captures, ec);
    useHdTexPack(harness, folder, false);
    harness.gpu->setHdTextureCaptureFolder(captures.string());
    harness.gpu->setResolutionScale(kHdTexScale);
    const uint64_t capturesBefore = harness.gpu->stats().hdTextureCaptures;
    drawPart();
    if (reportBackendError(harness, "hd texture partial indexed capture"))
        return false;
    const std::string captured =
        dq8::gfx::gsTexturePackKeyName(hdTexKey(hdTexContent(1u))) + "_16x16.png";
    if (fileCount(captures / "g") != 1u || harness.gpu->stats().hdTextureCaptures != capturesBefore + 1u ||
        !std::filesystem::exists(captures / "g" / captured, ec)) {
        std::fprintf(stderr, "FAIL: hd texture partial indexed: a part read did not capture the whole region (%u files)\n",
                     fileCount(captures / "g"));
        return false;
    }
    return true;
}

// A CT32 draw into the page at `page`, 64 pixels wide, that leaves the 8 x 8 block at the page's
// origin alone: its 256 bytes are where a 16 x 16 T8 region at the origin sits. Afterwards the GPU
// owns the page, and the region's texels are still local memory's.
void drawLeftoverTarget(Harness &harness, uint32_t page) {
    GSDrawState state = baseState();
    state.context.frame = {page, 1u, GS_PSM_CT32, 0u};
    state.context.scissor = {0u, 63u, 0u, 31u};
    harness.gpu->Submit(spriteBatch(state, 8.0f, 0.0f, 64.0f, 32.0f, rgba(0x20u, 0x40u, 0x60u, 0xffu)));
}

// The sprite of submitIndexedRect, over the indexed texture at `base` (the palette stays put).
void submitIndexedRectAt(Harness &harness, uint32_t base, uint32_t u0, uint32_t v0, uint32_t u1,
                         uint32_t v1, float x0, float y0, float x1, float y1) {
    GSDrawState state = paletteState(kHdTexSide, kHdTexSide);
    state.context.tex0.tbp0 = base;
    state.context.tex0.tw = log2Texels(kHdTexSide);
    state.context.tex0.th = log2Texels(kHdTexSide);
    GSPrimitiveBatch batch = spriteBatch(state, x0, y0, x1, y1, rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.vertices[0].u = static_cast<uint16_t>(u0 * 16u);
    batch.vertices[0].v = static_cast<uint16_t>(v0 * 16u);
    batch.vertices[1].u = static_cast<uint16_t>(u1 * 16u);
    batch.vertices[1].v = static_cast<uint16_t>(v1 * 16u);
    harness.gpu->Submit(batch);
}

// The indexed sheet at kSmoothTextureBlock, its 8 x 8 part read drawn at the PS2 origin, after the
// GPU drew over the rest of the sheet's page. The sheet's texels stay as local memory holds them.
PresentationFrame presentLeftoverSheet(Harness &harness) {
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    drawLeftoverTarget(harness, kSmoothTextureBlock >> 5u);
    submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    return presentFrame(harness);
}

// A part read whose texels the GPU owns, where the GPU drew elsewhere in their page and the texels
// are the sheet's own. The pack has art for another content only. The provisional key of the sheet
// has none, so the read is skipped and not resolved: the frame is the one with the pack off, and the
// pack resolves nothing that frame does not.
bool hdTexLeftoverSheetCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makePartFolder("leftover-sheet", "nearest", true);
    if (!writePartArt(folder, 2u, [](uint32_t x, uint32_t y) { return hdTexArt(2u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture leftover sheet: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame reference = presentLeftoverSheet(harness);
    const dq8::gfx::SdlGpuStats referenceStats = harness.gpu->stats();
    if (reportBackendError(harness, "hd texture leftover sheet reference"))
        return false;

    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame frame = presentLeftoverSheet(harness);
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (reportBackendError(harness, "hd texture leftover sheet"))
        return false;
    if (hdTexRgbDiffers(reference, frame) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture leftover sheet: the frame is not the PS2 frame\n");
        return false;
    }
    if (stats.hdTextureKeyShortcuts == 0u) {
        std::fprintf(stderr, "FAIL: hd texture leftover sheet: the read was not keyed from local memory\n");
        return false;
    }
    if (stats.colorResolves != referenceStats.colorResolves) {
        std::fprintf(stderr, "FAIL: hd texture leftover sheet: the pack resolved %llu more surfaces than the PS2 frame\n",
                     static_cast<unsigned long long>(stats.colorResolves - referenceStats.colorResolves));
        return false;
    }
    return true;
}

// The same frame with the sheet's own art in the pack. The provisional key is the sheet's, which
// has a replacement, so the region is read for real and drawn from the replacement.
bool hdTexLeftoverArtCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makePartFolder("leftover-art", "nearest", true);
    if (!writePartArt(folder, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture leftover art: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame frame = presentLeftoverSheet(harness);
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (reportBackendError(harness, "hd texture leftover art"))
        return false;
    if (hdTexRectArtMismatches(frame, 1u, 32u, 32u, 0u, 0u, "hd texture leftover art") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture leftover art: the part read was not drawn from the replacement\n");
        return false;
    }
    if (stats.hdTextureDraws == 0u || stats.hdTextureKeyShortcuts != 0u) {
        std::fprintf(stderr, "FAIL: hd texture leftover art: %llu draws, %llu shortcuts (want >0, 0)\n",
                     static_cast<unsigned long long>(stats.hdTextureDraws),
                     static_cast<unsigned long long>(stats.hdTextureKeyShortcuts));
        return false;
    }
    return true;
}

// The part read of hdTexLeftoverSheetCase, first with no art for its key (skipped, and the skip is
// remembered for the texels), then with the art in the folder and a refresh requested. The refresh
// must end the skip: the same texels, read again, are drawn from the replacement.
bool hdTexLeftoverRetryCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makePartFolder("leftover-retry", "nearest", true);
    if (!writePartArt(folder, 2u, [](uint32_t x, uint32_t y) { return hdTexArt(2u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture leftover retry: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    drawLeftoverTarget(harness, kSmoothTextureBlock >> 5u);
    submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    const PresentationFrame skipped = presentFrame(harness);
    if (reportBackendError(harness, "hd texture leftover retry skipped"))
        return false;

    // The sheet's own art appears; the refresh is taken as the next frame starts.
    if (!writePartArt(folder, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture leftover retry: the late test PNG could not be written\n");
        return false;
    }
    harness.gpu->requestHdTexturePackRefresh();
    submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture leftover retry refresh"))
        return false;
    submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    const PresentationFrame refreshed = presentFrame(harness);
    if (reportBackendError(harness, "hd texture leftover retry"))
        return false;
    if (hdTexRgbDiffers(skipped, refreshed) == 0u) {
        std::fprintf(stderr, "FAIL: hd texture leftover retry: the refresh changed nothing in the frame\n");
        return false;
    }
    if (hdTexRectArtMismatches(refreshed, 1u, 32u, 32u, 0u, 0u, "hd texture leftover retry") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture leftover retry: the refresh did not end the skip of the texels\n");
        return false;
    }
    return true;
}

// The art of the sheet is carried into a page the GPU drew on by a GPU local copy. The page holds
// the copy, not what local memory has there, so its key cannot come from local memory: the region is
// read for real, and the replacement is drawn.
bool hdTexLocalCopyArtCase(Harness &harness) {
    HdTexRestore restore(harness);
    constexpr uint32_t kCopyBlock = 96u << 5u;
    const std::filesystem::path folder = makePartFolder("local-copy-art", "nearest", true);
    if (!writePartArt(folder, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture local copy art: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    drawLeftoverTarget(harness, kCopyBlock >> 5u);
    GSTransferCommand command{};
    command.direction = 2u;
    command.bitbltbuf.sbp = kSmoothTextureBlock;
    command.bitbltbuf.sbw = 1u;
    command.bitbltbuf.spsm = GS_PSM_T8;
    command.bitbltbuf.dbp = kCopyBlock;
    command.bitbltbuf.dbw = 1u;
    command.bitbltbuf.dpsm = GS_PSM_T8;
    command.trxreg.rrw = kHdTexSide;
    command.trxreg.rrh = kHdTexSide;
    harness.gpu->BeginTransfer(command);
    submitIndexedRectAt(harness, kCopyBlock, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f);
    const PresentationFrame frame = presentFrame(harness);
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (reportBackendError(harness, "hd texture local copy art"))
        return false;
    if (stats.gpuLocalCopies == 0u) {
        std::fprintf(stderr, "FAIL: hd texture local copy art: the copy was not made on the GPU\n");
        return false;
    }
    if (hdTexRectArtMismatches(frame, 1u, 32u, 32u, 0u, 0u, "hd texture local copy art") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture local copy art: the copied part was not drawn from the replacement\n");
        return false;
    }
    if (stats.hdTextureKeyLocalCopyReads == 0u || stats.hdTextureKeyShortcuts != 0u) {
        std::fprintf(stderr, "FAIL: hd texture local copy art: %llu local-copy reads, %llu shortcuts (want >0, 0)\n",
                     static_cast<unsigned long long>(stats.hdTextureKeyLocalCopyReads),
                     static_cast<unsigned long long>(stats.hdTextureKeyShortcuts));
        return false;
    }
    return true;
}

// A mirrored part read of a parcial region: the sprite runs backwards over host columns 0 to 31. The
// GS reads one texel further on than the corners span for a mirrored sprite, so the part read is
// texels 1 to 8, which the grid holds at HD columns 8 to 39 (grid texel = texel + 1). Host column x
// shows replacement column K - x, for the one K the frame gives (as in hdTexMirroredSpriteCase).
// Columns 0 and 31 are the sprite's edge, and are not checked.
bool hdTexPartialMirroredCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makePartFolder("partial-mirrored", "nearest", true);
    if (!writePartArt(folder, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture partial mirrored: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    submitIndexedRect(harness, 8u, 0u, 0u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    const PresentationFrame mirrored = presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial mirrored"))
        return false;
    // Texels 1 to 8 sit at HD columns 2 * kHdTexScale to 10 * kHdTexScale - 1 (grid texel = texel + 1).
    const int32_t firstColumn = static_cast<int32_t>(2u * kHdTexScale);
    const int32_t lastColumn = static_cast<int32_t>(10u * kHdTexScale) - 1;
    // Host column 16 shows the replacement column K - 16, which fixes the run's constant K.
    const uint32_t centre = hostPixel(mirrored, 16u, 0u) & 0x00ffffffu;
    int32_t runSum = -1;
    for (int32_t column = firstColumn; column <= lastColumn; ++column)
        if ((hdTexArt(1u, static_cast<uint32_t>(column), kHdTexScale) & 0x00ffffffu) == centre) {
            runSum = column + 16;
            break;
        }
    if (runSum < 0) {
        std::fprintf(stderr, "FAIL: hd texture partial mirrored: host column 16 (%06x) is not a replacement column\n", centre);
        return false;
    }
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < 32u; ++y)
        for (uint32_t x = 1u; x < 31u; ++x) {
            const int32_t column = runSum - static_cast<int32_t>(x);
            const uint32_t want = column < firstColumn || column > lastColumn
                                      ? 0u
                                      : hdTexArt(1u, static_cast<uint32_t>(column), y + kHdTexScale) & 0x00ffffffu;
            const uint32_t got = hostPixel(mirrored, x, y) & 0x00ffffffu;
            if (got != want) {
                if (mismatches == 0u)
                    std::fprintf(stderr, "FAIL: hd texture partial mirrored: first mismatch at (%u,%u) got %06x want %06x\n",
                                 x, y, got, want);
                ++mismatches;
            }
        }
    if (mismatches != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial mirrored: %u host pixels are not the replacement run reversed\n", mismatches);
        return false;
    }
    return true;
}

// A stretched part read: 6 texels drawn over 8 PS2 pixels, 0.75 texel a pixel. Nearest: host column x
// shows replacement column floor((x + 0.5) * 0.75) + 4, or one column either side of it inside the
// texels read, and row y shows row y + 4. Linear: the bilinear taps past the texels read clamp to
// them, so the frame is the same whatever the art outside them is.
bool hdTexPartialStretchedCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path nearest = makePartFolder("partial-stretched", "nearest", true);
    if (!writePartArt(nearest, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); })) {
        std::fprintf(stderr, "FAIL: hd texture partial stretched: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, nearest, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    submitIndexedRect(harness, 0u, 0u, 6u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial stretched"))
        return false;
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < 32u; ++y)
        for (uint32_t x = 0u; x < 32u; ++x) {
            const uint32_t got = hostPixel(frame, x, y) & 0x00ffffffu;
            const uint32_t column = (6u * x + 3u) / 8u + kHdTexScale;
            bool matched = false;
            for (uint32_t c = column - 1u; c <= column + 1u; ++c)
                if (c >= 4u && c <= 27u && (hdTexArt(1u, c, y + kHdTexScale) & 0x00ffffffu) == got)
                    matched = true;
            if (!matched) {
                if (mismatches == 0u)
                    std::fprintf(stderr, "FAIL: hd texture partial stretched: first mismatch at (%u,%u) got %06x\n",
                                 x, y, got);
                ++mismatches;
            }
        }
    if (mismatches != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial stretched: %u host pixels are not the replacement's read texels\n",
                     mismatches);
        return false;
    }

    // Linear: two replacements that agree on the texels read and differ outside them, white and the
    // edge's own art. A tap past the read texels would show the difference, so the frames must match.
    const std::filesystem::path white = makePartFolder("partial-linear-white", "linear", true);
    const std::filesystem::path edge = makePartFolder("partial-linear-edge", "linear", true);
    if (!writePartArt(white, 1u, [](uint32_t x, uint32_t y) { return hdTexPartArt(x, y, true); }) ||
        !writePartArt(edge, 1u, [](uint32_t x, uint32_t y) { return hdTexPartArt(x, y, false); })) {
        std::fprintf(stderr, "FAIL: hd texture partial linear: the test PNG could not be written\n");
        return false;
    }
    const auto drawLinear = [&harness](const std::filesystem::path &folder) {
        useHdTexPack(harness, folder, true);
        harness.gpu->setResolutionScale(kHdTexScale);
        harness.begin();
        writeHdIndexedTexture(harness, 1u);
        submitIndexedRect(harness, 0u, 0u, 6u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, true);
        return presentFrame(harness);
    };
    const PresentationFrame whiteEdge = drawLinear(white);
    if (reportBackendError(harness, "hd texture partial linear white"))
        return false;
    if (harness.gpu->stats().hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial linear: no sprite was drawn from the replacement\n");
        return false;
    }
    const PresentationFrame clampedEdge = drawLinear(edge);
    if (reportBackendError(harness, "hd texture partial linear edge"))
        return false;
    if (hdTexRgbDiffers(whiteEdge, clampedEdge) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial linear: the frame depends on texels the sprite does not read\n");
        return false;
    }

    // Clamp: the art's PNG columns 4 and 11, the first and last columns of the two texels read, are
    // green, columns 5 to 10 red and the rest white. The sprite reads texels 0 and 1 over 8 pixels, so
    // its taps past those texels clamp to the green edges: host columns 0 and 31 are pure green in
    // every row. Without the clamp they blend with the white beside the edges.
    const std::filesystem::path clampFolder = makePartFolder("partial-linear-clamp", "linear", true);
    const uint32_t clampGreen = rgba(0x00u, 0xffu, 0x00u, 0xffu);
    const uint32_t clampRed = rgba(0xffu, 0x00u, 0x00u, 0xffu);
    const uint32_t clampWhite = rgba(0xffu, 0xffu, 0xffu, 0xffu);
    if (!writePartArt(clampFolder, 1u, [clampGreen, clampRed, clampWhite](uint32_t x, uint32_t) -> uint32_t {
            if (x == 4u || x == 11u)
                return clampGreen;
            return x >= 5u && x <= 10u ? clampRed : clampWhite;
        })) {
        std::fprintf(stderr, "FAIL: hd texture partial linear clamp: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, clampFolder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    submitIndexedRect(harness, 0u, 0u, 2u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, true);
    const PresentationFrame clampFrame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture partial linear clamp"))
        return false;
    if (harness.gpu->stats().hdTextureDraws == 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial linear clamp: no sprite was drawn from the replacement\n");
        return false;
    }
    uint32_t edgeMismatches = 0u;
    for (uint32_t y = 0u; y < 32u; ++y) {
        if ((hostPixel(clampFrame, 0u, y) & 0x00ffffffu) != (clampGreen & 0x00ffffffu))
            ++edgeMismatches;
        if ((hostPixel(clampFrame, 31u, y) & 0x00ffffffu) != (clampGreen & 0x00ffffffu))
            ++edgeMismatches;
    }
    if (edgeMismatches != 0u) {
        std::fprintf(stderr, "FAIL: hd texture partial linear clamp: %u edge host pixels are not the green edge (the taps past the texels read were not clamped)\n",
                     edgeMismatches);
        return false;
    }
    return true;
}

// The PS2 texels of a w x h cell of content `seed`: CT32, alpha on the GS scale (0x80 is opaque).
std::vector<uint32_t> hdTexCellContent(uint32_t w, uint32_t h, uint32_t seed) {
    std::vector<uint32_t> texels(static_cast<size_t>(w) * h);
    for (uint32_t y = 0u; y < h; ++y)
        for (uint32_t x = 0u; x < w; ++x)
            texels[static_cast<size_t>(y) * w + x] =
                rgba(static_cast<uint8_t>(16u + x * 9u + seed * 37u),
                     static_cast<uint8_t>(32u + y * 7u + seed * 61u),
                     static_cast<uint8_t>(200u - x * 3u + seed * 17u), 0x80u);
    return texels;
}

// Writes the w x h cell `texels` at (x, y) of the CT32 texture at `block`, 256 texels wide.
void writeHdTexCell(Harness &harness, uint32_t block, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    const std::vector<uint32_t> &texels) {
    for (uint32_t row = 0u; row < h; ++row)
        for (uint32_t col = 0u; col < w; ++col)
            harness.gpu->WriteVram(GS_PSM_CT32, block, 4u, x + col, y + row,
                                   texels[static_cast<size_t>(row) * w + col]);
}

// The replacement of the w x h cell `texels` in `group`: its art is hdTexArt(seed), as writeHdTexArt's.
bool writeHdTexCellArt(const std::filesystem::path &folder, const char *group, uint32_t w, uint32_t h,
                       const std::vector<uint32_t> &texels, uint32_t seed) {
    std::vector<uint8_t> bytes(texels.size() * 4u);
    std::memcpy(bytes.data(), texels.data(), bytes.size());
    const uint64_t key = dq8::gfx::gsTexturePackRegionKey(bytes.data(), w, h);
    return writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, group, key), (w + 2u) * kHdTexScale,
                         (h + 2u) * kHdTexScale,
                         [seed](uint32_t x, uint32_t y) { return hdTexArt(seed, x, y); });
}

// Cells off the tile grid of their texture: a 22x24 glyph at (220,160), which starts inside a
// tile; a 22x24 glyph at (0,160), which starts on one and ends inside the next; and a 16x20 coin
// at (80,68). Each is read from local memory and keyed by its own texels, so a whole-cell sprite
// takes its replacement and is captured. A part of a cell keeps the PS2 texels, and a cell whose
// texels changed takes no art from its old content.
bool hdTexUnalignedCellCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("unaligned-cell");
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "glifos 256 256 0 160 242 96 22 24 linear\n"
                << "moedas 256 256 80 68 16 40 16 20 linear\n";
    }
    std::error_code ec;
    std::filesystem::create_directories(folder / "glifos", ec);
    std::filesystem::create_directories(folder / "moedas", ec);

    constexpr uint32_t kBlock = 400u << 5u;  // page 400, clear of the other cases' textures
    constexpr uint32_t kTexSide = 256u;
    const std::vector<uint32_t> glyph = hdTexCellContent(22u, 24u, 3u);
    const std::vector<uint32_t> glyphAligned = hdTexCellContent(22u, 24u, 5u);
    const std::vector<uint32_t> coin = hdTexCellContent(16u, 20u, 4u);
    const std::vector<uint32_t> changed = hdTexCellContent(22u, 24u, 9u);
    if (!writeHdTexCellArt(folder, "glifos", 22u, 24u, glyph, 3u) ||
        !writeHdTexCellArt(folder, "glifos", 22u, 24u, glyphAligned, 5u) ||
        !writeHdTexCellArt(folder, "moedas", 16u, 20u, coin, 4u)) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: the test PNGs could not be written\n");
        return false;
    }
    // One frame: the cells written again, then one sprite over texels [u0,u1) x [v0,v1) at PS2 (0,0).
    const auto frameOf = [&harness, kBlock, kTexSide, &glyphAligned, &coin](
                             const std::vector<uint32_t> &glyphTexels, uint32_t u0, uint32_t v0,
                             uint32_t u1, uint32_t v1) {
        harness.begin();
        writeHdTexCell(harness, kBlock, 220u, 160u, 22u, 24u, glyphTexels);
        writeHdTexCell(harness, kBlock, 0u, 160u, 22u, 24u, glyphAligned);
        writeHdTexCell(harness, kBlock, 80u, 68u, 16u, 20u, coin);
        submitHdTexRect(harness, kBlock, kTexSide, kTexSide, u0, v0, u1, v1, 0.0f, 0.0f,
                        static_cast<float>(u1 - u0), static_cast<float>(v1 - v0), false, 4u);
        return presentFrame(harness);
    };

    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame glyphFrame = frameOf(glyph, 220u, 160u, 242u, 184u);
    if (reportBackendError(harness, "hd texture unaligned cell glyph"))
        return false;
    if (hdTexRectArtMismatches(glyphFrame, 3u, 22u * kHdTexScale, 24u * kHdTexScale, 0u, 0u,
                               "hd texture unaligned cell glyph") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: the 22x24 glyph at (220,160) was not drawn from its replacement\n");
        return false;
    }
    const PresentationFrame alignedFrame = frameOf(glyph, 0u, 160u, 22u, 184u);
    if (reportBackendError(harness, "hd texture unaligned cell aligned"))
        return false;
    if (hdTexRectArtMismatches(alignedFrame, 5u, 22u * kHdTexScale, 24u * kHdTexScale, 0u, 0u,
                               "hd texture unaligned cell aligned") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: the 22x24 cell at (0,160) was not drawn from its replacement\n");
        return false;
    }
    const PresentationFrame coinFrame = frameOf(glyph, 80u, 68u, 96u, 88u);
    if (reportBackendError(harness, "hd texture unaligned cell coin"))
        return false;
    if (hdTexRectArtMismatches(coinFrame, 4u, 16u * kHdTexScale, 20u * kHdTexScale, 0u, 0u,
                               "hd texture unaligned cell coin") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: the 16x20 coin at (80,68) was not drawn from its replacement\n");
        return false;
    }

    // The left 11 texels of the glyph are a part of its cell: they keep the PS2 texels and read nothing.
    useHdTexPack(harness, folder, false);
    const PresentationFrame referencePart = frameOf(glyph, 220u, 160u, 231u, 184u);
    useHdTexPack(harness, folder, true);
    const uint64_t drawsBeforePart = harness.gpu->stats().hdTextureDraws;
    const uint64_t readsBeforePart = harness.gpu->stats().hdTextureReads;
    const PresentationFrame part = frameOf(glyph, 220u, 160u, 231u, 184u);
    if (reportBackendError(harness, "hd texture unaligned cell part"))
        return false;
    if (hdTexRgbDiffers(referencePart, part) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: a part of a cell did not keep the PS2 texels\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws != drawsBeforePart ||
        harness.gpu->stats().hdTextureReads != readsBeforePart) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: a part of a cell was drawn or read\n");
        return false;
    }

    // Host writes change the glyph: its old replacement is not drawn over the new texels.
    const PresentationFrame changedFrame = frameOf(changed, 220u, 160u, 242u, 184u);
    useHdTexPack(harness, folder, false);
    const PresentationFrame changedReference = frameOf(changed, 220u, 160u, 242u, 184u);
    if (reportBackendError(harness, "hd texture unaligned cell changed"))
        return false;
    if (hdTexRgbDiffers(changedReference, changedFrame) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: a changed cell was drawn from its old replacement\n");
        return false;
    }

    // Whole cells are captured while the pack only captures: one file per cell, none for the part.
    const std::filesystem::path captures = folder / "captures";
    std::filesystem::create_directories(captures, ec);
    useHdTexPack(harness, folder, false);
    harness.gpu->setHdTextureCaptureFolder(captures.string());
    const uint64_t capturesBefore = harness.gpu->stats().hdTextureCaptures;
    frameOf(glyph, 220u, 160u, 242u, 184u);
    frameOf(glyph, 0u, 160u, 22u, 184u);
    frameOf(glyph, 80u, 68u, 96u, 88u);
    frameOf(glyph, 220u, 160u, 231u, 184u);
    if (reportBackendError(harness, "hd texture unaligned cell capture"))
        return false;
    if (fileCount(captures / "glifos") != 2u || fileCount(captures / "moedas") != 1u ||
        harness.gpu->stats().hdTextureCaptures - capturesBefore != 3u) {
        std::fprintf(stderr, "FAIL: hd texture unaligned cell: captures %u glifos, %u moedas, %llu captured (want 2, 1, 3)\n",
                     fileCount(captures / "glifos"), fileCount(captures / "moedas"),
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureCaptures - capturesBefore));
        return false;
    }
    return true;
}

// The top-left 8 x 8 texels of content 1: a whole cell of the 16 x 16 indexed texture that
// writeHdIndexedTexture writes, so its key is that of these texels.
std::vector<uint32_t> hdTexCornerContent() {
    const std::vector<uint32_t> content = hdTexContent(1u);
    std::vector<uint32_t> corner(8u * 8u);
    for (uint32_t y = 0u; y < 8u; ++y)
        for (uint32_t x = 0u; x < 8u; ++x)
            corner[y * 8u + x] = content[y * kHdTexSide + x];
    return corner;
}

// A parcial 16 x 16 region declared first, and a whole 8 x 8 region of the same texture, both with
// art. A sprite over exactly the 8 x 8 cell takes the whole region's art, and a capture of it writes
// that region's group only: the parcial region is neither read nor captured for the sprite.
bool hdTexWholeBeatsPartialCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("whole-beats-partial");
    {
        std::ofstream regions(folder / "regioes.txt", std::ios::binary);
        regions << "version 1\n" << "g 16 16 0 0 16 16 16 16 nearest parcial\n"
                << "h 16 16 0 0 8 8 8 8 nearest\n";
    }
    std::error_code ec;
    std::filesystem::create_directories(folder / "h", ec);
    const std::vector<uint32_t> corner = hdTexCornerContent();
    if (!writePartArt(folder, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(1u, x, y); }) ||
        !writeHdTexCellArt(folder, "h", 8u, 8u, corner, 2u)) {
        std::fprintf(stderr, "FAIL: hd texture whole beats partial: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture whole beats partial"))
        return false;
    if (hdTexRectArtMismatches(frame, 2u, 8u * kHdTexScale, 8u * kHdTexScale, 0u, 0u,
                               "hd texture whole beats partial") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture whole beats partial: the sprite was not drawn from the whole 8 x 8 cell\n");
        return false;
    }

    const std::filesystem::path captures = folder / "captures";
    std::filesystem::create_directories(captures, ec);
    useHdTexPack(harness, folder, false);
    harness.gpu->setHdTextureCaptureFolder(captures.string());
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdIndexedTexture(harness, 1u);
    submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
    presentFrame(harness);
    if (reportBackendError(harness, "hd texture whole beats partial capture"))
        return false;
    if (fileCount(captures / "g") != 0u || fileCount(captures / "h") != 1u) {
        std::fprintf(stderr, "FAIL: hd texture whole beats partial: the capture wrote %u files to g and %u to h (want 0 and 1)\n",
                     fileCount(captures / "g"), fileCount(captures / "h"));
        return false;
    }
    return true;
}

// Two whole 8 x 8 regions of the texture, each declared with the cell's span: the first of them with
// art takes the sprite. With art for the second only, the second takes it.
bool hdTexWholeOrderCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::vector<uint32_t> corner = hdTexCornerContent();
    const auto makeOrderFolder = [](const char *name) {
        const std::filesystem::path folder = makeHdTexFolder(name);
        {
            std::ofstream regions(folder / "regioes.txt", std::ios::binary);
            regions << "version 1\n" << "h 16 16 0 0 8 8 8 8 nearest\n" << "k 16 16 0 0 8 8 8 8 nearest\n";
        }
        std::error_code ec;
        std::filesystem::create_directories(folder / "h", ec);
        std::filesystem::create_directories(folder / "k", ec);
        return folder;
    };
    const auto drawCorner = [&harness](const std::filesystem::path &folder) {
        useHdTexPack(harness, folder, true);
        harness.gpu->setResolutionScale(kHdTexScale);
        harness.begin();
        writeHdIndexedTexture(harness, 1u);
        submitIndexedRect(harness, 0u, 0u, 8u, 8u, 0.0f, 0.0f, 8.0f, 8.0f, false);
        return presentFrame(harness);
    };

    const std::filesystem::path both = makeOrderFolder("whole-order");
    if (!writeHdTexCellArt(both, "h", 8u, 8u, corner, 2u) || !writeHdTexCellArt(both, "k", 8u, 8u, corner, 3u)) {
        std::fprintf(stderr, "FAIL: hd texture whole order: the test PNGs could not be written\n");
        return false;
    }
    const PresentationFrame first = drawCorner(both);
    if (reportBackendError(harness, "hd texture whole order first"))
        return false;
    if (hdTexRectArtMismatches(first, 2u, 8u * kHdTexScale, 8u * kHdTexScale, 0u, 0u,
                               "hd texture whole order first") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture whole order: the first whole region with art did not take the sprite\n");
        return false;
    }

    const std::filesystem::path second = makeOrderFolder("whole-second");
    if (!writeHdTexCellArt(second, "k", 8u, 8u, corner, 3u)) {
        std::fprintf(stderr, "FAIL: hd texture whole order: the second test PNG could not be written\n");
        return false;
    }
    const PresentationFrame onlySecond = drawCorner(second);
    if (reportBackendError(harness, "hd texture whole order second"))
        return false;
    if (hdTexRectArtMismatches(onlySecond, 3u, 8u * kHdTexScale, 8u * kHdTexScale, 0u, 0u,
                               "hd texture whole order second") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture whole order: the second whole region, the only one with art, did not take the sprite\n");
        return false;
    }
    return true;
}

// A gradient whose channels track the texel's position, so a blend of texels shows as their mean.
uint32_t hdTexGradient(uint32_t x, uint32_t y) {
    return rgba(static_cast<uint8_t>(x * 3u), static_cast<uint8_t>(y * 3u), 0x40u, 0xffu);
}

// A linear sprite at 2x over the gradient replacement. A sprite samples each host pixel at its
// top-left corner, where four PNG texels of the 4x replacement meet (the convention the 1x
// bilinear texel-centre case and the PS2 path at 2x both follow). The bilinear filter returns
// the mean of those four texels, to one step.
bool hdTexLinearGradientCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("linear-gradient");
    if (!writeHdTexPng(dq8::gfx::gsTexturePackPngPath(folder, "g", hdTexKey(hdTexContent(1u))),
                       kHdTexPngSide, kHdTexPngSide, hdTexGradient)) {
        std::fprintf(stderr, "FAIL: hd texture linear gradient: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(2u);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, true);
    const PresentationFrame frame = presentFrame(harness);
    if (reportBackendError(harness, "hd texture linear gradient"))
        return false;
    const uint32_t side = kHdTexSide * 2u;
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < side; ++y)
        for (uint32_t x = 0u; x < side; ++x) {
            const uint32_t got = hostPixel(frame, x, y);
            for (uint32_t c = 0u; c < 3u; ++c) {
                uint32_t sum = 0u;
                for (uint32_t dy = 0u; dy < 2u; ++dy)
                    for (uint32_t dx = 0u; dx < 2u; ++dx)
                        sum += channel(hdTexGradient(2u * x + kHdTexScale - 1u + dx, 2u * y + kHdTexScale - 1u + dy),
                                       8u * c);
                const uint32_t want = sum / 4u;
                const uint32_t value = channel(got, 8u * c);
                const uint32_t error = value > want ? value - want : want - value;
                if (error > 1u) {
                    if (mismatches == 0u)
                        std::fprintf(stderr, "FAIL: hd texture linear gradient: first mismatch at (%u,%u) got %06x want channel %u = %u\n",
                                     x, y, got & 0x00ffffffu, c, want);
                    ++mismatches;
                    break;
                }
            }
        }
    if (mismatches != 0u) {
        std::fprintf(stderr, "FAIL: hd texture linear gradient: %u host pixels are not the mean of their texels\n", mismatches);
        return false;
    }
    return true;
}

// A sprite whose texels run backwards draws the texture mirrored: the replacement's columns run
// the other way, host column x showing replacement column K - x for one constant K. A sprite
// samples each host pixel at its corner, so K is one host pixel off the mirror image of the
// normal frame, and K is found from the frame rather than assumed. Host columns 0 and 63 are the
// sprite's edge, where the texel sampled lies outside the sprite, and are not checked.
bool hdTexMirroredSpriteCase(Harness &harness) {
    HdTexRestore restore(harness);
    const std::filesystem::path folder = makeHdTexFolder("mirrored");
    if (!writeHdTexArt(folder, 1u)) {
        std::fprintf(stderr, "FAIL: hd texture mirrored: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.begin();
    writeHdTexels(harness, hdTexContent(1u));
    submitHdTexSprite(harness, false);
    const PresentationFrame normal = presentFrame(harness);
    if (reportBackendError(harness, "hd texture mirrored normal"))
        return false;
    if (hdTexArtMismatches(normal, 1u, "hd texture mirrored normal") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture mirrored: the normal sprite was not drawn from the replacement\n");
        return false;
    }

    submitHdTexRect(harness, kHdTexBlock, kHdTexSide, kHdTexSide, kHdTexSide, 0u, 0u, kHdTexSide,
                    0.0f, 0.0f, static_cast<float>(kHdTexSide), static_cast<float>(kHdTexSide), false);
    const PresentationFrame mirrored = presentFrame(harness);
    if (reportBackendError(harness, "hd texture mirrored"))
        return false;
    // Host column 32 shows replacement column K - 32, which fixes the run's constant K.
    const uint32_t centre = hostPixel(mirrored, 32u, 0u) & 0x00ffffffu;
    int32_t runSum = -1;
    for (uint32_t column = 0u; column < kHdTexPngSide; ++column)
        if ((hdTexArt(1u, column, kHdTexScale) & 0x00ffffffu) == centre) {
            runSum = static_cast<int32_t>(column) + 32;
            break;
        }
    if (runSum < 0) {
        std::fprintf(stderr, "FAIL: hd texture mirrored: host column 32 (%06x) is not a replacement column\n", centre);
        return false;
    }
    uint32_t mismatches = 0u;
    for (uint32_t y = 0u; y < kHdTexHostSide; ++y)
        for (uint32_t x = 1u; x + 1u < kHdTexHostSide; ++x) {
            const int32_t column = runSum - static_cast<int32_t>(x);
            const uint32_t want = column < 0 || column >= static_cast<int32_t>(kHdTexPngSide)
                                      ? 0u
                                      : hdTexArt(1u, static_cast<uint32_t>(column), y + kHdTexScale) & 0x00ffffffu;
            const uint32_t got = hostPixel(mirrored, x, y) & 0x00ffffffu;
            if (got != want) {
                if (mismatches == 0u)
                    std::fprintf(stderr, "FAIL: hd texture mirrored: first mismatch at (%u,%u) got %06x want %06x\n",
                                 x, y, got, want);
                ++mismatches;
            }
        }
    if (mismatches != 0u) {
        std::fprintf(stderr, "FAIL: hd texture mirrored: %u host pixels are not the replacement run reversed\n", mismatches);
        return false;
    }
    return true;
}

// ---- HD texture pack: button-style variants of the map regions (group mapas) ----
//
// A region of group mapas has a variant for each button style: mapas_xbox/<key>.png for Xbox and
// mapas_nintendo/<key>.png for Nintendo, under the base's key. The cases use the 16 x 16 region of
// mapas: the base draws the art of seed kHdTexBaseSeed, and each variant its own seed.
constexpr const char *kHdTexMapGroup = "mapas";
constexpr const char *kHdTexXboxGroup = "mapas_xbox";
constexpr const char *kHdTexNintendoGroup = "mapas_nintendo";
constexpr uint32_t kHdTexBaseSeed = 1u;
constexpr uint32_t kHdTexXboxSeed = 5u;
constexpr uint32_t kHdTexNintendoSeed = 6u;

// Ends a variant case with the button style back at Original, however it ended. The request
// takes effect at the next presentation, as IconCaseGuard's does.
struct VariantStyleGuard {
    Harness &harness;
    ~VariantStyleGuard() { harness.gpu->requestButtonIcons(GsButtonIcons::Original); }
};

// Writes content `seed`'s PNG in `group`'s folder as a file that is not a picture.
bool writeHdTexJunk(const std::filesystem::path &folder, uint32_t seed, const char *group) {
    std::error_code ec;
    std::filesystem::create_directories(folder / group, ec);
    std::ofstream file(dq8::gfx::gsTexturePackPngPath(folder, group, hdTexKey(hdTexContent(seed))),
                       std::ios::binary);
    file << "not a png";
    file.close();
    return !file.fail();
}

// One sprite over the map region at kHdTexBlock, submitted and presented: the frame.
PresentationFrame presentHdTexSprite(Harness &harness, bool linear) {
    submitHdTexSprite(harness, linear);
    return presentFrame(harness);
}

// Original, Xbox, Nintendo, Original: each style draws its own art, and the base comes back from the
// GPU with no new upload. Three pictures are uploaded in all, one each.
bool hdTexVariantStylesCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makeHdTexFolder("variant-styles", kHdTexMapGroup);
    if (!writeHdTexArt(folder, kHdTexBaseSeed, kHdTexMapGroup) ||
        !writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexXboxSeed, kHdTexXboxGroup) ||
        !writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexNintendoSeed, kHdTexNintendoGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant styles: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    writeHdTexels(harness, hdTexContent(kHdTexBaseSeed));
    struct Step {
        GsButtonIcons style;
        uint32_t seed;
    };
    const Step steps[] = {
        {GsButtonIcons::Original, kHdTexBaseSeed},
        {GsButtonIcons::Xbox, kHdTexXboxSeed},
        {GsButtonIcons::Nintendo, kHdTexNintendoSeed},
        {GsButtonIcons::Original, kHdTexBaseSeed},
    };
    for (const Step &step : steps) {
        applyIconStyle(harness, step.style);
        const PresentationFrame frame = presentHdTexSprite(harness, false);
        if (reportBackendError(harness, "hd texture variant styles"))
            return false;
        if (hdTexArtMismatches(frame, step.seed, "hd texture variant styles") != 0u) {
            std::fprintf(stderr, "FAIL: hd texture variant styles: %s did not draw art %u\n",
                         dq8::gfx::gsButtonIconsName(step.style), step.seed);
            return false;
        }
    }
    if (harness.gpu->stats().hdTextureUploads != 3u) {
        std::fprintf(stderr, "FAIL: hd texture variant styles: %llu uploads (want 3)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// A variant that is missing keeps the base: Xbox draws the base's art. A variant that is not a
// picture is refused and keeps the base too: Nintendo draws it. The base is uploaded once.
bool hdTexVariantFallbackCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makeHdTexFolder("variant-fallback", kHdTexMapGroup);
    if (!writeHdTexArt(folder, kHdTexBaseSeed, kHdTexMapGroup) ||
        !writeHdTexJunk(folder, kHdTexBaseSeed, kHdTexNintendoGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant fallback: the test files could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    writeHdTexels(harness, hdTexContent(kHdTexBaseSeed));
    const GsButtonIcons styles[] = {GsButtonIcons::Xbox, GsButtonIcons::Nintendo};
    for (const GsButtonIcons style : styles) {
        applyIconStyle(harness, style);
        const PresentationFrame frame = presentHdTexSprite(harness, false);
        if (reportBackendError(harness, "hd texture variant fallback"))
            return false;
        if (hdTexArtMismatches(frame, kHdTexBaseSeed, "hd texture variant fallback") != 0u) {
            std::fprintf(stderr, "FAIL: hd texture variant fallback: %s did not draw the base art\n",
                         dq8::gfx::gsButtonIconsName(style));
            return false;
        }
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture variant fallback: %llu uploads (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// A variant that appears after its style was first drawn is not looked at again until a refresh,
// as a missing base is not. The refresh takes it, and it is drawn from the frame after; the base
// stays on the GPU.
bool hdTexVariantLateCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makeHdTexFolder("variant-late", kHdTexMapGroup);
    if (!writeHdTexArt(folder, kHdTexBaseSeed, kHdTexMapGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant late: the test PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    writeHdTexels(harness, hdTexContent(kHdTexBaseSeed));
    applyIconStyle(harness, GsButtonIcons::Xbox);
    PresentationFrame frame = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant late first"))
        return false;
    if (hdTexArtMismatches(frame, kHdTexBaseSeed, "hd texture variant late first") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant late: the base was not drawn with no variant\n");
        return false;
    }
    if (!writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexXboxSeed, kHdTexXboxGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant late: the Xbox PNG could not be written\n");
        return false;
    }
    frame = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant late waiting"))
        return false;
    if (hdTexArtMismatches(frame, kHdTexBaseSeed, "hd texture variant late waiting") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant late: a variant that appeared was drawn without a refresh\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture variant late: %llu uploads without a refresh (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    // As in the refresh case: the sprites submitted before the frame that takes the refresh keep
    // their choice, and the frame after it draws the variant.
    harness.gpu->requestHdTexturePackRefresh();
    (void)presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant late refresh taken"))
        return false;
    frame = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant late"))
        return false;
    if (hdTexArtMismatches(frame, kHdTexXboxSeed, "hd texture variant late refreshed") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant late: the refresh did not draw the variant\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 2u) {
        std::fprintf(stderr, "FAIL: hd texture variant late: %llu uploads after the refresh (want 2)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// While the loader is paused, a queued variant is not drawn: the base stays on the screen, and
// nothing is asked of it. The variant is uploaded once the pause is lifted.
bool hdTexVariantPausedCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makeHdTexFolder("variant-paused", kHdTexMapGroup);
    if (!writeHdTexArt(folder, kHdTexBaseSeed, kHdTexMapGroup) ||
        !writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexXboxSeed, kHdTexXboxGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant paused: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPackMode(harness, folder, true, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    writeHdTexels(harness, hdTexContent(kHdTexBaseSeed));
    // The base is decoded on the loader thread, then uploaded on the next frame.
    (void)presentHdTexSprite(harness, false);
    harness.gpu->waitHdTextureLoaderForTests();
    PresentationFrame frame = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant paused base"))
        return false;
    if (hdTexArtMismatches(frame, kHdTexBaseSeed, "hd texture variant paused base") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant paused: the base was not drawn from its replacement\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture variant paused: %llu uploads before the variant (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    harness.gpu->setHdTextureLoaderPausedForTests(true);
    applyIconStyle(harness, GsButtonIcons::Xbox);
    frame = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant paused queued"))
        return false;
    if (hdTexArtMismatches(frame, kHdTexBaseSeed, "hd texture variant paused queued") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant paused: the base left the screen while the variant was queued\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture variant paused: %llu uploads while paused (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    harness.gpu->setHdTextureLoaderPausedForTests(false);
    harness.gpu->waitHdTextureLoaderForTests();
    frame = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant paused ready"))
        return false;
    if (hdTexArtMismatches(frame, kHdTexXboxSeed, "hd texture variant paused ready") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant paused: the variant was not drawn once ready\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 2u) {
        std::fprintf(stderr, "FAIL: hd texture variant paused: %llu uploads (want 2)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// The cache holds one replacement at a time. Each style takes the place of the last, and each is
// uploaded again after its eviction: base, Xbox, Nintendo, Xbox, base is 5 uploads and 4 evictions.
bool hdTexVariantCacheCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makeHdTexFolder("variant-cache", kHdTexMapGroup);
    if (!writeHdTexArt(folder, kHdTexBaseSeed, kHdTexMapGroup) ||
        !writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexXboxSeed, kHdTexXboxGroup) ||
        !writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexNintendoSeed, kHdTexNintendoGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant cache: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setHdTextureLimitsForTests(dq8::gfx::kHdTexturePackDecodeBytes,
                                            dq8::gfx::kHdTexturePackUploadBytesPerFrame,
                                            kHdTexOneTextureBytes);
    harness.gpu->setResolutionScale(kHdTexScale);
    writeHdTexels(harness, hdTexContent(kHdTexBaseSeed));
    struct Step {
        GsButtonIcons style;
        uint32_t seed;
    };
    const Step steps[] = {
        {GsButtonIcons::Original, kHdTexBaseSeed},
        {GsButtonIcons::Xbox, kHdTexXboxSeed},
        {GsButtonIcons::Nintendo, kHdTexNintendoSeed},
        {GsButtonIcons::Xbox, kHdTexXboxSeed},
        {GsButtonIcons::Original, kHdTexBaseSeed},
    };
    for (const Step &step : steps) {
        applyIconStyle(harness, step.style);
        const PresentationFrame frame = presentHdTexSprite(harness, false);
        if (reportBackendError(harness, "hd texture variant cache"))
            return false;
        if (hdTexArtMismatches(frame, step.seed, "hd texture variant cache") != 0u) {
            std::fprintf(stderr, "FAIL: hd texture variant cache: %s did not draw art %u\n",
                         dq8::gfx::gsButtonIconsName(step.style), step.seed);
            return false;
        }
    }
    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    if (stats.hdTextureUploads != 5u || stats.hdTextureEvictions != 4u) {
        std::fprintf(stderr, "FAIL: hd texture variant cache: %llu uploads, %llu evictions (want 5, 4)\n",
                     static_cast<unsigned long long>(stats.hdTextureUploads),
                     static_cast<unsigned long long>(stats.hdTextureEvictions));
        return false;
    }
    return true;
}

// A folder named for another group's variant, g_xbox, is not a variant of group g: the region of g
// keeps its base under the Xbox style.
bool hdTexVariantOtherGroupCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makeHdTexFolder("variant-other-group");
    if (!writeHdTexArt(folder, kHdTexBaseSeed) ||
        !writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexXboxSeed, "g_xbox")) {
        std::fprintf(stderr, "FAIL: hd texture variant other group: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    writeHdTexels(harness, hdTexContent(kHdTexBaseSeed));
    applyIconStyle(harness, GsButtonIcons::Xbox);
    const PresentationFrame frame = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant other group"))
        return false;
    if (hdTexArtMismatches(frame, kHdTexBaseSeed, "hd texture variant other group") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant other group: g_xbox was drawn for group g\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture variant other group: %llu uploads (want 1)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// A variant queued while the loader is paused, with no base on the GPU, shows nothing in the base's
// place: the PS2 texels are drawn, and the base is not asked for. Once the loader runs, the variant
// is uploaded, once. The base was never decoded, so it is not uploaded either.
bool hdTexVariantQueuedCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makeHdTexFolder("variant-queued", kHdTexMapGroup);
    if (!writeHdTexArt(folder, kHdTexBaseSeed, kHdTexMapGroup) ||
        !writeHdTexArtFor(folder, kHdTexBaseSeed, kHdTexXboxSeed, kHdTexXboxGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant queued: the test PNGs could not be written\n");
        return false;
    }
    useHdTexPackMode(harness, folder, true, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    harness.gpu->setHdTextureLoaderPausedForTests(true);
    const PresentationFrame reference = presentHdTexOriginal(harness, hdTexContent(kHdTexBaseSeed), false);
    applyIconStyle(harness, GsButtonIcons::Xbox);
    const PresentationFrame queued = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant queued"))
        return false;
    if (hdTexRgbDiffers(reference, queued) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant queued: the PS2 texels were not drawn while the variant was queued\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant queued: %llu uploads while paused (want 0)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }

    harness.gpu->setHdTextureLoaderPausedForTests(false);
    harness.gpu->waitHdTextureLoaderForTests();
    const PresentationFrame ready = presentHdTexSprite(harness, false);
    if (reportBackendError(harness, "hd texture variant queued ready"))
        return false;
    if (hdTexArtMismatches(ready, kHdTexXboxSeed, "hd texture variant queued ready") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant queued: the variant was not drawn once ready\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureUploads != 1u) {
        std::fprintf(stderr, "FAIL: hd texture variant queued: %llu uploads (want 1: the variant alone)\n",
                     static_cast<unsigned long long>(harness.gpu->stats().hdTextureUploads));
        return false;
    }
    return true;
}

// A region with a variant and no base. Original has no art for its key, so the provisional key of the
// sheet has no replacement: the read is skipped and the PS2 texels are drawn. Xbox has the variant under
// the same key, so hasReplacement answers for the style: the region is read for real and the variant is
// drawn. The Original frame comes first, so the Xbox frame cannot be skipped by its answer.
bool hdTexVariantOnlyCase(Harness &harness) {
    HdTexRestore restore(harness);
    VariantStyleGuard styleGuard{harness};
    harness.begin();
    applyIconStyle(harness, GsButtonIcons::Original);
    const std::filesystem::path folder = makePartFolder("variant-only", "nearest", true, kHdTexMapGroup);
    if (!writePartArt(folder, 1u, [](uint32_t x, uint32_t y) { return hdTexArt(kHdTexXboxSeed, x, y); },
                      kHdTexXboxGroup)) {
        std::fprintf(stderr, "FAIL: hd texture variant only: the Xbox PNG could not be written\n");
        return false;
    }
    useHdTexPack(harness, folder, false);
    harness.gpu->setResolutionScale(kHdTexScale);
    const PresentationFrame reference = presentLeftoverSheet(harness);
    if (reportBackendError(harness, "hd texture variant only reference"))
        return false;

    useHdTexPack(harness, folder, true);
    harness.gpu->setResolutionScale(kHdTexScale);
    dq8::gfx::SdlGpuStats before = harness.gpu->stats();
    const PresentationFrame original = presentLeftoverSheet(harness);
    if (reportBackendError(harness, "hd texture variant only original"))
        return false;
    if (hdTexRgbDiffers(reference, original) != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant only: Original did not draw the PS2 texels\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureKeyShortcuts == before.hdTextureKeyShortcuts) {
        std::fprintf(stderr, "FAIL: hd texture variant only: Original did not skip the read of its key\n");
        return false;
    }

    applyIconStyle(harness, GsButtonIcons::Xbox);
    before = harness.gpu->stats();
    const PresentationFrame xbox = presentLeftoverSheet(harness);
    if (reportBackendError(harness, "hd texture variant only xbox"))
        return false;
    if (hdTexRectArtMismatches(xbox, kHdTexXboxSeed, 32u, 32u, 0u, 0u, "hd texture variant only xbox") != 0u) {
        std::fprintf(stderr, "FAIL: hd texture variant only: Xbox did not draw the variant of the part read\n");
        return false;
    }
    if (harness.gpu->stats().hdTextureDraws == before.hdTextureDraws) {
        std::fprintf(stderr, "FAIL: hd texture variant only: Xbox drew no replacement\n");
        return false;
    }
    return true;
}

// A sprite that ends inside the scissor's last column and row (scissor ends are inclusive).
// The GS fills that column and row, so the strips that finish them must too. Flat: the whole
// scissor takes the sprite's colour. Textured: the last column takes the texel at the scissor's
// edge sample. Every check runs at 1x, 2x and 4x.
bool spriteFarEdgeCoverageCase(Harness &harness) {
    const uint32_t kFill = rgba(0x20u, 0x40u, 0x60u, 0x80u);
    const uint32_t kSprite = rgba(0xe0u, 0xc0u, 0x40u, 0x80u);
    constexpr uint32_t kLastColumn = 63u;
    constexpr uint32_t kLastRow = 31u;
    constexpr uint32_t kTexBlock = 200u << 5u;
    constexpr uint32_t kTexW = 64u;
    constexpr uint32_t kTexH = 32u;
    const uint32_t scales[] = {1u, 2u, 4u};
    auto nearly = [](uint32_t a, uint32_t b) {
        for (uint32_t shift = 0u; shift < 32u; shift += 8u)
            if (std::abs(static_cast<int>(channel(a, shift)) - static_cast<int>(channel(b, shift))) > 2)
                return false;
        return true;
    };

    // Flat: a fill over the whole scissor, then a sprite that ends 0.25 into pixel 63 and into
    // row 31. It starts at -0.75, so pixel 0 and row 0 are covered in full.
    for (uint32_t scale : scales) {
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        if (harness.gpu->resolutionScale() != scale) {
            std::fprintf(stderr, "FAIL: sprite far edge coverage: asked for %ux\n", scale);
            return false;
        }
        GSDrawState state = baseState();
        state.context.scissor = {0u, kLastColumn, 0u, kLastRow};
        harness.submit(spriteBatch(state, 0.0f, 0.0f, 64.0f, 32.0f, kFill));
        harness.submit(spriteBatch(state, -0.75f, -0.75f, 63.25f, 31.25f, kSprite));
        harness.finish();
        if (reportBackendError(harness, "sprite far edge coverage"))
            return false;
        uint32_t missing = 0u;
        for (uint32_t y = 0u; y <= kLastRow; ++y)
            for (uint32_t x = 0u; x <= kLastColumn; ++x)
                if ((x == kLastColumn || y == kLastRow) && !nearly(harness.gpuPixel(x, y), kSprite))
                    ++missing;
        if (missing != 0u) {
            std::fprintf(stderr, "FAIL: sprite far edge coverage: flat at %ux: %u edge pixels not drawn\n",
                         scale, missing);
            harness.gpu->setResolutionScale(1u);
            return false;
        }
    }

    // Textured: texel column u holds (4u, 0x20, 0x40). The sprite maps one texel per pixel,
    // s = x + 0.75, so the last column's edge sample is s = 63.75, texel 63. A sample one
    // column further (s = 64, wrapping to texel 0) would show a different colour.
    const uint32_t texelEdge = rgba(static_cast<uint8_t>((kLastColumn) * 4u), 0x20u, 0x40u, 0x80u);
    for (uint32_t scale : scales) {
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        for (uint32_t y = 0u; y < kTexH; ++y)
            for (uint32_t x = 0u; x < kTexW; ++x)
                harness.gpu->WriteVram(GS_PSM_CT32, kTexBlock, 1u, x, y,
                                       rgba(static_cast<uint8_t>(x * 4u), 0x20u, 0x40u, 0x80u));
        GSDrawState tex = baseState();
        tex.context.scissor = {0u, kLastColumn, 0u, kLastRow};
        tex.prim.tme = true;
        tex.prim.fst = true;
        tex.context.tex0.tbp0 = kTexBlock;
        tex.context.tex0.tbw = 1u;
        tex.context.tex0.psm = GS_PSM_CT32;
        tex.context.tex0.tw = 6u;
        tex.context.tex0.th = 5u;
        tex.context.tex0.tfx = 1u;
        tex.context.tex0.tcc = 1u;
        tex.textureWidth = static_cast<uint16_t>(kTexW);
        tex.textureHeight = static_cast<uint16_t>(kTexH);
        GSPrimitiveBatch batch = spriteBatch(tex, -0.75f, -0.75f, 63.25f, 31.25f,
                                             rgba(0x80u, 0x80u, 0x80u, 0x80u));
        batch.vertices[0].u = 0u;
        batch.vertices[0].v = 0u;
        batch.vertices[1].u = static_cast<uint16_t>(kTexW * 16u);
        batch.vertices[1].v = static_cast<uint16_t>(kTexH * 16u);
        harness.submit(batch);
        harness.finish();
        if (reportBackendError(harness, "sprite far edge coverage"))
            return false;
        uint32_t wrong = 0u;
        for (uint32_t y = 0u; y <= kLastRow; ++y)
            if (!nearly(harness.gpuPixel(kLastColumn, y), texelEdge))
                ++wrong;
        if (wrong != 0u) {
            std::fprintf(stderr, "FAIL: sprite far edge coverage: textured at %ux: %u column pixels off\n",
                         scale, wrong);
            harness.gpu->setResolutionScale(1u);
            return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    std::printf("sprite far edge coverage: ok\n");
    return true;
}

// The textured edge again, with a texel that varies in both directions: texel (u, v) holds
// (4u, 8v, 0x40, 0x80). The last row must take texel row 31 and the last column texel column 63
// at every scale, so the corner is texel (63, 31). Every check runs at 1x, 2x and 4x.
bool spriteFarEdgeTexelGridCase(Harness &harness) {
    constexpr uint32_t kLastColumn = 63u;
    constexpr uint32_t kLastRow = 31u;
    constexpr uint32_t kTexBlock = 200u << 5u;
    constexpr uint32_t kTexW = 64u;
    constexpr uint32_t kTexH = 32u;
    const uint32_t scales[] = {1u, 2u, 4u};
    auto nearly = [](uint32_t a, uint32_t b) {
        for (uint32_t shift = 0u; shift < 32u; shift += 8u)
            if (std::abs(static_cast<int>(channel(a, shift)) - static_cast<int>(channel(b, shift))) > 2)
                return false;
        return true;
    };
    auto texel = [](uint32_t u, uint32_t v) {
        return rgba(static_cast<uint8_t>(u * 4u), static_cast<uint8_t>(v * 8u), 0x40u, 0x80u);
    };

    for (uint32_t scale : scales) {
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        for (uint32_t y = 0u; y < kTexH; ++y)
            for (uint32_t x = 0u; x < kTexW; ++x)
                harness.gpu->WriteVram(GS_PSM_CT32, kTexBlock, 1u, x, y, texel(x, y));
        GSDrawState tex = baseState();
        tex.context.scissor = {0u, kLastColumn, 0u, kLastRow};
        tex.prim.tme = true;
        tex.prim.fst = true;
        tex.context.tex0.tbp0 = kTexBlock;
        tex.context.tex0.tbw = 1u;
        tex.context.tex0.psm = GS_PSM_CT32;
        tex.context.tex0.tw = 6u;
        tex.context.tex0.th = 5u;
        tex.context.tex0.tfx = 1u;
        tex.context.tex0.tcc = 1u;
        tex.textureWidth = static_cast<uint16_t>(kTexW);
        tex.textureHeight = static_cast<uint16_t>(kTexH);
        GSPrimitiveBatch batch = spriteBatch(tex, -0.75f, -0.75f, 63.25f, 31.25f,
                                             rgba(0x80u, 0x80u, 0x80u, 0x80u));
        batch.vertices[0].u = 0u;
        batch.vertices[0].v = 0u;
        batch.vertices[1].u = static_cast<uint16_t>(kTexW * 16u);
        batch.vertices[1].v = static_cast<uint16_t>(kTexH * 16u);
        harness.submit(batch);
        harness.finish();
        if (reportBackendError(harness, "sprite far edge texel grid")) {
            harness.gpu->setResolutionScale(1u);
            return false;
        }
        uint32_t wrong = 0u;
        for (uint32_t x = 0u; x < kLastColumn; ++x)
            if (!nearly(harness.gpuPixel(x, kLastRow), texel(x, kLastRow)))
                ++wrong;
        for (uint32_t y = 0u; y < kLastRow; ++y)
            if (!nearly(harness.gpuPixel(kLastColumn, y), texel(kLastColumn, y)))
                ++wrong;
        if (!nearly(harness.gpuPixel(kLastColumn, kLastRow), texel(kLastColumn, kLastRow)))
            ++wrong;
        if (wrong != 0u) {
            std::fprintf(stderr, "FAIL: sprite far edge texel grid: textured at %ux: %u edge pixels off\n",
                         scale, wrong);
            harness.gpu->setResolutionScale(1u);
            return false;
        }
    }
    harness.gpu->setResolutionScale(1u);
    std::printf("sprite far edge texel grid: ok\n");
    return true;
}

// Four blur levels, each four 32-pixel sprites that read the frame they write: feedback, linear,
// MODULATE and additive alpha, the shape the fused blur takes. The fused path records one render
// pass per pair of levels, so a chain of four costs two passes at every scale. The second run
// ends the last sprite at x = 127.5, inside column 127, so its edge strips join the blur span.
// Each scene is drawn fused and then unfused (DQ8_GFX_DISABLE_FUSED_BLUR), and the whole surface
// of the two runs must agree within kBlurTolerance per channel. A fused pass that decides coverage
// at the sample point of a texel's centre, instead of the texel's own sample point, leaves row 31
// and column 127 dark at the fractional edges 31.5 and 127.5, and fails here at every scale.
// Skipped when the fused path is off or framebuffer fetch is on, which takes the blur out of this
// path.
bool fusedBlurPassCountCase(Harness &harness) {
    if (const char *disable = std::getenv("DQ8_GFX_DISABLE_FUSED_BLUR");
        disable && *disable && std::strcmp(disable, "0") != 0) {
        std::printf("fused blur pass count: skipped (DQ8_GFX_DISABLE_FUSED_BLUR)\n");
        return true;
    }
#if defined(__aarch64__)
    if (harness.gpu->driverName() == "metal" && !std::getenv("DQ8_GFX_DISABLE_FRAMEBUFFER_FETCH")) {
        std::printf("fused blur pass count: skipped (framebuffer fetch)\n");
        return true;
    }
#endif
    constexpr const char *disableVariable = "DQ8_GFX_DISABLE_FUSED_BLUR";
    // The backend reads the C runtime's environment, so the switch goes through the same calls
    // clearHdTexEnvironment uses. The variable is unset here (the case skipped otherwise).
    const auto setDisabled = [disableVariable](bool disabled) {
#ifdef _WIN32
        _putenv_s(disableVariable, disabled ? "1" : "");
#else
        if (disabled) setenv(disableVariable, "1", 1);
        else unsetenv(disableVariable);
#endif
    };
    struct RestoreEnvironment {
        const char *name;
        ~RestoreEnvironment() {
#ifdef _WIN32
            _putenv_s(name, "");
#else
            unsetenv(name);
#endif
        }
    } restore{disableVariable};
    constexpr uint32_t kRow = 31u;
    constexpr uint32_t kLevels = 4u;
    constexpr uint32_t kBlurTolerance = 2u;
    const uint32_t fill = rgba(0x10u, 0x18u, 0x20u, 0x40u);
    const uint32_t level = rgba(0x40u, 0x40u, 0x40u, 0x80u);

    struct BlurRun {
        uint64_t passes = 0u;
        std::vector<uint32_t> pixels;
    };
    const auto runScene = [&](float lastEdge, uint32_t scale, bool fused) {
        setDisabled(!fused);
        BlurRun run;
        harness.gpu->setResolutionScale(scale);
        harness.begin();
        GSDrawState state = baseState();
        state.context.scissor = {0u, 127u, 0u, static_cast<uint16_t>(kRow)};
        harness.submit(spriteBatch(state, 0.0f, 0.0f, 128.0f, 32.0f, fill));
        harness.gpu->Flush();
        const uint64_t passesBefore = harness.gpu->stats().renderPasses;

        GSDrawState blur = state;
        blur.prim.tme = true;
        blur.prim.fst = true;
        blur.prim.abe = true;
        blur.linearFilter = true;
        blur.textureWidth = static_cast<uint16_t>(128u);
        blur.textureHeight = static_cast<uint16_t>(32u);
        blur.context.alpha = 0x68ull | (0x80ull << 32u);
        blur.context.clamp = 5u;
        blur.context.tex0.tbp0 = kFramePage << 5u;
        blur.context.tex0.tbw = kFrameWidthBlocks;
        blur.context.tex0.psm = GS_PSM_CT32;
        blur.context.tex0.tfx = 0u;
        blur.context.tex0.tcc = 1u;
        for (uint32_t blurLevel = 0u; blurLevel < kLevels; ++blurLevel) {
            for (uint32_t k = 0u; k < 4u; ++k) {
                const float x0 = 32.0f * static_cast<float>(k);
                const float x1 = (k == 3u) ? lastEdge : x0 + 32.0f;
                GSPrimitiveBatch batch = spriteBatch(blur, x0, 0.0f, x1, 31.5f, level);
                batch.vertices[0].u = static_cast<uint16_t>(x0 * 16.0f + 8.0f);
                batch.vertices[0].v = 8u;
                batch.vertices[1].u = static_cast<uint16_t>(x1 * 16.0f + 8.0f);
                batch.vertices[1].v = static_cast<uint16_t>(31.5f * 16.0f + 8.0f);
                harness.submit(batch);
            }
        }
        harness.gpu->Flush();
        run.passes = harness.gpu->stats().renderPasses - passesBefore;
        harness.finish();
        run.pixels.resize(size_t(kSurfaceWidth) * kSurfaceHeight);
        for (uint32_t y = 0u; y < kSurfaceHeight; ++y)
            for (uint32_t x = 0u; x < kSurfaceWidth; ++x)
                run.pixels[size_t(y) * kSurfaceWidth + x] = harness.gpuPixel(x, y);
        return run;
    };
    const auto channelDelta = [](uint32_t a, uint32_t b) {
        uint32_t worst = 0u;
        for (uint32_t shift = 0u; shift < 32u; shift += 8u) {
            const int delta = std::abs(int((a >> shift) & 255u) - int((b >> shift) & 255u));
            worst = std::max(worst, uint32_t(delta));
        }
        return worst;
    };

    uint32_t failures = 0u;
    for (float lastEdge : {128.0f, 127.5f}) {
        for (uint32_t scale : {1u, 2u, 4u}) {
            const BlurRun fused = runScene(lastEdge, scale, true);
            const BlurRun unfused = runScene(lastEdge, scale, false);
            harness.gpu->setResolutionScale(1u);
            if (reportBackendError(harness, "fused blur pass count")) {
                return false;
            }
            // Every configuration runs, so one failing scale does not hide the others.
            if (fused.passes != 2u) {
                std::fprintf(stderr, "FAIL: fused blur pass count: edge=%.1f at %ux: %llu passes, want 2\n",
                             lastEdge, scale, static_cast<unsigned long long>(fused.passes));
                ++failures;
            }
            uint32_t differing = 0u;
            uint32_t worst = 0u;
            for (uint32_t y = 0u; y < kSurfaceHeight; ++y) {
                for (uint32_t x = 0u; x < kSurfaceWidth; ++x) {
                    const size_t index = size_t(y) * kSurfaceWidth + x;
                    const uint32_t delta = channelDelta(fused.pixels[index], unfused.pixels[index]);
                    worst = std::max(worst, delta);
                    if (delta <= kBlurTolerance)
                        continue;
                    if (differing < 4u)
                        std::fprintf(stderr, "  edge=%.1f at %ux: x=%u y=%u fused=%08x unfused=%08x\n",
                                     lastEdge, scale, x, y, fused.pixels[index], unfused.pixels[index]);
                    ++differing;
                }
            }
            std::printf("fused blur pass count: edge=%.1f at %ux: %llu passes fused, %llu unfused, %u pixels differ, worst channel delta %u\n",
                        lastEdge, scale, static_cast<unsigned long long>(fused.passes),
                        static_cast<unsigned long long>(unfused.passes), differing, worst);
            if (differing != 0u) {
                std::fprintf(stderr, "FAIL: fused blur pass count: edge=%.1f at %ux: %u pixels differ from unfused\n",
                             lastEdge, scale, differing);
                ++failures;
            }
        }
    }
    if (failures != 0u) {
        std::fprintf(stderr, "FAIL: fused blur pass count: %u configurations failed\n", failures);
        return false;
    }
    std::printf("fused blur pass count: ok\n");
    return true;
}

// The edge border cut (SdlGpuDisplayOptions::hideEdgeBorder) on each window presentation path. A
// 128 x 64 frame has a one-pixel black frame around a coloured interior. It is shown at 1x with the
// nearest filter, and at 4x with bilinear area downscaling into the same window. The window's
// picture is read back with requestCapture: with the cut on, its four edges show the interior
// colour, which the downscale must not mix with the border; with it off they show the border.
// Each path is checked against its statistic, so the path that ran is the one named.
bool edgeBorderWindowCase() {
    using dq8::gfx::SdlGpuAspect;
    using dq8::gfx::SdlGpuCapture;
    using dq8::gfx::SdlGpuFilter;
    using dq8::gfx::SdlGpuRect;
    std::string error;
    auto backend = dq8::gfx::createSdlGpuBackend(error);
    if (!backend) {
        std::printf("edge border window: skipped (%s)\n", error.c_str());
        return true;
    }
    if (!backend->openWindow("DQ8 edge border test", 256u, 128u, error)) {
        std::printf("edge border window: skipped (%s)\n", error.c_str());
        return true;
    }
    // The backend reads the C runtime's environment, so the switch goes through _putenv_s.
    constexpr const char *disableVariable = "DQ8_GFX_DISABLE_GPU_COMPOSE";
    const auto setGpuCompose = [disableVariable](bool enabled) {
#ifdef _WIN32
        _putenv_s(disableVariable, enabled ? "" : "1");
#else
        if (enabled) unsetenv(disableVariable);
        else setenv(disableVariable, "1", 1);
#endif
    };
    struct RestoreEnvironment {
        const char *name;
        ~RestoreEnvironment() {
#ifdef _WIN32
            _putenv_s(name, "");
#else
            unsetenv(name);
#endif
        }
    } restore{disableVariable};
    const uint32_t interior = rgba(200u, 120u, 40u, 255u);
    const uint32_t black = rgba(0u, 0u, 0u, 255u);
    const auto display = [](uint32_t width, uint32_t height) {
        return (uint64_t(width - 1u) << 32u) | (uint64_t(height - 1u) << 44u);
    };
    const auto buffer = [](uint32_t page, uint32_t psm, uint32_t x, uint32_t y) {
        return uint64_t(page) | (uint64_t(kFrameWidthBlocks) << 9u) |
               (uint64_t(psm) << 15u) | (uint64_t(x) << 32u) | (uint64_t(y) << 43u);
    };
    const auto request = [&](bool dual) {
        GSPresentationRequest r{};
        r.pmode = dual ? 3u : 1u;
        r.smode2 = 0u;
        r.bgcolor = rgba(0u, 0u, 0u, 0u);
        r.dispfb1 = buffer(kFramePage, GS_PSM_CT32, 0u, 0u);
        r.display1 = display(kSurfaceWidth, kSurfaceHeight);
        r.dispfb2 = buffer(kFramePage, GS_PSM_CT32, 0u, 0u);
        r.display2 = display(kSurfaceWidth, kSurfaceHeight);
        return r;
    };
    const auto channelDelta = [](uint32_t a, uint32_t b) {
        uint32_t worst = 0u;
        for (uint32_t shift = 0u; shift < 24u; shift += 8u) {
            const int delta = std::abs(int((a >> shift) & 255u) - int((b >> shift) & 255u));
            worst = std::max(worst, uint32_t(delta));
        }
        return worst;
    };
    const auto pixelAt = [](const SdlGpuCapture &c, uint32_t x, uint32_t y) {
        const uint8_t *p = c.rgba.data() + (size_t(y) * c.width + x) * 4u;
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8u) | (uint32_t(p[2]) << 16u);
    };

    std::vector<uint8_t> vram(kVramBytes);
    backend->Initialize(vram.data(), kVramBytes);
    const auto drawFrame = [&]() {
        const GSDrawState state = baseState();
        backend->Submit(spriteBatch(state, 0.0f, 0.0f, 128.0f, 64.0f, interior));
        backend->Submit(spriteBatch(state, 0.0f, 0.0f, 1.0f, 64.0f, black));
        backend->Submit(spriteBatch(state, 127.0f, 0.0f, 128.0f, 64.0f, black));
        backend->Submit(spriteBatch(state, 0.0f, 0.0f, 128.0f, 1.0f, black));
        backend->Submit(spriteBatch(state, 0.0f, 63.0f, 128.0f, 64.0f, black));
    };

    struct Scenario {
        const char *name;
        uint32_t scale;
        SdlGpuFilter filter;
        bool area;
    };
    const Scenario scenarios[] = {
        {"1x nearest", 1u, SdlGpuFilter::Nearest, false},
        {"4x bilinear area", 4u, SdlGpuFilter::Smooth, true},
    };
    struct Path {
        const char *name;
        bool dual;
        bool gpuCompose;
    };
    const Path paths[] = {
        {"native", false, true},
        {"gpu-composed", true, true},
        {"cpu-composed", true, false},
    };
    uint32_t failures = 0u;
    for (const Scenario &scenario : scenarios) {
        backend->setResolutionScale(scenario.scale);
        // The first presentation applies the scale; it draws nothing.
        setGpuCompose(true);
        backend->Present(request(false));
        for (const Path &path : paths) {
            setGpuCompose(path.gpuCompose);
            SdlGpuRect rectOff{};
            for (const bool hide : {false, true}) {
                dq8::gfx::SdlGpuDisplayOptions options;
                options.aspect = SdlGpuAspect::Stretch;
                options.filter = scenario.filter;
                options.areaDownscale = scenario.area;
                options.hideEdgeBorder = hide;
                backend->setDisplayOptions(options);
                drawFrame();
                SdlGpuCapture shot;
                bool captured = false;
                backend->requestCapture(false, [&](SdlGpuCapture c) {
                    shot = std::move(c);
                    captured = true;
                });
                const dq8::gfx::SdlGpuStats before = backend->stats();
                backend->Present(request(path.dual));
                const dq8::gfx::SdlGpuStats after = backend->stats();
                if (!backend->lastError().empty()) {
                    std::fprintf(stderr, "FAIL: edge border window: backend error: %s\n",
                                 backend->lastError().c_str());
                    return false;
                }
                const bool tookPath = path.dual
                    ? (path.gpuCompose ? after.gpuComposedPresents > before.gpuComposedPresents
                                       : after.composedPresents > before.composedPresents)
                    : after.nativePresents > before.nativePresents;
                const uint32_t w = shot.width, h = shot.height;
                if (!captured || w < 4u || h < 4u || shot.rgba.size() != size_t(w) * h * 4u) {
                    std::fprintf(stderr, "FAIL: edge border %s %s hide=%d: no picture was captured\n",
                                 scenario.name, path.name, hide ? 1 : 0);
                    ++failures;
                    continue;
                }
                const uint32_t edges[] = {pixelAt(shot, 0u, h / 2u), pixelAt(shot, w - 1u, h / 2u),
                                          pixelAt(shot, w / 2u, 0u), pixelAt(shot, w / 2u, h - 1u)};
                const uint32_t centre = pixelAt(shot, w / 2u, h / 2u);
                bool ok = tookPath && channelDelta(centre, interior) <= 2u;
                for (uint32_t edge : edges)
                    ok = ok && (hide ? channelDelta(edge, interior) <= 2u : channelDelta(edge, interior) > 2u);
                if (!hide) rectOff = backend->displayRect();
                else if (!(backend->displayRect() == rectOff)) {
                    std::fprintf(stderr, "FAIL: edge border %s %s: the picture rectangle changed\n",
                                 scenario.name, path.name);
                    ++failures;
                }
                if (!ok) {
                    std::fprintf(stderr,
                                 "FAIL: edge border %s %s hide=%d: path=%d edges=%06x %06x %06x %06x centre=%06x\n",
                                 scenario.name, path.name, hide ? 1 : 0, tookPath ? 1 : 0, edges[0], edges[1],
                                 edges[2], edges[3], centre);
                    ++failures;
                }
            }
        }
    }
    backend->setResolutionScale(1u);
    if (failures != 0u) {
        std::fprintf(stderr, "FAIL: edge border window: %u checks failed\n", failures);
        return false;
    }
    // Every presented game frame is counted, and the time spent showing them and waiting on the
    // GPU and the swapchain is measured.
    const dq8::gfx::SdlGpuPresentTimings timings = backend->presentTimings();
    if (timings.frames == 0u || timings.displayNanos == 0u || timings.swapchainWaitNanos == 0u) {
        std::fprintf(stderr,
                     "FAIL: edge border window: presentation timings frames=%llu displayNanos=%llu "
                     "swapchainWaitNanos=%llu\n",
                     static_cast<unsigned long long>(timings.frames),
                     static_cast<unsigned long long>(timings.displayNanos),
                     static_cast<unsigned long long>(timings.swapchainWaitNanos));
        return false;
    }

    // A window refresh shows the overlay over a stopped game. It draws, but it is not a game
    // frame, and its waits must not reach the timings.
    struct RefreshOverlay : dq8::gfx::SdlGpuOverlay {
        uint32_t renders = 0u;
        bool handleEvent(const SDL_Event &) override { return false; }
        void render(SDL_GPUCommandBuffer *, SDL_GPUTexture *, uint32_t, uint32_t) override {
            ++renders;
        }
        bool wantsFrames() override { return true; }
        bool capturesInput() const override { return false; }
    } refreshOverlay;
    backend->setOverlay(&refreshOverlay);
    const dq8::gfx::SdlGpuPresentTimings before = backend->presentTimings();
    bool pumped = true;
    for (int pump = 0; pump < 5; ++pump) {
        std::this_thread::sleep_for(std::chrono::milliseconds(pump == 0 ? 60 : 20));
        pumped = backend->pumpEvents() && pumped;
    }
    backend->setOverlay(nullptr);
    const dq8::gfx::SdlGpuPresentTimings after = backend->presentTimings();
    if (!pumped || refreshOverlay.renders == 0u || after.frames != before.frames ||
        after.gpuWaitNanos != before.gpuWaitNanos ||
        after.swapchainWaitNanos != before.swapchainWaitNanos) {
        std::fprintf(stderr,
                     "FAIL: edge border window: window refresh pumped=%d renders=%u "
                     "frames %llu -> %llu gpuWaitNanos %llu -> %llu swapchainWaitNanos %llu -> %llu\n",
                     pumped ? 1 : 0, refreshOverlay.renders,
                     static_cast<unsigned long long>(before.frames),
                     static_cast<unsigned long long>(after.frames),
                     static_cast<unsigned long long>(before.gpuWaitNanos),
                     static_cast<unsigned long long>(after.gpuWaitNanos),
                     static_cast<unsigned long long>(before.swapchainWaitNanos),
                     static_cast<unsigned long long>(after.swapchainWaitNanos));
        return false;
    }
    std::printf("edge border window: ok\n");
    return true;
}

// The CRT filter (SdlGpuDisplayOptions::crt) runs over the window's picture. With it off, the picture
// is the plain one: a frame captured twice gives the same bytes, and no CRT step runs. With it on, the
// picture changes and its rectangle does not; a failure shows the plain picture and warns once. The
// hashes depend on the GPU, so they are printed, not compared with fixed values.
bool crtWindowCase() {
    using dq8::gfx::SdlGpuAspect;
    using dq8::gfx::SdlGpuCapture;
    using dq8::gfx::SdlGpuCrtFilter;
    using dq8::gfx::SdlGpuDisplayOptions;
    using dq8::gfx::SdlGpuFilter;
    using dq8::gfx::SdlGpuRect;
    std::string error;
    auto backend = dq8::gfx::createSdlGpuBackend(error);
    if (!backend) {
        std::printf("crt window: skipped (%s)\n", error.c_str());
        return true;
    }
    if (!backend->openWindow("DQ8 CRT test", 1024u, 768u, error)) {
        std::printf("crt window: skipped (%s)\n", error.c_str());
        return true;
    }
    // A 512x256 frame (FBW 8). At 4x it is 2048x1024, larger than the 16:9 picture in the window,
    // so that scenario takes the area downscale.
    constexpr uint32_t kWidth = 512u;
    constexpr uint32_t kHeight = 256u;
    constexpr uint32_t kWidthBlocks = 8u;
    const auto frameState = []() {
        GSDrawState state{};
        state.context.frame = {kFramePage, kWidthBlocks, GS_PSM_CT32, 0u};
        state.context.zbuf = {kDepthPage, GS_PSM_Z32, true};
        state.context.scissor = {0u, static_cast<uint16_t>(kWidth - 1u), 0u,
                                 static_cast<uint16_t>(kHeight - 1u)};
        state.context.test = kDepthAlways;
        state.colclamp = 1u;
        return state;
    };
    const auto frameBuffer = [](uint32_t page, uint32_t widthBlocks) {
        return uint64_t(page) | (uint64_t(widthBlocks) << 9u) | (uint64_t(GS_PSM_CT32) << 15u);
    };
    const auto display = [](uint32_t width, uint32_t height) {
        return (uint64_t(width - 1u) << 32u) | (uint64_t(height - 1u) << 44u);
    };
    const auto request = [&]() {
        GSPresentationRequest r{};
        r.pmode = 1u;
        r.smode2 = 0u;
        r.bgcolor = rgba(0u, 0u, 0u, 0u);
        r.dispfb1 = frameBuffer(kFramePage, kWidthBlocks);
        r.display1 = display(kWidth, kHeight);
        r.dispfb2 = r.dispfb1;
        r.display2 = r.display1;
        return r;
    };

    std::vector<uint8_t> vram(kVramBytes);
    backend->Initialize(vram.data(), kVramBytes);
    const uint32_t interior = rgba(200u, 120u, 40u, 255u);
    const auto drawFrame = [&]() {
        const GSDrawState state = frameState();
        // The edges are not multiples of the scale factors, so each filter leaves its own mark.
        backend->Submit(spriteBatch(state, 0.0f, 0.0f, 512.0f, 256.0f, interior));
        backend->Submit(spriteBatch(state, 67.0f, 45.0f, 199.0f, 163.0f, rgba(40u, 160u, 220u, 255u)));
        backend->Submit(spriteBatch(state, 251.0f, 29.0f, 443.0f, 221.0f, rgba(230u, 230u, 60u, 255u)));
        backend->Submit(spriteBatch(state, 317.0f, 93.0f, 389.0f, 157.0f, rgba(20u, 20u, 20u, 255u)));
        backend->Submit(spriteBatch(state, 130.0f, 0.0f, 133.0f, 256.0f, rgba(255u, 255u, 255u, 255u)));
    };
    // One presented frame: the picture as shown, its rectangle, and the CRT steps it took.
    struct Shown {
        SdlGpuCapture shot;
        SdlGpuRect rect{};
        uint64_t crtFrames = 0u;
        uint64_t crtFallbacks = 0u;
    };
    const auto show = [&](Shown &out) {
        const dq8::gfx::SdlGpuStats before = backend->stats();
        drawFrame();
        bool captured = false;
        backend->requestCapture(false, [&](SdlGpuCapture c) {
            out.shot = std::move(c);
            captured = true;
        });
        backend->Present(request());
        const dq8::gfx::SdlGpuStats after = backend->stats();
        out.rect = backend->displayRect();
        out.crtFrames = after.crtFrames - before.crtFrames;
        out.crtFallbacks = after.crtFallbacks - before.crtFallbacks;
        return captured && backend->lastError().empty() && !out.shot.rgba.empty();
    };
    const auto same = [](const Shown &a, const Shown &b) {
        return a.shot.width == b.shot.width && a.shot.height == b.shot.height &&
               a.shot.rgba == b.shot.rgba && a.rect == b.rect;
    };
    // RGB within one step. Alpha is left out: the filter writes 1.
    const auto closeTo = [](const Shown &a, const Shown &b) {
        if (a.shot.width != b.shot.width || a.shot.height != b.shot.height ||
            a.shot.rgba.size() != b.shot.rgba.size())
            return false;
        for (size_t i = 0; i < a.shot.rgba.size(); ++i)
            if (i % 4u != 3u && std::abs(int(a.shot.rgba[i]) - int(b.shot.rgba[i])) > 1)
                return false;
        return true;
    };
    uint32_t failures = 0u;
    const auto check = [&](bool ok, const char *name, const char *what) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: crt %s: %s\n", name, what);
            ++failures;
        }
        return ok;
    };
    const auto fnv1a = [](const std::vector<uint8_t> &bytes) {
        uint64_t hash = 1469598103934665603ull;
        for (uint8_t byte : bytes) {
            hash ^= byte;
            hash *= 1099511628211ull;
        }
        return hash;
    };

    struct Scenario {
        const char *name;
        uint32_t scale;
        SdlGpuFilter filter;
        bool area;
    };
    const Scenario scenarios[] = {
        {"sharp", 1u, SdlGpuFilter::Sharp, false},
        {"smooth", 1u, SdlGpuFilter::Smooth, false},
        {"nearest", 1u, SdlGpuFilter::Nearest, false},
        {"area 4x", 4u, SdlGpuFilter::Smooth, true},
    };
    for (const Scenario &scenario : scenarios) {
        backend->setResolutionScale(scenario.scale);
        // The first presentation applies the scale; it draws nothing.
        backend->Present(request());
        SdlGpuDisplayOptions options;
        options.aspect = SdlGpuAspect::Wide;
        options.filter = scenario.filter;
        options.areaDownscale = scenario.area;
        backend->setDisplayOptions(options);
        Shown off;
        Shown offAgain;
        if (!check(show(off) && show(offAgain), scenario.name, "no picture was captured"))
            continue;
        check(off.crtFrames == 0u && off.crtFallbacks == 0u && offAgain.crtFrames == 0u &&
                  offAgain.crtFallbacks == 0u,
              scenario.name, "the filter off took a CRT step");
        check(same(off, offAgain), scenario.name, "two captures of the same frame differ");
        std::printf("crt off hash %s: %016llx %ux%u\n", scenario.name,
                    static_cast<unsigned long long>(fnv1a(off.shot.rgba)), off.shot.width, off.shot.height);

        options.crt.filter = SdlGpuCrtFilter::Scanlines;
        backend->setDisplayOptions(options);
        Shown on;
        check(show(on), scenario.name, "no picture was captured with the filter on");
        check(on.crtFrames != 0u && on.crtFallbacks == 0u, scenario.name, "the filter on did not run");
        check(on.rect == off.rect, scenario.name, "the picture rectangle changed with the filter on");
        check(on.shot.rgba != off.shot.rgba, scenario.name, "the filter on left the picture unchanged");
        check(backend->crtResourcesHeldForTests(), scenario.name, "the filter on holds no textures");
        // No lines and no curvature leave the picture as it is, so a shift or a rescale shows.
        options.crt.scanlines = 0;
        options.crt.curvature = 0;
        backend->setDisplayOptions(options);
        Shown neutral;
        check(show(neutral) && neutral.crtFrames != 0u && neutral.rect == off.rect && closeTo(neutral, off),
              scenario.name, "the filter with no lines and no curvature is not the plain picture");

        options.crt.filter = SdlGpuCrtFilter::Off;
        backend->setDisplayOptions(options);
        Shown back;
        check(show(back) && back.crtFrames == 0u && same(back, off), scenario.name,
              "the filter off again is not the first picture");
        check(!backend->crtResourcesHeldForTests(), scenario.name, "the filter off kept its textures");
    }
    backend->setResolutionScale(1u);

    // A failing filter shows the plain picture and warns once. A filter chosen after it gets its own attempt.
    {
        SdlGpuDisplayOptions options;
        options.aspect = SdlGpuAspect::Wide;
        options.filter = SdlGpuFilter::Sharp;
        backend->Present(request());
        backend->setDisplayOptions(options);
        Shown plain;
        check(show(plain), "failure", "no plain picture was captured");

        backend->setCrtFailureForTests(true);
        options.crt.filter = SdlGpuCrtFilter::Scanlines;
        backend->setDisplayOptions(options);
        const uint64_t warningsBefore = backend->stats().crtWarnings;
        Shown failed[3];
        bool shown = true;
        for (Shown &frame : failed)
            shown = show(frame) && shown;
        check(shown, "failure", "no picture was captured with the filter forced to fail");
        check(backend->stats().crtWarnings == warningsBefore + 1u, "failure",
              "the failure did not warn exactly once");
        for (const Shown &frame : failed)
            check(frame.crtFrames == 0u && frame.crtFallbacks == 1u && same(frame, plain), "failure",
                  "a failed frame is not the plain picture");

        backend->setCrtFailureForTests(false);
        options.crt.filter = SdlGpuCrtFilter::Off;
        backend->setDisplayOptions(options);
        Shown offAfter;
        check(show(offAfter) && offAfter.crtFrames == 0u && same(offAfter, plain), "failure",
              "the filter off after the failure is not the plain picture");
        options.crt.filter = SdlGpuCrtFilter::Scanlines;
        backend->setDisplayOptions(options);
        Shown retried;
        check(show(retried) && retried.crtFrames != 0u && retried.crtFallbacks == 0u &&
                  retried.shot.rgba != plain.shot.rgba,
              "failure", "the filter did not get a new attempt when it was chosen again");
        check(backend->stats().crtWarnings == warningsBefore + 1u, "failure",
              "the new attempt warned again");

        // From a failed filter straight to another one.
        backend->setCrtFailureForTests(true);
        options.crt.filter = SdlGpuCrtFilter::Mattias;
        backend->setDisplayOptions(options);
        Shown other;
        check(show(other) && other.crtFallbacks == 1u && same(other, plain) &&
                  backend->stats().crtWarnings == warningsBefore + 2u,
              "failure", "the second failed filter did not warn on its own");
        backend->setCrtFailureForTests(false);
        options.crt.filter = SdlGpuCrtFilter::Scanlines;
        backend->setDisplayOptions(options);
        Shown direct;
        check(show(direct) && direct.crtFrames != 0u && direct.crtFallbacks == 0u &&
                  direct.shot.rgba != plain.shot.rgba,
              "failure", "a filter chosen straight after a failed one did not run");

        // Textures that fail are tried again at a new picture size, not before.
        backend->setCrtTextureFailureForTests(true);
        Shown noTextures;
        check(show(noTextures) && noTextures.crtFallbacks == 1u && same(noTextures, plain) &&
                  backend->stats().crtWarnings == warningsBefore + 3u,
              "failure", "a texture failure did not show the plain picture and warn");
        backend->setCrtTextureFailureForTests(false);
        Shown sameSize;
        check(show(sameSize) && sameSize.crtFrames == 0u && sameSize.crtFallbacks == 1u &&
                  backend->stats().crtWarnings == warningsBefore + 3u,
              "failure", "the textures were retried at the same size");
        options.aspect = SdlGpuAspect::Standard;
        backend->setDisplayOptions(options);
        Shown newSize;
        check(show(newSize) && newSize.crtFrames != 0u && newSize.crtFallbacks == 0u, "failure",
              "the textures were not retried at a new size");
    }

    // A window wider than 4:3 keeps the picture at 4:3 and leaves the bars beside it black, with the
    // filter on. A second backend, since a window keeps the size it opened with.
    backend.reset();
    backend = dq8::gfx::createSdlGpuBackend(error);
    if (!backend || !backend->openWindow("DQ8 CRT bars test", 1280u, 480u, error)) {
        std::fprintf(stderr, "FAIL: crt bars: no window: %s\n", error.c_str());
        return false;
    }
    backend->Initialize(vram.data(), kVramBytes);
    backend->Present(request());
    SdlGpuDisplayOptions bars;
    bars.aspect = SdlGpuAspect::Standard;
    bars.crt.filter = SdlGpuCrtFilter::Scanlines;
    backend->setDisplayOptions(bars);
    drawFrame();
    SdlGpuCapture window;
    bool captured = false;
    backend->requestCapture(true, [&](SdlGpuCapture c) {
        window = std::move(c);
        captured = true;
    });
    backend->Present(request());
    const SdlGpuRect rect = backend->displayRect();
    const dq8::gfx::SdlGpuStats barStats = backend->stats();
    check(barStats.crtFrames != 0u && barStats.crtFallbacks == 0u, "bars", "the filter did not run");
    const bool whole = captured && window.width == 1280u && window.height == 480u &&
                       window.rgba.size() == size_t(1280u) * 480u * 4u;
    const auto rgbAt = [](const SdlGpuCapture &c, uint32_t x, uint32_t y) {
        const uint8_t *p = c.rgba.data() + (size_t(y) * c.width + x) * 4u;
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8u) | (uint32_t(p[2]) << 16u);
    };
    const uint32_t left = rect.x;
    const uint32_t right = rect.x + rect.width;
    check(whole && left > 0u && right < window.width && rect.height == window.height &&
              rect.width * 3u == rect.height * 4u,
          "bars", "the picture is not a 4:3 rectangle inside the wide window");
    bool black = whole;
    for (uint32_t y : {0u, 240u, 479u})
        for (uint32_t x = 0u; whole && x < window.width; ++x)
            if ((x < left || x >= right) && rgbAt(window, x, y) != 0u)
                black = false;
    check(black, "bars", "a bar beside the picture is not black");
    check(whole && rgbAt(window, left + rect.width / 2u, 240u) != 0u, "bars",
          "the picture in the wide window is black");

    if (failures != 0u) {
        std::fprintf(stderr, "FAIL: crt window: %u checks failed\n", failures);
        return false;
    }
    std::printf("crt window: ok\n");
    return true;
}

// --- Anisotropic filter (gs_anisotropy.h, DQ8_ENABLE_ANISO) ---------------------
//
// The reference is a supersampled average: a pixel takes the mean of bilinear texel
// samples over a square, on a kAnisoGrid x kAnisoGrid lattice, with the GS wrap
// applied per texel index. The square is centred on the point the GS samples for the
// pixel. At scale 1 that point is the pixel's integer coordinate (x, y) in the field's
// space and the square is one pixel wide. At scale s the host sub-sample that the
// NEAREST resolve keeps is s/2 device pixels into the native pixel (observed on this
// GPU), which puts the point (s/2)/s native pixels in, and the square is 1/s wide.
// Off takes one bilinear sample at that point, the aliased picture the filter exists
// to improve on a steep plane.

using Anisotropy = dq8::gfx::SdlGpuAnisotropy;

constexpr uint32_t kAnisoTexels = 32u;  // a power of two, as REPEAT needs
constexpr uint32_t kAnisoGrid = 16u;    // supersamples per pixel side in the reference
constexpr uint32_t kWrapRepeatMode = 0u;
constexpr uint32_t kWrapClampMode = 1u;
constexpr uint32_t kWrapRegionClampMode = 2u;
constexpr uint32_t kWrapRegionRepeatMode = 3u;
constexpr uint32_t kAnisoNeutral = 0x80808080u;  // DECAL ignores the vertex colour

struct AnisoTexture {
    std::vector<uint32_t> palette;  // 256 CT32 colours
    std::vector<uint8_t> indices;   // kAnisoTexels^2 texel indices, row-major
};

// Indices 1 and 2 form a 4-texel checker, 3 and 4 are neighbour colours for the tile
// case, and 5 is the colour of the deferred upload. `alpha` gives the checker two alphas.
AnisoTexture checkerTexture(bool alpha = false) {
    AnisoTexture tex;
    tex.palette.assign(256u, 0u);
    tex.palette[1] = rgba(0xf0u, 0x30u, 0x20u, alpha ? 0x80u : 0xffu);
    tex.palette[2] = rgba(0x20u, 0x40u, 0xf0u, alpha ? 0x40u : 0xffu);
    tex.palette[3] = rgba(0x20u, 0xf0u, 0x30u, 0xffu);
    tex.palette[4] = rgba(0xf0u, 0xf0u, 0x20u, 0xffu);
    tex.palette[5] = rgba(0x90u, 0x10u, 0x90u, 0xffu);
    tex.indices.resize(kAnisoTexels * kAnisoTexels);
    for (uint32_t y = 0u; y < kAnisoTexels; ++y)
        for (uint32_t x = 0u; x < kAnisoTexels; ++x)
            tex.indices[y * kAnisoTexels + x] = static_cast<uint8_t>(((x >> 2u) + (y >> 2u)) & 1u ? 1u : 2u);
    return tex;
}

// The checker inside texels 7..21 (the bounds of a sprite reading 8..20) and `outside`
// everywhere else.
AnisoTexture tileTexture(uint8_t outside) {
    AnisoTexture tex = checkerTexture();
    for (uint32_t y = 0u; y < kAnisoTexels; ++y)
        for (uint32_t x = 0u; x < kAnisoTexels; ++x)
            if (x < 7u || x > 21u || y < 7u || y > 21u)
                tex.indices[y * kAnisoTexels + x] = outside;
    return tex;
}

void writeAnisoTexture(Harness &harness, const AnisoTexture &tex) {
    writePaletteTexture(harness, tex.palette, kAnisoTexels, kAnisoTexels,
                        [&tex](uint32_t x, uint32_t y) -> uint32_t {
                            return tex.indices[y * kAnisoTexels + x];
                        });
}

// The GS CLAMP register: WMS and WMT, then the region bounds in texels at bits 4, 14, 24 and 34.
struct AnisoWrap {
    uint32_t wrapU = kWrapRepeatMode;
    uint32_t wrapV = kWrapRepeatMode;
    uint32_t minU = 0u, maxU = 0u, minV = 0u, maxV = 0u;
    uint64_t clampWord() const {
        return uint64_t(wrapU) | (uint64_t(wrapV) << 2u) | (uint64_t(minU) << 4u) |
               (uint64_t(maxU) << 14u) | (uint64_t(minV) << 24u) | (uint64_t(maxV) << 34u);
    }
};

// One texel index through a GS wrap mode, then into the texture, as gs_draw.frag does.
int wrapIndex(int index, uint32_t mode, int regionMin, int regionMax) {
    const int size = static_cast<int>(kAnisoTexels);
    switch (mode) {
    case kWrapClampMode: index = std::clamp(index, 0, size - 1); break;
    case kWrapRegionClampMode: index = std::clamp(index, regionMin, regionMax); break;
    case kWrapRegionRepeatMode: index = (index & regionMin) | regionMax; break;
    default: index = index & (size - 1); break;
    }
    return std::clamp(index, 0, size - 1);
}

std::array<float, 3> colourOf(uint32_t pixel) {
    return {float(pixel & 0xffu), float((pixel >> 8u) & 0xffu), float((pixel >> 16u) & 0xffu)};
}

// The bilinear sample at a texel position, taken as the GS and gs_draw.frag take it.
std::array<float, 3> bilinearAt(const AnisoTexture &tex, const AnisoWrap &wrap, float tu, float tv) {
    const float bu = tu - 0.5f, bv = tv - 0.5f;
    const float floorU = std::floor(bu), floorV = std::floor(bv);
    const int cu = static_cast<int>(floorU), cv = static_cast<int>(floorV);
    const float fu = bu - floorU, fv = bv - floorV;
    const auto fetch = [&](int x, int y) {
        const int wx = wrapIndex(x, wrap.wrapU, int(wrap.minU), int(wrap.maxU));
        const int wy = wrapIndex(y, wrap.wrapV, int(wrap.minV), int(wrap.maxV));
        return colourOf(tex.palette[tex.indices[size_t(wy) * kAnisoTexels + size_t(wx)]]);
    };
    const auto c00 = fetch(cu, cv), c10 = fetch(cu + 1, cv);
    const auto c01 = fetch(cu, cv + 1), c11 = fetch(cu + 1, cv + 1);
    std::array<float, 3> out{};
    for (size_t k = 0u; k < 3u; ++k) {
        const float top = c00[k] + (c10[k] - c00[k]) * fu;
        const float bottom = c01[k] + (c11[k] - c01[k]) * fu;
        out[k] = top + (bottom - top) * fv;
    }
    return out;
}

// Texture coordinates that are affine in screen space, which is how the GS interpolates
// s, t and q. A pixel's texel is (s/q, t/q) times the texture size.
struct AffineStq {
    float s0 = 0.0f, sx = 0.0f, sy = 0.0f;
    float t0 = 0.0f, tx = 0.0f, ty = 0.0f;
    float q0 = 1.0f, qx = 0.0f, qy = 0.0f;
    float s(float x, float y) const { return s0 + sx * x + sy * y; }
    float t(float x, float y) const { return t0 + tx * x + ty * y; }
    float q(float x, float y) const { return q0 + qx * x + qy * y; }
};

// The mean over the square of side `side` whose corner is (px, py), on the kAnisoGrid lattice.
std::array<float, 3> referenceAt(const AnisoTexture &tex, const AnisoWrap &wrap, const AffineStq &field,
                                 float px, float py, float side) {
    std::array<double, 3> sum{};
    for (uint32_t j = 0u; j < kAnisoGrid; ++j) {
        for (uint32_t i = 0u; i < kAnisoGrid; ++i) {
            const float x = px + (float(i) + 0.5f) / float(kAnisoGrid) * side;
            const float y = py + (float(j) + 0.5f) / float(kAnisoGrid) * side;
            const float q = field.q(x, y);
            const auto c = bilinearAt(tex, wrap, field.s(x, y) / q * float(kAnisoTexels),
                                      field.t(x, y) / q * float(kAnisoTexels));
            for (size_t k = 0u; k < 3u; ++k)
                sum[k] += c[k];
        }
    }
    const double n = double(kAnisoGrid) * double(kAnisoGrid);
    return {float(sum[0] / n), float(sum[1] / n), float(sum[2] / n)};
}

// The grazing plane. Its top edge is far (Q 0.25) and its bottom near (Q 1), so at the top
// a pixel's footprint is about 8 texels long along V and 1 along U.
constexpr float kPlaneX0 = 8.0f, kPlaneY0 = 8.0f, kPlaneX1 = 120.0f, kPlaneY1 = 56.0f;
constexpr uint32_t kInnerX0 = 10u, kInnerY0 = 10u, kInnerX1 = 118u, kInnerY1 = 54u;

AffineStq grazingField() {
    AffineStq field;
    field.sx = 1.0f / 128.0f;  // s = x / 128
    field.t0 = 1.0f;           // t = 1, so texel V = 32 / q
    field.q0 = 0.125f;         // q = 0.125 + y / 64
    field.qy = 1.0f / 64.0f;
    return field;
}

struct AnisoFrame {
    std::vector<uint32_t> pixels;  // kSurfaceWidth x kSurfaceHeight at native size
    uint64_t draws = 0u;           // the backend's anisotropicDraws for the frame
};

// The state the filter takes: an indexed texture through a linear filter, STQ, and a depth
// test that is not ALWAYS.
GSDrawState anisoState(const AnisoWrap &wrap) {
    GSDrawState state = paletteState(kAnisoTexels, kAnisoTexels);
    state.prim.fst = false;
    state.linearFilter = true;
    state.context.test = kDepthGEqual;
    state.context.clamp = wrap.clampWord();
    return state;
}

void setAnisotropy(Harness &harness, Anisotropy level) {
    dq8::gfx::SdlGpuDisplayOptions options = harness.gpu->displayOptions();
    options.anisotropy = level;
    harness.gpu->setDisplayOptions(options);
}

// Returns the filter to Off, and the scale to native, when a case ends.
struct AnisoOffOnExit {
    explicit AnisoOffOnExit(Harness &h) : harness(h) {}
    ~AnisoOffOnExit() {
        setAnisotropy(harness, Anisotropy::Off);
        harness.gpu->setResolutionScale(1u);
    }
    Harness &harness;
};

void beginAnisoFrame(Harness &harness, Anisotropy level, uint32_t scale, const AnisoTexture &tex) {
    setAnisotropy(harness, level);
    harness.gpu->setResolutionScale(scale);
    harness.begin();
    writeAnisoTexture(harness, tex);
}

AnisoFrame finishFrame(Harness &harness) {
    harness.finish();
    AnisoFrame frame;
    frame.pixels.resize(size_t(kSurfaceWidth) * kSurfaceHeight);
    for (uint32_t y = 0u; y < kSurfaceHeight; ++y)
        for (uint32_t x = 0u; x < kSurfaceWidth; ++x)
            frame.pixels[size_t(y) * kSurfaceWidth + x] = harness.gpuPixel(x, y);
    frame.draws = harness.gpu->stats().anisotropicDraws;
    return frame;
}

// Mean absolute error per colour channel over the rows [yFrom, yTo) of the inner area of the
// grazing plane, or -1 when a pixel there is empty. At `scale` the reference square is the
// pixel's sample square (see the header): side 1/scale, its corner half a side before the
// sample point.
double bandError(const std::vector<uint32_t> &pixels, const AnisoTexture &tex, const AnisoWrap &wrap,
                 const AffineStq &field, uint32_t scale, uint32_t yFrom, uint32_t yTo) {
    double total = 0.0;
    uint64_t samples = 0u;
    const float side = 1.0f / float(scale);
    const float subSample = float(scale / 2u) / float(scale);  // the NEAREST resolve's sub-sample
    for (uint32_t y = yFrom; y < yTo; ++y) {
        for (uint32_t x = kInnerX0; x < kInnerX1; ++x) {
            const uint32_t got = pixels[size_t(y) * kSurfaceWidth + x];
            if ((got & 0x00ffffffu) == 0u)
                return -1.0;
            const auto want = referenceAt(tex, wrap, field, float(x) + subSample - 0.5f * side,
                                          float(y) + subSample - 0.5f * side, side);
            for (uint32_t k = 0u; k < 3u; ++k)
                total += std::fabs(float(channel(got, 8u * k)) - want[k]);
            samples += 3u;
        }
    }
    return total / double(samples);
}

// The whole inner area of the grazing plane.
double planeError(const std::vector<uint32_t> &pixels, const AnisoTexture &tex, const AnisoWrap &wrap,
                  const AffineStq &field, uint32_t scale) {
    return bandError(pixels, tex, wrap, field, scale, kInnerY0, kInnerY1);
}

GSVertex stqVertex(float x, float y, float s, float t, float q, uint32_t color) {
    GSVertex result = vertex(x, y, 1u, color);
    result.s = s;
    result.t = t;
    result.q = q;
    return result;
}

GSVertex stqCorner(const AffineStq &field, float x, float y) {
    return stqVertex(x, y, field.s(x, y), field.t(x, y), field.q(x, y), kAnisoNeutral);
}

GSPrimitiveBatch stqTriangle(const GSDrawState &state, const GSVertex &a, const GSVertex &b,
                             const GSVertex &c) {
    GSPrimitiveBatch batch{};
    batch.vertexCount = 3u;
    batch.vertices = {a, b, c};
    batch.state = state;
    batch.state.prim.type = GS_PRIM_TRIANGLE;
    return batch;
}

// Two triangles over the screen rectangle [x0,x1) x [y0,y1), each corner taking the field.
void submitStqQuad(Harness &harness, const GSDrawState &state, const AffineStq &field,
                   float x0, float y0, float x1, float y1) {
    const GSVertex a = stqCorner(field, x0, y0), b = stqCorner(field, x1, y0);
    const GSVertex c = stqCorner(field, x1, y1), d = stqCorner(field, x0, y1);
    harness.gpu->Submit(stqTriangle(state, a, b, c));
    harness.gpu->Submit(stqTriangle(state, a, c, d));
}

struct PlaneRun {
    double error = -1.0;
    uint64_t draws = 0u;
    bool ok = false;
    std::vector<uint32_t> pixels;
};

PlaneRun runPlane(Harness &harness, const char *caseName, Anisotropy level, uint32_t scale,
                  const AnisoTexture &tex, const AnisoWrap &wrap, const AffineStq &field) {
    PlaneRun run;
    beginAnisoFrame(harness, level, scale, tex);
    submitStqQuad(harness, anisoState(wrap), field, kPlaneX0, kPlaneY0, kPlaneX1, kPlaneY1);
    const AnisoFrame frame = finishFrame(harness);
    harness.gpu->setResolutionScale(1u);
    if (reportBackendError(harness, caseName))
        return run;
    run.draws = frame.draws;
    run.pixels = frame.pixels;
    run.error = planeError(frame.pixels, tex, wrap, field, scale);
    if (run.error < 0.0) {
        std::fprintf(stderr, "FAIL: %s: an empty pixel inside the plane (level %d, scale %u)\n",
                     caseName, static_cast<int>(level), scale);
        return run;
    }
    run.ok = true;
    return run;
}

struct AnisoRect {
    uint32_t x0, y0, x1, y1;
};

// Pixels of `a` and `b` that differ in `rect`. `drawn` counts the non-empty pixels of `a`.
uint32_t mismatches(const AnisoFrame &a, const AnisoFrame &b, AnisoRect rect, uint32_t &drawn) {
    uint32_t differing = 0u;
    drawn = 0u;
    for (uint32_t y = rect.y0; y < rect.y1; ++y) {
        for (uint32_t x = rect.x0; x < rect.x1; ++x) {
            const size_t i = size_t(y) * kSurfaceWidth + x;
            if (a.pixels[i] != b.pixels[i])
                ++differing;
            if (a.pixels[i] != 0u)
                ++drawn;
        }
    }
    return differing;
}

// The grazing plane at every filter level: each level must draw both triangles, Off must
// draw none, and 16x must sit closer to the reference than Off.
bool anisoGrazingCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    const AffineStq field = grazingField();
    const AnisoWrap wrap{};
    const Anisotropy levels[] = {Anisotropy::Off, Anisotropy::X2, Anisotropy::X4, Anisotropy::X8,
                                 Anisotropy::X16};
    PlaneRun runs[5];
    for (size_t i = 0u; i < 5u; ++i) {
        runs[i] = runPlane(harness, "anisotropic grazing", levels[i], 1u, tex, wrap, field);
        if (!runs[i].ok)
            return false;
    }
    std::printf("anisotropic grazing: MAE off=%.2f 2x=%.2f 4x=%.2f 8x=%.2f 16x=%.2f draws off=%llu 16x=%llu\n",
                runs[0].error, runs[1].error, runs[2].error, runs[3].error, runs[4].error,
                static_cast<unsigned long long>(runs[0].draws),
                static_cast<unsigned long long>(runs[4].draws));
    for (size_t i = 0u; i < 5u; ++i) {
        const uint64_t expected = i == 0u ? 0u : 2u;
        if (runs[i].draws != expected) {
            std::fprintf(stderr, "FAIL: anisotropic grazing: level %zu drew %llu filtered triangles, want %llu\n",
                         i, static_cast<unsigned long long>(runs[i].draws),
                         static_cast<unsigned long long>(expected));
            return false;
        }
    }
    if (!(runs[4].error < runs[0].error)) {
        std::fprintf(stderr, "FAIL: anisotropic grazing: 16x (%.2f) is not closer to the reference than off (%.2f)\n",
                     runs[4].error, runs[0].error);
        return false;
    }
    return true;
}

// The same plane at 2x, 4x and 8x resolution, each against its own reference (planeError).
// 16x must be closer than Off at 2x and 4x. At 8x a device pixel is a sub-texel footprint,
// so the filter takes the plain bilinear sample nearly everywhere and 16x may only match Off.
bool anisoScaleCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    const AffineStq field = grazingField();
    const AnisoWrap wrap{};
    for (const uint32_t scale : {2u, 4u, 8u}) {
        const PlaneRun off = runPlane(harness, "anisotropic scale", Anisotropy::Off, scale, tex, wrap, field);
        const PlaneRun on = runPlane(harness, "anisotropic scale", Anisotropy::X16, scale, tex, wrap, field);
        if (!off.ok || !on.ok)
            return false;
        uint32_t differing = 0u;
        for (size_t i = 0u; i < off.pixels.size(); ++i)
            if (off.pixels[i] != on.pixels[i])
                ++differing;
        std::printf("anisotropic scale %ux: MAE off=%.2f 16x=%.2f differing pixels=%u draws off=%llu 16x=%llu\n",
                    scale, off.error, on.error, differing, static_cast<unsigned long long>(off.draws),
                    static_cast<unsigned long long>(on.draws));
        if (off.draws != 0u || on.draws != 2u) {
            std::fprintf(stderr, "FAIL: anisotropic scale %ux: draws off=%llu 16x=%llu, want 0 and 2\n", scale,
                         static_cast<unsigned long long>(off.draws), static_cast<unsigned long long>(on.draws));
            return false;
        }
        // At 8x the two tie; software rasterisers differ by rounding only.
        const bool closer = scale == 8u ? on.error <= off.error + 0.01 : on.error < off.error;
        if (!closer) {
            std::fprintf(stderr, "FAIL: anisotropic scale %ux: 16x (%.2f) is not %s off (%.2f)\n", scale,
                         on.error, scale == 8u ? "within" : "closer than", off.error);
            return false;
        }
    }
    return true;
}

// A plane enlarged 2x: a pixel spans half a texel, so the footprint stays under one texel
// and the filter must take the plain bilinear sample. The picture must equal Off.
bool anisoFrontalCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    AffineStq field;
    field.sx = 1.0f / 64.0f;  // s = x / 64: half a texel per pixel
    field.ty = 1.0f / 64.0f;  // t = y / 64
    const AnisoWrap wrap{};
    beginAnisoFrame(harness, Anisotropy::Off, 1u, tex);
    submitStqQuad(harness, anisoState(wrap), field, 8.0f, 8.0f, 56.0f, 56.0f);
    const AnisoFrame off = finishFrame(harness);
    beginAnisoFrame(harness, Anisotropy::X16, 1u, tex);
    submitStqQuad(harness, anisoState(wrap), field, 8.0f, 8.0f, 56.0f, 56.0f);
    const AnisoFrame on = finishFrame(harness);
    if (reportBackendError(harness, "anisotropic frontal"))
        return false;
    uint32_t drawn = 0u;
    const uint32_t differing = mismatches(off, on, {8u, 8u, 56u, 56u}, drawn);
    std::printf("anisotropic frontal: drawn=%u differing=%u draws 16x=%llu\n", drawn, differing,
                static_cast<unsigned long long>(on.draws));
    if (drawn != 48u * 48u || differing != 0u) {
        std::fprintf(stderr, "FAIL: anisotropic frontal: %u of %u pixels differ from Off\n", differing, drawn);
        return false;
    }
    return true;
}

// FST coordinates are not STQ, so the filter does not apply: a sprite and a triangle read
// with FST must be the same at 16x as at Off, and draw nothing anisotropically.
bool anisoFstCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    const auto render = [&](Anisotropy level) {
        beginAnisoFrame(harness, level, 1u, tex);
        GSDrawState state = anisoState(AnisoWrap{});
        state.prim.fst = true;
        harness.gpu->Submit(texelSprite(state, 8.0f, 8.0f, 40.0f, 40.0f, 16.0f, 16.0f));
        GSPrimitiveBatch triangle = triangleBatch(state, 60.0f, 8.0f, 120.0f, 8.0f, 120.0f, 56.0f,
                                                  kAnisoNeutral);
        triangle.vertices[1].u = static_cast<uint16_t>(256u);
        triangle.vertices[2].u = static_cast<uint16_t>(256u);
        triangle.vertices[2].v = static_cast<uint16_t>(256u);
        harness.gpu->Submit(triangle);
        return finishFrame(harness);
    };
    const AnisoFrame off = render(Anisotropy::Off);
    const AnisoFrame on = render(Anisotropy::X16);
    if (reportBackendError(harness, "anisotropic fst"))
        return false;
    uint32_t drawn = 0u;
    const uint32_t differing = mismatches(off, on, {0u, 0u, kSurfaceWidth, kSurfaceHeight}, drawn);
    std::printf("anisotropic fst: drawn=%u differing=%u draws off=%llu 16x=%llu\n", drawn, differing,
                static_cast<unsigned long long>(off.draws), static_cast<unsigned long long>(on.draws));
    if (drawn == 0u || differing != 0u || off.draws != 0u || on.draws != 0u) {
        std::fprintf(stderr, "FAIL: anisotropic fst: differing=%u draws 16x=%llu, want 0 and 0\n", differing,
                     static_cast<unsigned long long>(on.draws));
        return false;
    }
    return true;
}

// A small grazing quad reads texels 8..20 of a texture whose other texels are a contrasting
// colour. The taps stop at the sprite's bounds (texels 7..21), so the quad must not change
// when those outside texels change. A REPEAT quad first makes the cache hold the whole
// texture, so an outside texel that a tap reads would show.
bool anisoTileCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    AffineStq field;
    field.s0 = -0.0625f;   // s = x / 64 - 1/16: texel U 8 at x 20, 20 at x 44
    field.sx = 1.0f / 64.0f;
    field.t0 = -2.5625f;   // t = 3y / 32 - 82 / 32: texel V 8 at y 30, 20 at y 34
    field.ty = 3.0f / 32.0f;
    const AnisoWrap clamp{kWrapClampMode, kWrapClampMode};
    const auto render = [&](Anisotropy level, uint8_t outside) {
        beginAnisoFrame(harness, level, 1u, tileTexture(outside));
        submitStqQuad(harness, anisoState(AnisoWrap{}), grazingField(), 0.0f, 0.0f, 6.0f, 6.0f);
        submitStqQuad(harness, anisoState(clamp), field, 20.0f, 30.0f, 44.0f, 34.0f);
        return finishFrame(harness);
    };
    const AnisoFrame onA = render(Anisotropy::X16, 3u);
    const AnisoFrame onB = render(Anisotropy::X16, 4u);
    const AnisoFrame offA = render(Anisotropy::Off, 3u);
    const AnisoFrame offB = render(Anisotropy::Off, 4u);
    if (reportBackendError(harness, "anisotropic tile"))
        return false;
    const AnisoRect quad{20u, 30u, 44u, 34u};
    // The control: the REPEAT quad reads every texel, so the outside texels must show there.
    // Without that, equal quads would prove nothing about the bounds.
    const AnisoRect control{0u, 0u, 6u, 6u};
    uint32_t drawnOn = 0u, drawnOff = 0u, drawnControl = 0u;
    const uint32_t differingOn = mismatches(onA, onB, quad, drawnOn);
    const uint32_t differingOff = mismatches(offA, offB, quad, drawnOff);
    const uint32_t controlDiffering = mismatches(onA, onB, control, drawnControl);
    std::printf("anisotropic tile: drawn=%u differing 16x=%u off=%u control=%u draws 16x=%llu/%llu off=%llu\n",
                drawnOn, differingOn, differingOff, controlDiffering, static_cast<unsigned long long>(onA.draws),
                static_cast<unsigned long long>(onB.draws), static_cast<unsigned long long>(offA.draws));
    if (controlDiffering == 0u) {
        std::fprintf(stderr, "FAIL: anisotropic tile: the control shows no outside texel, the check proves nothing\n");
        return false;
    }
    if (drawnOn == 0u || drawnOff == 0u || differingOn != 0u || differingOff != 0u || onA.draws != 4u ||
        onB.draws != 4u || offA.draws != 0u) {
        std::fprintf(stderr, "FAIL: anisotropic tile: the quad depends on texels outside its bounds\n");
        return false;
    }
    return true;
}

// The wrap cases' texture: the checker with one more term, bit 4 of the texel column. The plain
// checker repeats every 16 texels, so REGION_REPEAT (an offset of 16 for the masked texels)
// would draw exactly as REPEAT does.
AnisoTexture wrapTexture() {
    AnisoTexture tex = checkerTexture();
    for (uint32_t y = 0u; y < kAnisoTexels; ++y)
        for (uint32_t x = 0u; x < kAnisoTexels; ++x)
            tex.indices[y * kAnisoTexels + x] =
                static_cast<uint8_t>((((x >> 2u) + (y >> 2u) + (x >> 4u)) & 1u) ? 1u : 2u);
    return tex;
}

// The wrap plane. Its texel V runs from 6 at the bottom to 120 at the top, so the top rows
// pass the texture's edge at 31 (CLAMP and REPEAT differ there) and the region's bounds, and
// the texels of the region and the wrap are all read. The footprint is up to 47.5 texels
// along V. (The grazing plane has V from 32 up, so CLAMP and REGION_* would read one edge texel.)
AffineStq wrapField() {
    AffineStq field;
    field.sx = 1.0f / 2560.0f;                   // s = x / 2560: texel U from 2 to 30 at the top
    field.t0 = 0.1875f;                          // t = 3/16, so texel V = 6 / q
    field.q0 = 0.05f - 8.0f * (0.95f / 48.0f);   // q = 0.05 at y = 8 and 1 at y = 56
    field.qy = 0.95f / 48.0f;
    return field;
}

// Each GS wrap mode on the wrap plane: the taps must wrap, clamp or repeat within the region
// as the GS does, so 16x stays closer to the reference than Off.
bool anisoWrapCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = wrapTexture();
    const AffineStq field = wrapField();
    const AnisoWrap variants[] = {
        {kWrapRepeatMode, kWrapRepeatMode},
        {kWrapClampMode, kWrapClampMode},
        {kWrapRegionClampMode, kWrapRegionClampMode, 4u, 20u, 4u, 20u},
        {kWrapRegionRepeatMode, kWrapRegionRepeatMode, 0x0fu, 0x10u, 0x0fu, 0x10u},
    };
    const char *names[] = {"REPEAT", "CLAMP", "REGION_CLAMP", "REGION_REPEAT"};
    // Every mode runs, so a failing mode does not hide the others.
    bool ok = true;
    PlaneRun repeatOff;
    for (size_t i = 0u; i < 4u; ++i) {
        const PlaneRun off = runPlane(harness, "anisotropic wrap", Anisotropy::Off, 1u, tex, variants[i], field);
        const PlaneRun on = runPlane(harness, "anisotropic wrap", Anisotropy::X16, 1u, tex, variants[i], field);
        if (!off.ok || !on.ok)
            return false;
        if (i == 0u)
            repeatOff = off;
        if (i == 1u || i == 3u) {
            // The controls: CLAMP and REGION_REPEAT must draw differently from REPEAT here,
            // or those modes are not tested.
            uint32_t differing = 0u;
            for (size_t p = 0u; p < off.pixels.size(); ++p)
                if (off.pixels[p] != repeatOff.pixels[p])
                    ++differing;
            std::printf("anisotropic wrap control: REPEAT and %s differ in %u pixels (Off)\n", names[i], differing);
            if (differing == 0u) {
                std::fprintf(stderr, "FAIL: anisotropic wrap: %s draws as REPEAT, the case proves nothing\n", names[i]);
                ok = false;
            }
        }
        std::printf("anisotropic wrap %s: MAE off=%.2f 16x=%.2f draws 16x=%llu\n", names[i], off.error,
                    on.error, static_cast<unsigned long long>(on.draws));
        if (off.draws != 0u || on.draws != 2u) {
            std::fprintf(stderr, "FAIL: anisotropic wrap %s: draws off=%llu 16x=%llu, want 0 and 2\n", names[i],
                         static_cast<unsigned long long>(off.draws), static_cast<unsigned long long>(on.draws));
            ok = false;
        }
        if (!(on.error < off.error)) {
            std::fprintf(stderr, "FAIL: anisotropic wrap %s: 16x (%.2f) is not closer than off (%.2f)\n",
                         names[i], on.error, off.error);
            ok = false;
        }
    }
    return ok;
}

// The filter changes colour only: each pixel's alpha at 16x equals its alpha at Off.
bool anisoAlphaCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture(true);
    const AffineStq field = grazingField();
    const AnisoWrap wrap{};
    beginAnisoFrame(harness, Anisotropy::Off, 1u, tex);
    submitStqQuad(harness, anisoState(wrap), field, kPlaneX0, kPlaneY0, kPlaneX1, kPlaneY1);
    const AnisoFrame off = finishFrame(harness);
    beginAnisoFrame(harness, Anisotropy::X16, 1u, tex);
    submitStqQuad(harness, anisoState(wrap), field, kPlaneX0, kPlaneY0, kPlaneX1, kPlaneY1);
    const AnisoFrame on = finishFrame(harness);
    if (reportBackendError(harness, "anisotropic alpha"))
        return false;
    uint32_t differentAlpha = 0u, differentColour = 0u;
    for (size_t i = 0u; i < off.pixels.size(); ++i) {
        if ((off.pixels[i] >> 24u) != (on.pixels[i] >> 24u))
            ++differentAlpha;
        if ((off.pixels[i] & 0x00ffffffu) != (on.pixels[i] & 0x00ffffffu))
            ++differentColour;
    }
    std::printf("anisotropic alpha: differing alpha=%u differing colour=%u draws 16x=%llu\n", differentAlpha,
                differentColour, static_cast<unsigned long long>(on.draws));
    if (differentAlpha != 0u || differentColour == 0u || on.draws != 2u) {
        std::fprintf(stderr, "FAIL: anisotropic alpha: alpha differs %u pixels, colour differs %u, draws %llu\n",
                     differentAlpha, differentColour, static_cast<unsigned long long>(on.draws));
        return false;
    }
    return true;
}

// The level changes between two draws of one state while the first is still in the open
// batch. The second draw must take the level it was submitted with, in every direction
// between Off, 4x and 16x.
bool anisoMidBatchCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    const AffineStq field = grazingField();
    const GSDrawState state = anisoState(AnisoWrap{});
    const auto leftPlane = [&]() {
        submitStqQuad(harness, state, field, 4.0f, 8.0f, 60.0f, 56.0f);
    };
    const auto rightPlane = [&]() {
        submitStqQuad(harness, state, field, 68.0f, 8.0f, 124.0f, 56.0f);
    };
    const auto alone = [&](Anisotropy level) {
        beginAnisoFrame(harness, level, 1u, tex);
        rightPlane();
        return finishFrame(harness);
    };
    const auto mixed = [&](Anisotropy first, Anisotropy second) {
        beginAnisoFrame(harness, first, 1u, tex);
        leftPlane();
        setAnisotropy(harness, second);
        rightPlane();
        return finishFrame(harness);
    };
    const AnisoFrame offAlone = alone(Anisotropy::Off);
    const AnisoFrame x4Alone = alone(Anisotropy::X4);
    const AnisoFrame onAlone = alone(Anisotropy::X16);
    const AnisoFrame onThenOff = mixed(Anisotropy::X16, Anisotropy::Off);
    const AnisoFrame offThenOn = mixed(Anisotropy::Off, Anisotropy::X16);
    const AnisoFrame onThenX4 = mixed(Anisotropy::X16, Anisotropy::X4);
    const AnisoFrame x4ThenOn = mixed(Anisotropy::X4, Anisotropy::X16);
    if (reportBackendError(harness, "anisotropic mid-batch"))
        return false;
    const AnisoRect right{64u, 0u, kSurfaceWidth, kSurfaceHeight};
    uint32_t drawnOnOff = 0u, drawnOffOn = 0u, drawnOnX4 = 0u, drawnX4On = 0u, drawnControl = 0u;
    const uint32_t differingOnOff = mismatches(onThenOff, offAlone, right, drawnOnOff);
    const uint32_t differingOffOn = mismatches(offThenOn, onAlone, right, drawnOffOn);
    const uint32_t differingOnX4 = mismatches(onThenX4, x4Alone, right, drawnOnX4);
    const uint32_t differingX4On = mismatches(x4ThenOn, onAlone, right, drawnX4On);
    // The control: the level must change the right plane at all, or matching proves nothing.
    // 4x and 16x must differ there too, or the 4x cases prove nothing.
    const uint32_t controlDiffering = mismatches(onAlone, offAlone, right, drawnControl);
    uint32_t drawnControlX4 = 0u;
    const uint32_t controlX4 = mismatches(x4Alone, onAlone, right, drawnControlX4);
    std::printf("anisotropic mid-batch: 16x->off differing=%u draws=%llu; off->16x differing=%u draws=%llu; "
                "16x->4x differing=%u draws=%llu; 4x->16x differing=%u draws=%llu; "
                "control (16x vs off alone) differing=%u; control (4x vs 16x alone) differing=%u\n",
                differingOnOff, static_cast<unsigned long long>(onThenOff.draws), differingOffOn,
                static_cast<unsigned long long>(offThenOn.draws), differingOnX4,
                static_cast<unsigned long long>(onThenX4.draws), differingX4On,
                static_cast<unsigned long long>(x4ThenOn.draws), controlDiffering, controlX4);
    if (controlDiffering == 0u || controlX4 == 0u || drawnOnOff == 0u || drawnOffOn == 0u ||
        drawnOnX4 == 0u || drawnX4On == 0u) {
        std::fprintf(stderr, "FAIL: anisotropic mid-batch: the level does not change the plane, the check proves nothing\n");
        return false;
    }
    if (differingOnOff != 0u || differingOffOn != 0u || differingOnX4 != 0u || differingX4On != 0u ||
        onThenOff.draws != 2u || offThenOn.draws != 2u || onThenX4.draws != 4u || x4ThenOn.draws != 4u) {
        std::fprintf(stderr, "FAIL: anisotropic mid-batch: a draw after the level change took the old level\n");
        return false;
    }
    return true;
}

// A host upload of one index into the texture rectangle at (x0, y0), w x h, as a transfer.
void uploadIndexRect(Harness &harness, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint8_t index) {
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = kSmoothTextureBlock;
    command.bitbltbuf.dbw = 1u;
    command.bitbltbuf.dpsm = GS_PSM_T8;
    command.trxpos.dsax = static_cast<uint16_t>(x0);
    command.trxpos.dsay = static_cast<uint16_t>(y0);
    command.trxreg.rrw = static_cast<uint16_t>(w);
    command.trxreg.rrh = static_cast<uint16_t>(h);
    const std::vector<uint8_t> payload(size_t(w) * h, index);
    harness.gpu->BeginTransfer(command);
    for (size_t offset = 0u; offset < payload.size();) {
        const size_t count = std::min<size_t>(71u, payload.size() - offset);
        harness.gpu->UploadImage(payload.data() + offset, static_cast<uint32_t>(count));
        offset += count;
    }
}

// A host upload between two identical quads, into texel rows 19 to 31, which lie past the first
// quad's texel rectangle along V, the direction the taps run. The first quad spans V 2 to 17
// (rows 30 to 31.25), so its rectangle is V 1 to 18. Row 31 has V 14: its taps without the limit
// run 12 texels along V, from 8.5 to 19.5, and read texel 19, which the upload changed. With the
// limit they run from 9.875 to 18.125 and read no texel past 18, so the second quad must match
// the first. The second quad is drawn after the upload, so an unlimited read would see the
// uploaded texels. The control draws the same quads REPEAT with no limit: row 31 must show the
// upload, which is what the unlimited taps read.
bool anisoDeferredUploadCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    // Texel U = x / 2 - 8 and V = 12 y - 358: row 30 is V 2 and row 31 is V 14. The second quad
    // is the same texels 20 rows lower.
    AffineStq first;
    first.s0 = -0.25f;
    first.sx = 1.0f / 64.0f;
    first.t0 = -11.1875f;
    first.ty = 0.375f;
    AffineStq second = first;
    second.t0 -= 20.0f * second.ty;
    const AnisoWrap clamp{kWrapClampMode, kWrapClampMode};
    const AnisoWrap repeat{};
    // The upload covers texel rows 19 to 31 across the whole width, between the two quads.
    const auto render = [&](const AnisoWrap &wrap) {
        beginAnisoFrame(harness, Anisotropy::X16, 1u, tex);
        submitStqQuad(harness, anisoState(wrap), first, 20.0f, 30.0f, 44.0f, 31.25f);
        uploadIndexRect(harness, 0u, 19u, 32u, 13u, 5u);
        submitStqQuad(harness, anisoState(wrap), second, 20.0f, 50.0f, 44.0f, 51.25f);
        return finishFrame(harness);
    };
    // Rows y and y + 20 of the same frame, for y from yFrom up to yTo, over columns 20 to 43.
    const auto compare = [](const AnisoFrame &frame, uint32_t yFrom, uint32_t yTo, uint32_t &drawn) {
        uint32_t differing = 0u;
        drawn = 0u;
        for (uint32_t y = yFrom; y < yTo; ++y) {
            for (uint32_t x = 20u; x < 44u; ++x) {
                const uint32_t a = frame.pixels[size_t(y) * kSurfaceWidth + x];
                const uint32_t b = frame.pixels[size_t(y + 20u) * kSurfaceWidth + x];
                if (a != b)
                    ++differing;
                if (a != 0u)
                    ++drawn;
            }
        }
        return differing;
    };
    const AnisoFrame frame = render(clamp);
    const AnisoFrame control = render(repeat);
    if (reportBackendError(harness, "anisotropic deferred upload"))
        return false;
    uint32_t drawn = 0u, drawnControl = 0u, drawnControlRow30 = 0u;
    const uint32_t differing = compare(frame, 30u, 32u, drawn);
    const uint32_t controlDiffering = compare(control, 31u, 32u, drawnControl);
    const uint32_t controlRow30 = compare(control, 30u, 31u, drawnControlRow30);
    std::printf("anisotropic deferred upload: drawn=%u differing=%u draws=%llu; "
                "control (REPEAT, no limit) row 31 differing=%u, row 30 differing=%u\n",
                drawn, differing, static_cast<unsigned long long>(frame.draws), controlDiffering, controlRow30);
    if (controlDiffering == 0u) {
        std::fprintf(stderr, "FAIL: anisotropic deferred upload: the upload is not within the unlimited taps, the check proves nothing\n");
        return false;
    }
    if (drawn != 48u || differing != 0u || frame.draws != 4u) {
        std::fprintf(stderr, "FAIL: anisotropic deferred upload: drawn %u of 48, the second quad differs in %u pixels (draws %llu)\n",
                     drawn, differing, static_cast<unsigned long long>(frame.draws));
        return false;
    }
    return true;
}

// The subdivided plane's field: U is the constant 18, and V runs 6 texels per row, from 1.5 at
// the top row to 31.5 at the bottom (q = 1). The footprint is 6 texels along V, so the filter
// takes six taps. U 18 sits inside the column band 16..19: at U 16 the bilinear pair straddles
// two bands of opposite colour and the plane would come out a constant mix whatever V does.
AffineStq subdividedField() {
    AffineStq field;
    field.s0 = 18.0f / 32.0f;   // s = 18/32: U = 32 s = 18
    field.t0 = -46.5f / 32.0f;  // t = (6y - 46.5) / 32: V = 6(y - 8) + 1.5
    field.ty = 6.0f / 32.0f;
    return field;
}

// The centre probe: the checker in red and blue, and in green a ramp of 8 per texel row. The
// ramp is linear, so the mean of symmetric taps reads back the centre row, and the green of a
// filtered sample shows where its taps were centred. Each index is 2 * row + the checker bit.
// The palette writer puts entry k at k, but the texture cache reads index j from entry j with
// bits 3 and 4 swapped (CSM1). The probe's indices reach 63, so entry k holds the colour of
// index k with those bits swapped, as writeHdIndexedTexture does; the two swaps cancel.
AnisoTexture probeTexture() {
    AnisoTexture tex;
    tex.palette.assign(256u, 0u);
    tex.indices.resize(kAnisoTexels * kAnisoTexels);
    for (uint32_t y = 0u; y < kAnisoTexels; ++y) {
        for (uint32_t x = 0u; x < kAnisoTexels; ++x) {
            const uint32_t bit = ((x >> 2u) + (y >> 2u)) & 1u;
            tex.indices[y * kAnisoTexels + x] = static_cast<uint8_t>(2u * y + bit);
        }
    }
    for (uint32_t k = 0u; k < 2u * kAnisoTexels; ++k) {
        const uint32_t index = (k & ~0x18u) | ((k & 0x08u) << 1u) | ((k & 0x10u) >> 1u);
        const uint32_t row = index >> 1u;
        const uint32_t bit = index & 1u;
        tex.palette[k] = rgba(bit != 0u ? 0xf0u : 0x20u, static_cast<uint8_t>(8u * row), 0x40u, 0xffu);
    }
    return tex;
}

// The mean green of the inner columns of row y.
double greenAverage(const std::vector<uint32_t> &pixels, uint32_t y) {
    double total = 0.0;
    uint32_t count = 0u;
    for (uint32_t x = kInnerX0; x < kInnerX1; ++x) {
        total += channel(pixels[size_t(y) * kSurfaceWidth + x], 8u);
        ++count;
    }
    return total / double(count);
}

// The six-row plane cut at row 10 into two strips of two triangles each. The backend sees each
// triangle as its own draw with its own texel rectangle, so the seam is where the rectangle
// changes. A row is sampled at its own integer coordinate, which for row 10 is the top edge of
// the lower strip: its taps reach 3 texels up, past that strip's rectangle, and the limit cuts
// them to 1 texel either side. The rows at the seam (8 to 10) must be closer to the reference at
// 16x than Off, or the filter jumps there. The centre probe checks the centre itself: the green
// of a filtered sample must stay at the green of the unfiltered sample on the same rows.
bool anisoSubdividedCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    const AnisoTexture probe = probeTexture();
    const AffineStq field = subdividedField();
    const AnisoWrap clamp{kWrapClampMode, kWrapClampMode};
    const GSDrawState state = anisoState(clamp);
    const float edges[] = {8.0f, 10.0f, 13.0f};
    const auto render = [&](const AnisoTexture &texture, Anisotropy level, bool strips) {
        beginAnisoFrame(harness, level, 1u, texture);
        if (strips) {
            for (size_t k = 0u; k < 2u; ++k)
                submitStqQuad(harness, state, field, kPlaneX0, edges[k], kPlaneX1, edges[k + 1u]);
        } else {
            submitStqQuad(harness, state, field, kPlaneX0, edges[0], kPlaneX1, edges[2]);
        }
        return finishFrame(harness);
    };
    const AnisoFrame off = render(tex, Anisotropy::Off, false);
    const AnisoFrame single = render(tex, Anisotropy::X16, false);
    const AnisoFrame strips = render(tex, Anisotropy::X16, true);
    const AnisoFrame probeOff = render(probe, Anisotropy::Off, true);
    const AnisoFrame probeOn = render(probe, Anisotropy::X16, true);
    if (reportBackendError(harness, "anisotropic subdivided"))
        return false;
    // The plane's rows 10 to 12 are the error area: the rows 8 to 10 hold the seam.
    const double offError = bandError(off.pixels, tex, clamp, field, 1u, 10u, 13u);
    const double singleError = bandError(single.pixels, tex, clamp, field, 1u, 10u, 13u);
    const double stripError = bandError(strips.pixels, tex, clamp, field, 1u, 10u, 13u);
    const double offSeam = bandError(off.pixels, tex, clamp, field, 1u, 8u, 11u);
    const double singleSeam = bandError(single.pixels, tex, clamp, field, 1u, 8u, 11u);
    const double stripSeam = bandError(strips.pixels, tex, clamp, field, 1u, 8u, 11u);
    if (offError < 0.0 || singleError < 0.0 || stripError < 0.0 || offSeam < 0.0 || singleSeam < 0.0 ||
        stripSeam < 0.0) {
        std::fprintf(stderr, "FAIL: anisotropic subdivided: an empty pixel inside the plane\n");
        return false;
    }
    const AnisoRect band{8u, 8u, 120u, 13u};
    uint32_t drawn = 0u, drawnStrips = 0u;
    // The control: the filter must act on this plane at all, or matching proves nothing.
    const uint32_t differingSingle = mismatches(off, single, band, drawn);
    // The seam's effect: the strips take their own rectangles, so their pixels may differ.
    const uint32_t differingStrips = mismatches(single, strips, band, drawnStrips);
    std::printf("anisotropic subdivided: MAE off=%.2f 16x quad=%.2f 16x strips=%.2f; "
                "seam rows off=%.2f 16x quad=%.2f 16x strips=%.2f; differing quad/off=%u quad/strips=%u "
                "draws quad=%llu strips=%llu\n",
                offError, singleError, stripError, offSeam, singleSeam, stripSeam, differingSingle,
                differingStrips, static_cast<unsigned long long>(single.draws),
                static_cast<unsigned long long>(strips.draws));
    if (differingSingle == 0u) {
        std::fprintf(stderr, "FAIL: anisotropic subdivided: the filter does not act on this plane, the case proves nothing\n");
        return false;
    }
    if (single.draws != 2u || strips.draws != 4u) {
        std::fprintf(stderr, "FAIL: anisotropic subdivided: draws quad=%llu strips=%llu, want 2 and 4\n",
                     static_cast<unsigned long long>(single.draws), static_cast<unsigned long long>(strips.draws));
        return false;
    }
    if (!(stripSeam < offSeam)) {
        std::fprintf(stderr, "FAIL: anisotropic subdivided: 16x at the strip seams (%.2f) is not closer than off (%.2f)\n",
                     stripSeam, offSeam);
        return false;
    }
    if (!(stripError < offError)) {
        std::fprintf(stderr, "FAIL: anisotropic subdivided: 16x strips (%.2f) is not closer than off (%.2f)\n",
                     stripError, offError);
        return false;
    }
    // The centre probe. Rows 9 to 11 straddle the seam; the probe's green ramp must span them,
    // or a flat result would prove nothing about the centre.
    double greenDrift = 0.0;
    for (uint32_t y = 9u; y < 12u; ++y) {
        const double drift = std::fabs(greenAverage(probeOn.pixels, y) - greenAverage(probeOff.pixels, y));
        if (drift > greenDrift)
            greenDrift = drift;
    }
    const double rampSpan = greenAverage(probeOff.pixels, 11u) - greenAverage(probeOff.pixels, 9u);
    std::printf("anisotropic subdivided centre probe: green drift 16x strips vs off=%.2f; "
                "off green rows 9/10/11=%.1f/%.1f/%.1f\n",
                greenDrift, greenAverage(probeOff.pixels, 9u), greenAverage(probeOff.pixels, 10u),
                greenAverage(probeOff.pixels, 11u));
    if (rampSpan < 64.0) {
        std::fprintf(stderr, "FAIL: anisotropic subdivided: the centre probe's green ramp is flat (%.1f), the check proves nothing\n",
                     rampSpan);
        return false;
    }
    if (greenDrift > 2.0) {
        std::fprintf(stderr, "FAIL: anisotropic subdivided: the filtered centre moves at the seam (green drift %.2f)\n",
                     greenDrift);
        return false;
    }
    return true;
}

// A frontal plane minified 2x in both directions. Its footprint is isotropic at two texels, so
// the filter takes one tap at the pixel centre, the bilinear sample itself: 16x must equal Off.
bool anisoMinifiedFrontalCase(Harness &harness) {
    AnisoOffOnExit restore(harness);
    const AnisoTexture tex = checkerTexture();
    AffineStq field;
    field.sx = 1.0f / 16.0f;  // s = x / 16: two texels per pixel across
    field.ty = 1.0f / 16.0f;  // t = y / 16: and down
    const AnisoWrap wrap{};
    beginAnisoFrame(harness, Anisotropy::Off, 1u, tex);
    submitStqQuad(harness, anisoState(wrap), field, 8.0f, 8.0f, 56.0f, 56.0f);
    const AnisoFrame off = finishFrame(harness);
    beginAnisoFrame(harness, Anisotropy::X16, 1u, tex);
    submitStqQuad(harness, anisoState(wrap), field, 8.0f, 8.0f, 56.0f, 56.0f);
    const AnisoFrame on = finishFrame(harness);
    if (reportBackendError(harness, "anisotropic minified frontal"))
        return false;
    uint32_t drawn = 0u;
    const uint32_t differing = mismatches(off, on, {8u, 8u, 56u, 56u}, drawn);
    std::printf("anisotropic minified frontal: drawn=%u differing=%u draws 16x=%llu\n", drawn, differing,
                static_cast<unsigned long long>(on.draws));
    if (drawn != 48u * 48u || differing != 0u || on.draws != 2u) {
        std::fprintf(stderr, "FAIL: anisotropic minified frontal: %u of %u pixels differ from Off (draws %llu)\n",
                     differing, drawn, static_cast<unsigned long long>(on.draws));
        return false;
    }
    return true;
}

// The render target case's texture: CT32 at the target page, read as a 32 x 32 texture.
GSDrawState targetState(const AnisoWrap &wrap, uint64_t test) {
    GSDrawState state = baseState();
    state.prim.tme = true;
    state.prim.fst = false;
    state.linearFilter = true;
    state.context.tex0.tbp0 = kSmoothTargetPage << 5u;
    state.context.tex0.tbw = 2u;
    state.context.tex0.psm = GS_PSM_CT32;
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.textureWidth = 32u;
    state.textureHeight = 32u;
    state.context.clamp = wrap.clampWord();
    state.context.test = test;
    return state;
}

// A plane that reads a render target. The texture is not from the cache, so no draw may take
// the filter: 16x must equal Off, with a zero draw count. With `alphaTest` the alpha test
// rejects the target's 0x40 texels, and that must be the same at both levels.
bool renderTargetFilterCase(Harness &harness, bool alphaTest, const char *label) {
    AnisoOffOnExit restore(harness);
    const AnisoWrap wrap{};
    // ATE on, ATST GEQUAL (5) against 0x60: texel alpha 0x40 fails, 0x80 passes.
    const uint64_t test = kDepthGEqual | (alphaTest ? (1ull | (5ull << 1u) | (0x60ull << 4u)) : 0ull);
    const AffineStq field = grazingField();
    const AnisoRect plane{8u, 8u, 120u, 56u};
    const auto render = [&](Anisotropy level) {
        beginAnisoFrame(harness, level, 1u, checkerTexture());
        // The target: 4 x 4 pixel cells over 32 x 32, with colours and alphas that vary by cell.
        GSDrawState target = baseState();
        target.context.frame.fbp = kSmoothTargetPage;
        for (uint32_t cy = 0u; cy < 8u; ++cy) {
            for (uint32_t cx = 0u; cx < 8u; ++cx) {
                const uint8_t alpha = ((cx + cy) & 1u) != 0u ? 0x80u : 0x40u;
                harness.gpu->Submit(spriteBatch(
                    target, cx * 4.0f, cy * 4.0f, cx * 4.0f + 4.0f, cy * 4.0f + 4.0f,
                    rgba(static_cast<uint8_t>(cx * 32u), static_cast<uint8_t>(cy * 32u),
                         static_cast<uint8_t>((cx ^ cy) * 16u), alpha)));
            }
        }
        submitStqQuad(harness, targetState(wrap, test), field, kPlaneX0, kPlaneY0, kPlaneX1, kPlaneY1);
        return finishFrame(harness);
    };
    const AnisoFrame off = render(Anisotropy::Off);
    const AnisoFrame on = render(Anisotropy::X16);
    if (reportBackendError(harness, label))
        return false;
    uint32_t drawn = 0u;
    const uint32_t differing = mismatches(off, on, plane, drawn);
    // The control: the target must vary across the plane, or matching proves nothing. With the
    // alpha test on, it must also reject part of the plane.
    uint32_t reference = 0u, varied = 0u;
    for (uint32_t y = plane.y0; y < plane.y1; ++y) {
        for (uint32_t x = plane.x0; x < plane.x1; ++x) {
            const uint32_t pixel = on.pixels[size_t(y) * kSurfaceWidth + x];
            if (pixel == 0u)
                continue;
            if (reference == 0u)
                reference = pixel;
            else if (pixel != reference)
                ++varied;
        }
    }
    const uint32_t area = (plane.x1 - plane.x0) * (plane.y1 - plane.y0);
    std::printf("%s: drawn=%u of %u differing=%u varied=%u draws off=%llu 16x=%llu\n", label, drawn, area,
                differing, varied, static_cast<unsigned long long>(off.draws),
                static_cast<unsigned long long>(on.draws));
    if (varied == 0u || (alphaTest && drawn == area)) {
        std::fprintf(stderr, "FAIL: %s: the target shows no variation or the alpha test rejects nothing, the case proves nothing\n",
                     label);
        return false;
    }
    if (drawn == 0u || differing != 0u || off.draws != 0u || on.draws != 0u) {
        std::fprintf(stderr, "FAIL: %s: %u pixels differ from Off, draws %llu, want 0\n", label, differing,
                     static_cast<unsigned long long>(on.draws));
        return false;
    }
    return true;
}

bool anisoRenderTargetCase(Harness &harness) {
    return renderTargetFilterCase(harness, false, "anisotropic render target");
}

bool anisoRenderTargetAlphaCase(Harness &harness) {
    return renderTargetFilterCase(harness, true, "anisotropic render target alpha test");
}

// Runs every anisotropy case, so one failing case does not hide the others.
bool runAnisoCases(Harness &harness) {
#if defined(__aarch64__)
    // The framebuffer-fetch path has no anisotropic shader, so there is nothing to test.
    if (harness.gpu->driverName() == "metal" && !std::getenv("DQ8_GFX_DISABLE_FRAMEBUFFER_FETCH")) {
        std::printf("anisotropic: skipped (framebuffer fetch)\n");
        return true;
    }
#endif
    using Case = bool (*)(Harness &);
    const Case cases[] = {anisoGrazingCase, anisoScaleCase, anisoFrontalCase, anisoFstCase,
                          anisoTileCase, anisoWrapCase, anisoAlphaCase, anisoMidBatchCase,
                          anisoDeferredUploadCase, anisoSubdividedCase, anisoMinifiedFrontalCase,
                          anisoRenderTargetCase, anisoRenderTargetAlphaCase};
    bool ok = true;
    for (const Case check : cases)
        ok = check(harness) && ok;
    return ok;
}

} // namespace

// -----------------------------------------------------------------------
// PSMT4 textures built from a target. The nibbles are drawn into a CT32 or CT24
// target one pixel at a time, so the target owns the pages and the texture is
// expanded from it on the GPU. The CPU backend gets the same draws, and its
// local memory is the reference.
// -----------------------------------------------------------------------
namespace {

constexpr uint32_t kT4Page = 200u;     // texture base, and the target's base
constexpr uint32_t kT4Bw = 4u;         // 256 texels wide: pages kT4Page and kT4Page + 1
constexpr uint32_t kT4Width = 256u;
constexpr uint32_t kT4Height = 128u;
constexpr uint32_t kT4ClutPage = 232u;
constexpr uint32_t kT4FramePage = 32u; // the 256 x 128 screen, clear of the pages above

// Any function of the position that varies within a word and between the pages.
uint32_t t4Nibble(uint32_t x, uint32_t y, uint32_t salt) {
    return (x * 5u + y * 3u + (x * y) / 7u + salt * 11u) & 15u;
}

// The nibbles of texels [x0, x1) of both pages, written as a PSMT4 texture.
void writeT4Texels(dq8::gfx::GsVram &writer, uint32_t salt, uint32_t x0, uint32_t x1) {
    for (uint32_t y = 0u; y < kT4Height; ++y)
        for (uint32_t x = x0; x < x1; ++x)
            writer.write(GS_PSM_T4, kT4Page << 5u, kT4Bw, x, y, t4Nibble(x, y, salt));
}

// The 256 palette entries at kT4ClutPage, in both backends' local memory.
uint32_t t4Colour(uint32_t i) {
    return rgba(static_cast<uint8_t>(i * 37u + 9u), static_cast<uint8_t>(i * 83u + 1u),
                static_cast<uint8_t>(255u - i * 15u), static_cast<uint8_t>(0x40u + i * 5u));
}

void writeT4Palette(Harness &harness) {
    dq8::gfx::GsVram gpuWriter;
    gpuWriter.attach(harness.gpuVram.data(), kVramBytes);
    dq8::gfx::GsVram cpuWriter;
    cpuWriter.attach(harness.cpuVram.data(), kVramBytes);
    for (uint32_t i = 0u; i < 256u; ++i) {
        gpuWriter.write(GS_PSM_CT32, kT4ClutPage << 5u, 1u, i & 15u, i >> 4u, t4Colour(i));
        cpuWriter.write(GS_PSM_CT32, kT4ClutPage << 5u, 1u, i & 15u, i >> 4u, t4Colour(i));
    }
}

// One sprite per CT32 word of the texture pages in pixel columns [x0, x1), each
// word's four bytes as its colour, so the target holds the nibbles afterwards.
// `scratch` is the local memory those nibbles were written into.
void drawT4Words(Harness &harness, uint32_t psm, std::vector<uint8_t> &scratch, uint32_t x0,
                 uint32_t x1) {
    dq8::gfx::GsVram reader;
    reader.attach(scratch.data(), kVramBytes);
    GSDrawState target = baseState();
    target.context.frame = {kT4Page, 2u, static_cast<uint8_t>(psm), 0u};
    target.context.scissor = {0u, 127u, 0u, 31u};
    for (uint32_t y = 0u; y < 32u; ++y)
        for (uint32_t x = x0; x < x1; ++x) {
            const uint32_t word = reader.read(GS_PSM_CT32, kT4Page << 5u, 2u, x, y);
            harness.submit(spriteBatch(target, float(x), float(y), float(x + 1u), float(y + 1u), word));
        }
}

// The texture, sampled at one screen pixel per texel in decal mode, with its
// CLUT row at `csa`.
void submitT4Sample(Harness &harness, uint32_t csa) {
    GSDrawState state = baseState();
    state.context.frame = {kT4FramePage, 4u, GS_PSM_CT32, 0u};
    state.context.scissor = {0u, static_cast<uint16_t>(kT4Width - 1u), 0u,
                             static_cast<uint16_t>(kT4Height - 1u)};
    state.prim.tme = true;
    state.prim.fst = true;
    state.context.tex0.tbp0 = kT4Page << 5u;
    state.context.tex0.tbw = kT4Bw;
    state.context.tex0.psm = GS_PSM_T4;
    state.context.tex0.cbp = kT4ClutPage << 5u;
    state.context.tex0.cpsm = GS_PSM_CT32;
    state.context.tex0.csm = 0u;
    state.context.tex0.csa = static_cast<uint8_t>(csa);
    state.context.tex0.tfx = 1u;
    state.context.tex0.tcc = 1u;
    state.context.tex0.tw = 8u;
    state.context.tex0.th = 7u;
    state.textureWidth = kT4Width;
    state.textureHeight = kT4Height;
    GSPrimitiveBatch batch = spriteBatch(state, 0.0f, 0.0f, float(kT4Width), float(kT4Height),
                                         rgba(0x80u, 0x80u, 0x80u, 0x80u));
    batch.vertices[0].u = 0u;
    batch.vertices[0].v = 0u;
    batch.vertices[1].u = static_cast<uint16_t>(kT4Width * 16u);
    batch.vertices[1].v = static_cast<uint16_t>(kT4Height * 16u);
    harness.submit(batch);
}

// A PSMT4 texture expanded from a target of `targetPsm` at `scale`, with its CLUT
// row at `csa`. With `partial`, the right-hand page is then redrawn with other
// nibbles and the texture sampled again, so only that page is updated.
bool t4FromTargetCase(Harness &harness, uint32_t targetPsm, uint32_t scale, uint32_t csa,
                      bool partial, const char *label) {
    harness.gpu->setResolutionScale(scale);
    harness.begin(targetPsm == GS_PSM_CT24 ? 0x5au : 0u);
    writeT4Palette(harness);
    std::vector<uint8_t> scratch(kVramBytes, 0u);
    dq8::gfx::GsVram writer;
    writer.attach(scratch.data(), kVramBytes);
    writeT4Texels(writer, 1u, 0u, kT4Width);
    // CT32 columns 0..63 hold the first page, 64..127 the second.
    drawT4Words(harness, targetPsm, scratch, 0u, 128u);
    submitT4Sample(harness, csa);
    if (partial) {
        writeT4Texels(writer, 2u, kT4Width / 2u, kT4Width);
        drawT4Words(harness, targetPsm, scratch, 64u, 128u);
        submitT4Sample(harness, csa);
    }
    harness.finish();
    const bool same = sameVramAsCpu(harness, label, scale);
    const uint64_t wanted = partial ? 2u : 1u;
    const uint64_t expanded = harness.gpu->stats().texturesExpandedFromTargets;
    harness.gpu->setResolutionScale(1u);
    if (!same)
        return false;
    if (expanded < wanted) {
        std::fprintf(stderr, "FAIL: %s scale=%u: the texture was not expanded from its target (%llu)\n",
                     label, scale, static_cast<unsigned long long>(expanded));
        return false;
    }
    return true;
}

bool t4FromTargetCases(Harness &harness) {
    struct Variant {
        uint32_t psm;
        uint32_t scale;
        uint32_t csa;
        bool partial;
        const char *label;
    };
    const Variant variants[] = {
        {GS_PSM_CT32, 1u, 0u, false, "t4 from ct32 target"},
        {GS_PSM_CT32, 2u, 0u, false, "t4 from ct32 target"},
        {GS_PSM_CT24, 1u, 0u, false, "t4 from ct24 target"},
        {GS_PSM_CT24, 2u, 0u, false, "t4 from ct24 target"},
        {GS_PSM_CT32, 1u, 5u, false, "t4 palette row 5 from ct32 target"},
        {GS_PSM_CT32, 2u, 5u, true, "t4 partial update from ct32 target"},
        {GS_PSM_CT24, 1u, 0u, true, "t4 partial update from ct24 target"},
    };
    for (const Variant &variant : variants)
        if (!t4FromTargetCase(harness, variant.psm, variant.scale, variant.csa, variant.partial,
                              variant.label))
            return false;
    return true;
}

} // namespace

// The HD text font and HUD cells are drawn with a font: the Windows system fonts,
// or on Linux the Liberation fonts built into the binary. Elsewhere there is none,
// so their cases are skipped. On Windows and Linux a missing font still fails them.
#if defined(_WIN32) || defined(__linux__)
constexpr bool kHasSystemFonts = true;
#else
constexpr bool kHasSystemFonts = false;
#endif

// --- Ownership of GS pages between render targets, transfers and textures -----
// Every case ends with local memory equal to the CPU backend's, at 1x and 2x.

// The same pseudo random bytes in both local memories, so a lost or stale page shows.
void beginNoise(Harness &harness) {
    harness.begin();
    uint32_t x = 0x12345678u;
    for (size_t i = 0u; i < harness.gpuVram.size(); i += 4u) {
        x ^= x << 13u;
        x ^= x >> 17u;
        x ^= x << 5u;
        std::memcpy(&harness.gpuVram[i], &x, 4u);
    }
    std::copy(harness.gpuVram.begin(), harness.gpuVram.end(), harness.cpuVram.begin());
}

bool sameAfter(Harness &harness, const char *name, const std::function<void()> &operations) {
    for (uint32_t scale : {1u, 2u}) {
        harness.gpu->setResolutionScale(scale);
        beginNoise(harness);
        operations();
        harness.finish();
        if (!sameVramAsCpu(harness, name, scale))
            return false;
    }
    harness.gpu->setResolutionScale(1u);
    return true;
}

// A frame of `width` scissored pixels (the whole buffer width when 0) by `height` rows.
GSDrawState frameState(uint32_t page, uint32_t bw, uint32_t height, uint32_t psm = GS_PSM_CT32,
                       uint32_t width = 0u) {
    GSDrawState state = baseState();
    state.context.frame = {page, bw, static_cast<uint8_t>(psm), 0u};
    state.context.scissor = {0u, static_cast<uint16_t>((width != 0u ? width : bw * 64u) - 1u),
                             0u, static_cast<uint16_t>(height - 1u)};
    return state;
}

// `state` sampling a 2^tw x 2^th decal texture at `block`; indexed formats use the CLUT at `clut`.
GSDrawState sampling(GSDrawState state, uint32_t block, uint32_t bw, uint32_t psm, uint32_t tw,
                     uint32_t th, uint32_t clut = 0u, uint32_t cpsm = GS_PSM_CT32, uint32_t csa = 0u) {
    state.prim.tme = true;
    state.prim.fst = true;
    auto &tex = state.context.tex0;
    tex.tbp0 = block;
    tex.tbw = static_cast<uint8_t>(bw);
    tex.psm = static_cast<uint8_t>(psm);
    tex.tw = static_cast<uint8_t>(tw);
    tex.th = static_cast<uint8_t>(th);
    tex.tcc = 1u;
    tex.tfx = 1u;
    tex.cbp = clut;
    tex.cpsm = static_cast<uint8_t>(cpsm);
    tex.csa = static_cast<uint8_t>(csa);
    state.textureWidth = static_cast<uint16_t>(1u << tw);
    state.textureHeight = static_cast<uint16_t>(1u << th);
    state.texa.ta0 = 0x40u;
    state.texa.ta1 = 0x80u;
    return state;
}

// A w x h sprite at (x,y) reading texels from (u,v), sampled at their centres.
void rectSprite(Harness &harness, const GSDrawState &state, uint32_t x, uint32_t y, uint32_t w,
                uint32_t h, uint32_t color, uint32_t u = 0u, uint32_t v = 0u) {
    GSPrimitiveBatch batch = spriteBatch(state, float(x), float(y), float(x + w), float(y + h), color);
    batch.vertices[0].u = static_cast<uint16_t>(u * 16u + 8u);
    batch.vertices[0].v = static_cast<uint16_t>(v * 16u + 8u);
    batch.vertices[1].u = static_cast<uint16_t>((u + w) * 16u + 8u);
    batch.vertices[1].v = static_cast<uint16_t>((v + h) * 16u + 8u);
    harness.submit(batch);
}

// A host write sent `chunk` bytes at a time. `between` runs once, after half of it.
void chunkedWrite(Harness &harness, uint32_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y,
                  uint32_t width, uint32_t height, uint32_t chunk,
                  const std::function<void()> &between = {}) {
    GSTransferCommand command{};
    command.direction = 0u;
    command.bitbltbuf.dbp = block;
    command.bitbltbuf.dbw = static_cast<uint8_t>(bw);
    command.bitbltbuf.dpsm = static_cast<uint8_t>(psm);
    command.trxpos.dsax = static_cast<uint16_t>(x);
    command.trxpos.dsay = static_cast<uint16_t>(y);
    command.trxreg.rrw = static_cast<uint16_t>(width);
    command.trxreg.rrh = static_cast<uint16_t>(height);
    const uint32_t bits = psm == GS_PSM_CT32 ? 32u : psm == GS_PSM_CT24 ? 24u
        : (psm == GS_PSM_T8 || psm == GS_PSM_T8H) ? 8u : 4u;
    std::vector<uint8_t> payload((size_t(width) * height * bits + 7u) / 8u);
    for (size_t i = 0u; i < payload.size(); ++i)
        payload[i] = static_cast<uint8_t>(17u + i * 29u);
    harness.gpu->BeginTransfer(command);
    harness.cpu.BeginTransfer(command);
    bool ran = false;
    for (size_t offset = 0u; offset < payload.size();) {
        const size_t count = std::min<size_t>(chunk, payload.size() - offset);
        harness.gpu->UploadImage(payload.data() + offset, static_cast<uint32_t>(count));
        harness.cpu.UploadImage(payload.data() + offset, static_cast<uint32_t>(count));
        offset += count;
        if (!ran && between && offset * 2u >= payload.size()) {
            ran = true;
            between();
        }
    }
}

// A surface recreated at a larger size while draws built for the smaller one are still queued.
bool grownSurfaceQueuedDrawCase(Harness &harness) {
    return sameAfter(harness, "queued draw across surface growth", [&] {
        rectSprite(harness, frameState(33u, 2u, 32u), 34u, 6u, 92u, 26u, 0xff2040c0u);
        rectSprite(harness, frameState(33u, 2u, 96u), 57u, 6u, 48u, 71u, 0x8040c020u);
    });
}

// A host write whose pages' bounding box covers the whole drawn rectangle, while pages
// inside that box were not written and are still only on the GPU.
bool hostWriteKeepsOwnedPagesCase(Harness &harness) {
    return sameAfter(harness, "host write beside owned pages", [&] {
        rectSprite(harness, frameState(32u, 2u, 64u), 0u, 0u, 128u, 64u, 0x80c08040u);
        const uint32_t block = 33u << 5u;
        if (harness.gpu->ReadVram(GS_PSM_CT32, block, 2u, 0u, 0u) !=
            harness.cpu.ReadVram(GS_PSM_CT32, block, 2u, 0u, 0u))
            std::fprintf(stderr, "FAIL: host write beside owned pages: ReadVram differs\n");
        harness.gpu->WriteVram(GS_PSM_CT32, block, 2u, 100u, 10u, 0x11223344u);
        harness.cpu.WriteVram(GS_PSM_CT32, block, 2u, 100u, 10u, 0x11223344u);
    });
}

// Triangles merged into one batch: the last pair lies inside the bounding box of the first
// two but on a page neither of them touched.
bool mergedTrianglesMarkPagesCase(Harness &harness) {
    return sameAfter(harness, "merged triangles on a new page", [&] {
        const GSDrawState state = frameState(32u, 2u, 64u);
        const uint32_t color = 0x80c08040u;
        // Each square is two triangles that share its diagonal, so no edge is sloped.
        const auto square = [&](float x, float y) {
            harness.submit(triangleBatch(state, x, y, x + 8.0f, y, x, y + 8.0f, color));
            harness.submit(triangleBatch(state, x + 8.0f, y, x + 8.0f, y + 8.0f, x, y + 8.0f, color));
        };
        square(0.0f, 0.0f);
        square(96.0f, 40.0f);
        square(96.0f, 8.0f);
    });
}

// Building an 8-bit texture from two targets gathers pages into one of them, including a
// page of the target being drawn into.
bool indexedSampleKeepsTargetPagesCase(Harness &harness) {
    return sameAfter(harness, "indexed sample takes target pages", [&] {
        rectSprite(harness, frameState(34u, 2u, 96u), 80u, 56u, 32u, 32u, 0xffd19395u);
        rectSprite(harness, frameState(33u, 2u, 128u), 2u, 31u, 118u, 14u, 0x80a698d0u);
        rectSprite(harness, sampling(frameState(34u, 2u, 32u), 33u << 5u, 2u, GS_PSM_T8, 4u, 7u, 1688u),
                   0u, 0u, 16u, 32u, 0x29def98du);
    });
}

// Refreshing the sampled target gathers all of its pages, one of which a draw still queued
// on another target is about to write.
bool refreshWaitsForQueuedDrawCase(Harness &harness) {
    return sameAfter(harness, "sample refresh with queued draw", [&] {
        rectSprite(harness, frameState(34u, 4u, 96u, GS_PSM_CT32, 55u), 10u, 65u, 44u, 27u, 0x802877b3u);
        rectSprite(harness, frameState(37u, 2u, 64u), 0u, 0u, 128u, 64u, 0x80774108u);
        rectSprite(harness, frameState(34u, 2u, 128u, GS_PSM_CT32, 119u), 24u, 8u, 48u, 56u, 0x001d66d6u);
        rectSprite(harness, frameState(34u, 4u, 55u), 80u, 24u, 24u, 24u, 0x80fb77c2u, 0u, 16u);
        rectSprite(harness, sampling(frameState(33u, 2u, 32u), 37u << 5u, 2u, GS_PSM_CT32, 4u, 4u),
                   0u, 0u, 16u, 16u, 0xc88e9be2u);
    });
}

// A target that ends partway down a page row does not hold the whole page a texture reads.
bool partialPageRowTextureCase(Harness &harness) {
    return sameAfter(harness, "texture on a partial page row", [&] {
        const GSDrawState state = sampling(frameState(32u, 1u, 66u), 34u << 5u, 2u, GS_PSM_T4, 5u, 7u,
                                           1664u, GS_PSM_CT32, 7u);
        rectSprite(harness, state, 8u, 16u, 32u, 48u, 0xff3b4406u, 0u, 13u);
        rectSprite(harness, state, 11u, 23u, 3u, 27u, 0xff3b4406u, 24u, 72u);
    });
}

// An 8-bit texture one unit wide: the CPU reader gives every page row the same page.
bool narrowIndexedTextureCase(Harness &harness) {
    return sameAfter(harness, "8-bit texture one unit wide", [&] {
        rectSprite(harness, frameState(38u, 4u, 64u), 49u, 4u, 23u, 45u, 0x8026bdebu);
        rectSprite(harness, sampling(frameState(34u, 2u, 128u), 43u << 5u, 1u, GS_PSM_T8, 4u, 7u, 1680u),
                   0u, 8u, 8u, 88u, 0xff4a6d6bu, 0u, 16u);
    });
}

// A draw between the payloads of a CT24 write, over pages the write as a whole covers.
bool drawInsideCt24WriteCase(Harness &harness) {
    return sameAfter(harness, "draw inside a CT24 write", [&] {
        chunkedWrite(harness, GS_PSM_CT24, 38u << 5u, 4u, 0u, 0u, 216u, 50u, 16u, [&] {
            rectSprite(harness, frameState(38u, 1u, 64u), 9u, 39u, 12u, 19u, 0x80c08040u);
        });
    });
}

// A draw between the payloads of a T8H write, over pages the write covers only in part.
bool drawInsideT8HWriteCase(Harness &harness) {
    return sameAfter(harness, "draw inside a T8H write", [&] {
        chunkedWrite(harness, GS_PSM_T8H, 37u << 5u, 1u, 0u, 0u, 64u, 38u, 1024u, [&] {
            rectSprite(harness, frameState(36u, 2u, 64u), 24u, 0u, 96u, 64u, 0x80c08040u);
        });
    });
}

// A draw between the payloads of a block-aligned T8 write, which is patched by 16-row bands.
bool drawInsideT8PatchCase(Harness &harness) {
    return sameAfter(harness, "draw inside a T8 band write", [&] {
        chunkedWrite(harness, GS_PSM_T8, 38u << 5u, 2u, 0u, 40u, 32u, 48u, 16u, [&] {
            rectSprite(harness, frameState(37u, 2u, 64u, GS_PSM_CT32, 41u), 0u, 32u, 32u, 24u, 0x80c08040u);
        });
    });
}

// A draw over the destination in the middle of a T8 write onto pages a target owns.
bool drawOverIndexedWriteCase(Harness &harness) {
    return sameAfter(harness, "draw over an open T8 write", [&] {
        rectSprite(harness, frameState(38u, 2u, 32u, GS_PSM_CT32, 107u), 8u, 0u, 72u, 16u, 0xff6899c0u);
        chunkedWrite(harness, GS_PSM_T8, 39u << 5u, 2u, 0u, 0u, 128u, 64u, 1024u, [&] {
            rectSprite(harness, frameState(36u, 4u, 64u), 0u, 0u, 256u, 64u, 0x808b7dc5u);
        });
    });
}

// A draw in the middle of a T8 band write leaves a band half sent: its texels are in local
// memory only, while a target still owns their page.
bool drawAcrossT8BandWriteCase(Harness &harness) {
    return sameAfter(harness, "draw across a T8 band write", [&] {
        rectSprite(harness, frameState(34u, 2u, 128u), 0u, 48u, 128u, 48u, 0xffe305eau);
        chunkedWrite(harness, GS_PSM_T8, 38u << 5u, 2u, 0u, 32u, 128u, 48u, 1024u, [&] {
            rectSprite(harness, frameState(33u, 2u, 64u), 0u, 0u, 128u, 64u, 0x80d7fc0fu);
        });
    });
}

// ClearFramebuffer over a scissor smaller than the surface, and with a frame mask.
bool scissoredClearCase(Harness &harness) {
    const uint32_t color = 0x00197731u;
    for (uint32_t mask : {0u, 0x0000ff00u}) {
        if (!sameAfter(harness, "scissored clear", [&] {
                rectSprite(harness, frameState(32u, 2u, 128u), 54u, 83u, 30u, 23u, 0x80735836u);
                GSDrawState state = frameState(32u, 2u, 64u);
                state.context.frame.fbmsk = mask;
                harness.gpu->ClearFramebuffer(state.context, color);
                harness.cpu.ClearFramebuffer(state.context, color);
            }))
            return false;
    }
    return true;
}

// A CT32 draw samples a CT16 view of other pages of the same buffer it draws into.
bool sixteenBitViewOfDrawnBufferCase(Harness &harness) {
    return sameAfter(harness, "16-bit view of the drawn buffer", [&] {
        rectSprite(harness, frameState(40u, 2u, 128u, GS_PSM_CT16), 6u, 21u, 103u, 93u, 0x8008de8cu);
        rectSprite(harness, sampling(frameState(40u, 2u, 64u), 40u << 5u, 2u, GS_PSM_CT16, 7u, 5u),
                   3u, 41u, 28u, 17u, 0xfff2ef01u, 64u, 8u);
    });
}

int main() {
    std::string error;
    std::unique_ptr<dq8::gfx::SdlGpuBackend> backend = dq8::gfx::createSdlGpuBackend(error);
    if (!backend) {
        std::fprintf(stderr, "SKIP: SDL GPU device unavailable: %s\n", error.c_str());
        return kSkipped;
    }
    const std::string driver = backend->driverName();
    clearHdTexEnvironment();

    Harness harness(std::move(backend));
    if (!orientationCase(harness) || !colorRoundTripCase(harness) ||
        !depthOrderCase(harness) || !submissionOrderCase(harness) ||
        !scissorCase(harness) || !xyOffsetCase(harness) ||
        !softwareComparisonCase(harness) || !blendMatrixCase(harness) ||
        !texturedSpriteCase(harness) ||
        !resolutionScaleCase(harness) || !transferThenDrawCase(harness) ||
        !dualCircuitGpuCompositionCase(harness) ||
        !smoothSharpEdgeCase(harness) || !smoothBorderCase(harness) ||
        !smoothGlyphCase(harness) || !mmpxAlphaDiagonalCase(harness) ||
        !mmpxRectCase(harness) || !mmpxSquareCase(harness) ||
        !mmpxDiagonalCase(harness) || !scaleFxDiagonalCase(harness) ||
        !scaleFxSerialCase(harness) ||
        !smoothPointGridCase(harness) ||
        !smoothUnchangedCase(harness) ||
        !smoothSpanCase(harness) || !smoothSameWithFilterCases(harness) ||
        !videoEnhanceCase(harness) || !videoOverOwnedPageCase(harness) || !hdVideoReplacementCase(harness) ||
        !preparedPresentationSlotsCase(harness) ||
        !preparedPresentationCancellationCase() ||
        !drawThenTransferPresentCase(harness) || !aliasedColorTargetsCase(harness) ||
        !ct24HighByteCase(harness) || !ct24DestinationAlphaCase(harness) ||
        !ct24ClearCase(harness) || !ct24RefreshCase(harness) ||
        !ct24CrossViewCase(harness) || !ct24MixedViewsCase(harness) ||
        !ct24HostWriteCase(harness) || !fullPageHostWriteCase(harness) ||
        !ct24AlphaHostWriteCase(harness) || !thirdOwnerStalePagesCase(harness) ||
        !localCopyMergedOwnersCase(harness) || !localCopyThirdOwnerCase(harness) ||
        !mergedCopyRefreshCase(harness) || !mergedCopyHeldSampleCase(harness) ||
        !ct24RgbReadCase(harness) ||
        !bilinearTexelCenterCase(harness) || !smallDrawReadbackCase(harness) ||
        !feedbackSnapshotCase(harness) || !liveTargetTexaCase(harness) ||
        !liveTargetTexaScaledCase(harness) ||
        !blendAlphaStorageCase(harness) || !feedbackEdgeSamplesCase(harness) ||
        !programmableBlendCase(harness) || !disabledDepthWriteCase(harness) ||
        !inactiveDepthAttachmentCase(harness) ||
        !undersizedLiveTargetCase(harness) || !feedbackTailRowCase(harness) ||
        !feedbackRightColumnCase(harness) ||
        !reinterpretedColorTargetsCase(harness) ||
        !hostPatchOwnershipCase(harness) ||
        !gpuPageOwnershipCase(harness) ||
        !hostPaletteOwnershipCase(harness) ||
        !disjointHostInvalidationCase(harness) ||
        !paddedLiveTargetCase(harness) ||
        !partialTargetRefreshCase(harness) || !independentTargetResolveCase(harness) ||
        !opaqueSpriteRefreshCase(harness) ||
        !buttonIconsUnrecognisedAtlasCase(harness) ||
        !buttonIconsFirstBuildCase(harness) || !buttonIconsResendCase(harness) ||
        !buttonIconsRenderTargetCase(harness) || !buttonIconsRenderTargetElsewhereCase(harness) ||
        !buttonIconsOriginalCase(harness) ||
        (kHasSystemFonts &&
         (!hdFontGlyphCase(harness) || !hdFontGlyphHlCase(harness) ||
        !hdFontUnchangedCase(harness) ||
        !hdFontScaleOneCase(harness) || !hdFontScaleFxCase(harness) ||
        !hdFontWriteBelowCase(harness) || !hdFontPaletteCase(harness) ||
        !hdFontOutsideGridCase(harness) || !hdFontOutsideGridVCase(harness) ||
        !hudCellCase(harness) || !hudText18Case(harness) || !hudReducedCase(harness) ||
        !hudScaleOneCase(harness) || !hudUnknownCase(harness) ||
        !hudOutsideCellCase(harness) || !hudIconStylesCase(harness) ||
        !hudAlternateCase(harness) || !hudBuildLimitCase(harness) ||
        !hudTwoXCase(harness) || !hudEightXCase(harness) || !hudScaleFxCase(harness) ||
        !hudWrapCase(harness) || !hudTitlesCase(harness))) ||
        !hdTexNearestCase(harness) || !hdTexOffCase(harness) ||
        !hdTexAlternateCase(harness) || !hdTexRevertCase(harness) ||
        !hdTexBadPngCase(harness) || !hdTexLinearCase(harness) ||
        !hdTexDownscaleCase(harness) ||
        !hdTexDecodeReservationCase(harness) || !buttonIconsHdTexPackCase(harness) ||
        !buttonIconsHdXboxCase(harness) || !buttonIconsHdNintendoCase(harness) ||
        !buttonIconsHdOffCase(harness) || !buttonIconsHdRevertCase(harness) ||
        !buttonIconsHdSlotsCase(harness) ||
        !hdTexAsyncCase(harness) || !hdTexUploadBudgetCase(harness) ||
        !hdTexEvictFlushCase(harness) || !hdTexDecodeBudgetCase(harness) ||
        !hdTexDropPendingCase(harness) || !hdTexNoTileHashCase(harness) ||
        !hdTexOffsetRegionCase(harness) || !hdTexPartialSpriteCase(harness) ||
        !hdTexPartialIndexedCase(harness) || !hdTexLeftoverSheetCase(harness) ||
        !hdTexLeftoverArtCase(harness) || !hdTexLeftoverRetryCase(harness) ||
        !hdTexLocalCopyArtCase(harness) ||
        !hdTexPartialMirroredCase(harness) ||
        !hdTexPartialStretchedCase(harness) ||
        !hdTexWholeBeatsPartialCase(harness) || !hdTexWholeOrderCase(harness) ||
        !hdTexUnalignedCellCase(harness) ||
        !hdTexLinearGradientCase(harness) ||
        !hdTexMirroredSpriteCase(harness) ||
        !hdTexVariantStylesCase(harness) || !hdTexVariantFallbackCase(harness) ||
        !hdTexVariantLateCase(harness) || !hdTexVariantPausedCase(harness) ||
        !hdTexVariantCacheCase(harness) || !hdTexVariantOtherGroupCase(harness) ||
        !hdTexVariantQueuedCase(harness) || !hdTexVariantOnlyCase(harness) ||
        !hdTexCaptureCase(harness) || !hdTexCaptureHighAlphaCase(harness) ||
        !hdTexBuiltinRegionsCase(harness) || !hdTexReloadCase(harness) ||
        !hdTexRefreshCase(harness) || !hdTexRegionsChangedCase(harness) ||
        !hdTexFullReloadCase(harness) ||
        !hdTexManyTargetRegionsCase(harness) || !spriteFarEdgeCoverageCase(harness) ||
        !spriteFarEdgeTexelGridCase(harness) || !fusedBlurPassCountCase(harness) ||
        !runAnisoCases(harness) ||
        !t4FromTargetCases(harness) || !edgeBorderWindowCase() ||
        !crtWindowCase() || !grownSurfaceQueuedDrawCase(harness) ||
        !hostWriteKeepsOwnedPagesCase(harness) ||
        !mergedTrianglesMarkPagesCase(harness) ||
        !indexedSampleKeepsTargetPagesCase(harness) ||
        !refreshWaitsForQueuedDrawCase(harness) ||
        !partialPageRowTextureCase(harness) ||
        !narrowIndexedTextureCase(harness) ||
        !drawInsideCt24WriteCase(harness) ||
        !drawInsideT8HWriteCase(harness) ||
        !drawInsideT8PatchCase(harness) ||
        !drawOverIndexedWriteCase(harness) ||
        !drawAcrossT8BandWriteCase(harness) ||
        !scissoredClearCase(harness) ||
        !sixteenBitViewOfDrawnBufferCase(harness))
        return 1;

    const dq8::gfx::SdlGpuStats stats = harness.gpu->stats();
    std::printf("PASS: SDL GPU raster (%s): batches=%llu draws=%llu "
                "avg-triangles=%.2f pipelines=%llu surfaces=%llu resolves=%llu\n",
                driver.c_str(),
                static_cast<unsigned long long>(stats.batches),
                static_cast<unsigned long long>(stats.drawCalls),
                stats.averageTrianglesPerDraw(),
                static_cast<unsigned long long>(stats.pipelinesCreated),
                static_cast<unsigned long long>(stats.surfacesCreated),
                static_cast<unsigned long long>(stats.colorResolves));
    return 0;
}
