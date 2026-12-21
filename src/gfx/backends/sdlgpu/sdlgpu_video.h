// Video enhancement for the SDL GPU backend: multi-level pipeline selected by
// SdlGpuVideoQuality:
//   Low    (1): smooth deblock + FSR 1 (EASU 2x + RCAS denoise)
//   Medium (2): Anime4K Restore CNN (L) + FSR 1 (EASU 2x + RCAS denoise)
//   High   (3): Anime4K Restore CNN (L) + Anime4K Upscale CNN x2 (L) + light RCAS
//   Ultra  (4): Anime4K Restore CNN (L) + Upscale CNN x2 (L) twice (4x) + light RCAS
// The result is a texture 2x (or 4x for Ultra when within GPU limits) the
// source size that the caller samples in place of the raw video frame.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_window.h"

#include <SDL3/SDL_gpu.h>

#include <cstdint>
#include <string>

namespace dq8::gfx {

class SdlGpuVideoEnhancer {
public:
    explicit SdlGpuVideoEnhancer(SdlGpuDevice &device);
    ~SdlGpuVideoEnhancer();

    SdlGpuVideoEnhancer(const SdlGpuVideoEnhancer &) = delete;
    SdlGpuVideoEnhancer &operator=(const SdlGpuVideoEnhancer &) = delete;

    // True when enhance() must reallocate its textures for these sizes/quality.
    bool wouldRecreate(uint32_t texW, uint32_t texH, uint32_t frameW, uint32_t frameH,
                       SdlGpuVideoQuality quality = SdlGpuVideoQuality::Low) const;

    // True when the active quality differs from the cached result or textures
    // must be reallocated. Used by callers to decide whether queued draws need
    // to be flushed before rewriting the shared output texture.
    bool needsRender(SDL_GPUTexture *source, uint64_t generation, uint32_t texW, uint32_t texH,
                     uint32_t frameW, uint32_t frameH, SdlGpuVideoQuality quality) const;

    // Records the passes into `commands` and returns the enhanced result, which
    // is outScale*texW x outScale*texH (R8G8B8A8_UNORM). The frame is the
    // top-left frameW x frameH of `source`; outside it the result repeats the
    // frame's edge. When `source`, `generation`, and effective quality match
    // the previous call, nothing is recorded and the previous result is
    // returned. Returns nullptr and sets `error` on failure. The caller submits
    // `commands`.
    //
    // Contract for callers: the returned texture is one shared object that is
    // rewritten by each new (non-cached) call, so sample it before the next
    // enhance(). If `commands` is cancelled, call release(), since the cache
    // may then describe passes that never ran. Call release() before the
    // SdlGpuDevice is destroyed; it frees GPU objects that need the device.
    SDL_GPUTexture *enhance(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, uint32_t texW,
                            uint32_t texH, uint32_t frameW, uint32_t frameH, uint64_t generation,
                            SdlGpuVideoQuality quality, uint32_t &outScale, std::string &error);

    // Frees all pipelines and textures. Safe to call more than once.
    void release();

    // Render passes recorded since construction, for tests of the cache.
    uint64_t passesRecorded() const { return m_passesRecorded; }

    // Effective output scale for the requested quality and source size.
    uint32_t outputScaleFor(uint32_t texW, uint32_t texH, SdlGpuVideoQuality quality) const;

private:
    SdlGpuVideoQuality effectiveQuality(SdlGpuVideoQuality requested) const;
    bool supportsFp16() const;
    void releaseTextures();
    bool ensureClassicPipeline(std::string &error);
    bool ensureRestorePipeline(std::string &error);
    bool ensureUpscalePipeline(std::string &error);
    bool ensureTextures(uint32_t texW, uint32_t texH, uint32_t frameW, uint32_t frameH,
                        SdlGpuVideoQuality quality, uint32_t outScale, std::string &error);

    bool recordClassicPass(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                           SDL_GPUTexture *target, uint32_t targetWidth, uint32_t targetHeight,
                           uint32_t pass, uint32_t frameW, uint32_t frameH, uint32_t outScale,
                           uint32_t sharpHundredths, std::string &error);
    bool recordNeuralPass(SDL_GPUCommandBuffer *commands, SDL_GPUGraphicsPipeline *pipeline,
                          const SDL_GPUTextureSamplerBinding *bindings, uint32_t bindingCount,
                          SDL_GPUTexture *target, uint32_t targetWidth, uint32_t targetHeight,
                          uint32_t pass, uint32_t inW, uint32_t inH, std::string &error);
    bool runRestoreCnn(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source,
                       uint32_t frameW, uint32_t frameH, std::string &error);
    bool runUpscaleCnn2x(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *input,
                         SDL_GPUTexture *featA[2], SDL_GPUTexture *featB[2],
                         SDL_GPUTexture *featLast2, SDL_GPUTexture *output,
                         uint32_t inW, uint32_t inH, std::string &error);

    SdlGpuDevice &m_device;
    SDL_GPUGraphicsPipeline *m_pipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_restorePipeline = nullptr;
    SDL_GPUGraphicsPipeline *m_upscalePipeline = nullptr;

    // Classic Low / Medium scratch
    SDL_GPUTexture *m_deblock = nullptr; // frameW x frameH (RGBA8)
    SDL_GPUTexture *m_upscale = nullptr; // 2*frameW x 2*frameH (RGBA8)

    // Neural 1x FP16 scratch (Medium, High, Ultra)
    SDL_GPUTexture *m_featA[2] = {nullptr, nullptr}; // frameW x frameH (FP16)
    SDL_GPUTexture *m_featB[2] = {nullptr, nullptr}; // frameW x frameH (FP16)
    SDL_GPUTexture *m_featLast2 = nullptr;           // frameW x frameH (FP16)
    SDL_GPUTexture *m_restored = nullptr;            // frameW x frameH (FP16)

    // Neural 2x FP16 output & scratch (High, Ultra)
    SDL_GPUTexture *m_neural2x = nullptr;              // 2*frameW x 2*frameH (FP16)
    SDL_GPUTexture *m_feat2xA[2] = {nullptr, nullptr}; // 2*frameW x 2*frameH (FP16)
    SDL_GPUTexture *m_feat2xB[2] = {nullptr, nullptr}; // 2*frameW x 2*frameH (FP16)
    SDL_GPUTexture *m_feat2xLast2 = nullptr;           // 2*frameW x 2*frameH (FP16)
    SDL_GPUTexture *m_neural4x = nullptr;              // 4*frameW x 4*frameH (FP16)

    // Final output texture sampled by gs_draw.frag
    SDL_GPUTexture *m_output = nullptr; // outScale*texW x outScale*texH (RGBA8)

    uint32_t m_texW = 0u;
    uint32_t m_texH = 0u;
    uint32_t m_frameW = 0u;
    uint32_t m_frameH = 0u;
    uint32_t m_outScale = 0u;
    SdlGpuVideoQuality m_allocQuality = SdlGpuVideoQuality::Off;

    SDL_GPUTexture *m_lastSource = nullptr;
    uint64_t m_lastGeneration = 0u;
    SdlGpuVideoQuality m_lastQuality = SdlGpuVideoQuality::Off;
    bool m_hasResult = false;
    bool m_failed = false; // set by a creation failure, cleared by release()
    bool m_neuralFailed = false;
    bool m_fp16Checked = false;
    bool m_fp16Supported = false;
    uint64_t m_passesRecorded = 0u;
};

} // namespace dq8::gfx
