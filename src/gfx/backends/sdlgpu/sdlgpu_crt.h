// The CRT filters: a few render passes that turn the drawn picture into a
// CRT-like image of the same size. The shaders are shaders/gs_crt_*.frag, with
// their parameters and helpers in shaders/crt_common.glsl.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"

#include <SDL3/SDL_gpu.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace dq8::gfx {

// The parameter block of crt_common.glsl: std140, set 3, binding 0.
struct GsCrtUniforms {
    float size[4]{};  // W, H, 1/W, 1/H of the picture
    float tube[4]{};  // L lines, L*W/H columns, H/1080, mask cell in pixels
    float look[4]{};  // scanlines/100, brightness/100, curvature/50, seconds
    float extra[4]{}; // animation: 0 or 1
};
static_assert(sizeof(GsCrtUniforms) == 64u, "CrtParams in crt_common.glsl is 64 bytes");

class SdlGpuCrt {
public:
    explicit SdlGpuCrt(SdlGpuDevice &device);
    ~SdlGpuCrt();

    SdlGpuCrt(const SdlGpuCrt &) = delete;
    SdlGpuCrt &operator=(const SdlGpuCrt &) = delete;

    // Filters `picture` into `destination`, both RGBA8 of width x height. The
    // destination needs COLOR_TARGET usage; every pixel of it is written.
    // Records the passes into `commands`, which must have no pass open, and
    // leaves submitting them to the caller. `seconds` drives the animation.
    //
    // On false, `error` says why and `destination` is not written. The filter
    // then stays failed until release(), so the caller can show the picture
    // unfiltered without retrying every frame.
    bool render(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *picture, SDL_GPUTexture *destination,
                uint32_t width, uint32_t height, const SdlGpuCrtOptions &options, double seconds,
                std::string &error);

    // Frees the pipelines and textures. Safe to call more than once. Call it
    // before the device is destroyed.
    void release();

    // Makes render() fail without touching the GPU, for the fallback tests. The failure
    // latches like a real one: only release() clears it.
    void setFailureForTests(bool fail) { m_failureForTests = fail; }

    // True while any pipeline or copy is held. release() leaves none.
    bool resourcesHeldForTests() const;

    // The parameters the filters read for a picture of width x height.
    static GsCrtUniforms uniforms(const SdlGpuCrtOptions &options, uint32_t width, uint32_t height,
                                  double seconds);

private:
    bool recordChain(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *picture, SDL_GPUTexture *destination,
                     uint32_t width, uint32_t height, const SdlGpuCrtOptions &options, double seconds,
                     std::string &error);
    bool recordPass(SDL_GPUCommandBuffer *commands, SDL_GPUGraphicsPipeline *pipeline,
                    SDL_GPUTexture *first, SDL_GPUTexture *second, SDL_GPUTexture *target,
                    uint32_t targetWidth, uint32_t targetHeight, const GsCrtUniforms &params,
                    std::string &error);
    bool ensurePipeline(SdlGpuCrtFilter filter, std::string &error);
    bool ensureBlurPipeline(std::string &error);
    bool ensureCopies(uint32_t width, uint32_t height, std::string &error);
    void releaseCopies();

    SdlGpuDevice &m_device;
    // One pipeline per filter, indexed by SdlGpuCrtFilter; Off stays null.
    std::array<SDL_GPUGraphicsPipeline *, static_cast<std::size_t>(SdlGpuCrtFilter::Consumer) + 1u>
        m_pipelines{};
    SDL_GPUGraphicsPipeline *m_blurPipeline = nullptr;
    // The picture at tube size (m_soft) and its 9x9 blur, both of
    // m_softWidth x m_softHeight. Consumer and NewPixie read them.
    SDL_GPUTexture *m_soft = nullptr;
    SDL_GPUTexture *m_softBlur = nullptr;
    uint32_t m_softWidth = 0u;
    uint32_t m_softHeight = 0u;
    bool m_failed = false;
    bool m_failureForTests = false;
};

} // namespace dq8::gfx
